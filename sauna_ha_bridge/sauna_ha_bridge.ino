// Arduino UNO R4 WiFi — Sauna panel sniffer + key injector + MQTT / Home Assistant
// ==================================================================================
// Target panel: board L001B-K (74HC164 shift register drives the segments, 74HC138
// decoder selects the digit and scans the keys). There is NO microcontroller on the
// panel and NO UART: the power box bit-bangs the display and reads the keys over a
// 7-wire ribbon. This sketch mimics the 164 and the 138 to reconstruct what the
// panel shows, and pulls the key-return line at the right scan slot to "press"
// panel buttons from Home Assistant.
//
// RIBBON (traced by continuity, Oct 19 2026)      ARDUINO
//   wire 1  select A0                             D4  (input)
//   wire 2  select A1 + 164 serial data           D5  (input)
//   wire 3  select A2 + 164 clock                 D2  (input)
//   wire 4  /E1 enable: high = blank + shift,     D3  (input)
//           low = selected digit lit, keys read
//   wire 5  GND                                   GND
//   wire 6  +5 V                                  NOT CONNECTED (board runs on 12 V via the barrel jack)
//   wire 7  key return (diode-OR of buttons)      D6  (input; driven LOW to press)
//
// FRAME: box raises wire 4, clocks 8 segment bits into the 164 (data on wire 2,
// rising edges on wire 3), leaves wires 1-3 at the digit address, drops wire 4.
// We shift exactly like the 164 on every rising clock edge and latch the byte
// under the address on every falling edge of wire 4 -> frame[0..7].
// KEYS: the 138 output for the current address is low while wire 4 is low; a
// pressed button pulls wire 7 low through its diode. To press button N we drive
// wire 7 low whenever address N is selected, for PRESS_HOLD_MS. Capture is polled, not
// interrupt-driven (see PANEL SNIFFER).
//
// PANEL MAP. The values under "PANEL MAP" were measured on an L001B-K panel. For a
// different panel, re-measure in learn mode: open http://<ip>/learn (or Serial @115200):
//   1. segment bits: note raw bytes while the display shows known digits, solve
//      with tools/segmap_solver.py -> SEG_BIT[] + SEG_ACTIVE_LOW
//   2. digit addresses: which address is temp tens/ones, right display tens/ones,
//      the leading "1" and the POWER / HEAT LEDs
//   3. buttons: press each panel button once; /learn shows the address it hit
// Unmapped entries (255) make the matching value read as -1 / unknown and the
// matching button a no-op. The MQTT side works regardless (raw frame is published).
//
// LIBRARIES: WiFiS3, EEPROM, Arduino_LED_Matrix (built in), PubSubClient
//   (install "PubSubClient" by Nick O'Leary).
//
// WEB: HTTP Basic auth (any username + WEB_PASS). GET serves the page, /status and
// /learn; everything that changes state is POST + an X-Sauna header (no CSRF).
//
// UPDATES OVER WI-FI: POST /ota makes the board fetch a packed image (.ota) from the
// machine that sent the request and flash itself; tools/ota_deploy.py does the whole
// round trip. Only in standby. Needs Wi-Fi module firmware 0.3.0 or newer.

#include "WiFiS3.h"
#include <PubSubClient.h>
#include <EEPROM.h>
#include "Arduino_LED_Matrix.h"
#include "OTAUpdate.h"

// stamped into the image; tools/ota_deploy.py reads it back from /status to prove a flash took
const char BUILD[] = "sauna-build " __DATE__ " " __TIME__;

// ---------- credentials live in arduino_secrets.h (gitignored) ----------
#if __has_include("arduino_secrets.h")
  #include "arduino_secrets.h"
#else
  #error "arduino_secrets.h is missing: copy arduino_secrets.h.example to arduino_secrets.h and fill in your Wi-Fi and web-page password"
#endif
const char* SSID     = SECRET_SSID;      // Wi-Fi network
const char* PASS     = SECRET_PASS;      // Wi-Fi password
const char* WEB_PASS = SECRET_WEB_PASS;  // board web page: HTTP Basic auth, any username + this

// ---------- PINS ----------
const uint8_t PIN_SEL0   = 4;   // wire 1
const uint8_t PIN_SEL1 = 5;   // wire 2 (A1 + data)
const uint8_t PIN_SEL2  = 2;   // wire 3 (A2 + clock)
const uint8_t PIN_EN   = 3;   // wire 4 (/E1)
const uint8_t PIN_KEY  = 6;   // wire 7

// ---------- PANEL MAP (fill in from learn mode; 255 = unknown) ----------
// Segment -> bit index (0..7) in the latched byte, byte bit0 = 164 Q0 (last bit
// shifted in), bit7 = Q7 (first bit shifted in). Order: a b c d e f g dp.
// Measured on a Dynamic/Golden Designs L001B-K panel, Oct 2026 (learn mode on the live sauna).
uint8_t SEG_BIT[8] = {5,4,3,1,2,6,7,0};
bool    SEG_ACTIVE_LOW = true;        // 164 output low = segment lit (PNP commons)
// Digit positions (address 0..7). Addresses 0-2 are key-scan-only slots (~19 us).
uint8_t ADDR_TEMP_TENS  = 6, ADDR_TEMP_ONES  = 5;       // temperature display (2 digits, C)
uint8_t ADDR_TEMP_HUND  = 255, BIT_TEMP_HUND   = 255;   // no leading "1" on a Celsius panel
uint8_t ADDR_RIGHT_TENS = 4, ADDR_RIGHT_ONES = 3;       // timer display (minutes)
uint8_t ADDR_LED = 7, BIT_LED_POWER = 255, BIT_LED_HEAT = 0;  // POWER LED is not in the frames
// Buttons: scan address each button answers on
uint8_t BTN_POWER = 7, BTN_LIGHT = 4, BTN_COLOR = 5;    // COLOR toggles the light white/red
uint8_t BTN_TEMP_UP = 3, BTN_TEMP_DN = 2, BTN_TIME_UP = 1, BTN_TIME_DN = 0;
// Units / ranges for Home Assistant (ranges only bound the stepping loops)
const char* TEMP_UNIT = "\\u00b0C";
const int   SET_MIN = 30, SET_MAX = 65, TIMER_MIN = 0, TIMER_MAX = 60;
// After a TEMP button press the TEMPERATURE digits blink the setpoint for a few seconds.
const uint32_t SET_WINDOW_MS = 6000;
const uint16_t PRESS_HOLD_MS = 180, PRESS_GAP_MS = 220;
// -------------------------------------------------------------------------

// ---- persisted MQTT config ----
struct Cfg { uint32_t magic; char server[64]; uint16_t port; char user[32]; char pass[32]; };
const uint32_t MAGIC = 0x5A11A004;
Cfg cfg;
void loadCfg(){ EEPROM.get(0,cfg); if(cfg.magic!=MAGIC){ memset(&cfg,0,sizeof(cfg)); cfg.magic=MAGIC; cfg.port=1883; cfg.server[0]=0; } }
void saveCfg(){ cfg.magic=MAGIC; EEPROM.put(0,cfg); }

