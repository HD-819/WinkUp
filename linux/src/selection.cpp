#include "selection.h"
#include "input_monitor.h"
#include "utf_util.h"
#include <gtk/gtk.h>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <fstream>
#include <memory>
#include <mutex>
#include <poll.h>
#include <signal.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>
#include <unordered_set>

#ifdef WINKUP_HAVE_X11
#include <X11/Xatom.h>
#include <X11/Xlib.h>
#include <X11/keysym.h>
#include <X11/extensions/XTest.h>
#endif

namespace selection {

namespace {

std::thread::id g_main_thread_id;
std::atomic<bool> g_main_thread_set{false};

bool is_main_thread() {
    return g_main_thread_set.load(std::memory_order_acquire) &&
           std::this_thread::get_id() == g_main_thread_id;
}

struct ClipReadState {
    std::mutex mu;
    std::condition_variable cv;
    bool done = false;
    std::string text;
};

void on_clipboard_text_received(GtkClipboard*, const gchar* text, gpointer user_data) {
    auto* holder = static_cast<std::shared_ptr<ClipReadState>*>(user_data);
    {
        std::lock_guard<std::mutex> lk((*holder)->mu);
        if (text) (*holder)->text = text;
        (*holder)->done = true;
    }
    (*holder)->cv.notify_all();
    delete holder;
}

struct ClipDispatch {
    GdkAtom atom;
    std::shared_ptr<ClipReadState> state;
};

gboolean dispatch_clip_read(gpointer data) {
    auto* d = static_cast<ClipDispatch*>(data);
    GtkClipboard* cb = gtk_clipboard_get(d->atom);
    if (!cb) {
        {
            std::lock_guard<std::mutex> lk(d->state->mu);
            d->state->done = true;
        }
        d->state->cv.notify_all();
        delete d;
        return G_SOURCE_REMOVE;
    }
    auto* holder = new std::shared_ptr<ClipReadState>(d->state);
    gtk_clipboard_request_text(cb, on_clipboard_text_received, holder);
    delete d;
    return G_SOURCE_REMOVE;
}

std::string read_gtk_selection(GdkAtom atom, int timeout_ms = 160) {
    if (is_main_thread()) {
        GtkClipboard* cb = gtk_clipboard_get(atom);
        if (!cb) return {};
        gchar* txt = gtk_clipboard_wait_for_text(cb);
        if (!txt) return {};
        std::string res(txt);
        g_free(txt);
        return res;
    }
    auto st = std::make_shared<ClipReadState>();
    auto* d = new ClipDispatch{atom, st};
    g_idle_add(dispatch_clip_read, d);

    std::unique_lock<std::mutex> lk(st->mu);
    st->cv.wait_for(lk, std::chrono::milliseconds(timeout_ms), [&]() { return st->done; });
    return st->text;
}

struct ClipSetDispatch {
    GdkAtom atom;
    std::string text;
    std::shared_ptr<ClipReadState> state;
};

gboolean dispatch_clip_set(gpointer data) {
    auto* d = static_cast<ClipSetDispatch*>(data);
    GtkClipboard* cb = gtk_clipboard_get(d->atom);
    if (cb) {
        if (d->text.empty()) {
            gtk_clipboard_clear(cb);
        } else {
            gtk_clipboard_set_text(cb, d->text.c_str(), static_cast<gint>(d->text.size()));
            gtk_clipboard_store(cb);
        }
    }
    if (d->state) {
        {
            std::lock_guard<std::mutex> lk(d->state->mu);
            d->state->done = true;
        }
        d->state->cv.notify_all();
    }
    delete d;
    return G_SOURCE_REMOVE;
}

void write_gtk_selection(GdkAtom atom, const std::string& text, bool wait_done = false) {
    if (is_main_thread()) {
        GtkClipboard* cb = gtk_clipboard_get(atom);
        if (cb) {
            if (text.empty()) gtk_clipboard_clear(cb);
            else {
                gtk_clipboard_set_text(cb, text.c_str(), static_cast<gint>(text.size()));
                gtk_clipboard_store(cb);
            }
        }
        return;
    }
    std::shared_ptr<ClipReadState> st = wait_done ? std::make_shared<ClipReadState>() : nullptr;
    auto* d = new ClipSetDispatch{atom, text, st};
    g_idle_add(dispatch_clip_set, d);
    if (st) {
        std::unique_lock<std::mutex> lk(st->mu);
        st->cv.wait_for(lk, std::chrono::milliseconds(150), [&]() { return st->done; });
    }
}

#ifdef WINKUP_HAVE_X11
void release_held_modifiers_x11(Display* dpy) {
    char keys[32] = {};
    XQueryKeymap(dpy, keys);
    static const KeySym kMods[] = {
        XK_Alt_L, XK_Alt_R, XK_Shift_L, XK_Shift_R,
        XK_Control_L, XK_Control_R, XK_Super_L, XK_Super_R
    };
    for (KeySym ks : kMods) {
        KeyCode kc = XKeysymToKeycode(dpy, ks);
        if (kc != 0 && (keys[kc / 8] & (1 << (kc % 8)))) {
            XTestFakeKeyEvent(dpy, kc, False, CurrentTime);
        }
    }
    XFlush(dpy);
}

bool send_copy_shortcut_x11(bool is_terminal) {
    Display* dpy = XOpenDisplay(nullptr);
    if (!dpy) return false;

    input_monitor::set_suppressed(true);
    release_held_modifiers_x11(dpy);
    std::this_thread::sleep_for(std::chrono::milliseconds(12));

    KeyCode kc_ctrl  = XKeysymToKeycode(dpy, XK_Control_L);
    KeyCode kc_shift = XKeysymToKeycode(dpy, XK_Shift_L);
    KeyCode kc_c     = XKeysymToKeycode(dpy, XK_c);

    bool ok = false;
    if (kc_ctrl && kc_c) {
        XTestFakeKeyEvent(dpy, kc_ctrl, True, CurrentTime);
        if (is_terminal && kc_shift) XTestFakeKeyEvent(dpy, kc_shift, True, CurrentTime);
        XTestFakeKeyEvent(dpy, kc_c, True, CurrentTime);
        XTestFakeKeyEvent(dpy, kc_c, False, CurrentTime);
        if (is_terminal && kc_shift) XTestFakeKeyEvent(dpy, kc_shift, False, CurrentTime);
        XTestFakeKeyEvent(dpy, kc_ctrl, False, CurrentTime);
        XFlush(dpy);
        ok = true;
    }

    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    input_monitor::set_suppressed(false);
    XCloseDisplay(dpy);
    return ok;
}

std::string capture_via_ctrl_c_x11() {
    const std::string fg_proc = get_foreground_process_name();
    const bool is_term = is_terminal_process(fg_proc);

    // Backup existing CLIPBOARD text, clear clipboard so even identical re-selection is detected
    const std::string backup = read_gtk_selection(GDK_SELECTION_CLIPBOARD, 140);
    write_gtk_selection(GDK_SELECTION_CLIPBOARD, "", true);
    std::this_thread::sleep_for(std::chrono::milliseconds(12));

    if (!send_copy_shortcut_x11(is_term)) {
        if (!backup.empty()) write_gtk_selection(GDK_SELECTION_CLIPBOARD, backup, false);
        return {};
    }

    std::string captured;
    const uint64_t deadline = utf::now_ms() + 280ULL;
    while (utf::now_ms() < deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(25));
        std::string cur = read_gtk_selection(GDK_SELECTION_CLIPBOARD, 80);
        if (!cur.empty()) {
            captured = std::move(cur);
            break;
        }
    }

