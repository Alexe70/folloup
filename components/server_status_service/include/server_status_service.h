#ifndef SERVER_STATUS_SERVICE_H_
#define SERVER_STATUS_SERVICE_H_

namespace server_status_service {

enum class Status {
    kUnknown,   // never checked yet
    kOnline,    // last probe succeeded
    kOffline,   // last probe failed
};

// Starts the background probe task. Safe to call once during bring-up.
void Init();

// Last known server reachability, updated by the background probe.
Status GetStatus();

// True while the device is allowed to touch the network (Wi-Fi up and the chip
// is not in light sleep). False means "don't probe now".
bool IsProbeAllowed();

// Ask for an immediate probe on the next task tick (ignored while asleep).
void RequestProbe(const char* reason);

const char* StatusLabel(Status status);

}  // namespace server_status_service

#endif  // SERVER_STATUS_SERVICE_H_
