#include "server_status_service.h"

#include <atomic>

#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

#include "esp_crt_bundle.h"
#include "esp_http_client.h"
#include "esp_log.h"

#include "device_sleep_service.h"
#include "wifi_service.h"

namespace server_status_service {
namespace {

constexpr const char* kTag = "ServerStatus";

constexpr const char* kHealthUrl = "https://ai.alexe70.ru:8446/health";
constexpr int kProbeTimeoutMs = 8000;          // TLS handshake + DNS + RTT
constexpr uint32_t kProbeIntervalMs = 30000;   // normal cadence while awake
constexpr uint32_t kTaskTickMs = 1000;
// The TLS handshake and the ECDSA chain check run in this task's stack, because
// esp_http_client_perform() does everything in the calling task.
constexpr uint32_t kStackWords = 10240;

std::atomic<Status> s_status{Status::kUnknown};
std::atomic<bool> s_probe_requested{false};
std::atomic<bool> s_started{false};
TaskHandle_t s_task = nullptr;

// Probing only makes sense with the screen on: the indicator lives in the status line.
// Traffic while the device is heading into sleep also makes the modem reject
// esp_light_sleep_start() (ESP_ERR_SLEEP_REJECT), which costs a whole extra wake cycle.
bool IsAsleep() {
    const auto snapshot = device_sleep_service::GetSnapshot();
    return snapshot.runtime.stage != device_sleep_service::Stage::kAwake;
}

Status ProbeOnce() {
    esp_http_client_config_t cfg = {};
    cfg.url = kHealthUrl;
    cfg.timeout_ms = kProbeTimeoutMs;
    cfg.crt_bundle_attach = esp_crt_bundle_attach;

    esp_http_client_handle_t client = esp_http_client_init(&cfg);
    if (client == nullptr) {
        return Status::kOffline;
    }
    esp_http_client_set_method(client, HTTP_METHOD_GET);

    const esp_err_t err = esp_http_client_perform(client);
    const int status_code = (err == ESP_OK) ? esp_http_client_get_status_code(client) : 0;
    esp_http_client_cleanup(client);

    if (err != ESP_OK) {
        ESP_LOGW(kTag, "Health probe failed: %s", esp_err_to_name(err));
        return Status::kOffline;
    }
    if (status_code != 200) {
        ESP_LOGW(kTag, "Health probe got HTTP %d", status_code);
        return Status::kOffline;
    }
    return Status::kOnline;
}

void TaskFunc(void*) {
    uint32_t elapsed_ms = kProbeIntervalMs;  // probe on the first awake tick
    Status last = Status::kUnknown;

    while (true) {
        // Never touch the network while the chip is in light sleep or Wi-Fi is down.
        if (!IsProbeAllowed()) {
            elapsed_ms = kProbeIntervalMs;  // re-arm so we probe right after waking
            vTaskDelay(pdMS_TO_TICKS(kTaskTickMs));
            continue;
        }

        const bool requested = s_probe_requested.exchange(false);
        if (!requested && elapsed_ms < kProbeIntervalMs) {
            elapsed_ms += kTaskTickMs;
            vTaskDelay(pdMS_TO_TICKS(kTaskTickMs));
            continue;
        }

        elapsed_ms = 0;
        const Status now = ProbeOnce();
        s_status.store(now);
        if (now != last) {
            ESP_LOGI(kTag, "AI server is %s", now == Status::kOnline ? "online" : "offline");
            last = now;
        }

        vTaskDelay(pdMS_TO_TICKS(kTaskTickMs));
    }
}

}  // namespace

void Init() {
    if (s_started.exchange(true)) {
        return;
    }
    xTaskCreate(TaskFunc, "srv_status", kStackWords, nullptr, 3, &s_task);
}

Status GetStatus() {
    return s_status.load();
}

bool IsProbeAllowed() {
    if (IsAsleep()) {
        return false;
    }
    const wifi_service::UiState wifi = wifi_service::GetUiState();
    return wifi.wifi_enabled && wifi.connected;
}

void RequestProbe(const char* reason) {
    ESP_LOGI(kTag, "Probe requested (%s)", reason != nullptr ? reason : "n/a");
    s_probe_requested.store(true);
}

const char* StatusLabel(Status status) {
    switch (status) {
        case Status::kOnline:  return "AI: online";
        case Status::kOffline: return "AI: offline";
        case Status::kUnknown: return "AI: ...";
    }
    return "AI: ...";
}

}  // namespace server_status_service
