#include <ctime>
#include <cstdio>
#include <cstring>

#include "app.h"
#include "button_service.h"
#include "device_sleep_service.h"
#include "display_service.h"
#include "esp_err.h"
#include "esp_log.h"
#include "esp_check.h"
#include "esp_system.h"
#include "esp_pm.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "imu_service.h"
#include "nvs_flash.h"
#include "power_service.h"
#include "rtc_time.h"
#include "wifi_service.h"
#include "sd_card.h"
#include "sleep_runtime.h"
#include "storage_service.h"
#include "timezone_service.h"
#include "waveshare_board.h"

namespace {

constexpr const char* kTag = "App";
constexpr int kStatusPollMs = 2000;


// ---------------------------------------------------------------------------
// Live status pulled from the hardware services. Updated by the status task,
// read by the display renderer (single writer, so a plain struct is enough).
// ---------------------------------------------------------------------------
struct LiveStatus {
    int battery_percent = 0;
    uint16_t battery_mv = 0;
    bool charging = false;
    bool usb_present = false;
    float temp_c = 0.0f;
    int clock_h = 0;
    int clock_m = 0;
    int clock_s = 0;
    bool clock_valid = false;
    bool sd_mounted = false;
    uint64_t sd_free_mb = 0;
    bool wifi_connected = false;
    int wifi_rssi = 0;
    float accel_g = 0.0f;
    int button_events = 0;
    char last_button[48] = {};
    imu_service::ImuSample imu = {};
};

LiveStatus s_status = {};

// Screen navigation state for the device UI.
enum class Screen { kStatus, kWifiMenu };
Screen s_current_screen = Screen::kStatus;
int s_menu_selection = 0;  // 0 = Wi-Fi toggle, 1 = AP toggle

void DrawWifiMenuScreen(uint8_t* fb, int w, int h, void*);
void DrawStatusScreen(uint8_t* framebuffer, int width, int height, void*);
void SwitchToScreen(Screen screen);

int s_partial_count = 0;

// After this many partial refreshes, force a standard full refresh to clear ghosting.
static constexpr int kPartialCountToFull = 20;

// Button-driven update: mostly partial, but every kPartialCountToFull-th press drives
// a standard full refresh (multi-flash, clears ghosting completely).
void RefreshDisplay(const char* source)
{
    if (++s_partial_count >= kPartialCountToFull) {
        s_partial_count = 0;
        ESP_LOGI(kTag, "Full refresh after %d partials", kPartialCountToFull);
        (void)display_service::RequestFullRefresh("partial threshold");
    } else {
        (void)display_service::RequestPartialRefresh(source);
    }
}

// ---------------------------------------------------------------------------
// Screen renderer: portrait page with the hardware status. This is deliberately
// the only UI in the hardware-only tree; build your real screens on top of it.
// ---------------------------------------------------------------------------
constexpr int kLineHeight = 26;
constexpr int kFontCols = 40;

// Tiny 5x7 glyph table, upper-case only. Enough to print status text without
// pulling in a full font pipeline.
const uint8_t* GlyphFor(char c);
void DrawGlyph(uint8_t* fb, int x, int y, char c, int scale);

void DrawText(uint8_t* fb, int x, int y, const char* text, int scale = 2)
{
    int cx = x;
    for (const char* p = text; *p != '\0'; ++p) {
        if (cx + 6 * scale > display_service::PortraitWidth()) {
            break;
        }
        DrawGlyph(fb, cx, y, *p, scale);
        cx += 6 * scale;
    }
}

}  // namespace

