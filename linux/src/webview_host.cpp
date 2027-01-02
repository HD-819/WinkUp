#include "webview_host.h"
#include "utf_util.h"
#include <cairo/cairo.h>
#include <webkit2/webkit2.h>
#include <algorithm>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <malloc.h>
#include <vector>

namespace fs = std::filesystem;

namespace {

WebKitWebContext* g_shared_ctx = nullptr;
std::string g_ui_root;

const char* mime_for_ext(const std::string& ext_lower) {
    if (ext_lower == ".html" || ext_lower == ".htm") return "text/html; charset=utf-8";
    if (ext_lower == ".js" || ext_lower == ".mjs")   return "application/javascript; charset=utf-8";
    if (ext_lower == ".css")                         return "text/css; charset=utf-8";
    if (ext_lower == ".png")                         return "image/png";
    if (ext_lower == ".svg")                         return "image/svg+xml";
    if (ext_lower == ".jpg" || ext_lower == ".jpeg") return "image/jpeg";
    if (ext_lower == ".ico")                         return "image/x-icon";
    if (ext_lower == ".json")                        return "application/json; charset=utf-8";
    if (ext_lower == ".woff2")                       return "font/woff2";
    return "application/octet-stream";
}

void on_winkup_uri_scheme(WebKitURISchemeRequest* request, gpointer) {
    const char* raw_path = webkit_uri_scheme_request_get_path(request);
    std::string rel = raw_path ? raw_path : "";
    // Strip query string / fragment
    size_t qpos = rel.find_first_of("?#");
    if (qpos != std::string::npos) rel.resize(qpos);
    while (!rel.empty() && rel.front() == '/') rel.erase(rel.begin());
    if (rel.empty()) rel = "console.html";

    // Strict path traversal rejection
    if (rel.find("..") != std::string::npos) {
        GError* err = g_error_new_literal(g_quark_from_static_string("winkup-uri"), 403, "Forbidden path");
        webkit_uri_scheme_request_finish_error(request, err);
        g_error_free(err);
        return;
    }

    std::error_code ec;
    fs::path root_canon = fs::weakly_canonical(g_ui_root, ec);
    fs::path full_canon = fs::weakly_canonical(root_canon / rel, ec);
    std::string root_str = root_canon.string();
    std::string full_str = full_canon.string();
    if (!root_str.empty() && root_str.back() != '/') root_str.push_back('/');

    if (ec || full_str.rfind(root_str, 0) != 0 || !fs::is_regular_file(full_canon, ec)) {
        GError* err = g_error_new(g_quark_from_static_string("winkup-uri"), 404, "Not found: %s", rel.c_str());
        webkit_uri_scheme_request_finish_error(request, err);
        g_error_free(err);
        return;
    }

    std::ifstream in(full_canon, std::ios::binary);
    if (!in.is_open()) {
        GError* err = g_error_new_literal(g_quark_from_static_string("winkup-uri"), 500, "Failed to open file");
        webkit_uri_scheme_request_finish_error(request, err);
        g_error_free(err);
        return;
    }
    std::string content((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    in.close();

    GBytes* bytes = g_bytes_new(content.data(), content.size());
    GInputStream* stream = g_memory_input_stream_new_from_bytes(bytes);
    const char* mime = mime_for_ext(utf::to_lower(full_canon.extension().string()));
    webkit_uri_scheme_request_finish(request, stream, static_cast<gint64>(content.size()), mime);
    g_object_unref(stream);
    g_bytes_unref(bytes);
}

// Bridges window.chrome.webview <-> window.webkit.messageHandlers.winkup so shared ui/*.html
// works identically on WebKitGTK whether using WebView2 API or window.__winkupReceive.
const char* kBridgeScript = R"JS(
(function() {
  if (!window.chrome) window.chrome = {};
  if (!window.chrome.webview) {
    var _listeners = [];
    window.__winkupBridgeDispatch = function(data) {
      var ev = { data: data };
      for (var i = 0; i < _listeners.length; i++) {
        try { _listeners[i](ev); } catch (e) {}
      }
    };
    window.chrome.webview = {
      postMessage: function(obj) {
        if (window.webkit && window.webkit.messageHandlers && window.webkit.messageHandlers.winkup) {
          var payload = (typeof obj === 'string') ? obj : JSON.stringify(obj);
          window.webkit.messageHandlers.winkup.postMessage(payload);
        }
      },
      addEventListener: function(type, fn) {
        if (type === 'message' && typeof fn === 'function') _listeners.push(fn);
      },
      removeEventListener: function(type, fn) {
        var idx = _listeners.indexOf(fn);
        if (idx >= 0) _listeners.splice(idx, 1);
      }
    };
  }
})();
)JS";

// On Linux without Win11 DWM Acrylic/Mica blur-behind, the 4%-alpha Windows glass tokens would
// look nearly transparent. Provide crisp high-legibility frosted surfaces on Linux while keeping
// user personalization inline styles (--bg, --text, etc.) completely overrideable.
const char* kLinuxPopupCss = R"CSS(
:root {
  --bg: rgba(248, 250, 253, 0.93);
  --border: rgba(18, 24, 38, 0.14);
}
@media (prefers-color-scheme: dark) {
  :root:not([data-theme="light"]) {
    --bg: rgba(26, 27, 34, 0.94);
    --border: rgba(255, 255, 255, 0.16);
  }
}
:root[data-theme="dark"] {
  --bg: rgba(26, 27, 34, 0.94);
  --border: rgba(255, 255, 255, 0.16);
}
)CSS";

const char* kLinuxConsoleCss = R"CSS(
:root {
  --bg: #f3f5f8;
  --sidebar: #e9ecf2;
  --card: #ffffff;
  --card-strong: #f6f8fb;
  --input-bg: #ffffff;
}
@media (prefers-color-scheme: dark) {
  :root:not([data-theme="light"]) {
    --bg: #19191d;
    --sidebar: #202026;
    --card: #27272e;
    --card-strong: #30303a;
    --input-bg: #1f1f25;
  }
}
:root[data-theme="dark"] {
  --bg: #19191d;
  --sidebar: #202026;
  --card: #27272e;
  --card-strong: #30303a;
  --input-bg: #1f1f25;
}
)CSS";

} // namespace

