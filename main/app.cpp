#include <algorithm>
#include <ctime>
#include <cstdio>
#include <cstring>

#include <string>
#include <vector>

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
#include "design_tokens.h"
#include "keyboard_ui/bitmap_font.h"
#include "keyboard_ui/keyboard.h"
#include "keyboard_ui/keyboard_controller.h"
#include "keyboard_ui/password_input.h"
#include "keyboard_ui/render_utils.h"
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
    std::vector<ai_chat_service::Exchange> ai_history;
    std::string ai_transcript;
    std::string ai_response;
};
static LiveStatus s_status = {};
static ai_chat_service::State s_prev_ai_state = ai_chat_service::State::kIdle;
static int s_prev_upload_step = -1;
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
struct Glyph { uint32_t ch; uint8_t rows[7]; };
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
    // Cyrillic uppercase (Ё and А..Я). Lowercase maps to these, like the Latin letters.
    {0x0401, {0x0A, 0x1F, 0x10, 0x1E, 0x10, 0x10, 0x1F}},  // Ё
    {0x0410, {0x0E, 0x11, 0x11, 0x1F, 0x11, 0x11, 0x11}},  // А
    {0x0411, {0x1F, 0x10, 0x10, 0x1E, 0x11, 0x11, 0x0E}},  // Б
    {0x0412, {0x1E, 0x11, 0x11, 0x1E, 0x11, 0x11, 0x1E}},  // В
    {0x0413, {0x1F, 0x10, 0x10, 0x10, 0x10, 0x10, 0x10}},  // Г
    {0x0414, {0x0E, 0x09, 0x09, 0x09, 0x09, 0x1F, 0x11}},  // Д
    {0x0415, {0x1F, 0x10, 0x10, 0x1E, 0x10, 0x10, 0x1F}},  // Е
    {0x0416, {0x15, 0x0E, 0x04, 0x04, 0x04, 0x0E, 0x15}},  // Ж
    {0x0417, {0x0E, 0x11, 0x01, 0x06, 0x01, 0x11, 0x0E}},  // З
    {0x0418, {0x11, 0x11, 0x13, 0x15, 0x19, 0x11, 0x11}},  // И
    {0x0419, {0x0E, 0x11, 0x11, 0x13, 0x15, 0x19, 0x11}},  // Й
    {0x041A, {0x11, 0x12, 0x14, 0x18, 0x14, 0x12, 0x11}},  // К
    {0x041B, {0x0E, 0x09, 0x09, 0x09, 0x09, 0x09, 0x11}},  // Л
    {0x041C, {0x11, 0x1B, 0x15, 0x15, 0x11, 0x11, 0x11}},  // М
    {0x041D, {0x11, 0x11, 0x11, 0x1F, 0x11, 0x11, 0x11}},  // Н
    {0x041E, {0x0E, 0x11, 0x11, 0x11, 0x11, 0x11, 0x0E}},  // О
    {0x041F, {0x1F, 0x11, 0x11, 0x11, 0x11, 0x11, 0x11}},  // П
    {0x0420, {0x1E, 0x11, 0x11, 0x1E, 0x10, 0x10, 0x10}},  // Р
    {0x0421, {0x0E, 0x11, 0x10, 0x10, 0x10, 0x11, 0x0E}},  // С
    {0x0422, {0x1F, 0x04, 0x04, 0x04, 0x04, 0x04, 0x04}},  // Т
    {0x0423, {0x11, 0x11, 0x11, 0x0A, 0x04, 0x04, 0x04}},  // У
    {0x0424, {0x04, 0x0E, 0x15, 0x15, 0x15, 0x0E, 0x04}},  // Ф
    {0x0425, {0x11, 0x11, 0x0A, 0x04, 0x0A, 0x11, 0x11}},  // Х
    {0x0426, {0x11, 0x11, 0x11, 0x11, 0x11, 0x1F, 0x01}},  // Ц
    {0x0427, {0x11, 0x11, 0x11, 0x0F, 0x01, 0x01, 0x01}},  // Ч
    {0x0428, {0x15, 0x15, 0x15, 0x15, 0x15, 0x15, 0x1F}},  // Ш
    {0x0429, {0x15, 0x15, 0x15, 0x15, 0x15, 0x1F, 0x01}},  // Щ
    {0x042A, {0x18, 0x08, 0x08, 0x0E, 0x09, 0x09, 0x0E}},  // Ъ
    {0x042B, {0x11, 0x11, 0x11, 0x1D, 0x15, 0x15, 0x1D}},  // Ы
    {0x042C, {0x10, 0x10, 0x10, 0x1E, 0x11, 0x11, 0x1E}},  // Ь
    {0x042D, {0x0E, 0x11, 0x01, 0x07, 0x01, 0x11, 0x0E}},  // Э
    {0x042E, {0x12, 0x15, 0x15, 0x15, 0x15, 0x15, 0x12}},  // Ю
    {0x042F, {0x0F, 0x11, 0x11, 0x0F, 0x05, 0x09, 0x11}},  // Я
};

