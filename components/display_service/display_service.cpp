#include "display_service.h"

#include <algorithm>
#include <atomic>
#include <cstring>
#include <mutex>

#include "design_tokens.h"
#include "epaper_panel.h"
#include "esp_check.h"
#include "esp_log.h"
#include "followup_task_config.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "project_assets.h"
#include "waveshare_board_config.h"

namespace display_service {
namespace {

constexpr const char* kTag = "DisplayService";
constexpr int kPortraitWidth = WAVESHARE_EPD_HEIGHT;
constexpr int kPortraitHeight = WAVESHARE_EPD_WIDTH;
constexpr int kSplashLogoGap = design::spacing::k16;
constexpr uint32_t kDisplayTaskStackWords = 4096;

enum class DisplayCommandType {
    kRender,
};

// Caller tag carried with each queued command so the "Display command requested" log
// names what invoked the refresh. A fixed buffer (not a const char*) so it copies by
// value through the FreeRTOS queue and stays valid when the display task logs it on
// another thread.
constexpr size_t kCommandSourceLen = 48;

struct DisplayCommand {
    DisplayCommandType type = DisplayCommandType::kRender;
    RefreshRequest refresh_request = {};
    char source[kCommandSourceLen] = "?";
};

void SetCommandSource(DisplayCommand& command, const char* source)
{
    strlcpy(command.source, source != nullptr ? source : "?", sizeof(command.source));
}

bool s_initialized = false;
QueueHandle_t s_command_queue = nullptr;
TaskHandle_t s_display_task = nullptr;
std::mutex s_panel_mutex;
std::mutex s_command_queue_mutex;
bool s_display_sleeping = false;
std::atomic<bool> s_refresh_in_progress = false;
ScreenRenderer s_screen_renderer = nullptr;
void* s_screen_renderer_context = nullptr;

class RefreshBusyGuard {
public:
    RefreshBusyGuard()
    {
        s_refresh_in_progress.store(true, std::memory_order_relaxed);
    }

    ~RefreshBusyGuard()
    {
        s_refresh_in_progress.store(false, std::memory_order_relaxed);
    }