// ---------------------------------------------------------------------------
// Font: 5x7 ASCII subset (space..'Z'), one byte per row, low 5 bits used.
// ---------------------------------------------------------------------------
namespace {

struct Glyph {
    char ch;
    uint8_t rows[7];
};

constexpr Glyph kGlyphs[] = {
    {' ', {0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00}},
    {'%', {0x19, 0x1A, 0x02, 0x04, 0x08, 0x0B, 0x13}},
    {'-', {0x00, 0x00, 0x00, 0x1F, 0x00, 0x00, 0x00}},
    {'/', {0x01, 0x02, 0x02, 0x04, 0x08, 0x08, 0x10}},
    {'.', {0x00, 0x00, 0x00, 0x00, 0x00, 0x0C, 0x0C}},
    {':', {0x00, 0x0C, 0x0C, 0x00, 0x0C, 0x0C, 0x00}},
    {'0', {0x0E, 0x11, 0x13, 0x15, 0x19, 0x11, 0x0E}},
    {'1', {0x04, 0x0C, 0x04, 0x04, 0x04, 0x04, 0x0E}},
    {'2', {0x0E, 0x11, 0x01, 0x02, 0x04, 0x08, 0x1F}},
    {'3', {0x1F, 0x02, 0x04, 0x02, 0x01, 0x11, 0x0E}},
    {'4', {0x02, 0x06, 0x0A, 0x12, 0x1F, 0x02, 0x02}},
    {'5', {0x1F, 0x10, 0x1E, 0x01, 0x01, 0x11, 0x0E}},
    {'6', {0x06, 0x08, 0x10, 0x1E, 0x11, 0x11, 0x0E}},
    {'7', {0x1F, 0x01, 0x02, 0x04, 0x08, 0x08, 0x08}},
    {'8', {0x0E, 0x11, 0x11, 0x0E, 0x11, 0x11, 0x0E}},
    {'9', {0x0E, 0x11, 0x11, 0x0F, 0x01, 0x02, 0x0C}},
    {'A', {0x0E, 0x11, 0x11, 0x1F, 0x11, 0x11, 0x11}},
    {'B', {0x1E, 0x11, 0x11, 0x1E, 0x11, 0x11, 0x1E}},
    {'C', {0x0E, 0x11, 0x10, 0x10, 0x10, 0x11, 0x0E}},
    {'D', {0x1C, 0x12, 0x11, 0x11, 0x11, 0x12, 0x1C}},
    {'E', {0x1F, 0x10, 0x10, 0x1E, 0x10, 0x10, 0x1F}},
    {'F', {0x1F, 0x10, 0x10, 0x1E, 0x10, 0x10, 0x10}},
    {'G', {0x0E, 0x11, 0x10, 0x17, 0x11, 0x11, 0x0F}},
    {'H', {0x11, 0x11, 0x11, 0x1F, 0x11, 0x11, 0x11}},
    {'I', {0x0E, 0x04, 0x04, 0x04, 0x04, 0x04, 0x0E}},
    {'J', {0x07, 0x02, 0x02, 0x02, 0x02, 0x12, 0x0C}},
    {'K', {0x11, 0x12, 0x14, 0x18, 0x14, 0x12, 0x11}},
    {'L', {0x10, 0x10, 0x10, 0x10, 0x10, 0x10, 0x1F}},
    {'M', {0x11, 0x1B, 0x15, 0x15, 0x11, 0x11, 0x11}},
    {'N', {0x11, 0x19, 0x15, 0x13, 0x11, 0x11, 0x11}},
    {'O', {0x0E, 0x11, 0x11, 0x11, 0x11, 0x11, 0x0E}},
    {'P', {0x1E, 0x11, 0x11, 0x1E, 0x10, 0x10, 0x10}},
    {'Q', {0x0E, 0x11, 0x11, 0x11, 0x15, 0x12, 0x0D}},
    {'R', {0x1E, 0x11, 0x11, 0x1E, 0x14, 0x12, 0x11}},
    {'S', {0x0F, 0x10, 0x10, 0x0E, 0x01, 0x01, 0x1E}},
    {'T', {0x1F, 0x04, 0x04, 0x04, 0x04, 0x04, 0x04}},
    {'U', {0x11, 0x11, 0x11, 0x11, 0x11, 0x11, 0x0E}},
    {'V', {0x11, 0x11, 0x11, 0x11, 0x11, 0x0A, 0x04}},
    {'W', {0x11, 0x11, 0x11, 0x15, 0x15, 0x15, 0x0A}},
    {'X', {0x11, 0x11, 0x0A, 0x04, 0x0A, 0x11, 0x11}},
    {'Y', {0x11, 0x11, 0x0A, 0x04, 0x04, 0x04, 0x04}},
    {'Z', {0x1F, 0x01, 0x02, 0x04, 0x08, 0x10, 0x1F}},
};

const uint8_t* GlyphFor(char c)
{
    if (c >= 'a' && c <= 'z') {
        c = static_cast<char>(c - 'a' + 'A');
    }
    for (const Glyph& glyph : kGlyphs) {
        if (glyph.ch == c) {
            return glyph.rows;
        }
    }
    return kGlyphs[0].rows;  // space
}

void DrawGlyph(uint8_t* fb, int x, int y, char c, int scale)
{
    const uint8_t* rows = GlyphFor(c);
    const int width = display_service::PortraitWidth();
    const int height = display_service::PortraitHeight();
    for (int ry = 0; ry < 7; ++ry) {
        for (int rx = 0; rx < 5; ++rx) {
            if ((rows[ry] & (1U << (4 - rx))) == 0) {
                continue;
            }
            for (int sy = 0; sy < scale; ++sy) {
                for (int sx = 0; sx < scale; ++sx) {
                    const int px = x + rx * scale + sx;
                    const int py = y + ry * scale + sy;
                    if (px < 0 || py < 0 || px >= width || py >= height) {
                        continue;
                    }
                    // Portrait pixel -> packed native frame: the panel is rotated
                    // 90 degrees from the logical view, so swap axes here.
                    const int raw_x = py;
                    const int raw_y = display_service::RawHeight() - 1 - px;
                    const int index = raw_y * (display_service::RawWidth() / 8) + (raw_x / 8);
                    fb[index] &= static_cast<uint8_t>(~(0x80U >> (raw_x & 0x07)));
                }
            }
        }
    }
}

void DrawWifiMenuScreen(uint8_t* framebuffer, int width, int height, void*)
{
    std::memset(framebuffer, 0xFF, static_cast<size_t>(width) * height / 8);

    const wifi_service::UiState wifi = wifi_service::GetUiState();
    char line[96];
    int y = 24;

    DrawText(framebuffer, 24, y, "Wi-Fi", 3);
    y += 44;

    // Wi-Fi toggle
    std::snprintf(line, sizeof(line), "%s  Wi-Fi %s",
                  s_menu_selection == 0 ? ">" : " ",
                  wifi.wifi_enabled ? "ON" : "OFF");
    DrawText(framebuffer, 24, y, line);
    y += kLineHeight;

    // AP toggle
    std::snprintf(line, sizeof(line), "%s  AP %s (\"%s\")",
                  s_menu_selection == 1 ? ">" : " ",
                  wifi.access_point_mode ? "ON" : "OFF",
                  wifi.ap_ssid.c_str());
    DrawText(framebuffer, 24, y, line);
    y += kLineHeight;

    y += 12;
    DrawText(framebuffer, 24, y, "UP/DOWN:select, ACTION:toggle", 1);
    y += kLineHeight;
    DrawText(framebuffer, 24, y, "Any other: back", 1);
}

void SwitchToScreen(Screen screen)
{
    s_current_screen = screen;
    s_menu_selection = 0;
    display_service::SetScreenRenderer(
        screen == Screen::kWifiMenu ? DrawWifiMenuScreen : DrawStatusScreen, nullptr);
}

void DrawStatusScreen(uint8_t* framebuffer, int width, int height, void*)
{
    // Clear to white. The native buffer is 1 bits per pixel, set = white.
    std::memset(framebuffer, 0xFF, static_cast<size_t>(width) * height / 8);

    const LiveStatus& s = s_status;
    char line[96];
    int y = 24;

    DrawText(framebuffer, 24, y, "FOLLOUP HARDWARE", 3);
    y += 44;

    std::snprintf(line, sizeof(line), "BAT %3d%% %4uMV %s", s.battery_percent, s.battery_mv,
                  s.charging ? "CHG" : (s.usb_present ? "USB" : "BAT"));
    DrawText(framebuffer, 24, y, line);

    y += kLineHeight;
    if (s.clock_valid) {
        std::snprintf(line, sizeof(line), "TIME %02d:%02d:%02d", s.clock_h, s.clock_m, s.clock_s);
    } else {
        std::snprintf(line, sizeof(line), "TIME RTC NOT READY");
    }
    DrawText(framebuffer, 24, y, line);

    y += kLineHeight;
    std::snprintf(line, sizeof(line), "BATT %.1fC", static_cast<double>(s.temp_c));
    DrawText(framebuffer, 24, y, line);

    y += kLineHeight;
    std::snprintf(line, sizeof(line), "ACCEL %.2fG", static_cast<double>(s.accel_g));
    DrawText(framebuffer, 24, y, line);

    y += kLineHeight;
    if (s.sd_mounted) {
        std::snprintf(line, sizeof(line), "SD MOUNTED %u MB FREE",
                      static_cast<unsigned>(s.sd_free_mb));
    } else {
        std::snprintf(line, sizeof(line), "SD NOT MOUNTED");
    }
    DrawText(framebuffer, 24, y, line);

    y += kLineHeight;
    if (s.wifi_connected) {
        std::snprintf(line, sizeof(line), "WIFI UP RSSI %d", s.wifi_rssi);
    } else {
        std::snprintf(line, sizeof(line), "WIFI DOWN");
    }
    DrawText(framebuffer, 24, y, line);

    y += kLineHeight + 12;
    std::snprintf(line, sizeof(line), "BTN %d: %.24s", s.button_events, s.last_button);
    DrawText(framebuffer, 24, y, line, 1);
}

void OnButtonEvent(const button_service::ButtonEventInfo& event, void*)
{
    static const char* kButtonNames[] = {"ACTION", "FN", "UP", "DOWN"};
    static const char* kEventNames[] = {"DOWN", "UP", "REPEAT", "CLICK", "DBL", "HOLD", "HOLDUP"};

    const int button_index = static_cast<int>(event.button);
    const int event_index = static_cast<int>(event.event);
    std::snprintf(s_status.last_button, sizeof(s_status.last_button), "%s %s",
                  button_index >= 0 && button_index < 4 ? kButtonNames[button_index] : "?",
                  event_index >= 0 && event_index < 7 ? kEventNames[event_index] : "?");

    // Any press counts as user activity for the sleep service and (re)starts the
    // inactivity countdown: NotifyUserActivity disarms it, so re-arm right after.
    if (event.event == button_service::ButtonEvent::kPressDown ||
        event.event == button_service::ButtonEvent::kPressUp ||
        event.event == button_service::ButtonEvent::kSingleClick ||
        event.event == button_service::ButtonEvent::kDoubleClick ||
        event.event == button_service::ButtonEvent::kLongPressStart) {
        device_sleep_service::NotifyUserActivity(device_sleep_service::ActivitySource::kInteraction);
        device_sleep_service::NotifyNoMotionStarted();
    }
    if (sleep_runtime::IsWakeGestureActive()) {
        sleep_runtime::NotifyWakeGestureButtonEvent();
        return;
    }
    if (event.event != button_service::ButtonEvent::kSingleClick) {
        return;
    }
    ++s_status.button_events;

    if (s_current_screen == Screen::kStatus) {
        // On the status screen: ACTION enters the Wi-Fi menu.
        if (event.button == button_service::ButtonId::kAction) {
            SwitchToScreen(Screen::kWifiMenu);
            return RefreshDisplay("wifi menu");
        }
        RefreshDisplay("button click");
        return;
    }

    if (s_current_screen == Screen::kWifiMenu) {
        // Wi-Fi menu navigation
        if (event.button == button_service::ButtonId::kUp) {
            s_menu_selection = (s_menu_selection > 0) ? s_menu_selection - 1 : 1;
            return RefreshDisplay("menu up");
        }
        if (event.button == button_service::ButtonId::kDown) {
            s_menu_selection = (s_menu_selection < 1) ? s_menu_selection + 1 : 0;
            return RefreshDisplay("menu down");
        }
        if (event.button == button_service::ButtonId::kAction) {
            if (s_menu_selection == 0) {
                const bool was = wifi_service::GetUiState().wifi_enabled;
                wifi_service::SetWifiEnabled(!was);
                ESP_LOGI(kTag, "Wi-Fi toggled %s", !was ? "ON" : "OFF");
            } else if (s_menu_selection == 1) {
                const bool was = wifi_service::GetUiState().access_point_mode;

                wifi_service::SetAccessPointEnabled(!was);
                ESP_LOGI(kTag, "AP toggled %s", !was ? "ON" : "OFF");
            }
            return RefreshDisplay("menu toggle");
        }

        // Any other button: back to status screen
        SwitchToScreen(Screen::kStatus);
        return RefreshDisplay("back to status");
    }

    RefreshDisplay("button click");
}

void StatusTask(void*)
{
    while (true) {
        power_service::Status power = {};
        if (power_service::ReadStatus(&power) == ESP_OK) {
            s_status.battery_percent = power.battery.state_of_charge_percent;
            s_status.battery_mv = power.battery.voltage_mv;
            s_status.charging = power.charge_state == power_service::ChargeState::kCharging;
            s_status.usb_present = power.usb_detected;
            s_status.temp_c = power.battery.temperature_c;
        }

        std::tm now = {};
        if (rtc_time::ReadTime(&now) == ESP_OK) {
            s_status.clock_h = now.tm_hour;
            s_status.clock_m = now.tm_min;
            s_status.clock_s = now.tm_sec;
            s_status.clock_valid = true;
        } else {
            s_status.clock_valid = false;
        }

        const storage_service::StorageStats stats = [&] {
            storage_service::StorageStats out = {};
            storage_service::GetStorageStats(&out);
            return out;
        }();
        s_status.sd_mounted = stats.available;
        s_status.sd_free_mb = stats.free_bytes / (1024ULL * 1024ULL);

        const wifi_service::UiState wifi = wifi_service::GetUiState();
        s_status.wifi_connected = wifi.connected;
        s_status.wifi_rssi = wifi.rssi;

        imu_service::ImuSample imu = {};
        if (imu_service::ReadSample(&imu) == ESP_OK) {
            s_status.imu = imu;
            const float magnitude = imu.accel_x_g * imu.accel_x_g + imu.accel_y_g * imu.accel_y_g +
                                    imu.accel_z_g * imu.accel_z_g;
            const float root = magnitude > 0.0f ? __builtin_sqrtf(magnitude) : 0.0f;
            s_status.accel_g = root - 1.0f;
        }

        // No background refresh: partial is tied to buttons, full triggers via
        // partial-count threshold (kPartialCountToFull flushes ghosting).
        vTaskDelay(pdMS_TO_TICKS(kStatusPollMs));
    }
}

// DFS + automatic light sleep. min_freq is the XTAL frequency (40 MHz on S3): the CPU
// drops there whenever no PM lock is held, and tickless idle parks the chip between
// timer ticks. max_freq stays 240 MHz so panel refreshes and Wi-Fi bursts are not
// slowed down. light_sleep_enable is what makes the idle loop enter automatic sleep;
// the explicit 5-minute schedule in sleep_runtime still governs the deep idle state.
esp_err_t InitPowerManagement()
{
    esp_pm_config_t pm_config = {};
    pm_config.max_freq_mhz = CONFIG_ESP_DEFAULT_CPU_FREQ_MHZ;
    pm_config.min_freq_mhz = 40;  // XTAL
    pm_config.light_sleep_enable = true;

    const esp_err_t err = esp_pm_configure(&pm_config);
    if (err != ESP_OK) {
        ESP_LOGW(kTag, "esp_pm_configure failed: %s", esp_err_to_name(err));
        return err;
    }
    ESP_LOGI(kTag, "Power management: CPU %d..%d MHz, tickless idle",
             pm_config.min_freq_mhz, pm_config.max_freq_mhz);
    return ESP_OK;
}

esp_err_t InitHardware()
{
    ESP_RETURN_ON_ERROR(waveshare_board::EnablePowerHold(), kTag, "power hold failed");
    ESP_RETURN_ON_ERROR(power_service::Init(), kTag, "power service init failed");
    ESP_RETURN_ON_ERROR(power_service::EnablePowerHold(), kTag, "pmic power hold failed");

    wifi_service::Init();
    storage_service::Init();
    imu_service::Init();
    timezone_service::Init();

    ESP_RETURN_ON_ERROR(button_service::Init(), kTag, "button init failed");
    button_service::SetEventHandler(OnButtonEvent, nullptr);

    AudioCodec* codec = waveshare_board::GetAudioCodec();
    if (codec != nullptr) {
        // Sound cues disabled per user request; audio codec init kept for
        // potential future use.
        (void)codec;
    } else {
        ESP_LOGW(kTag, "audio codec unavailable; sound cues disabled");
    }

    ESP_RETURN_ON_ERROR(sleep_runtime::Init(), kTag, "sleep runtime init failed");
    (void)InitPowerManagement();

    return ESP_OK;
}

}  // namespace

namespace app {

void Run()
{
    ESP_LOGI(kTag, "Booting hardware-only build");
    ESP_ERROR_CHECK(InitHardware());

    ESP_ERROR_CHECK(display_service::Init());
    display_service::SetScreenRenderer(DrawStatusScreen, nullptr);

    // First paint of the live status screen after the splash: a partial update puts the
    // new frame on the glass without a second flash sequence.
    s_partial_count = 0;
    (void)display_service::RequestPartialRefresh("initial status screen");

    // Boot counts as user activity: arm the 5-minute inactivity countdown so the
    // device sleeps even if nobody touches it after power-up.
    device_sleep_service::NotifyNoMotionStarted();

    xTaskCreatePinnedToCore(StatusTask, "app_status", 4096, nullptr, 4, nullptr, 1);
    ESP_LOGI(kTag, "Bring-up complete");
}

}  // namespace app
