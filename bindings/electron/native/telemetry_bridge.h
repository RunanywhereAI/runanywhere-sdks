#ifndef RUNANYWHERE_ELECTRON_TELEMETRY_BRIDGE_H
#define RUNANYWHERE_ELECTRON_TELEMETRY_BRIDGE_H

#ifdef RAC_ELECTRON_HAVE_DESKTOP

#include "rac/infrastructure/network/rac_environment.h"

// Sends the telemetry of a run from one background thread, so neither
// initialize() nor an inference call waits for the backend.
namespace rac_electron {

// Starts the thread and routes SDK events to it. Does nothing while it runs.
void StartTelemetry(rac_environment_t env, const char* device_id, const char* platform,
                    const char* sdk_version);

// Sends the events that are queued now and returns once the backend answered.
void FlushTelemetry();

// Keeps the URL and the token for the last events: rac_shutdown() publishes them
// and then clears both. Call it right before rac_shutdown().
void HoldTelemetryAccount();

// Sends what is still queued, for a few seconds at most, and ends the thread.
void StopTelemetry();

}  // namespace rac_electron

#endif  // RAC_ELECTRON_HAVE_DESKTOP

#endif  // RUNANYWHERE_ELECTRON_TELEMETRY_BRIDGE_H
