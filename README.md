# Cardputer Alarm

Simple home alarm on an **M5Stack Cardputer ADV**: a PIR detects motion, an ultrasonic
sensor confirms it (distance change), and an alert goes to the iPhone via **Pushover**
(emergency priority – repeats until acknowledged).

## Hardware

| Part | Notes |
|---|---|
| M5Stack Cardputer ADV | ESP32-S3, Wi-Fi, keyboard, screen, speaker |
| DFRobot Gravity PIR V1.0 (SEN0171) | 3.3–5 V supply, 3 V digital output, ~2–3 s hold, PH2.0-3 plug |
| HY-SRF05 ultrasonic | **5 V only**, Echo outputs 5 V → needs divider |
| Resistors | 10 kΩ + 20 kΩ (20 kΩ = two 10 kΩ in series) |

## Wiring

![Wiring](wiring.svg)

Everything on the **EXT 2.54-14P** header (official M5Stack Cardputer-Adv pinout, Grove unused):

| Left | | Right | |
|---|---|---|---|
| 1 · G3 | – | 2 · 5VIN | – (input, don't use) |
| 3 · G4 | **PIR SIG** | 4 · GND | **GND (shared)** |
| 5 · G6 | **SRF05 Echo** (via divider) | 6 · 5VOUT | **5V (shared)** |
| 7 · G40 | – (SD) | 8 · G8 | – (I2C) |
| 9 · G14 | – (SD) | 10 · G9 | – (I2C) |
| 11 · G39 | – (SD) | 12 · G13 | – |
| 13 · G5 | **SRF05 Trig** | 14 · G15 | – |

```
DFRobot PIR (PH2.0 plug -> jumper wires)
  red   (VCC) ── pin 6 (5VOUT)   shared
  black (GND) ── pin 4 (GND)     shared
  green (SIG) ── pin 3 (G4)      output is 3 V, safe

HY-SRF05
  Vcc  ── pin 6  (5VOUT)         shared
  GND  ── pin 4  (GND)           shared
  Trig ── pin 13 (G5)            direct, 3.3 V is enough
  Echo ── 10k ──┬── pin 5 (G6)
                └── 20k ── GND   5 V -> ~3.3 V
  OUT  ── not connected          (mode pin, internal pull-up)
```

The header has one 5V output and one GND: join both sensors' VCC on pin 6, and both
GNDs plus the 20k resistor on pin 4 (mini breadboard, Wago or twisted + heat-shrink).
The PIR runs fine on 5V – its output stays at 3V.

Keep the Cardputer on USB power for permanent use – the internal battery won't last.

## Setup

1. Arduino IDE → install **M5Stack** board package and **M5Cardputer** library, select the M5Cardputer board.
2. `cp CardputerAlarm/secrets.h.example CardputerAlarm/secrets.h` and fill in Wi-Fi, Pushover token/user and PIN.
3. Pushover: pushover.net → *Your Applications* → *Create an Application/API Token* (e.g. "Cardputer Alarm") → use that token as `PO_TOKEN`. `PO_USER` is your user key (top of the dashboard); for several people use comma-separated keys or a group key.
4. Open `CardputerAlarm/CardputerAlarm.ino`, flash.

## Usage

| State | What happens |
|---|---|
| DISARMED | Type PIN + Enter to arm |
| ARMING | 60 s exit delay (also PIR warm-up), then baseline distance is measured |
| ARMED | PIR high + distance change > 25 cm → ENTRY |
| ENTRY | 20 s to type PIN, beeps every second |
| ALARM | Pushover emergency alert + local siren until PIN entered |

PIN + Enter disarms at any time; `Del` = backspace. While disarmed, `S` toggles mute and
`U` toggles the ultrasonic sensor (off = PIR alone triggers; distance shows `OFF`). Both
settings are saved in flash. After disarming an alarm a
"disarmed" notification is sent.

Tunables at the top of the sketch: `EXIT_DELAY_MS`, `ENTRY_DELAY_MS` (0 = instant),
`SONAR_DELTA_CM`, `USE_SONAR` / `LOCAL_SIREN` (first-boot defaults; `U` / `S` change them later).

## Troubleshooting

- **Dist shows `--`** – check Echo divider and 5 V supply; or press `U` (while disarmed) to run PIR only.
- **PIR never 1** – check green wire is on EXT pin 3 (G4) and red on pin 6 (5VOUT).
- **No push** – check Wi-Fi status on screen, token/user in `secrets.h`; failed sends retry every 10 s.
