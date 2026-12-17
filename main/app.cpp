#include <ctime>
#include <cstdio>
#include <cstring>

#include "app.h"
#include "ai_chat_service.h"
#include "button_service.h"
#include "device_sleep_service.h"
#include "display_service.h"
#include "esp_err.h"
#include "esp_log.h"
#include "esp_check.h"
#include "esp_system.h"
#include "driver/gpio.h"
#include "esp_pm.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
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


// ---------------------------------------------------------------------------
// Live status pulled from the hardware services. Updated by the status task,
// read by the display renderer (single writer, so a plain struct is enough).
// RTC, battery, SD and Wi-Fi are read on-demand in DrawStatusScreen; only
// button state persists across draws.
// ---------------------------------------------------------------------------
struct LiveStatus {
    int button_events = 0;
    char last_button[48] = {};
    // AI Chat UI state
    ai_chat_service::State chat_state = ai_chat_service::State::kIdle;
    std::string chat_response;
};

LiveStatus s_status = {};

// Screen navigation state for the device UI.
enum class Screen { kStatus, kWifiMenu, kAiChat };
Screen s_current_screen = Screen::kStatus;
int s_menu_selection = 0;  // 0 = Wi-Fi toggle, 1 = AP toggle, 2 = AI Chat

// AI Chat polling helpers
static int64_t s_last_ai_poll_us = 0;
static bool s_ai_chat_requested_refresh = false;

void DrawWifiMenuScreen(uint8_t* fb, int w, int h, void*);
void DrawAiChatScreen(uint8_t* fb, int w, int h, void*);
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

    // AI Chat
    std::snprintf(line, sizeof(line), "%s  AI Chat",
                  s_menu_selection == 2 ? ">" : " ");
    DrawText(framebuffer, 24, y, line);
    y += kLineHeight;

    y += 12;
    DrawText(framebuffer, 24, y, "UP/DOWN:select, ACTION:activate", 1);
    y += kLineHeight;
    DrawText(framebuffer, 24, y, "Any other: back", 1);
}

void DrawAiChatScreen(uint8_t* framebuffer, int width, int height, void*)
{
    std::memset(framebuffer, 0xFF, static_cast<size_t>(width) * height / 8);

    const LiveStatus& s = s_status;
    char line[256];
    int y = 24;

    DrawText(framebuffer, 24, y, "AI Chat", 3);
    y += 44;

    switch (s.chat_state) {
    case ai_chat_service::State::kIdle:
        DrawText(framebuffer, 24, y, "Press ACTION to start", 2);
        y += 24;
        DrawText(framebuffer, 24, y, "Hold device near you, speak", 1);
        y += kLineHeight;
        DrawText(framebuffer, 24, y, "up to 10 seconds", 1);
        break;

    case ai_chat_service::State::kRecording:
        DrawText(framebuffer, 24, y, "Recording...", 2);
        y += 24;
        DrawText(framebuffer, 24, y, "Speak now", 1);
        break;

    case ai_chat_service::State::kUploading:
        DrawText(framebuffer, 24, y, "Uploading...", 2);
        break;

    case ai_chat_service::State::kWaitingResponse:
        DrawText(framebuffer, 24, y, "Waiting for response...", 2);
        break;

    case ai_chat_service::State::kDisplaying:
        DrawText(framebuffer, 24, y, "Response:", 2);
        y += 24;
        // Word-wrap response text at ~38 chars for scale 1
        if (!s.chat_response.empty()) {
            const char* p = s.chat_response.c_str();
            int col = 0;
            char word[64];
            int wi = 0;
            while (*p && y < height - 24) {
                if (*p == ' ' || *p == '\n') {
                    word[wi] = '\0';
                    if (col + wi > 38 && col > 0) {
                        y += kLineHeight;
                        col = 0;
                    }
                    DrawText(framebuffer, 24 + col * 6, y, word, 1);
                    col += wi + 1;
                    wi = 0;
                    if (*p == '\n') {
                        y += kLineHeight;
                        col = 0;
                    }
                } else if (wi < 62) {
                    word[wi++] = *p;
                }
                ++p;
            }
            if (wi > 0) {
                word[wi] = '\0';
                if (col + wi > 38 && col > 0) {
                    y += kLineHeight;
                }
                DrawText(framebuffer, 24, y, word, 1);
            }
        }
        y += kLineHeight + 8;
        DrawText(framebuffer, 24, y, "Any button: back to menu", 1);
        break;
    }
}

