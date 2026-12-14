#ifndef DISPLAY_SERVICE_H_
#define DISPLAY_SERVICE_H_

#include <cstdint>

#include "esp_err.h"

namespace display_service {

// Hardware-facing e-paper service.
//
// This service owns the panel: init, waveforms (full / fast / partial), region
// diffing, sleep/wake, and the single-slot command queue that serializes every
// panel drive onto the dedicated display task.
//
// It deliberately knows nothing about app screens. Callers render by registering a
// ScreenRenderer (see below); display_service clears the framebuffer, asks the
// renderer to paint it, then drives the panel. Page/layout logic lives outside.

enum class RefreshMode {
    kPartial,
    // Full-screen refresh without the panel reset/conditioning sequence: full contrast,
    // but a single sweep instead of the multi-flash the from-reset kFull produces.
    kFullQuiet,
    // Full-screen redraw on the panel's fast OTF waveform. Noticeably quicker than kFull
    // but clears accumulated ghosting less thoroughly, so kFull remains the right choice
    // for periodic flushes and anything following a long partial run.
    kFast,
    kFull,
};

enum class RefreshScope {
    kScreen,
    kRegion,
};

struct RefreshRequest {
    RefreshMode refresh_mode = RefreshMode::kPartial;
    RefreshScope scope = RefreshScope::kScreen;
};

// Paints the portrait framebuffer. Arguments:
//   framebuffer   packed 1bpp, WAVESHARE_EPD_WIDTH x WAVESHARE_EPD_HEIGHT, row-major
//   width/height  portrait dimensions (already swapped from panel native)
//   context       opaque pointer registered with SetScreenRenderer
// Coordinates use the portrait helper convention: (0,0) is the top-left as the
// user sees it.
using ScreenRenderer = void (*)(uint8_t* framebuffer,
                                int width,
                                int height,
                                void* context);

RefreshMode MergeRefreshMode(RefreshMode lhs, RefreshMode rhs);
RefreshRequest MergeRefreshRequest(const RefreshRequest& lhs, const RefreshRequest& rhs);

esp_err_t Init();
bool IsInitialized();

int PortraitWidth();
int PortraitHeight();

// Raw native panel geometry (800x480 for the Waveshare 3.97").
int RawWidth();
int RawHeight();

// Swap the active app renderer. Not thread-safe against a render in flight: call
// during bring-up, or from the display task's own context.
void SetScreenRenderer(ScreenRenderer renderer, void* context);
ScreenRenderer GetScreenRenderer();

// Queue a render+drive. All of these are safe from any task and coalesce if the
// display task is busy: the queue holds one slot.
esp_err_t RequestFullRefresh(const char* source);
esp_err_t RequestFullQuietRefresh(const char* source);
esp_err_t RequestFastRefresh(const char* source);
esp_err_t RequestPartialRefresh(const char* source);
esp_err_t RequestChangedRegionRefresh(const char* source);

// Blocking variants: run the refresh on the calling task (take the panel mutex).
// Returns immediately if the display is asleep.
esp_err_t RefreshNow(RefreshRequest refresh_request);
esp_err_t RefreshNow(RefreshMode refresh_mode = RefreshMode::kPartial);

// Draw the startup splash (logos) without any app renderer. Called by Init().
esp_err_t ShowSplash();

// Sleep / wake. Sleep powers the panel down; Wake replays a full refresh.
esp_err_t EnterDisplaySleep();
esp_err_t EnterLightSleep();
esp_err_t WakeDisplay();
esp_err_t RecoverAfterLightSleep();

bool IsRefreshInProgress();

}  // namespace display_service

#endif  // DISPLAY_SERVICE_H_
