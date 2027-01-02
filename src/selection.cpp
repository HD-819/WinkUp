#include "selection.h"
#include "utf_util.h"
#include <uiautomation.h>
#include <psapi.h>
#include <wrl/client.h>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <cwchar>
#include <filesystem>
#include <functional>
#include <iterator>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>

using Microsoft::WRL::ComPtr;

namespace selection {

static std::atomic<HWND> g_owner_hwnd{nullptr};
static std::mutex g_clip_mu;

void set_owner_hwnd(HWND hwnd) {
    g_owner_hwnd.store(hwnd, std::memory_order_release);
}

// ============================================================================
// Process, Window, Elevation (UIPI), Terminal, and Creative-App Helpers
// ============================================================================

static bool is_desktop_or_shell_window(HWND fg) {
    if (!fg) return true;
    wchar_t cls[64] = {};
    if (GetClassNameW(fg, cls, 64) <= 0) return false;
    return wcscmp(cls, L"Progman") == 0 ||
           wcscmp(cls, L"WorkerW") == 0 ||
           wcscmp(cls, L"Shell_TrayWnd") == 0;
}

static std::string query_process_name_by_pid(DWORD pid) {
    if (!pid) return {};
    HANDLE hProc = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!hProc) return {};

    wchar_t path[1024] = {};
    DWORD sz = static_cast<DWORD>(std::size(path));
    std::string name;
    if (QueryFullProcessImageNameW(hProc, 0, path, &sz) && sz > 0) {
        std::filesystem::path p(path);
        name = utf::to_utf8(p.filename().wstring());
    }
    CloseHandle(hProc);
    return name;
}

struct UwpChildSearch {
    DWORD host_pid = 0;
    DWORD real_pid = 0;
};

static BOOL CALLBACK find_uwp_child_proc(HWND child, LPARAM lp) {
    auto* ctx = reinterpret_cast<UwpChildSearch*>(lp);
    DWORD cpid = 0;
    GetWindowThreadProcessId(child, &cpid);
    if (cpid && cpid != ctx->host_pid) {
        ctx->real_pid = cpid;
        return FALSE;
    }
    return TRUE;
}

std::string get_foreground_process_name() {
    HWND fg = GetForegroundWindow();
    if (!fg) return {};
    DWORD pid = 0;
    GetWindowThreadProcessId(fg, &pid);
    if (!pid) return {};

    std::string name = query_process_name_by_pid(pid);
    // Resolve UWP host wrapper (e.g., OneNote UWP inside ApplicationFrameHost.exe)
    if (utf::to_lower(name) == "applicationframehost.exe") {
        UwpChildSearch ctx{pid, 0};
        EnumChildWindows(fg, find_uwp_child_proc, reinterpret_cast<LPARAM>(&ctx));
        if (ctx.real_pid != 0) {
            std::string real_name = query_process_name_by_pid(ctx.real_pid);
            if (!real_name.empty()) return real_name;
        }
    }
    return name;
}

bool is_foreground_blacklisted(const std::vector<std::string>& blacklist) {
    if (blacklist.empty()) return false;
    std::string proc = utf::to_lower(get_foreground_process_name());
    if (proc.empty()) return false;
    for (const auto& item : blacklist) {
        if (utf::to_lower(utf::trim(item)) == proc) return true;
    }
    return false;
}

static bool is_pid_elevated(DWORD pid) {
    if (!pid) return false;
    HANDLE hProc = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!hProc) {
        return GetLastError() == ERROR_ACCESS_DENIED;
    }

    bool elevated = false;
    HANDLE hToken = nullptr;
    if (OpenProcessToken(hProc, TOKEN_QUERY, &hToken)) {
        TOKEN_ELEVATION elev{};
        DWORD len = 0;
        if (GetTokenInformation(hToken, TokenElevation, &elev, sizeof(elev), &len)) {
            if (elev.TokenIsElevated != 0) {
                elevated = true;
            }
        }
        if (!elevated) {
            DWORD il_len = 0;
            GetTokenInformation(hToken, TokenIntegrityLevel, nullptr, 0, &il_len);
            if (il_len > 0) {
                std::vector<uint8_t> buf(il_len);
                if (GetTokenInformation(hToken, TokenIntegrityLevel, buf.data(), il_len, &il_len)) {
                    const auto* til = reinterpret_cast<const TOKEN_MANDATORY_LABEL*>(buf.data());
                    if (til->Label.Sid) {
                        PUCHAR sub_cnt = GetSidSubAuthorityCount(til->Label.Sid);
                        if (sub_cnt && *sub_cnt > 0) {
                            DWORD rid = *GetSidSubAuthority(til->Label.Sid, static_cast<DWORD>(*sub_cnt - 1));
                            if (rid > SECURITY_MANDATORY_MEDIUM_RID) {
                                elevated = true;
                            }
                        }
                    }
                }
            }
        }
        CloseHandle(hToken);
    } else if (GetLastError() == ERROR_ACCESS_DENIED) {
        elevated = true;
    }

    CloseHandle(hProc);
    return elevated;
}

static bool is_self_elevated() {
    static const bool s_self = is_pid_elevated(GetCurrentProcessId());
    return s_self;
}

bool is_foreground_elevated() {
    HWND fg = GetForegroundWindow();
    if (!fg) return false;
    DWORD pid = 0;
    GetWindowThreadProcessId(fg, &pid);
    if (!pid || pid == GetCurrentProcessId()) return false;
    return is_pid_elevated(pid);
}

enum class TerminalKind {
    None,
    ModernCtrlShiftC,
    LegacyConsole
};

static TerminalKind detect_foreground_terminal() {
    HWND fg = GetForegroundWindow();
    if (!fg) return TerminalKind::None;

    wchar_t cls[96] = {};
    if (GetClassNameW(fg, cls, 96) > 0) {
        if (wcscmp(cls, L"CASCADIA_HOSTING_WINDOW_CLASS") == 0) {
            return TerminalKind::ModernCtrlShiftC;
        }
        if (wcscmp(cls, L"ConsoleWindowClass") == 0) {
            return TerminalKind::LegacyConsole;
        }
    }

    std::string proc = utf::to_lower(get_foreground_process_name());
    if (proc.empty()) return TerminalKind::None;

    if (proc == "windowsterminal.exe" ||
        proc == "alacritty.exe" ||
        proc == "wezterm-gui.exe" ||
        proc == "mintty.exe" ||
        proc == "kitty.exe" ||
        proc == "tabby.exe" ||
        proc == "hyper.exe" ||
        proc == "warp.exe" ||
        proc == "rio.exe") {
        return TerminalKind::ModernCtrlShiftC;
    }
    if (proc == "cmd.exe" ||
        proc == "conhost.exe" ||
        proc == "powershell.exe" ||
        proc == "pwsh.exe" ||
        proc == "openconsole.exe") {
        return TerminalKind::LegacyConsole;
    }
    return TerminalKind::None;
}

