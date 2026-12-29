#include "sleep_runtime.h"

#include <atomic>
#include <cstdint>

#include "ai_chat_service.h"
#include "button_service.h"
#include "device_sleep_service.h"
#include "display_service.h"
#include "driver/gpio.h"
#include "esp_check.h"
#include "esp_err.h"
#include "esp_log.h"
#include "esp_sleep.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "sdkconfig.h"
#include "storage_service.h"
#include "server_status_service.h"
#include "timezone_service.h"
#include "waveshare_board_config.h"
#include "wifi_service.h"

namespace sleep_runtime {
namespace {

constexpr const char* kTag = "SleepRuntime";
constexpr size_t kEventQueueDepth = 4;
constexpr uint32_t kTaskStackWords = 4096;
constexpr TickType_t kReleasePollDelay = pdMS_TO_TICKS(20);
constexpr uint32_t kReleaseStableSamples = 10;
constexpr uint32_t kReleaseMaxSamples = 250;
// Retries for a rejected light-sleep request (pending modem/Wi-Fi activity).
constexpr int kLightSleepAttempts = 3;
constexpr uint32_t kLightSleepRetryDelayMs = 60;

// device_sleep_service::ApplySettings() rejects light < display, and Init() propagates
// that failure up to ESP_ERROR_CHECK(), i.e. a boot loop. Both timeouts are Kconfig
// constants, so catch the bad pair at compile time instead.
static_assert(CONFIG_FOLLOWUP_AUTO_SLEEP_DISPLAY_SLEEP_TIMEOUT_SECONDS == 0 ||
              CONFIG_FOLLOWUP_AUTO_SLEEP_LIGHT_SLEEP_TIMEOUT_SECONDS == 0 ||
              CONFIG_FOLLOWUP_AUTO_SLEEP_LIGHT_SLEEP_TIMEOUT_SECONDS >=
                  CONFIG_FOLLOWUP_AUTO_SLEEP_DISPLAY_SLEEP_TIMEOUT_SECONDS,
              "light sleep timeout must be >= display sleep timeout");

// Every physical button is active-low to GND and is a light-sleep wake source.
const gpio_num_t kButtonWakePins[] = {
    WAVESHARE_BUTTON_ACTION_PIN,
    WAVESHARE_BUTTON_UP_PIN,
    WAVESHARE_BUTTON_FUNCTION_PIN,
    WAVESHARE_BUTTON_DOWN_PIN,
};

QueueHandle_t s_event_queue = nullptr;
TaskHandle_t s_task = nullptr;
std::atomic<bool> s_wake_gesture_active = false;

// Wake diagnostics captured right after esp_light_sleep_start(). Console output in the
// first moments after light sleep is lost while the USB-Serial-JTAG link comes back, so
// the record is repeated once the services are restored.
struct WakeDiagnostics {
    esp_err_t sleep_err = ESP_OK;
    uint32_t causes = 0;
    uint64_t ext1 = 0;
    int64_t slept_ms = 0;
    bool wake_button_held = false;
    bool pending = false;
};
WakeDiagnostics s_wake_diag;

// Same policy as the upstream runtime: do not idle into light sleep while audio,
// storage, Wi-Fi portal or a clock sync is mid-flight; wake on the next tick instead.
device_sleep_service::BlockerReason QueryBlocker(void*)
{
    // A recording in progress, or an upload/response wait in flight, must not be cut
    // off by display sleep or light sleep: light sleep tears down the Wi-Fi link and
    // the pending HTTP request dies with it.
    switch (ai_chat_service::GetState()) {
        case ai_chat_service::State::kRecording:
            return device_sleep_service::BlockerReason::kRecordingActive;
        case ai_chat_service::State::kUploading:
        case ai_chat_service::State::kWaitingResponse:
            return device_sleep_service::BlockerReason::kRecordingSaving;
        default:
            break;
    }
    if (storage_service::IsWriteBusy()) {
        return device_sleep_service::BlockerReason::kStorageWrite;
    }
    if (wifi_service::IsAccessPointMode()) {
        return device_sleep_service::BlockerReason::kWifiAccessPoint;
    }
    if (timezone_service::IsSyncInProgress()) {
        return device_sleep_service::BlockerReason::kTimeSync;
    }
    if (display_service::IsRefreshInProgress()) {
        return device_sleep_service::BlockerReason::kDisplayRefresh;
    }
    return device_sleep_service::BlockerReason::kNone;
}

esp_err_t ConfigureButtonInputs(const char* context)
{
    gpio_config_t config = {};
    for (const gpio_num_t pin : kButtonWakePins) {
        config.pin_bit_mask |= 1ULL << pin;
    }
    config.mode = GPIO_MODE_INPUT;
    config.pull_up_en = GPIO_PULLUP_ENABLE;
    config.pull_down_en = GPIO_PULLDOWN_DISABLE;
    config.intr_type = GPIO_INTR_DISABLE;
    const esp_err_t err = gpio_config(&config);
    if (err != ESP_OK) {
        ESP_LOGW(kTag, "button input config failed (%s): %s", context, esp_err_to_name(err));
    }
    return err;
}

// Self-hold latch? Not on this board -- the AXP2101 keeps the rails up.
// Light sleep uses RTC ext1 wakeup for all four buttons (supports GPIO0, works
// regardless of digital GPIO isolation). PMIC IRQ is omitted as a wake source
// because GPIO38 is not an RTC GPIO and digital gpio_wakeup conflicts with
// S3's automatic GPIO isolation.
// PMIC IRQ (GPIO38) is not an RTC GPIO, so it stays on digital gpio_wakeup_enable.
esp_err_t ArmGpioWake()
{
    uint64_t pin_mask = 0;
    for (const gpio_num_t pin : kButtonWakePins) {
        pin_mask |= 1ULL << pin;
    }
    // All four buttons are active-low to GND; ext1 wakes on any low.
    ESP_RETURN_ON_ERROR(esp_sleep_enable_ext1_wakeup(pin_mask, ESP_EXT1_WAKEUP_ANY_LOW),
                        kTag, "arm ext1 wake for buttons failed");
    return ESP_OK;
}

void DisarmGpioWake()
{
    esp_sleep_disable_wakeup_source(ESP_SLEEP_WAKEUP_EXT1);
}

// A press that triggered light-sleep entry must be released first, otherwise the armed
// low level would fire immediately and the device would never actually idle.
esp_err_t WaitForButtonsReleased()
{
    uint32_t stable_high = 0;
    for (uint32_t sample = 0; sample < kReleaseMaxSamples; ++sample) {
        bool any_pressed = false;
        for (const gpio_num_t pin : kButtonWakePins) {
            if (gpio_get_level(pin) == 0) {
                any_pressed = true;
                break;
            }
        }
        if (!any_pressed) {
            if (++stable_high >= kReleaseStableSamples) {
                return ESP_OK;
            }
        } else {
            stable_high = 0;
        }
        vTaskDelay(kReleasePollDelay);
    }
    ESP_LOGW(kTag, "button stayed pressed; light sleep not armed");
    return ESP_ERR_TIMEOUT;
}

void RestoreAfterLightSleep()
{
    const esp_err_t display_err = display_service::RecoverAfterLightSleep();
    if (display_err != ESP_OK) {
        ESP_LOGW(kTag, "display restore failed: %s", esp_err_to_name(display_err));
    }
    // SDMMC loses card state across light sleep; remount so the first read after wake
    // does not hit a stale card handle.
    const esp_err_t storage_err = storage_service::RecoverAfterLightSleep();
    if (storage_err != ESP_OK && storage_err != ESP_ERR_INVALID_STATE) {
        ESP_LOGW(kTag, "storage restore failed: %s", esp_err_to_name(storage_err));
    }
    if (wifi_service::IsBusy() || wifi_service::IsConnected() ||
        wifi_service::HasSavedCredentials() || wifi_service::IsAccessPointMode()) {
        wifi_service::RecoverAfterLightSleep();
    }
    // Network is allowed again: refresh the AI server indicator right away.
    server_status_service::RequestProbe("wake");
    // The repaint is already done by RecoverAfterLightSleep(); no extra partial here, so
    // a wake does not produce a second panel drive in a row.

    // Repeat the wake diagnostics now that the console link is back (the copy printed
    // right after esp_light_sleep_start() is usually lost).
    if (s_wake_diag.pending) {
        s_wake_diag.pending = false;
        ESP_LOGI(kTag,
                 "Wake diagnostics: err=%s causes=0x%lx ext1=0x%llx slept_ms=%lld "
                 "wake_button_held=%d",
                 esp_err_to_name(s_wake_diag.sleep_err),
                 static_cast<unsigned long>(s_wake_diag.causes),
                 static_cast<unsigned long long>(s_wake_diag.ext1),
                 static_cast<long long>(s_wake_diag.slept_ms),
                 s_wake_diag.wake_button_held ? 1 : 0);
    }
}

esp_err_t EnterLightSleep()
{
    ESP_RETURN_ON_ERROR(ConfigureButtonInputs("light sleep entry"), kTag, "input config");
    ESP_RETURN_ON_ERROR(WaitForButtonsReleased(), kTag, "button release wait");
    ESP_RETURN_ON_ERROR(ArmGpioWake(), kTag, "arm GPIO wake");
    ESP_RETURN_ON_ERROR(display_service::EnterLightSleep(), kTag, "display light sleep");

    vTaskDelay(pdMS_TO_TICKS(50));
    (void)button_service::Suspend();

    // Mark slept=true only right before the call that actually enters light sleep.
    // If anything before it fails, the sleep service has already set stage to
    // kLightSleeping — roll it back to kAwake so the monitor timer re-arms properly.
    bool slept = false;
    int64_t sleep_start_us = esp_timer_get_time();
    esp_err_t sleep_err = ESP_ERR_SLEEP_REJECT;
    // A pending modem/Wi-Fi transaction makes the first attempt fail with
    // ESP_ERR_SLEEP_REJECT (same value as ESP_ERR_INVALID_STATE); a couple of short
    // retries let the radio settle instead of burning a full 75 s wake cycle.
    for (int attempt = 1; attempt <= kLightSleepAttempts; ++attempt) {
        sleep_start_us = esp_timer_get_time();
        sleep_err = esp_light_sleep_start();
        if (sleep_err == ESP_OK) {
            break;
        }
        ESP_LOGW(kTag, "Light sleep rejected (attempt %d/%d): %s", attempt,
                 kLightSleepAttempts, esp_err_to_name(sleep_err));
        if (attempt < kLightSleepAttempts) {
            vTaskDelay(pdMS_TO_TICKS(kLightSleepRetryDelayMs));
        }
    }
    slept = true;

    // Wake diagnostics: who interrupted light sleep. esp_sleep_get_ext1_wakeup_status()
    // returns the ext1 pin mask that fired, which is the only way to tell a real button
    // press from a line glitch (or the USB-Serial-JTAG DTR line pulling GPIO0 low).
    const uint32_t wake_causes = esp_sleep_get_wakeup_causes();
    const uint64_t ext1_status =
        (wake_causes & (1u << ESP_SLEEP_WAKEUP_EXT1)) ? esp_sleep_get_ext1_wakeup_status() : 0;
    const int64_t sleep_duration_ms = esp_timer_get_time() - sleep_start_us;

    if (!slept) {
        // The sleep service moved stage to kLightSleeping before calling us;
        // esp_light_sleep_start never ran (e.g. WaitForButtonsReleased timeout or
        // ArmGpioWake failed). Roll back to kAwake so the monitor re-arms correctly.
        (void)device_sleep_service::NotifyLightSleepWake(
            device_sleep_service::TransitionReason::kInteraction);
    }
    DisarmGpioWake();
    (void)ConfigureButtonInputs("post light sleep");
    bool wake_button_held = false;
    for (const gpio_num_t pin : kButtonWakePins) {
        if (gpio_get_level(pin) == 0) {
            wake_button_held = true;
            break;
        }
    }

    // Commit the stage transition before buttons go live, so the held wake press cannot
    // queue a second kWakeFromLightSleep and run the restore twice.
    (void)device_sleep_service::NotifyLightSleepWake(
        device_sleep_service::TransitionReason::kInteraction);
    s_wake_gesture_active.store(wake_button_held, std::memory_order_relaxed);
    (void)button_service::Resume();

    ESP_LOGI(kTag,
             "Light sleep returned: err=%s slept=%d causes=0x%lx ext1=0x%llx slept_ms=%lld "
             "wake_button_held=%d",
             esp_err_to_name(sleep_err), slept ? 1 : 0, static_cast<unsigned long>(wake_causes),
             static_cast<unsigned long long>(ext1_status),
             static_cast<long long>(sleep_duration_ms / 1000), wake_button_held ? 1 : 0);

    s_wake_diag.sleep_err = sleep_err;
    s_wake_diag.causes = wake_causes;
    s_wake_diag.ext1 = ext1_status;
    s_wake_diag.slept_ms = sleep_duration_ms / 1000;
    s_wake_diag.wake_button_held = wake_button_held;
    s_wake_diag.pending = true;

    // Re-arm the inactivity timer regardless of how we woke up — otherwise a PMIC IRQ
    // wake or a failed sleep attempt leaves the device permanently awake.
    device_sleep_service::NotifyNoMotionStarted();

    RestoreAfterLightSleep();
    return sleep_err;
}

device_sleep_service::Action HandleEvent(const device_sleep_service::Event& event)
{
    switch (event.action) {
        case device_sleep_service::Action::kEnterDisplaySleep:
            (void)display_service::EnterDisplaySleep();
            return event.action;
        case device_sleep_service::Action::kWakeDisplay:
            // WakeDisplay repaints the last rendered frame; the button event that caused
            // the wake is handled separately and repaints again if it has new state.
            (void)display_service::WakeDisplay();
            return event.action;
        case device_sleep_service::Action::kEnterLightSleep:
            (void)EnterLightSleep();
            return event.action;
        case device_sleep_service::Action::kWakeFromLightSleep:
            RestoreAfterLightSleep();
            return event.action;
        case device_sleep_service::Action::kNone:
        default:
            return device_sleep_service::Action::kNone;
    }
}

void OnSleepEvent(const device_sleep_service::Event& event, void*)
{
    // The service dispatches from its own timer/button context; hand the (blocking, up to
    // seconds long) sleep entry to our worker so the caller is never stalled.
    if (s_event_queue == nullptr) {
        return;
    }
    if (xQueueSend(s_event_queue, &event, 0) != pdPASS) {
        ESP_LOGW(kTag, "sleep event dropped; queue full");
    }
}

void WorkerTask(void*)
{
    device_sleep_service::Event event = {};
    while (true) {
        if (xQueueReceive(s_event_queue, &event, portMAX_DELAY) != pdTRUE) {
            continue;
        }
        ESP_LOGI(kTag, "sleep event: action=%s reason=%s stage=%s",
                 device_sleep_service::ActionName(event.action),
                 device_sleep_service::TransitionReasonName(event.reason),
                 device_sleep_service::StageName(event.snapshot.runtime.stage));
        (void)HandleEvent(event);
    }
}

}  // namespace

esp_err_t Init()
{
    if (s_event_queue != nullptr) {
        return ESP_OK;
    }

    s_event_queue = xQueueCreate(kEventQueueDepth, sizeof(device_sleep_service::Event));
    if (s_event_queue == nullptr) {
        return ESP_ERR_NO_MEM;
    }
    if (xTaskCreatePinnedToCore(WorkerTask, "sleep_worker", kTaskStackWords, nullptr, 4, &s_task,
                                tskNO_AFFINITY) != pdPASS) {
        return ESP_ERR_NO_MEM;
    }

    device_sleep_service::SetBlockerProvider(QueryBlocker, nullptr);
    device_sleep_service::SetEventHandler(OnSleepEvent, nullptr);
    ESP_RETURN_ON_ERROR(device_sleep_service::Init(), kTag, "sleep service init failed");

    device_sleep_service::Settings settings = {};
    settings.enabled = true;
    // Timeouts come from Kconfig (Folloup Settings) so the build config, the docs and
    // the running firmware cannot drift apart. Wake sources: any button (see
    // ArmGpioWake) or PMIC IRQ.
    settings.display_sleep_timeout_seconds =
        CONFIG_FOLLOWUP_AUTO_SLEEP_DISPLAY_SLEEP_TIMEOUT_SECONDS;
    settings.light_sleep_timeout_seconds =
        CONFIG_FOLLOWUP_AUTO_SLEEP_LIGHT_SLEEP_TIMEOUT_SECONDS;
    settings.motion_wake_enabled = true;
    settings.interaction_wake_enabled = true;
    return device_sleep_service::ApplySettings(settings);
}

bool IsWakeGestureActive()
{
    return s_wake_gesture_active.load(std::memory_order_relaxed);
}

void ClearWakeGesture()
{
    s_wake_gesture_active.store(false, std::memory_order_relaxed);
}

void NotifyWakeGestureButtonEvent()
{
    ClearWakeGesture();
}

}  // namespace sleep_runtime