void SwitchToScreen(Screen screen)
{
    s_current_screen = screen;
    s_menu_selection = 0;
    display_service::SetScreenRenderer(
        screen == Screen::kWifiMenu ? DrawWifiMenuScreen :
        screen == Screen::kAiChat ? DrawAiChatScreen : DrawStatusScreen, nullptr);
}

void DrawStatusScreen(uint8_t* framebuffer, int width, int height, void*)
{
    // Clear to white. The native buffer is 1 bits per pixel, set = white.
    std::memset(framebuffer, 0xFF, static_cast<size_t>(width) * height / 8);

    const LiveStatus& s = s_status;

    // Read everything fresh on every draw: battery, RTC, SD, Wi-Fi.
    int batt_percent = 0;
    uint16_t batt_mv = 0;
    bool charging = false;
    bool usb_present = false;
    float temp_c = 0.0f;
    {
        power_service::Status power = {};
        if (power_service::ReadStatus(&power) == ESP_OK) {
            batt_percent = power.battery.state_of_charge_percent;
            batt_mv = power.battery.voltage_mv;
            charging = power.charge_state == power_service::ChargeState::kCharging;
            usb_present = power.usb_detected;
            temp_c = power.battery.temperature_c;
        }
    }

    int clock_h = 0, clock_m = 0, clock_s = 0;
    bool clock_valid = false;
    {
        std::tm now = {};
        if (rtc_time::ReadTime(&now) == ESP_OK) {
            clock_h = now.tm_hour;
            clock_m = now.tm_min;
            clock_s = now.tm_sec;
            clock_valid = true;
        }
    }

    const storage_service::StorageStats stats = [&] {
        storage_service::StorageStats out = {};
        storage_service::GetStorageStats(&out);
        return out;
    }();
    const bool sd_mounted = stats.available;
    const uint64_t sd_free_mb = stats.free_bytes / (1024ULL * 1024ULL);
    const wifi_service::UiState wifi = wifi_service::GetUiState();

    char line[96];
    int y = 24;

    DrawText(framebuffer, 24, y, "FOLLOUP HARDWARE", 3);
    y += 44;

    std::snprintf(line, sizeof(line), "BAT %3d%% %4uMV %s", batt_percent, batt_mv,
                  charging ? "CHG" : (usb_present ? "USB" : "BAT"));
    DrawText(framebuffer, 24, y, line);

    y += kLineHeight;
    if (clock_valid) {
        std::snprintf(line, sizeof(line), "TIME %02d:%02d:%02d", clock_h, clock_m, clock_s);
    } else {
        std::snprintf(line, sizeof(line), "TIME RTC NOT READY");
    }
    DrawText(framebuffer, 24, y, line);

    y += kLineHeight;
    std::snprintf(line, sizeof(line), "BATT %.1fC", static_cast<double>(temp_c));
    DrawText(framebuffer, 24, y, line);

    y += kLineHeight;
    if (sd_mounted) {
        std::snprintf(line, sizeof(line), "SD MOUNTED %u MB FREE",
                      static_cast<unsigned>(sd_free_mb));
    } else {
        std::snprintf(line, sizeof(line), "SD NOT MOUNTED");
    }
    DrawText(framebuffer, 24, y, line);

    y += kLineHeight;
    if (wifi.connected) {
        std::snprintf(line, sizeof(line), "WIFI UP RSSI %d", wifi.rssi);
    } else {
        std::snprintf(line, sizeof(line), "WIFI DOWN");
    }
    DrawText(framebuffer, 24, y, line);

    y += kLineHeight + 12;
    std::snprintf(line, sizeof(line), "BTN %d: %.24s", s.button_events, s.last_button);
    DrawText(framebuffer, 24, y, line, 1);
}

