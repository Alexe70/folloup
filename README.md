# folloup — hardware-only branch (`test`)

Personal fork of **[alxv2016/folloup-sticky](https://github.com/alxv2016/folloup-sticky)**
(branch [`folloup-waveshare`](https://github.com/alxv2016/folloup-sticky/tree/folloup-waveshare)).

**This branch (`test`) is deliberately reduced to the hardware layer.** Product logic —
note capture, AI/LLM agent integration, transcription, summaries, playback, feedback and the
12-page e-paper UI — has been removed. Everything that remains is board bring-up and driver
code that a new application can be built on top of.

Board: **Waveshare ESP32-S3-ePaper-3.97** (ESP32-S3-WROOM-1-N16R8, 16 MB flash, 8 MB octal PSRAM).

## What is still here

| Component | Purpose |
| --- | --- |
| `board` | Pin map, rail bring-up, I2C/SPI bus handles, audio codec wiring |
| `axp2101` | PMIC driver (rails, charger, fuel gauge, power hold) |
| `pcf85063` | RTC driver |
| `qmi8658` | IMU driver |
| `i2c_device` | Small I2C helper used by board/drivers |
| `epaper_panel` | SSD1677 panel driver (SPI3, 800×480, 1bpp native frame) |
| `display_service` | Panel service: full/fast/partial waveforms, region diff refresh, display sleep, wake, one-slot command queue on its own task. Rendering is a `ScreenRenderer` callback you supply. |
| `button_service` | Four GPIO buttons (ACTION/UP/FN/DOWN), debounce, click/double/long-press events, suspend/resume |
| `power_service` | Battery status, charger control, shutdown, RTC pass-through |
| `device_sleep_service` | Display sleep → light sleep state machine, wake sources, activity notifications |
| `imu_service` | IMU sampling and motion/tilt helpers |
| `audio_hal` | ES8311 codec + I2S plumbing, PA (NS4150B) control |
| `system_sound_service` | Cue playback on top of `audio_hal` |
| `wifi_service` | STA/AP modes, scan, connect, captive-portal HTTP server + assets |
| `timezone_service` | Timezone, SNTP sync, `rtc_time` wrappers, portal routes |
| `storage_service` / `sd_card` | SD-MMC mount, USB (MSC) mode state machine, storage stats |
| `design_tokens`, `project_assets`, `task_config` | Design constants, embedded logos, task priorities/cores |
| `main` | `app_main` + a minimal demo runtime: brings up every service and renders a live hardware status screen |

Assumption: ESP-IDF **5.4.1 or 6.1.1** (both verified). The I2S struct fields and the sleep
wakeup-cause API differ between the two lines; the guards are marked `ESP_IDF_VERSION` in
`board_es8311_codec.cc` and `power_service.cpp`.

## Build / flash

```bash
. /path/to/esp-idf/export.sh
idf.py set-target esp32s3
idf.py build
idf.py -p /dev/ttyACM0 flash monitor
```

## Demo app

`main/app.cpp` is a reference integration, not a product:

- initializes board, power, Wi-Fi, storage, IMU, timezone/RTC, buttons, sound, sleep manager, then `display_service`;
- registers `DrawStatusScreen` as the `ScreenRenderer` (portrait text page with battery, clock, temperature, SD, Wi-Fi, button events);
- a 2 s poll task refreshes the status page with region-diff partial refreshes;
- `main/sleep_runtime.cpp` is the glue between `device_sleep_service` and the hardware: it
  renders the sleep policy into real actions (display sleep/wake, `esp_light_sleep_start`),
  arms GPIO wake on ACTION + PMIC IRQ, then restores display, SD and Wi-Fi after wake;
- button clicks play a cue and repaint; any press notifies the sleep manager.

To build real screens, implement a renderer and call `display_service::SetScreenRenderer()`.
Framebuffer contract: native 800×480 1bpp, `memset` to `0xFF` for white, MSB-first, portrait
pixels map to native coords by swapping axes (see `DrawGlyph` in `main/app.cpp`).

## Wi-Fi captive portal

`wifi_service` exposes the portal on the device AP (`192.168.4.1` when no network is configured).
Sources live in `components/wifi_service/portal/` (HTML/JS/CSS **plus** a copy of the built
bundle). The build is produced by the Vite app in `webserver/`:

```bash
cd webserver && npm ci && npm run build
cp dist/index.html dist/index.js dist/index.css ../components/wifi_service/portal/
```

Portal API: `/api/scan`, `/api/status`, `/api/configure`, `/api/disconnect`, and the
`timezone_service` routes `/api/settings/time`, `/api/runtime/time`, `/api/timezone/list`.
The Gemini/OpenAI key card was removed from the portal together with the AI services.

## Removed (recoverable from upstream or `main`)

`gemini_service`, `summary_service`, `transcription_service`, `recording_service`,
`recording_session_service`, `recording_archive_service`, `playback_service`,
`feedback_service`, `epaper_ui` (all widgets/pages/fonts), `page_navigation`, and the previous
`main/` application. Also removed: `FOLLOWUP_GEMINI_API_KEY` and
`FOLLOWUP_WELCOME_MESSAGE_ROTATE_HOURS` Kconfig options, and `docs/gemini-service.md` /
`docs/app-architecture.md`.

## Credits

Huge thanks to [@alxv2016](https://github.com/alxv2016) — the original firmware, architecture
and the vast majority of this code are upstream's work.
