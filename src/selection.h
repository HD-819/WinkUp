#pragma once
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <string>
#include <vector>

namespace selection {

// Returns process name (e.g. "chrome.exe") of the foreground window
std::string get_foreground_process_name();

// Checks whether the foreground app is in the user's blacklist
bool is_foreground_blacklisted(const std::vector<std::string>& blacklist);

// Extracts selected text (or word under cursor via UIA if no selection)
// Uses UI Automation first (zero clipboard touch), falls back to safe Ctrl+C with restore.
std::string capture_text(POINT cursor_pt, bool allow_word_at_cursor = true);

// Auto-selects and extracts the single word under cursor_pt (used by Ctrl + Left Click).
// Optionally outputs the word's bounding screen rect in out_rect (with out_has_rect = true).
std::string capture_word_at(POINT cursor_pt, RECT* out_rect = nullptr, bool* out_has_rect = nullptr);

// Pre-initializes UI Automation on a background thread so the first lookup doesn't pay cold-start cost.
void warm_up();

} // namespace selection
