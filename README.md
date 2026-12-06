# sauna-ha-bridge

Home Assistant integration for an infrared sauna whose control panel is a **dumb
LED/button board (L001B-K)** — a 74HC164 shift register and a 74HC138 decoder, no
microcontroller, no UART. An **Arduino UNO R4 WiFi** taps the 7-wire ribbon between
the panel and the power box, reconstructs what the panel displays, "presses" the
panel buttons electrically, and bridges both to MQTT with Home Assistant
auto-discovery.

No cloud, no cutting the loop: the Arduino sits alongside the original panel, which
keeps working exactly as before.

<p align="center">
  <img src="img/panel.jpg" alt="The sauna control panel: timer and temperature displays, heat and power LEDs, light, colour, power and up/down buttons" width="520">
  <img src="img/installed.jpg" alt="The Arduino in its cover under the bench, tapping the panel ribbon through an inline splitter" width="420">
</p>

Tested on a 2012 Dynamic / Golden Designs / Maxxus family cabin (panel board
L001B-K). Other cabins with the same panel family should work; a different panel
needs the map re-measured (see [Porting to another panel](#porting-to-another-panel)).

## Features

- Live **temperature**, **timer** and **heater on/off** read from the panel
- Control **power**, **setpoint**, **timer**, **light** and **light colour** from
  Home Assistant or from the board's built-in web page
- Optional **lamp wires**: two wires from the lamp board make the light's state
  (off / white / red) measured instead of guessed, and a command is repeated
  until the lamp follows
- **MQTT auto-discovery** — the entities appear in Home Assistant by themselves
- Broker address and credentials entered on the web page, stored in EEPROM
- Temperature and timer show **unavailable** while the sauna is in standby
- Onboard 12×8 LED matrix shows the temperature, "OFF" in standby, two dots while
  no frames arrive
- Learn mode (`/learn`) for mapping a different panel

## How the panel works

The power box drives the panel over seven wires. Every ~2.5 ms it:

1. raises wire 4 (`/E1`), which blanks the display,
2. clocks 8 segment bits into the 74HC164 (data on wire 2, rising edges on wire 3),
3. leaves wires 1–3 at the 3-bit digit address,
4. drops wire 4 — the selected digit lights with the shifted pattern.

While wire 4 is low the 74HC138 output for that address is also low, and a pressed
button pulls wire 7 low through its diode. So **a key press is just wire 7 low while
the button's address is selected**, which the Arduino can do with one GPIO.

The sketch samples all five signal lines in one read of the RA4M1 port register
(`attachInterrupt` was too slow for the bit-banged clock), mimics the 164 and the
138, masks interrupts during the ~130 µs shift burst, and accepts a frame once it
has repeated three times. Measured details are in [docs/protocol.md](docs/protocol.md).

## Hardware

- Arduino UNO R4 WiFi (5 V logic — connects directly to the panel's 5 V lines)
- An inline pass-through for the panel ribbon so nothing is cut. On this sauna the
  ribbon uses a **JST-SM 2.5 mm 7-pin** connector: one male and one female JST-SM
  housing make a custom patch cable that plugs in between panel and box, with each
  wire branched off to the Arduino
- 12 V for the Arduino's barrel jack (see [Powering](#powering))
- Optional lamp wires: the lamp board's **R** pad → diode → D9 and **H** pad →
  diode → D8, cathode (stripe) towards the lamp. On this lamp board (SH-LED48A:
  common +12 V, pads H R G B) R is at 0 V whenever a light is on and H only with
  the red light
- Optional 3D-printed cover: [hardware/sauna_arduino_cover.3mf](hardware/sauna_arduino_cover.3mf)

### Wiring

| Ribbon wire | Panel signal | Arduino |
|---|---|---|
| 1 | digit select A0 (138 pin 1) | D4 |
| 2 | digit select A1 **and** 164 serial data | D5 |
| 3 | digit select A2 **and** 164 clock | D2 |
| 4 | `/E1` enable (high = blank + shift, low = digit lit, keys scanned) | D3 |
| 5 | GND | GND — **connect first** |
| 6 | +5 V from the box | **not connected** (see Powering) |
| 7 | key return (diode-OR of the buttons) | D6 |

```mermaid
flowchart LR
    BOX[Power box] ===|7-wire ribbon| TAP((inline tap))
    TAP === PANEL[Control panel L001B-K<br/>74HC164 + 74HC138]
    TAP -- "1  A0" --> D4
    TAP -- "2  A1 + data" --> D5
    TAP -- "3  A2 + clock" --> D2
    TAP -- "4  /E1" --> D3
    TAP -- "5  GND" --> GND
    TAP -- "7  key return" --> D6
    subgraph R4[Arduino UNO R4 WiFi]
        D4
        D5
        D2
        D3
        GND
        D6
    end
    PSU[12 V supply already in the sauna] --> R4
    R4 -. Wi-Fi / MQTT .-> HA[Home Assistant]
```

Identify the wires by continuity to the panel's chips rather than by colour; the
table lists the chip pins. D2–D6 must stay as they are (the sketch reads them as
one port register); D6 is an input except during an injected press.

The tap on this build: the panel ribbon passes straight through an inline
connector and each wire is branched off to the Arduino. Wire colours are those of
the splitter, not of the sauna's own ribbon.

<p align="center">
  <img src="img/connector.jpg" alt="The inline connector with the seven wires numbered: 7 key return, 6 unused +5 V, 5 GND (purple), 4 /E1, 3 A2+clock, 2 A1+data, 1 A0" width="520">
  <img src="img/arduino.jpg" alt="The Arduino UNO R4 WiFi with the tap wires on D2–D6 and GND" width="520">
</p>

### Powering

This build powers the Arduino through its barrel jack from the **12 V supply
already present in the sauna's wiring** (the lighting / accessory feed), so no
extra adapter runs into the cabin. The barrel jack is regulated on the board, which
makes it the clean option; USB from a wall adapter works just as well.

Wire 6 of the ribbon is the box's own 5 V logic supply with unknown headroom, and
the R4 WiFi draws 100–150 mA with 300 mA bursts, so it is left untouched. If you
do want to use it, feed it into the **5V pin** only (never VIN), never together
with another supply, and measure the box's regulator first.

## Software

### 1. Credentials

Wi-Fi name, Wi-Fi key and the web-page login are compiled in from a header that
git ignores:

```bash
cp sauna_ha_bridge/arduino_secrets.h.example sauna_ha_bridge/arduino_secrets.h
# then edit the three values
```

The build fails with a clear message if the header is missing. Never commit it —
the included pre-commit hook refuses to (`git config core.hooksPath .githooks`).

### 2. Build and flash

With [arduino-cli](https://arduino.github.io/arduino-cli/):

```bash
arduino-cli core install arduino:renesas_uno
arduino-cli lib install PubSubClient
arduino-cli compile --fqbn arduino:renesas_uno:unor4wifi sauna_ha_bridge
arduino-cli board list                      # find the /dev/… port
arduino-cli upload -p <port> --fqbn arduino:renesas_uno:unor4wifi sauna_ha_bridge
arduino-cli monitor -p <port> -c baudrate=115200
```

The Arduino IDE works too: open the sketch folder, select "Arduino UNO R4 WiFi",
install the PubSubClient library. The serial monitor prints the board's IP once it
is on Wi-Fi.

### 3. Later updates over Wi-Fi

Once a sketch with `/ota` is on the board (the first flash is always USB), new
builds go over Wi-Fi:

```bash
tools/ota_deploy.py --board <board-ip>      # or SAUNA_BOARD=<board-ip>
```

It compiles, packs the image (Arduino's `.ota` format: LZSS + CRC header), checks
the sauna is in standby, serves the image from your machine, asks the board to
fetch it, and waits until `/status` reports the new build id. One JSON line, exit
0 on success. The board's Wi-Fi module does the download, CRC check and reflash,
which takes about a minute; a failed download or check leaves the running sketch
untouched and shows up in `/status` (`ota`, `otaerr`).

- Needs Wi-Fi module firmware **0.3.0 or newer** (`fw` in `/status`).
- The board only fetches from the address the request came from, and only in
  standby (HTTP 409 while the sauna is on).
- There is no rollback: a build that boots but never joins Wi-Fi needs USB again.
- After an update the Wi-Fi module occasionally fails to rejoin (the LED matrix
  stays on two dots). The sketch bounds every join attempt, soft-resets the module
  after three failures and restarts module and board after six (about 4 minutes);
  a power cycle does the same at once.

### 4. Connect to your broker

Open `http://<board-ip>/` (any username, the web-page login). Enter the MQTT
broker host, port and user, click Save. The device **Sauna** appears in Home
Assistant under Settings → Devices (MQTT integration with discovery enabled).

## Home Assistant entities

| Entity | Type | Notes |
|---|---|---|
| Power | switch | "on" is derived from the display being lit |
| Temperature | sensor (°C) | unavailable in standby |
| Setpoint | number 30–65 | stepped with TEMP ± presses; updates when changed |
| Timer | number 0–60 min | stepped with TIME ± presses; unavailable in standby |
| Heating | binary sensor | the panel's HEAT indicator |
| Light | light | read from the lamp wires when fitted; otherwise state = last command (the panel has no light indicator) |
| Light color state | sensor | `off` / `white` / `red`, only with the lamp wires fitted; `red` may have white lit as well |
| Light color | button | presses COLOR: switches the red light on and off |
| Panel raw frame | diagnostic sensor | the 8 latched bytes |

### MQTT topics

State: `sauna/temp`, `sauna/set`, `sauna/timer`, `sauna/heat`, `sauna/power`,
`sauna/light`, `sauna/color`, `sauna/raw`; availability `sauna/avail` (board online) and
`sauna/live` (sauna running). Commands: `sauna/power/set`, `sauna/set/set`,
`sauna/timer/set`, `sauna/light/set` (`ON`/`OFF`), `sauna/color/set`.

### Web API

`GET /status` and `GET /learn` return JSON. Everything that changes state is a
`POST` with an `X-Sauna: 1` header (so a foreign web page cannot trigger it):
`/power_on`, `/power_off`, `/temp_up`, `/temp_down`, `/timer_up`, `/timer_down`,
`/light_on`, `/light_off`, `/color`, `/lamp_forget`, `/lampdiag`, `/press` (`addr=0..7`, raw scan address),
`/keytest` (drives the key line and reads it back), `/savecfg`, `/ota`
(`port=…&file=…`, see "Later updates over Wi-Fi").

```bash
curl -u x:<web login> http://<ip>/status
curl -u x:<web login> -X POST -H 'X-Sauna: 1' -d '' http://<ip>/temp_up
```

## Panel quirks worth knowing

- After a TEMP press the temperature digits **blink the setpoint** for ~6 s; the
  first press only shows it, presses inside the window change it. The sketch
  handles the window; HA's setpoint updates when it is changed, not continuously.
- TIME UP rounds the timer up to the next 5 minutes.
- The POWER LED is not driven through the shift register, so "on" means "display
  lit". Standby blanks everything. The display lags a POWER press (and standby is
  only recognised after 1.5 s dark), so a power command reports its target at once
  and then waits up to 6 s for the display to agree.
- The setpoint and timer ranges are only bounds for the stepping loops; the
  panel's own limits win (a loop stops when a press changes nothing twice).

## Porting to another panel

The map at the top of the sketch (segment bits, digit addresses, button addresses)
was measured on an L001B-K. For a different clock/data panel:

1. Flash as is and open `http://<ip>/learn` while the display shows known digits.
2. Feed the raw bytes to `tools/segmap_solver.py` to solve the segment-to-bit map.
3. Match addresses to digits from the serial log's `digits=` string.
4. Press each panel button once; `/learn` shows the address it answered on.
5. Verify with the inject buttons on the learn card, then fill in `PANEL MAP`.

Panels that talk UART (e.g. the JCKZ-03 box) are a different beast — see the
upstream project below.

## Credits and license

The MQTT / web / discovery shell started from
[jeroenvdd/supersauna-homeassistant](https://github.com/jeroenvdd/supersauna-homeassistant)
(MIT), which targets a UART-based panel; its README is kept in
[docs/UPSTREAM_README.md](docs/UPSTREAM_README.md). The panel protocol analysis,
polled capture, key injection and map in this repository are new.

MIT — see [LICENSE](LICENSE).
