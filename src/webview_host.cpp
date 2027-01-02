#include "webview_host.h"
#include "utf_util.h"
#include "resource.h"
#include "../third_party/webview2/WebView2EnvironmentOptions.h"
#include <dwmapi.h>
#include <psapi.h>
#include <wrl/implements.h>
#include <atomic>
#include <cstdlib>
#include <thread>
#include <vector>

constexpr UINT WM_APP_VSYNC_TICK = WM_APP + 55;

using Microsoft::WRL::ComPtr;

namespace {

class EnvCompletedHandler : public ICoreWebView2CreateCoreWebView2EnvironmentCompletedHandler {
public:
    using Fn = std::function<HRESULT(HRESULT, ICoreWebView2Environment*)>;
    explicit EnvCompletedHandler(Fn fn) : fn_(std::move(fn)) {}
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override {
        if (riid == __uuidof(IUnknown) || riid == __uuidof(ICoreWebView2CreateCoreWebView2EnvironmentCompletedHandler)) {
            *ppv = this; AddRef(); return S_OK;
        }
        *ppv = nullptr; return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return ++ref_; }
    ULONG STDMETHODCALLTYPE Release() override { ULONG r = --ref_; if (!r) delete this; return r; }
    HRESULT STDMETHODCALLTYPE Invoke(HRESULT res, ICoreWebView2Environment* env) override { return fn_(res, env); }
private:
    std::atomic<ULONG> ref_{1};
    Fn fn_;
};

class ControllerCompletedHandler : public ICoreWebView2CreateCoreWebView2ControllerCompletedHandler {
public:
    using Fn = std::function<HRESULT(HRESULT, ICoreWebView2Controller*)>;
    explicit ControllerCompletedHandler(Fn fn) : fn_(std::move(fn)) {}
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override {
        if (riid == __uuidof(IUnknown) || riid == __uuidof(ICoreWebView2CreateCoreWebView2ControllerCompletedHandler)) {
            *ppv = this; AddRef(); return S_OK;
        }
        *ppv = nullptr; return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return ++ref_; }
    ULONG STDMETHODCALLTYPE Release() override { ULONG r = --ref_; if (!r) delete this; return r; }
    HRESULT STDMETHODCALLTYPE Invoke(HRESULT res, ICoreWebView2Controller* ctrl) override { return fn_(res, ctrl); }
private:
    std::atomic<ULONG> ref_{1};
    Fn fn_;
};

class WebMessageHandler : public ICoreWebView2WebMessageReceivedEventHandler {
public:
    using Fn = std::function<HRESULT(ICoreWebView2*, ICoreWebView2WebMessageReceivedEventArgs*)>;
    explicit WebMessageHandler(Fn fn) : fn_(std::move(fn)) {}
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override {
        if (riid == __uuidof(IUnknown) || riid == __uuidof(ICoreWebView2WebMessageReceivedEventHandler)) {
            *ppv = this; AddRef(); return S_OK;
        }
        *ppv = nullptr; return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return ++ref_; }
    ULONG STDMETHODCALLTYPE Release() override { ULONG r = --ref_; if (!r) delete this; return r; }
    HRESULT STDMETHODCALLTYPE Invoke(ICoreWebView2* sender, ICoreWebView2WebMessageReceivedEventArgs* args) override {
        return fn_(sender, args);
    }
private:
    std::atomic<ULONG> ref_{1};
    Fn fn_;
};

class TrySuspendCompletedHandler : public ICoreWebView2TrySuspendCompletedHandler {
public:
    using Fn = std::function<HRESULT(HRESULT, BOOL)>;
    explicit TrySuspendCompletedHandler(Fn fn) : fn_(std::move(fn)) {}
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override {
        if (riid == __uuidof(IUnknown) || riid == __uuidof(ICoreWebView2TrySuspendCompletedHandler)) {
            *ppv = this; AddRef(); return S_OK;
        }
        *ppv = nullptr; return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return ++ref_; }
    ULONG STDMETHODCALLTYPE Release() override { ULONG r = --ref_; if (!r) delete this; return r; }
    HRESULT STDMETHODCALLTYPE Invoke(HRESULT res, BOOL is_successful) override { return fn_(res, is_successful); }
private:
    std::atomic<ULONG> ref_{1};
    Fn fn_;
};

// Single shared WebView2 environment across Popup & Console (STA UI thread only)
ComPtr<ICoreWebView2Environment> g_shared_env;
bool g_env_creating = false;
std::vector<std::function<void(HRESULT, ICoreWebView2Environment*)>> g_env_waiters;

void notify_env_waiters(HRESULT hr, ICoreWebView2Environment* env) {
    auto waiters = std::move(g_env_waiters);
    g_env_waiters.clear();
    for (auto& w : waiters) {
        if (w) w(hr, env);
    }
}

void request_shared_environment(const std::wstring& user_data_dir,
                                std::function<void(HRESULT, ICoreWebView2Environment*)> cb) {
    if (g_shared_env) {
        cb(S_OK, g_shared_env.Get());
        return;
    }
    g_env_waiters.push_back(std::move(cb));
    if (g_env_creating) return;
    g_env_creating = true;

    auto start_fallback = [user_data_dir]() {
        auto* fb_cb = new EnvCompletedHandler([](HRESULT hr2, ICoreWebView2Environment* env2) -> HRESULT {
            g_env_creating = false;
            if (SUCCEEDED(hr2) && env2) g_shared_env = env2;
            notify_env_waiters(hr2, g_shared_env.Get());
            return S_OK;
        });
        HRESULT hr_fb = CreateCoreWebView2EnvironmentWithOptions(nullptr, user_data_dir.c_str(), nullptr, fb_cb);
        fb_cb->Release();
        if (FAILED(hr_fb)) {
            g_env_creating = false;
            notify_env_waiters(hr_fb, nullptr);
        }
    };

    auto opts = Microsoft::WRL::Make<CoreWebView2EnvironmentOptions>();
    if (opts) {
        opts->put_AdditionalBrowserArguments(
            L"--renderer-process-limit=1 "
            L"--disable-background-networking "
            L"--disable-component-update "
            L"--disable-domain-reliability "
            L"--disable-features=Translate,msSmartScreenProtection,OptimizationHints,MediaRouter,CalculateNativeWinOcclusion "
            L"--disk-cache-size=4194304 "
            L"--media-cache-size=4194304 "
            L"--js-flags=--max-old-space-size=48");
        // Ensure compatibility across all installed Evergreen WebView2 Runtime versions
        opts->put_TargetCompatibleBrowserVersion(L"86.0.616.0");
    }

    auto* env_cb = new EnvCompletedHandler([start_fallback](HRESULT hr, ICoreWebView2Environment* env) -> HRESULT {
        if (SUCCEEDED(hr) && env) {
            g_shared_env = env;
            g_env_creating = false;
            notify_env_waiters(hr, g_shared_env.Get());
            return S_OK;
        }
        // Retry once with default options if custom environment options were rejected
        start_fallback();
        return S_OK;
    });

    HRESULT hr = CreateCoreWebView2EnvironmentWithOptions(
        nullptr, user_data_dir.c_str(), opts.Get(), env_cb);
    env_cb->Release();
    if (FAILED(hr)) {
        start_fallback();
    }
}

void trim_pid_working_set(DWORD pid) {
    if (pid == 0) return;
    HANDLE hp = OpenProcess(PROCESS_SET_QUOTA | PROCESS_QUERY_INFORMATION, FALSE, pid);
    if (!hp) hp = OpenProcess(PROCESS_SET_QUOTA | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!hp) hp = OpenProcess(PROCESS_SET_QUOTA, FALSE, pid);
    if (hp) {
        SetProcessWorkingSetSizeEx(hp, static_cast<SIZE_T>(-1), static_cast<SIZE_T>(-1), 0);
        EmptyWorkingSet(hp);
        CloseHandle(hp);
    }
}

bool is_system_dark_mode() {
    DWORD val = 1, sz = sizeof(val);
    if (RegGetValueW(HKEY_CURRENT_USER,
        L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize",
        L"AppsUseLightTheme", RRF_RT_REG_DWORD, nullptr, &val, &sz) == ERROR_SUCCESS) {
        return val == 0;
    }
    return false;
}

} // namespace