// Called when the user selects AI Chat from the menu
void StartAiChat()
{
    s_ai_chat_requested_refresh = false;
    s_status.chat_state = ai_chat_service::State::kRecording;
    s_status.chat_response.clear();
    ai_chat_service::StartInteraction();
    SwitchToScreen(Screen::kAiChat);
    RefreshDisplay("ai chat start");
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
            s_menu_selection = (s_menu_selection > 0) ? s_menu_selection - 1 : 2;
            return RefreshDisplay("menu up");
        }
        if (event.button == button_service::ButtonId::kDown) {
            s_menu_selection = (s_menu_selection < 2) ? s_menu_selection + 1 : 0;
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
            } else if (s_menu_selection == 2) {
                // Start AI Chat
                StartAiChat();
                return;
            }
            return RefreshDisplay("menu toggle");
        }

        // Any other button: back to status screen
        SwitchToScreen(Screen::kStatus);
        return RefreshDisplay("back to status");
    }

    if (s_current_screen == Screen::kAiChat) {
        // Any button: go back to menu
        s_status.chat_state = ai_chat_service::State::kIdle;
        s_status.chat_response.clear();
        SwitchToScreen(Screen::kStatus);
        return RefreshDisplay("ai chat exit");
    }

    RefreshDisplay("button click");
}

void StatusTask(void*)
{
    // DrawStatusScreen reads RTC, battery, SD and Wi-Fi on-demand.
    // Also polls AI Chat service.
    while (true) {
        ai_chat_service::Poll();

        // Update live status from AI Chat service
        if (s_current_screen == Screen::kAiChat) {
            s_status.chat_state = ai_chat_service::GetState();
            s_status.chat_response = ai_chat_service::GetResponseText();

            // Refresh display on state changes during AI Chat
            static ai_chat_service::State s_prev_state = ai_chat_service::State::kIdle;
            if (s_status.chat_state != s_prev_state) {
                s_prev_state = s_status.chat_state;
                display_service::RequestPartialRefresh("ai chat state");
            }
        }

        vTaskDelay(pdMS_TO_TICKS(500));  // 500ms interval for AI Chat polling
    }
}

// DFS only. min_freq is the XTAL frequency (40 MHz on S3): the CPU drops there whenever
// no PM lock is held, and tickless idle parks the chip between timer ticks. max_freq
// stays 240 MHz so panel refreshes and Wi-Fi bursts are not slowed down.
// light_sleep_enable is false: auto light sleep (vApplicationSleep) sets a short timer
// wakeup on every idle entry, which makes our explicit esp_light_sleep_start() fail
// with ESP_ERR_SLEEP_TOO_SHORT_SLEEP_DURATION (== ESP_ERR_INVALID_ARG). The sleep_runtime
// schedule owns light sleep instead.
esp_err_t InitPowerManagement()
{
    esp_pm_config_t pm_config = {};
    pm_config.max_freq_mhz = CONFIG_ESP_DEFAULT_CPU_FREQ_MHZ;
    pm_config.min_freq_mhz = 40;  // XTAL
    pm_config.light_sleep_enable = false;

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
    // Install GPIO ISR service before any component that uses it (button, display, USB).
    // button_service with power_save calls gpio_install_isr_service internally but may
    // fail with ESP_INTR_FLAG_IRAM; pre-installing with a lower flag avoids the conflict.
    esp_err_t isr_ret = gpio_install_isr_service(ESP_INTR_FLAG_LOWMED);
    if (isr_ret != ESP_OK && isr_ret != ESP_ERR_INVALID_STATE) {
        ESP_RETURN_ON_ERROR(isr_ret, kTag, "gpio_install_isr_service failed");
    }

    ESP_RETURN_ON_ERROR(waveshare_board::EnablePowerHold(), kTag, "power hold failed");
    ESP_RETURN_ON_ERROR(power_service::Init(), kTag, "power service init failed");
    ESP_RETURN_ON_ERROR(power_service::EnablePowerHold(), kTag, "pmic power hold failed");

    wifi_service::Init();
    storage_service::Init();
    timezone_service::Init();

    ESP_RETURN_ON_ERROR(button_service::Init(), kTag, "button init failed");
    button_service::SetEventHandler(OnButtonEvent, nullptr);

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
