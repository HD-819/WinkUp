#include "hook.h"
#include "ocr.h"
#include <atomic>
#include <cmath>

namespace input_hook {

static HHOOK g_mouse_hook = nullptr;
static HHOOK g_kbd_hook = nullptr;
static HWND g_target_hwnd = nullptr;

// Low-level hooks run on a dedicated, high-priority thread with a minimal message pump.
// Windows calls WH_MOUSE_LL / WH_KEYBOARD_LL back into the installing thread and blocks mouse
// input until the callback returns, so sharing the UI thread (WebView2, window resizing, SQLite)
// would make the system cursor stutter whenever the UI thread is busy.
static HANDLE g_hook_thread = nullptr;
static DWORD  g_hook_tid = 0;
static HANDLE g_hook_ready = nullptr;
static bool   g_hook_ok = false;

static std::atomic<HWND> g_popup_hwnd{nullptr};
static std::atomic<bool> g_popup_visible{false};
static std::atomic<bool> g_popup_pinned{false};

// Config atomics (lock-free read inside hook callbacks)
static std::atomic<bool> g_trigger_hold{true};
static std::atomic<bool> g_trigger_middle{false};
static std::atomic<bool> g_trigger_ctrl_click{true};
static std::atomic<bool> g_trigger_hotkey{true};
static std::atomic<int>  g_hotkey_mode{0}; // 0=alt, 1=shift, 2=ctrl_d
static std::atomic<bool> g_ocr_hotkey_enabled{true};
static std::atomic<int>  g_ocr_hotkey_mode{0}; // 0=alt_s, 1=ctrl_shift_s, 2=f2
static std::atomic<bool> g_ocr_chord_enabled{true};

// Hold tracking state (only accessed on hook thread)
static bool g_lbutton_down = false;
static bool g_rbutton_down = false;
static bool g_ctrl_click_pending = false;
static POINT g_ctrl_click_pt{0, 0};
static std::atomic<uint64_t> g_ctrl_click_down_tick{0};
static std::atomic<uint64_t> g_last_event_tick{0};

// Tap-key tracking for single Alt / Shift tap
static bool g_alt_clean = false;
static bool g_shift_clean = false;

static bool is_popup_showing() {
    HWND ph = g_popup_hwnd.load();
    return ph != nullptr && IsWindowVisible(ph) != FALSE;
}

static bool point_in_popup(POINT pt) {
    HWND ph = g_popup_hwnd.load();
    if (!ph || !IsWindowVisible(ph)) return false;
    RECT rc{};
    if (!GetWindowRect(ph, &rc)) return false;
    return PtInRect(&rc, pt) != FALSE;
}

static LRESULT CALLBACK mouse_proc(int nCode, WPARAM wParam, LPARAM lParam) {
    if (nCode == HC_ACTION && lParam) {
        g_last_event_tick.store(GetTickCount64(), std::memory_order_relaxed);
        const auto* ms = reinterpret_cast<const MSLLHOOKSTRUCT*>(lParam);
        // Ignore injected mouse events
        if ((ms->flags & LLMHF_INJECTED) == 0) {
            POINT pt = ms->pt;

            switch (wParam) {
                case WM_LBUTTONDOWN: {
                    if (ocr::is_snipping()) {
                        g_lbutton_down = false;
                        g_rbutton_down = false;
                        g_ctrl_click_pending = false;
                        break;
                    }
                    if (is_popup_showing() && !g_popup_pinned.load() && !point_in_popup(pt)) {
                        PostMessageW(g_target_hwnd, WM_APP_DISMISS_POPUP, 0, 0);
                    }
                    g_lbutton_down = true;
                    // Left + Right mouse buttons simultaneously trigger screenshot OCR
                    if (g_ocr_chord_enabled.load() && g_rbutton_down) {
                        g_lbutton_down = false;
                        g_rbutton_down = false;
                        g_ctrl_click_pending = false;
                        PostMessageW(g_target_hwnd, WM_APP_CANCEL_HOLD, 0, 0);
                        PostMessageW(g_target_hwnd, WM_APP_OCR_TRIGGER, 0, 0);
                        return 1;
                    }
                    // Ctrl + Left click: auto-select and translate the word under cursor on release
                    bool ctrl_down = (GetAsyncKeyState(VK_CONTROL) & 0x8000) != 0;
                    bool alt_down = (GetAsyncKeyState(VK_MENU) & 0x8000) != 0;
                    bool shift_down = (GetAsyncKeyState(VK_SHIFT) & 0x8000) != 0;
                    if (g_trigger_ctrl_click.load() && ctrl_down && !alt_down && !shift_down && !point_in_popup(pt)) {
                        g_ctrl_click_pending = true;
                        g_ctrl_click_pt = pt;
                        g_ctrl_click_down_tick.store(GetTickCount64(), std::memory_order_relaxed);
                        break;
                    }
                    g_ctrl_click_pending = false;
                    // Skip hold-lookup when modifier keys are held (e.g. Alt+drag or Ctrl+drag in editors)
                    if (g_trigger_hold.load() && !ctrl_down && !alt_down && !point_in_popup(pt)) {
                        PostMessageW(g_target_hwnd, WM_APP_START_HOLD,
                                     static_cast<WPARAM>(pt.x), static_cast<LPARAM>(pt.y));
                    }
                    break;
                }
                case WM_RBUTTONDOWN: {
                    if (ocr::is_snipping()) {
                        g_lbutton_down = false;
                        g_rbutton_down = false;
                        break;
                    }
                    g_rbutton_down = true;
                    if (g_ocr_chord_enabled.load() && g_lbutton_down) {
                        g_lbutton_down = false;
                        g_rbutton_down = false;
                        g_ctrl_click_pending = false;
                        PostMessageW(g_target_hwnd, WM_APP_CANCEL_HOLD, 0, 0);
                        PostMessageW(g_target_hwnd, WM_APP_OCR_TRIGGER, 0, 0);
                        return 1; // swallow stray context menu on chord trigger
                    }
                    if (is_popup_showing() && !g_popup_pinned.load() && !point_in_popup(pt)) {
                        PostMessageW(g_target_hwnd, WM_APP_DISMISS_POPUP, 0, 0);
                    }
                    break;
                }
                case WM_RBUTTONUP: {
                    g_rbutton_down = false;
                    break;
                }
                case WM_MOUSEMOVE: {
                    // Intentionally empty: mouse-move events fire at very high rates (up to 1000 Hz),
                    // so the hook does nothing here and the hold timer tracks dragging on its own.
                    break;
                }
                case WM_LBUTTONUP: {
                    if (g_lbutton_down) {
                        g_lbutton_down = false;
                        PostMessageW(g_target_hwnd, WM_APP_CANCEL_HOLD, 0, 0);
                    }
                    if (g_ctrl_click_pending) {
                        g_ctrl_click_pending = false;
                        int dx = pt.x - g_ctrl_click_pt.x;
                        int dy = pt.y - g_ctrl_click_pt.y;
                        if (dx * dx + dy * dy <= 36 && !point_in_popup(pt)) {
                            PostMessageW(g_target_hwnd, WM_APP_CTRL_CLICK_TRIGGER,
                                         static_cast<WPARAM>(pt.x), static_cast<LPARAM>(pt.y));
                        }
                    }
                    break;
                }
                case WM_MBUTTONDOWN: {
                    if (g_trigger_middle.load() && !point_in_popup(pt)) {
                        PostMessageW(g_target_hwnd, WM_APP_FORCE_TRIGGER,
                                     static_cast<WPARAM>(pt.x), static_cast<LPARAM>(pt.y));
                    }
                    break;
                }
                case WM_MOUSEWHEEL: {
                    if (is_popup_showing() && !g_popup_pinned.load() && !point_in_popup(pt)) {
                        PostMessageW(g_target_hwnd, WM_APP_DISMISS_POPUP, 0, 0);
                    }
                    break;
                }
                default:
                    break;
            }
        }
    }
    return CallNextHookEx(g_mouse_hook, nCode, wParam, lParam);
}

static LRESULT CALLBACK kbd_proc(int nCode, WPARAM wParam, LPARAM lParam) {
    if (nCode == HC_ACTION && lParam) {
        g_last_event_tick.store(GetTickCount64(), std::memory_order_relaxed);
        const auto* ks = reinterpret_cast<const KBDLLHOOKSTRUCT*>(lParam);
        if ((ks->flags & LLKHF_INJECTED) == 0) {
            DWORD vk = ks->vkCode;
            bool is_down = (wParam == WM_KEYDOWN || wParam == WM_SYSKEYDOWN);
            bool is_up   = (wParam == WM_KEYUP   || wParam == WM_SYSKEYUP);

            if (is_down && vk == VK_ESCAPE && is_popup_showing()) {
                PostMessageW(g_target_hwnd, WM_APP_DISMISS_POPUP, 0, 0);
            }

            if (is_down && g_ocr_hotkey_enabled.load()) {
                int om = g_ocr_hotkey_mode.load();
                bool alt_down   = (GetAsyncKeyState(VK_MENU) & 0x8000) != 0;
                bool ctrl_down  = (GetAsyncKeyState(VK_CONTROL) & 0x8000) != 0;
                bool shift_down = (GetAsyncKeyState(VK_SHIFT) & 0x8000) != 0;
                if ((om == 0 && vk == 'S' && alt_down && !ctrl_down) ||
                    (om == 1 && vk == 'S' && ctrl_down && shift_down) ||
                    (om == 2 && vk == VK_F2)) {
                    g_alt_clean = false;
                    g_shift_clean = false;
                    PostMessageW(g_target_hwnd, WM_APP_OCR_TRIGGER, 0, 0);
                }
            }

            if (g_trigger_hotkey.load()) {
                int mode = g_hotkey_mode.load();
                if (mode == 0) { // Alt tap
                    if (is_down) {
                        if (vk == VK_LMENU || vk == VK_RMENU || vk == VK_MENU) {
                            g_alt_clean = true;
                        } else {
                            g_alt_clean = false;
                        }
                    } else if (is_up && (vk == VK_LMENU || vk == VK_RMENU || vk == VK_MENU)) {
                        if (g_alt_clean) {
                            g_alt_clean = false;
                            POINT pt{};
                            GetCursorPos(&pt);
                            PostMessageW(g_target_hwnd, WM_APP_FORCE_TRIGGER,
                                         static_cast<WPARAM>(pt.x), static_cast<LPARAM>(pt.y));
                        }
                    }
                } else if (mode == 1) { // Shift tap
                    if (is_down) {
                        if (vk == VK_LSHIFT || vk == VK_RSHIFT || vk == VK_SHIFT) {
                            g_shift_clean = true;
                        } else {
                            g_shift_clean = false;
                        }
                    } else if (is_up && (vk == VK_LSHIFT || vk == VK_RSHIFT || vk == VK_SHIFT)) {
                        if (g_shift_clean) {
                            g_shift_clean = false;
                            POINT pt{};
                            GetCursorPos(&pt);
                            PostMessageW(g_target_hwnd, WM_APP_FORCE_TRIGGER,
                                         static_cast<WPARAM>(pt.x), static_cast<LPARAM>(pt.y));
                        }
                    }
                } else if (mode == 2) { // Ctrl + D
                    if (is_down && vk == 'D' && (GetAsyncKeyState(VK_CONTROL) & 0x8000)) {
                        POINT pt{};
                        GetCursorPos(&pt);
                        PostMessageW(g_target_hwnd, WM_APP_FORCE_TRIGGER,
                                     static_cast<WPARAM>(pt.x), static_cast<LPARAM>(pt.y));
                    }
                }
            }
        }
    }
    return CallNextHookEx(g_kbd_hook, nCode, wParam, lParam);
}

static DWORD WINAPI hook_thread_proc(LPVOID) {
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);