bool is_foreground_terminal() {
    return detect_foreground_terminal() != TerminalKind::None;
}

static bool is_creative_canvas_app() {
    std::string proc = utf::to_lower(get_foreground_process_name());
    if (proc.empty()) return false;
    return proc == "jianyingpro.exe" ||
           proc == "capcut.exe" ||
           proc == "adobe premiere pro.exe" ||
           proc == "afterfx.exe" ||
           proc == "photoshop.exe" ||
           proc == "blender.exe" ||
           proc == "davinci resolve.exe";
}

// ============================================================================
// Cursor Inspection (Fresh system handle lookups: DPI & theme-change safe)
// ============================================================================

bool is_text_cursor() {
    CURSORINFO ci{};
    ci.cbSize = sizeof(ci);
    if (!GetCursorInfo(&ci) || (ci.flags & CURSOR_SHOWING) == 0 || !ci.hCursor) return false;
    return ci.hCursor == LoadCursorW(nullptr, IDC_IBEAM);
}

bool is_non_text_action_cursor() {
    CURSORINFO ci{};
    ci.cbSize = sizeof(ci);
    if (!GetCursorInfo(&ci) || (ci.flags & CURSOR_SHOWING) == 0 || !ci.hCursor) return false;
    HCURSOR c = ci.hCursor;
    // Allow IDC_HAND (pointer cursor) because links, clickable titles, and cards often contain selectable text.
    return c == LoadCursorW(nullptr, IDC_SIZEALL) ||
           c == LoadCursorW(nullptr, IDC_SIZENS) ||
           c == LoadCursorW(nullptr, IDC_SIZEWE) ||
           c == LoadCursorW(nullptr, IDC_SIZENWSE) ||
           c == LoadCursorW(nullptr, IDC_SIZENESW) ||
           c == LoadCursorW(nullptr, IDC_CROSS) ||
           c == LoadCursorW(nullptr, IDC_NO) ||
           c == LoadCursorW(nullptr, IDC_WAIT) ||
           c == LoadCursorW(nullptr, IDC_APPSTARTING);
}

// ============================================================================
// Persistent MTA UI Automation Runner (CLSID_CUIAutomation8 / IUIAutomation6)
// ============================================================================
// Running UIA on a dedicated persistent MTA thread:
// 1. Avoids re-creating CUIAutomation8 on every short-lived lookup thread.
// 2. Avoids STA message-pump deadlocks & CoUninitialize() release crashes.
// 3. Configures IUIAutomation6 connection/transaction timeouts (200ms / 350ms)
//    so hung third-party windows never stall lookups.

class UiaWorker {
public:
    bool ensure_started() {
        std::lock_guard<std::mutex> lk(ctrl_mu_);
        if (stopped_.load(std::memory_order_acquire)) return false;
        if (thread_) return true;
        {
            std::lock_guard<std::mutex> qlk(queue_mu_);
            worker_ready_ = false;
        }
        thread_ = CreateThread(nullptr, 0, &UiaWorker::thread_entry, this, 0, nullptr);
        if (!thread_) return false;

        std::unique_lock<std::mutex> qlk(queue_mu_);
        ready_cv_.wait_for(qlk, std::chrono::milliseconds(1500),
            [this]() { return worker_ready_ || quit_requested_; });
        return worker_ready_;
    }

    bool invoke(std::function<void(IUIAutomation*, IUIAutomationTreeWalker*)> fn, int timeout_ms = 750) {
        if (stopped_.load(std::memory_order_acquire)) return false;
        if (!ensure_started()) return false;

        std::unique_lock<std::mutex> lk(queue_mu_);
        if (worker_busy_ || has_task_) {
            if (!done_cv_.wait_for(lk, std::chrono::milliseconds(150),
                    [this]() { return (!worker_busy_ && !has_task_) || quit_requested_; })) {
                return false;
            }
        }
        if (quit_requested_) return false;

        const uint64_t my_id = ++task_seq_;
        current_task_ = std::move(fn);
        has_task_ = true;
        queue_cv_.notify_one();

        bool done = done_cv_.wait_for(lk, std::chrono::milliseconds(timeout_ms),
            [this, my_id]() { return completed_seq_ >= my_id || quit_requested_; });
        return done && !quit_requested_ && completed_seq_ >= my_id;
    }

    void warm_up_async() {
        if (stopped_.load(std::memory_order_acquire)) return;
        std::thread([this]() {
            invoke([](IUIAutomation* uia, IUIAutomationTreeWalker*) {
                if (!uia) return;
                POINT pt{};
                GetCursorPos(&pt);
                ComPtr<IUIAutomationElement> elem;
                uia->ElementFromPoint(pt, &elem);
            }, 1000);
        }).detach();
    }

    void shutdown() {
        stopped_.store(true, std::memory_order_release);
        HANDLE h = nullptr;
        {
            std::lock_guard<std::mutex> lk(ctrl_mu_);
            {
                std::lock_guard<std::mutex> qlk(queue_mu_);
                quit_requested_ = true;
            }
            ready_cv_.notify_all();
            queue_cv_.notify_all();
            done_cv_.notify_all();
            h = thread_;
            thread_ = nullptr;
        }
        if (h) {
            WaitForSingleObject(h, 800);
            CloseHandle(h);
        }
    }

private:
    static DWORD WINAPI thread_entry(LPVOID param) {
        static_cast<UiaWorker*>(param)->run();
        return 0;
    }

    void run() {
        HRESULT hr_co = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        bool co_inited = SUCCEEDED(hr_co);

        ComPtr<IUIAutomation> uia;
        // Prefer CLSID_CUIAutomation8 (supports IUIAutomation6 timeouts); fallback to CLSID_CUIAutomation
        if (FAILED(CoCreateInstance(CLSID_CUIAutomation8, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&uia))) || !uia) {
            CoCreateInstance(CLSID_CUIAutomation, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&uia));
        }
#ifdef __IUIAutomation6_INTERFACE_DEFINED__
        if (uia) {
            ComPtr<IUIAutomation6> uia6;
            if (SUCCEEDED(uia.As(&uia6)) && uia6) {
                uia6->put_ConnectionTimeout(200);
                uia6->put_TransactionTimeout(350);
            }
        }
