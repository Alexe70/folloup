#ifndef AI_CHAT_SERVICE_H_
#define AI_CHAT_SERVICE_H_

#include <cstdint>
#include <string>

namespace ai_chat_service {

// Max recording duration in milliseconds
constexpr int kMaxRecordMs = 10000;

// States
enum class State {
    kIdle,
    kRecording,
    kUploading,
    kWaitingResponse,
    kDisplaying,
};

State GetState();
const char* GetStateLabel();

// Call periodically (every ~100ms) to drive the state machine.
void Poll();

// Start a new AI chat interaction (records audio, uploads, waits for response).
void StartInteraction();

// Returns the response text (if any) since last StartInteraction.
const std::string& GetResponseText();

}  // namespace ai_chat_service

#endif  // AI_CHAT_SERVICE_H_