    // Restore original CLIPBOARD contents cleanly
    write_gtk_selection(GDK_SELECTION_CLIPBOARD, backup, false);
    return utf::trim(captured);
}
#endif

} // namespace

void init() {
    g_main_thread_id = std::this_thread::get_id();
    g_main_thread_set.store(true, std::memory_order_release);
}

DisplayServer detect_display_server() {
    const char* wl = std::getenv("WAYLAND_DISPLAY");
    if (wl && wl[0] != '\0') return DisplayServer::Wayland;
    const char* xdg = std::getenv("XDG_SESSION_TYPE");
    if (xdg && utf::to_lower(xdg) == "wayland") return DisplayServer::Wayland;
    const char* x11 = std::getenv("DISPLAY");
    if (x11 && x11[0] != '\0') return DisplayServer::X11;
    return DisplayServer::Unknown;
}

const char* display_server_name() {
    switch (detect_display_server()) {
        case DisplayServer::X11:     return "x11";
        case DisplayServer::Wayland: return "wayland";
        default:                     return "unknown";
    }
}

bool is_wayland() {
    return detect_display_server() == DisplayServer::Wayland;
}

bool is_x11() {
    return detect_display_server() == DisplayServer::X11;
}

bool run_command_capture(const std::vector<std::string>& argv, std::string& stdout_out, int timeout_ms) {
    stdout_out.clear();
    if (argv.empty()) return false;

    int pipefd[2] = {-1, -1};
    if (::pipe(pipefd) != 0) return false;

    pid_t pid = ::fork();
    if (pid < 0) {
        ::close(pipefd[0]);
        ::close(pipefd[1]);
        return false;
    }
    if (pid == 0) {
        ::close(pipefd[0]);
        ::dup2(pipefd[1], STDOUT_FILENO);
        ::close(pipefd[1]);
        int devnull = ::open("/dev/null", O_RDWR);
        if (devnull >= 0) {
            ::dup2(devnull, STDIN_FILENO);
            ::dup2(devnull, STDERR_FILENO);
            if (devnull > 2) ::close(devnull);
        }
        std::vector<char*> c_argv;
        c_argv.reserve(argv.size() + 1);
        for (const auto& a : argv) c_argv.push_back(const_cast<char*>(a.c_str()));
        c_argv.push_back(nullptr);
        ::execvp(c_argv[0], c_argv.data());
        _exit(127);
    }

    ::close(pipefd[1]);
    int flags = ::fcntl(pipefd[0], F_GETFL, 0);
    if (flags >= 0) ::fcntl(pipefd[0], F_SETFL, flags | O_NONBLOCK);

    const uint64_t deadline = utf::now_ms() + static_cast<uint64_t>(timeout_ms);
    char buf[4096];
    bool eof = false;
    while (!eof) {
        uint64_t now = utf::now_ms();
        if (now >= deadline) break;
        struct pollfd pfd{};
        pfd.fd = pipefd[0];
        pfd.events = POLLIN;
        int wait_ms = static_cast<int>(deadline - now);
        int pr = ::poll(&pfd, 1, wait_ms);
        if (pr > 0 && (pfd.revents & (POLLIN | POLLHUP))) {
            ssize_t n = ::read(pipefd[0], buf, sizeof(buf));
            if (n > 0) {
                stdout_out.append(buf, static_cast<size_t>(n));
                if (stdout_out.size() > 1024 * 1024) break; // 1MB safety cap
            } else if (n == 0) {
                eof = true;
            }
        } else if (pr == 0) {
            break;
        }
    }
    ::close(pipefd[0]);

    int status = 0;
    pid_t r = ::waitpid(pid, &status, WNOHANG);
    if (r == 0) {
        const uint64_t kill_deadline = utf::now_ms() + 120ULL;
        while (utf::now_ms() < kill_deadline) {
            r = ::waitpid(pid, &status, WNOHANG);
            if (r != 0) break;
            std::this_thread::sleep_for(std::chrono::milliseconds(15));
        }
        if (r == 0) {
            ::kill(pid, SIGKILL);
            ::waitpid(pid, &status, 0);
            return false;
        }
    }
    return WIFEXITED(status) && WEXITSTATUS(status) == 0;
}