#endif
        ComPtr<IUIAutomationTreeWalker> walker;
        if (uia) {
            uia->get_ControlViewWalker(&walker);
        }

        {
            std::lock_guard<std::mutex> qlk(queue_mu_);
            worker_ready_ = true;
        }
        ready_cv_.notify_all();

        for (;;) {
            std::function<void(IUIAutomation*, IUIAutomationTreeWalker*)> task;
            uint64_t my_id = 0;
            {
                std::unique_lock<std::mutex> lk(queue_mu_);
                queue_cv_.wait(lk, [this]() { return has_task_ || quit_requested_; });
                if (quit_requested_) break;
                task = std::move(current_task_);
                my_id = task_seq_;
                has_task_ = false;
                worker_busy_ = true;
            }
            if (task && uia) {
                try {
                    task(uia.Get(), walker.Get());
                } catch (...) {}
            }
            {
                std::lock_guard<std::mutex> lk(queue_mu_);
                worker_busy_ = false;
                completed_seq_ = my_id;
            }
            done_cv_.notify_all();
        }

        // Release all UIA COM objects BEFORE CoUninitialize()
        walker.Reset();
        uia.Reset();
        if (co_inited) {
            CoUninitialize();
        }
    }

    std::mutex ctrl_mu_;
    std::mutex queue_mu_;
    std::condition_variable ready_cv_;
    std::condition_variable queue_cv_;
    std::condition_variable done_cv_;
    std::function<void(IUIAutomation*, IUIAutomationTreeWalker*)> current_task_;
    uint64_t task_seq_ = 0;
    uint64_t completed_seq_ = 0;
    bool worker_ready_ = false;
    bool has_task_ = false;
    bool worker_busy_ = false;
    bool quit_requested_ = false;
    std::atomic<bool> stopped_{false};
    HANDLE thread_ = nullptr;
};

static UiaWorker& uia_worker() {
    static UiaWorker* instance = new UiaWorker();
    return *instance;
}

template <typename T, typename Fn>
static T run_uia(Fn&& fn, T fallback = T{}) {
    auto res = std::make_shared<T>(fallback);
    auto fn_ptr = std::make_shared<std::decay_t<Fn>>(std::forward<Fn>(fn));
    bool ok = uia_worker().invoke([res, fn_ptr](IUIAutomation* uia, IUIAutomationTreeWalker* walker) {
        *res = (*fn_ptr)(uia, walker);
    });
    return ok ? std::move(*res) : fallback;
}

// ============================================================================
// UIA Text Pattern, Proximity, and Non-Text Control Inspection Helpers
// ============================================================================

static bool element_supports_text_or_value(IUIAutomationElement* elem) {
    if (!elem) return false;
#ifdef __IUIAutomationTextPattern2_INTERFACE_DEFINED__
    ComPtr<IUIAutomationTextPattern2> tp2;
    if (SUCCEEDED(elem->GetCurrentPatternAs(UIA_TextPattern2Id, IID_PPV_ARGS(&tp2))) && tp2) {
        return true;
    }
#endif
    ComPtr<IUIAutomationTextPattern> tp;
    if (SUCCEEDED(elem->GetCurrentPatternAs(UIA_TextPatternId, IID_PPV_ARGS(&tp))) && tp) {
        return true;
    }
    ComPtr<IUIAutomationValuePattern> vp;
    if (SUCCEEDED(elem->GetCurrentPatternAs(UIA_ValuePatternId, IID_PPV_ARGS(&vp))) && vp) {
        return true;
    }
    return false;
}

static bool element_supports_text_pattern(IUIAutomationElement* elem) {
    if (!elem) return false;
#ifdef __IUIAutomationTextPattern2_INTERFACE_DEFINED__
    ComPtr<IUIAutomationTextPattern2> tp2;
    if (SUCCEEDED(elem->GetCurrentPatternAs(UIA_TextPattern2Id, IID_PPV_ARGS(&tp2))) && tp2) {
        return true;
    }
#endif
    ComPtr<IUIAutomationTextPattern> tp;
    if (SUCCEEDED(elem->GetCurrentPatternAs(UIA_TextPatternId, IID_PPV_ARGS(&tp))) && tp) {
        return true;
    }
    return false;
}

bool is_non_text_control_at(POINT pt) {
    const bool creative_app = is_creative_canvas_app();
    const bool ibeam = is_text_cursor();
    return run_uia<bool>([pt, creative_app, ibeam](IUIAutomation* uia, IUIAutomationTreeWalker*) -> bool {
        if (!uia) return creative_app && !ibeam;
        ComPtr<IUIAutomationElement> elem;
        if (FAILED(uia->ElementFromPoint(pt, &elem)) || !elem) {
            return creative_app && !ibeam;
        }
        // Any element exposing TextPattern / TextPattern2 / ValuePattern is text-capable
        if (element_supports_text_or_value(elem.Get())) {
            return false;
        }
        CONTROLTYPEID ct = 0;
        if (SUCCEEDED(elem->get_CurrentControlType(&ct))) {
            // Only block clearly non-text interactive UI widgets.
            // Intentionally allow Image, Custom, Pane, Document (OneNote, PDF viewers, Electron).
            switch (ct) {
                case UIA_ButtonControlTypeId:
                case UIA_SplitButtonControlTypeId:
                case UIA_SliderControlTypeId:
                case UIA_ThumbControlTypeId:
                case UIA_ScrollBarControlTypeId:
                case UIA_MenuItemControlTypeId:
                case UIA_TabItemControlTypeId:
                case UIA_TitleBarControlTypeId:
                case UIA_CheckBoxControlTypeId:
                case UIA_RadioButtonControlTypeId:
                case UIA_ComboBoxControlTypeId:
                case UIA_ToolBarControlTypeId:
                    return true;
                default:
                    break;
            }
            if (creative_app && !ibeam) {
                return ct != UIA_EditControlTypeId &&
                       ct != UIA_DocumentControlTypeId &&
                       ct != UIA_TextControlTypeId;
            }
        } else if (creative_app && !ibeam) {
            return true;
        }
        return false;
    }, creative_app && !ibeam);
}

static std::string read_text_range_array(IUIAutomationTextRangeArray* sel, int max_total_chars = 4000) {
    if (!sel) return {};
    int len = 0;
    if (FAILED(sel->get_Length(&len)) || len <= 0) return {};

    int count = (std::min)(len, 16);
    int remaining = max_total_chars;
    std::string combined;

    for (int i = 0; i < count && remaining > 0; ++i) {
        ComPtr<IUIAutomationTextRange> range;
        if (FAILED(sel->GetElement(i, &range)) || !range) continue;
        BSTR bstr = nullptr;
        if (SUCCEEDED(range->GetText(remaining, &bstr)) && bstr) {
            UINT wlen = SysStringLen(bstr);
            std::wstring ws(bstr, wlen);
            SysFreeString(bstr);
            std::string piece = utf::trim(utf::to_utf8(ws));
            if (!piece.empty()) {
                if (!combined.empty()) combined.push_back('\n');
                combined += piece;
                remaining -= static_cast<int>(wlen);
            }
        }
    }
    return utf::trim(combined);
}

