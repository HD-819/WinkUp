#pragma once
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <functional>
#include <string>

namespace ocr {

// Local lightweight OCR extension pack management (stored under %LOCALAPPDATA%\WinkUp\addons\ocr)
bool is_installed();
bool install_pack(std::string& status_out);
bool uninstall_pack();

// Launches the fullscreen dimmed snipping overlay; on selection complete, runs local OCR
// asynchronously and invokes on_result(recognized_text, anchor_pt, err_msg).
bool start_snip(HINSTANCE hInst,
                std::function<void(std::string text, POINT anchor, std::string err)> on_result);

bool is_snipping();

} // namespace ocr
