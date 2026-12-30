#ifndef AI_CHAT_SERVICE_H_
#define AI_CHAT_SERVICE_H_

#include <cstdint>
#include <string>
#include <vector>

namespace ai_chat_service {

// Max recording duration in milliseconds (safety limit for walkie-talkie mode)
constexpr int kMaxRecordMs = 7000;

// States
enum class State {
    kIdle,
    kRecording,
    kUploading,
    kWaitingResponse,
    kDisplaying,
};

// One finished interaction: what the user said and what came back.
struct Exchange {
    std::string transcript;
    std::string response;
};

State GetState();
const char* GetStateLabel();

// Call periodically to drive the state machine (must be called regularly).
void Poll();

// Walkie-talkie recording: call StartRecording() when BOOT pressed,
// StopAndSend() when BOOT released. Starts a new interaction.
void StartRecording();
void StopAndSend();

// Returns the response text (if any) since last interaction.
std::string GetResponseText();

// Recognised speech for the last interaction; usually available before the answer.
std::string GetTranscriptText();

// Completed interactions, oldest first (bounded, RAM only).
std::vector<Exchange> GetHistory();

// Progress of the in-flight upload (0..100), for the "Sending..." screen.
int GetUploadProgressPercent();

}  // namespace ai_chat_service

#endif  // AI_CHAT_SERVICE_H_