static std::string read_direct_text_selection(IUIAutomationElement* elem) {
    if (!elem) return {};
#ifdef __IUIAutomationTextPattern2_INTERFACE_DEFINED__
    ComPtr<IUIAutomationTextPattern2> tp2;
    if (SUCCEEDED(elem->GetCurrentPatternAs(UIA_TextPattern2Id, IID_PPV_ARGS(&tp2))) && tp2) {
        ComPtr<IUIAutomationTextRangeArray> sel;
        if (SUCCEEDED(tp2->GetSelection(&sel)) && sel) {
            std::string out = read_text_range_array(sel.Get());
            if (!out.empty()) return out;
        }
    }
#endif
    ComPtr<IUIAutomationTextPattern> tp;
    if (SUCCEEDED(elem->GetCurrentPatternAs(UIA_TextPatternId, IID_PPV_ARGS(&tp))) && tp) {
        ComPtr<IUIAutomationTextRangeArray> sel;
        if (SUCCEEDED(tp->GetSelection(&sel)) && sel) {
            std::string out = read_text_range_array(sel.Get());
            if (!out.empty()) return out;
        }
    }
    return {};
}

static std::string read_selected_from_element(IUIAutomationElement* elem) {
    if (!elem) return {};
    std::string out = read_direct_text_selection(elem);
    if (!out.empty()) return out;

#ifdef __IUIAutomationTextChildPattern_INTERFACE_DEFINED__
    ComPtr<IUIAutomationTextChildPattern> tcp;
    if (SUCCEEDED(elem->GetCurrentPatternAs(UIA_TextChildPatternId, IID_PPV_ARGS(&tcp))) && tcp) {
        ComPtr<IUIAutomationElement> container;
        if (SUCCEEDED(tcp->get_TextContainer(&container)) && container) {
            out = read_direct_text_selection(container.Get());
            if (!out.empty()) return out;
        }
    }
#endif
    return {};
}

static std::string read_selection_with_ancestors(IUIAutomationElement* start,
                                                 IUIAutomationTreeWalker* walker,
                                                 int max_ancestors = 4) {
    if (!start) return {};
    int start_pid = 0;
    start->get_CurrentProcessId(&start_pid);

    ComPtr<IUIAutomationElement> curr = start;
    for (int depth = 0; depth <= max_ancestors && curr; ++depth) {
        std::string text = read_selected_from_element(curr.Get());
        if (!text.empty()) return text;
        if (depth == max_ancestors || !walker) break;

        ComPtr<IUIAutomationElement> parent;
        if (FAILED(walker->GetParentElement(curr.Get(), &parent)) || !parent) break;
        int parent_pid = 0;
        if (start_pid != 0 && SUCCEEDED(parent->get_CurrentProcessId(&parent_pid)) && parent_pid != start_pid) {
            break; // Don't cross into the desktop root
        }
        curr = std::move(parent);
    }
    return {};
}

static bool is_range_near_point(IUIAutomationTextRange* range,
                                IUIAutomationElement* owner_elem,
                                POINT pt,
                                double max_dist_px = 48.0) {
    if (!range) return false;
    SAFEARRAY* sa = nullptr;
    HRESULT hr = range->GetBoundingRectangles(&sa);
    if (FAILED(hr) || !sa) {
        if (hr == E_NOTIMPL && owner_elem) {
            RECT rc{};
            if (SUCCEEDED(owner_elem->get_CurrentBoundingRectangle(&rc))) {
                const LONG pad = static_cast<LONG>(max_dist_px);
                return pt.x >= rc.left - pad && pt.x <= rc.right + pad &&
                       pt.y >= rc.top - pad && pt.y <= rc.bottom + pad;
            }
        }
        return false;
    }

    bool near_pt = false;
    VARTYPE vt = VT_EMPTY;
    if (SUCCEEDED(SafeArrayGetVartype(sa, &vt)) && vt == VT_R8) {
        LONG lbound = 0;
        LONG ubound = -1;
        if (SUCCEEDED(SafeArrayGetLBound(sa, 1, &lbound)) &&
            SUCCEEDED(SafeArrayGetUBound(sa, 1, &ubound))) {
            LONG count = ubound - lbound + 1;
            if (count >= 4) {
                double* data = nullptr;
                if (SUCCEEDED(SafeArrayAccessData(sa, reinterpret_cast<void**>(&data))) && data) {
                    const double px = static_cast<double>(pt.x);
                    const double py = static_cast<double>(pt.y);
                    const double max_sq = max_dist_px * max_dist_px;
                    for (LONG i = 0; i + 3 < count; i += 4) {
                        double left   = data[i];
                        double top    = data[i + 1];
                        double width  = data[i + 2];
                        double height = data[i + 3];
                        if (width <= 0.0 && height <= 0.0) continue;
                        double right  = left + (width > 0.0 ? width : 0.0);
                        double bottom = top + (height > 0.0 ? height : 0.0);
                        double dx = 0.0;
                        if (px < left) dx = left - px;
                        else if (px > right) dx = px - right;
                        double dy = 0.0;
                        if (py < top) dy = top - py;
                        else if (py > bottom) dy = py - bottom;
                        if (dx * dx + dy * dy <= max_sq) {
                            near_pt = true;
                            break;
                        }
                    }
                    SafeArrayUnaccessData(sa);
                }
            }
        }
    }
    SafeArrayDestroy(sa);
    return near_pt;
}

static std::string extract_unit_from_tp(IUIAutomationTextPattern* tp,
                                        IUIAutomationElement* owner_elem,
                                        POINT pt,
                                        TextUnit unit,
                                        int max_chars) {
    if (!tp) return {};
    ComPtr<IUIAutomationTextRange> range;
    if (FAILED(tp->RangeFromPoint(pt, &range)) || !range) return {};
    if (FAILED(range->ExpandToEnclosingUnit(unit))) return {};
    if (!is_range_near_point(range.Get(), owner_elem, pt, 48.0)) return {};

    BSTR bstr = nullptr;
    if (SUCCEEDED(range->GetText(max_chars, &bstr)) && bstr) {
        std::wstring ws(bstr, SysStringLen(bstr));
        SysFreeString(bstr);
        return utf::trim(utf::to_utf8(ws));
    }
    return {};
}

