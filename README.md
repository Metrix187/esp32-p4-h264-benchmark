# esp32-p4-h264-benchmark

![Status: Reference](https://img.shields.io/badge/status-reference-blue)
[![License: MIT](https://img.shields.io/badge/license-MIT-blue)](LICENSE)
![IDF: 5.5](https://img.shields.io/badge/ESP--IDF-5.5-red)

Real-world benchmark of the hardware H.264 encoder on the **ESP32-P4X-EYE v3.1** (ESP32-P4 SoC rev 3.1, OV2710 2 MP MIPI-CSI camera, 32 MB octal HyperRAM). Wires ISP output directly to the HW encoder and prints FPS, latency, and bitrate every 5 seconds.

---

## Why this exists

Espressif claims 1080p H.264 hardware encoding for the P4, but there was no published benchmark showing real-world FPS, encode latency, and rate-control accuracy with the V4L2 MIPI-CSI pipeline. This project gives you concrete numbers before you design around the chip.

## Verified results — 1920×1080 @ 25 fps, 4 Mbit/s target

```
──── H.264 benchmark (5.0 s window) ────
  resolution        : 1920x1080
  capture  FPS      :  25.00  (126 frames)
  encode   FPS      :  25.00  (126 frames)
  encode   latency  : min=33.27  avg=34.69  max=34.76  ms
  output   bitrate  : 4185.0 kbit/s  (2635905 bytes)
  free  PSRAM       : 19979 KB
─────────────────────────────────────────
```

- Capture FPS == Encode FPS == 25.00 — no dropped frames.
- 34.7 ms avg latency vs 40 ms frame budget — measurable encoder headroom.
- Rate control tracks the 4 Mbit/s target within ~5%.
- Espressif's "1080p H.264 hardware encoding" claim is confirmed on this board.

## Pipeline

```
OV2710 ──MIPI-CSI──▶ ISP (RAW10 → YUV420)
                  ──▶ HW H.264 encoder (esp_h264_enc_hw_*)
                  ──▶ NAL units in PSRAM-resident output buffer
```

Uses `esp_video` V4L2 driver + `esp_h264_enc_hw_*` directly. No legacy `esp32-camera` I2S/DVP code.

## Hardware

Verified on **ESP32-P4X-EYE v3.1** only. Different revisions or boards will likely need pin changes.

| Function | GPIO | Notes |
|----------|------|-------|
| SCCB SCL | 13 | I2C port 1 |
| SCCB SDA | 14 | |
| Sensor XCLK | 11 | 24 MHz |
| Sensor EN | 12 | RTC GPIO, held high |
| Sensor RST | 26 | Pulsed at boot |

## Build

Requires **ESP-IDF 5.5**. Does not build cleanly on IDF 6.0 beta (see below).

```bash
idf.py set-target esp32p4
idf.py build
idf.py -p COM7 flash monitor
```

Managed components fetched on first build:
- `espressif/esp_video ^0.9.0` — V4L2 MIPI-CSI driver + OV2710 sensor
- `espressif/esp_h264 ==1.0.3` — HW H.264 encoder

## Tuning

Edit macros at the top of `main/main.c`:

| Macro | Default | Notes |
|-------|---------|-------|
| `BENCH_WIDTH` | 1920 | Try 1280 for 720p |
| `BENCH_HEIGHT` | 1080 | Try 720 for 720p |
| `BENCH_FPS` | 25 | OV2710 RAW10 cap |
| `BENCH_BITRATE` | 4 Mbit/s | |
| `BENCH_GOP` | 25 | IDR keyframe interval |

For 720p, also update `sdkconfig.defaults` to select the 720p sensor mode.

## Known noise: `ISP: gamma xcoord error`

Cosmetic log spam from IPA tuning JSON gamma validation. Equal FPS proves the pipeline is producing valid frames. Silence it with `CONFIG_LOG_DEFAULT_LEVEL_WARN`.

## IDF 6.0

Can be coerced to build on IDF 6.0-beta1 with manual patches to `managed_components/` (an `esp_h264` efuse rename, a missing `bootloader_support` in `PRIV_REQUIRES`, a missing `esp_driver_gpio`, and a scalar path for `SWAP_SHORT`). Not recommended — use IDF 5.5.

## What this doesn't measure

- **Peak encoder throughput** — the 25 fps camera is the bottleneck; feed pre-loaded PSRAM frames to characterize encoder ceiling.
- **B-frames / multi-slice / SVC** — single-stream baseline profile only.

## Status

Reference. Numbers from a single board; results may vary by revision.

## License

[MIT](LICENSE)