const uint8_t* GlyphFor(uint32_t cp) {
    if (cp >= 'a' && cp <= 'z') cp = cp - 'a' + 'A';
    if (cp >= 0x0430 && cp <= 0x044F) cp = cp - 0x0430 + 0x0410;  // а..я -> А..Я
    if (cp == 0x0451) cp = 0x0401;                                // ё -> Ё
    for (const Glyph& g : kGlyphs) if (g.ch == cp) return g.rows;
    return kGlyphs[0].rows;
}

void DrawGlyph(uint8_t* fb, int x, int y, uint32_t cp, int scale) {
    const uint8_t* rows = GlyphFor(cp);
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
    const std::string_view view(text);
    size_t index = 0;
    while (index < view.size()) {
        const uint32_t cp = epaper_font::DecodeUtf8(view, index);
        if (cp == 0) break;
        if (x + 6 * scale > display_service::PortraitWidth()) break;
        DrawGlyph(fb, x, y, cp, scale);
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

    std::snprintf(line, sizeof(line), "%s Networks (%d saved)",
                  s_wifi_selection == 2 ? ">" : " ",
                  static_cast<int>(wifi_service::GetSavedNetworks().size()));
    DrawText(fb, 24, y, line);
    y += kLineHeight;

    y = height - 40;
    DrawText(fb, 24, y, "SELECT: toggle/enter", 1);
    y += kLineHeight;
    DrawText(fb, 24, y, "SELECT hold: back", 1);
}

static bool IsSavedNetwork(const std::vector<wifi_service::SavedNetworkInfo>& saved,
                           const std::string& ssid) {
    for (const auto& entry : saved) {
        if (entry.ssid == ssid) {
            return true;
        }
    }
    return false;
}

static void DrawNetworksScreen(uint8_t* fb, int width, int height, void*) {
    std::memset(fb, 0xFF, static_cast<size_t>(width) * height / 8);
    DrawStatusLine(fb, width);

    wifi_service::ScanSnapshot snap = wifi_service::GetScanSnapshot();
    const std::vector<wifi_service::SavedNetworkInfo> saved = wifi_service::GetSavedNetworks();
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
            const char* saved_mark = IsSavedNetwork(saved, snap.networks[i].ssid) ? "*" : " ";
            std::snprintf(line, sizeof(line), "%c %s %s [%d]%s",
                          prefix, saved_mark, snap.networks[i].ssid.c_str(),
                          rssi, open ? " OPEN" : "");
            DrawText(fb, 24, y, line, 1);
            y += kLineHeight;
        }
        y = height - 24;
        DrawText(fb, 24, y, "SELECT: connect  (* = saved)", 1);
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

constexpr int kChatMarginX = 24;         // left/right margin of the conversation
constexpr int kChatUserMaxWidth = 280;   // my text is narrower: it hugs the right margin
constexpr int kChatAiMaxWidth = 360;     // the answer is wider and sits on the left
constexpr int kChatGap = 12;             // vertical gap between two messages
constexpr int kChatBubblePadX = 10;      // inner padding of my bubble
constexpr int kChatBubblePadY = 6;
constexpr int kChatBubbleRadius = 10;

enum class ChatSide { kUser, kAi };

// One message on the chat screen: pre-wrapped lines plus the geometry needed to place it.
struct ChatBlock {
    ChatSide side = ChatSide::kAi;
    std::vector<std::string> lines;
    int text_width = 0;  // widest line in pixels
    int box_height = 0;  // lines * line height (+ bubble padding for my own messages)
};

// Wraps `text` for its side: my messages sit in a light bubble on the right, the answers
// are plain text on the left. Russian arrives in UTF-8, so the Inter bitmap font (kBody)
// is used instead of the ASCII-only 5x7 one.
static ChatBlock MakeChatBlock(ChatSide side, const std::string& text) {
    ChatBlock block;
    block.side = side;
    if (text.empty()) {
        return block;
    }
    constexpr design::TypographyRole kRole = design::TypographyRole::kBody;
    const int max_width =
        side == ChatSide::kUser ? kChatUserMaxWidth : kChatAiMaxWidth;
    block.lines = keyboard_ui::WrapTextToWidth(kRole, text, max_width);
    for (const std::string& line : block.lines) {
        block.text_width = std::max(block.text_width, keyboard_ui::MeasureText(kRole, line));
    }
    block.box_height = static_cast<int>(block.lines.size()) * keyboard_ui::LineHeight(kRole);
    if (side == ChatSide::kUser) {
        block.box_height += 2 * kChatBubblePadY;
    }
    return block;
}

// Draws one message at `y` (clipped at `bottom_limit`) and returns the y below it.
static int DrawChatBlock(uint8_t* fb, int width, int height, int y, int bottom_limit,
                         const ChatBlock& block) {
    constexpr design::TypographyRole kRole = design::TypographyRole::kBody;
    const int line_height = keyboard_ui::LineHeight(kRole);
    if (block.lines.empty()) {
        return y;
    }
    const bool user = block.side == ChatSide::kUser;
    const int pad_x = user ? kChatBubblePadX : 0;
    const int pad_y = user ? kChatBubblePadY : 0;

    // A block that does not fit is clipped line by line, and its bubble shrinks with it.
    int drawable = 0;
    while (drawable < static_cast<int>(block.lines.size()) &&
           y + pad_y + (drawable + 1) * line_height <= bottom_limit) {
        ++drawable;
    }
    if (drawable == 0) {
        return y;
    }

    if (user) {
        const keyboard_ui::UiRect bubble = {
            width - kChatMarginX - block.text_width - 2 * pad_x,
            y,
            block.text_width + 2 * pad_x,
            drawable * line_height + 2 * pad_y,
        };
        keyboard_ui::FillRoundedPortraitRect(fb, display_service::RawWidth(),
                                             display_service::RawHeight(), width, height,
                                             bubble, kChatBubbleRadius,
                                             design::color::kGrayLight);
    }

    int line_y = y + pad_y;
    for (int i = 0; i < drawable; ++i) {
        const std::string& line = block.lines[i];
        int x = kChatMarginX;
        if (user) {
            x = width - kChatMarginX - pad_x - keyboard_ui::MeasureText(kRole, line);
            x = std::max(x, kChatMarginX);  // a single word wider than the bubble
        }
        keyboard_ui::DrawTypographyText(fb, display_service::RawWidth(),
                                        display_service::RawHeight(), width, height, x,
                                        line_y, line, kRole, design::color::kBlack);
        line_y += line_height;
    }
    return y + drawable * line_height + 2 * pad_y;
}

static void DrawAiChatScreen(uint8_t* fb, int width, int height, void*) {
    std::memset(fb, 0xFF, static_cast<size_t>(width) * height / 8);
    DrawStatusLine(fb, width);

    const int bottom = height - 40;  // keep the status/hint lines clear

    int y = 40;
    DrawText(fb, 24, y, "AI Chat", 3);
    y += 48;

    // Messages in chronological order. The in-flight transcript is not archived yet, so it
    // is appended while waiting.
    std::vector<ChatBlock> blocks;
    const auto add_block = [&](ChatSide side, const std::string& text) {
        if (text.empty()) {
            return;
        }
        blocks.push_back(MakeChatBlock(side, text));
    };
    for (const ai_chat_service::Exchange& exchange : s_status.ai_history) {
        add_block(ChatSide::kUser, exchange.transcript);
        add_block(ChatSide::kAi, exchange.response);
    }
    if (s_status.ai_state == ai_chat_service::State::kWaitingResponse) {
        add_block(ChatSide::kUser, s_status.ai_transcript);
    } else if (s_status.ai_state == ai_chat_service::State::kDisplaying &&
               s_status.ai_history.empty()) {
        // Nothing archived yet (empty or trimmed history): show the plain text instead.
        add_block(ChatSide::kAi, s_status.ai_response);
    }

    // There is no scrolling, so take as many newest messages as fit together with the gaps
    // and drop the older ones whole. If even the newest message is too tall, it is clipped
    // while drawing below.
    const int space = bottom - y;
    int used = 0;
    size_t first = blocks.size();
    while (first > 0) {
        const int need =
            blocks[first - 1].box_height + (first < blocks.size() ? kChatGap : 0);
        if (used + need > space) {
            break;
        }
        used += need;
        --first;
    }
    if (first == blocks.size() && !blocks.empty()) {
        first = blocks.size() - 1;
    }

    for (size_t index = first; index < blocks.size(); ++index) {
        if (index > first) {
            y += kChatGap;
        }
        y = DrawChatBlock(fb, width, height, y, bottom, blocks[index]);
    }

    // Status and hints always live on the same two lines at the bottom, so the history
    // stays in place while the state changes.
    const int footer_y = height - 32;
    switch (s_status.ai_state) {
    case ai_chat_service::State::kIdle:
        DrawText(fb, 24, footer_y, "Hold BOOT to speak", 2);
        DrawText(fb, 24, footer_y + kLineHeight, "Release to send", 1);
        break;

    case ai_chat_service::State::kRecording:
        DrawText(fb, 24, footer_y, "[Recording]", 2);
        DrawText(fb, 24, footer_y + kLineHeight, "Release BOOT to send", 1);
        break;

    case ai_chat_service::State::kUploading: {
        char line[32];
        std::snprintf(line, sizeof(line), "Sending... %d%%",
                      ai_chat_service::GetUploadProgressPercent());
        DrawText(fb, 24, footer_y, line, 2);
        break;
    }

    case ai_chat_service::State::kWaitingResponse:
        DrawText(fb, 24, footer_y, "Waiting...", 2);
        DrawText(fb, 24, footer_y + kLineHeight, "SELECT hold: back to menu", 1);
        break;

    case ai_chat_service::State::kDisplaying:
        DrawText(fb, 24, footer_y, "BOOT: new recording", 1);
        DrawText(fb, 24, footer_y + kLineHeight, "SELECT hold: back to menu", 1);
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
        s_status.ai_history = ai_chat_service::GetHistory();
        s_status.ai_transcript = ai_chat_service::GetTranscriptText();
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
                // StartRecording() may refuse (busy): show the real service state
                // instead of a hardcoded "Recording" that could stick forever.
                s_status.ai_state = ai_chat_service::GetState();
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
                s_status.ai_history = ai_chat_service::GetHistory();
                s_status.ai_transcript = ai_chat_service::GetTranscriptText();
                s_status.ai_response = ai_chat_service::GetResponseText();
                if (st == ai_chat_service::State::kUploading ||
                    st == ai_chat_service::State::kWaitingResponse ||
                    st == ai_chat_service::State::kDisplaying) {
                    display_service::RequestPartialRefresh("ai chat state");
                }
            }
            // The recognised speech arrives while the answer is still being generated,
            // so repaint as soon as it shows up instead of waiting for the state change.
            if (st == ai_chat_service::State::kWaitingResponse ||
                st == ai_chat_service::State::kDisplaying) {
                const std::string transcript = ai_chat_service::GetTranscriptText();
                if (transcript != s_status.ai_transcript) {
                    s_status.ai_transcript = transcript;
                    display_service::RequestPartialRefresh("ai transcript");
                }
            }
            // Upload progress: repaint on every 10% step so a slow link still shows life.
            if (st == ai_chat_service::State::kUploading) {
                const int step = ai_chat_service::GetUploadProgressPercent() / 10;
                if (step != s_prev_upload_step) {
                    s_prev_upload_step = step;
                    display_service::RequestPartialRefresh("upload progress");
                }
            } else {
                s_prev_upload_step = -1;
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