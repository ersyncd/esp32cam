# EchoCam — ESP32-CAM live view

**An AI-Thinker ESP32-CAM whose live-view dashboard lives inside its own firmware.**

One `pio run -t upload` flashes the camera firmware *and* the web app: the Svelte build is gzipped into a
generated header, so there is no filesystem partition and no second upload step. Frames travel over a
WebSocket the browser acknowledges frame by frame, which keeps the stream alive on a link that carries
1–3 Mbit/s instead of filling the queue and falling behind.

![ESP32](https://img.shields.io/badge/ESP32-CAM-AI--Thinker-E7352C?logo=espressif&logoColor=white)
![PlatformIO](https://img.shields.io/badge/PlatformIO-Arduino-F5822B?logo=platformio&logoColor=white)
![Svelte](https://img.shields.io/badge/Svelte-5-FF3E00?logo=svelte&logoColor=white)
![Vite](https://img.shields.io/badge/Vite-8-646CFF?logo=vite&logoColor=white)
![Tailwind CSS](https://img.shields.io/badge/Tailwind-4-38BDF8?logo=tailwindcss&logoColor=white)

```mermaid
flowchart LR
  UI["Browser: Svelte UI"] -->|"GET /api/status · POST /api/config"| H["PsychicHttp :80"]
  H -->|"gzipped UI from flash"| UI
  C["OV2640 over esp32-camera"] --> T["Stream task"]
  T -->|"12-byte header + JPEG, binary"| W["WebSocket :81"]
  W --> UI
  UI -->|"{ type: ack, seq }"| W
  W -->|"frees a slot in the 1/2/4/8 window"| T
```

## Features

**Live view**

- Binary WebSocket stream on port 81. Every frame is a packed 12-byte header (`magic 0x4543484F`, `seq`,
  `captureMs`) followed by the JPEG, so the browser can measure capture-to-paint latency.
- ACK flow control: the browser acks each frame it takes, and the device keeps at most `pendingCap`
  frames in flight. The window is one of 1, 2, 4 or 8.
- Two queue policies: `latest` replaces the oldest queued frame so the picture stays current, `fifo`
  keeps order so nothing is skipped.
- Fullscreen mode that drops the chrome and lets the canvas fill the screen.

**Camera control**

- Seven presets, applied server-side so they land even while the browser is busy decoding: resolution,
  JPEG quality, pacing, gain ceiling, AE level and flash in one tap.
- Manual controls for resolution, JPEG quality, target frame rate, XCLK (8/10/15/20/24 MHz), gain
  ceiling (2X–128X), AE level, brightness, AEC2, AWB/AGC/AEC, mirror and flip.
- Discrete option lists throughout, so nothing needs a slider and every value is reproducible.
- White flash LED on GPIO 4 dimmed through LEDC, 0–100 %, plus a night preset that turns it on.

**Network**

- AP mode is the default: the camera raises its own hotspot and serves the UI at `http://192.168.4.1/`.
- STA mode: scan 2.4 GHz networks from the UI, save credentials to NVS and join a router. mDNS answers as
  `echocam.local` in both modes.
- A failed STA link at boot falls back to the AP, so the device is always reachable.

**Diagnostics**

- `/api/status` reports sent/captured frame counts, both FPS readings, the pending window, every drop
  counter, RSSI, free heap and per-frame timing (`captureUs`, `sendCallUs`, `sendQueueMs`).
- Metric logging behind one ON/OFF switch with a configurable batch size, plus a 128-entry log ring the
  UI reads on demand. With logging off, no background work runs.

## Hardware

| Part | Note |
|---|---|
| AI-Thinker ESP32-CAM | OV2640 sensor, 4 MB PSRAM required (`BOARD_HAS_PSRAM`) |
| USB-TTL adapter | 3.3 V, wired to the board's UART pins for flashing |
| Optional | External 2.4 GHz antenna for range, and a heatsink if you run 24 MHz XCLK for hours |

The white LED is GPIO 4 and the red status LED is GPIO 33, wired active LOW.

## Quick start

```bash
git clone git@github.com:ersyncd/esp32cam.git
cd esp32cam
cp src/secrets.h.example src/secrets.h   # hotspot name + password
pio run -t upload                        # builds the UI, embeds it, flashes the firmware
pio device monitor -b 115200             # boot log, Wi-Fi state, per-second metrics
```

Then join the Wi-Fi network from `src/secrets.h` and open `http://192.168.4.1/` or `http://echocam.local/`.

Without `src/secrets.h` the firmware still builds and boots into the hotspot using the placeholder
credentials, which is enough to look at the interface on real hardware.

Working on the UI alone:

```bash
cd web
pnpm install
pnpm dev        # Vite dev server against the device over the network
pnpm build      # writes dist/, which the PlatformIO pre-build script embeds
```

`scripts/build_frontend.py` runs before every build: it builds `web/` and regenerates
`src/svelteesp32.h`, skipping the work when `dist/` is already current.

## Presets

Frame rates below were measured on one AI-Thinker board over its own AP at roughly −70 dBm. That link
tops out around 2.7 Mbit/s, so **frame size decides throughput, not the FPS target**.

| Preset | Resolution | Quality | Target FPS | Frames sent | JPEG | Drops |
|---|---|---|---|---|---|---|
| `tiny` | QQVGA 160×120 | 12 | 60 | 57.5 fps | 3.0 KB | 18 |
| `dim` | QVGA 320×240 | 20 | 60 | 48.2 fps | 3.1 KB | 47 |
| `middle` | HVGA 480×320 | 20 | 30 | 22.8 fps | 8.0 KB | 6 |
| `bright` | QVGA 320×240 | 20 | 60 | 28.7 fps | 6.9 KB | 170 |
| `smooth` | QVGA 320×240 | 20 | 60 | 19.4 fps | 6.0 KB | 150 |
| `night` | QVGA 320×240 + flash | 20 | 60 | 19.2 fps | 8.0 KB | 160 |
| `sharp` | VGA 640×480 | 20 | 30 | 11.5 fps | 17.0 KB | 68 |

Defaults (`60` FPS pacing, quality `12`, QVGA, window `8`) mirror the `tiny`/`smooth` sweet spot.

## HTTP API

| Method | Path | Purpose |
|---|---|---|
| GET | `/api/status` | Counters, FPS, heap, RSSI, timing, current preset |
| GET | `/api/config` | Full configuration, including the option lists the UI renders |
| POST | `/api/config` | Patch any config field; camera restarts only when the frame size changes |
| POST | `/api/preset` | Apply a preset by id |
| POST | `/api/camera/defaults` | Restore the sensor defaults |
| POST | `/api/flash` | Flash LED level, `0`–`100` % |
| GET | `/api/wifi/scan` | Nearby 2.4 GHz networks with RSSI |
| POST | `/api/wifi/connect` | Save credentials and join a router |
| POST | `/api/logging` | Toggle logging and set the metric batch size |
| GET | `/api/logs` | Read the log ring; `/api/logs/clear` empties it |
| POST | `/api/metrics` | Read the folded metric sample |
| POST | `/api/reboot`, `/api/factory-reset` | Restart, or clear NVS and restart |

## Tuning notes

Measured on this board, kept here because they explain the defaults:

- **Brightness comes from `ae_level` and AEC2.** Each `ae_level` step moves mean luma by about 30, and
  AEC2 adds about 31 on top. AE level +2 with AEC2 reads 129, the brightest this sensor goes before
  highlights clip.
- **The gain ceiling is not a brightness knob.** It bounds AGC, and the driver default of 2X leaves a dim
  room dark, so the default here is 32X.
- **Auto AWB/AGC/AEC stay on.** With them off, the same scene reads a mean luma of 22 with a third of the
  pixels near black; with them on it reads 65.
- **The flash shrinks frames instead of brightening them.** With AEC on, the LED cuts exposure, so mean
  luma barely moves (70.9 → 70.7) while the JPEG shrinks from 5.4 KB to 5.0 KB and throughput rises from
  26.6 to 46.8 fps.
- **XCLK 24 MHz roughly halves capture time** and lifts the QVGA ceiling to the 60 FPS pacing limit. The
  camera falls back to 20 MHz on a board that cannot lock there.
- **The ACK window is the pacing limit.** At a full window the device sits at `pending 8/8` while the
  sensor captures far more than the link carries, so the phone's ack cadence decides the send rate.

## Project layout

```
src/main.cpp              firmware: camera, stream task, HTTP/WebSocket API, presets
src/secrets.h.example     template for the git-ignored src/secrets.h
src/svelteesp32.h         generated: the gzipped UI as a C++ header
web/src/App.svelte        the dashboard (Svelte 5, Tailwind 4)
web/dist/                 Vite output, embedded on the next firmware build
scripts/build_frontend.py PlatformIO pre-build hook: pnpm build + svelteesp32
platformio.ini            env:esp32cam, espressif32 + arduino, PSRAM flags
```

## License

No license file yet, so all rights are reserved by default. Open an issue if you want to reuse this.