static std::string read_unit_from_element_with_ancestors(IUIAutomationElement* start,
                                                         IUIAutomationTreeWalker* walker,
                                                         POINT pt,
                                                         TextUnit unit,
                                                         int max_chars,
                                                         int max_ancestors = 2) {
    if (!start) return {};
    int start_pid = 0;
    start->get_CurrentProcessId(&start_pid);

    ComPtr<IUIAutomationElement> curr = start;
    for (int depth = 0; depth <= max_ancestors && curr; ++depth) {
#ifdef __IUIAutomationTextPattern2_INTERFACE_DEFINED__
        ComPtr<IUIAutomationTextPattern2> tp2;
        if (SUCCEEDED(curr->GetCurrentPatternAs(UIA_TextPattern2Id, IID_PPV_ARGS(&tp2))) && tp2) {
            std::string out = extract_unit_from_tp(tp2.Get(), curr.Get(), pt, unit, max_chars);
            if (!out.empty()) return out;
        }
#endif
        ComPtr<IUIAutomationTextPattern> tp;
        if (SUCCEEDED(curr->GetCurrentPatternAs(UIA_TextPatternId, IID_PPV_ARGS(&tp))) && tp) {
            std::string out = extract_unit_from_tp(tp.Get(), curr.Get(), pt, unit, max_chars);
            if (!out.empty()) return out;
        }
#ifdef __IUIAutomationTextChildPattern_INTERFACE_DEFINED__
        ComPtr<IUIAutomationTextChildPattern> tcp;
        if (SUCCEEDED(curr->GetCurrentPatternAs(UIA_TextChildPatternId, IID_PPV_ARGS(&tcp))) && tcp) {
            ComPtr<IUIAutomationElement> container;
            if (SUCCEEDED(tcp->get_TextContainer(&container)) && container) {
#ifdef __IUIAutomationTextPattern2_INTERFACE_DEFINED__
                ComPtr<IUIAutomationTextPattern2> ctp2;
                if (SUCCEEDED(container->GetCurrentPatternAs(UIA_TextPattern2Id, IID_PPV_ARGS(&ctp2))) && ctp2) {
                    std::string out = extract_unit_from_tp(ctp2.Get(), container.Get(), pt, unit, max_chars);
                    if (!out.empty()) return out;
                }
#endif
                ComPtr<IUIAutomationTextPattern> ctp;
                if (SUCCEEDED(container->GetCurrentPatternAs(UIA_TextPatternId, IID_PPV_ARGS(&ctp))) && ctp) {
                    std::string out = extract_unit_from_tp(ctp.Get(), container.Get(), pt, unit, max_chars);
                    if (!out.empty()) return out;
                }
            }
        }
#endif
        if (depth == max_ancestors || !walker) break;
        ComPtr<IUIAutomationElement> parent;
        if (FAILED(walker->GetParentElement(curr.Get(), &parent)) || !parent) break;
        int parent_pid = 0;
        if (start_pid != 0 && SUCCEEDED(parent->get_CurrentProcessId(&parent_pid)) && parent_pid != start_pid) {
            break;
        }
        curr = std::move(parent);
    }
    return {};
}

static std::string read_short_value_or_legacy_at(IUIAutomationElement* elem, POINT pt) {
    if (!elem) return {};
    // Only use Value/LegacyIAccessible fallback when element does NOT expose TextPattern
    if (element_supports_text_pattern(elem)) return {};

    CONTROLTYPEID ct = 0;
    if (FAILED(elem->get_CurrentControlType(&ct))) return {};
    if (ct != UIA_TextControlTypeId && ct != UIA_EditControlTypeId) return {};

    RECT rc{};
    if (SUCCEEDED(elem->get_CurrentBoundingRectangle(&rc))) {
        if (!PtInRect(&rc, pt)) return {};
    }

    auto sanitize_short_label = [](const std::wstring& ws) -> std::string {
        if (ws.empty()) return {};
        for (wchar_t ch : ws) {
            if (ch == L'\r' || ch == L'\n') return {}; // single-line items only
        }
        std::string s = utf::trim(utf::to_utf8(ws));
        if (s.empty() || s.size() > 80) return {};
        if (!utf::is_meaningful_query(s)) return {};
        int spaces = 0;
        for (unsigned char c : s) {
            if (c == ' ' || c == '\t') ++spaces;
        }
        if (spaces > 4) return {};
        return s;
    };

    ComPtr<IUIAutomationValuePattern> vp;
    if (SUCCEEDED(elem->GetCurrentPatternAs(UIA_ValuePatternId, IID_PPV_ARGS(&vp))) && vp) {
        BSTR bstr = nullptr;
        if (SUCCEEDED(vp->get_CurrentValue(&bstr)) && bstr) {
            std::wstring ws(bstr, SysStringLen(bstr));
            SysFreeString(bstr);
            std::string s = sanitize_short_label(ws);
            if (!s.empty()) return s;
        }
    }

    ComPtr<IUIAutomationLegacyIAccessiblePattern> lap;
    if (SUCCEEDED(elem->GetCurrentPatternAs(UIA_LegacyIAccessiblePatternId, IID_PPV_ARGS(&lap))) && lap) {
        BSTR bval = nullptr;
        if (SUCCEEDED(lap->get_CurrentValue(&bval)) && bval) {
            std::wstring ws(bval, SysStringLen(bval));
            SysFreeString(bval);
            std::string s = sanitize_short_label(ws);
            if (!s.empty()) return s;
        }
        if (ct == UIA_TextControlTypeId) {
            BSTR bname = nullptr;
            if (SUCCEEDED(lap->get_CurrentName(&bname)) && bname) {
                std::wstring ws(bname, SysStringLen(bname));
                SysFreeString(bname);
                std::string s = sanitize_short_label(ws);
                if (!s.empty()) return s;
            }
        }
    }
    return {};
}

static std::string try_uia_selection(POINT cursor_pt, bool allow_word_at_cursor) {
    return run_uia<std::string>([cursor_pt, allow_word_at_cursor](IUIAutomation* uia, IUIAutomationTreeWalker* walker) -> std::string {
        if (!uia) return {};

        // (a) Focused element + up to 4 ancestors
        ComPtr<IUIAutomationElement> focused;
        if (SUCCEEDED(uia->GetFocusedElement(&focused)) && focused) {
            std::string text = read_selection_with_ancestors(focused.Get(), walker, 4);
            if (!text.empty()) return text;
        }

        // (b) Element under cursor + up to 4 ancestors
        ComPtr<IUIAutomationElement> pt_elem;
        if (SUCCEEDED(uia->ElementFromPoint(cursor_pt, &pt_elem)) && pt_elem) {
            std::string text = read_selection_with_ancestors(pt_elem.Get(), walker, 4);
            if (!text.empty()) return text;

            if (allow_word_at_cursor) {
                // (c) Word at cursor via RangeFromPoint + bounding-rect proximity check (<= 48px)
                std::string raw_word = read_unit_from_element_with_ancestors(
                    pt_elem.Get(), walker, cursor_pt, TextUnit_Word, 80, 2);
                if (!raw_word.empty()) {
                    std::string word = utf::strip_surrounding_punct(utf::normalize_pdf_text(raw_word));
                    if (!word.empty() && word.size() <= 45 &&
                        word.find('\n') == std::string::npos &&
                        utf::is_meaningful_query(word)) {
                        return word;
                    }
                }

                // (d) Guarded ValuePattern / LegacyIAccessible fallback for single-line text items
                std::string label = read_short_value_or_legacy_at(pt_elem.Get(), cursor_pt);
                if (!label.empty()) return label;
            }
        }
        return {};
    });
}

static std::string try_uia_unit_at(POINT cursor_pt, TextUnit unit, int max_chars) {
    return run_uia<std::string>([cursor_pt, unit, max_chars](IUIAutomation* uia, IUIAutomationTreeWalker* walker) -> std::string {
        if (!uia) return {};
        ComPtr<IUIAutomationElement> pt_elem;
        if (SUCCEEDED(uia->ElementFromPoint(cursor_pt, &pt_elem)) && pt_elem) {
            return read_unit_from_element_with_ancestors(
                pt_elem.Get(), walker, cursor_pt, unit, max_chars, 2);
        }
        return {};
    });
}