WebViewWindow::~WebViewWindow() {
    destroy();
}

void WebViewWindow::release_shared_environment() {
    g_env_waiters.clear();
    g_env_creating = false;
    g_shared_env.Reset();
}

void WebViewWindow::trim_process_working_sets() {
    HANDLE self = GetCurrentProcess();
    SetProcessWorkingSetSizeEx(self, static_cast<SIZE_T>(-1), static_cast<SIZE_T>(-1), 0);
    EmptyWorkingSet(self);

    if (g_shared_env) {
        ComPtr<ICoreWebView2Environment8> env8;
        if (SUCCEEDED(g_shared_env.As(&env8)) && env8) {
            ComPtr<ICoreWebView2ProcessInfoCollection> infos;
            if (SUCCEEDED(env8->GetProcessInfos(&infos)) && infos) {
                UINT32 count = 0;
                if (SUCCEEDED(infos->get_Count(&count))) {
                    for (UINT32 i = 0; i < count; ++i) {
                        ComPtr<ICoreWebView2ProcessInfo> info;
                        if (SUCCEEDED(infos->GetValueAtIndex(i, &info)) && info) {
                            INT32 pid = 0;
                            if (SUCCEEDED(info->get_ProcessId(&pid)) && pid > 0) {
                                trim_pid_working_set(static_cast<DWORD>(pid));
                            }
                        }
                    }
                }
            }
        }
    }
}

void WebViewWindow::destroy() {
    if (alive_) alive_->store(false);
    stop_vsync_bloom();
    if (bloom_sync_) bloom_sync_->alive.store(false);

    awaiting_bloom_.store(false);
    pending_noanim_show_.store(false);
    ready_ = false;
    suspended_ = false;
    suspending_ = false;
    want_resume_ = false;
    pending_msg_.clear();

    if (webview_ && msg_token_.value != 0) {
        webview_->remove_WebMessageReceived(msg_token_);
        msg_token_.value = 0;
    }
    if (controller_) {
        controller_->Close();
        controller_.Reset();
    }
    webview_.Reset();
    HWND h = hwnd_.exchange(nullptr);
    if (h && IsWindow(h)) {
        DestroyWindow(h);
    }
}

LRESULT CALLBACK WebViewWindow::wnd_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    WebViewWindow* self = nullptr;
    if (msg == WM_NCCREATE) {
        auto* cs = reinterpret_cast<CREATESTRUCTW*>(lp);
        self = static_cast<WebViewWindow*>(cs->lpCreateParams);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
    } else {
        self = reinterpret_cast<WebViewWindow*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    }
    if (self) return self->handle_msg(hwnd, msg, wp, lp);
    return DefWindowProcW(hwnd, msg, wp, lp);
}

