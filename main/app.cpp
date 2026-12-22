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
#include "keyboard_ui/keyboard.h"
#include "keyboard_ui/keyboard_controller.h"
#include "keyboard_ui/password_input.h"
#include "nvs_flash.h"
#include "power_service.h"
#include "rtc_time.h"
#include "wifi_service.h"
#include "sd_card.h"
#include "server_status_service.h"
#include "sleep_runtime.h"
#include "storage_service.h"
#include "timezone_service.h"
#include "waveshare_board.h"

namespace {

constexpr const char* kTag = "App";

// Screens
enum class Screen {
    kMainMenu,
    kWifiSettings,
    kNetworks,         // scanned network list
    kPasswordEntry,    // password entry screen
    kAiChat,
};

// Navigation state
static Screen s_current_screen = Screen::kMainMenu;
static int s_menu_selection = 0;        // 0 = AI Chat, 1 = Wi-Fi Settings
static int s_wifi_selection = 0;        // 0 = Wi-Fi toggle, 1 = AP toggle, 2 = Networks
static int s_network_selection = 0;     // selected network index

// Password entry state
static std::string s_password_ssid;     // SSID we're entering password for
static keyboard_ui::KeyboardState s_kb_state;

// Wi-Fi scan state (whether to trigger scan on entering network screen)
static bool s_network_scan_requested = false;
static bool s_connecting = false;
static int s_connection_result = 0;     // -1 = fail, 0 = none/pending, 1 = success

// Display refresh counter
static int s_partial_count = 0;
static constexpr int kPartialCountToFull = 20;

// Scan state tracking for one-shot refresh
static wifi_service::ScanState s_prev_scan_state = wifi_service::ScanState::kIdle;

// Live status (read by display, updated by status task)
struct LiveStatus {
    int batt_percent = 0;
    bool wifi_enabled = false;
    bool wifi_connected = false;
    std::string wifi_ssid;
    ai_chat_service::State ai_state = ai_chat_service::State::kIdle;
    std::string ai_response;
};
static LiveStatus s_status = {};
static ai_chat_service::State s_prev_ai_state = ai_chat_service::State::kIdle;
static server_status_service::Status s_prev_server_status = server_status_service::Status::kUnknown;

// ---------------------------------------------------------------------------
// Display helpers
// ---------------------------------------------------------------------------

void RefreshDisplay(const char* source) {
    if (++s_partial_count >= kPartialCountToFull) {
        s_partial_count = 0;
        (void)display_service::RequestFullRefresh("partial threshold");
    } else {
        (void)display_service::RequestPartialRefresh(source);
    }
}

// Keyboard row/col navigation helpers
static void KeyboardMoveSelection(int dx, int dy) {
    const auto& layout = keyboard_ui::GetKeyboardLayout(s_kb_state.layout);
    int cur_row = 0, cur_col = 0;
    keyboard_ui::KeyboardKeyAt(s_kb_state.layout, static_cast<size_t>(s_kb_state.selected_key_index),
                               &cur_row, &cur_col);
    if (layout.row_count == 0) return;

    // Move row
    int new_row = cur_row + dy;
    if (new_row < 0) new_row = 0;
    if (static_cast<size_t>(new_row) >= layout.row_count)
        new_row = static_cast<int>(layout.row_count) - 1;

    // Move column (wrap in row)
    int new_col = cur_col + dx;
    size_t row_key_count = layout.rows[new_row].key_count;
    if (row_key_count == 0) return;
    if (new_col < 0) new_col = static_cast<int>(row_key_count) - 1;
    if (static_cast<size_t>(new_col) >= row_key_count) new_col = 0;

    int flat = keyboard_ui::KeyboardFlatIndex(s_kb_state.layout, new_row, new_col);
    if (flat >= 0 && static_cast<size_t>(flat) < keyboard_ui::KeyboardKeyCount(s_kb_state.layout)) {
        s_kb_state.selected_key_index = flat;
    }
}

static keyboard_ui::KeyboardActionResult KeyboardActivateSelection() {
    return keyboard_ui::KeyboardController::ActivateFocusedKey(s_kb_state, false);
}

constexpr int kLineHeight = 26;

// 5x7 font
struct Glyph { char ch; uint8_t rows[7]; };
constexpr Glyph kGlyphs[] = {
    {' ', {0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00}},
    {'%', {0x19, 0x1A, 0x02, 0x04, 0x08, 0x0B, 0x13}},
    {'>', {0x00, 0x04, 0x08, 0x1F, 0x08, 0x04, 0x00}},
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

const uint8_t* GlyphFor(char c) {
    if (c >= 'a' && c <= 'z') c = static_cast<char>(c - 'a' + 'A');
    for (const Glyph& g : kGlyphs) if (g.ch == c) return g.rows;
    return kGlyphs[0].rows;
}

void DrawGlyph(uint8_t* fb, int x, int y, char c, int scale) {
    const uint8_t* rows = GlyphFor(c);
    const int w = display_service::PortraitWidth();
    const int h = display_service::PortraitHeight();
    for (int ry = 0; ry < 7; ++ry) {
        for (int rx = 0; rx < 5; ++rx) {
            if ((rows[ry] & (1U << (4 - rx))) == 0) continue;
            for (int sy = 0; sy < scale; ++sy) {
                for (int sx = 0; sx < scale; ++sx) {
                    int px = x + rx * scale + sx;
                    int py = y + ry * scale + sy;
                    if (px < 0 || py < 0 || px >= w || py >= h) continue;
                    int raw_x = py;
                    int raw_y = display_service::RawHeight() - 1 - px;
                    int idx = raw_y * (display_service::RawWidth() / 8) + (raw_x / 8);
                    fb[idx] &= static_cast<uint8_t>(~(0x80U >> (raw_x & 0x07)));
                }
            }
        }
    }
}

void DrawText(uint8_t* fb, int x, int y, const char* text, int scale = 2) {
    for (const char* p = text; *p; ++p) {
        if (x + 6 * scale > display_service::PortraitWidth()) break;
        DrawGlyph(fb, x, y, *p, scale);
        x += 6 * scale;
    }
}

static void DrawStatusLine(uint8_t* fb, int width) {
    char line[64];

    if (s_status.wifi_connected && !s_status.wifi_ssid.empty()) {
        std::snprintf(line, sizeof(line), "%.20s", s_status.wifi_ssid.c_str());
    } else {
        std::snprintf(line, sizeof(line), "WiFi:%s", s_status.wifi_enabled ? "ON" : "OFF");
    }
    DrawText(fb, 4, 4, line, 1);

    // Server reachability, centred: "AI+" when reachable, "AI-" when not.
    {
        const server_status_service::Status st = server_status_service::GetStatus();
        const char* mark = server_status_service::StatusLabel(st);
        int mark_w = static_cast<int>(std::strlen(mark)) * 6;
        int mark_x = (width - mark_w) / 2;
        if (mark_x > 140) {
            DrawText(fb, mark_x, 4, mark, 1);
        }
    }

    std::snprintf(line, sizeof(line), "BAT %d%%", s_status.batt_percent);
    int text_w = static_cast<int>(std::strlen(line)) * 6;
    DrawText(fb, width - text_w - 4, 4, line, 1);
}

// ---------------------------------------------------------------------------
// Screen renderers
// ---------------------------------------------------------------------------

static void DrawMainMenu(uint8_t* fb, int width, int height, void*) {
    std::memset(fb, 0xFF, static_cast<size_t>(width) * height / 8);
    DrawStatusLine(fb, width);

    int y = 40;
    DrawText(fb, 24, y, s_menu_selection == 0 ? "> AI Chat" : "  AI Chat", 3);
    y += 48;
    DrawText(fb, 24, y, s_menu_selection == 1 ? "> Wi-Fi Settings" : "  Wi-Fi Settings", 3);

    y = height - 40;
    DrawText(fb, 24, y, "UP/DOWN: navigate, SELECT: enter", 1);
    y += kLineHeight;
    DrawText(fb, 24, y, "SELECT hold: back to menu", 1);
}

static void DrawWifiSettings(uint8_t* fb, int width, int height, void*) {
    std::memset(fb, 0xFF, static_cast<size_t>(width) * height / 8);
    DrawStatusLine(fb, width);

    const wifi_service::UiState wifi = wifi_service::GetUiState();
    char line[96];
    int y = 40;

    DrawText(fb, 24, y, "Wi-Fi Settings", 3);
    y += 48;

    std::snprintf(line, sizeof(line), "%s Wi-Fi %s",
                  s_wifi_selection == 0 ? ">" : " ",
                  wifi.wifi_enabled ? "ON" : "OFF");
    DrawText(fb, 24, y, line);
    y += kLineHeight;

    std::snprintf(line, sizeof(line), "%s AP %s (%s)",
                  s_wifi_selection == 1 ? ">" : " ",
                  wifi.access_point_mode ? "ON" : "OFF",
                  wifi.ap_ssid.c_str());
    DrawText(fb, 24, y, line);
    y += kLineHeight;

    std::snprintf(line, sizeof(line), "%s Networks",
                  s_wifi_selection == 2 ? ">" : " ");
    DrawText(fb, 24, y, line);
    y += kLineHeight;

    y = height - 40;
    DrawText(fb, 24, y, "SELECT: toggle/enter", 1);
    y += kLineHeight;
    DrawText(fb, 24, y, "SELECT hold: back", 1);
}

static void DrawNetworksScreen(uint8_t* fb, int width, int height, void*) {
    std::memset(fb, 0xFF, static_cast<size_t>(width) * height / 8);
    DrawStatusLine(fb, width);

    wifi_service::ScanSnapshot snap = wifi_service::GetScanSnapshot();
    char line[128];
    int y = 40;

    DrawText(fb, 24, y, "Wi-Fi Networks", 3);
    y += 48;

    if (snap.state == wifi_service::ScanState::kRunning) {
        DrawText(fb, 24, y, "Scanning...", 2);
        y += kLineHeight;
        int cnt = (int)snap.networks.size();
        if (cnt > 0) {
            std::snprintf(line, sizeof(line), "(%d found so far)", cnt);
            DrawText(fb, 24, y, line, 1);
        }
    } else if (snap.networks.empty()) {
        DrawText(fb, 24, y, "No networks found", 2);
        y += kLineHeight;
        DrawText(fb, 24, y, "SELECT hold: back", 1);
    } else {
        int total = (int)snap.networks.size();
        // Show up to ~8 networks
        int start = s_network_selection;
        if (start > 0) {
            DrawText(fb, 24, y, "[...]", 1);
            y += kLineHeight;
        }
        for (int i = start; i < total && y < height - 32; ++i) {
            char prefix = (i == s_network_selection) ? '>' : ' ';
            int rssi = snap.networks[i].rssi;
            bool open = snap.networks[i].IsOpen();
            std::snprintf(line, sizeof(line), "%c %s [%d]%s",
                          prefix, snap.networks[i].ssid.c_str(),
                          rssi, open ? " OPEN" : "");
            DrawText(fb, 24, y, line, 1);
            y += kLineHeight;
        }
        y = height - 24;
        DrawText(fb, 24, y, "SELECT: connect", 1);
    }
}

static void DrawPasswordEntryScreen(uint8_t* fb, int width, int height, void*) {
    std::memset(fb, 0xFF, static_cast<size_t>(width) * height / 8);
    DrawStatusLine(fb, width);

    // Title
    int y = 36;
    DrawText(fb, 24, y, "Password for:", 2);
    y += 22;
    char ssid_trunc[40];
    std::snprintf(ssid_trunc, sizeof(ssid_trunc), "%.28s", s_password_ssid.c_str());
    DrawText(fb, 24, y, ssid_trunc, 2);
    y += 26;

    // Masked password line
    char line[96];
    int pw_len = std::min(static_cast<int>(s_kb_state.input.value_text.size()), 40);
    if (pw_len == 0) {
        std::snprintf(line, sizeof(line), "[ ... ]");
    } else {
        for (int i = 0; i < pw_len; ++i) line[i] = '*';
        line[pw_len] = '\0';
    }
    DrawText(fb, 24, y, line, 2);
    y += 28;

    // Draw keyboard panel using keyboard_ui
    keyboard_ui::KeyboardStyle style = {};
    style.screen_origin_y = y;
    style.screen_height = height - y;
    keyboard_ui::DrawKeyboard(fb, width / 8, height, width, height, s_kb_state, style);
}

static void DrawAiChatScreen(uint8_t* fb, int width, int height, void*) {
    std::memset(fb, 0xFF, static_cast<size_t>(width) * height / 8);
    DrawStatusLine(fb, width);

    char line[256];
    int y = 40;
    DrawText(fb, 24, y, "AI Chat", 3);
    y += 48;

    switch (s_status.ai_state) {
    case ai_chat_service::State::kIdle:
        DrawText(fb, 24, y, "Hold BOOT to speak", 2);
        y += 28;
        DrawText(fb, 24, y, "Release to send", 1);
        break;

    case ai_chat_service::State::kRecording:
        DrawText(fb, 24, y, "[Recording]", 3);
        y += 48;
        DrawText(fb, 24, y, "Release BOOT to send", 1);
        break;

    case ai_chat_service::State::kUploading:
        DrawText(fb, 24, y, "Sending...", 2);
        break;

    case ai_chat_service::State::kWaitingResponse:
        DrawText(fb, 24, y, "Waiting...", 2);
        y += 28;
        DrawText(fb, 24, y, "SELECT hold: back to menu", 1);
        break;

    case ai_chat_service::State::kDisplaying:
        DrawText(fb, 24, y, "Response:", 2);
        y += 28;
        if (!s_status.ai_response.empty()) {
            const char* p = s_status.ai_response.c_str();
            int col = 0;
            char word[64];
            int wi = 0;
            while (*p && y < height - 32) {
                if (*p == ' ' || *p == '\n') {
                    word[wi] = '\0';
                    if (col + wi > 38 && col > 0) { y += kLineHeight; col = 0; }
                    DrawText(fb, 24 + col * 6, y, word, 1);
                    col += wi + 1;
                    wi = 0;
                    if (*p == '\n') { y += kLineHeight; col = 0; }
                } else if (wi < 62) {
                    word[wi++] = *p;
                }
                ++p;
            }
            if (wi > 0) {
                word[wi] = '\0';
                if (col + wi > 38 && col > 0) y += kLineHeight;
                DrawText(fb, 24, y, word, 1);
            }
        }
        y = height - 32;
        DrawText(fb, 24, y, "BOOT: new recording", 1);
        y += kLineHeight;
        DrawText(fb, 24, y, "SELECT hold: back to menu", 1);
        break;
    }
}

static void SwitchToScreen(Screen screen) {
    s_current_screen = screen;
    switch (screen) {
    case Screen::kMainMenu:
        s_menu_selection = 0;
        s_connecting = false;
        s_connection_result = 0;
        display_service::SetScreenRenderer(DrawMainMenu, nullptr);
        break;
    case Screen::kWifiSettings:
        s_wifi_selection = 0;
        s_connecting = false;
        s_connection_result = 0;
        display_service::SetScreenRenderer(DrawWifiSettings, nullptr);
        break;
    case Screen::kNetworks:
        s_network_selection = 0;
        s_connecting = false;
        s_connection_result = 0;
        s_network_scan_requested = true;
        display_service::SetScreenRenderer(DrawNetworksScreen, nullptr);
        break;
    case Screen::kPasswordEntry:
        s_kb_state = keyboard_ui::KeyboardState{};
        s_kb_state.input.password_mode = true;
        s_kb_state.visible = true;
        display_service::SetScreenRenderer(DrawPasswordEntryScreen, nullptr);
        break;
    case Screen::kAiChat:
        s_status.ai_state = ai_chat_service::GetState();
        s_status.ai_response = ai_chat_service::GetResponseText();
        s_connecting = false;
        s_connection_result = 0;
        display_service::SetScreenRenderer(DrawAiChatScreen, nullptr);
        break;
    }
}

// ---------------------------------------------------------------------------
// Button handling
// ---------------------------------------------------------------------------

static void OnButtonEvent(const button_service::ButtonEventInfo& event, void*) {
    // Always notify user activity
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

    // Wire mapping:
    //   kAction (GPIO0 / BOOT)  -> walkie-talkie record (AI Chat) / password confirm
    //   kFunction (GPIO5)       -> SELECT (navigate / confirm / long press = back)
    //   kUp/kDown               -> navigation

    // --- Password entry screen: on-screen keyboard via keyboard_ui ---
    if (s_current_screen == Screen::kPasswordEntry) {
        s_kb_state.visible = true;

        // Key navigation + press logic via keyboard_controller:
        if (event.event == button_service::ButtonEvent::kSingleClick) {
            switch (event.button) {
                case button_service::ButtonId::kUp:
                    KeyboardMoveSelection(0, -1);
                    return RefreshDisplay("kb up");
                case button_service::ButtonId::kDown:
                    KeyboardMoveSelection(0, 1);
                    return RefreshDisplay("kb dn");
                case button_service::ButtonId::kAction:
                    KeyboardMoveSelection(-1, 0);
                    return RefreshDisplay("kb left");
                case button_service::ButtonId::kFunction:
                    KeyboardMoveSelection(1, 0);
                    return RefreshDisplay("kb right");
                default:
                    break;
            }
        } else if (event.event == button_service::ButtonEvent::kLongPressStart) {
            if (event.button == button_service::ButtonId::kFunction) {
                // Activate (type character, shift, backspace, submit...)
                auto result = KeyboardActivateSelection();
                if (result.intent == keyboard_ui::KeyboardIntent::kSubmit ||
                    result.intent == keyboard_ui::KeyboardIntent::kDismiss) {
                    if (!s_password_ssid.empty() && !s_kb_state.input.value_text.empty()) {
                        wifi_service::ConnectToNetwork(s_password_ssid, s_kb_state.input.value_text);
                        s_connecting = true;
                    }
                    SwitchToScreen(Screen::kNetworks);
                }
                return RefreshDisplay("kb act");
            }
            if (event.button == button_service::ButtonId::kAction) {
                // Done / connect
                if (!s_password_ssid.empty() && !s_kb_state.input.value_text.empty()) {
                    wifi_service::ConnectToNetwork(s_password_ssid, s_kb_state.input.value_text);
                    s_connecting = true;
                }
                SwitchToScreen(Screen::kNetworks);
                return RefreshDisplay("kb done");
            }
        } else if (event.event == button_service::ButtonEvent::kDoubleClick) {
            if (event.button == button_service::ButtonId::kFunction) {
                // Cancel back to network list
                SwitchToScreen(Screen::kNetworks);
                return RefreshDisplay("kb cancel");
            }
        }
        return;
    }

    // --- AI Chat: walkie-talkie recording via BOOT ---
    if (s_current_screen == Screen::kAiChat) {
        if (event.button == button_service::ButtonId::kAction) {
            if (event.event == button_service::ButtonEvent::kPressDown) {
                ai_chat_service::StartRecording();
                s_status.ai_state = ai_chat_service::State::kRecording;
                return RefreshDisplay("rec start");
            }
            // A long release emits both kLongPressUp and kPressUp, so StopAndSend()
            // may arrive twice; the state check inside makes the second call a no-op.
            if (event.event == button_service::ButtonEvent::kPressUp ||
                event.event == button_service::ButtonEvent::kSingleClick ||
                event.event == button_service::ButtonEvent::kLongPressUp) {
                ai_chat_service::StopAndSend();
                s_status.ai_state = ai_chat_service::GetState();
                return RefreshDisplay("rec stop");
            }
            return;
        }
    }

    // --- SELECT (kFunction / FN button) handling ---
    if (event.button == button_service::ButtonId::kFunction) {
        // Long press = back to main menu from any screen
        if (event.event == button_service::ButtonEvent::kLongPressStart) {
            SwitchToScreen(Screen::kMainMenu);
            return RefreshDisplay("back to menu");
        }
        // Single click (release after short press)
        if (event.event == button_service::ButtonEvent::kSingleClick) {
            switch (s_current_screen) {
            case Screen::kPasswordEntry:
                return;
            case Screen::kMainMenu:
                if (s_menu_selection == 0) {
                    SwitchToScreen(Screen::kAiChat);
                } else {
                    SwitchToScreen(Screen::kWifiSettings);
                }
                return RefreshDisplay("enter menu");
            case Screen::kWifiSettings:
                if (s_wifi_selection == 0) {
                    bool was = wifi_service::GetUiState().wifi_enabled;
                    wifi_service::SetWifiEnabled(!was);
                    ESP_LOGI(kTag, "Wi-Fi toggled %s", !was ? "ON" : "OFF");
                } else if (s_wifi_selection == 1) {
                    bool was = wifi_service::GetUiState().access_point_mode;
                    wifi_service::SetAccessPointEnabled(!was);
                    ESP_LOGI(kTag, "AP toggled %s", !was ? "ON" : "OFF");
                } else {
                    // Enter network list
                    SwitchToScreen(Screen::kNetworks);
                }
                return RefreshDisplay("wifi action");
            case Screen::kNetworks: {
                // Connect to selected network
                wifi_service::ScanSnapshot snap = wifi_service::GetScanSnapshot();
                if (s_network_selection >= 0 && s_network_selection < (int)snap.networks.size()) {
                    const auto& net = snap.networks[s_network_selection];
                    if (net.IsOpen()) {
                        wifi_service::ConnectToNetwork(net.ssid, "");
                        s_connecting = true;
                        // Stay on network screen; StatusTask will show connection result
                        return RefreshDisplay("connecting open");
                    } else {
                        // Go to password entry
                        s_password_ssid = net.ssid;
                        SwitchToScreen(Screen::kPasswordEntry);
                        return RefreshDisplay("password entry");
                    }
                }
                return;
            }
            case Screen::kAiChat:
                return;
            }
            return;
        }
        return;
    }

    // --- UP/DOWN navigation ---
    if (event.event == button_service::ButtonEvent::kSingleClick) {
        if (event.button == button_service::ButtonId::kUp) {
            switch (s_current_screen) {
            case Screen::kMainMenu:
                s_menu_selection = (s_menu_selection > 0) ? s_menu_selection - 1 : 1;
                return RefreshDisplay("menu up");
            case Screen::kWifiSettings:
                s_wifi_selection = (s_wifi_selection > 0) ? s_wifi_selection - 1 : 2;
                return RefreshDisplay("wifi up");
            case Screen::kNetworks: {
                wifi_service::ScanSnapshot snap = wifi_service::GetScanSnapshot();
                if (!snap.networks.empty()) {
                    int prev = s_network_selection;
                    s_network_selection = (prev > 0) ? prev - 1 : (int)snap.networks.size() - 1;
                    if (s_network_selection != prev) RefreshDisplay("net up");
                }
                return;
            }
            default:
                return;
            }
        }
        if (event.button == button_service::ButtonId::kDown) {
            switch (s_current_screen) {
            case Screen::kMainMenu:
                s_menu_selection = (s_menu_selection < 1) ? s_menu_selection + 1 : 0;
                return RefreshDisplay("menu down");
            case Screen::kWifiSettings:
                s_wifi_selection = (s_wifi_selection < 2) ? s_wifi_selection + 1 : 0;
                return RefreshDisplay("wifi down");
            case Screen::kNetworks: {
                wifi_service::ScanSnapshot snap = wifi_service::GetScanSnapshot();
                if (!snap.networks.empty()) {
                    int prev = s_network_selection;
                    s_network_selection = (prev + 1) % (int)snap.networks.size();
                    if (s_network_selection != prev) RefreshDisplay("net down");
                }
                return;
            }
            default:
                return;
            }
        }
    }
}

// ---------------------------------------------------------------------------
// Background tasks
// ---------------------------------------------------------------------------

static void StatusTask(void*) {
    while (true) {
        // Trigger network scan if requested
        if (s_network_scan_requested && s_current_screen == Screen::kNetworks) {
            s_network_scan_requested = false;
            wifi_service::StartNetworkScan();
        }

        // Poll AI Chat service
        ai_chat_service::Poll();

        // Update live status from readings
        {
            power_service::Status power = {};
            if (power_service::ReadStatus(&power) == ESP_OK) {
                s_status.batt_percent = power.battery.state_of_charge_percent;
            }
        }
        {
            const wifi_service::UiState wifi = wifi_service::GetUiState();
            s_status.wifi_enabled = wifi.wifi_enabled;
            s_status.wifi_connected = wifi.connected;
            s_status.wifi_ssid = wifi.ssid;
        }

        // AI Chat state tracking
        if (s_current_screen == Screen::kAiChat) {
            ai_chat_service::State st = ai_chat_service::GetState();
            if (st != s_prev_ai_state) {
                s_prev_ai_state = st;
                s_status.ai_state = st;
                s_status.ai_response = ai_chat_service::GetResponseText();
                if (st == ai_chat_service::State::kUploading ||
                    st == ai_chat_service::State::kWaitingResponse ||
                    st == ai_chat_service::State::kDisplaying) {
                    display_service::RequestPartialRefresh("ai chat state");
                }
            }
        }

        // Server reachability: repaint the status line when it changes.
        {
            const server_status_service::Status st = server_status_service::GetStatus();
            if (st != s_prev_server_status) {
                s_prev_server_status = st;
                display_service::RequestPartialRefresh("server status");
            }
        }

        // Networks screen: refresh when scan completes
        if (s_current_screen == Screen::kNetworks) {
            wifi_service::ScanSnapshot snap = wifi_service::GetScanSnapshot();
            if ((snap.state == wifi_service::ScanState::kComplete ||
                 snap.state == wifi_service::ScanState::kFailed) &&
                snap.state != s_prev_scan_state) {
                s_prev_scan_state = snap.state;
                display_service::RequestPartialRefresh("scan done");
            } else if (snap.state == wifi_service::ScanState::kRunning) {
                s_prev_scan_state = wifi_service::ScanState::kRunning;
            }
        }

        vTaskDelay(pdMS_TO_TICKS(300));
    }
}

// ---------------------------------------------------------------------------
// Power management
// ---------------------------------------------------------------------------

esp_err_t InitPowerManagement() {
    esp_pm_config_t pm_config = {};
    pm_config.max_freq_mhz = CONFIG_ESP_DEFAULT_CPU_FREQ_MHZ;
    pm_config.min_freq_mhz = 40;
    pm_config.light_sleep_enable = false;
    esp_err_t err = esp_pm_configure(&pm_config);
    if (err != ESP_OK) ESP_LOGW(kTag, "esp_pm_configure failed: %s", esp_err_to_name(err));
    return err;
}

esp_err_t InitHardware() {
    esp_err_t isr_ret = gpio_install_isr_service(ESP_INTR_FLAG_LOWMED);
    if (isr_ret != ESP_OK && isr_ret != ESP_ERR_INVALID_STATE) {
        ESP_RETURN_ON_ERROR(isr_ret, kTag, "gpio_install_isr_service failed");
    }

    ESP_RETURN_ON_ERROR(waveshare_board::EnablePowerHold(), kTag, "power hold failed");
    ESP_RETURN_ON_ERROR(power_service::Init(), kTag, "power init failed");
    ESP_RETURN_ON_ERROR(power_service::EnablePowerHold(), kTag, "pmic hold failed");

    wifi_service::Init();
    storage_service::Init();
    timezone_service::Init();
    // Brings up esp_netif/lwIP and starts the saved Wi-Fi connection. Without this
    // the first HTTP request fails with "Invalid mbox in getaddrinfo".
    wifi_service::Start();

    ESP_RETURN_ON_ERROR(button_service::Init(), kTag, "button init failed");
    button_service::SetEventHandler(OnButtonEvent, nullptr);

    ESP_RETURN_ON_ERROR(sleep_runtime::Init(), kTag, "sleep init failed");
    (void)InitPowerManagement();

    server_status_service::Init();

    return ESP_OK;
}

}  // namespace

namespace app {

void Run() {
    ESP_LOGI(kTag, "Booting with new UI (menu + walkie-talkie AI Chat + WiFi networks)");
    ESP_ERROR_CHECK(InitHardware());

    ESP_ERROR_CHECK(display_service::Init());
    display_service::SetScreenRenderer(DrawMainMenu, nullptr);

    s_partial_count = 0;
    (void)display_service::RequestPartialRefresh("initial screen");

    device_sleep_service::NotifyNoMotionStarted();

    xTaskCreatePinnedToCore(StatusTask, "app_status", 4096, nullptr, 4, nullptr, 1);
    ESP_LOGI(kTag, "Bring-up complete");
}

}  // namespace app