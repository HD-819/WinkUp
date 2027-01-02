#include "hook.h"
#include "ocr.h"
#include <atomic>

#ifndef WM_MOUSEHWHEEL
#define WM_MOUSEHWHEEL 0x020E
#endif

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
static std::atomic<bool> g_hook_ok{false};

static std::atomic<HWND> g_popup_hwnd{nullptr};
static std::atomic<bool> g_popup_visible{false};
static std::atomic<bool> g_popup_pinned{false};
static std::atomic<bool> g_pending_release_capture{false};

// Config atomics (lock-free read inside hook callbacks)
static std::atomic<bool> g_trigger_hold{true};
static std::atomic<bool> g_trigger_middle{false};
static std::atomic<bool> g_trigger_ctrl_click{true};
static std::atomic<bool> g_trigger_hotkey{true};
static std::atomic<int>  g_hotkey_mode{0}; // 0=alt, 1=shift, 2=ctrl_d
static std::atomic<bool> g_ocr_hotkey_enabled{true};
static std::atomic<int>  g_ocr_hotkey_mode{0}; // 0=alt_s, 1=ctrl_shift_s, 2=f2
static std::atomic<bool> g_ocr_chord_enabled{true};

// Input tracking state (only accessed on hook thread, reset after join in reinstall)
static bool g_lbutton_down = false;
static bool g_rbutton_down = false;
static bool g_swallow_next_lbutton_up = false;
static bool g_swallow_next_rbutton_up = false;
static bool g_ctrl_click_pending = false;
static POINT g_ctrl_click_pt{0, 0};
static std::atomic<uint64_t> g_ctrl_click_down_tick{0};
static std::atomic<uint64_t> g_last_event_tick{0};

// Tap-key & repeat-guard tracking (only accessed on hook thread)
static bool g_alt_clean = false;
static bool g_shift_clean = false;
static bool g_alt_is_down = false;
static bool g_shift_is_down = false;
static bool g_ctrl_d_down = false;
static bool g_ocr_key_down = false;

static bool is_popup_showing() {
    HWND ph = g_popup_hwnd.load(std::memory_order_acquire);
    return ph != nullptr && IsWindowVisible(ph) != FALSE;
}

static bool point_in_popup(POINT pt) {
    HWND ph = g_popup_hwnd.load(std::memory_order_acquire);
    if (!ph || !IsWindowVisible(ph)) return false;
    RECT rc{};
    if (!GetWindowRect(ph, &rc)) return false;
    return PtInRect(&rc, pt) != FALSE;
}

