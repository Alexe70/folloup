#include "ai_chat_service.h"

#include <algorithm>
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

#include "cJSON.h"
#include "esp_crt_bundle.h"
#include "esp_http_client.h"

namespace ai_chat_service {
namespace {

constexpr const char* kTag = "AiChatService";

constexpr const char* kBaseUrl = "https://ai.alexe70.ru:8446";
constexpr const char* kDeviceToken = "d3v1c3_ch4t_t0k3n_2026";

constexpr int kSampleRate = 16000;
constexpr int kMaxRecordSamples = kSampleRate * (kMaxRecordMs / 1000);  // safety limit
constexpr int kReadChunkSamples = 240;               // I2S DMA frames per read
// A ReadRaw() that returns nothing costs up to ~1 s (codec read timeout). Give the input
// a few chances, then abort the recording instead of spinning.
constexpr int kMaxEmptyReads = 5;
constexpr int kEmptyReadDelayMs = 20;
// StopAndSend() waits this long for the reader task to notice s_rec_run == false.
constexpr int kRecStopTimeoutMs = 2000;

// The server (FastAPI) only accepts multipart/form-data with a binary "file" part.
constexpr const char* kMultipartBoundary = "----folloupBoundary7MA4YWxk";
// Capture stays 16 kHz PCM16, but the upload is 8 kHz IMA ADPCM: 4 KB/s instead of
// 32 KB/s, so a 7 s recording is ~28 KB. The server pipeline (ffmpeg) decodes it; mu-law
// (8 KB/s) was tried first but a 7.5 s clip no longer fits a slow uplink.
constexpr uint32_t kUploadSampleRate = 8000;
constexpr uint16_t kAdpcmFormatTag = 0x0011;
constexpr int kAdpcmBlockAlign = 256;  // bytes per ADPCM block
constexpr int kAdpcmSamplesPerBlock = (kAdpcmBlockAlign - 4) * 2 + 1;
constexpr uint32_t kAdpcmByteRate =
    kUploadSampleRate * kAdpcmBlockAlign / kAdpcmSamplesPerBlock;
// Upload: the body is streamed in small chunks so the UI can show progress and a stalled
// link is bounded by a wall-clock budget instead of one huge blocking write.
constexpr int kUploadChunkBytes = 2048;
constexpr int kUploadIoTimeoutMs = 30000;
constexpr int kUploadBudgetMs = 180000;
// Only an early transport failure is worth retrying; a long slow attempt has already
// spent its budget and a second one would just double the wait.
constexpr int kUploadRetryMaxElapsedMs = 20000;
constexpr int kUploadAttempts = 2;
constexpr int kPollHttpTimeoutMs = 8000;
constexpr int kPollIntervalMs = 1000;
constexpr int kPollDeadlineMs = 90000;
// The chat screen only fits a couple of exchanges, so a small ring is plenty.
constexpr size_t kMaxHistoryEntries = 8;

// WAV header for 8 kHz mono IMA ADPCM (format tag 0x11, 4 bits per sample)
#pragma pack(push, 1)
struct WavHeader {
    char riff[4] = {'R', 'I', 'F', 'F'};
    uint32_t file_size = 0;
    char wave[4] = {'W', 'A', 'V', 'E'};
    char fmt[4] = {'f', 'm', 't', ' '};
    uint32_t fmt_size = 20;  // WAVEFORMATEX: 16 + cbSize(2) + samples_per_block(2)
    uint16_t audio_format = kAdpcmFormatTag;
    uint16_t num_channels = 1;
    uint32_t sample_rate = kUploadSampleRate;
    uint32_t byte_rate = kAdpcmByteRate;
    uint16_t block_align = kAdpcmBlockAlign;
    uint16_t bits_per_sample = 4;
    uint16_t cb_size = 2;
    uint16_t samples_per_block = kAdpcmSamplesPerBlock;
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
// s_state is touched by the button task, the send worker and StatusTask, so it is
// atomic: StopAndSend() claims the kRecording -> kUploading transition with a CAS.
static std::atomic<State> s_state{State::kIdle};
static std::string s_response_text;
static std::string s_transcript_text;
static std::vector<Exchange> s_history;  // finished exchanges, oldest first
// Last status seen by the poll loop: logged only on change, the poll runs every second.
static std::string s_prev_poll_status;
static std::mutex s_text_mutex;
static std::vector<int16_t> s_audio_buffer;
static std::string s_last_task_id;
static std::atomic<int> s_upload_percent{0};
static int64_t s_rec_start_us = 0;
static TaskHandle_t s_recording_task = nullptr;
static TaskHandle_t s_send_task = nullptr;
static QueueHandle_t s_send_queue = nullptr;
static std::mutex s_buffer_mutex;
// The recording task owns its own lifetime: we never vTaskDelete() it from the
// caller, because it may be holding s_buffer_mutex or blocked in ReadRaw().
static std::atomic<bool> s_rec_run{false};
static std::atomic<bool> s_rec_alive{false};
// Set by the reader task when the audio input stops producing samples; Poll() turns it
// into a visible "Mic error" instead of leaving the UI stuck in "Recording".
static std::atomic<bool> s_rec_error{false};

// --- Forward declarations ---
static AudioCodec* EnsureCodec();
static void ClearState();
static bool IsSilence();
static std::string BuildMultipartBody();
static void FinishInteraction(std::string response_text);
static void UploadAndSend();
static void PollResult();
static void PollUntilDone();
static bool ParseTaskId(const std::string& json, std::string& out);
static esp_err_t HttpEventHandler(esp_http_client_event_t* evt);
static void SetAuthorization(esp_http_client_handle_t client);
static HttpResp HttpGet(const std::string& url, int timeout_ms);
static HttpResp UploadBody(const std::string& url, const std::string& content_type,
                           const std::string& body);
static void RecordingTaskFunc(void* arg);
static void SendWorkerTask(void* arg);

// --- Public API ---

State GetState() { return s_state.load(); }

const char* GetStateLabel() {
    switch (s_state.load()) {
        case State::kIdle:          return "Idle";
        case State::kRecording:     return "Recording...";
        case State::kUploading:     return "Sending...";
        case State::kWaitingResponse: return "Waiting...";
        case State::kDisplaying:    return "Done";
    }
    return "Unknown";
}

void Poll() {
    // Must stay non-blocking: called from StatusTask. Network polling runs in the
    // send worker; here we only enforce the recording length limit.
    if (s_state.load() != State::kRecording) {
        return;
    }
    if (s_rec_error) {
        // The reader task gave up on the audio input: leave kRecording so the UI can
        // show the failure instead of staying on "Recording" forever.
        ESP_LOGE(kTag, "Recording aborted: audio input error");
        AudioCodec* codec = EnsureCodec();
        if (codec != nullptr) {
            codec->EnableInput(false);
        }
        FinishInteraction("Mic error");
        return;
    }
    if (s_rec_start_us == 0) {
        return;
    }
    if (esp_timer_get_time() - s_rec_start_us < static_cast<int64_t>(kMaxRecordMs) * 1000) {
        return;
    }
    ESP_LOGW(kTag, "Recording reached %d ms limit, stopping", kMaxRecordMs);
    StopAndSend();
}

void StartRecording() {
    const State state = s_state.load();
    if (state == State::kRecording || state == State::kUploading ||
        state == State::kWaitingResponse) {
        ESP_LOGW(kTag, "StartRecording ignored: busy (state=%d)", static_cast<int>(state));
        return;
    }
    AudioCodec* codec = EnsureCodec();
    if (codec == nullptr) return;

    ClearState();
    s_audio_buffer.reserve(kMaxRecordSamples);
    codec->EnableInput(true);

    // Spawn a task that reads I2S samples as they arrive
    s_rec_run = true;
    s_rec_alive = true;
    if (xTaskCreate(RecordingTaskFunc, "rec_read", 4096, nullptr, 10, &s_recording_task) != pdPASS) {
        // Without the reader task s_rec_alive would never clear and StopAndSend()
        // would spin on the next release.
        s_rec_alive = false;
        s_rec_run = false;
        s_recording_task = nullptr;
        codec->EnableInput(false);
        ESP_LOGE(kTag, "Failed to start recording task");
        return;
    }
    s_rec_start_us = esp_timer_get_time();
    s_state = State::kRecording;

    if (s_send_queue == nullptr) {
        s_send_queue = xQueueCreate(2, sizeof(int));
        xTaskCreate(SendWorkerTask, "send_worker", 8192, nullptr, 10, &s_send_task);
    }

    ESP_LOGI(kTag, "Recording started (walkie-talkie)");
}

void StopAndSend() {
    // Claim the transition atomically: kLongPressUp + kPressUp (or the 10 s limit
    // from Poll()) can race, and only one of them may start the upload.
    State expected = State::kRecording;
    if (!s_state.compare_exchange_strong(expected, State::kUploading)) {
        // A long release emits kLongPressUp and kPressUp, so the second call is expected.
        ESP_LOGI(kTag, "StopAndSend called but not recording (state=%d)",
                 static_cast<int>(expected));
        return;
    }

    // Ask the recording task to finish on its own and wait for the flag, so it
    // can never be killed while holding s_buffer_mutex. The wait is bounded: a stuck
    // reader must not freeze the caller (button task / StatusTask) forever.
    s_rec_run = false;
    // Tick-based deadline: pdMS_TO_TICKS(5) rounds to 0 ticks at CONFIG_FREERTOS_HZ=100,
    // so accumulating milliseconds in a loop would not actually wait at all.
    const TickType_t stop_deadline = xTaskGetTickCount() + pdMS_TO_TICKS(kRecStopTimeoutMs);
    while (s_rec_alive && xTaskGetTickCount() < stop_deadline) {
        vTaskDelay(pdMS_TO_TICKS(kEmptyReadDelayMs));
    }
    if (s_rec_alive) {
        ESP_LOGW(kTag, "Recording task still alive after %d ms; continuing",
                 kRecStopTimeoutMs);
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

std::string GetResponseText() {
    std::lock_guard<std::mutex> lock(s_text_mutex);
    return s_response_text;
}

std::string GetTranscriptText() {
    std::lock_guard<std::mutex> lock(s_text_mutex);
    return s_transcript_text;
}

int GetUploadProgressPercent() { return s_upload_percent.load(); }

std::vector<Exchange> GetHistory() {
    std::lock_guard<std::mutex> lock(s_text_mutex);
    return s_history;
}

// Archives the finished interaction and hands the result to the UI. Keeping this in one
// place guarantees every terminal path lands in the history exactly once.
static void FinishInteraction(std::string response_text) {
    std::lock_guard<std::mutex> lock(s_text_mutex);
    s_history.push_back(Exchange{s_transcript_text, response_text});
    if (s_history.size() > kMaxHistoryEntries) {
        s_history.erase(s_history.begin());
    }
    s_response_text = std::move(response_text);
    s_state = State::kDisplaying;
}

// The poll loop runs once a second and repeats the same transcript until the answer is
// ready, so only an actual change is worth a log line.
static void MaybeSetTranscript(const std::string& transcript) {
    std::lock_guard<std::mutex> lock(s_text_mutex);
    if (s_transcript_text == transcript) {
        return;
    }
    s_transcript_text = transcript;
    ESP_LOGI(kTag, "Transcript: %u chars", static_cast<unsigned>(transcript.size()));
}

static void LogPollStatus(const std::string& status) {
    if (status == s_prev_poll_status) {
        return;
    }
    s_prev_poll_status = status;
    ESP_LOGI(kTag, "Poll status: %s", status.c_str());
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
    s_last_task_id.clear();
    s_rec_start_us = 0;
    s_rec_error = false;
    std::lock_guard<std::mutex> text_lock(s_text_mutex);
    s_response_text.clear();
    s_transcript_text.clear();
    s_prev_poll_status.clear();
}

static bool IsSilence() {
    std::lock_guard<std::mutex> lock(s_buffer_mutex);
    if (s_audio_buffer.empty()) return true;
    int64_t sum = 0;
    for (auto s : s_audio_buffer) sum += (s < 0) ? -s : s;
    return (sum / (int64_t)s_audio_buffer.size()) < 50;
}

// IMA ADPCM (the same tables the WAV 0x11 format uses).
static const int32_t kAdpcmStepTable[89] = {
    7,     8,     9,     10,    11,    12,    13,    14,    16,    17,    19,    21,
    23,    25,    28,    31,    34,    37,    41,    45,    50,    55,    60,    66,
    73,    80,    88,    97,    107,   118,   130,   143,   157,   173,   190,   209,
    230,   253,   279,   307,   337,   371,   409,   450,   495,   545,   598,   658,
    724,   796,   876,   963,   1060,  1166,  1282,  1411,  1552,  1707,  1878,  2066,
    2272,  2499,  2749,  3024,  3327,  3660,  4026,  4428,  4871,  5358,  5894,  6484,
    7132,  7845,  8630,  9493,  10442, 11487, 12635, 13899, 15289, 16818, 18500, 20350,
    22385, 24623, 27086, 29794, 32767,
};
static const int8_t kAdpcmIndexTable[8] = {-1, -1, -1, -1, 2, 4, 6, 8};

// Downsamples the 16 kHz capture buffer 2:1 (box average) and IMA-ADPCM encodes it into
// 256-byte blocks (4 samples per byte).
static std::vector<uint8_t> EncodeAdpcm8k() {
    std::vector<int16_t> pcm;
    {
        std::lock_guard<std::mutex> lock(s_buffer_mutex);
        pcm.reserve(s_audio_buffer.size() / 2);
        for (size_t i = 0; i + 1 < s_audio_buffer.size(); i += 2) {
            const int32_t average = (static_cast<int32_t>(s_audio_buffer[i]) +
                                     static_cast<int32_t>(s_audio_buffer[i + 1])) /
                                    2;
            pcm.push_back(static_cast<int16_t>(average));
        }
    }

    std::vector<uint8_t> out;
    out.reserve(pcm.size() / 2 + kAdpcmBlockAlign);
    uint8_t nibbles[kAdpcmSamplesPerBlock];
    size_t pos = 0;
    while (pos < pcm.size()) {
        const size_t block_start = out.size();
        const size_t block_samples =
            std::min<size_t>(kAdpcmSamplesPerBlock, pcm.size() - pos);

        int32_t predictor = pcm[pos];
        int index = 0;
        out.push_back(static_cast<uint8_t>(predictor & 0xFF));
        out.push_back(static_cast<uint8_t>((predictor >> 8) & 0xFF));
        out.push_back(static_cast<uint8_t>(index));
        out.push_back(0);

        size_t nibble_count = 0;
        for (size_t i = 1; i < block_samples; ++i) {
            const int32_t step = kAdpcmStepTable[index];
            int32_t diff = static_cast<int32_t>(pcm[pos + i]) - predictor;
            uint8_t code = 0;
            if (diff < 0) {
                code = 8;
                diff = -diff;
            }
            int32_t vpdiff = step >> 3;
            if (diff >= step) {
                code |= 4;
                diff -= step;
                vpdiff += step;
            }
            if (diff >= (step >> 1)) {
                code |= 2;
                diff -= step >> 1;
                vpdiff += step >> 1;
            }
            if (diff >= (step >> 2)) {
                code |= 1;
                vpdiff += step >> 2;
            }
            if (code & 8) {
                predictor -= vpdiff;
            } else {
                predictor += vpdiff;
            }
            if (predictor > 32767) predictor = 32767;
            if (predictor < -32768) predictor = -32768;
            index += kAdpcmIndexTable[code & 7];
            if (index < 0) index = 0;
            if (index > 88) index = 88;
            nibbles[nibble_count++] = code;
        }
        if (nibble_count % 2 != 0) {
            nibbles[nibble_count++] = 0;
        }
        for (size_t i = 0; i < nibble_count; i += 2) {
            out.push_back(static_cast<uint8_t>((nibbles[i] << 4) | nibbles[i + 1]));
        }
        while (out.size() - block_start < static_cast<size_t>(kAdpcmBlockAlign)) {
            out.push_back(0);
        }
        pos += block_samples;
    }
    return out;
}

// Builds a multipart/form-data body with the recorded audio as the "file" part.
static std::string BuildMultipartBody() {
    const std::vector<uint8_t> audio = EncodeAdpcm8k();
    const size_t data_bytes = audio.size();

    WavHeader header;
    header.file_size = sizeof(WavHeader) - 8 + data_bytes;
    header.data_size = data_bytes;

    const std::string part_head = std::string("--") + kMultipartBoundary + "\r\n" +
                                  "Content-Disposition: form-data; name=\"file\"; "
                                  "filename=\"audio.wav\"\r\n" +
                                  "Content-Type: audio/wav\r\n\r\n";
    const std::string part_tail = std::string("\r\n--") + kMultipartBoundary + "--\r\n";

    std::string body;
    body.resize(part_head.size() + sizeof(WavHeader) + data_bytes + part_tail.size());

    size_t offset = 0;
    std::memcpy(&body[offset], part_head.data(), part_head.size());
    offset += part_head.size();
    std::memcpy(&body[offset], &header, sizeof(WavHeader));
    offset += sizeof(WavHeader);
    if (data_bytes > 0) {
        std::memcpy(&body[offset], audio.data(), data_bytes);
        offset += data_bytes;
    }
    std::memcpy(&body[offset], part_tail.data(), part_tail.size());
    return body;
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
    int empty_reads = 0;

    while (s_rec_run) {
        const int n = codec->ReadRaw(buf, kReadChunkSamples);
        if (n > 0) {
            empty_reads = 0;
            std::lock_guard<std::mutex> lock(s_buffer_mutex);
            if (s_audio_buffer.size() + static_cast<size_t>(n) > kMaxRecordSamples) {
                // Safety limit reached, stop recording
                break;
            }
            s_audio_buffer.insert(s_audio_buffer.end(), buf, buf + n);
            continue;
        }
        // Nothing came back from the codec (DMA starved or the codec is erroring out).
        // Never spin here: taskYIELD() at this priority would starve StatusTask and the
        // button task, freezing the UI in "Recording".
        if (++empty_reads > kMaxEmptyReads) {
            ESP_LOGE(kTag, "Audio input produced no samples %d times, aborting recording",
                     empty_reads);
            s_rec_error = true;
            break;
        }
        vTaskDelay(pdMS_TO_TICKS(kEmptyReadDelayMs));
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
        // Result polling lives here, not in StatusTask: StatusTask drives the UI and
        // must never block on a network round-trip.
        PollUntilDone();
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

// The server authenticates with HTTPBearer, so the header needs the scheme prefix;
// a bare token is answered with 401 "Missing Authorization header".
static void SetAuthorization(esp_http_client_handle_t client) {
    const std::string header = std::string("Bearer ") + kDeviceToken;
    esp_http_client_set_header(client, "Authorization", header.c_str());
}

// Streams the request body in chunks: lets the UI show progress and bounds a stalled
// link with a wall-clock budget instead of one giant blocking write.
static HttpResp UploadBody(const std::string& url, const std::string& content_type,
                           const std::string& body) {
    HttpResp resp;
    esp_http_client_config_t cfg = {};
    cfg.url = url.c_str();
    cfg.timeout_ms = kUploadIoTimeoutMs;
    cfg.crt_bundle_attach = esp_crt_bundle_attach;

    esp_http_client_handle_t client = esp_http_client_init(&cfg);
    if (client == nullptr) {
        return resp;
    }
    esp_http_client_set_method(client, HTTP_METHOD_POST);
    esp_http_client_set_header(client, "Content-Type", content_type.c_str());
    SetAuthorization(client);

    if (esp_http_client_open(client, static_cast<int>(body.size())) != ESP_OK) {
        ESP_LOGE(kTag, "Upload open failed");
        esp_http_client_cleanup(client);
        return resp;
    }

    const int64_t deadline_us =
        esp_timer_get_time() + static_cast<int64_t>(kUploadBudgetMs) * 1000;
    size_t sent = 0;
    bool failed = false;
    while (sent < body.size()) {
        const size_t remaining = body.size() - sent;
        const int chunk = static_cast<int>(remaining > static_cast<size_t>(kUploadChunkBytes)
                                               ? kUploadChunkBytes
                                               : remaining);
        const int written = esp_http_client_write(client, body.data() + sent, chunk);
        if (written <= 0) {
            ESP_LOGW(kTag, "Upload write stalled at %u/%u bytes", static_cast<unsigned>(sent),
                     static_cast<unsigned>(body.size()));
            failed = true;
            break;
        }
        sent += static_cast<size_t>(written);
        s_upload_percent = static_cast<int>((sent * 100) / body.size());
        if (esp_timer_get_time() > deadline_us) {
            ESP_LOGW(kTag, "Upload budget %d ms exceeded at %u/%u bytes", kUploadBudgetMs,
                     static_cast<unsigned>(sent), static_cast<unsigned>(body.size()));
            failed = true;
            break;
        }
    }

    if (!failed && esp_http_client_fetch_headers(client) >= 0) {
        char buf[256];
        for (;;) {
            const int n = esp_http_client_read(client, buf, sizeof(buf));
            if (n <= 0) {
                break;
            }
            resp.body.append(buf, static_cast<size_t>(n));
        }
        resp.status = esp_http_client_get_status_code(client);
    }

    esp_http_client_cleanup(client);
    return resp;
}

static HttpResp HttpGet(const std::string& url, int timeout_ms) {
    HttpResp resp;
    esp_http_client_config_t cfg = {};
    cfg.url = url.c_str();
    cfg.event_handler = HttpEventHandler;
    cfg.user_data = &resp;
    cfg.timeout_ms = timeout_ms;
    cfg.crt_bundle_attach = esp_crt_bundle_attach;

    esp_http_client_handle_t client = esp_http_client_init(&cfg);
    esp_http_client_set_method(client, HTTP_METHOD_GET);
    SetAuthorization(client);

    esp_err_t err = esp_http_client_perform(client);
    if (err != ESP_OK) {
        ESP_LOGE(kTag, "HTTP GET failed: %s", esp_err_to_name(err));
        resp.status = 0;
    }
    esp_http_client_cleanup(client);
    return resp;
}

static std::string JsonString(const cJSON* root, const char* name) {
    const cJSON* item = cJSON_GetObjectItemCaseSensitive(root, name);
    if (!cJSON_IsString(item) || item->valuestring == nullptr) {
        return {};
    }
    return item->valuestring;
}

static bool ParseTaskId(const std::string& json, std::string& out) {
    cJSON* root = cJSON_Parse(json.c_str());
    if (root == nullptr) {
        return false;
    }
    const std::string id = JsonString(root, "task_id");
    cJSON_Delete(root);
    if (id.empty()) {
        return false;
    }
    out = id;
    return true;
}

static void UploadAndSend() {
    // No network stack or no association: bail out before esp_http_client touches
    // lwIP, otherwise getaddrinfo fails ("Invalid mbox") and the task crashes.
    if (!wifi_service::IsConnected()) {
        ESP_LOGW(kTag, "No Wi-Fi connection, aborting upload");
        FinishInteraction("No Wi-Fi");
        return;
    }

    // Check silence before building the (potentially ~320 KB) request body.
    if (IsSilence()) {
        ESP_LOGW(kTag, "Silence, skipping");
        FinishInteraction("No speech detected");
        return;
    }

    s_state = State::kUploading;

    std::string body = BuildMultipartBody();
    ESP_LOGI(kTag, "Uploading %u bytes", static_cast<unsigned>(body.size()));

    const std::string url = std::string(kBaseUrl) + "/api/device/chat";
    const std::string content_type =
        std::string("multipart/form-data; boundary=") + kMultipartBoundary;
    HttpResp resp;
    for (int attempt = 1; attempt <= kUploadAttempts; ++attempt) {
        s_upload_percent = 0;
        const int64_t start_us = esp_timer_get_time();
        resp = UploadBody(url, content_type, body);
        if (resp.status != 0) {
            break;
        }
        const int elapsed_ms = static_cast<int>((esp_timer_get_time() - start_us) / 1000);
        ESP_LOGW(kTag, "Upload attempt %d/%d failed after %d ms", attempt, kUploadAttempts,
                 elapsed_ms);
        if (attempt >= kUploadAttempts || elapsed_ms > kUploadRetryMaxElapsedMs) {
            break;
        }
        vTaskDelay(pdMS_TO_TICKS(1000));
    }
    s_upload_percent = 0;
    body.clear();
    body.shrink_to_fit();

    if (resp.status != 200) {
        ESP_LOGE(kTag, "Upload HTTP %d", resp.status);
        FinishInteraction(resp.status == 0 ? "Network error"
                                          : "Upload error " + std::to_string(resp.status));
        return;
    }

    std::string task_id;
    if (!ParseTaskId(resp.body, task_id)) {
        ESP_LOGE(kTag, "No task_id in: %.120s", resp.body.c_str());
        FinishInteraction("No task ID");
        return;
    }
    s_last_task_id = task_id;

    s_state = State::kWaitingResponse;
    ESP_LOGI(kTag, "Uploaded, task=%s", s_last_task_id.c_str());
}

// One poll round-trip. Returns with s_state == kWaitingResponse while the server is
// still working on the task.
static void PollResult() {
    if (s_last_task_id.empty()) {
        FinishInteraction("Empty task ID");
        return;
    }

    const std::string url = std::string(kBaseUrl) + "/api/device/chat/" + s_last_task_id;
    HttpResp resp = HttpGet(url, kPollHttpTimeoutMs);

    if (resp.status != 200) {
        ESP_LOGW(kTag, "Poll HTTP %d", resp.status);
        return;
    }

    cJSON* root = cJSON_Parse(resp.body.c_str());
    if (root == nullptr) {
        ESP_LOGW(kTag, "Poll: unparsable body: %.120s", resp.body.c_str());
        return;
    }
    const std::string status = JsonString(root, "status");
    const std::string transcript = JsonString(root, "transcript");
    const std::string response = JsonString(root, "response");
    const std::string error_text = JsonString(root, "error");
    const std::string detail = JsonString(root, "detail");  // FastAPI-style failures
    cJSON_Delete(root);
    LogPollStatus(status);

    // In-flight states reported by the server while the task is still being worked on.
    // The transcript shows up as soon as the speech has been recognised (from "thinking").
    if (status == "queued" || status == "processing" ||
        status == "transcribing" || status == "thinking") {
        if (!transcript.empty()) {
            MaybeSetTranscript(transcript);
        }
        return;
    }

    if (status == "completed" || status == "done") {
        if (!transcript.empty()) {
            MaybeSetTranscript(transcript);
        }
        ESP_LOGI(kTag, "Got response (status=%s, %u chars)", status.c_str(),
                 static_cast<unsigned>(response.size()));
        FinishInteraction(response.empty() ? "Empty response" : response);
        return;
    }

    if (status == "failed" || status == "error") {
        if (!transcript.empty()) {
            MaybeSetTranscript(transcript);
        }
        ESP_LOGW(kTag, "Task failed: %.160s", resp.body.c_str());
        const std::string& message = !error_text.empty() ? error_text : detail;
        FinishInteraction(message.empty() ? "Server error" : message);
        return;
    }

    // Unknown terminal state: surface it instead of pretending we have an answer.
    ESP_LOGW(kTag, "Poll: unexpected status '%s'", status.c_str());
    FinishInteraction(status.empty() ? "Response received" : status);
}

// Drives the poll loop from the send worker until the task reaches a terminal state
// or the wall-clock deadline expires.
static void PollUntilDone() {
    const int64_t deadline_us =
        esp_timer_get_time() + static_cast<int64_t>(kPollDeadlineMs) * 1000;
    while (s_state.load() == State::kWaitingResponse) {
        PollResult();
        if (s_state.load() != State::kWaitingResponse) {
            return;
        }
        if (esp_timer_get_time() >= deadline_us) {
            ESP_LOGW(kTag, "Poll timeout after %d ms", kPollDeadlineMs);
            FinishInteraction("Timeout");
            return;
        }
        vTaskDelay(pdMS_TO_TICKS(kPollIntervalMs));
    }
}

}  // namespace ai_chat_service