#pragma once
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <cstdint>
#include <string>
#include <vector>

namespace selection {

// Sets the coordinator window handle used to properly own the Win32 clipboard.
void set_owner_hwnd(HWND hwnd);

// Returns process name (e.g. "chrome.exe") of the foreground window.
std::string get_foreground_process_name();

// Checks whether the foreground app is in the user's blacklist.
bool is_foreground_blacklisted(const std::vector<std::string>& blacklist);

// Returns true if the foreground process runs elevated / above Medium integrity (UIPI).
bool is_foreground_elevated();

// Returns true if the foreground window is a known terminal or console host.
bool is_foreground_terminal();

// Returns true if the current mouse cursor is the standard text I-beam cursor.
bool is_text_cursor();

// Returns true if the current mouse cursor indicates a non-text action (resize, hand, move, wait, crosshair).
bool is_non_text_action_cursor();

// Returns true ONLY for clearly non-text interactive UI widgets (without Text/Value pattern)
// or creative/video-editor canvases when not using an I-beam cursor.
bool is_non_text_control_at(POINT pt);

// Read-only UI Automation text capture (no synthetic Ctrl+C / clipboard mutation).
std::string capture_uia_only(POINT cursor_pt, bool allow_word_at_cursor = false);

// Extracts selected text (or word under cursor via UIA if no selection).
// When allow_ctrl_c is false, only silent read-only UIA selection is queried (no synthetic Ctrl+C).
std::string capture_text(POINT cursor_pt, bool allow_word_at_cursor = true, bool allow_ctrl_c = true);

// Auto-selects and extracts the word (mode="word") or sentence (mode="sentence") under cursor_pt.
// click_elapsed_ms is the time since the user's initiating LBUTTONDOWN.
std::string capture_word_at(POINT cursor_pt, const std::string& mode = "word", uint64_t click_elapsed_ms = 0);

// Pre-initializes UI Automation on a background MTA thread so the first lookup pays zero cold-start cost.
void warm_up();

// Cleanly tears down the persistent UI Automation worker thread and COM resources.
void shutdown();

} // namespace selection
