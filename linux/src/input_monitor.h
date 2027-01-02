#pragma once
#include "types.h"
#include <functional>

namespace input_monitor {

struct Callbacks {
    std::function<void(ScreenPoint)> on_start_hold;
    std::function<void()> on_cancel_hold;
    std::function<void(ScreenPoint)> on_force_trigger;
    std::function<void(ScreenPoint)> on_ctrl_click_trigger;
    std::function<void()> on_ocr_trigger;
    std::function<void()> on_dismiss_popup;
};

// Starts X11 XRecord background monitor (no-op returning false cleanly on Wayland)
bool start(Callbacks cb);
void stop();
bool is_active();

// Lock-free config and state sync from GTK main thread
void update_config(const AppConfig& cfg);
void set_popup_geometry(bool visible, bool pinned, int x, int y, int w, int h);
void set_snipping(bool active);
void set_suppressed(bool suppressed);
bool is_lbutton_down();

} // namespace input_monitor