void WebViewWindow::init_shared_context(const std::string& ui_dir) {
    if (g_shared_ctx) return;
    g_ui_root = ui_dir;
    g_shared_ctx = webkit_web_context_new();
    // Minimal RAM footprint: disable disk/memory page caches
    webkit_web_context_set_cache_model(g_shared_ctx, WEBKIT_CACHE_MODEL_DOCUMENT_VIEWER);
    webkit_web_context_register_uri_scheme(g_shared_ctx, "winkup", on_winkup_uri_scheme, nullptr, nullptr);
    if (WebKitSecurityManager* sec = webkit_web_context_get_security_manager(g_shared_ctx)) {
        webkit_security_manager_register_uri_scheme_as_secure(sec, "winkup");
        webkit_security_manager_register_uri_scheme_as_cors_enabled(sec, "winkup");
    }
}

WebViewWindow::~WebViewWindow() {
    destroy();
}

void WebViewWindow::cancel_idle_trim_timer() {
    if (idle_trim_timer_ != 0) {
        g_source_remove(idle_trim_timer_);
        idle_trim_timer_ = 0;
    }
}

void WebViewWindow::destroy() {
    cancel_idle_trim_timer();
    ready_ = false;
    pending_show_ = false;
    pending_msg_.clear();
    if (window_) {
        GtkWidget* w = window_;
        window_ = nullptr;
        webview_ = nullptr;
        gtk_widget_destroy(w);
        ::malloc_trim(0);
    }
}

bool WebViewWindow::is_visible() const {
    return window_ != nullptr && gtk_widget_get_visible(window_) != FALSE;
}

void WebViewWindow::get_geometry(int& x, int& y, int& w, int& h) const {
    if (window_ && gtk_widget_get_visible(window_)) {
        gint gx = 0, gy = 0, gw = 0, gh = 0;
        gtk_window_get_position(GTK_WINDOW(window_), &gx, &gy);
        gtk_window_get_size(GTK_WINDOW(window_), &gw, &gh);
        x = gx; y = gy; w = gw; h = gh;
    } else {
        x = cur_x_; y = cur_y_; w = cur_w_; h = cur_h_;
    }
}

