#pragma once
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <cstdint>
#include "types.h"

constexpr UINT WM_APP_FORCE_TRIGGER       = WM_APP + 101;
constexpr UINT WM_APP_DISMISS_POPUP       = WM_APP + 102;
constexpr UINT WM_APP_START_HOLD          = WM_APP + 103;
constexpr UINT WM_APP_CANCEL_HOLD         = WM_APP + 104;
constexpr UINT WM_APP_OCR_TRIGGER         = WM_APP + 105;
constexpr UINT WM_APP_CTRL_CLICK_TRIGGER  = WM_APP + 106;
constexpr UINT WM_APP_HOLD_RELEASE_LOOKUP = WM_APP + 107;

namespace input_hook {

bool install(HWND target_hwnd);
void uninstall();
void reinstall();
uint64_t last_event_tick();
uint64_t last_ctrl_click_down_tick();
void update_config(const AppConfig& cfg);
void set_popup_state(HWND popup_hwnd, bool visible, bool pinned);
void set_pending_release_capture(bool pending);
bool consume_pending_release_capture();

} // namespace input_hook