std::string capture_uia_only(POINT cursor_pt, bool allow_word_at_cursor) {
    if (is_desktop_or_shell_window(GetForegroundWindow())) return {};
    return utf::normalize_pdf_text(try_uia_selection(cursor_pt, allow_word_at_cursor));
}

// ============================================================================
// Memory-Safe Clipboard Backup/Restore & Smart 280ms Polling
// ============================================================================

static bool open_clipboard_retry(int retries = 10, int delay_ms = 5) {
    HWND owner = g_owner_hwnd.load(std::memory_order_acquire);
    if (owner && !IsWindow(owner)) owner = nullptr;
    for (int i = 0; i < retries; ++i) {
        if (OpenClipboard(owner)) return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(delay_ms));
    }
    return false;
}

static bool is_non_hglobal_clipboard_format(UINT fmt) {
    switch (fmt) {
        case CF_BITMAP:
        case CF_ENHMETAFILE:
        case CF_METAFILEPICT:
        case CF_PALETTE:
        case CF_OWNERDISPLAY:
        case CF_DSPBITMAP:
        case CF_DSPENHMETAFILE:
        case CF_DSPMETAFILEPICT:
            return true;
        default:
            return false;
    }
}

static bool is_heavy_or_transient_custom_format(UINT fmt) {
    if (fmt < 0xC000) return false; // Standard predefined formats handled separately
    wchar_t name[128] = {};
    if (GetClipboardFormatNameW(fmt, name, 128) <= 0) return false;

    // Skip history-exclusion markers (re-applied cleanly on restore)
    if (wcscmp(name, L"ExcludeClipboardContentFromMonitorProcessing") == 0 ||
        wcscmp(name, L"CanIncludeInClipboardHistory") == 0 ||
        wcscmp(name, L"Clipboard Viewer Ignore") == 0) {
        return true;
    }
    // Skip heavy OLE / Office delayed-rendering formats that trigger slow synchronous WM_RENDERFORMAT
    if (wcscmp(name, L"Embed Source") == 0 ||
        wcscmp(name, L"Embedded Object") == 0 ||
        wcscmp(name, L"Object Descriptor") == 0 ||
        wcscmp(name, L"Link Source") == 0 ||
        wcscmp(name, L"Link Source Descriptor") == 0 ||
        wcscmp(name, L"ObjectLink") == 0 ||
        wcscmp(name, L"OwnerLink") == 0 ||
        wcscmp(name, L"Native") == 0 ||
        wcscmp(name, L"Ole Private Data") == 0 ||
        wcscmp(name, L"DataObject") == 0 ||
        wcscmp(name, L"XML Spreadsheet") == 0 ||
        wcscmp(name, L"Biff12") == 0 ||
        wcscmp(name, L"Biff8") == 0 ||
        wcscmp(name, L"Biff5") == 0 ||
        wcsncmp(name, L"OneNote", 7) == 0 ||
        wcsncmp(name, L"Art::", 5) == 0 ||
        wcsncmp(name, L"Office Drawing", 14) == 0) {
        return true;
    }
    return false;
}

struct ClipboardBackup {
    std::vector<std::pair<UINT, std::vector<uint8_t>>> entries;
    bool captured = false;
    bool was_empty = true;

    void clear() {
        entries.clear();
        entries.shrink_to_fit();
        captured = false;
        was_empty = true;
    }

    void save() {
        clear();
        if (!open_clipboard_retry()) return;

        captured = true;
        static const UINT fmtHtml = RegisterClipboardFormatW(L"HTML Format");
        static const UINT fmtRtf  = RegisterClipboardFormatW(L"Rich Text Format");
        static const UINT fmtPng  = RegisterClipboardFormatW(L"PNG");

        auto is_essential = [](UINT f) -> bool {
            return f == CF_UNICODETEXT || f == CF_TEXT || f == CF_OEMTEXT ||
                   f == CF_HDROP || f == CF_DIB || f == CF_DIBV5 ||
                   (fmtHtml != 0 && f == fmtHtml) ||
                   (fmtRtf != 0 && f == fmtRtf) ||
                   (fmtPng != 0 && f == fmtPng);
        };

        std::vector<UINT> essential_fmts;
        std::vector<UINT> other_fmts;
        UINT fmt = 0;
        while ((fmt = EnumClipboardFormats(fmt)) != 0) {
            was_empty = false;
            if (is_non_hglobal_clipboard_format(fmt)) continue;
            if (is_essential(fmt)) {
                essential_fmts.push_back(fmt);
            } else if (!is_heavy_or_transient_custom_format(fmt)) {
                other_fmts.push_back(fmt);
            }
        }

        constexpr SIZE_T kMaxTotalBackupBytes  = 12u * 1024u * 1024u; // 12 MB total cap
        constexpr SIZE_T kMaxFormatBytes       = 6u  * 1024u * 1024u; // 6 MB per essential format
        constexpr SIZE_T kMaxCustomFormatBytes = 512u * 1024u;        // 512 KB for unknown custom formats
        SIZE_T total_bytes = 0;

        auto capture_format = [&](UINT f, SIZE_T per_fmt_cap) {
            if (total_bytes >= kMaxTotalBackupBytes) return;
            HANDLE hData = GetClipboardData(f);
            if (!hData) return;
            SIZE_T sz = GlobalSize(hData);
            if (sz == 0 || sz > per_fmt_cap || sz > (kMaxTotalBackupBytes - total_bytes)) return;
            const void* ptr = GlobalLock(hData);
            if (ptr) {
                std::vector<uint8_t> buf(sz);
                std::memcpy(buf.data(), ptr, sz);
                GlobalUnlock(hData);
                total_bytes += sz;
                entries.emplace_back(f, std::move(buf));
            }
        };

        // Pass 1: prioritize essential lightweight/standard formats
        for (UINT f : essential_fmts) {
            capture_format(f, kMaxFormatBytes);
        }
        // Pass 2: preserve small safe custom formats within remaining budget
        for (UINT f : other_fmts) {
            capture_format(f, kMaxCustomFormatBytes);
        }

        CloseClipboard();
    }

