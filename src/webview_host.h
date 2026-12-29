#pragma once
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <wrl/client.h>
#include "../third_party/webview2/WebView2.h"
#include <functional>
#include <string>
#include <atomic>

class WebViewWindow {
public:
    using MessageHandler = std::function<void(const std::string& json_msg)>;
    using CloseHandler   = std::function<void()>;

    WebViewWindow() = default;
    ~WebViewWindow();

    WebViewWindow(const WebViewWindow&) = delete;
    WebViewWindow& operator=(const WebViewWindow&) = delete;

    bool create_popup(HINSTANCE hInst, const std::wstring& ui_dir, const std::wstring& user_data_dir,
                      MessageHandler on_msg, bool acrylic = true);
    bool create_console(HINSTANCE hInst, const std::wstring& ui_dir, const std::wstring& user_data_dir,
                        MessageHandler on_msg, CloseHandler on_close, bool acrylic = true);

    void destroy();

    HWND hwnd() const { return hwnd_; }
    bool is_created() const { return hwnd_ != nullptr && IsWindow(hwnd_) != FALSE; }
    bool is_visible() const { return hwnd_ && IsWindow(hwnd_) && IsWindowVisible(hwnd_); }
    bool is_active() const {
        return hwnd_ && IsWindow(hwnd_) &&
               (IsWindowVisible(hwnd_) || awaiting_bloom_.load() || pending_noanim_show_.load());
    }

    void post_json(const std::string& json_str);
    void mark_page_ready();
    void show_popup_near(POINT pt, int width, int height, bool animate = true);
    void resize_popup(int width, int height);
    void hide();
    void show_and_focus();
    void focus_for_input();
    void apply_backdrop(bool dark, bool acrylic);
    void begin_drag();

private:
    static LRESULT CALLBACK wnd_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp);
    LRESULT handle_msg(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp);
    void init_webview(const std::wstring& ui_dir, const std::wstring& user_data_dir, const std::wstring& page);
    void sync_bounds();
    double dpi_scale() const;
    void start_vsync_bloom();
    void stop_vsync_bloom();

    HWND hwnd_ = nullptr;
    bool is_popup_ = false;
    bool dark_ = false;
    bool acrylic_ = true;
    bool ready_ = false;
    std::atomic<bool> awaiting_bloom_{false};
    std::atomic<bool> pending_noanim_show_{false};
    bool reveal_sent_ = false;
    bool open_above_ = true;
    std::atomic<bool> animating_{false};
    std::atomic<uint32_t> anim_gen_{0};
    POINT last_anchor_ = {0, 0};

    // Fallback geometry for animation-disabled instant show
    int pending_x_ = 0, pending_y_ = 0, pending_w_ = 0, pending_h_ = 0;

    // Whole-window capsule-to-card bloom animation state (QPC + DwmFlush VSync)
    int anim_start_x_ = 0, anim_start_y_ = 0, anim_start_w_ = 0, anim_start_h_ = 0;
    int anim_target_x_ = 0, anim_target_y_ = 0, anim_target_w_ = 0, anim_target_h_ = 0;
    int64_t anim_start_qpc_ = 0;
    int64_t qpc_freq_ = 1;
    double anim_dur_ms_ = 620.0;
    std::string pending_msg_;

    Microsoft::WRL::ComPtr<ICoreWebView2Controller> controller_;
    Microsoft::WRL::ComPtr<ICoreWebView2> webview_;
    EventRegistrationToken msg_token_{};

    MessageHandler on_msg_;
    CloseHandler on_close_;
};
