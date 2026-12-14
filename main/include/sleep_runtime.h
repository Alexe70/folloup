#ifndef SLEEP_RUNTIME_H_
#define SLEEP_RUNTIME_H_

#include "esp_err.h"

// Glue between device_sleep_service (policy) and the hardware (panel, light sleep).
// The service only decides *what* should happen; this module performs it and restores
// peripherals after a light-sleep cycle.
namespace sleep_runtime {

// Registers blocker/handler, initializes the service and applies the default timeouts.
esp_err_t Init();

// True while the press that woke the device is still considered part of the wake
// gesture, so it is not double-counted as an application action.
bool IsWakeGestureActive();
void ClearWakeGesture();

// Consumes one classified button event against the active wake gesture.
void NotifyWakeGestureButtonEvent();

}  // namespace sleep_runtime

#endif  // SLEEP_RUNTIME_H_