static void inject_menu_mask_f24() {
    INPUT mask[2] = {};
    WORD scan = static_cast<WORD>(MapVirtualKeyW(VK_F24, MAPVK_VK_TO_VSC));
    mask[0].type = INPUT_KEYBOARD;
    mask[0].ki.wVk = VK_F24;
    mask[0].ki.wScan = scan;
    mask[0].ki.dwFlags = 0;

    mask[1].type = INPUT_KEYBOARD;
    mask[1].ki.wVk = VK_F24;
    mask[1].ki.wScan = scan;
    mask[1].ki.dwFlags = KEYEVENTF_KEYUP;

    SendInput(2, mask, sizeof(INPUT));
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
                    // Prevent Shift+Click / Alt+Drag from firing a stray tap-key lookup
                    g_alt_clean = false;
                    g_shift_clean = false;
                    g_swallow_next_lbutton_up = false;
                    g_pending_release_capture.store(false, std::memory_order_relaxed);

                    if (ocr::is_snipping()) {
                        g_lbutton_down = false;
                        g_rbutton_down = false;
                        g_ctrl_click_pending = false;
                        break;
                    }
                    if (is_popup_showing() && !g_popup_pinned.load(std::memory_order_relaxed) && !point_in_popup(pt)) {
                        PostMessageW(g_target_hwnd, WM_APP_DISMISS_POPUP, 0, 0);
                    }
                    // Guard against stuck button state across UAC / lock screen
                    if (g_rbutton_down && (GetAsyncKeyState(VK_RBUTTON) & 0x8000) == 0) {
                        g_rbutton_down = false;
                    }
                    // Left + Right mouse buttons simultaneously trigger screenshot OCR
                    if (g_ocr_chord_enabled.load(std::memory_order_relaxed) &&
                        g_rbutton_down &&
                        (GetAsyncKeyState(VK_RBUTTON) & 0x8000) != 0) {
                        g_lbutton_down = false;
                        g_rbutton_down = false;
                        g_ctrl_click_pending = false;
                        g_swallow_next_lbutton_up = true;
                        g_swallow_next_rbutton_up = true;
                        g_pending_release_capture.store(false, std::memory_order_relaxed);
                        PostMessageW(g_target_hwnd, WM_APP_CANCEL_HOLD, 0, 0);
                        PostMessageW(g_target_hwnd, WM_APP_OCR_TRIGGER, 0, 0);
                        return 1;
                    }
                    g_lbutton_down = true;
                    // Ctrl + Left click: auto-select and translate the word under cursor on release
                    bool ctrl_down  = (GetAsyncKeyState(VK_CONTROL) & 0x8000) != 0;
                    bool alt_down   = (GetAsyncKeyState(VK_MENU) & 0x8000) != 0;
                    bool shift_down = (GetAsyncKeyState(VK_SHIFT) & 0x8000) != 0;
                    if (g_trigger_ctrl_click.load(std::memory_order_relaxed) &&
                        ctrl_down && !alt_down && !shift_down && !point_in_popup(pt)) {
                        g_ctrl_click_pending = true;
                        g_ctrl_click_pt = pt;
                        g_ctrl_click_down_tick.store(GetTickCount64(), std::memory_order_relaxed);
                        break;
                    }
                    g_ctrl_click_pending = false;
                    // Skip hold-lookup when modifier keys are held (e.g. Alt+drag or Ctrl+drag in editors)
                    if (g_trigger_hold.load(std::memory_order_relaxed) &&
                        !ctrl_down && !alt_down && !point_in_popup(pt)) {
                        PostMessageW(g_target_hwnd, WM_APP_START_HOLD,
                                     static_cast<WPARAM>(pt.x), static_cast<LPARAM>(pt.y));
                    }
                    break;
                }
                case WM_RBUTTONDOWN: {
                    g_alt_clean = false;
                    g_shift_clean = false;
                    g_swallow_next_rbutton_up = false;

                    if (ocr::is_snipping()) {
                        g_lbutton_down = false;
                        g_rbutton_down = false;
                        g_ctrl_click_pending = false;
                        g_pending_release_capture.store(false, std::memory_order_relaxed);
                        break;
                    }
                    // Guard against stuck button state across UAC / lock screen
                    if (g_lbutton_down && (GetAsyncKeyState(VK_LBUTTON) & 0x8000) == 0) {
                        g_lbutton_down = false;
                    }
                    if (g_ocr_chord_enabled.load(std::memory_order_relaxed) &&
                        g_lbutton_down &&
                        (GetAsyncKeyState(VK_LBUTTON) & 0x8000) != 0) {
                        g_lbutton_down = false;
                        g_rbutton_down = false;
                        g_ctrl_click_pending = false;
                        g_swallow_next_rbutton_up = true;
                        g_pending_release_capture.store(false, std::memory_order_relaxed);
                        PostMessageW(g_target_hwnd, WM_APP_CANCEL_HOLD, 0, 0);
                        PostMessageW(g_target_hwnd, WM_APP_OCR_TRIGGER, 0, 0);
                        return 1; // swallow chord press & matching UP prevents stray context menu
                    }
                    g_rbutton_down = true;
                    if (is_popup_showing() && !g_popup_pinned.load(std::memory_order_relaxed) && !point_in_popup(pt)) {
                        PostMessageW(g_target_hwnd, WM_APP_DISMISS_POPUP, 0, 0);
                    }
                    break;
                }
                case WM_RBUTTONUP: {
                    g_rbutton_down = false;
                    if (g_swallow_next_rbutton_up) {
                        g_swallow_next_rbutton_up = false;
                        return 1;
                    }
                    break;
                }
                case WM_MOUSEMOVE: {
                    // Intentionally empty: mouse-move events fire at very high rates (up to 1000 Hz),
                    // so the hook does nothing here and the hold timer tracks dragging on its own.
                    break;
                }
                case WM_LBUTTONUP: {
                    if (g_swallow_next_lbutton_up) {
                        g_swallow_next_lbutton_up = false;
                        g_lbutton_down = false;
                        g_ctrl_click_pending = false;
                        g_pending_release_capture.store(false, std::memory_order_relaxed);
                        return 1;
                    }
                    if (g_lbutton_down) {
                        g_lbutton_down = false;
                        PostMessageW(g_target_hwnd, WM_APP_CANCEL_HOLD, 0, 0);
                    }
                    // Deferred release capture for OneNote / Word / Office / PDF where selection
                    // commits or copies cleanly only after LBUTTON is released.
                    if (g_pending_release_capture.exchange(false, std::memory_order_acq_rel)) {
                        if (!point_in_popup(pt)) {
                            PostMessageW(g_target_hwnd, WM_APP_HOLD_RELEASE_LOOKUP,
                                         static_cast<WPARAM>(pt.x), static_cast<LPARAM>(pt.y));
                        }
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
                    g_alt_clean = false;
                    g_shift_clean = false;
                    if (g_trigger_middle.load(std::memory_order_relaxed) && !point_in_popup(pt)) {
                        PostMessageW(g_target_hwnd, WM_APP_FORCE_TRIGGER,
                                     static_cast<WPARAM>(pt.x), static_cast<LPARAM>(pt.y));
                    }
                    break;
                }
                case WM_MOUSEWHEEL: {
                    g_alt_clean = false;
                    g_shift_clean = false;
                    if (is_popup_showing() && !g_popup_pinned.load(std::memory_order_relaxed) && !point_in_popup(pt)) {
                        PostMessageW(g_target_hwnd, WM_APP_DISMISS_POPUP, 0, 0);
                    }
                    break;
                }
                case WM_MOUSEHWHEEL:
                case WM_XBUTTONDOWN: {
                    g_alt_clean = false;
                    g_shift_clean = false;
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

            if (is_up) {
                if (vk == 'D') g_ctrl_d_down = false;
                if (vk == 'S' || vk == VK_F2) g_ocr_key_down = false;
            }

            if (is_down && vk == VK_ESCAPE && is_popup_showing()) {
                PostMessageW(g_target_hwnd, WM_APP_DISMISS_POPUP, 0, 0);
            }

            if (is_down && g_ocr_hotkey_enabled.load(std::memory_order_relaxed)) {
                int om = g_ocr_hotkey_mode.load(std::memory_order_relaxed);
                bool alt_down   = (GetAsyncKeyState(VK_MENU) & 0x8000) != 0;
                bool ctrl_down  = (GetAsyncKeyState(VK_CONTROL) & 0x8000) != 0;
                bool shift_down = (GetAsyncKeyState(VK_SHIFT) & 0x8000) != 0;
                bool matched = (om == 0 && vk == 'S' && alt_down && !ctrl_down && !shift_down) ||
                               (om == 1 && vk == 'S' && ctrl_down && shift_down && !alt_down) ||
                               (om == 2 && vk == VK_F2 && !ctrl_down && !alt_down && !shift_down);
                if (matched) {
                    g_alt_clean = false;
                    g_shift_clean = false;
                    if (!g_ocr_key_down) {
                        g_ocr_key_down = true;
                        if (om == 0 && alt_down) {
                            // Cancel menu-bar activation when Alt is later released after swallowed Alt+S
                            inject_menu_mask_f24();
                        }
                        PostMessageW(g_target_hwnd, WM_APP_OCR_TRIGGER, 0, 0);
                    }
                    return 1; // Swallow triggering OCR hotkey so underlying app doesn't act on it
                }
            }

            if (g_trigger_hotkey.load(std::memory_order_relaxed)) {
                int mode = g_hotkey_mode.load(std::memory_order_relaxed);
                if (mode == 0) { // Alt tap
                    if (is_down) {
                        if (vk == VK_LMENU || vk == VK_RMENU || vk == VK_MENU) {
                            if (!g_alt_is_down) {
                                bool ctrl_down  = (GetAsyncKeyState(VK_CONTROL) & 0x8000) != 0;
                                bool shift_down = (GetAsyncKeyState(VK_SHIFT) & 0x8000) != 0;
                                bool win_down   = ((GetAsyncKeyState(VK_LWIN) | GetAsyncKeyState(VK_RWIN)) & 0x8000) != 0;
                                g_alt_clean = (!ctrl_down && !shift_down && !win_down);
                            }
                            g_alt_is_down = true;
                        } else {
                            g_alt_clean = false;
                        }
                    } else if (is_up && (vk == VK_LMENU || vk == VK_RMENU || vk == VK_MENU)) {
                        g_alt_is_down = false;
                        if (g_alt_clean) {
                            g_alt_clean = false;
                            // Cancel Windows / Office / OneNote Ribbon SC_KEYMENU focus hijack:
                            // inject VK_F24 down+up while Alt is still logically down, followed by
                            // Alt up in one atomic batch, and swallow the raw physical Alt up.
                            INPUT mask[3] = {};
                            WORD f24_scan = static_cast<WORD>(MapVirtualKeyW(VK_F24, MAPVK_VK_TO_VSC));
                            mask[0].type = INPUT_KEYBOARD;
                            mask[0].ki.wVk = VK_F24;
                            mask[0].ki.wScan = f24_scan;
                            mask[0].ki.dwFlags = 0;

                            mask[1].type = INPUT_KEYBOARD;
                            mask[1].ki.wVk = VK_F24;
                            mask[1].ki.wScan = f24_scan;
                            mask[1].ki.dwFlags = KEYEVENTF_KEYUP;

                            mask[2].type = INPUT_KEYBOARD;
                            mask[2].ki.wVk = static_cast<WORD>(vk);
                            mask[2].ki.wScan = static_cast<WORD>(ks->scanCode);
                            mask[2].ki.dwFlags = KEYEVENTF_KEYUP |
                                ((ks->flags & LLKHF_EXTENDED) ? KEYEVENTF_EXTENDEDKEY : 0);

                            UINT sent = SendInput(3, mask, sizeof(INPUT));

                            POINT pt{};
                            GetCursorPos(&pt);
                            PostMessageW(g_target_hwnd, WM_APP_FORCE_TRIGGER,
                                         static_cast<WPARAM>(pt.x), static_cast<LPARAM>(pt.y));

                            if (sent == 3) {
                                return 1;
                            }
                        }
                    }
                } else if (mode == 1) { // Shift tap
                    if (is_down) {
                        if (vk == VK_LSHIFT || vk == VK_RSHIFT || vk == VK_SHIFT) {
                            if (!g_shift_is_down) {
                                bool ctrl_down = (GetAsyncKeyState(VK_CONTROL) & 0x8000) != 0;
                                bool alt_down  = (GetAsyncKeyState(VK_MENU) & 0x8000) != 0;
                                bool win_down  = ((GetAsyncKeyState(VK_LWIN) | GetAsyncKeyState(VK_RWIN)) & 0x8000) != 0;
                                g_shift_clean = (!ctrl_down && !alt_down && !win_down);
                            }
                            g_shift_is_down = true;
                        } else {
                            g_shift_clean = false;
                        }
                    } else if (is_up && (vk == VK_LSHIFT || vk == VK_RSHIFT || vk == VK_SHIFT)) {
                        g_shift_is_down = false;
                        if (g_shift_clean) {
                            g_shift_clean = false;
                            POINT pt{};
                            GetCursorPos(&pt);
                            PostMessageW(g_target_hwnd, WM_APP_FORCE_TRIGGER,
                                         static_cast<WPARAM>(pt.x), static_cast<LPARAM>(pt.y));
                        }
                    }
                } else if (mode == 2) { // Ctrl + D
                    if (is_down && vk == 'D') {
                        bool ctrl_down  = (GetAsyncKeyState(VK_CONTROL) & 0x8000) != 0;
                        bool alt_down   = (GetAsyncKeyState(VK_MENU) & 0x8000) != 0;
                        bool shift_down = (GetAsyncKeyState(VK_SHIFT) & 0x8000) != 0;
                        if (ctrl_down && !alt_down && !shift_down) {
                            g_alt_clean = false;
                            g_shift_clean = false;
                            if (!g_ctrl_d_down) {
                                g_ctrl_d_down = true;
                                POINT pt{};
                                GetCursorPos(&pt);
                                PostMessageW(g_target_hwnd, WM_APP_FORCE_TRIGGER,
                                             static_cast<WPARAM>(pt.x), static_cast<LPARAM>(pt.y));
                            }
                            return 1; // Swallow Ctrl+D so browsers/OneNote/Word don't bookmark/duplicate/open Font
                        }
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
    bool ok = (g_mouse_hook != nullptr && g_kbd_hook != nullptr);
    g_hook_ok.store(ok, std::memory_order_release);

    if (!ok) {
        if (g_mouse_hook) { UnhookWindowsHookEx(g_mouse_hook); g_mouse_hook = nullptr; }
        if (g_kbd_hook)   { UnhookWindowsHookEx(g_kbd_hook);   g_kbd_hook = nullptr; }
        if (g_hook_ready) SetEvent(g_hook_ready);
        return 0;
    }

    if (g_hook_ready) SetEvent(g_hook_ready);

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
    if (!target_hwnd) return false;
    if (g_hook_thread) return g_hook_ok.load(std::memory_order_acquire);
    g_target_hwnd = target_hwnd;
    g_hook_ok.store(false, std::memory_order_release);
    g_hook_ready = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!g_hook_ready) return false;

    g_hook_thread = CreateThread(nullptr, 0, hook_thread_proc, nullptr, 0, &g_hook_tid);
    if (!g_hook_thread) {
        CloseHandle(g_hook_ready);
        g_hook_ready = nullptr;
        g_hook_tid = 0;
        return false;
    }

    DWORD wait_res = WaitForSingleObject(g_hook_ready, 3000);
    bool ok = (wait_res == WAIT_OBJECT_0) && g_hook_ok.load(std::memory_order_acquire);
    if (!ok) {
        if (g_hook_tid) PostThreadMessageW(g_hook_tid, WM_QUIT, 0, 0);
        WaitForSingleObject(g_hook_thread, 2000);
        CloseHandle(g_hook_thread);
        g_hook_thread = nullptr;
        g_hook_tid = 0;
        g_mouse_hook = nullptr;
        g_kbd_hook = nullptr;
        g_hook_ok.store(false, std::memory_order_release);
    }
    CloseHandle(g_hook_ready);
    g_hook_ready = nullptr;
    return ok;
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
    g_hook_ok.store(false, std::memory_order_release);
}

void reinstall() {
    HWND target = g_target_hwnd;
    if (!target) return;
    uninstall();
    g_lbutton_down = false;
    g_rbutton_down = false;
    g_swallow_next_lbutton_up = false;
    g_swallow_next_rbutton_up = false;
    g_ctrl_click_pending = false;
    g_alt_clean = false;
    g_shift_clean = false;
    g_alt_is_down = false;
    g_shift_is_down = false;
    g_ctrl_d_down = false;
    g_ocr_key_down = false;
    g_pending_release_capture.store(false, std::memory_order_relaxed);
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
    g_trigger_hold.store(cfg.trigger_hold, std::memory_order_relaxed);
    g_trigger_middle.store(cfg.trigger_middle_click, std::memory_order_relaxed);
    g_trigger_ctrl_click.store(cfg.trigger_ctrl_click, std::memory_order_relaxed);
    g_trigger_hotkey.store(cfg.trigger_hotkey, std::memory_order_relaxed);
    int m = 0;
    if (cfg.hotkey_mode == "shift") m = 1;
    else if (cfg.hotkey_mode == "ctrl_d") m = 2;
    g_hotkey_mode.store(m, std::memory_order_relaxed);

    g_ocr_hotkey_enabled.store(cfg.ocr_hotkey_enabled, std::memory_order_relaxed);
    g_ocr_chord_enabled.store(cfg.ocr_chord_enabled, std::memory_order_relaxed);
    int om = 0;
    if (cfg.ocr_hotkey == "ctrl_shift_s") om = 1;
    else if (cfg.ocr_hotkey == "f2") om = 2;
    g_ocr_hotkey_mode.store(om, std::memory_order_relaxed);
}

void set_popup_state(HWND popup_hwnd, bool visible, bool pinned) {
    g_popup_hwnd.store(popup_hwnd, std::memory_order_release);
    g_popup_visible.store(visible, std::memory_order_relaxed);
    g_popup_pinned.store(pinned, std::memory_order_relaxed);
}

void set_pending_release_capture(bool pending) {
    g_pending_release_capture.store(pending, std::memory_order_release);
}

bool consume_pending_release_capture() {
    return g_pending_release_capture.exchange(false, std::memory_order_acq_rel);
}

} // namespace input_hook
