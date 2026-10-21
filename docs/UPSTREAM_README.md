# supersauna-homeassistant

Home Assistant integration for a **SuperSauna** / **InfraPlus** infrared cabin (generic **JCKZ‑03** control box), built by tapping the control panel ↔ power box link and bridging it to MQTT with an **Arduino UNO R4 WiFi**.

No cloud, no cutting the loop — the Arduino sits alongside the original panel, reads live status and injects commands, so the sauna keeps working exactly as before.

## Features

- Live **temperature**, **setpoint** and **timer** read from the sauna
- Control **power**, **light**, **setpoint** and **timer** from HA or a built‑in web page
- **MQTT auto‑discovery** — entities appear in Home Assistant automatically
- MQTT broker credentials configurable from the web page (stored in EEPROM)
- Onboard 12×8 LED matrix shows temperature / timer at a glance

## Hardware

- Sauna with a **JCKZ‑03 / SF‑1518** control box (JieLi‑based)
- **Arduino UNO R4 WiFi** (5 V logic — connects directly to the sauna's 5 V data lines)
- 3 wires into the panel↔box ribbon

## Wiring

The panel connects to the box with a 7‑pin ribbon (JST‑XH 2.54). Identify each pin by **measurement**, not by colour (colours vary per build):

| Pin | Measures | Role | Connect to Arduino |
|-----|----------|------|--------------------|
| 3 | 0 V (supply return) | **GND** | **GND** |
| 4 | ~12 V | +12 V supply | barrel jack / VIN only — see Powering (**never a GPIO**) |
| 6 | ~5 V, toggling | data — **commands** (panel → box) | **D1** (Serial1 TX) |
| 7 | ~5 V, toggling | data — **status** (box → panel) | **D0** (Serial1 RX) |

Pins 1, 2 and 5 are not used for this integration.

So only three wires go to the Arduino: **pin 3 → GND, pin 7 → D0, pin 6 → D1.**

How to identify them: pins **3 and 4 are the supply pair** — you read ~12 V across them; the 0 V side (pin 3) is your ground. The **two data pins** read ~5 V and toggle — the **status** line streams `x … z` frames continuously (→ D0), the **command** line stays quiet and only bursts when a panel button is pressed (→ D1).

<img width="1471" height="952" alt="image" src="https://github.com/user-attachments/assets/1faf19a8-bb6e-452d-b750-f4031e0ddde3" />
this  is how I just split the connector, I measure the molex to get the exact type and provide a male to female splitter.

> Connect **+12 V** (pin 4) only to the barrel jack / VIN — **never to a GPIO or the 5 V pin.**

Leave the original panel plugged in. Tap the ribbon with an inline pass‑through (e.g. a 6S JST‑XH balance extension).

<img width="955" height="1273" alt="image" src="https://github.com/user-attachments/assets/a6a86782-e838-433b-9404-d1394417dad0" />


## Powering

For a permanent install the Arduino can run straight off the sauna's own 12 V — no separate USB supply needed:

- **Pin 4 (+12 V) → barrel jack centre (or VIN), pin 3 (GND) → barrel jack sleeve.** The R4's jack feeds the onboard regulator, which accepts 12 V fine.
- Pin 3 is then both the power ground and the signal ground — one shared reference, which is what the data lines need.

> 12 V goes **only** to the barrel jack / VIN — **never** to a GPIO or the 5 V pin. During development, plain USB power is fine.

## Protocol

Two independent 5 V UART lines at **9600 baud**, ASCII framed.

**Status** (pin 7, box → panel), frame `x … z`:

| Field | Bytes (from `x`) | Encoding |
|-------|------------------|----------|
| actual temperature | 5–6 | 2 hex digits (ASCII) → °C |
| timer remaining | 7–8 | 2 hex digits → minutes |
| setpoint | 9–10 | 2 hex digits → °C |
| running state | 1–3 | `off` = running, `fff` = standby |

**Commands** (pin 6, panel → box), frame `X … Z` (uppercase hex):

| Action | Frame |
|--------|-------|
| Light ON / OFF | `58 4C 4D 4F 4E 5A` / `58 4C 4D 4F 46 5A` |
| Power ON / OFF | `58 53 57 4F 4E 5A` / `58 53 57 4F 46 5A` |
| Set temp = N°C | `58 54 31 <hex(N)> 5A` |
| Set timer = N min | `58 54 4D <hex(N)> 5A` |

Setpoint and timer buttons send the **absolute** target value, not a step.

## Home Assistant entities

Auto‑discovered under one device (**Sauna**):

- Temperature — `sensor`
- Light — `light`
- Power — `switch`
- Setpoint — `number` (20–70 °C)
- Timer — `number` (0–90 min, step 5)

## Setup

1. Install the **PubSubClient** library (Arduino IDE → Library Manager).
2. Select board **Arduino UNO R4 WiFi**.
3. Set your WiFi SSID / password at the top of the sketch and flash.
4. Open the Serial Monitor (115200) to find the assigned IP, browse to it, and enter your MQTT broker details.

## Current Look and feel:
<img width="479" height="988" alt="image" src="https://github.com/user-attachments/assets/2d8939ef-ffe8-4866-8194-0a0161ed62c4" />
<img width="866" height="563" alt="image" src="https://github.com/user-attachments/assets/28ee242c-4bfc-4517-81da-76a1b8eeb268" />

  Added a 3D printed cover:
  <img width="1513" height="1168" alt="image" src="https://github.com/user-attachments/assets/d95bf396-8362-4504-a7ba-94bba48a1edf" />
  embossed text was added in slicer so its not in the original file, diamond patern is just from buildplate. (printed in ABS-GF)
  <img width="1084" height="792" alt="image" src="https://github.com/user-attachments/assets/42427855-0547-4609-ac81-8f5d998df040" />
  Room to read led matrix, 4 3M bolts (in arduino plate these self-tap or use 2M with nut)
  Room for Power, USB-C and the RX and TX wire


## Notes

- Light state in HA reflects the **last commanded** state (the status stream has no light bit); all other values are read live.
- HA has no "sauna" domain, so power is a `switch` and setpoint/timer are `number` entities.

## Disclaimer

This project involves mains‑adjacent equipment and reverse‑engineered signalling. Work on the low‑voltage side only, keep the original controller's over‑temperature protection intact. Use at your own risk.
