# Agent Notes

Read `docs/app-architecture.md` before changing the firmware architecture,
component boundaries, BQ27220 integration, board wiring, partition layout, or
ESP-IDF configuration.

Keep `main/app_shell.cpp` as an orchestration layer. Before adding logic there,
ask whether the behavior belongs in a service/component or a focused runtime
helper instead. `app_shell` may own startup ordering, event wiring, simple
product-level routing, and policy composition, but it should not grow hardware
driver logic, protocol logic, display drawing, power/sleep mechanics, long-lived
feature loops, or business logic that a service/component should own.

Do not automatically run builds in this repo. If the user explicitly instructs
you to run a build, use the existing `build/` folder and do not create a new
build folder.

Note (branch `test`): the orchestration layer in this branch is `main/app.cpp`
(it is `app_shell.cpp` in upstream) — apply the same rule to it. The
`docs/app-architecture.md` referenced above is not present in this branch; the
available docs are `docs/auto-sleep.md`, `docs/asset-generation.md`,
`docs/waveshare-epaper-hardware-spec.md`.

---

# Working notes (handoff state)

## Environment and commands

- Board: Waveshare ESP32-S3-ePaper-3.97 — ESP32-S3-WROOM-1-N16R8, 8 MB octal
  PSRAM, 16 MB QIO flash, e-paper 3.97" 800x480 (SSD1677), ES8311, AXP2101.
- Stack: ESP-IDF 6.1.1, C++17, FreeRTOS, esp_lcd + custom epaper driver.
- Branch `test`, HEAD `e7536ad`. Most of the recent work is **uncommitted**.
- Activate IDF (`export.sh` is broken — it points at a different venv):

  ```bash
  source ~/.espressif/tools/activate_idf_v6.1.1.sh
  idf.py build                              # only in the existing build/ folder
  idf.py -p /dev/cu.usbmodem101 flash
  ```

- Port: `/dev/cu.usbmodem101` (sometimes `...1101`).
- Python for helper scripts: `~/.espressif/tools/python/v6.1.1/venv/bin/python`.
- Clean build: `folloup_sticky.bin` ≈ 0x245840, 71% of the app partition free.

### Capturing logs without resetting the board

`serial.Serial()` with the default `RTS=True` **resets** the ESP32-S3
(USB-Serial-JTAG: DTR/RTS → CHIP_PU/GPIO0). For passive capture open the port
with `os.open(path, os.O_RDONLY | os.O_NOCTTY)` (the helper lives outside the
repo, `/tmp/ai_capture4.py`) and never touch RTS. Otherwise every "spontaneous
wakeup" seen in the log is an artefact of opening the port.

## Done on branch `test` (uncommitted)

| Topic | Where | What |
| --- | --- | --- |
| Sleep timeouts | `main/Kconfig.projbuild`, `main/sleep_runtime.cpp`, `docs/auto-sleep.md` | `CONFIG_FOLLOWUP_AUTO_SLEEP_DISPLAY_SLEEP_TIMEOUT_SECONDS=15`, `CONFIG_FOLLOWUP_AUTO_SLEEP_LIGHT_SLEEP_TIMEOUT_SECONDS=60`, `static_assert` on the ranges |
| Multi-network Wi-Fi | `components/wifi_service` | MRU list of up to 5 networks in NVS (namespace `wifi`, JSON), legacy migration, 3 attempts per network inside a 10-attempt budget, `GetSavedNetworks()` / `ForgetSavedNetwork()`, UI markers, `saved_networks` in `/api/status` |
| AI chat | `components/ai_chat_service` | `Bearer` auth, multipart `file`, cJSON response parsing, result polling moved into `send_worker`, upload progress, retry, sleep blockers, auto-stop of recording, mic error handling |
| Long messages | `components/ai_chat_service` | Upload in 8 kHz IMA ADPCM (WAV format tag `0x0011`, block align 256, ~4 KB/s), recording capped at 7 s (`kMaxRecordMs` in `ai_chat_service.h`) |
| Cyrillic | `components/keyboard_ui/*`, `scripts/generate_epaper_fonts.py` | Unicode glyph tables in the Inter fonts, UTF-8 decoding, binary-search glyph lookup, Cyrillic in the 5x7 font; AI answers are rendered with Inter |
| Wake diagnostics | `main/sleep_runtime.cpp` | `causes`, `ext1` mask, `slept_ms`, `wake_button_held`; the `Wake diagnostics` line is repeated after services are restored (the first copy is lost while USB-JTAG re-enumerates) |