LRESULT WebViewWindow::handle_msg(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
        case WM_ERASEBKGND:
            return 1;
        case WM_PAINT: {
            PAINTSTRUCT ps{};
            HDC hdc = BeginPaint(hwnd, &ps);
            if (is_popup_ || acrylic_) {
                // Pure black (0x00000000) exposes native DWM Mica/Acrylic seamlessly during resize
                FillRect(hdc, &ps.rcPaint, static_cast<HBRUSH>(GetStockObject(BLACK_BRUSH)));
            } else {
                // Match console.html --solid-bg exactly when glass is disabled
                COLORREF bg = dark_ ? RGB(25, 25, 29) : RGB(243, 245, 248);
                HBRUSH br = CreateSolidBrush(bg);
                FillRect(hdc, &ps.rcPaint, br);
                DeleteObject(br);
            }
            EndPaint(hwnd, &ps);
            return 0;
        }
        case WM_DPICHANGED:
            if (!is_popup_) {
                const RECT* suggested = reinterpret_cast<const RECT*>(lp);
                if (suggested) {
                    SetWindowPos(hwnd, nullptr,
                                 suggested->left, suggested->top,
                                 suggested->right - suggested->left,
                                 suggested->bottom - suggested->top,
                                 SWP_NOZORDER | SWP_NOACTIVATE);
                }
                sync_bounds();
                if (controller_) controller_->NotifyParentWindowPositionChanged();
                return 0;
            }
            break;
        case WM_APP_VSYNC_TICK:
            if (is_popup_ && bloom_sync_ && bloom_sync_->animating.load()) {
                HWND h = hwnd_.load();
                if (!h) return 0;
                LARGE_INTEGER now{};
                QueryPerformanceCounter(&now);
                double elapsed_ms = static_cast<double>(now.QuadPart - anim_start_qpc_) * 1000.0 / static_cast<double>(qpc_freq_);
                double dur = anim_dur_ms_ > 1.0 ? anim_dur_ms_ : 620.0;
                double t = elapsed_ms >= dur ? 1.0 : (elapsed_ms / dur);
                // Silky Apple multitasking exponential ease-out from cursor
                double inv = 1.0 - t;
                double ease = 1.0 - inv * inv * inv * inv;
                int cur_x = anim_start_x_ + static_cast<int>((anim_target_x_ - anim_start_x_) * ease + 0.5);
                int cur_y = anim_start_y_ + static_cast<int>((anim_target_y_ - anim_start_y_) * ease + 0.5);
                int cur_w = anim_start_w_ + static_cast<int>((anim_target_w_ - anim_start_w_) * ease + 0.5);
                int cur_h = anim_start_h_ + static_cast<int>((anim_target_h_ - anim_start_h_) * ease + 0.5);
                // Skip sync_bounds() mid-animation: avoids WebView2 GPU swapchain reallocation & DOM reflow
                SetWindowPos(h, HWND_TOPMOST, cur_x, cur_y, cur_w, cur_h,
                             SWP_NOACTIVATE | SWP_NOOWNERZORDER);
                if (t >= 1.0) {
                    stop_vsync_bloom();
                    sync_bounds();
                    if (controller_) controller_->NotifyParentWindowPositionChanged();
                    if (!reveal_sent_) {
                        reveal_sent_ = true;
                        post_json("{\"type\":\"reveal\"}");
                    }
                }
            }
            return 0;
        case WM_TIMER:
            if (is_popup_ && wp == 98) {
                HWND h = hwnd_.load();
                if (!h) return 0;
                // If WebView2 is still cold-initializing, defer fallback timer until ready
                if (!ready_) {
                    SetTimer(h, 98, 120, nullptr);
                    return 0;
                }
                // Safety fallback if no resize message arrived within 120ms
                KillTimer(h, 98);
                if (pending_noanim_show_.load()) {
                    pending_noanim_show_.store(false);
                    resume_if_suspended();
                    SetWindowPos(h, HWND_TOPMOST, pending_x_, pending_y_, pending_w_, pending_h_,
                                 SWP_NOACTIVATE | SWP_SHOWWINDOW);
                    sync_bounds();
                    if (controller_) {
                        controller_->put_IsVisible(TRUE);
                        controller_->NotifyParentWindowPositionChanged();
                    }
                    reveal_sent_ = true;
                    post_json("{\"type\":\"reveal\"}");
                } else if (awaiting_bloom_.load()) {
                    awaiting_bloom_.store(false);
                    resume_if_suspended();
                    SetWindowPos(h, HWND_TOPMOST, anim_start_x_, anim_start_y_, anim_start_w_, anim_start_h_,
                                 SWP_NOACTIVATE | SWP_SHOWWINDOW);
                    if (controller_) {
                        controller_->put_IsVisible(TRUE);
                        controller_->NotifyParentWindowPositionChanged();
                    }
                    anim_dur_ms_ = 620.0;
                    start_vsync_bloom();
                    reveal_sent_ = true;
                    post_json("{\"type\":\"reveal\"}");
                }
                return 0;
            }
            break;
        case WM_SIZE:
            if (!bloom_sync_ || !bloom_sync_->animating.load()) {
                sync_bounds();
                if (!is_popup_) {
                    if (controller_) controller_->NotifyParentWindowPositionChanged();
                    InvalidateRect(hwnd, nullptr, FALSE);
                }
            }
            return 0;
        case WM_MOUSEACTIVATE:
            if (is_popup_) return MA_NOACTIVATE;
            break;
        case WM_CLOSE:
            if (is_popup_) {
                hide();
                return 0;
            } else {
                // Ask the user inside the console whether to minimize to tray or fully exit
                if (ready_ && webview_) {
                    post_json("{\"type\":\"confirm_close\"}");
                } else {
                    auto cb = on_close_;
                    destroy();
                    if (cb) cb();
                }
                return 0;
            }
        default:
            break;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

bool WebViewWindow::create_popup(HINSTANCE hInst, const std::wstring& ui_dir,
                                 const std::wstring& user_data_dir, MessageHandler on_msg, bool acrylic) {
    if (is_created()) return true;
    alive_ = std::make_shared<std::atomic<bool>>(true);
    bloom_sync_ = std::make_shared<BloomSync>();
    is_popup_ = true;
    ready_ = false;
    suspended_ = false;
    suspending_ = false;
    want_resume_ = false;
    on_msg_ = std::move(on_msg);

    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.style = CS_HREDRAW | CS_VREDRAW;
    wc.lpfnWndProc = WebViewWindow::wnd_proc;
    wc.hInstance = hInst;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.hbrBackground = nullptr;
    wc.hIcon = static_cast<HICON>(LoadImageW(hInst, MAKEINTRESOURCEW(IDI_APP_ICON), IMAGE_ICON,
        GetSystemMetrics(SM_CXICON), GetSystemMetrics(SM_CYICON), LR_DEFAULTCOLOR | LR_SHARED));
    wc.hIconSm = static_cast<HICON>(LoadImageW(hInst, MAKEINTRESOURCEW(IDI_APP_ICON), IMAGE_ICON,
        GetSystemMetrics(SM_CXSMICON), GetSystemMetrics(SM_CYSMICON), LR_DEFAULTCOLOR | LR_SHARED));
    wc.lpszClassName = L"WinkUpPopupClass";
    RegisterClassExW(&wc);

    HWND h = CreateWindowExW(
        WS_EX_TOOLWINDOW | WS_EX_TOPMOST | WS_EX_NOACTIVATE,
        L"WinkUpPopupClass", L"WinkUp",
        WS_POPUP,
        -2000, -2000, 372, 280,
        nullptr, nullptr, hInst, this
    );
    if (!h) return false;
    hwnd_.store(h);

    apply_backdrop(is_system_dark_mode(), acrylic);
    init_webview(ui_dir, user_data_dir, L"popup.html");
    return true;
}

bool WebViewWindow::create_console(HINSTANCE hInst, const std::wstring& ui_dir,
                                   const std::wstring& user_data_dir, MessageHandler on_msg,
                                   CloseHandler on_close, bool acrylic) {
    if (is_created()) {
        show_and_focus();
        return true;
    }
    alive_ = std::make_shared<std::atomic<bool>>(true);
    bloom_sync_ = std::make_shared<BloomSync>();
    is_popup_ = false;
    ready_ = false;
    suspended_ = false;
    suspending_ = false;
    want_resume_ = false;
    on_msg_ = std::move(on_msg);
    on_close_ = std::move(on_close);

    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.style = 0;
    wc.lpfnWndProc = WebViewWindow::wnd_proc;
    wc.hInstance = hInst;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.hbrBackground = nullptr;
    wc.hIcon = static_cast<HICON>(LoadImageW(hInst, MAKEINTRESOURCEW(IDI_APP_ICON), IMAGE_ICON,
        GetSystemMetrics(SM_CXICON), GetSystemMetrics(SM_CYICON), LR_DEFAULTCOLOR | LR_SHARED));
    wc.hIconSm = static_cast<HICON>(LoadImageW(hInst, MAKEINTRESOURCEW(IDI_APP_ICON), IMAGE_ICON,
        GetSystemMetrics(SM_CXSMICON), GetSystemMetrics(SM_CYSMICON), LR_DEFAULTCOLOR | LR_SHARED));
    wc.lpszClassName = L"WinkUpConsoleClass";
    RegisterClassExW(&wc);

    // Default console size scaled by system DPI (1094x692 logical, 1.58:1 ratio; 1641x1038 at 150% DPI)
    RECT work{};
    SystemParametersInfoW(SPI_GETWORKAREA, 0, &work, 0);
    int workW = work.right - work.left;
    int workH = work.bottom - work.top;
    UINT dpi = GetDpiForSystem();
    if (dpi == 0) dpi = 96;
    int w = MulDiv(1094, static_cast<int>(dpi), 96);
    int h = MulDiv(692, static_cast<int>(dpi), 96);
    if (workW > 0 && workH > 0) {
        int maxW = workW - 48;
        int maxH = workH - 48;
        if (maxW > 0 && maxH > 0 && (w > maxW || h > maxH)) {
            double scaleW = static_cast<double>(maxW) / static_cast<double>(w);
            double scaleH = static_cast<double>(maxH) / static_cast<double>(h);
            double s = (scaleW < scaleH) ? scaleW : scaleH;
            w = static_cast<int>(w * s);
            h = static_cast<int>(h * s);
        }
    }
    int x = work.left + (workW - w) / 2;
    int y = work.top + (workH - h) / 2;

    HWND created = CreateWindowExW(
        0,
        L"WinkUpConsoleClass", L"WinkUp 控制台",
        WS_OVERLAPPEDWINDOW,
        x, y, w, h,
        nullptr, nullptr, hInst, this
    );
    if (!created) return false;
    hwnd_.store(created);

    apply_backdrop(is_system_dark_mode(), acrylic);
    ShowWindow(created, SW_SHOW);
    UpdateWindow(created);
    init_webview(ui_dir, user_data_dir, L"console.html");
    return true;
}

void WebViewWindow::apply_backdrop(bool dark, bool acrylic) {
    HWND h = hwnd_.load();
    if (!h || !IsWindow(h)) return;
    dark_ = dark;
    acrylic_ = acrylic;
    BOOL use_dark = dark ? TRUE : FALSE;
    DwmSetWindowAttribute(h, 20 /* DWMWA_USE_IMMERSIVE_DARK_MODE */, &use_dark, sizeof(use_dark));

    DWORD corner = 2; // DWMWCP_ROUND
    DwmSetWindowAttribute(h, 33 /* DWMWA_WINDOW_CORNER_PREFERENCE */, &corner, sizeof(corner));

    // Extend glass frame into entire client area so per-pixel alpha exposes live Acrylic blur
    MARGINS margins = {-1, -1, -1, -1};
    DwmExtendFrameIntoClientArea(h, &margins);

    if (is_popup_) {
        struct ACCENT_POLICY {
            int AccentState;
            int AccentFlags;
            DWORD GradientColor;
            int AnimationId;
        };
        struct WINDOWCOMPOSITIONATTRIBDATA {
            int Attrib;
            PVOID pvData;
            SIZE_T cbData;
        };
        using pSetWindowCompositionAttribute = BOOL(WINAPI*)(HWND, WINDOWCOMPOSITIONATTRIBDATA*);
        static auto fnSetWCA = reinterpret_cast<pSetWindowCompositionAttribute>(
            GetProcAddress(GetModuleHandleW(L"user32.dll"), "SetWindowCompositionAttribute"));
        if (fnSetWCA) {
            ACCENT_POLICY policy{};
            if (acrylic) {
                // ACCENT_ENABLE_ACRYLICBLURBEHIND (4) with absolute minimum non-zero alpha (0.4%-0.8%)
                // for maximum possible light transmittance on Win11 without black-window fallback.
                policy.AccentState = 4; // ACCENT_ENABLE_ACRYLICBLURBEHIND
                policy.AccentFlags = 2;
                policy.GradientColor = dark ? 0x02141418 : 0x01FFFFFF;
            } else {
                policy.AccentState = 0;
            }
            WINDOWCOMPOSITIONATTRIBDATA data{19 /* WCA_ACCENT_POLICY */, &policy, sizeof(policy)};
            fnSetWCA(h, &data);
        }
    } else {
        DWORD backdrop = acrylic ? 2 /* DWMSBT_MAINWINDOW (Mica) */ : 1 /* DWMSBT_NONE */;
        DwmSetWindowAttribute(h, 38 /* DWMWA_SYSTEMBACKDROP_TYPE */, &backdrop, sizeof(backdrop));
    }
    InvalidateRect(h, nullptr, FALSE);
}

void WebViewWindow::init_webview(const std::wstring& ui_dir, const std::wstring& user_data_dir, const std::wstring& page) {
    auto alive = alive_;
    request_shared_environment(user_data_dir, [this, alive, ui_dir, page](HRESULT hr, ICoreWebView2Environment* env) {
        if (!alive->load()) return;
        HWND h = hwnd_.load();
        if (FAILED(hr) || !env || !h || !IsWindow(h)) return;

        auto* ctrl_cb = new ControllerCompletedHandler([this, alive, ui_dir, page](HRESULT hr2, ICoreWebView2Controller* ctrl) -> HRESULT {
            if (!alive->load()) {
                if (ctrl) ctrl->Close();
                return S_OK;
            }
            HWND cur_h = hwnd_.load();
            if (FAILED(hr2) || !ctrl || !cur_h || !IsWindow(cur_h)) {
                if (ctrl) ctrl->Close();
                return S_OK;
            }
            controller_ = ctrl;
            controller_->get_CoreWebView2(&webview_);

            // Transparent WebView2 background so DWM Acrylic shows through
            ComPtr<ICoreWebView2Controller2> ctrl2;
            if (SUCCEEDED(controller_.As(&ctrl2)) && ctrl2) {
                COREWEBVIEW2_COLOR transparent{0, 0, 0, 0};
                ctrl2->put_DefaultBackgroundColor(transparent);
            }

            // Disable unnecessary browser chrome/context menus for native app feel
            ComPtr<ICoreWebView2Settings> settings;
            if (webview_ && SUCCEEDED(webview_->get_Settings(&settings)) && settings) {
                settings->put_AreDefaultContextMenusEnabled(FALSE);
                settings->put_IsStatusBarEnabled(FALSE);
                settings->put_IsZoomControlEnabled(FALSE);
                settings->put_AreDevToolsEnabled(FALSE);
            }

            // Opt into Chromium low-memory usage target level (WebView2 SDK 1.0.2045+)
            ComPtr<ICoreWebView2_19> wv19;
            if (webview_ && SUCCEEDED(webview_.As(&wv19)) && wv19) {
                wv19->put_MemoryUsageTargetLevel(COREWEBVIEW2_MEMORY_USAGE_TARGET_LEVEL_LOW);
            }

            // Map local ui/ folder to https://winkup.local
            ComPtr<ICoreWebView2_3> wv3;
            if (webview_ && SUCCEEDED(webview_.As(&wv3)) && wv3) {
                wv3->SetVirtualHostNameToFolderMapping(
                    L"winkup.local", ui_dir.c_str(),
                    COREWEBVIEW2_HOST_RESOURCE_ACCESS_KIND_ALLOW);
            }

            // Listen to JS -> C++ messages
            if (webview_) {
                auto* msg_cb = new WebMessageHandler([this, alive](ICoreWebView2*, ICoreWebView2WebMessageReceivedEventArgs* args) -> HRESULT {
                    if (!alive->load()) return S_OK;
                    LPWSTR raw = nullptr;
                    if (SUCCEEDED(args->get_WebMessageAsJson(&raw)) && raw) {
                        std::string s = utf::to_utf8(raw);
                        CoTaskMemFree(raw);
                        if (on_msg_) on_msg_(s);
                    }
                    return S_OK;
                });
                webview_->add_WebMessageReceived(msg_cb, &msg_token_);
                msg_cb->Release();

                sync_bounds();
                // Console is shown immediately; hidden popup stays invisible until show_popup_near
                // (we allow popup.html to load once and fire 'ready', then mark_page_ready immediately sets IsVisible=FALSE if still hidden).
                if (!is_popup_ || is_active()) {
                    controller_->put_IsVisible(TRUE);
                }
                std::wstring url = L"https://winkup.local/" + page;
                webview_->Navigate(url.c_str());
                if (!is_popup_) {
                    ready_ = true;
                    if (!pending_msg_.empty()) {
                        std::string msg_copy = std::move(pending_msg_);
                        pending_msg_.clear();
                        post_json(msg_copy);
                    }
                }
            }
            return S_OK;
        });
        env->CreateCoreWebView2Controller(h, ctrl_cb);
        ctrl_cb->Release();
    });
}

void WebViewWindow::sync_bounds() {
    HWND h = hwnd_.load();
    if (!controller_ || !h || !IsWindow(h)) return;
    RECT rc{};
    GetClientRect(h, &rc);
    controller_->put_Bounds(rc);
}

void WebViewWindow::resume_if_suspended() {
    if (!webview_) return;
    if (suspending_) {
        want_resume_ = true;
        return;
    }
    ComPtr<ICoreWebView2_3> wv3;
    if (SUCCEEDED(webview_.As(&wv3)) && wv3) {
        BOOL is_susp = FALSE;
        if (suspended_ || (SUCCEEDED(wv3->get_IsSuspended(&is_susp)) && is_susp)) {
            wv3->Resume();
            suspended_ = false;
        }
    }
}

void WebViewWindow::suspend_if_hidden() {
    if (!is_popup_ || !ready_ || !webview_) return;
    if (is_active() || (bloom_sync_ && bloom_sync_->animating.load())) return;
    if (suspended_ || suspending_) return;

    if (controller_) controller_->put_IsVisible(FALSE);

    ComPtr<ICoreWebView2_3> wv3;
    if (FAILED(webview_.As(&wv3)) || !wv3) return;

    suspending_ = true;
    want_resume_ = false;
    auto alive = alive_;
    auto* cb = new TrySuspendCompletedHandler([this, alive](HRESULT hr, BOOL is_successful) -> HRESULT {
        if (!alive->load()) return S_OK;
        suspending_ = false;
        if (SUCCEEDED(hr) && is_successful) {
            suspended_ = true;
        }
        // If a lookup woke the popup while TrySuspend was in flight, immediately resume and flush
        if (want_resume_ || is_active()) {
            want_resume_ = false;
            resume_if_suspended();
            if (controller_) controller_->put_IsVisible(TRUE);
            if (!pending_msg_.empty() && webview_) {
                std::wstring w = utf::to_wide(pending_msg_);
                pending_msg_.clear();
                webview_->PostWebMessageAsJson(w.c_str());
            }
            return S_OK;
        }
        trim_process_working_sets();
        return S_OK;
    });

    HRESULT hr = wv3->TrySuspend(cb);
    cb->Release();
    if (FAILED(hr)) {
        suspending_ = false;
    }
}

void WebViewWindow::trim_memory(bool suspend_now) {
    if (suspend_now && is_popup_ && !is_active()) {
        suspend_if_hidden();
    }
    if (webview_) {
        UINT32 bpid = 0;
        if (SUCCEEDED(webview_->get_BrowserProcessId(&bpid)) && bpid > 0) {
            trim_pid_working_set(static_cast<DWORD>(bpid));
        }
    }
    trim_process_working_sets();
}

void WebViewWindow::mark_page_ready() {
    ready_ = true;
    if (!pending_msg_.empty() && webview_) {
        resume_if_suspended();
        if (!suspending_) {
            std::wstring w = utf::to_wide(pending_msg_);
            pending_msg_.clear();
            webview_->PostWebMessageAsJson(w.c_str());
        }
    }
    // Once hidden popup finishes initial load, immediately mark controller invisible
    // so GPU compositor resources can be released and TrySuspend can succeed.
    if (is_popup_ && !is_active() && controller_) {
        controller_->put_IsVisible(FALSE);
    }
}

void WebViewWindow::post_json(const std::string& json_str) {
    if (!ready_ || !webview_) {
        pending_msg_ = json_str;
        return;
    }
    if (suspending_) {
        pending_msg_ = json_str;
        want_resume_ = true;
        return;
    }
    if (suspended_) {
        resume_if_suspended();
    }
    if (!pending_msg_.empty()) {
        std::wstring prev = utf::to_wide(pending_msg_);
        pending_msg_.clear();
        webview_->PostWebMessageAsJson(prev.c_str());
    }
    std::wstring w = utf::to_wide(json_str);
    webview_->PostWebMessageAsJson(w.c_str());
}

double WebViewWindow::dpi_scale() const {
    HWND h = hwnd_.load();
    if (!h) return 1.0;
    UINT dpi = GetDpiForWindow(h);
    return dpi > 0 ? (static_cast<double>(dpi) / 96.0) : 1.0;
}

double WebViewWindow::dpi_scale_for_point(POINT pt) const {
    HMONITOR mon = MonitorFromPoint(pt, MONITOR_DEFAULTTONEAREST);
    if (mon) {
        using GetDpiForMonitorFn = HRESULT(WINAPI*)(HMONITOR, int, UINT*, UINT*);
        static auto fnGetDpiForMonitor = []() -> GetDpiForMonitorFn {
            HMODULE mod = LoadLibraryW(L"Shcore.dll");
            return mod ? reinterpret_cast<GetDpiForMonitorFn>(GetProcAddress(mod, "GetDpiForMonitor")) : nullptr;
        }();
        if (fnGetDpiForMonitor) {
            UINT dx = 96, dy = 96;
            if (SUCCEEDED(fnGetDpiForMonitor(mon, 0 /* MDT_EFFECTIVE_DPI */, &dx, &dy)) && dx > 0) {
                return static_cast<double>(dx) / 96.0;
            }
        }
    }
    HWND h = hwnd_.load();
    if (h && IsWindow(h)) {
        UINT dpi = GetDpiForWindow(h);
        if (dpi > 0) return static_cast<double>(dpi) / 96.0;
    }
    UINT sys_dpi = GetDpiForSystem();
    return sys_dpi > 0 ? (static_cast<double>(sys_dpi) / 96.0) : 1.0;
}

void WebViewWindow::start_vsync_bloom() {
    HWND h = hwnd_.load();
    if (!h || !bloom_sync_) return;

    LARGE_INTEGER freq{}, now{};
    QueryPerformanceFrequency(&freq);
    QueryPerformanceCounter(&now);
    qpc_freq_ = freq.QuadPart > 0 ? freq.QuadPart : 1;
    anim_start_qpc_ = now.QuadPart;

    uint32_t gen = ++bloom_sync_->gen;
    bloom_sync_->animating.store(true);

    // Pre-size WebView2 bounds once to the final target size to avoid mid-animation swapchain reallocation
    if (controller_) {
        RECT final_rc{0, 0, anim_target_w_, anim_target_h_};
        controller_->put_Bounds(final_rc);
    }

    auto sync = bloom_sync_;
    std::thread([sync, h, gen]() {
        while (sync->alive.load() && sync->animating.load() && sync->gen.load() == gen && IsWindow(h)) {
            DwmFlush(); // Lock 1:1 to monitor native VSync (60/120/144/240Hz)
            if (!sync->alive.load() || !sync->animating.load() || sync->gen.load() != gen) break;
            PostMessageW(h, WM_APP_VSYNC_TICK, 0, 0);
        }
    }).detach();
}

void WebViewWindow::stop_vsync_bloom() {
    if (bloom_sync_) {
        bloom_sync_->animating.store(false);
        ++bloom_sync_->gen;
    }
}

void WebViewWindow::show_popup_near(POINT pt, int logical_w, int logical_h, bool animate) {
    HWND h = hwnd_.load();
    if (!h || !IsWindow(h)) return;
    stop_vsync_bloom();
    last_anchor_ = pt;
    awaiting_bloom_.store(false);
    pending_noanim_show_.store(false);
    reveal_sent_ = false;
    KillTimer(h, 98);

    // Resume suspended renderer and wake WebView2 immediately before layout/render
    resume_if_suspended();
    if (controller_) controller_->put_IsVisible(TRUE);

    double s = dpi_scale_for_point(pt);
    int w = static_cast<int>(logical_w * s);
    int hh = static_cast<int>(logical_h * s);

    HMONITOR mon = MonitorFromPoint(pt, MONITOR_DEFAULTTONEAREST);
    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    GetMonitorInfoW(mon, &mi);
    RECT wa = mi.rcWork;

    int pad = static_cast<int>(12 * s);
    int gap = static_cast<int>(18 * s);
    int space_above = pt.y - wa.top - pad - gap;
    int space_below = wa.bottom - pt.y - pad - gap - static_cast<int>(6 * s);

    // Pre-decide and lock which side of the cursor to open on before showing,
    // using the full max popup height (~460 logical px) to avoid flipping sides mid-animation.
    int comfortable_h = static_cast<int>(460 * s);
    open_above_ = (space_above >= comfortable_h) ? true : (space_above >= space_below);

    int x = pt.x - w / 2;
    if (x < wa.left + pad) x = wa.left + pad;
    if (x + w > wa.right - pad) x = wa.right - w - pad;

    int y = open_above_ ? (pt.y - hh - gap) : (pt.y + gap + static_cast<int>(6 * s));
    if (y < wa.top + pad) y = wa.top + pad;
    if (y + hh > wa.bottom - pad) y = wa.bottom - hh - pad;

    if (!animate) {
        // Instant show (Geek Mode / animations disabled): show immediately without hiding
        // WebView2 so layout & resize measurements complete immediately even when Console is closed.
        pending_noanim_show_.store(true);
        pending_x_ = x; pending_y_ = y; pending_w_ = w; pending_h_ = hh;
        anim_target_x_ = x; anim_target_y_ = y; anim_target_w_ = w; anim_target_h_ = hh;
        SetWindowPos(h, HWND_TOPMOST, x, y, w, hh, SWP_NOACTIVATE | SWP_SHOWWINDOW);
        sync_bounds();
        if (controller_) controller_->NotifyParentWindowPositionChanged();
        reveal_sent_ = true;
        post_json("{\"type\":\"reveal\"}");
        SetTimer(h, 98, 120, nullptr);
        return;
    }

    // Defer showing by ~1 frame until resize_popup delivers the measured height,
    // so the cursor-to-card bloom plays once to the final side and size.
    int seed_w = static_cast<int>(28 * s);
    int seed_h = static_cast<int>(20 * s);
    int seed_x = pt.x - seed_w / 2;
    int seed_y = pt.y - seed_h / 2;

    awaiting_bloom_.store(true);
    anim_start_x_ = seed_x; anim_start_y_ = seed_y; anim_start_w_ = seed_w; anim_start_h_ = seed_h;
    anim_target_x_ = x;     anim_target_y_ = y;     anim_target_w_ = w;     anim_target_h_ = hh;
    SetTimer(h, 98, 120, nullptr);
}

void WebViewWindow::resize_popup(int logical_w, int logical_h) {
    HWND h = hwnd_.load();
    if (!h || !IsWindow(h)) return;
    if (!IsWindowVisible(h) && !pending_noanim_show_.load() && !awaiting_bloom_.load()) return;

    double s = dpi_scale_for_point(last_anchor_);
    int w = static_cast<int>(logical_w * s);
    int hh = static_cast<int>(logical_h * s);

    HMONITOR mon = MonitorFromPoint(last_anchor_, MONITOR_DEFAULTTONEAREST);
    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    GetMonitorInfoW(mon, &mi);
    RECT wa = mi.rcWork;

    int pad = static_cast<int>(12 * s);
    int gap = static_cast<int>(18 * s);

    // Stay on the pre-locked side (open_above_) so the popup does not flip across the cursor
    int max_total_h = (wa.bottom - wa.top) - pad * 2;
    if (hh > max_total_h) hh = max_total_h;

    int x = last_anchor_.x - w / 2;
    if (x < wa.left + pad) x = wa.left + pad;
    if (x + w > wa.right - pad) x = wa.right - w - pad;

    int y = open_above_ ? (last_anchor_.y - hh - gap) : (last_anchor_.y + gap + static_cast<int>(6 * s));
    if (y < wa.top + pad) y = wa.top + pad;
    if (y + hh > wa.bottom - pad) y = wa.bottom - hh - pad;

    if (pending_noanim_show_.load()) {
        pending_noanim_show_.store(false);
        KillTimer(h, 98);
        awaiting_bloom_.store(false);
        anim_target_x_ = x; anim_target_y_ = y; anim_target_w_ = w; anim_target_h_ = hh;
        SetWindowPos(h, HWND_TOPMOST, x, y, w, hh, SWP_NOACTIVATE | SWP_SHOWWINDOW);
        sync_bounds();
        if (controller_) {
            controller_->put_IsVisible(TRUE);
            controller_->NotifyParentWindowPositionChanged();
        }
        reveal_sent_ = true;
        post_json("{\"type\":\"reveal\"}");
        return;
    }

    if (awaiting_bloom_.load()) {
        awaiting_bloom_.store(false);
        KillTimer(h, 98);
        stop_vsync_bloom();
        // Expand from the cursor point to the pre-locked side and final size
        int seed_w = static_cast<int>(28 * s);
        int seed_h = static_cast<int>(20 * s);
        anim_start_w_ = seed_w;
        anim_start_h_ = seed_h;
        anim_start_x_ = last_anchor_.x - seed_w / 2;
        anim_start_y_ = last_anchor_.y - seed_h / 2;
        anim_target_x_ = x;
        anim_target_y_ = y;
        anim_target_w_ = w;
        anim_target_h_ = hh;
        anim_dur_ms_ = 620.0;
        SetWindowPos(h, HWND_TOPMOST, anim_start_x_, anim_start_y_, anim_start_w_, anim_start_h_,
                     SWP_NOACTIVATE | SWP_SHOWWINDOW);
        if (controller_) {
            controller_->put_IsVisible(TRUE);
            controller_->NotifyParentWindowPositionChanged();
        }
        start_vsync_bloom();
        reveal_sent_ = true;
        post_json("{\"type\":\"reveal\"}");
    } else if (bloom_sync_ && bloom_sync_->animating.load()) {
        // Phase 2 update arrived mid-bloom: retarget smoothly while keeping the animation running
        anim_target_x_ = x;
        anim_target_y_ = y;
        anim_target_w_ = w;
        anim_target_h_ = hh;
        if (controller_) {
            RECT final_rc{0, 0, w, hh};
            controller_->put_Bounds(final_rc);
        }
        reveal_sent_ = true;
        post_json("{\"type\":\"reveal\"}");
    } else {
        // Post-bloom height update (e.g. examples arrived): smoothly glide to new size via VSync
        RECT cur_rc{};
        GetWindowRect(h, &cur_rc);
        int cw = cur_rc.right - cur_rc.left;
        int ch = cur_rc.bottom - cur_rc.top;
        if (std::abs(cw - w) > 2 || std::abs(ch - hh) > 2 || std::abs(cur_rc.top - y) > 2) {
            anim_start_x_ = cur_rc.left; anim_start_y_ = cur_rc.top;
            anim_start_w_ = cw;          anim_start_h_ = ch;
            anim_target_x_ = x;          anim_target_y_ = y;
            anim_target_w_ = w;          anim_target_h_ = hh;
            anim_dur_ms_ = 220.0;
            start_vsync_bloom();
        } else {
            anim_target_x_ = x; anim_target_y_ = y; anim_target_w_ = w; anim_target_h_ = hh;
            SetWindowPos(h, HWND_TOPMOST, x, y, w, hh, SWP_NOACTIVATE);
            sync_bounds();
            if (controller_) controller_->NotifyParentWindowPositionChanged();
        }
        reveal_sent_ = true;
        post_json("{\"type\":\"reveal\"}");
    }
}

void WebViewWindow::hide() {
    awaiting_bloom_.store(false);
    pending_noanim_show_.store(false);
    reveal_sent_ = false;
    want_resume_ = false;
    stop_vsync_bloom();
    HWND h = hwnd_.load();
    if (h) KillTimer(h, 98);
    if (is_popup_ && ready_ && !suspended_ && !suspending_) {
        post_json("{\"type\":\"reset_anim\"}");
    }
    if (controller_) controller_->put_IsVisible(FALSE);
    if (h) ShowWindow(h, SW_HIDE);
}

void WebViewWindow::show_and_focus() {
    HWND h = hwnd_.load();
    if (!h || !IsWindow(h)) return;
    if (IsIconic(h)) ShowWindow(h, SW_RESTORE);
    else ShowWindow(h, SW_SHOW);
    SetForegroundWindow(h);
}

void WebViewWindow::focus_for_input() {
    HWND h = hwnd_.load();
    if (!h || !IsWindow(h)) return;
    HWND fg = GetForegroundWindow();
    DWORD fg_tid = fg ? GetWindowThreadProcessId(fg, nullptr) : 0;
    DWORD cur_tid = GetCurrentThreadId();
    bool attached = (fg_tid != 0 && fg_tid != cur_tid) && (AttachThreadInput(fg_tid, cur_tid, TRUE) != FALSE);
    BringWindowToTop(h);
    SetForegroundWindow(h);
    SetFocus(h);
    if (controller_) controller_->MoveFocus(COREWEBVIEW2_MOVE_FOCUS_REASON_PROGRAMMATIC);
    if (attached) AttachThreadInput(fg_tid, cur_tid, FALSE);
}

void WebViewWindow::begin_drag() {
    HWND h = hwnd_.load();
    if (!h || !IsWindow(h)) return;
    ReleaseCapture();
    SendMessageW(h, WM_NCLBUTTONDOWN, HTCAPTION, 0);
}
