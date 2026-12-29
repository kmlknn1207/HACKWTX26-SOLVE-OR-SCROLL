# Attention Buzzer (Freenove ESP32-S3 WROOM)

A standalone version of `src/gaze/useAttentionDetector.ts` for the ESP32-S3. The board's camera watches your face, and a buzzer beeps when you look away from the screen for too long.

| State | When | Buzzer |
|---|---|---|
| ATTENTIVE | Face toward screen | silent |
| WARNING | Away for 0.8 s or more | one short low chirp |
| DISTRACTED | Away for 2.5 s or more | beeps until you look back |

## How it differs from the web version

MediaPipe can't run on a microcontroller. This sketch uses Espressif's built-in face detector (ESP-DL), which finds the face and 5 points on it: both eyes, the nose and both mouth corners. From those points it estimates which way your head is turned (left/right and up/down). It counts you as "away" when:
- no face is visible, or
- your head turns more than `YAW_LIMIT` to either side, or
- your head tilts more than `PITCH_LIMIT` up or down.

It can't tell where your eyes are looking or whether they're closed, because 5 points aren't enough for that.

**Calibration:** after boot you'll hear 2 short beeps. Look at your screen normally for 3 seconds. One longer beep means it's ready. Your normal pose is saved as "looking at the screen," so the camera can sit anywhere it can see your face.

## Arduino IDE setup

1. In Boards Manager, install **esp32 by Espressif, version 2.0.17**. Core 3.x removed the face detector, and the sketch will stop with an error if you use it.
2. Under Tools:
   - Board: **ESP32S3 Dev Module**
   - PSRAM: **OPI PSRAM**
   - Flash Size: **8MB**
   - Partition Scheme: **Huge APP (3MB No OTA)**
   - USB CDC On Boot: **Enabled**
3. `BUZZER_PIN` at the top of the sketch is set to **GPIO 14**. Set it to `-1` to silence the buzzer. Other good free pins are **21, 47, 1**. Don't use the camera pins (4–13, 15–18), 19/20 (USB) or 35–37 (PSRAM).
4. Set `BUZZER_PASSIVE` to match your buzzer (see below).
5. Upload, then open Serial Monitor at 115200 to see live yaw/pitch values and state changes.

## Viewing the camera

The board serves a live view at a web address. The video shows a box around your face, dots on the 5 points it tracks, and the current state with yaw/pitch numbers along the top. The box is green when you're attentive, yellow on a warning and red when you're distracted.

- **Your own Wi-Fi:** set `WIFI_SSID` / `WIFI_PASSWORD` at the top of the sketch. It must be a 2.4 GHz network, because the ESP32 can't connect to 5 GHz. After boot, Serial Monitor prints something like `Camera view: http://192.168.1.42/`. Open that address on any device on the same network.
- **No Wi-Fi, or a network it can't join** (common at hackathons): leave `WIFI_SSID` as `""`. The board starts its own hotspot called **AttentionCam** with password **lookatme123**. Join it from your phone or laptop and open **http://192.168.4.1/**.

The board only converts frames to JPEG while a browser is watching, so detection doesn't slow down when no one has the page open.

## Which buzzer do I have?

| | Passive (`BUZZER_PASSIVE 1`) | Active (`BUZZER_PASSIVE 0`) |
|---|---|---|
| Looks like | Green circuit board visible underneath | Sealed bottom, often a sticker on top |
| Test: connect to 3V3 + GND | Silent or a click | Beeps continuously |
| Sound | Different pitches (warning chirp is lower) | One fixed pitch |

If you're not sure which you have, set `BUZZER_PASSIVE` to 1. A passive buzzer won't make any sound if you set it to 0.

## Wiring

A small buzzer can be powered straight from the pin:

```
 BUZZER_PIN ──[100Ω]── (+) buzzer (−) ── GND
```

The 100 Ω resistor is optional, and it keeps the current safely low. For a 3-pin buzzer **module** (`VCC / GND / I/O`), connect VCC → 3V3, GND → GND and I/O → `BUZZER_PIN`.

Some modules are **active-low**: they beep when the pin is LOW, so they would beep all the time and go quiet on an alert. If yours does that with `BUZZER_PASSIVE 0`, wire a bare buzzer as shown above instead.

## Tuning

All the settings are at the top of the sketch:
- `YAW_LIMIT` / `PITCH_LIMIT`: lower values are stricter. Use the Serial Monitor values to find yours.
- `SOFT_MS` / `HARD_MS`: how long you can look away before the warning and before the beeping.
- `TONE_ALERT`, `TONE_WARN`, `TONE_INFO`: beep pitches (passive buzzers only).
- `BEEP_ON_MS`, `BEEP_OFF_MS`: the beep rhythm.