std::string WebViewWindow::escape_js_string(const std::string& s) {
    std::string out;
    out.reserve(s.size() + 32);
    for (size_t i = 0; i < s.size(); ++i) {
        unsigned char c = static_cast<unsigned char>(s[i]);
        switch (c) {
            case '\\': out += "\\\\"; break;
            case '\'': out += "\\'";  break;
            case '\n': out += "\\n";  break;
            case '\r': out += "\\r";  break;
            case '<':  out += "\\u003c"; break;
            default:
                // Escape UTF-8 U+2028 (E2 80 A8) and U+2029 (E2 80 A9)
                if (c == 0xE2 && i + 2 < s.size() &&
                    static_cast<unsigned char>(s[i + 1]) == 0x80 &&
                    (static_cast<unsigned char>(s[i + 2]) == 0xA8 ||
                     static_cast<unsigned char>(s[i + 2]) == 0xA9)) {
                    out += (static_cast<unsigned char>(s[i + 2]) == 0xA8) ? "\\u2028" : "\\u2029";
                    i += 2;
                } else {
                    out.push_back(static_cast<char>(c));
                }
                break;
        }
    }
    return out;
}

gboolean WebViewWindow::on_delete_event(GtkWidget*, GdkEvent*, gpointer data) {
    auto* self = static_cast<WebViewWindow*>(data);
    if (!self) return FALSE;
    if (self->is_popup_) {
        self->hide();
        return TRUE;
    }
    if (self->ready_ && self->webview_) {
        self->post_json("{\"type\":\"confirm_close\"}");
        return TRUE;
    }
    auto cb = self->on_close_;
    self->destroy();
    if (cb) cb();
    return TRUE;
}

gboolean WebViewWindow::on_window_draw(GtkWidget*, cairo_t* cr, gpointer data) {
    auto* self = static_cast<WebViewWindow*>(data);
    if (!self || !self->composited_) return FALSE;
    cairo_save(cr);
    cairo_set_operator(cr, CAIRO_OPERATOR_SOURCE);
    if (self->is_popup_ && self->acrylic_) {
        cairo_set_source_rgba(cr, 0.0, 0.0, 0.0, 0.0);
    } else if (self->dark_) {
        cairo_set_source_rgb(cr, 25.0 / 255.0, 25.0 / 255.0, 29.0 / 255.0);
    } else {
        cairo_set_source_rgb(cr, 243.0 / 255.0, 245.0 / 255.0, 248.0 / 255.0);
    }
    cairo_paint(cr);
    cairo_restore(cr);
    return FALSE;
}

gboolean WebViewWindow::on_context_menu(GtkWidget*, gpointer, GdkEvent*, gpointer hit_ptr, gpointer) {
    auto* hit = static_cast<WebKitHitTestResult*>(hit_ptr);
    if (hit && webkit_hit_test_result_context_is_editable(hit)) {
        return FALSE; // Allow standard Cut/Copy/Paste in text inputs
    }
    return TRUE; // Suppress browser context menu elsewhere
}

void WebViewWindow::on_script_message(gpointer, gpointer js_result_ptr, gpointer data) {
    auto* self = static_cast<WebViewWindow*>(data);
    auto* js_result = static_cast<WebKitJavascriptResult*>(js_result_ptr);
    if (!self || !js_result) return;
    JSCValue* val = webkit_javascript_result_get_js_value(js_result);
    if (!val) return;

    gchar* str = nullptr;
    if (jsc_value_is_string(val)) {
        str = jsc_value_to_string(val);
    } else {
        str = jsc_value_to_json(val, 0);
    }
    if (str) {
        std::string payload(str);
        g_free(str);
        if (self->on_msg_) self->on_msg_(payload);
    }
}

gboolean WebViewWindow::on_idle_trim_timeout(gpointer data) {
    auto* self = static_cast<WebViewWindow*>(data);
    if (!self) return G_SOURCE_REMOVE;
    self->idle_trim_timer_ = 0;
    if (!self->is_visible()) {
        if (self->ready_ && self->webview_) {
            self->post_json("{\"type\":\"reset_anim\"}");
        }
        if (self->on_idle_trim_) self->on_idle_trim_();
        ::malloc_trim(0);
    }
    return G_SOURCE_REMOVE;
}

