#include "webview_host.h"
#include "utf_util.h"
#include "resource.h"
#include <dwmapi.h>
#include <atomic>
#include <cstdlib>
#include <thread>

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

void WebViewWindow::destroy() {
    stop_vsync_bloom();
    ready_ = false;
    if (webview_ && msg_token_.value != 0) {
        webview_->remove_WebMessageReceived(msg_token_);
        msg_token_.value = 0;
    }
    if (controller_) {
        controller_->Close();
        controller_.Reset();
    }
    webview_.Reset();
    if (hwnd_) {
        HWND h = hwnd_;
        hwnd_ = nullptr;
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
        case WM_APP_VSYNC_TICK:
            if (is_popup_ && animating_.load()) {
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
                SetWindowPos(hwnd_, HWND_TOPMOST, cur_x, cur_y, cur_w, cur_h,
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
                // If WebView2 is still cold-initializing (Ultra-Light mode), defer fallback timer until ready
                if (!ready_) {
                    SetTimer(hwnd_, 98, 120, nullptr);
                    return 0;
                }
                // Safety fallback if no resize message arrived within 120ms
                KillTimer(hwnd_, 98);
                if (pending_noanim_show_.load()) {
                    pending_noanim_show_.store(false);
                    SetWindowPos(hwnd_, HWND_TOPMOST, pending_x_, pending_y_, pending_w_, pending_h_,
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
                    SetWindowPos(hwnd_, HWND_TOPMOST, anim_start_x_, anim_start_y_, anim_start_w_, anim_start_h_,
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
            if (!animating_.load()) {
                sync_bounds();
                if (!is_popup_) {
                    if (controller_) controller_->NotifyParentWindowPositionChanged();
                    InvalidateRect(hwnd_, nullptr, FALSE);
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
    is_popup_ = true;
    on_msg_ = std::move(on_msg);

    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.style = CS_HREDRAW | CS_VREDRAW;
    wc.lpfnWndProc = WebViewWindow::wnd_proc;
    wc.hInstance = hInst;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.hbrBackground = nullptr;
    wc.hIcon = static_cast<HICON>(LoadImageW(hInst, MAKEINTRESOURCEW(IDI_APP_ICON), IMAGE_ICON,
        GetSystemMetrics(SM_CXICON), GetSystemMetrics(SM_CYICON), LR_DEFAULTCOLOR));
    wc.hIconSm = static_cast<HICON>(LoadImageW(hInst, MAKEINTRESOURCEW(IDI_APP_ICON), IMAGE_ICON,
        GetSystemMetrics(SM_CXSMICON), GetSystemMetrics(SM_CYSMICON), LR_DEFAULTCOLOR));
    wc.lpszClassName = L"WinkUpPopupClass";
    RegisterClassExW(&wc);

    hwnd_ = CreateWindowExW(
        WS_EX_TOOLWINDOW | WS_EX_TOPMOST | WS_EX_NOACTIVATE,
        L"WinkUpPopupClass", L"WinkUp",
        WS_POPUP,
        -2000, -2000, 372, 280,
        nullptr, nullptr, hInst, this
    );
    if (!hwnd_) return false;

    apply_backdrop(is_system_dark_mode(), acrylic);
    init_webview(ui_dir, user_data_dir, L"popup.html");
    return true;
}

bool WebViewWindow::create_console(HINSTANCE hInst, const std::wstring& ui_dir,
                                   const std::wstring& user_data_dir, MessageHandler on_msg,
                                   CloseHandler on_close, bool acrylic) {
    if (hwnd_) {
        show_and_focus();
        return true;
    }
    is_popup_ = false;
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
        GetSystemMetrics(SM_CXICON), GetSystemMetrics(SM_CYICON), LR_DEFAULTCOLOR));
    wc.hIconSm = static_cast<HICON>(LoadImageW(hInst, MAKEINTRESOURCEW(IDI_APP_ICON), IMAGE_ICON,
        GetSystemMetrics(SM_CXSMICON), GetSystemMetrics(SM_CYSMICON), LR_DEFAULTCOLOR));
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

    hwnd_ = CreateWindowExW(
        0,
        L"WinkUpConsoleClass", L"WinkUp 控制台",
        WS_OVERLAPPEDWINDOW,
        x, y, w, h,
        nullptr, nullptr, hInst, this
    );
    if (!hwnd_) return false;

    apply_backdrop(is_system_dark_mode(), acrylic);
    ShowWindow(hwnd_, SW_SHOW);
    UpdateWindow(hwnd_);
    init_webview(ui_dir, user_data_dir, L"console.html");
    return true;
}

void WebViewWindow::apply_backdrop(bool dark, bool acrylic) {
    if (!hwnd_) return;
    dark_ = dark;
    acrylic_ = acrylic;
    BOOL use_dark = dark ? TRUE : FALSE;
    DwmSetWindowAttribute(hwnd_, 20 /* DWMWA_USE_IMMERSIVE_DARK_MODE */, &use_dark, sizeof(use_dark));

    DWORD corner = 2; // DWMWCP_ROUND
    DwmSetWindowAttribute(hwnd_, 33 /* DWMWA_WINDOW_CORNER_PREFERENCE */, &corner, sizeof(corner));

    // Extend glass frame into entire client area so per-pixel alpha exposes live Acrylic blur
    MARGINS margins = {-1, -1, -1, -1};
    DwmExtendFrameIntoClientArea(hwnd_, &margins);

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
            fnSetWCA(hwnd_, &data);
        }
    } else {
        DWORD backdrop = acrylic ? 2 /* DWMSBT_MAINWINDOW (Mica) */ : 1 /* DWMSBT_NONE */;
        DwmSetWindowAttribute(hwnd_, 38 /* DWMWA_SYSTEMBACKDROP_TYPE */, &backdrop, sizeof(backdrop));
    }
    InvalidateRect(hwnd_, nullptr, FALSE);
}

void WebViewWindow::init_webview(const std::wstring& ui_dir, const std::wstring& user_data_dir, const std::wstring& page) {
    auto* env_cb = new EnvCompletedHandler([this, ui_dir, page](HRESULT hr, ICoreWebView2Environment* env) -> HRESULT {
        if (FAILED(hr) || !env || !hwnd_) return S_OK;
        auto* ctrl_cb = new ControllerCompletedHandler([this, ui_dir, page](HRESULT hr2, ICoreWebView2Controller* ctrl) -> HRESULT {
            if (FAILED(hr2) || !ctrl || !hwnd_) return S_OK;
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

            // Map local ui/ folder to https://winkup.local
            ComPtr<ICoreWebView2_3> wv3;
            if (webview_ && SUCCEEDED(webview_.As(&wv3)) && wv3) {
                wv3->SetVirtualHostNameToFolderMapping(
                    L"winkup.local", ui_dir.c_str(),
                    COREWEBVIEW2_HOST_RESOURCE_ACCESS_KIND_ALLOW);
            }

            // Listen to JS -> C++ messages
            if (webview_) {
                auto* msg_cb = new WebMessageHandler([this](ICoreWebView2*, ICoreWebView2WebMessageReceivedEventArgs* args) -> HRESULT {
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
                controller_->put_IsVisible(TRUE);
                std::wstring url = L"https://winkup.local/" + page;
                webview_->Navigate(url.c_str());
                if (!is_popup_) {
                    ready_ = true;
                    if (!pending_msg_.empty()) {
                        post_json(pending_msg_);
                        pending_msg_.clear();
                    }
                }
            }
            return S_OK;
        });
        env->CreateCoreWebView2Controller(hwnd_, ctrl_cb);
        ctrl_cb->Release();
        return S_OK;
    });

    CreateCoreWebView2EnvironmentWithOptions(nullptr, user_data_dir.c_str(), nullptr, env_cb);
    env_cb->Release();
}

void WebViewWindow::sync_bounds() {
    if (!controller_ || !hwnd_) return;
    RECT rc{};
    GetClientRect(hwnd_, &rc);
    controller_->put_Bounds(rc);
}

void WebViewWindow::mark_page_ready() {
    ready_ = true;
    if (!pending_msg_.empty() && webview_) {
        std::wstring w = utf::to_wide(pending_msg_);
        pending_msg_.clear();
        webview_->PostWebMessageAsJson(w.c_str());
    }
}

void WebViewWindow::post_json(const std::string& json_str) {
    if (!ready_ || !webview_) {
        pending_msg_ = json_str;
        return;
    }
    std::wstring w = utf::to_wide(json_str);
    webview_->PostWebMessageAsJson(w.c_str());
}

double WebViewWindow::dpi_scale() const {
    if (!hwnd_) return 1.0;
    UINT dpi = GetDpiForWindow(hwnd_);
    return dpi > 0 ? (static_cast<double>(dpi) / 96.0) : 1.0;
}

void WebViewWindow::start_vsync_bloom() {
    LARGE_INTEGER freq{}, now{};
    QueryPerformanceFrequency(&freq);
    QueryPerformanceCounter(&now);
    qpc_freq_ = freq.QuadPart > 0 ? freq.QuadPart : 1;
    anim_start_qpc_ = now.QuadPart;

    uint32_t gen = ++anim_gen_;
    animating_.store(true);
    HWND h = hwnd_;

    // Pre-size WebView2 bounds once to the final target size to avoid mid-animation swapchain reallocation
    if (controller_) {
        RECT final_rc{0, 0, anim_target_w_, anim_target_h_};
        controller_->put_Bounds(final_rc);
    }

    std::thread([this, h, gen]() {
        while (animating_.load() && anim_gen_.load() == gen && IsWindow(h)) {
            DwmFlush(); // Lock 1:1 to monitor native VSync (60/120/144/240Hz)
            if (!animating_.load() || anim_gen_.load() != gen) break;
            PostMessageW(h, WM_APP_VSYNC_TICK, 0, 0);
        }
    }).detach();
}

void WebViewWindow::stop_vsync_bloom() {
    animating_.store(false);
    ++anim_gen_;
}

void WebViewWindow::show_popup_near(POINT pt, int logical_w, int logical_h, bool animate) {
    if (!hwnd_ || !IsWindow(hwnd_)) return;
    stop_vsync_bloom();
    last_anchor_ = pt;
    awaiting_bloom_.store(false);
    pending_noanim_show_.store(false);
    reveal_sent_ = false;
    KillTimer(hwnd_, 98);

    // Wake WebView2 renderer immediately (critical when Console is closed and popup is the
    // sole WebView2 controller in the process, preventing Chromium occluded-tab throttling).
    if (controller_) controller_->put_IsVisible(TRUE);

    double s = dpi_scale();
    int w = static_cast<int>(logical_w * s);
    int h = static_cast<int>(logical_h * s);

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

    int y = open_above_ ? (pt.y - h - gap) : (pt.y + gap + static_cast<int>(6 * s));
    if (y < wa.top + pad) y = wa.top + pad;
    if (y + h > wa.bottom - pad) y = wa.bottom - h - pad;

    if (!animate) {
        // Instant show (Geek Mode / animations disabled): show immediately without hiding
        // WebView2 so layout & resize measurements complete immediately even when Console is closed.
        pending_noanim_show_.store(true);
        pending_x_ = x; pending_y_ = y; pending_w_ = w; pending_h_ = h;
        anim_target_x_ = x; anim_target_y_ = y; anim_target_w_ = w; anim_target_h_ = h;
        SetWindowPos(hwnd_, HWND_TOPMOST, x, y, w, h, SWP_NOACTIVATE | SWP_SHOWWINDOW);
        sync_bounds();
        if (controller_) controller_->NotifyParentWindowPositionChanged();
        reveal_sent_ = true;
        post_json("{\"type\":\"reveal\"}");
        SetTimer(hwnd_, 98, 120, nullptr);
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
    anim_target_x_ = x;     anim_target_y_ = y;     anim_target_w_ = w;     anim_target_h_ = h;
    SetTimer(hwnd_, 98, 120, nullptr);
}

void WebViewWindow::resize_popup(int logical_w, int logical_h) {
    if (!hwnd_ || !IsWindow(hwnd_)) return;
    if (!IsWindowVisible(hwnd_) && !pending_noanim_show_.load() && !awaiting_bloom_.load()) return;

    double s = dpi_scale();
    int w = static_cast<int>(logical_w * s);
    int h = static_cast<int>(logical_h * s);

    HMONITOR mon = MonitorFromPoint(last_anchor_, MONITOR_DEFAULTTONEAREST);
    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    GetMonitorInfoW(mon, &mi);
    RECT wa = mi.rcWork;

    int pad = static_cast<int>(12 * s);
    int gap = static_cast<int>(18 * s);

    // Stay on the pre-locked side (open_above_) so the popup does not flip across the cursor
    int max_total_h = (wa.bottom - wa.top) - pad * 2;
    if (h > max_total_h) h = max_total_h;

    int x = last_anchor_.x - w / 2;
    if (x < wa.left + pad) x = wa.left + pad;
    if (x + w > wa.right - pad) x = wa.right - w - pad;

    int y = open_above_ ? (last_anchor_.y - h - gap) : (last_anchor_.y + gap + static_cast<int>(6 * s));
    if (y < wa.top + pad) y = wa.top + pad;
    if (y + h > wa.bottom - pad) y = wa.bottom - h - pad;

    if (pending_noanim_show_.load()) {
        pending_noanim_show_.store(false);
        KillTimer(hwnd_, 98);
        awaiting_bloom_.store(false);
        anim_target_x_ = x; anim_target_y_ = y; anim_target_w_ = w; anim_target_h_ = h;
        SetWindowPos(hwnd_, HWND_TOPMOST, x, y, w, h, SWP_NOACTIVATE | SWP_SHOWWINDOW);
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
        KillTimer(hwnd_, 98);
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
        anim_target_h_ = h;
        anim_dur_ms_ = 620.0;
        SetWindowPos(hwnd_, HWND_TOPMOST, anim_start_x_, anim_start_y_, anim_start_w_, anim_start_h_,
                     SWP_NOACTIVATE | SWP_SHOWWINDOW);
        if (controller_) {
            controller_->put_IsVisible(TRUE);
            controller_->NotifyParentWindowPositionChanged();
        }
        start_vsync_bloom();
        reveal_sent_ = true;
        post_json("{\"type\":\"reveal\"}");
    } else if (animating_.load()) {
        // Phase 2 update arrived mid-bloom: retarget smoothly while keeping the animation running
        anim_target_x_ = x;
        anim_target_y_ = y;
        anim_target_w_ = w;
        anim_target_h_ = h;
        if (controller_) {
            RECT final_rc{0, 0, w, h};
            controller_->put_Bounds(final_rc);
        }
        reveal_sent_ = true;
        post_json("{\"type\":\"reveal\"}");
    } else {
        // Post-bloom height update (e.g. examples arrived): smoothly glide to new size via VSync
        RECT cur_rc{};
        GetWindowRect(hwnd_, &cur_rc);
        int cw = cur_rc.right - cur_rc.left;
        int ch = cur_rc.bottom - cur_rc.top;
        if (std::abs(cw - w) > 2 || std::abs(ch - h) > 2 || std::abs(cur_rc.top - y) > 2) {
            anim_start_x_ = cur_rc.left; anim_start_y_ = cur_rc.top;
            anim_start_w_ = cw;          anim_start_h_ = ch;
            anim_target_x_ = x;          anim_target_y_ = y;
            anim_target_w_ = w;          anim_target_h_ = h;
            anim_dur_ms_ = 220.0;
            start_vsync_bloom();
        } else {
            anim_target_x_ = x; anim_target_y_ = y; anim_target_w_ = w; anim_target_h_ = h;
            SetWindowPos(hwnd_, HWND_TOPMOST, x, y, w, h, SWP_NOACTIVATE);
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
    stop_vsync_bloom();
    if (hwnd_) KillTimer(hwnd_, 98);
    if (is_popup_ && ready_) post_json("{\"type\":\"reset_anim\"}");
    if (controller_) controller_->put_IsVisible(FALSE);
    if (hwnd_) ShowWindow(hwnd_, SW_HIDE);
}

void WebViewWindow::show_and_focus() {
    if (!hwnd_) return;
    ShowWindow(hwnd_, SW_RESTORE);
    SetForegroundWindow(hwnd_);
}

void WebViewWindow::focus_for_input() {
    if (!hwnd_) return;
    SetForegroundWindow(hwnd_);
    if (controller_) controller_->MoveFocus(COREWEBVIEW2_MOVE_FOCUS_REASON_PROGRAMMATIC);
}

void WebViewWindow::begin_drag() {
    if (!hwnd_) return;
    ReleaseCapture();
    SendMessageW(hwnd_, WM_NCLBUTTONDOWN, HTCAPTION, 0);
}