WiFiServer server(80);
WiFiClient net;
PubSubClient mqtt(net);
ArduinoLEDMatrix matrix;
uint8_t fb[8][12];

// ================= PANEL SNIFFER (polled) =================
// attachInterrupt() on the R4 lags the box's bit-banged clock by several µs, which
// corrupted bits and dropped frames. Instead the loop spins on one 16-bit read of the
// port input register: all five panel pins sit on RA4M1 port 1 (D2=P104 D3=P105
// D4=P106 D5=P107 D6=P111), so clock, data, address, enable and key are sampled in the
// same instant, ~100 ns apart. capture() mimics the 74HC164 (shift on wire-3 rising)
// and the 74HC138 (latch on wire-4 falling) and is called from loop() in short bursts.
uint16_t M_SEL0, M_SEL1, M_SEL2, M_EN, M_KEY;   // port-1 bit masks, filled in setup()
uint8_t  sr = 0;                       // our copy of the 74HC164
uint8_t  frame[8];                     // latched byte per address
uint32_t frameMs[8];                   // when each address was last latched
uint16_t frameUs[8];                   // how long wire 4 stayed low for that frame
uint16_t frameUsMax[8];                // longest slot seen per address (learn aid)
uint32_t frameCount = 0;               // accepted frames
uint32_t shortFrames = 0;              // slots shorter than MIN_FRAME_US (ignored)
uint8_t  keySeen[8];                   // real presses observed per address
uint8_t  lastKeyAddr = 255; uint32_t lastKeyMs = 0;
uint8_t  injectAddr = 255;             // address to pull the key line on
const uint16_t MIN_FRAME_US = 40;      // a lit digit slot lasts ~2.5 ms; shorter = key-scan pulse
const uint32_t SHIFT_GUARD  = 4000;    // max polling passes with interrupts masked (~1 ms)
uint16_t shortUsMax = 0, shiftUsMax = 0; uint32_t shiftTimeouts = 0;

inline uint16_t pinMask(uint8_t pin){ return (uint16_t)(1u << (g_pin_cfg[pin].pin & 0xFF)); }
inline uint8_t  pinPort(uint8_t pin){ return (uint8_t)(g_pin_cfg[pin].pin >> 8); }
inline uint8_t  addrOf(uint16_t v){ return (v&M_SEL0?1:0) | (v&M_SEL1?2:0) | (v&M_SEL2?4:0); }
inline void keyDrive(bool on){ if(on) R_PORT1->PDR |= M_KEY; else R_PORT1->PDR &= (uint16_t)~M_KEY; }

uint8_t  cand[8], candN[8];            // debounce: a byte must repeat 3x before it is latched
const uint8_t DEBOUNCE = 3;

void capture(uint32_t us){
  uint32_t t0 = micros(), lowAt = 0; uint16_t n = 0;
  uint16_t prev = R_PORT1->PIDR;
  uint8_t a = 255, pend = 0; bool driven = false;
  for(;;){
    uint16_t v = R_PORT1->PIDR;
    if((v & ~prev) & M_SEL2) sr = (uint8_t)((sr << 1) | ((v & M_SEL1) ? 1 : 0));
    if((prev & ~v) & M_EN){                     // slot starts: digit lit, keys scanned
      a = addrOf(v); pend = sr; lowAt = micros();
      if(injectAddr == a){ keyDrive(true); driven = true; }
    } else if((v & ~prev) & M_EN){              // slot ends; the next byte is clocked in right away
      bool wasDriven = driven, keyLow = !(prev & M_KEY);
      if(driven){ keyDrive(false); driven = false; }
      uint32_t riseAt = micros();
      // Shift phase first: an ISR (LED matrix refresh, Wi-Fi link, USB) can hide a clock
      // edge, so mask interrupts until wire 4 drops again — bounded to ~1 ms so millis()
      // never loses a tick if the box stalls. Bookkeeping waits until after.
      uint32_t guard = SHIFT_GUARD; uint8_t inj = injectAddr;
      noInterrupts();
      prev = v;
      do { v = R_PORT1->PIDR;
           if((v & ~prev) & M_SEL2) sr = (uint8_t)((sr << 1) | ((v & M_SEL1) ? 1 : 0));
           // pre-drive: the key-scan pulses are only ~19 us, so start pulling the key
           // line as soon as the address lines settle on the target, before wire 4 drops
           if(inj < 8){ bool m = addrOf(v) == inj; if(m != driven){ keyDrive(m); driven = m; } }
           prev = v;
      } while((v & M_EN) && --guard);
      interrupts();
      uint32_t sd = micros() - riseAt; if(sd > shiftUsMax) shiftUsMax = sd;
      if(!guard) shiftTimeouts++;
      if(a < 8){
        if(!wasDriven && keyLow){               // key line was low while this slot was active
          if(keySeen[a] < 250) keySeen[a]++; lastKeyAddr = a; lastKeyMs = millis();
        }
        uint32_t d = riseAt - lowAt; if(d > 65535) d = 65535;
        if(d >= MIN_FRAME_US){
          if(pend == cand[a]){ if(candN[a] < 255) candN[a]++; } else { cand[a] = pend; candN[a] = 1; }
          if(candN[a] >= DEBOUNCE){ frame[a] = pend; frameMs[a] = millis(); frameUs[a] = d;
            if(d > frameUsMax[a]) frameUsMax[a] = d; frameCount++; }
        } else { shortFrames++; if(d > shortUsMax) shortUsMax = d; }
      }
      a = 255;
      prev = (uint16_t)(v | M_EN);              // let the next pass see the falling edge
      continue;
    }
    prev = v;
    if((++n & 31) == 0 && (uint32_t)(micros() - t0) >= us) break;
  }
  if(driven) keyDrive(false);
}
uint32_t lastFrameAny(){ uint32_t m=0; for(int i=0;i<8;i++) if(frameMs[i]>m) m=frameMs[i]; return m; }
bool panelAlive(){ return frameCount > 0 && (millis() - lastFrameAny()) < 1500; }