void WebViewWindow::init_webview(const std::string& page, bool acrylic) {
    if (!g_shared_ctx) init_shared_context(utf::ui_dir().string());

    WebKitUserContentManager* ucm = webkit_user_content_manager_new();
    webkit_user_content_manager_register_script_message_handler(ucm, "winkup");
    g_signal_connect(ucm, "script-message-received::winkup", G_CALLBACK(on_script_message), this);

    WebKitUserScript* bridge = webkit_user_script_new(
        kBridgeScript,
        WEBKIT_USER_CONTENT_INJECT_TOP_FRAME,
        WEBKIT_USER_SCRIPT_INJECT_AT_DOCUMENT_START,
        nullptr, nullptr);
    webkit_user_content_manager_add_script(ucm, bridge);
    webkit_user_script_unref(bridge);

    WebKitUserStyleSheet* style = webkit_user_style_sheet_new(
        is_popup_ ? kLinuxPopupCss : kLinuxConsoleCss,
        WEBKIT_USER_CONTENT_INJECT_TOP_FRAME,
        WEBKIT_USER_STYLE_LEVEL_AUTHOR,
        nullptr, nullptr);
    webkit_user_content_manager_add_style_sheet(ucm, style);
    webkit_user_style_sheet_unref(style);

    webview_ = GTK_WIDGET(g_object_new(
        WEBKIT_TYPE_WEB_VIEW,
        "web-context", g_shared_ctx,
        "user-content-manager", ucm,
        nullptr));
    g_object_unref(ucm);

    WebKitSettings* settings = webkit_web_view_get_settings(WEBKIT_WEB_VIEW(webview_));
    if (settings) {
        webkit_settings_set_enable_javascript(settings, TRUE);
        webkit_settings_set_enable_developer_extras(settings, FALSE);
        webkit_settings_set_enable_page_cache(settings, FALSE);
        webkit_settings_set_media_playback_requires_user_gesture(settings, FALSE);
        webkit_settings_set_enable_smooth_scrolling(settings, TRUE);
    }

    g_signal_connect(webview_, "context-menu", G_CALLBACK(on_context_menu), this);

    apply_backdrop(dark_, acrylic);
    gtk_container_add(GTK_CONTAINER(window_), webview_);

    std::string uri = "winkup://local/" + page;
    webkit_web_view_load_uri(WEBKIT_WEB_VIEW(webview_), uri.c_str());

    if (!is_popup_) {
        ready_ = true;
        if (!pending_msg_.empty()) {
            std::string msg = std::move(pending_msg_);
            pending_msg_.clear();
            post_json(msg);
        }
    }
}

bool WebViewWindow::create_popup(MessageHandler on_msg, bool acrylic, IdleTrimHandler on_idle_trim) {
    if (window_) return true;
    is_popup_ = true;
    on_msg_ = std::move(on_msg);
    on_idle_trim_ = std::move(on_idle_trim);

    window_ = gtk_window_new(GTK_WINDOW_TOPLEVEL);
    gtk_window_set_title(GTK_WINDOW(window_), "WinkUp");
    gtk_window_set_decorated(GTK_WINDOW(window_), FALSE);
    gtk_window_set_skip_taskbar_hint(GTK_WINDOW(window_), TRUE);
    gtk_window_set_skip_pager_hint(GTK_WINDOW(window_), TRUE);
    gtk_window_set_keep_above(GTK_WINDOW(window_), TRUE);
    gtk_window_set_accept_focus(GTK_WINDOW(window_), FALSE);
    gtk_window_set_type_hint(GTK_WINDOW(window_), GDK_WINDOW_TYPE_HINT_UTILITY);
    gtk_window_set_resizable(GTK_WINDOW(window_), FALSE);
    gtk_window_set_default_size(GTK_WINDOW(window_), 372, 280);

    GdkScreen* screen = gtk_widget_get_screen(window_);
    composited_ = screen && gdk_screen_is_composited(screen) != FALSE;
    if (composited_) {
        if (GdkVisual* visual = gdk_screen_get_rgba_visual(screen)) {
            gtk_widget_set_visual(window_, visual);
            gtk_widget_set_app_paintable(window_, TRUE);
        }
    }

    g_signal_connect(window_, "delete-event", G_CALLBACK(on_delete_event), this);
    g_signal_connect(window_, "draw", G_CALLBACK(on_window_draw), this);

    init_webview("popup.html", acrylic);
    gtk_widget_show(webview_);
    // Keep popup window hidden until first lookup
    gtk_widget_hide(window_);
    return true;
}