    // Make sure the thread has a message queue before hooks are installed.
    MSG msg{};
    PeekMessageW(&msg, nullptr, WM_USER, WM_USER, PM_NOREMOVE);

    HINSTANCE hInst = GetModuleHandleW(nullptr);
    g_mouse_hook = SetWindowsHookExW(WH_MOUSE_LL, mouse_proc, hInst, 0);
    g_kbd_hook   = SetWindowsHookExW(WH_KEYBOARD_LL, kbd_proc, hInst, 0);
    g_hook_ok = (g_mouse_hook != nullptr && g_kbd_hook != nullptr);

    if (g_hook_ready) SetEvent(g_hook_ready);
    if (!g_hook_ok) return 0;

    // Minimal pump: all real work is handed off to the coordinator window via PostMessageW.
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }

    if (g_mouse_hook) { UnhookWindowsHookEx(g_mouse_hook); g_mouse_hook = nullptr; }
    if (g_kbd_hook)   { UnhookWindowsHookEx(g_kbd_hook);   g_kbd_hook = nullptr; }
    return 0;
}

bool install(HWND target_hwnd) {
    if (g_hook_thread) return g_hook_ok;
    g_target_hwnd = target_hwnd;
    g_hook_ok = false;
    g_hook_ready = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    g_hook_thread = CreateThread(nullptr, 0, hook_thread_proc, nullptr, 0, &g_hook_tid);
    if (!g_hook_thread) {
        if (g_hook_ready) { CloseHandle(g_hook_ready); g_hook_ready = nullptr; }
        return false;
    }
    if (g_hook_ready) {
        WaitForSingleObject(g_hook_ready, 3000);
        CloseHandle(g_hook_ready);
        g_hook_ready = nullptr;
    }
    return g_hook_ok;
}

