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

int compare_versions(const std::string& a, const std::string& b);
UpdateInfo check_for_update();

// Downloads the Linux update package (.deb or .tar.gz) to ~/Downloads (or /tmp),
// verifies SHA-256 when provided, and opens it / its folder via xdg-open.
bool download_and_open_update(
    const std::string& url,
    const std::string& expected_sha256,
    std::function<void(int pct, const std::string& stage)> on_progress,
    std::string& saved_path_out,
    std::string& err_out);

} // namespace updater