ScreenPoint get_cursor_pos() {
#ifdef WINKUP_HAVE_X11
    if (is_x11()) {
        Display* dpy = XOpenDisplay(nullptr);
        if (dpy) {
            Window root_ret = 0, child_ret = 0;
            int rx = 0, ry = 0, wx = 0, wy = 0;
            unsigned int mask = 0;
            Bool ok = XQueryPointer(dpy, DefaultRootWindow(dpy), &root_ret, &child_ret,
                                    &rx, &ry, &wx, &wy, &mask);
            XCloseDisplay(dpy);
            if (ok) return {rx, ry};
        }
    }
#endif
    if (is_main_thread()) {
        GdkDisplay* disp = gdk_display_get_default();
        if (disp) {
            GdkSeat* seat = gdk_display_get_default_seat(disp);
            GdkDevice* ptr = seat ? gdk_seat_get_pointer(seat) : nullptr;
            if (ptr) {
                gint x = 0, y = 0;
                gdk_device_get_position(ptr, nullptr, &x, &y);
                return {x, y};
            }
        }
    }
    return {480, 320};
}

std::string get_foreground_process_name() {
#ifdef WINKUP_HAVE_X11
    if (!is_x11()) return {};
    Display* dpy = XOpenDisplay(nullptr);
    if (!dpy) return {};

    Atom active_atom = XInternAtom(dpy, "_NET_ACTIVE_WINDOW", True);
    Atom pid_atom = XInternAtom(dpy, "_NET_WM_PID", True);
    std::string proc_name;

    if (active_atom != 0 && pid_atom != 0) {
        Atom actual_type = 0;
        int actual_fmt = 0;
        unsigned long nitems = 0, bytes_after = 0;
        unsigned char* prop = nullptr;
        Window active_win = 0;

        if (XGetWindowProperty(dpy, DefaultRootWindow(dpy), active_atom, 0, 1, False,
                               XA_WINDOW, &actual_type, &actual_fmt, &nitems,
                               &bytes_after, &prop) == Success && prop) {
            if (nitems >= 1 && actual_fmt == 32) {
                active_win = *reinterpret_cast<Window*>(prop);
            }
            XFree(prop);
            prop = nullptr;
        }

        if (active_win != 0) {
            if (XGetWindowProperty(dpy, active_win, pid_atom, 0, 1, False,
                                   XA_CARDINAL, &actual_type, &actual_fmt, &nitems,
                                   &bytes_after, &prop) == Success && prop) {
                if (nitems >= 1 && actual_fmt == 32) {
                    unsigned long pid = *reinterpret_cast<unsigned long*>(prop);
                    if (pid > 0) {
                        std::ifstream f("/proc/" + std::to_string(pid) + "/comm");
                        if (f.is_open()) {
                            std::getline(f, proc_name);
                            proc_name = utf::trim(proc_name);
                        }
                    }
                }
                XFree(prop);
            }
        }
    }

    XCloseDisplay(dpy);
    return proc_name;
#else
    return {};
#endif
}

