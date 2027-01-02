#pragma once
#include "types.h"
#include <functional>
#include <gtk/gtk.h>
#include <string>

class WebViewWindow {
public:
    using MessageHandler = std::function<void(const std::string& json_str)>;
    using CloseHandler   = std::function<void()>;
    using IdleTrimHandler = std::function<void()>;

    WebViewWindow() = default;
    ~WebViewWindow();

    WebViewWindow(const WebViewWindow&) = delete;
    WebViewWindow& operator=(const WebViewWindow&) = delete;

    // Must be called once before creating windows to bind custom winkup://local/ URI scheme
    static void init_shared_context(const std::string& ui_dir);

    bool create_popup(MessageHandler on_msg, bool acrylic = true, IdleTrimHandler on_idle_trim = nullptr);
    bool create_console(MessageHandler on_msg, CloseHandler on_close, bool acrylic = true);
    void destroy();

    void mark_page_ready();
    void post_json(const std::string& json_str);

    // Popup lifecycle & geometry
    void show_popup_near(ScreenPoint pt, int logical_w, int logical_h);
    void resize_popup(int logical_w, int logical_h);
    void hide();
    void show_and_focus();
    void focus_for_input();
    void begin_drag();
    void apply_backdrop(bool dark, bool acrylic);

    bool is_created() const { return window_ != nullptr; }
    bool is_visible() const;
    bool is_active() const { return is_visible() || pending_show_; }
    GtkWindow* gtk_window() const { return window_ ? GTK_WINDOW(window_) : nullptr; }
    void get_geometry(int& x, int& y, int& w, int& h) const;

private:
    void init_webview(const std::string& page, bool acrylic);
    void compute_popup_rect(ScreenPoint anchor, int w, int h, bool lock_side, int& out_x, int& out_y);
    void cancel_idle_trim_timer();
    static std::string escape_js_string(const std::string& s);

    static gboolean on_delete_event(GtkWidget* w, GdkEvent* ev, gpointer data);
    static gboolean on_window_draw(GtkWidget* w, cairo_t* cr, gpointer data);
    static gboolean on_context_menu(GtkWidget* wv, gpointer menu, GdkEvent* ev, gpointer hit, gpointer data);
    static void on_script_message(gpointer ucm, gpointer js_result, gpointer data);
    static gboolean on_idle_trim_timeout(gpointer data);

    GtkWidget* window_ = nullptr;
    GtkWidget* webview_ = nullptr;
    bool is_popup_ = false;
    bool ready_ = false;
    bool pending_show_ = false;
    bool dark_ = false;
    bool acrylic_ = true;
    bool composited_ = false;
    bool open_above_ = true;
    ScreenPoint last_anchor_{0, 0};
    int cur_x_ = 0, cur_y_ = 0, cur_w_ = 372, cur_h_ = 280;
    guint idle_trim_timer_ = 0;

    std::string pending_msg_;
    MessageHandler on_msg_;
    CloseHandler on_close_;
    IdleTrimHandler on_idle_trim_;
};
