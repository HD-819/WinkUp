#pragma once
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include "types.h"
#include <windows.h>
#include <functional>
#include <string>

namespace ocr {

// Multi-provider OCR extension pack management (%LOCALAPPDATA%\WinkUp\addons\ocr)
// Supported providers: "winrt" (offline Windows Neural OCR), "ocrspace" (cloud multilingual OCR),
// "vision_ai" (OpenAI-compatible multimodal vision OCR).
bool is_installed();
bool is_provider_installed(const std::string& provider);
bool install_pack(std::string& status_out, const std::string& provider = "winrt");
bool uninstall_pack(const std::string& provider = "winrt");

// Launches the fullscreen dimmed snipping overlay; on selection complete, immediately invokes
// on_start(anchor_pt) so the UI can show "检测中…", then runs the selected OCR provider
// asynchronously and invokes on_result(recognized_text, anchor_pt, err_msg).
bool start_snip(HINSTANCE hInst,
                const AppConfig& cfg,
                std::function<void(std::string text, POINT anchor, std::string err)> on_result,
                std::function<void(POINT anchor)> on_start = nullptr);

bool is_snipping();

} // namespace ocr