// ================= DECODE =================
// standard 7-seg glyphs, bit order a..g (bit0 = a)
const uint8_t GLYPH[10] = {0x3F,0x06,0x5B,0x4F,0x66,0x6D,0x7D,0x07,0x7F,0x6F};
bool segMapped(){ for(int i=0;i<7;i++) if(SEG_BIT[i]>7) return false; return true; }
uint8_t segsOf(uint8_t raw){                     // -> a..g mask (bit0=a), from latched byte
  if(SEG_ACTIVE_LOW) raw = ~raw;
  uint8_t m=0; for(int i=0;i<7;i++) if(SEG_BIT[i]<8 && (raw>>SEG_BIT[i])&1) m|=1<<i; return m;
}
int digitAt(uint8_t addr){                        // 0..9, 10 = blank, -1 = unknown/unmapped
  if(addr>7 || !segMapped() || (millis()-frameMs[addr])>1500) return -1;
  uint8_t m = segsOf(frame[addr]);
  if(m==0) return 10;
  for(int d=0; d<10; d++) if(GLYPH[d]==m) return d;
  return -1;
}
bool bitLit(uint8_t addr, uint8_t bit){
  if(addr>7 || bit>7 || (millis()-frameMs[addr])>1500) return false;
  uint8_t raw = frame[addr]; if(SEG_ACTIVE_LOW) raw = ~raw; return (raw>>bit)&1;
}
int twoDigits(uint8_t tens, uint8_t ones){        // -1 unknown, -2 blank
  int t=digitAt(tens), o=digitAt(ones);
  if(o<0||t<0) return -1;
  if(o==10 && t==10) return -2;
  if(o==10 || t==10) return -1;                   // half-blank = caught mid-blink; the panel zero-pads
  return t*10 + o;
}
int readTemp(){ int v=twoDigits(ADDR_TEMP_TENS,ADDR_TEMP_ONES); if(v>=0 && bitLit(ADDR_TEMP_HUND,BIT_TEMP_HUND)) v+=100; return v; }
int readRight(){ return twoDigits(ADDR_RIGHT_TENS,ADDR_RIGHT_ONES); }

// ---- derived state ----
int  gTemp=-1, gTimer=-1, gSet=-1; bool gRunning=false, gHeat=false, lightOn=false;
uint32_t setHoldUntil=0;       // temperature digits blink the setpoint for a while after a temp press
uint32_t lastLitMs=0;          // last time any digit was lit (standby = everything blank)
uint32_t prevLightKeyMs=0;

// ---- lamp wires (optional): the lamp board's R and H channel wires, one diode each ----
// The panel never reports the cabin light, so without these the light state is a guess
// (our own presses + presses seen on the panel) and one missed press inverts it for good.
// The lamp board (common +12 V, the box pulls a channel to ground to light it) has R at
// 0 V whenever a light is on, white or red, and H at 0 V only with the red light. Each
// wire goes to its pin through a diode (cathode towards the lamp), so the lamp's voltage
// never reaches the board. Nothing to configure: the first time R is seen lit the wires
// are remembered (EEPROM) and from then on the light state is read from them, and
// cmdLight() presses until the lamp agrees; POST /lamp_forget undoes it.
const uint8_t  PIN_LAMP_R = 9, PIN_LAMP_H = 8;
const int      LAMP_EE = 200; const uint8_t LAMP_MAGIC = 0xA7;
bool lampWired=false, lampRed=false; uint8_t lampCand=255, lampN=0;
// Reading a channel. A lit channel is held at 0 V by the box (a stiff node); an unlit one
// floats, and with the diode and pull-up attached it settles around 3 V — between the
// input's two thresholds, so a plain read just keeps the last value. So the pin is
// probed: pushed HIGH for an instant, pulled LOW, released to its pull-up and watched.
// An unlit channel comes back HIGH within a few ms (measured 12 us .. 4 ms); a lit one
// never does (measured: not within 30 ms).
const uint32_t LAMP_PROBE_US = 12000;
bool lampLit(uint8_t pin){
  digitalWrite(pin,HIGH); pinMode(pin,OUTPUT); delayMicroseconds(20);
  digitalWrite(pin,LOW);  delayMicroseconds(20);
  uint32_t t0=micros(); pinMode(pin,INPUT_PULLUP);
  while(micros()-t0 < LAMP_PROBE_US){ if(digitalRead(pin)==HIGH) return false; }
  return true;
}
uint32_t lampAt=0; uint8_t lampRaw=0;
void lampPoll(){
  if(millis()-lampAt<200) return; lampAt=millis();
  uint8_t v = lampLit(PIN_LAMP_R) ? 1 : 0; if(v && lampLit(PIN_LAMP_H)) v|=2; lampRaw=v;
  if(v!=lampCand){ lampCand=v; lampN=0; return; }            // same on 2 polls in a row before it counts
  lampN=1;
  if(!lampWired){ if(!(v&1)) return; lampWired=true; EEPROM.write(LAMP_EE,LAMP_MAGIC); }
  lightOn = v&1; lampRed = (v&3)==3;
}
const char* lampColor(){ return !lightOn ? "off" : (lampRed ? "red" : "white"); }

// diagnostic: how long a pin takes to change after being set, with and without the pull-up
// (-1 = it never changed within 30 ms). A poor man's voltmeter for the two lamp wires.
long lampEdge(uint8_t pin, bool startHigh, bool pullup){
  digitalWrite(pin, startHigh?HIGH:LOW); pinMode(pin,OUTPUT); delayMicroseconds(20);
  uint32_t t0=micros(); pinMode(pin, pullup?INPUT_PULLUP:INPUT);
  while(micros()-t0 < 30000){ if((digitalRead(pin)==HIGH) != startHigh) return (long)(micros()-t0); }
  return -1;
}
bool setWindow(){
  if((int32_t)(setHoldUntil-millis())>0) return true;
  // a physical TEMP press opens the same window on the panel
  return (lastKeyAddr==BTN_TEMP_UP || lastKeyAddr==BTN_TEMP_DN) && (millis()-lastKeyMs) < SET_WINDOW_MS;
}
void refreshState(){
  int t=readTemp();                              // -1 unknown, -2 blank (blink phase / standby)
  if(t>=0){ if(setWindow()) gSet=t; else gTemp=t; }
  int r=readRight(); if(r>=0) gTimer=r;
  if(t>=0 || r>=0) lastLitMs=millis();
  if(ADDR_LED<8 && BIT_LED_POWER<8) gRunning = bitLit(ADDR_LED,BIT_LED_POWER);
  else gRunning = panelAlive() && (millis()-lastLitMs) < 1500;   // display dark = standby
  if(ADDR_LED<8 && BIT_LED_HEAT<8) gHeat = gRunning && bitLit(ADDR_LED,BIT_LED_HEAT);
  if(!gRunning){ gTemp = -1; gTimer = -1; }      // standby: nothing to read, show "--"
  // a physical LIGHT press toggles our light state (one event per press, not per scan)
  if(lastKeyAddr==BTN_LIGHT && lastKeyMs!=prevLightKeyMs){
    if(lastKeyMs-prevLightKeyMs>400 && !lampWired) lightOn=!lightOn; prevLightKeyMs=lastKeyMs; }
}

