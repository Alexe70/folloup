#include "ai_chat_service.h"

#include <atomic>
#include <cstring>
#include <string>
#include <vector>

#include <freertos/FreeRTOS.h>
#include <freertos/queue.h>
#include <freertos/task.h>
#include <mutex>

#include "audio_codec.h"
#include "board_es8311_codec.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "waveshare_board.h"
#include "waveshare_board_config.h"
#include "wifi_service.h"

#include "esp_http_client.h"

namespace ai_chat_service {
namespace {

constexpr const char* kTag = "AiChatService";

constexpr const char* kBaseUrl = "http://ai.alexe70.ru:8446";
constexpr const char* kDeviceToken = "d3v1c3_ch4t_t0k3n_2026";

constexpr int kSampleRate = 16000;
constexpr int kMaxRecordSamples = kSampleRate * 10;  // safety limit
constexpr int kReadChunkSamples = 240;               // I2S DMA frames per read

// WAV header for 16-bit 16 kHz mono
#pragma pack(push, 1)
struct WavHeader {
    char riff[4] = {'R', 'I', 'F', 'F'};
    uint32_t file_size = 0;
    char wave[4] = {'W', 'A', 'V', 'E'};
    char fmt[4] = {'f', 'm', 't', ' '};
    uint32_t fmt_size = 16;
    uint16_t audio_format = 1;
    uint16_t num_channels = 1;
    uint32_t sample_rate = 16000;
    uint32_t byte_rate = 32000;
    uint16_t block_align = 2;
    uint16_t bits_per_sample = 16;
    char data[4] = {'d', 'a', 't', 'a'};
    uint32_t data_size = 0;
};
#pragma pack(pop)

struct HttpResp {
    std::string body;
    int status = 0;
};

}  // namespace

// --- State ---
static State s_state = State::kIdle;
static std::string s_response_text;
static std::vector<int16_t> s_audio_buffer;
static std::string s_last_task_id;
static int s_poll_attempts = 0;
static TaskHandle_t s_recording_task = nullptr;
static TaskHandle_t s_send_task = nullptr;
static QueueHandle_t s_send_queue = nullptr;
static std::mutex s_buffer_mutex;
// The recording task owns its own lifetime: we never vTaskDelete() it from the
// caller, because it may be holding s_buffer_mutex or blocked in ReadRaw().
static std::atomic<bool> s_rec_run{false};
static std::atomic<bool> s_rec_alive{false};

// --- Forward declarations ---
static AudioCodec* EnsureCodec();
static void ClearState();
static bool IsSilence();
static std::string BuildWav();
static void UploadAndSend();
static void PollResult();
static bool ParseTaskId(const std::string& json, std::string& out);
static bool CheckResponse(const std::string& json, std::string& out);
static esp_err_t HttpEventHandler(esp_http_client_event_t* evt);
static HttpResp HttpPost(const std::string& url, const std::string& ct, const std::string& body);
static HttpResp HttpGet(const std::string& url);
static void RecordingTaskFunc(void* arg);
static void SendWorkerTask(void* arg);

// --- Public API ---

State GetState() { return s_state; }

const char* GetStateLabel() {
    switch (s_state) {
        case State::kIdle:          return "Idle";
        case State::kRecording:     return "Recording...";
        case State::kUploading:     return "Sending...";
        case State::kWaitingResponse: return "Waiting...";
        case State::kDisplaying:    return "Done";
    }
    return "Unknown";
}

void Poll() {
    switch (s_state) {
        case State::kRecording: {
            // Safety timeout
            int64_t elapsed_ms = esp_timer_get_time() / 1000;
            (void)elapsed_ms;
            break;
        }
        case State::kWaitingResponse:
            PollResult();
            break;
        default:
            break;
    }
}

void StartRecording() {
    if (s_state == State::kUploading || s_state == State::kWaitingResponse) {
        ESP_LOGW(kTag, "StartRecording ignored: busy (state=%d)", (int)s_state);
        return;
    }
    AudioCodec* codec = EnsureCodec();
    if (codec == nullptr) return;

    ClearState();
    s_audio_buffer.reserve(kMaxRecordSamples);
    codec->EnableInput(true);
    s_state = State::kRecording;

    // Spawn a task that reads I2S samples as they arrive
    s_rec_run = true;
    s_rec_alive = true;
    xTaskCreate(RecordingTaskFunc, "rec_read", 4096, nullptr, 10, &s_recording_task);

    if (s_send_queue == nullptr) {
        s_send_queue = xQueueCreate(2, sizeof(int));
        xTaskCreate(SendWorkerTask, "send_worker", 8192, nullptr, 10, &s_send_task);
    }

    ESP_LOGI(kTag, "Recording started (walkie-talkie)");
}

void StopAndSend() {
    if (s_state != State::kRecording) {
        ESP_LOGW(kTag, "StopAndSend called but not recording (state=%d)", (int)s_state);
        return;
    }

    // Mark as in-flight BEFORE anything else: a duplicate release event must not
    // restart the upload while the worker is still working.
    s_state = State::kUploading;

    // Ask the recording task to finish on its own and wait for the flag, so it
    // can never be killed while holding s_buffer_mutex.
    s_rec_run = false;
    while (s_rec_alive) {
        vTaskDelay(pdMS_TO_TICKS(5));
    }
    s_recording_task = nullptr;

    AudioCodec* codec = EnsureCodec();
    if (codec != nullptr) {
        codec->EnableInput(false);
    }

    // Drain any remaining samples from I2S DMA
    if (codec != nullptr) {
        constexpr int kDrainBufSize = 512;
        int16_t drain_buf[kDrainBufSize];
        int total = 0;
        for (int attempt = 0; attempt < 20; ++attempt) {
            int n = codec->ReadRaw(drain_buf, kDrainBufSize);
            if (n <= 0) break;
            std::lock_guard<std::mutex> lock(s_buffer_mutex);
            s_audio_buffer.insert(s_audio_buffer.end(), drain_buf, drain_buf + n);
            total += n;
        }
        if (total > 0) {
            ESP_LOGI(kTag, "Drained %d extra samples after stop", total);
        }
    }

    ESP_LOGI(kTag, "Recording stopped: %d samples", (int)s_audio_buffer.size());

    // Signal the worker task to run UploadAndSend from a proper task context
    // (not from a timer/button callback where lwip asserts).
    if (s_send_queue != nullptr) {
        int signal = 1;
        xQueueSend(s_send_queue, &signal, portMAX_DELAY);
    }
}

const std::string& GetResponseText() {
    return s_response_text;
}

// --- Internal ---

static AudioCodec* EnsureCodec() {
    AudioCodec* codec = waveshare_board::GetAudioCodec();
    if (codec == nullptr) {
        ESP_LOGE(kTag, "Failed to get audio codec");
    }
    return codec;
}

static void ClearState() {
    std::lock_guard<std::mutex> lock(s_buffer_mutex);
    s_audio_buffer.clear();
    s_response_text.clear();
    s_last_task_id.clear();
    s_poll_attempts = 0;
}

static bool IsSilence() {
    std::lock_guard<std::mutex> lock(s_buffer_mutex);
    if (s_audio_buffer.empty()) return true;
    int64_t sum = 0;
    for (auto s : s_audio_buffer) sum += (s < 0) ? -s : s;
    return (sum / (int64_t)s_audio_buffer.size()) < 50;
}

static std::string BuildWav() {
    size_t data_bytes;
    {
        std::lock_guard<std::mutex> lock(s_buffer_mutex);
        data_bytes = s_audio_buffer.size() * sizeof(int16_t);
    }

    WavHeader header;
    header.file_size = sizeof(WavHeader) - 8 + data_bytes;
    header.data_size = data_bytes;
    header.byte_rate = kSampleRate * 2;
    header.sample_rate = kSampleRate;

    std::string wav;
    wav.resize(sizeof(WavHeader) + data_bytes);
    std::memcpy(&wav[0], &header, sizeof(WavHeader));

    if (data_bytes > 0) {
        std::lock_guard<std::mutex> lock(s_buffer_mutex);
        std::memcpy(&wav[sizeof(WavHeader)], s_audio_buffer.data(), data_bytes);
    }
    return wav;
}

static void RecordingTaskFunc(void* arg) {
    AudioCodec* codec = EnsureCodec();
    if (codec == nullptr) {
        s_rec_alive = false;
        s_recording_task = nullptr;
        vTaskDelete(nullptr);
        return;
    }

    int16_t buf[kReadChunkSamples];

    while (s_rec_run) {
        int n = codec->ReadRaw(buf, kReadChunkSamples);
        if (n > 0) {
            std::lock_guard<std::mutex> lock(s_buffer_mutex);
            if (s_audio_buffer.size() + static_cast<size_t>(n) > kMaxRecordSamples) {
                // Safety limit reached, stop recording
                break;
            }
            s_audio_buffer.insert(s_audio_buffer.end(), buf, buf + n);
        }
        // Yield to let lower-priority tasks run
        taskYIELD();
    }

    s_rec_alive = false;
    s_recording_task = nullptr;
    vTaskDelete(nullptr);
}

static void SendWorkerTask(void* arg) {
    int signal = 0;
    while (true) {
        if (xQueueReceive(s_send_queue, &signal, portMAX_DELAY) != pdTRUE) {
            continue;
        }
        ESP_LOGI(kTag, "Send worker: starting UploadAndSend");
        UploadAndSend();
    }
}

static esp_err_t HttpEventHandler(esp_http_client_event_t* evt) {
    auto* resp = static_cast<HttpResp*>(evt->user_data);
    if (evt->event_id == HTTP_EVENT_ON_DATA) {
        resp->body.append((const char*)evt->data, evt->data_len);
    } else if (evt->event_id == HTTP_EVENT_ON_FINISH) {
        resp->status = esp_http_client_get_status_code(evt->client);
    }
    return ESP_OK;
}

static HttpResp HttpPost(const std::string& url, const std::string& ct, const std::string& body) {
    HttpResp resp;
    esp_http_client_config_t cfg = {};
    cfg.url = url.c_str();
    cfg.event_handler = HttpEventHandler;
    cfg.user_data = &resp;
    cfg.timeout_ms = 15000;

    esp_http_client_handle_t client = esp_http_client_init(&cfg);
    esp_http_client_set_method(client, HTTP_METHOD_POST);
    esp_http_client_set_header(client, "Content-Type", ct.c_str());
    esp_http_client_set_header(client, "Authorization", kDeviceToken);
    esp_http_client_set_post_field(client, body.data(), (int)body.size());

    esp_err_t err = esp_http_client_perform(client);
    if (err != ESP_OK) {
        ESP_LOGE(kTag, "HTTP POST failed: %s", esp_err_to_name(err));
        resp.status = 0;
    }
    esp_http_client_cleanup(client);
    return resp;
}

static HttpResp HttpGet(const std::string& url) {
    HttpResp resp;
    esp_http_client_config_t cfg = {};
    cfg.url = url.c_str();
    cfg.event_handler = HttpEventHandler;
    cfg.user_data = &resp;
    cfg.timeout_ms = 15000;

    esp_http_client_handle_t client = esp_http_client_init(&cfg);
    esp_http_client_set_method(client, HTTP_METHOD_GET);
    esp_http_client_set_header(client, "Authorization", kDeviceToken);

    esp_err_t err = esp_http_client_perform(client);
    if (err != ESP_OK) {
        ESP_LOGE(kTag, "HTTP GET failed: %s", esp_err_to_name(err));
        resp.status = 0;
    }
    esp_http_client_cleanup(client);
    return resp;
}

static bool ParseTaskId(const std::string& json, std::string& out) {
    auto pos = json.find("\"task_id\":\"");
    if (pos == std::string::npos) return false;
    pos += 11;
    auto end = json.find("\"", pos);
    if (end == std::string::npos) return false;
    out = json.substr(pos, end - pos);
    return true;
}

static bool CheckResponse(const std::string& json, std::string& out) {
    auto pos = json.find("\"response\":\"");
    if (pos == std::string::npos) return false;
    pos += 12;
    auto end = json.find("\"", pos);
    if (end == std::string::npos) return false;

    std::string raw = json.substr(pos, end - pos);
    out.clear();
    out.reserve(raw.size());
    for (size_t i = 0; i < raw.size(); ++i) {
        if (raw[i] == '\\' && i + 1 < raw.size()) {
            switch (raw[i + 1]) {
                case 'n': out += '\n'; break;
                case 't': out += '\t'; break;
                case '\\': out += '\\'; break;
                case '"': out += '"'; break;
                default: out += raw[i + 1]; break;
            }
            ++i;
        } else {
            out += raw[i];
        }
    }
    return true;
}

static void UploadAndSend() {
    // No network stack or no association: bail out before esp_http_client touches
    // lwIP, otherwise getaddrinfo fails ("Invalid mbox") and the task crashes.
    if (!wifi_service::IsConnected()) {
        ESP_LOGW(kTag, "No Wi-Fi connection, aborting upload");
        s_response_text = "No Wi-Fi";
        s_state = State::kDisplaying;
        return;
    }

    std::string wav = BuildWav();

    if (IsSilence()) {
        ESP_LOGW(kTag, "Silence, skipping");
        s_response_text = "No speech detected";
        s_state = State::kDisplaying;
        return;
    }

    s_state = State::kUploading;
    std::string url = std::string(kBaseUrl) + "/api/device/chat";
    HttpResp resp = HttpPost(url, "audio/wav", wav);

    if (resp.status != 200) {
        ESP_LOGE(kTag, "Upload HTTP %d", resp.status);
        s_response_text = "Upload error " + std::to_string(resp.status);
        s_state = State::kDisplaying;
        return;
    }

    if (!ParseTaskId(resp.body, s_last_task_id)) {
        ESP_LOGE(kTag, "No task_id in: %s", resp.body.c_str());
        s_response_text = "No task ID";
        s_state = State::kDisplaying;
        return;
    }

    s_state = State::kWaitingResponse;
    ESP_LOGI(kTag, "Uploaded, task=%s", s_last_task_id.c_str());
}

static void PollResult() {
    if (s_last_task_id.empty()) {
        s_state = State::kDisplaying;
        s_response_text = "Empty task ID";
        return;
    }

    ++s_poll_attempts;
    if (s_poll_attempts > 60) {
        ESP_LOGW(kTag, "Poll timeout");
        s_response_text = "Timeout";
        s_state = State::kDisplaying;
        return;
    }

    std::string url = std::string(kBaseUrl) + "/api/device/chat/" + s_last_task_id;
    HttpResp resp = HttpGet(url);

    if (resp.status != 200) {
        ESP_LOGW(kTag, "Poll HTTP %d (attempt %d)", resp.status, s_poll_attempts);
        return;
    }

    if (resp.body.find("\"status\":\"processing\"") != std::string::npos ||
        resp.body.find("\"status\":\"queued\"") != std::string::npos) {
        return;
    }

    std::string text;
    if (CheckResponse(resp.body, text)) {
        s_response_text = text;
    } else {
        s_response_text = "Response received";
    }

    s_state = State::kDisplaying;
    ESP_LOGI(kTag, "Got response: %s", s_response_text.c_str());
}

}  // namespace ai_chat_service