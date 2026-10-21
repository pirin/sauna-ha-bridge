# L001B-K panel protocol — measured values

Measured in October 2026 on a 2012 Dynamic / Golden Designs / Maxxus infrared
cabin with the L001B-K panel board, using the sketch's learn mode.

## Ribbon (panel side, traced by continuity)

| Wire | Role | Panel connection |
|---|---|---|
| 1 | digit select A0 | 74HC138 pin 1 |
| 2 | digit select A1 **and** 74HC164 serial data | 138 pin 2; 164 pins 1+2 via 1 kΩ |
| 3 | digit select A2 **and** 74HC164 clock | 138 pin 3; 164 pin 8 |
| 4 | `/E1` enable (high = display blanked, lines act as a serial port) | 138 pin 4 |
| 5 | GND | 138 pins 5 + 8 |
| 6 | +5 V (HC logic; no regulator on the panel) | 138 pin 16; 164 pin 9 |
| 7 | key return (diode-OR of the buttons, via 1 kΩ) | 1N4148 diode common |

## Timing

| What | Measured |
|---|---|
| Lit digit slot (`/E1` low) | ≈ 2.56 ms |
| Shift burst (8 clocks while `/E1` high) | ≈ 130 µs max |
| Key-scan-only slots (addresses 0–2) | ≤ 19 µs |
| Frames per second | ≈ 1160 |

The key-scan slots are the reason injection must **pre-drive** the key line while
the address lines settle, before `/E1` drops: 19 µs is too short to react to.

## Segment map

Segments are active-low (164 output low = segment lit). Bit index in the latched
byte (bit 0 = Q0, the last bit shifted in):

| a | b | c | d | e | f | g | dp |
|---|---|---|---|---|---|---|---|
| 5 | 4 | 3 | 1 | 2 | 6 | 7 | 0 |

A blank digit reads `0xFF`.

## Digit addresses

| Address | Content |
|---|---|
| 0–2 | key scan only (no digit) |
| 3 | timer ones (minutes) |
| 4 | timer tens |
| 5 | temperature ones (°C) |
| 6 | temperature tens |
| 7 | LED row — bit 0 = HEAT. The POWER LED is not in the frames. |

## Buttons by scan address

| Address | Button |
|---|---|
| 0 | TIME DOWN |
| 1 | TIME UP |
| 2 | TEMP DOWN |
| 3 | TEMP UP |
| 4 | LIGHT |
| 5 | LIGHT COLOR (white / red) |
| 6 | — |
| 7 | POWER |

## Behaviour

- Standby: every byte `0xFF`, frames keep coming (the box never stops scanning).
- After a TEMP press the temperature digits blink the setpoint for ~6 s (blank
  phases read `0xFF`); the first press only reveals the setpoint, presses within
  the window change it. Setpoint seen between 30 and 60 °C.
- TIME UP rounds up to the next 5 minutes; the timer counts down in minutes.
- HEAT goes off when the setpoint drops below the cabin temperature.