// ================= KEY INJECTION =================
// wait() keeps sniffing the panel while waiting — delay() would freeze the frames
void wait(uint32_t ms){ capture(ms*1000UL); }
void press(uint8_t btn){
  if(btn>7) return;
  if(btn==BTN_TEMP_UP || btn==BTN_TEMP_DN) setHoldUntil=millis()+SET_WINDOW_MS;
  injectAddr=btn; capture(PRESS_HOLD_MS*1000UL); injectAddr=255; keyDrive(false);
  capture(PRESS_GAP_MS*1000UL);
}
// "on" is read off the display, which lags a POWER press: it takes a moment to light,
// and standby is only recognised after 1.5 s of blank digits. Announce the target at
// once, then hold until the display agrees (or give up and let the real state stand),
// so the switch never reports the old state in between.
const uint32_t POWER_SETTLE_MS = 6000;
void cmdPower(bool on){
  refreshState(); if(gRunning==on) return;
  if(mqtt.connected()) mqtt.publish("sauna/power",on?"ON":"OFF",true);
  press(BTN_POWER);
  uint32_t t0=millis();
  while(millis()-t0 < POWER_SETTLE_MS){ wait(50); refreshState(); if(gRunning==on) break; }
}
// Without the lamp wires the light is one blind press. With them the two buttons are
// known for what they are: LIGHT switches the white light on and off, COLOR switches the
// red one, and both can be lit together. So "off" presses COLOR while red is lit, then
// LIGHT while anything still is — each press confirmed on the wires, four at most.
const uint32_t LIGHT_SETTLE_MS = 1500;
void cmdLight(bool on){
  if(!lampWired){ if(lightOn==on) return; press(BTN_LIGHT); lightOn=on; return; }
  for(uint8_t i=0; i<4 && lightOn!=on; i++){
    uint8_t was=lampCand;
    press(!on && lampRed ? BTN_COLOR : BTN_LIGHT);
    uint32_t t0=millis();
    while(millis()-t0 < LIGHT_SETTLE_MS){ wait(25); lampPoll(); if(lampCand!=was && lampN>=1) break; }
  }
}
void cmdColor(){ press(BTN_COLOR); }
// ---- stepping the setpoint / timer ----
// Readings come straight off the display, never from a cached value: the digits blink
// while a value is being adjusted (blank phases), and the two digits of a number latch
// in separate frames, so a reading counts only when it is lit and the same on two polls.
const uint32_t STEP_READ_MS = 1500;
int readSetNow(){ return setWindow() ? readTemp() : -1; }   // temperature digits show the setpoint only in the window
int readTimerNow(){ return readRight(); }
// first stable lit reading that differs from `before` (pass -1 for "any"); when nothing
// new shows up within STEP_READ_MS: `before` if that is still what is displayed, else -1
int readStable(int (*reader)(), int before){
  uint32_t t0=millis(); int prev=-1; bool sawBefore=false;
  do{ wait(40); refreshState(); int v=reader();
      if(v>=0){ if(v==before) sawBefore=true; else if(v==prev) return v; }
      prev=v;
  } while(millis()-t0 < STEP_READ_MS);
  return sawBefore ? before : -1;
}
// Step toward target, confirming each press on the display before the next one. Stops
// when reached, when the display goes unreadable, after 3 presses in a row that change
// nothing (end of the range, or presses not landing), when it starts hunting around a
// value the panel cannot show (TIME UP moves in 5s), or after maxSteps.
// A long walk runs inside the MQTT callback, where the client cannot service its
// keep-alive: publishing every confirmed step keeps the broker from dropping us (which
// would mark the whole device unavailable) and lets Home Assistant follow the value.
void stepTo(int target, uint8_t up, uint8_t dn, int (*reader)(), int maxSteps, const char* topic){
  if(up>7||dn>7) return;
  int cur=readStable(reader,-1), misses=0, turns=0, dir=0;
  for(int i=0; i<maxSteps && cur>=0 && cur!=target; i++){
    int d = cur<target ? 1 : -1;
    if(dir && d!=dir && ++turns>=3) return;
    dir=d; press(d>0?up:dn);
    int nxt=readStable(reader,cur);
    if(nxt<0) return;
    if(nxt==cur){ if(++misses>=3) return; } else misses=0;
    cur=nxt;
    if(mqtt.connected()) mqtt.publish(topic,String(cur).c_str(),true);
  }
}
void cmdTemp(int v){
  v=constrain(v,SET_MIN,SET_MAX);
  if(BTN_TEMP_UP>7||BTN_TEMP_DN>7) return;
  if(!setWindow()) press(BTN_TEMP_UP);               // first press only wakes the setpoint display
  stepTo(v,BTN_TEMP_UP,BTN_TEMP_DN,readSetNow,80,"sauna/set");
}
void cmdTimer(int v){ v=constrain(v,TIMER_MIN,TIMER_MAX); stepTo(v,BTN_TIME_UP,BTN_TIME_DN,readTimerNow,80,"sauna/timer"); }

// ================= LED MATRIX =================
const uint8_t FONT[10][5]={
 {0b111,0b101,0b101,0b101,0b111},{0b010,0b110,0b010,0b010,0b111},
 {0b111,0b001,0b111,0b100,0b111},{0b111,0b001,0b111,0b001,0b111},
 {0b101,0b101,0b111,0b001,0b001},{0b111,0b100,0b111,0b001,0b111},
 {0b111,0b100,0b111,0b101,0b111},{0b111,0b001,0b010,0b010,0b010},
 {0b111,0b101,0b111,0b101,0b111},{0b111,0b101,0b111,0b001,0b111}};
void clearFB(){ memset(fb,0,sizeof(fb)); }
void drawGlyph(const uint8_t* g,int r0,int c0){
  for(int r=0;r<5;r++)for(int c=0;c<3;c++) if((g[r]>>(2-c))&1) if(r0+r<8&&c0+c<12) fb[r0+r][c0+c]=1; }
void drawDigit(int d,int r0,int c0){ if(d<0||d>9)return; drawGlyph(FONT[d],r0,c0); }
const uint8_t GLYPH_F[5]={0b111,0b100,0b111,0b100,0b100};
void drawOff(){ drawGlyph(FONT[0],1,0); drawGlyph(GLYPH_F,1,4); drawGlyph(GLYPH_F,1,8); }
void drawNumber(int v){ if(v<0){ for(int c=4;c<8;c++) fb[3][c]=1; return; }
  int h=(v/100)%10,t=(v/10)%10,u=v%10; if(h) fb[1][0]=fb[2][0]=fb[3][0]=fb[4][0]=fb[5][0]=1;
  if(t||h)drawDigit(t,1,2); drawDigit(u,1,6); }
uint32_t lastSwap=0,lastRender=0; bool showTemp=true;
void render(){ clearFB();
  if(!panelAlive()){ fb[3][5]=fb[3][6]=1; }        // two dots: no frames from the box
  else if(!gRunning){ drawOff(); }                  // standby
  else if(showTemp){ drawNumber(gTemp); fb[0][10]=fb[0][11]=fb[1][10]=fb[1][11]=1; }
  else { drawNumber(gTimer); fb[2][5]=fb[4][5]=1; }
  // bottom-right corner: "L" = light on (white), "r" = the red light (known only with the lamp wires)
  if(lightOn){ fb[5][10]=fb[6][10]=fb[7][10]=1; if(lampWired && lampRed) fb[5][11]=1; else fb[7][11]=1; }
  if(gHeat){ fb[7][0]=fb[7][1]=1; }
  matrix.renderBitmap(fb,8,12); }

