#include "input_monitor.h"
#include "selection.h"
#include "utf_util.h"
#include <atomic>
#include <cstdio>
#include <mutex>
#include <thread>

#ifdef WINKUP_HAVE_X11
#include <X11/XKBlib.h>
#include <X11/Xlib.h>
#include <X11/Xproto.h>
#include <X11/keysym.h>
#include <X11/extensions/record.h>
#endif

namespace input_monitor {

namespace {

Callbacks g_cb;
std::mutex g_cb_mu;

std::atomic<bool> g_running{false};
std::atomic<bool> g_active{false};
std::atomic<bool> g_snipping{false};
std::atomic<bool> g_suppressed{false};
std::atomic<bool> g_lbutton_down_atomic{false};

// Popup geometry atomics for O(1) lock-free hit-testing inside XRecord callback
std::atomic<bool> g_popup_visible{false};
std::atomic<bool> g_popup_pinned{false};
std::atomic<int>  g_popup_x{0};
std::atomic<int>  g_popup_y{0};
std::atomic<int>  g_popup_w{0};
std::atomic<int>  g_popup_h{0};

// Trigger config atomics
std::atomic<bool> g_trigger_hold{true};
std::atomic<bool> g_trigger_middle{false};
std::atomic<bool> g_trigger_ctrl_click{true};
std::atomic<bool> g_trigger_hotkey{true};
std::atomic<int>  g_hotkey_mode{0}; // 0=alt, 1=shift, 2=ctrl_d
std::atomic<bool> g_ocr_hotkey_enabled{true};
std::atomic<int>  g_ocr_hotkey_mode{0}; // 0=alt_s, 1=ctrl_shift_s, 2=f2
std::atomic<bool> g_ocr_chord_enabled{true};

#ifdef WINKUP_HAVE_X11
std::thread g_thread;
std::mutex g_xrec_mu;
XRecordContext g_rec_ctx = 0;

struct MonitorState {
    Display* sym_dpy = nullptr;
    bool lbutton = false;
    bool rbutton = false;
    bool ctrl_down = false;
    bool alt_down = false;
    bool shift_down = false;
    bool alt_clean = false;
    bool shift_clean = false;
    bool ctrl_click_pending = false;
    ScreenPoint ctrl_click_pt{0, 0};
};

bool point_in_popup(ScreenPoint pt) {
    if (!g_popup_visible.load(std::memory_order_acquire)) return false;
    int px = g_popup_x.load(std::memory_order_relaxed);
    int py = g_popup_y.load(std::memory_order_relaxed);
    int pw = g_popup_w.load(std::memory_order_relaxed);
    int ph = g_popup_h.load(std::memory_order_relaxed);
    return pt.x >= px && pt.x <= (px + pw) && pt.y >= py && pt.y <= (py + ph);
}

void xrecord_callback(XPointer closure, XRecordInterceptData* hook) {
    if (!hook) return;
    if (hook->category != XRecordFromServer || hook->data_len < 32) {
        XRecordFreeData(hook);
        return;
    }
    if (g_suppressed.load(std::memory_order_acquire)) {
        XRecordFreeData(hook);
        return;
    }

    auto* st = reinterpret_cast<MonitorState*>(closure);
    const auto* ev = reinterpret_cast<const xEvent*>(hook->data);
    const int type = ev->u.u.type & 0x7F;
    const unsigned int detail = ev->u.u.detail;
    const ScreenPoint pt{ev->u.keyButtonPointer.rootX, ev->u.keyButtonPointer.rootY};

    if (type == ButtonPress) {
        st->alt_clean = false;
        st->shift_clean = false;

        if (detail == 1) { // Left mouse button
            if (g_snipping.load(std::memory_order_relaxed)) {
                st->lbutton = false;
                st->rbutton = false;
                st->ctrl_click_pending = false;
                g_lbutton_down_atomic.store(false, std::memory_order_relaxed);
                XRecordFreeData(hook);
                return;
            }
            if (g_popup_visible.load(std::memory_order_acquire) &&
                !g_popup_pinned.load(std::memory_order_relaxed) &&
                !point_in_popup(pt)) {
                if (g_cb.on_dismiss_popup) g_cb.on_dismiss_popup();
            }
            st->lbutton = true;
            g_lbutton_down_atomic.store(true, std::memory_order_relaxed);

            if (g_ocr_chord_enabled.load(std::memory_order_relaxed) && st->rbutton) {
                st->lbutton = false;
                st->rbutton = false;
                st->ctrl_click_pending = false;
                g_lbutton_down_atomic.store(false, std::memory_order_relaxed);
                if (g_cb.on_cancel_hold) g_cb.on_cancel_hold();
                if (g_cb.on_ocr_trigger) g_cb.on_ocr_trigger();
                XRecordFreeData(hook);
                return;
            }

            if (g_trigger_ctrl_click.load(std::memory_order_relaxed) &&
                st->ctrl_down && !st->alt_down && !st->shift_down &&
                !point_in_popup(pt)) {
                st->ctrl_click_pending = true;
                st->ctrl_click_pt = pt;
                XRecordFreeData(hook);
                return;
            }
            st->ctrl_click_pending = false;

            if (g_trigger_hold.load(std::memory_order_relaxed) &&
                !st->ctrl_down && !st->alt_down && !point_in_popup(pt)) {
                if (g_cb.on_start_hold) g_cb.on_start_hold(pt);
            }
        } else if (detail == 3) { // Right mouse button
            if (g_snipping.load(std::memory_order_relaxed)) {
                st->lbutton = false;
                st->rbutton = false;
                g_lbutton_down_atomic.store(false, std::memory_order_relaxed);
                XRecordFreeData(hook);
                return;
            }
            st->rbutton = true;
            if (g_ocr_chord_enabled.load(std::memory_order_relaxed) && st->lbutton) {
                st->lbutton = false;
                st->rbutton = false;
                st->ctrl_click_pending = false;
                g_lbutton_down_atomic.store(false, std::memory_order_relaxed);
                if (g_cb.on_cancel_hold) g_cb.on_cancel_hold();
                if (g_cb.on_ocr_trigger) g_cb.on_ocr_trigger();
                XRecordFreeData(hook);
                return;
            }
            if (g_popup_visible.load(std::memory_order_acquire) &&
                !g_popup_pinned.load(std::memory_order_relaxed) &&
                !point_in_popup(pt)) {
                if (g_cb.on_dismiss_popup) g_cb.on_dismiss_popup();
            }
        } else if (detail == 2) { // Middle mouse button
            if (g_trigger_middle.load(std::memory_order_relaxed) && !point_in_popup(pt)) {
                if (g_cb.on_force_trigger) g_cb.on_force_trigger(pt);
            }
        } else if (detail == 4 || detail == 5) { // Scroll wheel up / down
            if (g_popup_visible.load(std::memory_order_acquire) &&
                !g_popup_pinned.load(std::memory_order_relaxed) &&
                !point_in_popup(pt)) {
                if (g_cb.on_dismiss_popup) g_cb.on_dismiss_popup();
            }
        }
    } else if (type == ButtonRelease) {
        if (detail == 1) {
            if (st->lbutton) {
                st->lbutton = false;
                g_lbutton_down_atomic.store(false, std::memory_order_relaxed);
                if (g_cb.on_cancel_hold) g_cb.on_cancel_hold();
            }
            if (st->ctrl_click_pending) {
                st->ctrl_click_pending = false;
                int dx = pt.x - st->ctrl_click_pt.x;
                int dy = pt.y - st->ctrl_click_pt.y;
                if (dx * dx + dy * dy <= 36 && !point_in_popup(pt)) {
                    if (g_cb.on_ctrl_click_trigger) g_cb.on_ctrl_click_trigger(pt);
                }
            }
        } else if (detail == 3) {
            st->rbutton = false;
        }
    } else if (type == KeyPress || type == KeyRelease) {
        const bool is_down = (type == KeyPress);
        KeySym ks = st->sym_dpy ? XkbKeycodeToKeysym(st->sym_dpy, static_cast<KeyCode>(detail), 0, 0) : NoSymbol;

        const bool is_ctrl  = (ks == XK_Control_L || ks == XK_Control_R);
        const bool is_alt   = (ks == XK_Alt_L || ks == XK_Alt_R || ks == XK_Meta_L || ks == XK_Meta_R);
        const bool is_shift = (ks == XK_Shift_L || ks == XK_Shift_R);

        if (is_ctrl)  st->ctrl_down  = is_down;
        if (is_alt)   st->alt_down   = is_down;
        if (is_shift) st->shift_down = is_down;

        if (is_down && ks == XK_Escape && g_popup_visible.load(std::memory_order_acquire)) {
            if (g_cb.on_dismiss_popup) g_cb.on_dismiss_popup();
        }

        // Screenshot OCR hotkeys
        if (is_down && g_ocr_hotkey_enabled.load(std::memory_order_relaxed)) {
            int om = g_ocr_hotkey_mode.load(std::memory_order_relaxed);
            bool hit = (om == 0 && (ks == XK_s || ks == XK_S) && st->alt_down && !st->ctrl_down) ||
                       (om == 1 && (ks == XK_s || ks == XK_S) && st->ctrl_down && st->shift_down) ||
                       (om == 2 && ks == XK_F2);
            if (hit) {
                st->alt_clean = false;
                st->shift_clean = false;
                if (g_cb.on_ocr_trigger) g_cb.on_ocr_trigger();
            }
        }

        // Lookup hotkeys
        if (g_trigger_hotkey.load(std::memory_order_relaxed)) {
            int mode = g_hotkey_mode.load(std::memory_order_relaxed);
            if (mode == 0) { // Alt tap
                if (is_down) {
                    st->alt_clean = is_alt;
                } else if (is_alt && st->alt_clean) {
                    st->alt_clean = false;
                    if (g_cb.on_force_trigger) g_cb.on_force_trigger(pt);
                }
            } else if (mode == 1) { // Shift tap
                if (is_down) {
                    st->shift_clean = is_shift;
                } else if (is_shift && st->shift_clean) {
                    st->shift_clean = false;
                    if (g_cb.on_force_trigger) g_cb.on_force_trigger(pt);
                }
            } else if (mode == 2) { // Ctrl + D
                if (is_down && (ks == XK_d || ks == XK_D) && st->ctrl_down && !st->alt_down) {
                    if (g_cb.on_force_trigger) g_cb.on_force_trigger(pt);
                }
            }
        }
    }

    XRecordFreeData(hook);
}
#endif

} // namespace

bool start(Callbacks cb) {
    {
        std::lock_guard<std::mutex> lk(g_cb_mu);
        g_cb = std::move(cb);
    }

    if (selection::is_wayland()) {
        std::fprintf(stderr,
            "[WinkUp] Wayland session detected: global input hooks are blocked by the Wayland protocol.\n"
            "[WinkUp] Bind desktop shortcuts to 'winkup --lookup' and 'winkup --ocr' for instant lookup.\n");
        g_active.store(false);
        return false;
    }

#ifdef WINKUP_HAVE_X11
    if (!selection::is_x11()) return false;
    if (g_running.exchange(true)) return g_active.load();

    g_thread = std::thread([]() {
        Display* ctrl_dpy = XOpenDisplay(nullptr);
        Display* data_dpy = XOpenDisplay(nullptr);
        if (!ctrl_dpy || !data_dpy) {
            if (ctrl_dpy) XCloseDisplay(ctrl_dpy);
            if (data_dpy) XCloseDisplay(data_dpy);
            g_running.store(false);
            g_active.store(false);
            return;
        }

        int major = 0, minor = 0;
        if (!XRecordQueryVersion(ctrl_dpy, &major, &minor)) {
            std::fprintf(stderr, "[WinkUp] XRecord extension unavailable on this X11 display.\n");
            XCloseDisplay(data_dpy);
            XCloseDisplay(ctrl_dpy);
            g_running.store(false);
            g_active.store(false);
            return;
        }

        XRecordRange* range = XRecordAllocRange();
        if (!range) {
            XCloseDisplay(data_dpy);
            XCloseDisplay(ctrl_dpy);
            g_running.store(false);
            g_active.store(false);
            return;
        }
        range->device_events.first = KeyPress;
        range->device_events.last  = ButtonRelease;

        XRecordClientSpec clients = XRecordAllClients;
        XRecordContext ctx = XRecordCreateContext(ctrl_dpy, 0, &clients, 1, &range, 1);
        XFree(range);
        if (!ctx) {
            XCloseDisplay(data_dpy);
            XCloseDisplay(ctrl_dpy);
            g_running.store(false);
            g_active.store(false);
            return;
        }
        XFlush(ctrl_dpy);

        {
            std::lock_guard<std::mutex> lk(g_xrec_mu);
            g_rec_ctx = ctx;
        }

        MonitorState st;
        st.sym_dpy = ctrl_dpy;
        g_active.store(true);

        // Blocks cleanly until XRecordDisableContext is called by stop()
        XRecordEnableContext(data_dpy, ctx, xrecord_callback, reinterpret_cast<XPointer>(&st));

        g_active.store(false);
        g_lbutton_down_atomic.store(false, std::memory_order_relaxed);
        {
            std::lock_guard<std::mutex> lk(g_xrec_mu);
            g_rec_ctx = 0;
        }
        XRecordFreeContext(ctrl_dpy, ctx);
        XCloseDisplay(data_dpy);
        XCloseDisplay(ctrl_dpy);
        g_running.store(false);
    });
    return true;
#else
    std::fprintf(stderr, "[WinkUp] Built without X11 support; use 'winkup --lookup' / 'winkup --ocr'.\n");
    return false;
#endif
}

void stop() {
#ifdef WINKUP_HAVE_X11
    XRecordContext ctx = 0;
    {
        std::lock_guard<std::mutex> lk(g_xrec_mu);
        ctx = g_rec_ctx;
    }
    if (ctx != 0) {
        if (Display* stop_dpy = XOpenDisplay(nullptr)) {
            XRecordDisableContext(stop_dpy, ctx);
            XSync(stop_dpy, False);
            XCloseDisplay(stop_dpy);
        }
    }
    if (g_thread.joinable()) g_thread.join();
#endif
    g_active.store(false);
    g_running.store(false);
    g_lbutton_down_atomic.store(false, std::memory_order_relaxed);
}

bool is_active() {
    return g_active.load(std::memory_order_acquire);
}

void update_config(const AppConfig& cfg) {
    g_trigger_hold.store(cfg.trigger_hold, std::memory_order_relaxed);
    g_trigger_middle.store(cfg.trigger_middle_click, std::memory_order_relaxed);
    g_trigger_ctrl_click.store(cfg.trigger_ctrl_click, std::memory_order_relaxed);
    g_trigger_hotkey.store(cfg.trigger_hotkey, std::memory_order_relaxed);
    int hm = 0;
    if (cfg.hotkey_mode == "shift") hm = 1;
    else if (cfg.hotkey_mode == "ctrl_d") hm = 2;
    g_hotkey_mode.store(hm, std::memory_order_relaxed);

    g_ocr_hotkey_enabled.store(cfg.ocr_hotkey_enabled, std::memory_order_relaxed);
    int om = 0;
    if (cfg.ocr_hotkey == "ctrl_shift_s") om = 1;
    else if (cfg.ocr_hotkey == "f2") om = 2;
    g_ocr_hotkey_mode.store(om, std::memory_order_relaxed);
    g_ocr_chord_enabled.store(cfg.ocr_chord_enabled, std::memory_order_relaxed);
}

void set_popup_geometry(bool visible, bool pinned, int x, int y, int w, int h) {
    g_popup_x.store(x, std::memory_order_relaxed);
    g_popup_y.store(y, std::memory_order_relaxed);
    g_popup_w.store(w, std::memory_order_relaxed);
    g_popup_h.store(h, std::memory_order_relaxed);
    g_popup_pinned.store(pinned, std::memory_order_relaxed);
    g_popup_visible.store(visible, std::memory_order_release);
}

void set_snipping(bool active) {
    g_snipping.store(active, std::memory_order_release);
}

void set_suppressed(bool suppressed) {
    g_suppressed.store(suppressed, std::memory_order_release);
}

bool is_lbutton_down() {
    return g_lbutton_down_atomic.load(std::memory_order_relaxed);
}

} // namespace input_monitor