    void restore() const {
        if (!captured) return;
        // If original clipboard wasn't empty but every format exceeded cap, avoid wiping silently
        if (!was_empty && entries.empty()) return;
        if (!open_clipboard_retry(12, 6)) return;

        EmptyClipboard();
        if (!was_empty) {
            for (const auto& [fmt, buf] : entries) {
                HGLOBAL hMem = GlobalAlloc(GMEM_MOVEABLE, buf.size());
                if (!hMem) continue;
                void* dst = GlobalLock(hMem);
                if (dst) {
                    std::memcpy(dst, buf.data(), buf.size());
                    GlobalUnlock(hMem);
                    if (!SetClipboardData(fmt, hMem)) {
                        GlobalFree(hMem);
                    }
                } else {
                    GlobalFree(hMem);
                }
            }
        }
        // Ask Windows Clipboard History not to record the restoration as a duplicate entry
        static const UINT fmtExclude = RegisterClipboardFormatW(L"ExcludeClipboardContentFromMonitorProcessing");
        static const UINT fmtNoHist  = RegisterClipboardFormatW(L"CanIncludeInClipboardHistory");
        auto set_dword_fmt = [](UINT f, DWORD v) {
            if (!f) return;
            HGLOBAL h = GlobalAlloc(GMEM_MOVEABLE, sizeof(DWORD));
            if (!h) return;
            void* p = GlobalLock(h);
            if (p) {
                std::memcpy(p, &v, sizeof(DWORD));
                GlobalUnlock(h);
                if (!SetClipboardData(f, h)) GlobalFree(h);
            } else {
                GlobalFree(h);
            }
        };
        set_dword_fmt(fmtExclude, 1);
        set_dword_fmt(fmtNoHist, 0);

        CloseClipboard();
    }
};

static bool read_clipboard_text_utf8(std::string& out) {
    out.clear();
    if (!open_clipboard_retry(6, 4)) return false;

    bool ok = false;
    HANDLE hUni = GetClipboardData(CF_UNICODETEXT);
    if (hUni) {
        SIZE_T bytes = GlobalSize(hUni);
        const wchar_t* ptr = static_cast<const wchar_t*>(GlobalLock(hUni));
        if (ptr) {
            size_t max_chars = bytes / sizeof(wchar_t);
            size_t len = wcsnlen(ptr, max_chars);
            out = utf::to_utf8(std::wstring(ptr, len));
            GlobalUnlock(hUni);
            ok = true;
        }
    }

    if (!ok) {
        HANDLE hAnsi = GetClipboardData(CF_TEXT);
        if (hAnsi) {
            SIZE_T bytes = GlobalSize(hAnsi);
            const char* ptr = static_cast<const char*>(GlobalLock(hAnsi));
            if (ptr) {
                size_t len = strnlen(ptr, bytes);
                if (len > 0) {
                    int wlen = MultiByteToWideChar(CP_ACP, 0, ptr, static_cast<int>(len), nullptr, 0);
                    if (wlen > 0) {
                        std::wstring ws(static_cast<size_t>(wlen), L'\0');
                        MultiByteToWideChar(CP_ACP, 0, ptr, static_cast<int>(len), ws.data(), wlen);
                        out = utf::to_utf8(ws);
                    }
                }
                GlobalUnlock(hAnsi);
                ok = true;
            }
        }
    }

    CloseClipboard();
    return ok;
}

static bool is_extended_vk(WORD vk) {
    return vk == VK_RMENU || vk == VK_RCONTROL || vk == VK_LWIN || vk == VK_RWIN;
}

static INPUT make_key_input(WORD vk, DWORD flags) {
    INPUT in{};
    in.type = INPUT_KEYBOARD;
    in.ki.wVk = vk;
    in.ki.wScan = static_cast<WORD>(MapVirtualKeyW(vk, MAPVK_VK_TO_VSC));
    in.ki.dwFlags = flags | (is_extended_vk(vk) ? KEYEVENTF_EXTENDEDKEY : 0);
    return in;
}

static bool release_held_modifiers(int post_sleep_ms = 10) {
    static constexpr WORD kModVks[] = {
        VK_LMENU, VK_RMENU, VK_MENU,
        VK_LSHIFT, VK_RSHIFT, VK_SHIFT,
        VK_LWIN, VK_RWIN,
        VK_LCONTROL, VK_RCONTROL, VK_CONTROL
    };
    INPUT ups[std::size(kModVks)] = {};
    UINT cnt = 0;
    for (WORD vk : kModVks) {
        if ((GetAsyncKeyState(vk) & 0x8000) != 0) {
            ups[cnt++] = make_key_input(vk, KEYEVENTF_KEYUP);
        }
    }
    if (cnt > 0) {
        SendInput(cnt, ups, sizeof(INPUT));
        if (post_sleep_ms > 0) {
            std::this_thread::sleep_for(std::chrono::milliseconds(post_sleep_ms));
        }
        return true;
    }
    return false;
}

static void send_ctrl_c(bool use_ctrl_shift_c) {
    release_held_modifiers(5);

    if (use_ctrl_shift_c) {
        INPUT seq[6] = {
            make_key_input(VK_LCONTROL, 0),
            make_key_input(VK_LSHIFT, 0),
            make_key_input('C', 0),
            make_key_input('C', KEYEVENTF_KEYUP),
            make_key_input(VK_LSHIFT, KEYEVENTF_KEYUP),
            make_key_input(VK_LCONTROL, KEYEVENTF_KEYUP)
        };
        SendInput(6, seq, sizeof(INPUT));
    } else {
        INPUT seq[4] = {
            make_key_input(VK_LCONTROL, 0),
            make_key_input('C', 0),
            make_key_input('C', KEYEVENTF_KEYUP),
            make_key_input(VK_LCONTROL, KEYEVENTF_KEYUP)
        };
        SendInput(4, seq, sizeof(INPUT));
    }
}

static std::string try_clipboard_fallback() {
    TerminalKind term = detect_foreground_terminal();
    // Never inject Ctrl+C into legacy consoles (cmd/conhost/powershell) where it sends SIGINT!
    if (term == TerminalKind::LegacyConsole) {
        return {};
    }

    std::unique_lock<std::mutex> clip_lk(g_clip_mu);

    auto backup = std::make_shared<ClipboardBackup>();
    backup->save();
    DWORD seq_before = GetClipboardSequenceNumber();

    send_ctrl_c(term == TerminalKind::ModernCtrlShiftC);

    // Universal adaptive polling:
    // - Fast-exits in 4-12ms as soon as text arrives.
    // - Fast-fails at 120ms if the target app never touches the clipboard (empty selection).
    // - Automatically extends up to 240ms once clipboard sequence changes (slow rich-format serialization).
    const auto t_start = std::chrono::steady_clock::now();
    bool seq_changed = false;
    auto t_seq_changed = t_start;
    std::string captured;

    for (;;) {
        auto now = std::chrono::steady_clock::now();
        auto elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(now - t_start).count();
        if (!seq_changed && elapsed_ms >= 120) break;
        if (elapsed_ms >= 240) break;

        int step_ms = (elapsed_ms < 60) ? 4 : 8;
        std::this_thread::sleep_for(std::chrono::milliseconds(step_ms));

        DWORD seq_now = GetClipboardSequenceNumber();
        if (seq_now != seq_before) {
            if (!seq_changed) {
                seq_changed = true;
                t_seq_changed = std::chrono::steady_clock::now();
            }
            if (IsClipboardFormatAvailable(CF_UNICODETEXT) || IsClipboardFormatAvailable(CF_TEXT)) {
                if (read_clipboard_text_utf8(captured) && !captured.empty()) {
                    break;
                }
            }
            auto since_change_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now() - t_seq_changed).count();
            if (since_change_ms >= 120) {
                read_clipboard_text_utf8(captured);
                break;
            }
        }
    }

    // Restore clipboard asynchronously while holding clip_lk so the lookup & popup render
    // start immediately (~15-40ms faster per lookup, especially noticeable on ARM64).
    if (GetClipboardSequenceNumber() != seq_before) {
        std::thread([lk = std::move(clip_lk), backup = std::move(backup)]() mutable {
            backup->restore();
            backup->clear();
        }).detach();
    } else {
        backup->clear();
    }

    return utf::normalize_pdf_text(captured);
}

