#pragma once
#include "types.h"
#include <string>

namespace telemetry {

// Ensures cfg.device_id holds an anonymous hex device identifier (one-way SHA-256 of machine GUID or CSPRNG).
// Returns true if cfg.device_id was newly generated and should be persisted.
bool ensure_device_id(AppConfig& cfg);

// Starts the background heartbeat thread (sends nothing unless telemetry_consent_asked && telemetry_enabled && !privacy_mode).
void start(const AppConfig& cfg);

// Updates runtime telemetry config (triggers an immediate startup ping if newly enabled).
void update_config(const AppConfig& cfg);

// Cleanly stops the background telemetry thread on app exit.
void stop();

} // namespace telemetry