    RefreshBusyGuard(const RefreshBusyGuard&) = delete;
    RefreshBusyGuard& operator=(const RefreshBusyGuard&) = delete;
};

EpaperPanelConfig BuildPanelConfig()
{
    EpaperPanelConfig config = {};
    // Waveshare: the EPD owns a dedicated SPI3 bus, so the panel initializes and
    // manages the bus itself (no shared-bus coordination, write-only, no MISO).
    config.spi_host = WAVESHARE_EPD_SPI_HOST;
    config.cs = WAVESHARE_EPD_CS_PIN;
    config.dc = WAVESHARE_EPD_DC_PIN;
    config.rst = WAVESHARE_EPD_RST_PIN;
    config.busy = WAVESHARE_EPD_BUSY_PIN;
    config.mosi = WAVESHARE_EPD_MOSI_PIN;
    config.miso = WAVESHARE_EPD_MISO_PIN;
    config.sck = WAVESHARE_EPD_SCK_PIN;
    config.external_spi_bus = false;
    config.buffer_len = WAVESHARE_EPD_BUFFER_LEN;
    config.busy_timeout_ms = 10000;
    config.reset_low_ms = 2;
    config.reset_high_ms = 50;
    config.busy_level = 1;
    return config;
}

EpaperPanel& Panel()
{
    static EpaperPanel panel(WAVESHARE_EPD_WIDTH, WAVESHARE_EPD_HEIGHT, BuildPanelConfig());
    return panel;
}

bool AssetPixelSet(const EmbeddedImageAsset& asset, int x, int y)
{
    if (asset.data == nullptr || x < 0 || y < 0 || x >= asset.width || y >= asset.height) {
        return false;
    }

    const size_t byte_index =
        static_cast<size_t>(y) * asset.stride_bytes + static_cast<size_t>(x / 8);
    const uint8_t bit_mask = static_cast<uint8_t>(0x80U >> (x & 0x07));
    return (asset.data[byte_index] & bit_mask) != 0;
}

void DrawRawPixel(uint8_t* framebuffer, int x, int y, bool black)
{
    if (framebuffer == nullptr || x < 0 || y < 0 || x >= WAVESHARE_EPD_WIDTH ||
        y >= WAVESHARE_EPD_HEIGHT) {
        return;
    }

    const size_t index = static_cast<size_t>(y) * (WAVESHARE_EPD_WIDTH / 8) +
                         static_cast<size_t>(x / 8);
    const uint8_t mask = static_cast<uint8_t>(0x80U >> (x & 0x07));
    if (black) {
        framebuffer[index] &= static_cast<uint8_t>(~mask);
    } else {
        framebuffer[index] |= mask;
    }
}

void DrawPortraitPixel(uint8_t* framebuffer, int x, int y, bool black)
{
    if (x < 0 || y < 0 || x >= kPortraitWidth || y >= kPortraitHeight) {
        return;
    }

    const int raw_x = y;
    const int raw_y = WAVESHARE_EPD_HEIGHT - 1 - x;
    DrawRawPixel(framebuffer, raw_x, raw_y, black);
}

void DrawPortraitMonoAsset(uint8_t* framebuffer, int x, int y, const EmbeddedImageAsset* asset)
{
    if (framebuffer == nullptr || asset == nullptr || asset->format != ImageFormat::kMono1) {
        return;
    }

    for (int row = 0; row < asset->height; ++row) {
        for (int col = 0; col < asset->width; ++col) {
            if (AssetPixelSet(*asset, col, row)) {
                DrawPortraitPixel(framebuffer, x + col, y + row, true);
            }
        }
    }
}

void DrawSplashScreen(uint8_t* framebuffer)
{
    const EmbeddedImageAsset* followup_logo =
        project_assets::GetLogo(EmbeddedLogoId::kFollowupLogo);
    const EmbeddedImageAsset* alxv_logo =
        project_assets::GetLogo(EmbeddedLogoId::kAlxvLabsLogo);
    if (framebuffer == nullptr || followup_logo == nullptr || alxv_logo == nullptr) {
        return;
    }

    const int content_width = std::max<int>(followup_logo->width, alxv_logo->width);
    const int content_height = static_cast<int>(followup_logo->height) + kSplashLogoGap +
                               static_cast<int>(alxv_logo->height);
    const int content_x = (kPortraitWidth - content_width) / 2;
    const int content_y = (kPortraitHeight - content_height) / 2;

    const int followup_x = content_x + (content_width - followup_logo->width) / 2;
    const int followup_y = content_y;
    DrawPortraitMonoAsset(framebuffer, followup_x, followup_y, followup_logo);

    const int alxv_x = content_x + (content_width - alxv_logo->width) / 2;
    const int alxv_y = followup_y + followup_logo->height + kSplashLogoGap;
    DrawPortraitMonoAsset(framebuffer, alxv_x, alxv_y, alxv_logo);
}

void LogMetrics(const EpaperPanelMetrics& metrics)
{
    ESP_LOGI(kTag,
             "refresh metrics: busy=%lldus spi=%lldus reset=%lldus trigger=%lldus init=%lldus",
             static_cast<long long>(metrics.panel_busy_us),
             static_cast<long long>(metrics.spi_transfer_us),
             static_cast<long long>(metrics.reset_sequence_us),
             static_cast<long long>(metrics.trigger_us),
             static_cast<long long>(metrics.init_ready_us));
}

const char* RefreshModeName(RefreshMode refresh_mode)
{
    switch (refresh_mode) {
        case RefreshMode::kPartial:
            return "partial";
        case RefreshMode::kFast:
            return "fast";
        case RefreshMode::kFull:
            return "full";
        default:
            return "unknown";
    }
}

const char* RefreshScopeName(RefreshScope scope)
{
    switch (scope) {
        case RefreshScope::kRegion:
            return "region";
        case RefreshScope::kScreen:
        default:
            return "screen";
    }
}

esp_err_t RefreshForMode(EpaperPanel& panel, RefreshMode refresh_mode)
{
    // Logged on every panel drive so a refresh complaint can be read off the device
    // instead of inferred: which waveform actually ran and in what order relative to
    // the other refreshes a caller kicks off.
    ESP_LOGI(kTag, "panel drive: mode=%s", RefreshModeName(refresh_mode));
    switch (refresh_mode) {
        case RefreshMode::kFull:
            return panel.RefreshFullBase();
        case RefreshMode::kFast:
            return panel.RefreshFastBase();
        case RefreshMode::kPartial:
        default:
            return panel.RefreshPartialFullScreen();
    }
}

void RenderActiveScreen(uint8_t* framebuffer)
{
    const ScreenRenderer renderer = s_screen_renderer;
    if (renderer != nullptr) {
        renderer(framebuffer, kPortraitWidth, kPortraitHeight, s_screen_renderer_context);
        return;
    }
    // No app renderer registered yet: leave the frame blank rather than driving
    // whatever was left in the buffer.
    std::memset(framebuffer, 0xFF, WAVESHARE_EPD_BUFFER_LEN);
}

esp_err_t RenderAndDriveLocked(const RefreshRequest& refresh_request)
{
    EpaperPanel& panel = Panel();
    RenderActiveScreen(panel.framebuffer());

    // Nothing on the glass would change: skip the panel drive entirely, so a repaint
    // request that renders the same frame cannot flash the screen.
    if (!panel.HasFrameDelta()) {
        ESP_LOGI(kTag, "Render skipped: frame unchanged (mode=%s)",
                 RefreshModeName(refresh_request.refresh_mode));
        return ESP_OK;
    }

    RefreshBusyGuard refresh_busy;
    esp_err_t err = ESP_OK;
    if (refresh_request.scope == RefreshScope::kRegion &&
        refresh_request.refresh_mode == RefreshMode::kPartial) {
        // Renders the whole frame and lets the driver drive only the rendered pixel
        // delta (EpaperPanel::RefreshChangedRegion), skipping entirely when nothing
        // changed. The delta is derived from the framebuffer vs the glass shadow, so a
        // partial refresh can never strand a changed pixel.
        err = panel.RefreshChangedRegion();
    } else {
        err = RefreshForMode(panel, refresh_request.refresh_mode);
    }
    if (err != ESP_OK) {
        return err;
    }

    LogMetrics(panel.metrics());
    return ESP_OK;
}

esp_err_t EnqueueDisplayCommand(const DisplayCommand& incoming)
{
    if (s_command_queue == nullptr) {
        return ESP_ERR_INVALID_STATE;
    }

    std::lock_guard<std::mutex> lock(s_command_queue_mutex);

    DisplayCommand merged = incoming;
    DisplayCommand pending = {};
    if (xQueuePeek(s_command_queue, &pending, 0) == pdTRUE &&
        pending.type == DisplayCommandType::kRender &&
        incoming.type == DisplayCommandType::kRender) {
        merged.refresh_request =
            MergeRefreshRequest(pending.refresh_request, incoming.refresh_request);
    }

    return xQueueOverwrite(s_command_queue, &merged) == pdPASS ? ESP_OK : ESP_FAIL;
}

void DisplayTask(void*)
{
    DisplayCommand command = {};
    while (true) {
        if (xQueueReceive(s_command_queue, &command, portMAX_DELAY) != pdTRUE) {
            continue;
        }

        ESP_LOGI(kTag,
                 "Display command requested: mode=%s scope=%s source=%s",
                 RefreshModeName(command.refresh_request.refresh_mode),
                 RefreshScopeName(command.refresh_request.scope),
                 command.source);
        std::lock_guard<std::mutex> lock(s_panel_mutex);
        if (s_display_sleeping) {
            ESP_LOGI(kTag, "Display command suppressed while display sleeping");
            continue;
        }

        const esp_err_t err = RenderAndDriveLocked(command.refresh_request);
        if (err != ESP_OK) {
            ESP_LOGW(kTag,
                     "Display refresh failed (mode=%s): %s",
                     RefreshModeName(command.refresh_request.refresh_mode),
                     esp_err_to_name(err));
        }
    }
}

esp_err_t StartDisplayTask()
{
    if (s_command_queue == nullptr) {
        s_command_queue = xQueueCreate(1, sizeof(DisplayCommand));
        if (s_command_queue == nullptr) {
            return ESP_ERR_NO_MEM;
        }
    }

    if (s_display_task != nullptr) {
        return ESP_OK;
    }

    const BaseType_t created = xTaskCreatePinnedToCore(
        DisplayTask,
        "display_service",
        kDisplayTaskStackWords,
        nullptr,
        followup_task_config::kPriorityDisplay,
        &s_display_task,
        followup_task_config::kAppCore);
    if (created != pdPASS) {
        s_display_task = nullptr;
        return ESP_ERR_NO_MEM;
    }

    return ESP_OK;
}

esp_err_t RequestRefresh(const RefreshRequest& refresh_request, const char* source)
{
    if (!s_initialized || s_command_queue == nullptr) {
        return ESP_ERR_INVALID_STATE;
    }

    DisplayCommand command = {};
    command.type = DisplayCommandType::kRender;
    command.refresh_request = refresh_request;
    SetCommandSource(command, source);
    return EnqueueDisplayCommand(command);
}

esp_err_t SleepPanelLocked(const char* reason)
{
    EpaperPanel& panel = Panel();
    ESP_RETURN_ON_ERROR(panel.Sleep(), kTag, "panel sleep failed");
    s_display_sleeping = true;
    ESP_LOGI(kTag, "Panel entered sleep for %s", reason);
    return ESP_OK;
}

}  // namespace

RefreshMode MergeRefreshMode(RefreshMode lhs, RefreshMode rhs)
{
    // Escalate upwards: a flush (kFull) survives an incoming partial, a fast full
    // survives a partial, and two partials stay partial.
    if (lhs == RefreshMode::kFull || rhs == RefreshMode::kFull) {
        return RefreshMode::kFull;
    }
    if (lhs == RefreshMode::kFast || rhs == RefreshMode::kFast) {
        return RefreshMode::kFast;
    }
    return RefreshMode::kPartial;
}

RefreshRequest MergeRefreshRequest(const RefreshRequest& lhs, const RefreshRequest& rhs)
{
    RefreshRequest merged = {};
    merged.refresh_mode = MergeRefreshMode(lhs.refresh_mode, rhs.refresh_mode);
    // kScreen (always refresh) dominates kRegion (skip when unchanged); a full refresh
    // is always whole-screen.
    merged.scope = merged.refresh_mode != RefreshMode::kPartial ||
                           lhs.scope == RefreshScope::kScreen ||
                           rhs.scope == RefreshScope::kScreen
                       ? RefreshScope::kScreen
                       : RefreshScope::kRegion;
    return merged;
}

esp_err_t Init()
{
    if (s_initialized) {
        return ESP_OK;
    }

    // The EPD owns SPI3 and is powered from the AXP2101 rails, so there is no
    // shared SPI bus to bring up and no GPIO power-enable — the panel initializes
    // its own bus in EpaperPanel::Initialize().

    EpaperPanel& panel = Panel();
    ESP_RETURN_ON_ERROR(panel.Initialize(), kTag, "panel initialize failed");
    {
        std::lock_guard<std::mutex> lock(s_panel_mutex);
        ESP_RETURN_ON_ERROR(ShowSplash(), kTag, "panel startup splash refresh failed");
    }
    ESP_RETURN_ON_ERROR(StartDisplayTask(), kTag, "display task init failed");

    s_initialized = true;
    ESP_LOGI(kTag, "Display initialized with startup splash");
    return ESP_OK;
}

bool IsInitialized()
{
    return s_initialized;
}

int PortraitWidth()
{
    return kPortraitWidth;
}

int PortraitHeight()
{
    return kPortraitHeight;
}

int RawWidth()
{
    return WAVESHARE_EPD_WIDTH;
}

int RawHeight()
{
    return WAVESHARE_EPD_HEIGHT;
}

void SetScreenRenderer(ScreenRenderer renderer, void* context)
{
    s_screen_renderer = renderer;
    s_screen_renderer_context = context;
}

ScreenRenderer GetScreenRenderer()
{
    return s_screen_renderer;
}

esp_err_t RequestFullRefresh(const char* source)
{
    return RequestRefresh(RefreshRequest{.refresh_mode = RefreshMode::kFull}, source);
}

esp_err_t RequestFastRefresh(const char* source)
{
    return RequestRefresh(RefreshRequest{.refresh_mode = RefreshMode::kFast}, source);
}

esp_err_t RequestPartialRefresh(const char* source)
{
    return RequestRefresh(RefreshRequest{.refresh_mode = RefreshMode::kPartial}, source);
}

esp_err_t RequestChangedRegionRefresh(const char* source)
{
    return RequestRefresh(
        RefreshRequest{
            .refresh_mode = RefreshMode::kPartial,
            .scope = RefreshScope::kRegion,
        },
        source);
}

esp_err_t RefreshNow(RefreshRequest refresh_request)
{
    if (!s_initialized) {
        return ESP_ERR_INVALID_STATE;
    }

    std::lock_guard<std::mutex> lock(s_panel_mutex);
    if (s_display_sleeping) {
        return ESP_OK;
    }

    return RenderAndDriveLocked(refresh_request);
}

esp_err_t RefreshNow(RefreshMode refresh_mode)
{
    return RefreshNow(RefreshRequest{
        .refresh_mode = refresh_mode,
    });
}

esp_err_t ShowSplash()
{
    if (!s_initialized && s_command_queue == nullptr) {
        // Init() path: the panel exists as soon as Panel() has been touched.
    }

    EpaperPanel& panel = Panel();
    panel.Clear(true);
    DrawSplashScreen(panel.framebuffer());

    RefreshBusyGuard refresh_busy;
    const esp_err_t err = panel.RefreshFullBase();
    if (err != ESP_OK) {
        return err;
    }

    LogMetrics(panel.metrics());
    return ESP_OK;
}

esp_err_t EnterDisplaySleep()
{
    if (!s_initialized) {
        return ESP_ERR_INVALID_STATE;
    }

    std::lock_guard<std::mutex> lock(s_panel_mutex);
    if (s_display_sleeping) {
        return ESP_OK;
    }
    ESP_RETURN_ON_ERROR(SleepPanelLocked("display sleep"), kTag, "display sleep failed");
    ESP_LOGI(kTag, "Display entered sleep");
    return ESP_OK;
}

esp_err_t EnterLightSleep()
{
    if (!s_initialized) {
        return ESP_ERR_INVALID_STATE;
    }

    std::lock_guard<std::mutex> lock(s_panel_mutex);
    if (s_display_sleeping) {
        return ESP_OK;
    }
    ESP_RETURN_ON_ERROR(SleepPanelLocked("light sleep"), kTag, "light sleep failed");
    ESP_LOGI(kTag, "Display prepared for light sleep");
    return ESP_OK;
}

esp_err_t WakeDisplay()
{
    if (!s_initialized) {
        return ESP_ERR_INVALID_STATE;
    }

    std::lock_guard<std::mutex> lock(s_panel_mutex);
    if (!s_display_sleeping) {
        return ESP_OK;
    }

    EpaperPanel& panel = Panel();
    RenderActiveScreen(panel.framebuffer());
    if (!panel.HasFrameDelta()) {
        // The frame is identical to what the glass already shows: bring the panel back
        // without a display update so waking does not flash the screen.
        ESP_RETURN_ON_ERROR(panel.WakeQuiet(), kTag, "display quiet wake failed");
        s_display_sleeping = false;
        ESP_LOGI(kTag, "Display woke without repaint");
        return ESP_OK;
    }

    ESP_RETURN_ON_ERROR(RenderAndDriveLocked(RefreshRequest{.refresh_mode = RefreshMode::kFull}),
                        kTag,
                        "display wake refresh failed");
    s_display_sleeping = false;
    ESP_LOGI(kTag, "Display woke with full refresh");
    return ESP_OK;
}

esp_err_t RecoverAfterLightSleep()
{
    if (!s_initialized) {
        return ESP_ERR_INVALID_STATE;
    }

    std::lock_guard<std::mutex> lock(s_panel_mutex);
    EpaperPanel& panel = Panel();
    RenderActiveScreen(panel.framebuffer());
    if (!panel.HasFrameDelta()) {
        // Nothing changed while asleep: recover the panel quietly instead of forcing a
        // full refresh, which would flash a screen whose content is already correct.
        ESP_RETURN_ON_ERROR(panel.WakeQuiet(), kTag, "light-sleep quiet wake failed");
        s_display_sleeping = false;
        ESP_LOGI(kTag, "Display recovered after light sleep without repaint");
        return ESP_OK;
    }

    ESP_RETURN_ON_ERROR(RenderAndDriveLocked(RefreshRequest{.refresh_mode = RefreshMode::kFull}),
                        kTag,
                        "display light-sleep recovery refresh failed");
    s_display_sleeping = false;
    ESP_LOGI(kTag, "Display recovered after light sleep with forced full refresh");
    return ESP_OK;
}

bool IsRefreshInProgress()
{
    return s_refresh_in_progress.load(std::memory_order_relaxed);
}

}  // namespace display_service
