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

// Returns true if the current mouse cursor is the standard text I-beam cursor.
bool is_text_cursor();

// Returns true if the current mouse cursor indicates a non-text action (resize, hand, move, wait, crosshair).
bool is_non_text_action_cursor();

// Extracts selected text (or word under cursor via UIA if no selection).
// When allow_ctrl_c is false, only silent read-only UIA selection is queried (no synthetic Ctrl+C).
std::string capture_text(POINT cursor_pt, bool allow_word_at_cursor = true, bool allow_ctrl_c = true);

// Auto-selects and extracts the word (mode="word") or sentence (mode="sentence") under cursor_pt.
// click_elapsed_ms is the time since the user's initiating LBUTTONDOWN, used to avoid triple-clicking in word mode.
std::string capture_word_at(POINT cursor_pt, const std::string& mode = "word", uint64_t click_elapsed_ms = 0);

// Pre-initializes UI Automation on a background thread so the first lookup doesn't pay cold-start cost.
void warm_up();

} // namespace selection