void uninstall() {
    if (g_hook_thread) {
        if (g_hook_tid) PostThreadMessageW(g_hook_tid, WM_QUIT, 0, 0);
        WaitForSingleObject(g_hook_thread, 2000);
        CloseHandle(g_hook_thread);
        g_hook_thread = nullptr;
        g_hook_tid = 0;
    }
    g_mouse_hook = nullptr;
    g_kbd_hook = nullptr;
}

void reinstall() {
    HWND target = g_target_hwnd;
    if (!target) return;
    uninstall();
    g_lbutton_down = false;
    g_rbutton_down = false;
    g_ctrl_click_pending = false;
    g_last_event_tick.store(GetTickCount64(), std::memory_order_relaxed);
    install(target);
}

uint64_t last_event_tick() {
    return g_last_event_tick.load(std::memory_order_relaxed);
}

uint64_t last_ctrl_click_down_tick() {
    return g_ctrl_click_down_tick.load(std::memory_order_relaxed);
}

void update_config(const AppConfig& cfg) {
    g_trigger_hold.store(cfg.trigger_hold);
    g_trigger_middle.store(cfg.trigger_middle_click);
    g_trigger_ctrl_click.store(cfg.trigger_ctrl_click);
    g_trigger_hotkey.store(cfg.trigger_hotkey);
    int m = 0;
    if (cfg.hotkey_mode == "shift") m = 1;
    else if (cfg.hotkey_mode == "ctrl_d") m = 2;
    g_hotkey_mode.store(m);

    g_ocr_hotkey_enabled.store(cfg.ocr_hotkey_enabled);
    g_ocr_chord_enabled.store(cfg.ocr_chord_enabled);
    int om = 0;
    if (cfg.ocr_hotkey == "ctrl_shift_s") om = 1;
    else if (cfg.ocr_hotkey == "f2") om = 2;
    g_ocr_hotkey_mode.store(om);
}

void set_popup_state(HWND popup_hwnd, bool visible, bool pinned) {
    g_popup_hwnd.store(popup_hwnd);
    g_popup_visible.store(visible);
    g_popup_pinned.store(pinned);
}

} // namespace input_hook
