#pragma once
#include "types.h"
#include <functional>
#include <string>

namespace ocr {

bool is_installed();
bool is_provider_installed(const std::string& provider);
bool is_snipping();

bool install_pack(std::string& status_out, const std::string& provider = "tesseract");
bool uninstall_pack(const std::string& provider = "tesseract");

// Starts interactive screen snipping (GTK3+Cairo fullscreen overlay on X11; slurp+grim / gnome-screenshot / spectacle on Wayland),
// invokes on_captured immediately after crop, then runs OCR off the UI thread and invokes on_done.
void start_snip(
    const AppConfig& cfg,
    std::function<void(std::string text, ScreenPoint anchor, std::string err)> on_done,
    std::function<void(ScreenPoint anchor)> on_captured = nullptr);

// Utility exposed for testing/post-processing
std::string strip_cjk_spaces(const std::string& input);

} // namespace ocr