// ================= MQTT =================
const char* DEV = "\"dev\":{\"ids\":[\"saunar4\"],\"name\":\"Sauna\",\"mf\":\"DIY\",\"mdl\":\"L001B-K panel sniffer\"}";
void disc(const char* comp,const char* obj,const String& body){
  String t="homeassistant/"; t+=comp; t+="/sauna/"; t+=obj; t+="/config";
  String p="{"+body+","+DEV+"}";
  mqtt.publish(t.c_str(), p.c_str(), true);
}
void publishDiscovery(){
  String unit=TEMP_UNIT;
  disc("sensor","temp","\"name\":\"Temperature\",\"uniq_id\":\"sauna_temp\",\"dev_cla\":\"temperature\",\"unit_of_meas\":\""+unit+"\",\"stat_t\":\"sauna/temp\",\"avty_mode\":\"all\",\"availability\":[{\"topic\":\"sauna/avail\"},{\"topic\":\"sauna/live\"}]");
  disc("number","setpoint","\"name\":\"Setpoint\",\"uniq_id\":\"sauna_set\",\"cmd_t\":\"sauna/set/set\",\"stat_t\":\"sauna/set\",\"min\":"+String(SET_MIN)+",\"max\":"+String(SET_MAX)+",\"step\":1,\"unit_of_meas\":\""+unit+"\"");
  disc("number","timer","\"name\":\"Timer\",\"uniq_id\":\"sauna_timer\",\"cmd_t\":\"sauna/timer/set\",\"stat_t\":\"sauna/timer\",\"min\":"+String(TIMER_MIN)+",\"max\":"+String(TIMER_MAX)+",\"step\":1,\"unit_of_meas\":\"min\",\"avty_mode\":\"all\",\"availability\":[{\"topic\":\"sauna/avail\"},{\"topic\":\"sauna/live\"}]");
  disc("light","light","\"name\":\"Light\",\"uniq_id\":\"sauna_light\",\"cmd_t\":\"sauna/light/set\",\"stat_t\":\"sauna/light\"");
  disc("switch","power","\"name\":\"Power\",\"uniq_id\":\"sauna_power\",\"cmd_t\":\"sauna/power/set\",\"stat_t\":\"sauna/power\"");
  disc("binary_sensor","heat","\"name\":\"Heating\",\"uniq_id\":\"sauna_heat\",\"stat_t\":\"sauna/heat\"");
  disc("button","color","\"name\":\"Light color\",\"uniq_id\":\"sauna_color\",\"cmd_t\":\"sauna/color/set\",\"pl_prs\":\"PRESS\"");
  disc("sensor","colorstate","\"name\":\"Light color state\",\"uniq_id\":\"sauna_color_state\",\"stat_t\":\"sauna/color\",\"icon\":\"mdi:palette\"");
  mqtt.publish("homeassistant/sensor/sauna/lux/config","",true);   // entity of an earlier build: remove it
  disc("sensor","raw","\"name\":\"Panel raw frame\",\"uniq_id\":\"sauna_raw\",\"stat_t\":\"sauna/raw\",\"ent_cat\":\"diagnostic\"");
}
String rawHex(){ String s; for(int i=0;i<8;i++){ if(i) s+=' '; if(frame[i]<16) s+='0'; s+=String(frame[i],HEX); } return s; }
bool pubRunning=false, pubLight=false, pubRed=false;   // power, light and colour as last published
void publishState(){
  if(!mqtt.connected()) return;
  pubRunning=gRunning; pubLight=lightOn; pubRed=lampRed;
  if(lampWired) mqtt.publish("sauna/color",lampColor(),true);
  mqtt.publish("sauna/avail", panelAlive()?"online":"offline", true);
  mqtt.publish("sauna/live", gRunning?"online":"offline", true);   // temp + timer exist only while running
  if(gTemp>=0)  mqtt.publish("sauna/temp",String(gTemp).c_str(),true);
  if(gSet>=0)   mqtt.publish("sauna/set",String(gSet).c_str(),true);
  if(gTimer>=0) mqtt.publish("sauna/timer",String(gTimer).c_str(),true);
  mqtt.publish("sauna/light",lightOn?"ON":"OFF",true);
  mqtt.publish("sauna/power",gRunning?"ON":"OFF",true);
  mqtt.publish("sauna/heat",gHeat?"ON":"OFF",true);
  mqtt.publish("sauna/raw",rawHex().c_str(),true);
}
void mqttCb(char* topic, byte* payload, unsigned int len){
  String t(topic), m; for(unsigned i=0;i<len;i++) m+=(char)payload[i];
  if(t=="sauna/light/set") cmdLight(m=="ON");
  else if(t=="sauna/power/set") cmdPower(m=="ON");
  else if(t=="sauna/set/set") cmdTemp(m.toInt());
  else if(t=="sauna/timer/set") cmdTimer(m.toInt());
  else if(t=="sauna/color/set") cmdColor();
  wait(300); refreshState(); publishState();
}
uint32_t lastMqttTry=0, lastPub=0;
bool mqttConnect(){
  if(cfg.server[0]==0) return false;
  mqtt.setServer(cfg.server,cfg.port); mqtt.setBufferSize(1024); mqtt.setCallback(mqttCb);
  bool ok = cfg.user[0] ? mqtt.connect("saunaR4",cfg.user,cfg.pass,"sauna/avail",0,true,"offline")
                        : mqtt.connect("saunaR4",nullptr,nullptr,"sauna/avail",0,true,"offline");
  if(ok){ publishDiscovery();
    mqtt.subscribe("sauna/light/set"); mqtt.subscribe("sauna/power/set");
    mqtt.subscribe("sauna/set/set");   mqtt.subscribe("sauna/timer/set"); mqtt.subscribe("sauna/color/set");
    publishState(); }
  return ok;
}

// ================= UPDATE OVER WI-FI =================
// The Wi-Fi module downloads the image, checks its CRC and reflashes the main MCU; on
// success update() never returns (the board restarts into the new sketch). A failure
// leaves the running sketch untouched and is reported in /status.
OTAUpdate ota;
String otaUrl, fwVer;              // otaUrl set by POST /ota, consumed by loop()
const char* otaStage = "idle"; int otaErr = 0;
bool otaFail(const char* stage, int code){ otaStage = stage; otaErr = code; Serial.print("OTA "); Serial.print(stage); Serial.print(' '); Serial.println(code); return false; }
bool runOta(){
  String url = otaUrl; otaUrl = "";
  Serial.print("OTA from "); Serial.println(url);
  if(mqtt.connected()){ mqtt.publish("sauna/avail","offline",true); mqtt.disconnect(); }
  int r = ota.begin("/update.bin");              if(r != OTAUpdate::OTA_ERROR_NONE) return otaFail("failed: begin", r);
  r = ota.download(url.c_str(), "/update.bin");  if(r <= 0) return otaFail("failed: download", r);
  r = ota.verify();                              if(r != OTAUpdate::OTA_ERROR_NONE) return otaFail("failed: verify", r);
  r = ota.update("/update.bin");                 if(r != OTAUpdate::OTA_ERROR_NONE) return otaFail("failed: update", r);
  otaStage = "flashed"; return true;
}
bool otaNameOK(const String& f){
  if(f.length()==0 || f.length()>64) return false;
  for(unsigned i=0;i<f.length();i++){ char ch=f[i]; if(!(isalnum(ch)||ch=='.'||ch=='_'||ch=='-')) return false; }
  return true; }

