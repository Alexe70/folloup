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
static std::string s_password_buf;      // accumulated password

// On-screen keyboard layout for password entry
// Row 0: q w e r t y u i o p
// Row 1: a s d f g h j k l
// Row 2: Shift z x c v b n m Bksp
// Row 3: 123 Space . Done
// Row 2 (sym): 1 2 3 4 5 6 7 8 9 0
// Row 3 (sym): ABC @ # $ % & - + ( ) /
// Row 4 (sym): Shift . , ? ! ' " : Done
enum class KbRow { kRow0, kRow1, kRow2, kRow3, kRow4 };
enum class KbMode { kLetters, kSymbols };
static KbMode s_kb_mode = KbMode::kLetters;
static bool s_kb_shift = false;  // true = uppercase in letters mode
static int s_kb_row = 0;          // current row (0-3 or 0-4)
static int s_kb_col = 0;          // current column in row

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
    ai_chat_service::State ai_state = ai_chat_service::State::kIdle;
    std::string ai_response;
};
static LiveStatus s_status = {};
static ai_chat_service::State s_prev_ai_state = ai_chat_service::State::kIdle;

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
    char line[48];
    std::snprintf(line, sizeof(line), "WiFi:%s", s_status.wifi_enabled ? "ON" : "OFF");
    DrawText(fb, 4, 4, line, 1);
    std::snprintf(line, sizeof(line), "BAT %d%%", s_status.batt_percent);
    int text_w = std::strlen(line) * 6;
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

// ---------------------------------------------------------------------------
// On-screen keyboard helpers
// ---------------------------------------------------------------------------

struct KbKey { char ch; bool special; };

// Returns keys for a row in current mode
static void GetRowKeys(int row, bool shift, KbMode mode, KbKey* out, int* count) {
    static const KbKey kLettersRows[4][10] = {
        {{'q'},{'w'},{'e'},{'r'},{'t'},{'y'},{'u'},{'i'},{'o'},{'p'}},
        {{'a'},{'s'},{'d'},{'f'},{'g'},{'h'},{'j'},{'k'},{'l'},{0, true}},
        {{'z', true},{'z'},{'x'},{'c'},{'v'},{'b'},{'n'},{'m'},{0, true /* Bksp */},{0, true}},
        {{'1', true},{' ', true},{'.', true},{0, true /* Done */},{0, true},{0, true},{0, true},{0, true},{0, true},{0, true}},
    };
    static const KbKey kLettersShiftRows[4][10] = {
        {{'Q'},{'W'},{'E'},{'R'},{'T'},{'Y'},{'U'},{'I'},{'O'},{'P'}},
        {{'A'},{'S'},{'D'},{'F'},{'G'},{'H'},{'J'},{'K'},{'L'},{0, true}},
        {{'z', true},{'Z'},{'X'},{'C'},{'V'},{'B'},{'N'},{'M'},{0, true},{0, true}},
        {{'1', true},{' ', true},{'.', true},{0, true},{0, true},{0, true},{0, true},{0, true},{0, true},{0, true}},
    };
    static const KbKey kSymbolRows[5][10] = {
        {{'1'},{'2'},{'3'},{'4'},{'5'},{'6'},{'7'},{'8'},{'9'},{'0'}},
        {{'@'},{'#'},{'$'},{'%'},{'&'},{'-'},{'+'},{'('},{')'},{'/'}},
        {{0, true /* ABC */},{'.'},{','},{'?'},{'!'},{'\''},{'"'},{':'},{'{', true /* Bksp */},{0, true}},
        {{0, true /* ABC */},{' ', true},{0, true /* Done */},{0, true},{0, true},{0, true},{0, true},{0, true},{0, true},{0, true}},
    };
    if (mode == KbMode::kLetters) {
        auto& src = shift ? kLettersShiftRows[row] : kLettersRows[row];
        int cnt = (row == 0) ? 10 : (row == 1) ? 9 : 8;
        // Row 2: {Shift, z..m, Bksp} -> 9 items, row 3: {123, Space, ., Done} -> 4 items
        if (row == 2) cnt = shift ? 9 : 9; // Shift works differently
        for (int i = 0; i < cnt; ++i) out[i] = src[i];
        *count = cnt;
    } else {
        int cnt = (row == 0) ? 10 : (row == 1) ? 10 : 9;
        if (row == 3) cnt = 3;  // ABC, Space, Done
        for (int i = 0; i < cnt; ++i) out[i] = kSymbolRows[row][i];
        *count = cnt;
    }
}

static const char* KbKeyLabel(KbKey key, int index_in_row, KbMode mode, int row) {
    static char buf[8];
    if (key.special) {
        if (row == 2 && index_in_row == 0) return mode == KbMode::kLetters ? "Shift" : "ABC";
        if (row == 2 && (index_in_row == 8 || (mode == KbMode::kSymbols && index_in_row == 8))) return "Bksp";
        if (row == 3) {
            if (index_in_row == 0) return mode == KbMode::kLetters ? "123" : "ABC";
            if (index_in_row == 1) return "Space";
            if (index_in_row == 2 || index_in_row == 3) return "Done";
        }
        if (row == 1 && index_in_row == 9) return "";
    }
    buf[0] = key.ch;
    buf[1] = '\0';
    return buf;
}

