#include "ai_chat_service.h"

#include <cstring>
#include <string>
#include <vector>

#include "audio_codec.h"
#include "board_es8311_codec.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "waveshare_board.h"
#include "waveshare_board_config.h"

#include "esp_http_client.h"

namespace ai_chat_service {
namespace {

constexpr const char* kTag = "AiChatService";

constexpr const char* kBaseUrl = "http://ai.alexe70.ru:8446";
constexpr const char* kDeviceToken = "d3v1c3_ch4t_t0k3n_2026";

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

constexpr int kSampleRate = 16000;
constexpr int kMaxRecordSamples = kSampleRate * 10;

// HTTP response capture
struct HttpResp {
    std::string body;
    int status = 0;
};

}  // namespace

// --- State machine ---
static State s_state = State::kIdle;
static std::string s_response_text;
static std::vector<int16_t> s_audio_buffer;
static int64_t s_recording_start_us = 0;
static std::string s_last_task_id;
static int s_poll_attempts = 0;

// --- Forward declarations ---
static void StartRecording();
static void StopRecording();
static bool IsSilence();
static std::string BuildWav();
static bool ParseTaskId(const std::string& json, std::string& out_task_id);
static bool CheckResponse(const std::string& json, std::string& out_text);
static void UploadAndWait();
static void PollResult();
static HttpResp HttpPost(const std::string& url, const std::string& ct, const std::string& body);
static HttpResp HttpGet(const std::string& url);
static AudioCodec* EnsureCodec();
static void PollRecordingToBuffer();

// --- Public API ---

State GetState() { return s_state; }

const char* GetStateLabel() {
    switch (s_state) {
        case State::kIdle:          return "Idle";
        case State::kRecording:     return "Recording...";
        case State::kUploading:     return "Uploading...";
        case State::kWaitingResponse: return "Waiting for response...";
        case State::kDisplaying:    return "Done";
    }
    return "Unknown";
}

void Poll() {
    switch (s_state) {
        case State::kRecording: {
            PollRecordingToBuffer();
            int64_t elapsed_ms = (esp_timer_get_time() - s_recording_start_us) / 1000;
            if (elapsed_ms >= kMaxRecordMs) {
                StopRecording();
                UploadAndWait();
            }
            break;
        }
        case State::kWaitingResponse:
            PollResult();
            break;
        default:
            break;
    }
}

void StartInteraction() {
    s_response_text.clear();
    s_last_task_id.clear();
    s_poll_attempts = 0;
    StartRecording();
}

const std::string& GetResponseText() {
    return s_response_text;
}

// --- Internal helpers ---

static AudioCodec* EnsureCodec() {
    AudioCodec* codec = waveshare_board::GetAudioCodec();
    if (codec == nullptr) {
        ESP_LOGE(kTag, "Failed to get audio codec");
    }
    return codec;
}

static void StartRecording() {
    AudioCodec* codec = EnsureCodec();
    if (codec == nullptr) {
        s_state = State::kIdle;
        return;
    }
    s_audio_buffer.clear();
    s_audio_buffer.reserve(kMaxRecordSamples);
    s_recording_start_us = esp_timer_get_time();
    codec->EnableInput(true);
    s_state = State::kRecording;
    ESP_LOGI(kTag, "Recording started");
}

static void StopRecording() {
    AudioCodec* codec = EnsureCodec();
    if (codec != nullptr) {
        codec->EnableInput(false);
    }
    int64_t elapsed_us = esp_timer_get_time() - s_recording_start_us;
    ESP_LOGI(kTag, "Recording stopped: %d samples, %lld ms",
             (int)s_audio_buffer.size(), elapsed_us / 1000);
}

static void PollRecordingToBuffer() {
    AudioCodec* codec = EnsureCodec();
    if (codec == nullptr) {
        s_state = State::kIdle;
        return;
    }
    // Use public InputData to read samples
    std::vector<int16_t> buf;
    int samples_read = codec->ReadInputSamples(buf);
    if (samples_read > 0) {
        size_t old_size = s_audio_buffer.size();
        s_audio_buffer.resize(old_size + samples_read);
        std::memcpy(s_audio_buffer.data() + old_size, buf.data(), samples_read * sizeof(int16_t));
    }
}

static bool IsSilence() {
    if (s_audio_buffer.empty()) return true;
    int64_t sum = 0;
    for (auto s : s_audio_buffer) {
        sum += (s < 0) ? -s : s;
    }
    int avg = static_cast<int>(sum / s_audio_buffer.size());
    return avg < 50;
}

static std::string BuildWav() {
    size_t data_bytes = s_audio_buffer.size() * sizeof(int16_t);
    WavHeader header;
    header.file_size = sizeof(WavHeader) - 8 + data_bytes;
    header.data_size = data_bytes;
    header.byte_rate = kSampleRate * 2;
    header.sample_rate = kSampleRate;

    std::string wav;
    wav.resize(sizeof(WavHeader) + data_bytes);
    std::memcpy(&wav[0], &header, sizeof(WavHeader));
    if (data_bytes > 0) {
        std::memcpy(&wav[sizeof(WavHeader)], s_audio_buffer.data(), data_bytes);
    }
    return wav;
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

static HttpResp HttpPost(const std::string& url, const std::string& ct,
                          const std::string& body) {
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

static bool ParseTaskId(const std::string& json, std::string& out_task_id) {
    auto pos = json.find("\"task_id\":\"");
    if (pos == std::string::npos) return false;
    pos += 11;
    auto end = json.find("\"", pos);
    if (end == std::string::npos) return false;
    out_task_id = json.substr(pos, end - pos);
    return true;
}

static bool CheckResponse(const std::string& json, std::string& out_text) {
    auto pos = json.find("\"response\":\"");
    if (pos == std::string::npos) return false;
    pos += 12;
    auto end = json.find("\"", pos);
    if (end == std::string::npos) return false;

    std::string raw = json.substr(pos, end - pos);
    out_text.clear();
    out_text.reserve(raw.size());
    for (size_t i = 0; i < raw.size(); ++i) {
        if (raw[i] == '\\' && i + 1 < raw.size()) {
            switch (raw[i + 1]) {
                case 'n': out_text += '\n'; break;
                case 't': out_text += '\t'; break;
                case '\\': out_text += '\\'; break;
                case '"': out_text += '"'; break;
                default: out_text += raw[i + 1]; break;
            }
            ++i;
        } else {
            out_text += raw[i];
        }
    }
    return true;
}

static void UploadAndWait() {
    std::string wav_data = BuildWav();

    if (IsSilence()) {
        ESP_LOGW(kTag, "Silence detected, skipping upload");
        s_response_text = "Ne slyshno rechi. Poprobuyte eshcho raz.";
        s_state = State::kDisplaying;
        return;
    }

    s_state = State::kUploading;
    std::string upload_url = std::string(kBaseUrl) + "/api/device/chat";
    HttpResp resp = HttpPost(upload_url, "audio/wav", wav_data);

    if (resp.status != 200) {
        ESP_LOGE(kTag, "Upload failed: HTTP %d", resp.status);
        s_response_text = "Oshibka otpravki (" + std::to_string(resp.status) + ")";
        s_state = State::kDisplaying;
        return;
    }

    if (!ParseTaskId(resp.body, s_last_task_id)) {
        ESP_LOGE(kTag, "Failed to parse task_id from: %s", resp.body.c_str());
        s_response_text = "Oshibka: ne poluchen ID zadachi";
        s_state = State::kDisplaying;
        return;
    }

    s_state = State::kWaitingResponse;
    ESP_LOGI(kTag, "Uploaded, task_id=%s", s_last_task_id.c_str());
}

static void PollResult() {
    if (s_last_task_id.empty()) {
        s_state = State::kDisplaying;
        s_response_text = "Oshibka: pustoj task_id";
        return;
    }

    ++s_poll_attempts;
    if (s_poll_attempts > 60) {
        ESP_LOGW(kTag, "Polling timeout");
        s_response_text = "Tajmaut ozhidaniya otveta";
        s_state = State::kDisplaying;
        return;
    }

    std::string poll_url = std::string(kBaseUrl) + "/api/device/chat/" + s_last_task_id;
    HttpResp resp = HttpGet(poll_url);

    if (resp.status != 200) {
        ESP_LOGW(kTag, "Poll failed: HTTP %d (attempt %d)", resp.status, s_poll_attempts);
        return;
    }

    if (resp.body.find("\"status\":\"processing\"") != std::string::npos ||
        resp.body.find("\"status\":\"queued\"") != std::string::npos) {
        return;
    }

    std::string response_text;
    if (CheckResponse(resp.body, response_text)) {
        s_response_text = response_text;
    } else if (resp.body.find("\"status\":") != std::string::npos) {
        s_response_text = "Otveta poluchen";
    } else {
        s_response_text = "Ne udalos raspoznat otvet";
    }

    s_state = State::kDisplaying;
    ESP_LOGI(kTag, "Response received: %s", s_response_text.c_str());
}

}  // namespace ai_chat_service