// ================= WEB =================
const char PAGE[] PROGMEM = R"HTML(<!DOCTYPE html><html><head>
<meta charset=utf-8><meta name=viewport content="width=device-width,initial-scale=1"><title>Sauna</title><style>
body{font-family:system-ui,sans-serif;background:#111;color:#eee;margin:0;padding:16px;text-align:center}
.card{background:#1b1b1d;border-radius:14px;padding:16px;margin:12px auto;max-width:440px}
.v{font-size:2.3em;margin:4px}.lbl{opacity:.6;font-size:.8em;letter-spacing:.05em}
.row{display:flex;justify-content:center;align-items:center;gap:12px;margin-top:8px;flex-wrap:wrap}
button{font-size:1.1em;padding:13px 18px;border:0;border-radius:11px;background:#2a7d5f;color:#fff}
button.off{background:#8a3030}button.adj{background:#333;min-width:60px}button.k{background:#444;padding:8px 12px;font-size:.9em}
.big{font-size:1.6em;min-width:2.4em}input{padding:9px;border-radius:8px;border:1px solid #444;background:#222;color:#eee;width:90%}
#state,#mq,#raw,#keys{opacity:.7;margin-top:6px;font-family:ui-monospace,monospace;font-size:.9em}
</style></head><body><h2>Sauna</h2>
<div class=card><div class=lbl>TEMPERATURE</div><div class=v id=temp>--</div>
<div class=lbl>TIMER (min)</div><div class=v id=timer>--</div><div id=state>--</div></div>
<div class=card>
<div class=row><button onclick="c('/power_on')">Sauna ON</button><button class=off onclick="c('/power_off')">OFF</button></div>
<div class=row><button onclick="c('/light_on')">Light ON</button><button class=off onclick="c('/light_off')">OFF</button><button class=adj onclick="c('/color')">Color</button></div></div>
<div class=card><div class=lbl>SETPOINT</div><div class=row>
<button class=adj onclick="c('/temp_down')">&minus;</button><span class=big id=set>--</span><button class=adj onclick="c('/temp_up')">+</button></div></div>
<div class=card><div class=lbl>TIMER</div><div class=row>
<button class=adj onclick="c('/timer_down')">&minus;</button><span class=big id=set2>--</span><button class=adj onclick="c('/timer_up')">+</button></div></div>
<div class=card><div class=lbl>LEARN — raw frame, addresses 0..7</div><div id=raw>--</div>
<div class=lbl>last real key press: address</div><div id=keys>--</div>
<div class=lbl>inject a press at address</div><div class=row id=kb></div></div>
<div class=card><div class=lbl>MQTT</div><div id=mq>--</div>
<div class=row><input id=sv placeholder="server ip"></div>
<div class=row><input id=pt placeholder="port" value=1883></div>
<div class=row><input id=us placeholder="user"></div>
<div class=row><input id=pw placeholder="password" type=password></div>
<div class=row><button onclick=save()>Save</button></div></div>
<script>
for(let i=0;i<8;i++){const b=document.createElement('button');b.className='k';b.textContent=i;b.onclick=()=>c('/press','addr='+i);kb.appendChild(b);}
function f(v,s){return v<0?'--':v+(s||'');}
function u(){fetch('/status').then(r=>r.json()).then(s=>{
 temp.textContent=f(s.temp,'°');timer.textContent=f(s.timer);set.textContent=f(s.set,'°');set2.textContent=f(s.timer);
 state.textContent=(s.alive?(s.run?'ON':'standby'):'no frames from box')+(s.heat?' · heating':'');
 raw.textContent=s.raw;keys.textContent=s.key<0?'none yet':s.key+' ('+s.keyage+' ms ago)';
 mq.textContent=s.mqtt?'connected':'not connected';
 if(!sv.value)sv.value=s.sv;if(us.value=='')us.value=s.us;});}
function c(p,body){fetch(p,{method:'POST',headers:{'X-Sauna':'1','Content-Type':'application/x-www-form-urlencoded'},body:body||''}).then(()=>setTimeout(u,400));}
function save(){c('/savecfg','server='+encodeURIComponent(sv.value)+'&port='+pt.value+'&user='+encodeURIComponent(us.value)+'&pass='+encodeURIComponent(pw.value));}
setInterval(u,1000);u();
</script></body></html>)HTML";

int hexv(uint8_t c){ if(c>='0'&&c<='9')return c-'0';
  if(c>='a'&&c<='f')return c-'a'+10; if(c>='A'&&c<='F')return c-'A'+10; return -1; }
void sendHead(WiFiClient& c,const char* t){ c.println("HTTP/1.1 200 OK"); c.print("Content-Type: "); c.println(t); c.println("Connection: close"); c.println(); }
void sendPage(WiFiClient& c){ sendHead(c,"text/html"); c.print((const __FlashStringHelper*)PAGE); }
void sendStatus(WiFiClient& c){ sendHead(c,"application/json");
  c.print("{\"temp\":");c.print(gTemp);c.print(",\"set\":");c.print(gSet);c.print(",\"timer\":");c.print(gTimer);
  c.print(",\"run\":");c.print(gRunning?1:0);c.print(",\"heat\":");c.print(gHeat?1:0);c.print(",\"light\":");c.print(lightOn?1:0);
  c.print(",\"lamp\":\"");c.print(lampWired?lampColor():"none");c.print("\",\"lampraw\":");c.print(lampRaw);
  c.print(",\"alive\":");c.print(panelAlive()?1:0);
  c.print(",\"raw\":\"");c.print(rawHex());c.print("\",\"key\":");c.print(lastKeyAddr==255?-1:(int)lastKeyAddr);
  c.print(",\"keyage\":");c.print(lastKeyAddr==255?0:(millis()-lastKeyMs));
  c.print(",\"mqtt\":");c.print(mqtt.connected()?1:0);
  c.print(",\"build\":\"");c.print(BUILD);c.print("\",\"fw\":\"");c.print(fwVer);
  c.print("\",\"ota\":\"");c.print(otaStage);c.print("\",\"otaerr\":");c.print(otaErr);
  c.print(",\"up\":");c.print(millis()/1000);
  c.print(",\"sv\":\"");c.print(cfg.server);c.print("\",\"us\":\"");c.print(cfg.user);c.print("\"}"); }
void sendLearn(WiFiClient& c){ sendHead(c,"application/json");
  c.print("{\"frames\":");c.print(frameCount);c.print(",\"raw\":[");
  for(int i=0;i<8;i++){ if(i)c.print(','); c.print(frame[i]); } c.print("],\"age_ms\":[");
  for(int i=0;i<8;i++){ if(i)c.print(','); c.print(millis()-frameMs[i]); } c.print("],\"keys_seen\":[");
  for(int i=0;i<8;i++){ if(i)c.print(','); c.print(keySeen[i]); } c.print("],\"us\":[");
  for(int i=0;i<8;i++){ if(i)c.print(','); c.print(frameUs[i]); } c.print("],\"us_max\":[");
  for(int i=0;i<8;i++){ if(i)c.print(','); c.print(frameUsMax[i]); } c.print("],\"short\":");
  c.print(shortFrames); c.print(",\"short_us_max\":"); c.print(shortUsMax);
  c.print(",\"shift_us_max\":"); c.print(shiftUsMax); c.print(",\"shift_timeouts\":"); c.print(shiftTimeouts);
  c.print(",\"last_key\":");
  c.print(lastKeyAddr==255?-1:(int)lastKeyAddr); c.print(",\"digits\":[");
  for(int i=0;i<8;i++){ if(i)c.print(','); c.print(digitAt(i)); } c.print("]}"); }
void ok(WiFiClient& c){ sendHead(c,"text/plain"); c.print("ok"); }

String urldec(String s){ String o; for(unsigned i=0;i<s.length();i++){ char ch=s[i];
  if(ch=='+')o+=' '; else if(ch=='%'&&i+2<s.length()){ o+=(char)((hexv(s[i+1])<<4)|hexv(s[i+2])); i+=2; } else o+=ch; } return o; }
String getParam(const String& qs,const String& key){   // qs = form-encoded body
  int k=0; while(true){ k=qs.indexOf(key+"=",k); if(k<0) return ""; if(k==0||qs[k-1]=='&') break; k++; }
  k+=key.length()+1; int e=qs.indexOf('&',k); if(e<0)e=qs.length(); return urldec(qs.substring(k,e)); }

// ---- auth (HTTP Basic) ----
int b64v(char c){ if(c>='A'&&c<='Z')return c-'A'; if(c>='a'&&c<='z')return c-'a'+26;
  if(c>='0'&&c<='9')return c-'0'+52; if(c=='+')return 62; if(c=='/')return 63; return -1; }
String b64dec(const String& s){ String o; uint32_t v=0; int bits=0;
  for(unsigned i=0;i<s.length();i++){ int x=b64v(s[i]); if(x<0) continue; v=(v<<6)|x; bits+=6;
    if(bits>=8){ bits-=8; o+=(char)((v>>bits)&0xFF); } } return o; }
bool authOK(const String& hdr){            // hdr = value of the Authorization header
  if(!hdr.startsWith("Basic ")) return false;
  String d=b64dec(hdr.substring(6)); int k=d.indexOf(':'); if(k<0) return false;
  return d.substring(k+1)==WEB_PASS; }
void sendErr(WiFiClient& c,const char* st){ c.print("HTTP/1.1 "); c.println(st);
  if(strncmp(st,"401",3)==0) c.println("WWW-Authenticate: Basic realm=\"Sauna\"");
  c.println("Connection: close"); c.println(); }

void route(WiFiClient& c,const String& m,const String& p,const String& body,bool hdr){
  // read-only endpoints: GET
  if(p=="/"||p.length()==0){ if(m=="GET") sendPage(c); else sendErr(c,"405 Method Not Allowed"); return; }
  if(p.startsWith("/status")){ if(m=="GET") sendStatus(c); else sendErr(c,"405 Method Not Allowed"); return; }
  if(p.startsWith("/learn")){ if(m=="GET") sendLearn(c); else sendErr(c,"405 Method Not Allowed"); return; }
  if(m=="GET"){ sendErr(c,"404 Not Found"); return; }
  // everything else changes state: POST + X-Sauna header (a foreign web page cannot send that header)
  if(m!="POST"){ sendErr(c,"405 Method Not Allowed"); return; }
  if(!hdr){ sendErr(c,"403 Forbidden"); return; }
  if(p.startsWith("/press")){ press(getParam(body,"addr").toInt()); ok(c); }
  else if(p.startsWith("/keytest")){                 // drive the key line and read it back
    keyDrive(true); delayMicroseconds(200); int lo = (R_PORT1->PIDR & M_KEY) ? 0 : 1; keyDrive(false);
    sendHead(c,"application/json"); c.print("{\"drives_low\":"); c.print(lo); c.print("}"); }
  else if(p.startsWith("/light_on")){ cmdLight(true); publishState(); ok(c);}
  else if(p.startsWith("/light_off")){ cmdLight(false); publishState(); ok(c);}
  else if(p.startsWith("/lampdiag")){ sendHead(c,"application/json"); c.print("{");
    const uint8_t pins[2]={PIN_LAMP_R,PIN_LAMP_H}; const char* nm[2]={"R","H"};
    for(int i=0;i<2;i++){ if(i) c.print(",");
      c.print("\"");c.print(nm[i]);c.print("\":[");
      c.print(lampEdge(pins[i],true,true));c.print(",");c.print(lampEdge(pins[i],false,true));c.print(",");
      c.print(lampEdge(pins[i],true,false));c.print(",");c.print(lampEdge(pins[i],false,false));c.print("]");
      pinMode(pins[i],INPUT_PULLUP); }
    c.print("}"); }
  else if(p.startsWith("/lamp_forget")){ lampWired=false; EEPROM.write(LAMP_EE,0); ok(c);}
  else if(p.startsWith("/power_on")){ cmdPower(true); ok(c);}
  else if(p.startsWith("/power_off")){ cmdPower(false); ok(c);}
  else if(p.startsWith("/temp_up")){ press(BTN_TEMP_UP); ok(c);}
  else if(p.startsWith("/temp_down")){ press(BTN_TEMP_DN); ok(c);}
  else if(p.startsWith("/color")){ cmdColor(); ok(c);}
  else if(p.startsWith("/timer_up")){ press(BTN_TIME_UP); ok(c);}
  else if(p.startsWith("/timer_down")){ press(BTN_TIME_DN); ok(c);}
  else if(p.startsWith("/savecfg")){
    String s=getParam(body,"server"),pt=getParam(body,"port"),us=getParam(body,"user"),pw=getParam(body,"pass");
    s.toCharArray(cfg.server,64); us.toCharArray(cfg.user,32); pw.toCharArray(cfg.pass,32);
    cfg.port=pt.toInt()?pt.toInt():1883; saveCfg();
    mqtt.disconnect(); lastMqttTry=0; ok(c);
  }
  else if(p.startsWith("/ota")){
    // the image is fetched from the requester's own address, never from a URL in the request
    int port=getParam(body,"port").toInt(); String f=getParam(body,"file");
    if(port<1 || port>65535 || !otaNameOK(f)){ sendErr(c,"400 Bad Request"); return; }
    refreshState(); if(gRunning){ sendErr(c,"409 Conflict"); return; }     // standby only
    otaUrl="http://"+c.remoteIP().toString()+":"+String(port)+"/"+f; otaStage="queued"; otaErr=0; ok(c);
  }
  else sendErr(c,"404 Not Found");
}
void handleClient(){
  WiFiClient client=server.available(); if(!client) return;
  String cur="",method="",path="",auth="",body=""; bool first=true,hdr=false; int clen=0; uint32_t t0=millis();
  while(client.connected() && millis()-t0<1000){
    if(client.available()){ char ch=client.read();
      if(ch=='\r') continue;
      if(ch=='\n'){
        if(first){ int s1=cur.indexOf(' '),s2=cur.indexOf(' ',s1+1);
          if(s1>=0&&s2>s1){ method=cur.substring(0,s1); path=cur.substring(s1+1,s2); } first=false; }
        else if(cur.length()==0) break;                       // end of headers
        else { String l=cur; l.toLowerCase();
          if(l.startsWith("authorization: ")) auth=cur.substring(15);
          else if(l.startsWith("content-length: ")) clen=cur.substring(16).toInt();
          else if(l.startsWith("x-sauna:")) hdr=true; }
        cur=""; }
      else if(cur.length()<512) cur+=ch; } }                  // cap line length (no RAM exhaustion)
  if(clen>512) clen=512;
  t0=millis(); while(client.connected() && (int)body.length()<clen && millis()-t0<1000){ if(client.available()) body+=(char)client.read(); }
  if(!authOK(auth)) sendErr(client,"401 Unauthorized");
  else route(client,method,path,body,hdr);
  delay(2); client.stop();
}

// ---- WiFi: retry the join until it works, log status every 10 s ----
// Nothing here may wait forever: a join that hangs (seen once right after an update
// over Wi-Fi: sketch running, module never back on the network until a power cycle)
// would leave the board unreachable with nobody at the sauna to notice. Each round is
// bounded (~35 s); every 3rd failed round soft-resets the module's Wi-Fi, and after 6
// (~4 min) the module is restarted and the board reboots, which is what a power cycle does.
uint32_t lastWifiLog=0;
bool wifiUp(){ return WiFi.status()==WL_CONNECTED && WiFi.localIP()!=IPAddress(0,0,0,0); }
void wifiHardRecover(){
  Serial.println("\nWiFi: restarting the module and the board");
  std::string res; modem.write(std::string(PROMPT(_RESET)), res, "%s", CMD(_RESET));
  delay(3000); NVIC_SystemReset();
}
void wifiConnect(){
  Serial.print("Connecting to "); Serial.println(SSID);
  for(int attempt=1;;attempt++){
    WiFi.begin(SSID,PASS);
    for(int i=0;i<40&&!wifiUp();i++){ delay(500); Serial.print('.'); }   // join + address, 20 s
    if(wifiUp()) break;
    Serial.print("\nWiFi attempt "); Serial.print(attempt); Serial.print(" failed, status="); Serial.println(WiFi.status());
    if(attempt>=6) wifiHardRecover();
    if(attempt%3==0) WiFi.end(); else WiFi.disconnect();
    delay(2000);
  }
  Serial.print("\nOpen http://"); Serial.println(WiFi.localIP());
}

// ================= SERIAL LEARN LOG =================
uint32_t lastLog=0;
void learnLog(){
  if(millis()-lastLog<1000) return; lastLog=millis();
  Serial.print("frames="); Serial.print(frameCount); Serial.print(" raw=");
  Serial.print(rawHex()); Serial.print(" digits=");
  for(int i=0;i<8;i++){ int d=digitAt(i); Serial.print(d==10?'_':(d<0?'?':(char)('0'+d))); }
  Serial.print(" key="); if(lastKeyAddr==255) Serial.print('-'); else { Serial.print(lastKeyAddr); Serial.print('@'); Serial.print(millis()-lastKeyMs); Serial.print("ms"); }
  Serial.print(" T="); Serial.print(gTemp); Serial.print(" R="); Serial.print(gTimer); Serial.println();
}

void setup(){
  Serial.begin(115200);
  pinMode(PIN_SEL0,INPUT); pinMode(PIN_SEL1,INPUT); pinMode(PIN_SEL2,INPUT); pinMode(PIN_EN,INPUT); pinMode(PIN_KEY,INPUT);
  for(int i=0;i<8;i++){ frame[i]=0; frameMs[i]=0; frameUs[i]=0; frameUsMax[i]=0; keySeen[i]=0; cand[i]=0; candN[i]=0; }
  M_SEL0=pinMask(PIN_SEL0); M_SEL1=pinMask(PIN_SEL1); M_SEL2=pinMask(PIN_SEL2); M_EN=pinMask(PIN_EN); M_KEY=pinMask(PIN_KEY);
  if(pinPort(PIN_SEL0)!=1||pinPort(PIN_SEL1)!=1||pinPort(PIN_SEL2)!=1||pinPort(PIN_EN)!=1||pinPort(PIN_KEY)!=1)
    Serial.println("ERROR: panel pins must all be on RA4M1 port 1 (D2..D7 on the UNO R4 WiFi)");
  R_PORT1->PODR &= (uint16_t)~M_KEY;   // key pin's output latch = LOW; keyDrive() only flips its direction
  loadCfg();
  pinMode(PIN_LAMP_R,INPUT_PULLUP); pinMode(PIN_LAMP_H,INPUT_PULLUP); lampWired = EEPROM.read(LAMP_EE)==LAMP_MAGIC;
  matrix.begin(); clearFB(); render();
  wifiConnect();
  fwVer = WiFi.firmwareVersion();
  Serial.print(BUILD); Serial.print("  wifi-fw="); Serial.println(fwVer);
  server.begin();
}

void loop(){
  capture(8000);                      // sniff the panel for 8 ms, then service everything else
  refreshState();
  lampPoll();
  handleClient();
  if(otaUrl.length()) runOta();       // returns only on failure
  if(mqtt.connected()) mqtt.loop();
  else if(cfg.server[0] && millis()-lastMqttTry>5000){ lastMqttTry=millis(); mqttConnect(); }
  // every 3 s, and at once when power or the light changes (a press on the panel itself)
  if(mqtt.connected() && (millis()-lastPub>3000 || gRunning!=pubRunning || lightOn!=pubLight || lampRed!=pubRed)){ lastPub=millis(); publishState(); }
  if(millis()-lastSwap>3000){ lastSwap=millis(); showTemp=!showTemp; }
  if(millis()-lastRender>50){ lastRender=millis(); render(); }
  learnLog();
  if(millis()-lastWifiLog>10000){ lastWifiLog=millis();
    Serial.print("wifi="); Serial.print(WiFi.status()==WL_CONNECTED?"up ":"DOWN "); Serial.print(WiFi.localIP());
    Serial.print(" mqtt="); Serial.println(mqtt.connected()?"connected":"not connected");
    if(WiFi.status()!=WL_CONNECTED){ wifiConnect(); server.begin(); } }
}
