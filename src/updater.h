#pragma once
#include "version.h"
#include <functional>
#include <string>

namespace updater {

inline constexpr const char* kCurrentVersion = WINKUP_VERSION_STR;
inline constexpr const char* kUpdateManifestUrl = "https://update.winkup.funcdle.win/latest.json";

struct UpdateInfo {
    bool ok = false;
    bool has_update = false;
    std::string current_version;
    std::string latest_version;
    std::string released_at;
    std::string notes;
    std::string download_url;
    std::string sha256;
    std::string error;
};

// Compares semantic versions like "1.2.0" vs "1.1.9". Returns >0 if a > b, <0 if a < b, 0 if equal.
int compare_versions(const std::string& a, const std::string& b);

// Fetches latest.json over WinHTTP and compares with kCurrentVersion.
UpdateInfo check_for_update();

// Streams installer to %TEMP%\WinkUp_Setup_Update.exe, verifies SHA-256 (when non-empty),
// and launches it. Returns true if the installer process was started.
bool download_and_launch_installer(
    const std::string& url,
    const std::string& expected_sha256,
    std::function<void(int pct, const std::string& stage)> on_progress,
    std::string& err_out);

} // namespace updater