## Latest fix: no screen flash when nothing changed

Symptom: while the UI was idle the panel kept doing a full refresh (black/white
flash) and the device stayed awake far too long.

Diagnostic log:

```
I (21233) DeviceSleep: awake -> display_sleeping (inactivity 15s)
I (66233) DeviceSleep: display_sleeping -> light_sleeping
I (66483) DeviceSleep: light_sleeping -> awake   reason=interaction   ← 250 ms later
I (66493) SleepRuntime: Light sleep returned: err=ESP_ERR_INVALID_STATE slept=1
          causes=0x1 ext1=0x0 slept_ms=2 wake_button_held=0
I (66633) DisplayService: Display recovered after light sleep with forced full refresh
```

Analysis:

- `ESP_ERR_SLEEP_REJECT` is defined as `ESP_ERR_INVALID_STATE` (`esp_sleep.h:154`,
  both 0x103) — so `err=ESP_ERR_INVALID_STATE` means the **sleep was rejected**,
  not that a wake source fired.
- `causes=0x1` = `BIT(ESP_SLEEP_WAKEUP_UNDEFINED)`, `ext1=0x0`, `slept_ms=2` — the
  chip never slept; buttons were not involved (`wake_button_held=0`).
- The sleep was rejected by the modem/Wi-Fi (`sleep_modem_reject_triggers()`).
  The activity came from `server_status_service`, which polled `GET /health`
  every 30 s (`kProbeIntervalMs`) **even with the screen off**.
- Resulting loop: rejected sleep → "wakeup" → `RecoverAfterLightSleep()` with
  `RefreshMode::kFull` (flash) → 15 s display sleep + 45 s → sleep attempt →
  rejected again. One cycle ≈ 75 s.

Changes:

1. `components/server_status_service/server_status_service.cpp` — `IsAsleep()` is
   now `snapshot.runtime.stage != Stage::kAwake`: `/health` is polled only while
   the screen is on (the `AI+` indicator is only visible then, and traffic before
   sleep no longer breaks sleep entry).
2. `main/sleep_runtime.cpp::EnterLightSleep()` — on `ESP_ERR_SLEEP_REJECT` retry up
   to `kLightSleepAttempts = 3` times with `kLightSleepRetryDelayMs = 60` ms, so a
   busy radio settles instead of burning a whole 75 s wake cycle. Log line:
   `Light sleep rejected (attempt N/3): ...`.
3. `components/epaper_panel/include/epaper_panel.h` + `ssd1677_driver.cpp`:
   - `bool HasFrameDelta() const` — `memcmp(framebuffer_, previous_framebuffer_)`;
   - `esp_err_t WakeQuiet()` — after `Sleep()` re-initialises the IC
     (`InitFull(false)`) and writes **both** RAM planes (`0x24`, `0x26`) with the
     image already on the glass (`previous_framebuffer_`) but never calls
     `TurnOnDisplay()` / `TurnOnDisplayPart()`; sets `base_image_initialized_ = true`,
     `partial_refresh_count_ = 0`, `state_ = kActive`. No flash; the next real
     change goes out as a partial refresh.
4. `components/display_service/display_service.cpp`:
   - `RenderAndDriveLocked()` returns early when `!panel.HasFrameDelta()`
     (`Render skipped: frame unchanged (mode=...)`) — the panel is not driven at all;
   - `WakeDisplay()` and `RecoverAfterLightSleep()` call `WakeQuiet()` when the frame
     did not change (`Display woke without repaint` /
     `Display recovered after light sleep without repaint`) and fall back to a full
     refresh only when the content really changed.

Verified on hardware after flashing:

```
I (3583) DisplayService: panel drive: mode=partial          ← splash → menu
I (5743) ServerStatus: AI server is online                  ← only probe while awake
I (6003) DisplayService: panel drive: mode=partial
I (21233) DeviceSleep: awake -> display_sleeping
I (66233) DeviceSleep: display_sleeping -> light_sleeping
... 5+ minutes: no wakeups, no panel drive, no mode=full
```

## Hard-won facts (verified on hardware)

### Display refresh

- A full refresh (flash) is triggered by: `ShowSplash()` on boot;
  `RefreshPartialFullScreen()` in the driver every `kMaxPartialRefreshesBeforeFlush = 8`
  partials (`ssd1677_driver.cpp:17`); `RefreshDisplay()` in `main/app.cpp` every
  `kPartialCountToFull = 20` partials; and by a changed frame during
  `WakeDisplay()` / `RecoverAfterLightSleep()`.