bool is_terminal_process(const std::string& proc_name) {
    if (proc_name.empty()) return false;
    static const std::unordered_set<std::string> kTerminals = {
        "gnome-terminal", "gnome-terminal-server", "konsole", "kitty", "alacritty",
        "wezterm", "wezterm-gui", "foot", "terminator", "tilix", "xterm", "uxterm",
        "urxvt", "rxvt", "st", "xfce4-terminal", "mate-terminal", "lxterminal",
        "qterminal", "sakura", "guake", "tilda", "hyper", "tabby", "ghostty",
        "rio", "contour", "warp-terminal", "blackbox", "kgx"
    };
    std::string low = utf::to_lower(utf::trim(proc_name));
    return kTerminals.find(low) != kTerminals.end();
}

bool is_foreground_blacklisted(const std::vector<std::string>& blacklist) {
    if (blacklist.empty()) return false;
    std::string proc = utf::to_lower(get_foreground_process_name());
    if (proc.empty()) return false;
    for (const auto& item : blacklist) {
        std::string b = utf::to_lower(utf::trim(item));
        if (b.empty()) continue;
        if (b == proc) return true;
        // Also match if user entered "foo.exe" on a synced config while Linux comm is "foo"
        if (b.size() > 4 && b.compare(b.size() - 4, 4, ".exe") == 0 && b.substr(0, b.size() - 4) == proc) {
            return true;
        }
    }
    return false;
}