bool WebViewWindow::create_console(MessageHandler on_msg, CloseHandler on_close, bool acrylic) {
    if (window_) {
        show_and_focus();
        return true;
    }
    is_popup_ = false;
    on_msg_ = std::move(on_msg);
    on_close_ = std::move(on_close);

    window_ = gtk_window_new(GTK_WINDOW_TOPLEVEL);
    gtk_window_set_title(GTK_WINDOW(window_), "WinkUp 控制台");
    gtk_window_set_position(GTK_WINDOW(window_), GTK_WIN_POS_CENTER);

    // Clamp default 1094x692 size cleanly to monitor workarea
    int w = 1094, h = 692;
    if (GdkDisplay* disp = gdk_display_get_default()) {
        GdkMonitor* mon = gdk_display_get_primary_monitor(disp);
        if (!mon) mon = gdk_display_get_monitor(disp, 0);
        if (mon) {
            GdkRectangle wa{};
            gdk_monitor_get_workarea(mon, &wa);
            if (wa.width > 0 && wa.height > 0) {
                w = std::min(w, std::max(720, wa.width - 48));
                h = std::min(h, std::max(500, wa.height - 48));
            }
        }
    }
    gtk_window_set_default_size(GTK_WINDOW(window_), w, h);

    std::string icon_path = (fs::path(g_ui_root) / "winkup-icon.png").string();
    std::error_code ec;
    if (fs::exists(icon_path, ec)) {
        gtk_window_set_icon_from_file(GTK_WINDOW(window_), icon_path.c_str(), nullptr);
    }

    g_signal_connect(window_, "delete-event", G_CALLBACK(on_delete_event), this);

    init_webview("console.html", acrylic);
    gtk_widget_show_all(window_);
    gtk_window_present(GTK_WINDOW(window_));
    return true;
}

void WebViewWindow::apply_backdrop(bool dark, bool acrylic) {
    dark_ = dark;
    acrylic_ = acrylic;
    if (!webview_) return;
    GdkRGBA bg{};
    if (is_popup_ && composited_ && acrylic) {
        bg = {0.0, 0.0, 0.0, 0.0};
    } else if (dark) {
        bg = {25.0 / 255.0, 25.0 / 255.0, 29.0 / 255.0, 1.0};
    } else {
        bg = {243.0 / 255.0, 245.0 / 255.0, 248.0 / 255.0, 1.0};
    }
    webkit_web_view_set_background_color(WEBKIT_WEB_VIEW(webview_), &bg);
    if (window_) gtk_widget_queue_draw(window_);
}

void WebViewWindow::mark_page_ready() {
    ready_ = true;
    if (!pending_msg_.empty()) {
        std::string msg = std::move(pending_msg_);
        pending_msg_.clear();
        post_json(msg);
    }
}

void WebViewWindow::post_json(const std::string& json_str) {
    if (!ready_ || !webview_) {
        pending_msg_ = json_str;
        return;
    }
    std::string escaped = escape_js_string(json_str);
    std::string js;
    js.reserve(escaped.size() + 240);
    js = "(function(raw){try{var d=JSON.parse(raw);"
         "if(typeof window.__winkupReceive==='function'){window.__winkupReceive(d);}"
         "else if(typeof window.__winkupBridgeDispatch==='function'){window.__winkupBridgeDispatch(d);}"
         "}catch(e){}})('" + escaped + "');";

#if WEBKIT_CHECK_VERSION(2, 40, 0)
    webkit_web_view_evaluate_javascript(
        WEBKIT_WEB_VIEW(webview_), js.c_str(), static_cast<gssize>(js.size()),
        nullptr, nullptr, nullptr, nullptr, nullptr);
#else
    webkit_web_view_run_javascript(
        WEBKIT_WEB_VIEW(webview_), js.c_str(), nullptr, nullptr, nullptr);
#endif
}