static void DrawPasswordEntryScreen(uint8_t* fb, int width, int height, void*) {
    std::memset(fb, 0xFF, static_cast<size_t>(width) * height / 8);
    DrawStatusLine(fb, width);

    int y = 36;
    DrawText(fb, 24, y, "Password for:", 1);
    y += 14;
    char ssid_trunc[40];
    std::snprintf(ssid_trunc, sizeof(ssid_trunc), "%.28s", s_password_ssid.c_str());
    DrawText(fb, 24, y, ssid_trunc, 2);
    y += 32;

    // Show password field (masked)
    char masked[64];
    int pwlen = (int)s_password_buf.size();
    if (pwlen > 56) {
        std::snprintf(masked, sizeof(masked), "(%d chars)", pwlen);
    } else {
        for (int i = 0; i < pwlen; ++i) masked[i] = '*';
        masked[pwlen] = '\0';
    }
    DrawText(fb, 24, y, masked, 1);
    y += 20;

    // Instructions
    DrawText(fb, 4, y, "UP/DN: row, FN: next key, FN hold: press", 1);
    y += 14;
    DrawText(fb, 4, y, "BOOT: prev key, BOOT hold: connect", 1);
    y += 14;

    // Draw keyboard
    y += 8;
    int kbd_start_y = y;
    int kbd_height = height - y - 8;
    int row_h = kbd_height / 4;
    if (row_h < 18) row_h = 18;

    // Draw row indicator (green/active)
    for (int r = 0; r < 4; ++r) {
        KbKey keys[10];
        int cnt = 0;
        GetRowKeys(r, s_kb_shift, s_kb_mode, keys, &cnt);
        int ry = kbd_start_y + r * row_h;

        // Show row number or active indicator
        char act = (r == s_kb_row) ? '>' : ' ';
        char row_label[4] = {act, '0' + (char)r, ':', '\0'};
        DrawText(fb, 4, ry, row_label, 1);

        // Draw keys in row
        int key_x = 32;
        for (int i = 0; i < cnt; ++i) {
            if (key_x + 10 * 6 > width) break;
            char label[8];
            const char* lbl = KbKeyLabel(keys[i], i, s_kb_mode, r);
            if (r == s_kb_row && i == s_kb_col) {
                // Active key: draw as [key]
                std::snprintf(label, sizeof(label), "[%s]", lbl);
            } else {
                std::snprintf(label, sizeof(label), " %s ", lbl);
            }
            DrawText(fb, key_x, ry, label, 1);
            key_x += (int)std::strlen(label) * 6 + 2;
        }
    }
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
        s_kb_mode = KbMode::kLetters;
        s_kb_shift = false;
        s_kb_row = 0;
        s_kb_col = 0;
        s_password_buf.clear();
        display_service::SetScreenRenderer(DrawPasswordEntryScreen, nullptr);
        break;
    case Screen::kAiChat:
        s_status.ai_state = ai_chat_service::GetState();
        s_status.ai_response = ai_chat_service::GetResponseText();
        s_connecting = false;
        s_connection_result = 0;
        display_service::SetScreenRenderer(DrawAiChatScreen, nullptr);

// A helper to press the key at current row/col (for on-screen keyboard)
static void OnPressKeyboardKey() {
    KbKey keys[10];
    int cnt = 0;
    GetRowKeys(s_kb_row, s_kb_shift, s_kb_mode, keys, &cnt);
    if (s_kb_col >= cnt) return;

    KbKey key = keys[s_kb_col];
    if (!key.special) {
        s_password_buf += key.ch;
        if (s_kb_mode == KbMode::kLetters && s_kb_shift) s_kb_shift = false;
        RefreshDisplay("kb char");
        return;
    }

    bool in_letters = (s_kb_mode == KbMode::kLetters);
    bool in_symbols = !in_letters;

    if (in_letters && s_kb_row == 2) {
        if (s_kb_col == 0) { s_kb_shift = !s_kb_shift; RefreshDisplay("kb shift"); return; }
        if (s_kb_col == 8) { if (!s_password_buf.empty()) { s_password_buf.pop_back(); RefreshDisplay("kb bksp"); } return; }
        return;
    }
    if (in_letters && s_kb_row == 3) {
        if (s_kb_col == 0) { s_kb_mode = KbMode::kSymbols; s_kb_row = 0; s_kb_col = 0; RefreshDisplay("kb sym"); return; }
        if (s_kb_col == 1) { s_password_buf += ' '; RefreshDisplay("kb char"); return; }
        if (s_kb_col == 2) { s_password_buf += '.'; RefreshDisplay("kb char"); return; }
        if (!s_password_ssid.empty() && !s_password_buf.empty()) wifi_service::ConnectToNetwork(s_password_ssid, s_password_buf);
        s_connecting = true;
        SwitchToScreen(Screen::kNetworks);
        RefreshDisplay("conn start");
        return;
    }
    if (in_symbols && s_kb_row == 2) {
        if (s_kb_col == 0) { s_kb_mode = KbMode::kLetters; s_kb_row = 2; s_kb_col = 0; RefreshDisplay("kb abc"); return; }
        if (s_kb_col == 8) { if (!s_password_buf.empty()) { s_password_buf.pop_back(); RefreshDisplay("kb bksp"); } return; }
        return;
    }
    if (in_symbols && s_kb_row == 3) {
        if (s_kb_col == 0) { s_kb_mode = KbMode::kLetters; s_kb_row = 2; s_kb_col = 0; RefreshDisplay("kb abc"); return; }
        if (s_kb_col == 1) { s_password_buf += ' '; RefreshDisplay("kb char"); return; }
        if (!s_password_ssid.empty() && !s_password_buf.empty()) wifi_service::ConnectToNetwork(s_password_ssid, s_password_buf);
        s_connecting = true;
        SwitchToScreen(Screen::kNetworks);
        RefreshDisplay("conn start");
        return;
    }
}

}  // namespace
}  // namespace