// ============================================================================
// Public Capture Entrypoints
// ============================================================================

std::string capture_text(POINT cursor_pt, bool allow_word_at_cursor, bool allow_ctrl_c) {
    if (is_desktop_or_shell_window(GetForegroundWindow())) return {};

    // Read-only UIA mode when Ctrl+C is disallowed, foreground is elevated (UIPI drops SendInput),
    // or foreground is a legacy console where Ctrl+C would send SIGINT.
    if (!allow_ctrl_c ||
        (is_foreground_elevated() && !is_self_elevated()) ||
        detect_foreground_terminal() == TerminalKind::LegacyConsole) {
        return utf::normalize_pdf_text(try_uia_selection(cursor_pt, allow_word_at_cursor));
    }

    // 1. Prefer safe Ctrl+C with full-format backup/restore first: guarantees exact visual selection
    //    across OneNote, Word/Office, PDF viewers (Edge/Chrome/Acrobat/Foxit/WPS), and Electron.
    std::string text = try_clipboard_fallback();
    if (!text.empty()) return text;

    // 2. Fallback to UI Automation (for apps blocking Ctrl+C or hovering a word with no selection)
    return utf::normalize_pdf_text(try_uia_selection(cursor_pt, allow_word_at_cursor));
}

static bool looks_like_multiword_sentence(const std::string& s) {
    int spaces = 0;
    bool has_sent_punct = false;
    for (unsigned char ch : s) {
        if (ch == ' ' || ch == '\t' || ch == '\n') ++spaces;
        else if (ch == '.' || ch == '?' || ch == '!' || ch == ';' || ch == ',') has_sent_punct = true;
    }
    return spaces >= 2 || (spaces >= 1 && has_sent_punct) || s.size() > 36;
}

static bool is_clean_single_uia_word(const std::string& w) {
    if (w.empty() || w.size() > 45) return false;
    if (w.find('\n') != std::string::npos || w.find('\r') != std::string::npos) return false;
    if (w.find(' ') != std::string::npos || w.find('\t') != std::string::npos) return false;
    return utf::is_meaningful_query(w);
}

std::string capture_word_at(POINT cursor_pt, const std::string& mode, uint64_t click_elapsed_ms) {
    if (is_desktop_or_shell_window(GetForegroundWindow())) return {};

    // Avoid interfering with links, resize handles, sliders, buttons, or creative canvases
    if (is_non_text_action_cursor()) return {};
    if (!is_text_cursor() && is_non_text_control_at(cursor_pt)) return {};

    const bool sentence_mode = (mode == "sentence");

    // UIPI or legacy console guard: use read-only UIA instead of synthetic clicks + Ctrl+C
    if ((is_foreground_elevated() && !is_self_elevated()) ||
        detect_foreground_terminal() == TerminalKind::LegacyConsole) {
        if (!sentence_mode) {
            std::string uia_word = utf::strip_surrounding_punct(
                utf::normalize_pdf_text(try_uia_unit_at(cursor_pt, TextUnit_Word, 80)));
            return is_clean_single_uia_word(uia_word) ? uia_word : std::string();
        }
        std::string sent = utf::normalize_pdf_text(try_uia_unit_at(cursor_pt, TextUnit_Paragraph, 1200));
        if (sent.empty()) {
            sent = utf::normalize_pdf_text(try_uia_unit_at(cursor_pt, TextUnit_Line, 600));
        }
        return sent;
    }

    // Fast path: release Ctrl cleanly (~6ms) and immediately perform crisp word/sentence click + Ctrl+C.
    // Avoids running slow cross-process UIA RangeFromPoint before clicking on Chrome/Electron/Office.
    release_held_modifiers(6);
    SetCursorPos(cursor_pt.x, cursor_pt.y);

    const UINT dbl_ms = GetDoubleClickTime();
    const uint64_t dbl_window = (dbl_ms > 80) ? static_cast<uint64_t>(dbl_ms - 60) : 350;
    const bool within_dbl = (click_elapsed_ms > 0 && click_elapsed_ms < dbl_window);

    auto send_clicks = [&](int n) {
        for (int i = 0; i < n; ++i) {
            INPUT click[2] = {};
            click[0].type = INPUT_MOUSE;
            click[0].mi.dwFlags = MOUSEEVENTF_LEFTDOWN;
            click[1].type = INPUT_MOUSE;
            click[1].mi.dwFlags = MOUSEEVENTF_LEFTUP;
            SendInput(2, click, sizeof(INPUT));
            if (i + 1 < n) {
                std::this_thread::sleep_for(std::chrono::milliseconds(10));
            }
        }
    };

    // Universal fast path: 1 click completes double-click when within double-click window (~50ms total).
    int num_clicks = sentence_mode ? (within_dbl ? 2 : 3) : (within_dbl ? 1 : 2);
    send_clicks(num_clicks);
    std::this_thread::sleep_for(std::chrono::milliseconds(40));

    std::string text = try_clipboard_fallback();

    // Universal retry: if an app did not pair Ctrl+Click with a plain click, send one clean double/triple click.
    if (text.empty() && within_dbl) {
        SetCursorPos(cursor_pt.x, cursor_pt.y);
        send_clicks(sentence_mode ? 3 : 2);
        std::this_thread::sleep_for(std::chrono::milliseconds(45));
        text = try_clipboard_fallback();
    }

    if (!sentence_mode) {
        // Guard against apps (e.g. Word) where Ctrl+Click selected a whole sentence:
        // re-try UIA TextUnit_Word now that clicking focused the text container.
        if (text.empty() || looks_like_multiword_sentence(text)) {
            std::string uia_word = utf::strip_surrounding_punct(
                utf::normalize_pdf_text(try_uia_unit_at(cursor_pt, TextUnit_Word, 80)));
            if (is_clean_single_uia_word(uia_word)) {
                return uia_word;
            }
        }
        return text;
    }

    if (text.empty()) {
        std::string uia_sent = utf::normalize_pdf_text(try_uia_unit_at(cursor_pt, TextUnit_Paragraph, 1200));
        if (uia_sent.empty()) {
            uia_sent = utf::normalize_pdf_text(try_uia_unit_at(cursor_pt, TextUnit_Line, 600));
        }
        if (!uia_sent.empty()) return uia_sent;
    }
    return text;
}

void warm_up() {
    uia_worker().warm_up_async();
}

void shutdown() {
    uia_worker().shutdown();
}

} // namespace selection
