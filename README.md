# ESP32-P4 Hardware H.264 Encoder Benchmark

Real-world benchmark of Espressif's hardware H.264 encoder on the
**Espressif ESP32-P4X-EYE v3.1** development board (ESP32-P4 SoC rev v3.1,
OV2710 2 MP MIPI-CSI camera, 32 MB octal HyperRAM).

The app wires the MIPI-CSI ISP output directly into the HW H.264 encoder, then
prints capture FPS, encode FPS, per-frame encode latency (min/avg/max), and
the estimated output bitrate every 5 seconds.

## Verified results (1920×1080 @ 25 fps, 4 Mbit/s target)

```
──── H.264 benchmark (5.0s window) ────
  resolution        : 1920x1080
  capture  FPS      :  25.00  (126 frames)
  encode   FPS      :  25.00  (126 frames)
  encode   latency  : min=33.27  avg=34.69  max=34.76  ms
  output   bitrate  : 4185.0 kbit/s  (2635905 bytes)
  free  PSRAM       : 19979 KB
  free  INTERNAL    : 263 KB
─────────────────────────────────────────
```

**Reading the numbers:**

- **Capture FPS == Encode FPS == 25.00** — no dropped frames. The encoder
  keeps up with the camera exactly. The OV2710 is the rate limiter at 25 fps
  in MIPI RAW10 mode; the encoder has measurable headroom (34.7 ms avg
  latency vs 40 ms frame budget).
- **Espressif's "1080p H.264 hardware encoding" claim is confirmed** on this
  board configuration.
- **Bitrate target 4 Mbit/s, observed ~4.2 Mbit/s** — rate control tracks
  accurately.

## Pipeline

```
OV2710 ──MIPI-CSI──▶ ISP (RAW10 → YUV420 / O_UYY_E_VYY layout)
       ──V4L2 mmap──▶ HW H.264 encoder (esp_h264_enc_hw_*)
       ──▶ NAL units in PSRAM-resident output buffer
```

No `esp32-camera` legacy I2S/DVP code is used. Capture goes through Espressif's
`esp_video` V4L2 driver; encoding goes through `esp_h264_enc_hw_*` directly,
not the V4L2 H.264 device.

## Hardware

This benchmark is **only verified on the ESP32-P4X-EYE v3.1**. Pin assignments
in [main.c](main/main.c) reflect that board's schematic:

| Function | GPIO | Notes |
|---|---|---|
| SCCB SCL | 13 | I2C port 1 |
| SCCB SDA | 14 | |
| Sensor XCLK | 11 | 24 MHz |
| Sensor EN (power) | 12 | RTC GPIO, held high |
| Sensor RST | 26 | Pulsed at boot |

If you have a different revision or a different P4 dev board, you will
almost certainly need to change these pins.

## Toolchain — IDF 5.5, not 6.0

This project builds on **ESP-IDF v5.5** with `esp_h264 == 1.0.3`. It will
*not* build on IDF 6.0 beta with the latest `esp_h264 1.3.6` — that combo
has a forward-looking `esp_efuse_is_flash_encryption_enabled()` rename that
hasn't landed in IDF 6 beta yet, plus a missing `bootloader_support` in
`PRIV_REQUIRES`. If you must use IDF 6, see "IDF 6.0 patches" below.

## Build / flash / monitor

```powershell
# From this directory, in an ESP-IDF 5.5 environment
idf.py set-target esp32p4
idf.py build
idf.py -p COM7 flash monitor
```

Managed components are pulled from the Espressif registry on first build:

- `espressif/esp_video ^0.9.0`  — V4L2 MIPI-CSI driver + OV2710 sensor
- `espressif/esp_h264 ==1.0.3`  — HW H.264 encoder (matches factory_demo)

## Tuning

Edit the macros at the top of [main.c](main/main.c):

| Macro | Default | Meaning |
|---|---|---|
| `BENCH_WIDTH` | `1920` | Capture width (try `1280` for 720p) |
| `BENCH_HEIGHT` | `1080` | Capture height (try `720` for 720p) |
| `BENCH_FPS` | `25` | Encoder rate-control target (OV2710 RAW10 caps at 25) |
| `BENCH_BITRATE` | `4 Mbit/s` | Encoder target bitrate |
| `BENCH_GOP` | `25` | Frames between IDR keyframes |
| `CAM_BUF_COUNT` | `3` | V4L2 ring-buffer depth |

For 720p, also flip the OV2710 mode in `sdkconfig.defaults`:

```
# CONFIG_CAMERA_OV2710_MIPI_RAW10_1920X1080_25FPS is not set
CONFIG_CAMERA_OV2710_MIPI_RAW10_1280X720_25FPS=y
```

## Memory layout

- V4L2 frame buffers — allocated by `esp_video` in **PSRAM**
  (3 buffers × ~3 MB at 1080p).
- Encoder output buffer — `esp_h264_aligned_calloc(16, …, MALLOC_CAP_SPIRAM)`,
  16-byte aligned for direct DMA writes.
- `sdkconfig.defaults` enables `SPIRAM_ALLOW_BSS_SEG_EXTERNAL_MEMORY=y` so
  future large static buffers can sit in PSRAM without blowing the internal
  DRAM budget.

## Known noise: `ISP: gamma xcoord error`

The ISP driver logs `E (xxx) ISP: gamma xcoord error` repeatedly. **It is
cosmetic** — equal capture/encode FPS proves the pipeline is producing valid
frames. It comes from the IPA tuning JSON's gamma table validation. To
silence, raise `CONFIG_LOG_DEFAULT_LEVEL_WARN`.

## IDF 6.0 patches (if you absolutely must)

The benchmark *can* be coerced into building on IDF 6.0-beta1, but it
requires editing files inside `managed_components/` (which get wiped on
component-manager refresh). Specifically:

1. `managed_components/espressif__esp_h264/port/inc/esp_h264_efuse.h` — the
   `ESP_IDF_VERSION >= 6.0` branch calls a symbol that doesn't exist yet.
   Force the legacy path:
   ```c
   #include "esp_flash_encrypt.h"
   #define ESP_H264_IS_FLASH_ENCRYPTION_ENABLED() esp_flash_encryption_enabled()
   ```
2. `managed_components/espressif__esp_h264/CMakeLists.txt` — add
   `bootloader_support` to `private_requires` unconditionally.
3. `managed_components/espressif__esp_video/CMakeLists.txt` — add
   `esp_driver_gpio` to `priv_requires`.
4. Disable `CONFIG_ESP_VIDEO_ENABLE_SWAP_SHORT` (the included `.S` uses an
   xespv (v1) opcode the rev3 toolchain rejects), or set
   `CONFIG_ESP_VIDEO_ENABLE_SWAP_SHORT_RISCV=y` to use the scalar path.

IDF 5.5 has none of these problems. Use it.

## What this benchmark *doesn't* measure

- **Peak encoder throughput.** With a 25 fps camera, the encoder is always
  idle waiting on the next frame. To characterise the encoder's peak rate,
  you'd need to feed it pre-loaded YUV frames from PSRAM in a tight loop
  instead of from the camera.
- **B-frames / multi-slice / SVC.** This is single-stream baseline only.

## License

MIT.
