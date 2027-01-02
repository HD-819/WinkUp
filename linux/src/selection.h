#pragma once
#include "types.h"
#include <string>
#include <vector>

namespace selection {

enum class DisplayServer {
    X11,
    Wayland,
    Unknown
};

// Must be called once on the GTK main thread during startup
void init();

DisplayServer detect_display_server();
const char* display_server_name();
bool is_wayland();
bool is_x11();

// Current pointer screen coordinates (X11 XQueryPointer / GDK fallback)
ScreenPoint get_cursor_pos();

// Active foreground process name via _NET_ACTIVE_WINDOW + _NET_WM_PID + /proc/<pid>/comm (X11)
std::string get_foreground_process_name();
bool is_terminal_process(const std::string& proc_name);
bool is_foreground_blacklisted(const std::vector<std::string>& blacklist);

// Reads currently selected text:
// - X11: PRIMARY selection first (zero clipboard pollution); if empty and allow_clipboard_fallback
//   is true, backs up CLIPBOARD, injects Ctrl+C (or Ctrl+Shift+C in terminals) via XTest,
//   polls up to 280ms, and restores CLIPBOARD.
// - Wayland: wl-paste --primary -> wl-paste -> GTK clipboard fallback.
std::string capture_text(bool allow_clipboard_fallback = true, bool prefer_clipboard_copy = false);

// Ctrl + Click auto-selection at (pt.x, pt.y):
// - X11: releases Ctrl, sends clean double-click ("word") or triple-click ("sentence") via XTest,
//   reads PRIMARY (or Ctrl+C fallback).
// - Wayland: reads PRIMARY / CLIPBOARD.
std::string capture_word_at(ScreenPoint pt, const std::string& mode = "word");

// Copies UTF-8 text to system CLIPBOARD
void set_clipboard_text(const std::string& text);

// Safe subprocess stdout capture (fork + execvp + poll, no shell invocation)
bool run_command_capture(const std::vector<std::string>& argv, std::string& stdout_out, int timeout_ms = 1000);

} // namespace selection