void WebViewWindow::compute_popup_rect(ScreenPoint anchor, int w, int h, bool lock_side, int& out_x, int& out_y) {
    GdkRectangle wa{0, 0, 1920, 1080};
    if (GdkDisplay* disp = gdk_display_get_default()) {
        GdkMonitor* mon = gdk_display_get_monitor_at_point(disp, anchor.x, anchor.y);
        if (!mon) mon = gdk_display_get_primary_monitor(disp);
        if (!mon) mon = gdk_display_get_monitor(disp, 0);
        if (mon) gdk_monitor_get_workarea(mon, &wa);
    }

    constexpr int pad = 12;
    constexpr int gap = 18;
    const int space_above = anchor.y - wa.y - pad - gap;
    const int space_below = (wa.y + wa.height) - anchor.y - pad - gap - 6;

    if (lock_side) {
        open_above_ = (space_above >= 460) ? true : (space_above >= space_below);
    }

    int x = anchor.x - w / 2;
    if (x < wa.x + pad) x = wa.x + pad;
    if (x + w > wa.x + wa.width - pad) x = wa.x + wa.width - w - pad;

    int y = open_above_ ? (anchor.y - h - gap) : (anchor.y + gap + 6);
    if (y < wa.y + pad) y = wa.y + pad;
    if (y + h > wa.y + wa.height - pad) y = wa.y + wa.height - h - pad;

    out_x = x;
    out_y = y;
}

void WebViewWindow::show_popup_near(ScreenPoint pt, int logical_w, int logical_h) {
    if (!window_) return;
    cancel_idle_trim_timer();
    last_anchor_ = pt;
    pending_show_ = true;

    int x = 0, y = 0;
    compute_popup_rect(pt, logical_w, logical_h, true, x, y);
    cur_x_ = x; cur_y_ = y; cur_w_ = logical_w; cur_h_ = logical_h;

    gtk_window_set_accept_focus(GTK_WINDOW(window_), FALSE);
    gtk_window_resize(GTK_WINDOW(window_), logical_w, logical_h);
    gtk_window_move(GTK_WINDOW(window_), x, y);
    gtk_widget_show_all(window_);
    gtk_window_set_keep_above(GTK_WINDOW(window_), TRUE);
    post_json("{\"type\":\"reveal\"}");
}

void WebViewWindow::resize_popup(int logical_w, int logical_h) {
    if (!window_) return;
    if (!is_visible() && !pending_show_) return;
    pending_show_ = false;

    int x = 0, y = 0;
    compute_popup_rect(last_anchor_, logical_w, logical_h, false, x, y);
    cur_x_ = x; cur_y_ = y; cur_w_ = logical_w; cur_h_ = logical_h;

    gtk_window_resize(GTK_WINDOW(window_), logical_w, logical_h);
    gtk_window_move(GTK_WINDOW(window_), x, y);
    if (!is_visible()) gtk_widget_show_all(window_);
    post_json("{\"type\":\"reveal\"}");
}

void WebViewWindow::hide() {
    pending_show_ = false;
    if (!window_) return;
    if (is_popup_ && ready_) {
        post_json("{\"type\":\"reset_anim\"}");
    }
    gtk_window_set_accept_focus(GTK_WINDOW(window_), FALSE);
    gtk_widget_hide(window_);

    if (is_popup_) {
        cancel_idle_trim_timer();
        idle_trim_timer_ = g_timeout_add_seconds(30, on_idle_trim_timeout, this);
    }
}

void WebViewWindow::show_and_focus() {
    if (!window_) return;
    gtk_widget_show_all(window_);
    gtk_window_deiconify(GTK_WINDOW(window_));
    gtk_window_present(GTK_WINDOW(window_));
}

void WebViewWindow::focus_for_input() {
    if (!window_) return;
    gtk_window_set_accept_focus(GTK_WINDOW(window_), TRUE);
    gtk_window_present(GTK_WINDOW(window_));
    if (webview_) gtk_widget_grab_focus(webview_);
}

void WebViewWindow::begin_drag() {
    if (!window_) return;
    GdkDisplay* disp = gdk_display_get_default();
    GdkSeat* seat = disp ? gdk_display_get_default_seat(disp) : nullptr;
    GdkDevice* ptr = seat ? gdk_seat_get_pointer(seat) : nullptr;
    gint rx = cur_x_ + cur_w_ / 2;
    gint ry = cur_y_ + 16;
    if (ptr) gdk_device_get_position(ptr, nullptr, &rx, &ry);
    gtk_window_begin_move_drag(GTK_WINDOW(window_), 1, rx, ry, GDK_CURRENT_TIME);
}