std::string capture_text(bool allow_clipboard_fallback, bool prefer_clipboard_copy) {
    if (is_wayland()) {
        std::string out;
        if (run_command_capture({"wl-paste", "--no-newline", "--primary"}, out, 400)) {
            std::string t = utf::trim(out);
            if (!t.empty()) return t;
        }
        if (allow_clipboard_fallback) {
            if (run_command_capture({"wl-paste", "--no-newline"}, out, 400)) {
                std::string t = utf::trim(out);
                if (!t.empty()) return t;
            }
            // Fallback to GTK clipboard if wl-paste is not installed
            std::string p = utf::trim(read_gtk_selection(GDK_SELECTION_PRIMARY, 160));
            if (!p.empty()) return p;
            return utf::trim(read_gtk_selection(GDK_SELECTION_CLIPBOARD, 160));
        }
        return {};
    }

    // X11 path:
    // 1. Try PRIMARY selection directly first (zero clipboard pollution!)
    if (!prefer_clipboard_copy) {
        std::string primary = utf::trim(read_gtk_selection(GDK_SELECTION_PRIMARY, 140));
        if (primary.empty()) {
            std::string xclip_out;
            if (run_command_capture({"xclip", "-o", "-selection", "primary"}, xclip_out, 300)) {
                primary = utf::trim(xclip_out);
            }
        }
        if (!primary.empty()) return primary;
    }

#ifdef WINKUP_HAVE_X11
    if (allow_clipboard_fallback && is_x11()) {
        std::string copied = capture_via_ctrl_c_x11();
        if (!copied.empty()) return copied;
        // If Ctrl+C returned nothing, still fall back to PRIMARY if we skipped it above
        if (prefer_clipboard_copy) {
            std::string primary = utf::trim(read_gtk_selection(GDK_SELECTION_PRIMARY, 140));
            if (!primary.empty()) return primary;
        }
    }
#endif

    return {};
}

std::string capture_word_at(ScreenPoint pt, const std::string& mode) {
#ifdef WINKUP_HAVE_X11
    if (is_x11()) {
        Display* dpy = XOpenDisplay(nullptr);
        if (dpy) {
            // Wait briefly for user to release Ctrl after Ctrl+Click so synthetic double-click is clean
            KeyCode kc_ctrl_l = XKeysymToKeycode(dpy, XK_Control_L);
            KeyCode kc_ctrl_r = XKeysymToKeycode(dpy, XK_Control_R);
            const uint64_t wait_end = utf::now_ms() + 260ULL;
            while (utf::now_ms() < wait_end) {
                char keys[32] = {};
                XQueryKeymap(dpy, keys);
                bool l_down = kc_ctrl_l && (keys[kc_ctrl_l / 8] & (1 << (kc_ctrl_l % 8)));
                bool r_down = kc_ctrl_r && (keys[kc_ctrl_r / 8] & (1 << (kc_ctrl_r % 8)));
                if (!l_down && !r_down) break;
                std::this_thread::sleep_for(std::chrono::milliseconds(15));
            }

            input_monitor::set_suppressed(true);
            release_held_modifiers_x11(dpy);
            std::this_thread::sleep_for(std::chrono::milliseconds(15));

            XTestFakeMotionEvent(dpy, -1, pt.x, pt.y, CurrentTime);
            const int clicks = (mode == "sentence") ? 3 : 2;
            for (int i = 0; i < clicks; ++i) {
                XTestFakeButtonEvent(dpy, 1, True, CurrentTime);
                XFlush(dpy);
                std::this_thread::sleep_for(std::chrono::milliseconds(18));
                XTestFakeButtonEvent(dpy, 1, False, CurrentTime);
                XFlush(dpy);
                if (i + 1 < clicks) std::this_thread::sleep_for(std::chrono::milliseconds(32));
            }

            std::this_thread::sleep_for(std::chrono::milliseconds(65));
            input_monitor::set_suppressed(false);
            XCloseDisplay(dpy);

            // Read PRIMARY first; if app doesn't export PRIMARY (some Electron/Java apps), use Ctrl+C
            std::string primary = utf::trim(read_gtk_selection(GDK_SELECTION_PRIMARY, 160));
            if (!primary.empty()) return primary;
            return capture_via_ctrl_c_x11();
        }
    }
#endif
    return capture_text(true, false);
}

void set_clipboard_text(const std::string& text) {
    write_gtk_selection(GDK_SELECTION_CLIPBOARD, text, false);
}

} // namespace selection