- `EpaperPanel::Sleep()` sets `base_image_initialized_ = false`, so
  `CanPartialRefresh()` returns `false`: **any** panel wake used to force a full
  refresh. `WakeQuiet()` is the cheap path for an unchanged frame.
- The SSD1677 cannot drive a window: a partial refresh always streams the whole
  screen, but physically moves only the changed pixels. So the cheapest refresh is
  not driving the panel at all when the frame is unchanged.
- `WakeQuiet()` writes the same glass image into both planes (`0x24`/`0x26`), so the
  panel's old/new comparison is zero and no update is needed.
- `RenderAndDriveLocked()` compares `framebuffer_` against `previous_framebuffer_`
  (which is only updated by a real drive) — a redundant `RequestPartialRefresh()`
  with an identical frame now costs nothing.

### Sleep and wake

- `ESP_ERR_SLEEP_REJECT == ESP_ERR_INVALID_STATE` (0x103). "Sleep rejected" is not
  "woken up"; `Light sleep returned: err=...` shows which one happened.
- `causes=0x1` is `ESP_SLEEP_WAKEUP_UNDEFINED` (the sleep never happened);
  `ext1=0x0` means no button fired; `slept_ms ≈ 2` means no sleep at all.
- The usual reject source is Wi-Fi/modem activity
  (`sleep_modem_reject_triggers()`), so network work must stop before sleep:
  `server_status_service` only polls in `Stage::kAwake`.
- Before `esp_light_sleep_start()` the panel is put to sleep
  (`display_service::EnterLightSleep()`) and `button_service::Suspend()` is called;
  everything is restored in `RestoreAfterLightSleep()`.
- Wake from light sleep uses ext1 on GPIO0/4/5/6 (`ArmGpioWake` / `DisarmGpioWake`),
  then `ConfigureButtonInputs("post light sleep")`.

### Network and AI

- Server: `http://ai.alexe70.ru:8446` — `/health`, `/api/device/chat`,
  `/api/device/chat/<task_id>`. Auth: `Authorization: Bearer <kDeviceToken>`
  (`components/ai_chat_service/ai_chat_service.cpp:31`; the token lives in the repo
  and traffic is plain HTTP — known debt, do not add new secrets this way).
- The local route to Hetzner (`10.100.1.0/24`) stalls on bodies above ~31 KB, which
  is why uploads use 8 kHz ADPCM (~4 KB/s) and recording is capped at 7 s.
- HTTP only from tasks, never from a timer or a button callback.
- Task stacks: HTTP/JSON ≥ 8192 words, I2S reads 4096.

### Misc

- `vTaskDelete()` on foreign tasks is forbidden — use `std::atomic<bool>` plus a
  ready flag (see `s_rec_run` / `s_rec_alive`).
- Do not change `sdkconfig`, `sdkconfig.defaults` or `partitions.csv` without the
  user's consent; after editing `sdkconfig.defaults` verify the option really
  landed in `sdkconfig`.
- `main/app.cpp.bak` is junk — leave it alone unless asked.

## Working tree and next ideas

Uncommitted (branch `test`):

```
main/app.cpp, main/sleep_runtime.cpp, main/Kconfig.projbuild
components/ai_chat_service/{ai_chat_service.cpp, include/ai_chat_service.h}
components/display_service/display_service.cpp
components/epaper_panel/{include/epaper_panel.h, ssd1677_driver.cpp}
components/keyboard_ui/{bitmap_font.cpp, font_renderer.cpp, generated_epaper_fonts.cpp, include/keyboard_ui/bitmap_font.h}
components/server_status_service/server_status_service.cpp
components/wifi_service/{wifi_service.cpp, include/wifi_service.h}
docs/{auto-sleep.md, asset-generation.md}, scripts/{README.md, generate_epaper_fonts.py}
sdkconfig.defaults, .clinerules, .vscode/settings.json
deleted: components/shtc3_service/
new: components/ai_chat_service/idf_component.yml
```

Possible next steps (not done):

- `kMaxPartialRefreshesBeforeFlush` 8 → 12–16 and `kPartialCountToFull` 20 → 40:
  fewer maintenance flush flashes during active use.
- `kProbeIntervalMs` 30 s → 60–120 s: less Wi-Fi activity, fewer sleep rejects.
- Commit the accumulated work (imperative subject + body explaining why).
- `main/app.cpp.bak` is a deletion candidate.
- Keep the `Wake diagnostics` line: it catches both rejected sleeps and real wake
  sources (`causes` / `ext1`).



