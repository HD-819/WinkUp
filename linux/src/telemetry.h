#pragma once
#include "types.h"

namespace telemetry {

bool ensure_device_id(AppConfig& cfg);
void start(const AppConfig& cfg);
void update_config(const AppConfig& cfg);
void stop();

} // namespace telemetry
