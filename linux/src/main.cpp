#include "dict_manager.h"
#include "input_monitor.h"
#include "ocr.h"
#include "selection.h"
#include "storage.h"
#include "types.h"
#include "updater.h"
#include "telemetry.h"
#include "utf_util.h"
#include "webview_host.h"
#include "../../third_party/json/json.hpp"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dlfcn.h>
#include <filesystem>
#include <fstream>
#include <gtk/gtk.h>
#include <iostream>
#include <malloc.h>
#include <memory>
#include <mutex>
#include <set>
#include <sstream>
#include <string>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <thread>
#include <unistd.h>
#include <vector>

using json = nlohmann::json;
namespace fs = std::filesystem;

namespace {

// Helper to run a C++ closure safely on the GTK main loop thread
void run_on_main(std::function<void()> fn) {
    auto* heap_fn = new std::function<void()>(std::move(fn));
    g_idle_add(+[](gpointer data) -> gboolean {
        auto* f = static_cast<std::function<void()>*>(data);
        (*f)();
        delete f;
        return G_SOURCE_REMOVE;
    }, heap_fn);
}

std::string dump_json(const json& j) {
    return j.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace);
}

struct AppState {
    Storage storage;
    std::unique_ptr<DictManager> dict_mgr;
    AppConfig config;
    bool paused = false;
    bool popup_pinned = false;
    std::atomic<bool> quitting{false};

    WebViewWindow popup_win;
    WebViewWindow console_win;

    ScreenPoint hold_pt{0, 0};
    uint64_t hold_last_move_ms = 0;
    bool hold_triggered = false;
    guint hold_timer_id = 0;

    std::atomic<uint64_t> lookup_seq{0};
    std::atomic<uint64_t> input_seq{0};
    std::atomic<bool> update_busy{false};

    // Single-instance Unix socket server
    int ipc_fd = -1;
    std::string sock_path;
    std::thread ipc_thread;

    // Tray UI handles
    GtkWidget* tray_menu = nullptr;
    GtkWidget* tray_geek_item = nullptr;
    GtkWidget* tray_incog_item = nullptr;
    GtkWidget* tray_pause_item = nullptr;
    void* indicator_lib = nullptr;
    void* indicator_obj = nullptr;
#if GTK_CHECK_VERSION(3, 0, 0)
    GtkStatusIcon* status_icon = nullptr;
#endif
};

static AppState g_app;

// ===== Config & Payload Serializers =====

static json config_to_json(const AppConfig& c) {
    return {
        {"trigger_hold", c.trigger_hold},
        {"hold_duration_ms", c.hold_duration_ms},
        {"trigger_middle_click", c.trigger_middle_click},
        {"trigger_ctrl_click", c.trigger_ctrl_click},
        {"ctrl_click_mode", c.ctrl_click_mode},
        {"trigger_hotkey", c.trigger_hotkey},
        {"hotkey_mode", c.hotkey_mode},
        {"theme", c.theme},
        {"acrylic_enabled", c.acrylic_enabled},
        {"incognito_mode", c.incognito_mode},
        {"font_size", c.font_size},
        {"animations_enabled", c.animations_enabled},
        {"preferred_source", c.preferred_source},
        {"silent_on_close", c.silent_on_close},
        {"onboarding_done", c.onboarding_done},
        {"region", c.region},
        {"ui_lang", c.ui_lang},
        {"tts_source", c.tts_source},
        {"privacy_mode", c.privacy_mode},
        {"telemetry_consent_asked", c.telemetry_consent_asked},
        {"telemetry_enabled", c.telemetry_enabled},
        {"enter_to_translate", c.enter_to_translate},
        {"geek_mode", c.geek_mode},
        {"ocr_hotkey_enabled", c.ocr_hotkey_enabled},
        {"ocr_hotkey", c.ocr_hotkey},
        {"ocr_chord_enabled", c.ocr_chord_enabled},
        {"ocr_provider", c.ocr_provider},
        {"ocr_api_key", c.ocr_api_key},
        {"popup_style_json", c.popup_style_json},
        {"online_fallback", c.online_fallback},
        {"online_engine", c.online_engine},
        {"target_lang", c.target_lang},
        {"api_endpoint", c.api_endpoint},
        {"api_key", c.api_key},
        {"api_model", c.api_model},
        {"blacklist", c.blacklist}
    };
}

static json catalog_to_json(const std::vector<DictCatalogItem>& list) {
    json arr = json::array();
    for (const auto& d : list) {
        arr.push_back({
            {"id", d.id},
            {"name", d.name},
            {"description", d.description},
            {"lang_pair", d.lang_pair},
            {"size_label", d.size_label},
            {"entry_count", d.entry_count},
            {"installed", d.installed},
            {"enabled", d.enabled},
            {"priority", d.priority},
            {"downloading", d.downloading},
            {"download_progress", d.download_progress},
            {"status_text", d.status_text}
        });
    }
    return arr;
}

static json lookup_to_json(const LookupResponse& r, const AppConfig& cfg,
                           bool pending_online = false, bool privacy_confirm = false) {
    json entries = json::array();
    for (const auto& e : r.entries) {
        json exs = json::array();
        for (const auto& ex : e.examples) {
            exs.push_back({{"en", ex.en}, {"zh", ex.zh}});
        }
        entries.push_back({
            {"dict_id", e.dict_id},
            {"dict_name", e.dict_name},
            {"word", e.word},
            {"phonetic", e.phonetic},
            {"translation", e.translation},
            {"definition", e.definition},
            {"pos", e.pos},
            {"tag", cfg.geek_mode ? std::string() : e.tag},
            {"exchange", e.exchange},
            {"examples", exs},
            {"is_online", e.is_online}
        });
    }
    return {
        {"type", "lookup_result"},
        {"query", r.query},
        {"is_word", r.is_word},
        {"entries", entries},
        {"history_id", r.history_id},
        {"in_vocab", r.in_vocab},
        {"vocab_note", r.vocab_note},
        {"vocab_folder_id", r.vocab_folder_id},
        {"incognito", r.incognito},
        {"pending_online", pending_online},
        {"theme", cfg.theme},
        {"acrylic_enabled", cfg.acrylic_enabled && !cfg.geek_mode},
        {"font_size", cfg.font_size},
        {"animations_enabled", cfg.animations_enabled && !cfg.geek_mode},
        {"geek_mode", cfg.geek_mode},
        {"tts_source", cfg.tts_source},
        {"region", cfg.region},
        {"ui_lang", cfg.ui_lang},
        {"privacy_mode", cfg.privacy_mode},
        {"privacy_confirm", privacy_confirm},
        {"popup_style_json", cfg.popup_style_json},
        {"error", r.error}
    };
}

static void sync_popup_monitor_state() {
    int x = 0, y = 0, w = 0, h = 0;
    g_app.popup_win.get_geometry(x, y, w, h);
    input_monitor::set_popup_geometry(g_app.popup_win.is_visible(), g_app.popup_pinned, x, y, w, h);
}

static void open_console_window();
static void handle_popup_message(const std::string& raw);
static void trigger_lookup_with_text(const std::string& raw_text, ScreenPoint pt,
                                     bool force_online = false, bool reuse_open_popup = false);

static void trim_all_memory() {
    if (g_app.dict_mgr) g_app.dict_mgr->trim_memory(true);
    g_app.storage.trim_memory();
    ::malloc_trim(0);
}

static void ensure_popup_created() {
    if (!g_app.popup_win.is_created()) {
        g_app.popup_win.create_popup(
            handle_popup_message,
            g_app.config.acrylic_enabled && !g_app.config.geek_mode,
            []() { trim_all_memory(); });
        sync_popup_monitor_state();
    }
}

static void send_console_full_state() {
    if (!g_app.console_win.is_created()) return;
    auto vocab = g_app.storage.list_vocab("", 500);
    auto folders = g_app.storage.list_vocab_folders();
    auto hist = g_app.storage.list_history("", 20, 0);
    int hist_total = g_app.storage.count_history("");

    json v_arr = json::array();
    for (const auto& v : vocab) {
        v_arr.push_back({
            {"id", v.id}, {"word", v.word}, {"phonetic", v.phonetic},
            {"translation", v.translation}, {"source_dict", v.source_dict},
            {"note", v.note}, {"folder_id", v.folder_id},
            {"created_at", v.created_at}
        });
    }
    json f_arr = json::array();
    for (const auto& f : folders) {
        f_arr.push_back({
            {"id", f.id}, {"name", f.name}, {"sort_order", f.sort_order},
            {"created_at", f.created_at}
        });
    }
    json h_arr = json::array();
    for (const auto& h : hist) {
        h_arr.push_back({
            {"id", h.id}, {"query", h.query}, {"summary", h.summary},
            {"source_dict", h.source_dict}, {"is_word", h.is_word},
            {"created_at", h.created_at}
        });
    }

    json payload = {
        {"type", "state"},
        {"platform", "linux"},
        {"display_server", selection::display_server_name()},
        {"app_version", updater::kCurrentVersion},
        {"config", config_to_json(g_app.config)},
        {"catalog", catalog_to_json(g_app.dict_mgr->get_catalog())},
        {"ocr_installed", ocr::is_installed()},
        {"ocr_providers", {
            {"winrt", false},
            {"tesseract", ocr::is_provider_installed("tesseract")},
            {"rapidocr", ocr::is_provider_installed("rapidocr")},
            {"ocrspace", ocr::is_provider_installed("ocrspace")},
            {"vision_ai", ocr::is_provider_installed("vision_ai")}
        }},
        {"vocab", v_arr},
        {"vocab_folders", f_arr},
        {"history", h_arr},
        {"history_total", hist_total}
    };
    g_app.console_win.post_json(dump_json(payload));
}

static void show_popup_payload(const std::string& payload, ScreenPoint pt, bool update_only) {
    if (payload.empty()) return;
    if (update_only) {
        if (!g_app.popup_win.is_active()) {
            ensure_popup_created();
            int init_w = g_app.config.geek_mode ? 344 : 372;
            int init_h = g_app.config.geek_mode ? 200 : 280;
            g_app.popup_win.show_popup_near(pt, init_w, init_h);
        }
        g_app.popup_win.post_json(payload);
        sync_popup_monitor_state();
        if (g_app.console_win.is_created()) send_console_full_state();
        return;
    }

    ensure_popup_created();
    if (!g_app.popup_pinned || !g_app.popup_win.is_visible()) {
        int init_w = g_app.config.geek_mode ? 344 : 372;
        int init_h = g_app.config.geek_mode ? 200 : 280;
        g_app.popup_win.show_popup_near(pt, init_w, init_h);
    }
    g_app.popup_win.post_json(payload);
    sync_popup_monitor_state();
    if (g_app.console_win.is_created()) send_console_full_state();
}

static void run_lookup_pipeline(const std::string& text, ScreenPoint pt, uint64_t seq,
                                AppConfig cfg_copy, bool force_online, bool reuse_open_popup) {
    if (cfg_copy.privacy_mode) cfg_copy.incognito_mode = true;
    if (force_online) {
        cfg_copy.online_fallback = true;
        cfg_copy.preferred_source = "online";
    }

    bool pending_online = false;
    auto resp = g_app.dict_mgr->lookup(text, cfg_copy, !cfg_copy.incognito_mode, &pending_online);
    if (seq != g_app.lookup_seq.load()) return;

    if (!force_online && cfg_copy.privacy_mode && resp.entries.empty() && pending_online) {
        std::string payload = dump_json(lookup_to_json(resp, cfg_copy, false, true));
        run_on_main([payload, pt, reuse_open_popup]() {
            show_popup_payload(payload, pt, reuse_open_popup && g_app.popup_win.is_active());
        });
        return;
    }

    const bool will_run_phase2 = pending_online && (force_online || !cfg_copy.privacy_mode);
    const bool waiting_pure_online = resp.entries.empty() && will_run_phase2;

    if (waiting_pure_online) {
        json lj = lookup_to_json(resp, cfg_copy, true, false);
        lj["loading_text"] = force_online ? "正在请求在线翻译…" : "解析中…";
        std::string payload = dump_json(lj);
        run_on_main([payload, pt, force_online, reuse_open_popup]() {
            show_popup_payload(payload, pt, (force_online || reuse_open_popup) && g_app.popup_win.is_active());
        });
    } else if (!force_online || !will_run_phase2) {
        std::string payload = dump_json(lookup_to_json(resp, cfg_copy, will_run_phase2, false));
        run_on_main([payload, pt, reuse_open_popup]() {
            show_popup_payload(payload, pt, reuse_open_popup && g_app.popup_win.is_active());
        });
    }

    if (will_run_phase2) {
        auto full = g_app.dict_mgr->complete_online_lookup(resp, cfg_copy, !cfg_copy.incognito_mode);
        if (seq != g_app.lookup_seq.load()) return;
        std::string payload = dump_json(lookup_to_json(full, cfg_copy, false, false));
        run_on_main([payload, pt]() {
            show_popup_payload(payload, pt, true);
        });
    }
}

static void trigger_lookup_with_text(const std::string& raw_text, ScreenPoint pt,
                                     bool force_online, bool reuse_open_popup) {
    uint64_t seq = ++g_app.lookup_seq;
    AppConfig cfg_copy = g_app.config;
    std::thread([raw_text, pt, seq, cfg_copy, force_online, reuse_open_popup]() {
        run_lookup_pipeline(raw_text, pt, seq, cfg_copy, force_online, reuse_open_popup);
    }).detach();
}

static void trigger_lookup_at(ScreenPoint pt, bool allow_clipboard_fallback = true) {
    if (g_app.paused || ocr::is_snipping()) return;
    if (selection::is_foreground_blacklisted(g_app.config.blacklist)) return;

    uint64_t seq = ++g_app.lookup_seq;
    AppConfig cfg_copy = g_app.config;
    std::thread([pt, seq, cfg_copy, allow_clipboard_fallback]() {
        std::string text = utf::normalize_pdf_text(selection::capture_text(allow_clipboard_fallback, false));
        if (text.empty() || seq != g_app.lookup_seq.load()) return;
        run_lookup_pipeline(text, pt, seq, cfg_copy, false, false);
    }).detach();
}

static void trigger_ocr_snip() {
    if (g_app.paused || ocr::is_snipping()) return;
    g_app.popup_win.hide();
    sync_popup_monitor_state();

    if (!ocr::is_installed()) {
        ScreenPoint pt = selection::get_cursor_pos();
        LookupResponse r;
        r.query = "截图 OCR 翻译";
        r.error = "未检测到本地 OCR 引擎（建议安装 tesseract-ocr），或请在控制台下载中心启用 OCR.space / AI Vision。";
        show_popup_payload(dump_json(lookup_to_json(r, g_app.config, false, false)), pt, false);
        return;
    }

    input_monitor::set_snipping(true);
    AppConfig cfg_copy = g_app.config;
    ocr::start_snip(
        cfg_copy,
        [cfg_copy](std::string text, ScreenPoint anchor, std::string err) {
            run_on_main([text = std::move(text), anchor, err = std::move(err), cfg_copy]() {
                input_monitor::set_snipping(false);
                if (!err.empty() || text.empty()) {
                    if (err == "CANCELLED") return;
                    LookupResponse r;
                    r.query = "截图识别";
                    r.error = err.empty() ? "未识别到清晰文字" : err;
                    show_popup_payload(dump_json(lookup_to_json(r, cfg_copy, false, false)),
                                       anchor, g_app.popup_win.is_active());
                } else {
                    trigger_lookup_with_text(text, anchor, false, true);
                }
            });
        },
        [cfg_copy](ScreenPoint anchor) {
            run_on_main([anchor, cfg_copy]() {
                ++g_app.lookup_seq;
                LookupResponse r;
                r.query = "截图识别";
                r.is_word = true;
                r.incognito = cfg_copy.incognito_mode || cfg_copy.privacy_mode;
                json lj = lookup_to_json(r, cfg_copy, true, false);
                lj["loading_text"] = "检测中，正在识别选区文字…";
                show_popup_payload(dump_json(lj), anchor, false);
            });
        });
}

// ===== Installed Apps Scanner (Focus Mode) =====

static void scan_installed_apps_async() {
    std::thread([]() {
        std::map<std::string, std::string> app_map; // proc_lower -> display_name
        auto scan_dir = [&](const fs::path& dir) {
            std::error_code ec;
            if (!fs::exists(dir, ec)) return;
            for (const auto& entry : fs::directory_iterator(dir, ec)) {
                if (entry.path().extension() != ".desktop") continue;
                std::ifstream f(entry.path());
                if (!f.is_open()) continue;
                std::string line, name, exec_cmd;
                bool in_entry = false;
                bool no_display = false;
                while (std::getline(f, line)) {
                    std::string t = utf::trim(line);
                    if (t == "[Desktop Entry]") { in_entry = true; continue; }
                    if (!t.empty() && t[0] == '[') { if (in_entry) break; continue; }
                    if (!in_entry) continue;
                    if (t == "NoDisplay=true" || t == "Hidden=true") { no_display = true; break; }
                    if (name.empty() && t.rfind("Name=", 0) == 0) name = t.substr(5);
                    if (exec_cmd.empty() && t.rfind("Exec=", 0) == 0) exec_cmd = t.substr(5);
                }
                if (no_display || exec_cmd.empty()) continue;
                std::istringstream iss(exec_cmd);
                std::string tok;
                while (iss >> tok) {
                    if (tok == "env" || tok.find('=') != std::string::npos) continue;
                    if (!tok.empty() && tok.front() == '"') tok.erase(tok.begin());
                    if (!tok.empty() && tok.back() == '"') tok.pop_back();
                    std::string base = fs::path(tok).filename().string();
                    std::string low = utf::to_lower(base);
                    if (!low.empty() && low != "winkup" && low != "sh" && low != "bash") {
                        app_map.try_emplace(low, name.empty() ? base : name);
                    }
                    break;
                }
            }
        };

        scan_dir("/usr/share/applications");
        if (const char* home = std::getenv("HOME"); home && home[0]) {
            scan_dir(fs::path(home) / ".local/share/applications");
        }

        // Also include running user processes from /proc
        std::error_code ec;
        for (const auto& entry : fs::directory_iterator("/proc", ec)) {
            std::string fn = entry.path().filename().string();
            if (fn.empty() || !std::isdigit(static_cast<unsigned char>(fn[0]))) continue;
            std::ifstream cf(entry.path() / "comm");
            std::string comm;
            if (std::getline(cf, comm)) {
                comm = utf::trim(comm);
                std::string low = utf::to_lower(comm);
                if (!low.empty() && low != "winkup" && low.rfind("kworker", 0) != 0) {
                    app_map.try_emplace(low, comm);
                }
            }
        }

        json apps = json::array();
        int count = 0;
        for (const auto& [proc, disp] : app_map) {
            apps.push_back({{"name", disp}, {"proc", proc}, {"icon", ""}});
            if (++count >= 160) break;
        }
        std::string payload = dump_json({{"type", "installed_apps"}, {"apps", apps}});
        run_on_main([payload]() {
            if (g_app.console_win.is_created()) g_app.console_win.post_json(payload);
        });
    }).detach();
}

// ===== Update Check & Download =====

static void start_update_check(bool silent) {
    if (g_app.update_busy.exchange(true)) return;
    std::thread([silent]() {
        auto info = updater::check_for_update();
        g_app.update_busy.store(false);
        json msg = {
            {"type", "update_result"},
            {"silent", silent},
            {"ok", info.ok},
            {"has_update", info.has_update},
            {"current_version", info.current_version},
            {"latest_version", info.latest_version},
            {"released_at", info.released_at},
            {"notes", info.notes},
            {"download_url", info.download_url},
            {"sha256", info.sha256},
            {"error", info.error}
        };
        std::string payload = dump_json(msg);
        run_on_main([payload]() {
            if (g_app.console_win.is_created()) g_app.console_win.post_json(payload);
        });
    }).detach();
}

static void start_update_download(const std::string& url, const std::string& sha256) {
    if (g_app.update_busy.exchange(true)) return;
    std::thread([url, sha256]() {
        auto push_prog = [](int pct, const std::string& stage, bool done, bool ok, const std::string& err) {
            std::string payload = dump_json({
                {"type", "update_progress"},
                {"progress", pct},
                {"stage", stage},
                {"done", done},
                {"ok", ok},
                {"error", err}
            });
            run_on_main([payload]() {
                if (g_app.console_win.is_created()) g_app.console_win.post_json(payload);
            });
        };

        std::string saved_path, err;
        bool ok = updater::download_and_open_update(
            url, sha256,
            [&](int pct, const std::string& st) { push_prog(pct, st, false, false, ""); },
            saved_path, err);
        g_app.update_busy.store(false);
        if (ok) {
            push_prog(100, "更新包已下载至：" + saved_path, true, true, "");
        } else {
            push_prog(0, "更新失败", true, false, err);
        }
    }).detach();
}

// ===== Popup & Console IPC Message Handlers =====

static void handle_popup_message(const std::string& raw) {
    try {
        auto j = json::parse(raw);
        std::string action = j.value("action", "");

        if (action == "ready") {
            g_app.popup_win.mark_page_ready();
        } else if (action == "close") {
            ++g_app.lookup_seq;
            g_app.popup_pinned = false;
            g_app.popup_win.hide();
            sync_popup_monitor_state();
        } else if (action == "resize") {
            int w = std::clamp(j.value("width", 372), 240, 540);
            int h = std::clamp(j.value("height", 280), 56, 560);
            g_app.popup_win.resize_popup(w, h);
            sync_popup_monitor_state();
        } else if (action == "set_pin") {
            g_app.popup_pinned = j.value("pinned", false);
            sync_popup_monitor_state();
        } else if (action == "begin_drag") {
            g_app.popup_win.begin_drag();
        } else if (action == "open_console") {
            open_console_window();
        } else if (action == "copy_text") {
            selection::set_clipboard_text(j.value("text", ""));
        } else if (action == "toggle_vocab") {
            std::string word = j.value("word", "");
            bool add = j.value("add", true);
            if (!word.empty()) {
                if (add) {
                    VocabItem v;
                    v.word = word;
                    v.phonetic = j.value("phonetic", "");
                    v.translation = j.value("translation", "");
                    v.source_dict = j.value("source_dict", "");
                    v.note = j.value("note", "");
                    v.created_at = utf::now_unix();
                    g_app.storage.add_vocab(v);
                } else {
                    g_app.storage.remove_vocab_by_word(word);
                }
                send_console_full_state();
            }
        } else if (action == "focus_input") {
            g_app.popup_win.focus_for_input();
        } else if (action == "save_vocab_note") {
            std::string word = utf::trim(j.value("word", ""));
            std::string note = utf::trim(j.value("note", ""));
            if (!word.empty()) {
                if (!note.empty()) {
                    VocabItem v;
                    v.word = word;
                    v.phonetic = j.value("phonetic", "");
                    v.translation = j.value("translation", "");
                    v.source_dict = j.value("source_dict", "");
                    v.note = note;
                    v.created_at = utf::now_unix();
                    g_app.storage.add_vocab(v);
                } else {
                    VocabItem existing;
                    if (g_app.storage.get_vocab_by_word(word, existing)) {
                        g_app.storage.update_vocab_note_by_id(existing.id, "");
                    }
                }
                send_console_full_state();
            }
        } else if (action == "skip_history") {
            int64_t hid = j.value("history_id", int64_t(0));
            if (hid > 0) {
                g_app.storage.remove_history(hid);
                send_console_full_state();
            }
        } else if (action == "toggle_incognito") {
            g_app.config.incognito_mode = j.value("enabled", !g_app.config.incognito_mode);
            g_app.storage.save_config(g_app.config);
            send_console_full_state();
        } else if (action == "set_tts_source") {
            g_app.config.tts_source = j.value("source", "auto");
            g_app.storage.save_config(g_app.config);
            send_console_full_state();
        } else if (action == "confirm_online_lookup") {
            std::string q = utf::trim(j.value("query", ""));
            if (!q.empty()) {
                trigger_lookup_with_text(q, selection::get_cursor_pos(), true, true);
            }
        }
    } catch (...) {}
}

static void handle_console_message(const std::string& raw) {
    try {
        auto j = json::parse(raw);
        std::string action = j.value("action", "");

        if (action == "get_state") {
            g_app.console_win.mark_page_ready();
            send_console_full_state();
        } else if (action == "hide_to_tray") {
            g_app.console_win.destroy();
            trim_all_memory();
        } else if (action == "exit_app") {
            g_app.console_win.destroy();
            gtk_main_quit();
        } else if (action == "complete_onboarding") {
            g_app.config.onboarding_done = true;
            g_app.config.region = j.value("region", g_app.config.region);
            g_app.config.online_engine = j.value("online_engine", g_app.config.online_engine);
            std::string ep = j.value("api_endpoint", "");
            std::string mk = j.value("api_model", "");
            std::string ak = j.value("api_key", "");
            if (!ep.empty()) g_app.config.api_endpoint = ep;
            if (!mk.empty()) g_app.config.api_model = mk;
            if (!ak.empty()) g_app.config.api_key = ak;
            g_app.storage.save_config(g_app.config);
            g_app.dict_mgr->clear_cache();
            send_console_full_state();
        } else if (action == "save_config") {
            auto c = j["config"];
            g_app.config.trigger_hold = c.value("trigger_hold", g_app.config.trigger_hold);
            g_app.config.hold_duration_ms = std::clamp(c.value("hold_duration_ms", g_app.config.hold_duration_ms), 120, 1000);
            g_app.config.trigger_middle_click = c.value("trigger_middle_click", g_app.config.trigger_middle_click);
            g_app.config.trigger_ctrl_click = c.value("trigger_ctrl_click", g_app.config.trigger_ctrl_click);
            g_app.config.ctrl_click_mode = c.value("ctrl_click_mode", g_app.config.ctrl_click_mode);
            g_app.config.trigger_hotkey = c.value("trigger_hotkey", g_app.config.trigger_hotkey);
            g_app.config.hotkey_mode = c.value("hotkey_mode", g_app.config.hotkey_mode);
            g_app.config.theme = c.value("theme", g_app.config.theme);
            g_app.config.ui_lang = c.value("ui_lang", g_app.config.ui_lang);
            g_app.config.acrylic_enabled = c.value("acrylic_enabled", g_app.config.acrylic_enabled);
            g_app.config.incognito_mode = c.value("incognito_mode", g_app.config.incognito_mode);
            g_app.config.font_size = std::clamp(c.value("font_size", g_app.config.font_size), 11, 20);
            g_app.config.animations_enabled = c.value("animations_enabled", g_app.config.animations_enabled);
            g_app.config.preferred_source = c.value("preferred_source", g_app.config.preferred_source);
            g_app.config.silent_on_close = c.value("silent_on_close", g_app.config.silent_on_close);
            g_app.config.online_fallback = c.value("online_fallback", g_app.config.online_fallback);
            g_app.config.online_engine = c.value("online_engine", g_app.config.online_engine);
            g_app.config.tts_source = c.value("tts_source", g_app.config.tts_source);
            g_app.config.privacy_mode = c.value("privacy_mode", g_app.config.privacy_mode);
            if (c.contains("telemetry_enabled")) {
                g_app.config.telemetry_enabled = c.value("telemetry_enabled", g_app.config.telemetry_enabled);
                g_app.config.telemetry_consent_asked = true;
            }
            g_app.config.enter_to_translate = c.value("enter_to_translate", g_app.config.enter_to_translate);
            g_app.config.geek_mode = c.value("geek_mode", g_app.config.geek_mode);
            g_app.config.ocr_hotkey_enabled = c.value("ocr_hotkey_enabled", g_app.config.ocr_hotkey_enabled);
            g_app.config.ocr_hotkey = c.value("ocr_hotkey", g_app.config.ocr_hotkey);
            g_app.config.ocr_chord_enabled = c.value("ocr_chord_enabled", g_app.config.ocr_chord_enabled);
            g_app.config.ocr_provider = c.value("ocr_provider", g_app.config.ocr_provider);
            g_app.config.ocr_api_key = c.value("ocr_api_key", g_app.config.ocr_api_key);
            if (c.contains("popup_style_json") && c["popup_style_json"].is_string()) {
                g_app.config.popup_style_json = c["popup_style_json"].get<std::string>();
            }
            if (g_app.config.privacy_mode) g_app.config.incognito_mode = true;
            g_app.config.target_lang = c.value("target_lang", g_app.config.target_lang);
            g_app.config.api_endpoint = c.value("api_endpoint", g_app.config.api_endpoint);
            g_app.config.api_key = c.value("api_key", g_app.config.api_key);
            g_app.config.api_model = c.value("api_model", g_app.config.api_model);
            if (c.contains("blacklist") && c["blacklist"].is_array()) {
                g_app.config.blacklist = c["blacklist"].get<std::vector<std::string>>();
            }
            g_app.storage.save_config(g_app.config);
            input_monitor::update_config(g_app.config);
            telemetry::update_config(g_app.config);
            g_app.dict_mgr->clear_cache();
            bool dark = (g_app.config.theme == "dark");
            g_app.popup_win.apply_backdrop(dark, g_app.config.acrylic_enabled && !g_app.config.geek_mode);
            g_app.console_win.apply_backdrop(dark, g_app.config.acrylic_enabled);
            send_console_full_state();
        } else if (action == "set_geek_mode") {
            g_app.config.geek_mode = j.value("enabled", false);
            g_app.storage.save_config(g_app.config);
            g_app.popup_win.apply_backdrop(g_app.config.theme == "dark", g_app.config.acrylic_enabled && !g_app.config.geek_mode);
            send_console_full_state();
        } else if (action == "set_silent_on_close") {
            g_app.config.silent_on_close = j.value("enabled", true);
            g_app.storage.save_config(g_app.config);
            send_console_full_state();
        } else if (action == "set_privacy_flags") {
            g_app.config.incognito_mode = j.value("incognito_mode", g_app.config.incognito_mode);
            g_app.config.privacy_mode = j.value("privacy_mode", g_app.config.privacy_mode);
            if (g_app.config.privacy_mode) g_app.config.incognito_mode = true;
            g_app.storage.save_config(g_app.config);
            telemetry::update_config(g_app.config);
            send_console_full_state();
        } else if (action == "set_telemetry_consent") {
            g_app.config.telemetry_consent_asked = true;
            g_app.config.telemetry_enabled = j.value("enabled", false);
            g_app.storage.save_config(g_app.config);
            telemetry::update_config(g_app.config);
            send_console_full_state();
        } else if (action == "set_enter_to_translate") {
            g_app.config.enter_to_translate = j.value("enabled", true);
            g_app.storage.save_config(g_app.config);
            send_console_full_state();
        } else if (action == "save_popup_style") {
            g_app.config.popup_style_json = j.value("popup_style_json", "");
            g_app.storage.save_config(g_app.config);
            send_console_full_state();
        } else if (action == "install_ocr_pack") {
            std::string prov = j.value("provider", "tesseract");
            std::thread([prov]() {
                std::string status;
                bool ok = ocr::install_pack(status, prov);
                run_on_main([prov, status, ok]() {
                    if (ok) {
                        g_app.config.ocr_provider = prov;
                        g_app.storage.save_config(g_app.config);
                    }
                    if (g_app.console_win.is_created()) {
                        g_app.console_win.post_json(dump_json({{"type", "toast"}, {"ok", ok}, {"message", status}}));
                        send_console_full_state();
                    }
                });
            }).detach();
        } else if (action == "uninstall_ocr_pack") {
            std::string prov = j.value("provider", "tesseract");
            ocr::uninstall_pack(prov);
            g_app.console_win.post_json(dump_json({{"type", "toast"}, {"ok", true}, {"message", "OCR 拓展包已卸载"}}));
            send_console_full_state();
        } else if (action == "set_ocr_provider") {
            g_app.config.ocr_provider = j.value("provider", "tesseract");
            g_app.storage.save_config(g_app.config);
            send_console_full_state();
        } else if (action == "start_ocr_snip") {
            trigger_ocr_snip();
        } else if (action == "load_history") {
            std::string filter = j.value("filter", "");
            int limit = std::clamp(j.value("limit", 20), 1, 100);
            int offset = std::max(0, j.value("offset", 0));
            auto list = g_app.storage.list_history(filter, limit, offset);
            int total = g_app.storage.count_history(filter);
            json h_arr = json::array();
            for (const auto& h : list) {
                h_arr.push_back({
                    {"id", h.id}, {"query", h.query}, {"summary", h.summary},
                    {"source_dict", h.source_dict}, {"is_word", h.is_word},
                    {"created_at", h.created_at}
                });
            }
            g_app.console_win.post_json(dump_json({
                {"type", "history_page"},
                {"items", h_arr},
                {"total", total},
                {"offset", offset},
                {"filter", filter}
            }));
        } else if (action == "translate_text") {
            std::string q = utf::trim(j.value("query", ""));
            bool force_online = j.value("force_online", false);
            if (!q.empty()) {
                uint64_t seq = ++g_app.input_seq;
                AppConfig cfg_copy = g_app.config;
                if (cfg_copy.privacy_mode) cfg_copy.incognito_mode = true;
                if (force_online) {
                    cfg_copy.online_fallback = true;
                    cfg_copy.preferred_source = "online";
                }
                std::thread([q, seq, cfg_copy, force_online]() {
                    bool pending = false;
                    auto resp = g_app.dict_mgr->lookup(q, cfg_copy, !cfg_copy.incognito_mode, &pending);
                    if (seq != g_app.input_seq.load()) return;

                    bool ask_privacy = (!force_online && cfg_copy.privacy_mode && resp.entries.empty() && pending);
                    if (ask_privacy) {
                        json msg = lookup_to_json(resp, cfg_copy, false, true);
                        msg["type"] = "input_result";
                        std::string payload = dump_json(msg);
                        run_on_main([payload]() {
                            if (g_app.console_win.is_created()) g_app.console_win.post_json(payload);
                        });
                        return;
                    }
                    if (pending) {
                        resp = g_app.dict_mgr->complete_online_lookup(resp, cfg_copy, !cfg_copy.incognito_mode);
                        if (seq != g_app.input_seq.load()) return;
                    }
                    json msg = lookup_to_json(resp, cfg_copy, false, false);
                    msg["type"] = "input_result";
                    std::string payload = dump_json(msg);
                    run_on_main([payload]() {
                        if (g_app.console_win.is_created()) {
                            g_app.console_win.post_json(payload);
                            send_console_full_state();
                        }
                    });
                }).detach();
            }
        } else if (action == "download_dict") {
            std::string id = j.value("id", "");
            g_app.dict_mgr->start_download(id, [](const std::string& did, int pct, const std::string& st, bool done, bool ok) {
                std::string payload = dump_json({
                    {"type", "download_progress"},
                    {"id", did}, {"progress", pct}, {"status", st}, {"done", done}, {"ok", ok}
                });
                run_on_main([payload, done]() {
                    if (g_app.console_win.is_created()) {
                        g_app.console_win.post_json(payload);
                        if (done) send_console_full_state();
                    }
                });
            });
        } else if (action == "import_dict_dialog") {
            GtkWidget* dlg = gtk_file_chooser_dialog_new(
                "选择本地词典文件", g_app.console_win.gtk_window(),
                GTK_FILE_CHOOSER_ACTION_OPEN,
                "取消", GTK_RESPONSE_CANCEL,
                "导入", GTK_RESPONSE_ACCEPT, nullptr);
            GtkFileFilter* filt = gtk_file_filter_new();
            gtk_file_filter_set_name(filt, "词典文件 (*.csv, *.json, *.sqlite, *.db)");
            gtk_file_filter_add_pattern(filt, "*.csv");
            gtk_file_filter_add_pattern(filt, "*.json");
            gtk_file_filter_add_pattern(filt, "*.sqlite");
            gtk_file_filter_add_pattern(filt, "*.db");
            gtk_file_chooser_add_filter(GTK_FILE_CHOOSER(dlg), filt);
            if (gtk_dialog_run(GTK_DIALOG(dlg)) == GTK_RESPONSE_ACCEPT) {
                char* fname = gtk_file_chooser_get_filename(GTK_FILE_CHOOSER(dlg));
                if (fname) {
                    std::string err;
                    bool ok = g_app.dict_mgr->import_local_file(fname, "", err);
                    g_free(fname);
                    g_app.console_win.post_json(dump_json({{"type", "toast"}, {"ok", ok}, {"message", ok ? "本地词典导入成功" : err}}));
                    send_console_full_state();
                }
            }
            gtk_widget_destroy(dlg);
        } else if (action == "toggle_dict") {
            g_app.dict_mgr->set_enabled(j.value("id", ""), j.value("enabled", true));
            send_console_full_state();
        } else if (action == "set_dict_priority") {
            g_app.dict_mgr->set_priority(j.value("id", ""), j.value("priority", 50));
            send_console_full_state();
        } else if (action == "uninstall_dict") {
            g_app.dict_mgr->uninstall_dict(j.value("id", ""));
            send_console_full_state();
        } else if (action == "remove_vocab") {
            g_app.storage.remove_vocab_by_id(j.value("id", int64_t(0)));
            send_console_full_state();
        } else if (action == "update_vocab_note") {
            g_app.storage.update_vocab_note_by_id(j.value("id", int64_t(0)), utf::trim(j.value("note", "")));
            send_console_full_state();
        } else if (action == "move_vocab_to_folder") {
            g_app.storage.move_vocab_to_folder(j.value("id", int64_t(0)), j.value("folder_id", int64_t(0)));
            send_console_full_state();
        } else if (action == "create_vocab_folder") {
            std::string name = utf::trim(j.value("name", ""));
            int64_t fid = g_app.storage.create_vocab_folder(name);
            send_console_full_state();
            if (fid <= 0 && !name.empty()) {
                g_app.console_win.post_json(dump_json({{"type", "toast"}, {"ok", false}, {"message", "文件夹名称已存在或无效"}}));
            }
        } else if (action == "rename_vocab_folder") {
            bool ok = g_app.storage.rename_vocab_folder(j.value("id", int64_t(0)), utf::trim(j.value("name", "")));
            send_console_full_state();
            if (!ok) {
                g_app.console_win.post_json(dump_json({{"type", "toast"}, {"ok", false}, {"message", "重命名失败：名称可能重复"}}));
            }
        } else if (action == "delete_vocab_folder") {
            g_app.storage.delete_vocab_folder(j.value("id", int64_t(0)));
            send_console_full_state();
        } else if (action == "move_vocab_folder") {
            g_app.storage.move_vocab_folder(j.value("id", int64_t(0)), j.value("direction", 0));
            send_console_full_state();
        } else if (action == "export_vocab") {
            std::string fmt = j.value("format", "csv");
            GtkWidget* dlg = gtk_file_chooser_dialog_new(
                "导出生词本", g_app.console_win.gtk_window(),
                GTK_FILE_CHOOSER_ACTION_SAVE,
                "取消", GTK_RESPONSE_CANCEL,
                "保存", GTK_RESPONSE_ACCEPT, nullptr);
            gtk_file_chooser_set_do_overwrite_confirmation(GTK_FILE_CHOOSER(dlg), TRUE);
            gtk_file_chooser_set_current_name(GTK_FILE_CHOOSER(dlg), fmt == "anki" ? "winkup_anki.txt" : "winkup_vocab.csv");
            if (gtk_dialog_run(GTK_DIALOG(dlg)) == GTK_RESPONSE_ACCEPT) {
                char* fname = gtk_file_chooser_get_filename(GTK_FILE_CHOOSER(dlg));
                if (fname) {
                    std::string content = (fmt == "anki") ? g_app.storage.export_vocab_anki_tsv() : g_app.storage.export_vocab_csv();
                    std::ofstream out(fname, std::ios::binary);
                    out << content;
                    out.close();
                    g_free(fname);
                    g_app.console_win.post_json(dump_json({{"type", "toast"}, {"ok", true}, {"message", "生词本已导出"}}));
                }
            }
            gtk_widget_destroy(dlg);
        } else if (action == "remove_history") {
            g_app.storage.remove_history(j.value("id", int64_t(0)));
            send_console_full_state();
        } else if (action == "clear_history") {
            g_app.storage.clear_history();
            send_console_full_state();
        } else if (action == "set_ui_lang") {
            std::string lang = j.value("ui_lang", "zh");
            g_app.config.ui_lang = (lang == "en") ? "en" : "zh";
            g_app.storage.save_config(g_app.config);
            send_console_full_state();
        } else if (action == "list_installed_apps") {
            scan_installed_apps_async();
        } else if (action == "check_update") {
            start_update_check(false);
        } else if (action == "download_update") {
            std::string url = j.value("download_url", "");
            std::string sha = j.value("sha256", "");
            if (!url.empty()) start_update_download(url, sha);
        } else if (action == "add_vocab_from_history") {
            VocabItem v;
            v.word = j.value("word", "");
            v.translation = j.value("translation", "");
            v.source_dict = j.value("source_dict", "");
            v.created_at = utf::now_unix();
            g_app.storage.add_vocab(v);
            send_console_full_state();
        }
    } catch (...) {}
}

static void open_console_window() {
    g_app.console_win.create_console(
        handle_console_message,
        []() {
            trim_all_memory();
            if (!g_app.config.silent_on_close) {
                gtk_main_quit();
            }
        },
        g_app.config.acrylic_enabled);
}

// ===== Hold-to-Lookup Dwell Timer (GTK main thread) =====

static void cancel_hold_timer() {
    if (g_app.hold_timer_id != 0) {
        g_source_remove(g_app.hold_timer_id);
        g_app.hold_timer_id = 0;
    }
    g_app.hold_triggered = false;
}

static gboolean on_hold_timer_tick(gpointer) {
    if (!input_monitor::is_lbutton_down()) {
        g_app.hold_timer_id = 0;
        return G_SOURCE_REMOVE;
    }
    ScreenPoint cur = selection::get_cursor_pos();
    int dx = cur.x - g_app.hold_pt.x;
    int dy = cur.y - g_app.hold_pt.y;
    uint64_t now = utf::now_ms();
    if (dx * dx + dy * dy > 64) {
        g_app.hold_pt = cur;
        g_app.hold_last_move_ms = now;
        return G_SOURCE_CONTINUE;
    }
    uint64_t dwell = static_cast<uint64_t>(std::max(120, g_app.config.hold_duration_ms));
    if (!g_app.hold_triggered && now - g_app.hold_last_move_ms >= dwell) {
        g_app.hold_triggered = true;
        g_app.hold_timer_id = 0;
        // On X11 hold-to-lookup, read PRIMARY selection silently (zero Ctrl+C interference!)
        trigger_lookup_at(g_app.hold_pt, /*allow_clipboard_fallback=*/false);
        return G_SOURCE_REMOVE;
    }
    return G_SOURCE_CONTINUE;
}

// ===== System Tray (Ayatana AppIndicator dlopen + GtkStatusIcon fallback) =====

static void build_tray_icon() {
    GtkWidget* menu = gtk_menu_new();
    g_app.tray_menu = menu;

    auto add_item = [&](const char* label, GCallback cb) {
        GtkWidget* it = gtk_menu_item_new_with_label(label);
        g_signal_connect(it, "activate", cb, nullptr);
        gtk_menu_shell_append(GTK_MENU_SHELL(menu), it);
        return it;
    };

    add_item("打开 WinkUp 控制台...", G_CALLBACK(+[](GtkMenuItem*, gpointer) { open_console_window(); }));
    add_item("截图 OCR 翻译", G_CALLBACK(+[](GtkMenuItem*, gpointer) { trigger_ocr_snip(); }));
    gtk_menu_shell_append(GTK_MENU_SHELL(menu), gtk_separator_menu_item_new());

    g_app.tray_geek_item = gtk_check_menu_item_new_with_label("极客模式 (极简低占用)");
    gtk_check_menu_item_set_active(GTK_CHECK_MENU_ITEM(g_app.tray_geek_item), g_app.config.geek_mode);
    g_signal_connect(g_app.tray_geek_item, "toggled", G_CALLBACK(+[](GtkCheckMenuItem* it, gpointer) {
        g_app.config.geek_mode = gtk_check_menu_item_get_active(it) != FALSE;
        g_app.storage.save_config(g_app.config);
        g_app.popup_win.apply_backdrop(g_app.config.theme == "dark", g_app.config.acrylic_enabled && !g_app.config.geek_mode);
        send_console_full_state();
    }), nullptr);
    gtk_menu_shell_append(GTK_MENU_SHELL(menu), g_app.tray_geek_item);

    g_app.tray_incog_item = gtk_check_menu_item_new_with_label("无痕查词模式");
    gtk_check_menu_item_set_active(GTK_CHECK_MENU_ITEM(g_app.tray_incog_item), g_app.config.incognito_mode);
    g_signal_connect(g_app.tray_incog_item, "toggled", G_CALLBACK(+[](GtkCheckMenuItem* it, gpointer) {
        g_app.config.incognito_mode = gtk_check_menu_item_get_active(it) != FALSE;
        g_app.storage.save_config(g_app.config);
        send_console_full_state();
    }), nullptr);
    gtk_menu_shell_append(GTK_MENU_SHELL(menu), g_app.tray_incog_item);

    g_app.tray_pause_item = gtk_check_menu_item_new_with_label("暂停全局划词");
    gtk_check_menu_item_set_active(GTK_CHECK_MENU_ITEM(g_app.tray_pause_item), g_app.paused);
    g_signal_connect(g_app.tray_pause_item, "toggled", G_CALLBACK(+[](GtkCheckMenuItem* it, gpointer) {
        g_app.paused = gtk_check_menu_item_get_active(it) != FALSE;
    }), nullptr);
    gtk_menu_shell_append(GTK_MENU_SHELL(menu), g_app.tray_pause_item);

    gtk_menu_shell_append(GTK_MENU_SHELL(menu), gtk_separator_menu_item_new());
    add_item("退出 WinkUp", G_CALLBACK(+[](GtkMenuItem*, gpointer) { gtk_main_quit(); }));
    gtk_widget_show_all(menu);

    std::string icon_path = (utf::ui_dir() / "winkup-icon.png").string();

    // Try Ayatana AppIndicator3 / AppIndicator3 via dlopen
    const char* libs[] = {"libayatana-appindicator3.so.1", "libappindicator3.so.1"};
    for (const char* libname : libs) {
        void* handle = ::dlopen(libname, RTLD_LAZY);
        if (!handle) continue;
        using FnNew = void* (*)(const char*, const char*, int);
        using FnSetStatus = void (*)(void*, int);
        using FnSetMenu = void (*)(void*, GtkMenu*);
        auto fn_new = reinterpret_cast<FnNew>(::dlsym(handle, "app_indicator_new"));
        auto fn_status = reinterpret_cast<FnSetStatus>(::dlsym(handle, "app_indicator_set_status"));
        auto fn_menu = reinterpret_cast<FnSetMenu>(::dlsym(handle, "app_indicator_set_menu"));
        if (fn_new && fn_status && fn_menu) {
            void* ind = fn_new("winkup-tray", icon_path.c_str(), 0 /* APPLICATION_STATUS */);
            if (ind) {
                fn_status(ind, 1 /* ACTIVE */);
                fn_menu(ind, GTK_MENU(menu));
                g_app.indicator_lib = handle;
                g_app.indicator_obj = ind;
                return;
            }
        }
        ::dlclose(handle);
    }

    // Fallback: GtkStatusIcon
    G_GNUC_BEGIN_IGNORE_DEPRECATIONS
    GtkStatusIcon* si = fs::exists(icon_path)
        ? gtk_status_icon_new_from_file(icon_path.c_str())
        : gtk_status_icon_new_from_icon_name("accessories-dictionary");
    gtk_status_icon_set_tooltip_text(si, "WinkUp - 全局划词翻译");
    g_signal_connect(si, "activate", G_CALLBACK(+[](GtkStatusIcon*, gpointer) { open_console_window(); }), nullptr);
    g_signal_connect(si, "popup-menu", G_CALLBACK(+[](GtkStatusIcon*, guint btn, guint act_time, gpointer) {
        if (g_app.tray_menu) gtk_menu_popup_at_pointer(GTK_MENU(g_app.tray_menu), nullptr);
    }), nullptr);
    g_app.status_icon = si;
    G_GNUC_END_IGNORE_DEPRECATIONS
}

// ===== Single-Instance Unix Domain Socket IPC =====

static std::string get_socket_path() {
    if (const char* xdg = std::getenv("XDG_RUNTIME_DIR"); xdg && xdg[0]) {
        return std::string(xdg) + "/winkup.sock";
    }
    return "/tmp/winkup-" + std::to_string(::getuid()) + ".sock";
}

static bool try_send_ipc_command(const std::string& cmd) {
    int fd = ::socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) return false;
    sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    std::string sp = get_socket_path();
    std::snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", sp.c_str());
    if (::connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0) {
        std::string msg = cmd + "\n";
        ssize_t written = ::write(fd, msg.data(), msg.size());
        (void)written;
        ::close(fd);
        return true;
    }
    ::close(fd);
    return false;
}

static void start_ipc_server() {
    g_app.sock_path = get_socket_path();
    ::unlink(g_app.sock_path.c_str());
    int fd = ::socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) return;

    sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    std::snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", g_app.sock_path.c_str());
    if (::bind(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0 || ::listen(fd, 8) != 0) {
        ::close(fd);
        return;
    }
    ::chmod(g_app.sock_path.c_str(), 0600);
    g_app.ipc_fd = fd;

    g_app.ipc_thread = std::thread([]() {
        while (!g_app.quitting.load()) {
            int client = ::accept(g_app.ipc_fd, nullptr, nullptr);
            if (client < 0) {
                if (g_app.quitting.load()) break;
                continue;
            }
            char buf[256] = {};
            ssize_t n = ::read(client, buf, sizeof(buf) - 1);
            ::close(client);
            if (n <= 0) continue;
            std::string cmd = utf::trim(std::string(buf, static_cast<size_t>(n)));
            run_on_main([cmd]() {
                if (cmd == "lookup") {
                    trigger_lookup_at(selection::get_cursor_pos(), true);
                } else if (cmd == "ocr") {
                    trigger_ocr_snip();
                } else if (cmd == "toggle-pause") {
                    g_app.paused = !g_app.paused;
                } else if (cmd == "quit") {
                    gtk_main_quit();
                } else {
                    open_console_window();
                }
            });
        }
    });
}

static void stop_ipc_server() {
    g_app.quitting.store(true);
    if (g_app.ipc_fd >= 0) {
        ::shutdown(g_app.ipc_fd, SHUT_RDWR);
        ::close(g_app.ipc_fd);
        g_app.ipc_fd = -1;
    }
    if (g_app.ipc_thread.joinable()) g_app.ipc_thread.join();
    if (!g_app.sock_path.empty()) ::unlink(g_app.sock_path.c_str());
}

static void print_help() {
    std::cout << "WinkUp " << updater::kCurrentVersion << " (Linux GTK3 + WebKitGTK)\n"
              << "Usage: winkup [OPTION]\n"
              << "  --console       Open or focus the WinkUp console window (default)\n"
              << "  --lookup        Translate current selection at cursor (great for Wayland shortcuts)\n"
              << "  --ocr           Trigger screenshot OCR capture\n"
              << "  --toggle-pause  Pause or resume global selection lookup\n"
              << "  --quit          Exit the running WinkUp instance\n"
              << "  --version       Show version information\n"
              << "  --help          Show this help message\n";
}

} // namespace

int main(int argc, char* argv[]) {
    std::string cli_cmd = "console";
    bool explicit_action = false;
    for (int i = 1; i < argc; ++i) {
        std::string arg = argv[i];
        if (arg == "--version" || arg == "-v") {
            std::cout << "WinkUp " << updater::kCurrentVersion << "\n";
            return 0;
        }
        if (arg == "--help" || arg == "-h") {
            print_help();
            return 0;
        }
        if (arg == "--lookup")       { cli_cmd = "lookup"; explicit_action = true; }
        else if (arg == "--ocr")     { cli_cmd = "ocr"; explicit_action = true; }
        else if (arg == "--console") { cli_cmd = "console"; explicit_action = true; }
        else if (arg == "--toggle-pause") { cli_cmd = "toggle-pause"; explicit_action = true; }
        else if (arg == "--quit")    { cli_cmd = "quit"; explicit_action = true; }
    }

    // If another instance is already running, forward CLI command and exit immediately
    if (try_send_ipc_command(cli_cmd)) {
        return 0;
    }
    if (cli_cmd == "quit") {
        return 0;
    }

    std::signal(SIGPIPE, SIG_IGN);
    gtk_init(&argc, &argv);

    selection::init();
    WebViewWindow::init_shared_context(utf::ui_dir().string());

    auto data_root = utf::data_dir();
    g_app.storage.init((data_root / "userdata.sqlite").string());
    g_app.config = g_app.storage.load_config();
    if (telemetry::ensure_device_id(g_app.config)) {
        g_app.storage.save_config(g_app.config);
    }
    g_app.dict_mgr = std::make_unique<DictManager>(g_app.storage);

    start_ipc_server();
    build_tray_icon();

    // Start X11 global input monitor (cleanly no-ops on Wayland where shortcuts use `winkup --lookup` / `--ocr`)
    input_monitor::update_config(g_app.config);
    input_monitor::Callbacks cbs;
    cbs.on_start_hold = [](ScreenPoint pt) {
        run_on_main([pt]() {
            telemetry::stop();
    cancel_hold_timer();
            g_app.hold_pt = pt;
            g_app.hold_last_move_ms = utf::now_ms();
            g_app.hold_triggered = false;
            g_app.hold_timer_id = g_timeout_add(30, on_hold_timer_tick, nullptr);
        });
    };
    cbs.on_cancel_hold = []() {
        run_on_main([]() { cancel_hold_timer(); });
    };
    cbs.on_force_trigger = [](ScreenPoint pt) {
        run_on_main([pt]() { trigger_lookup_at(pt, true); });
    };
    cbs.on_ctrl_click_trigger = [](ScreenPoint pt) {
        run_on_main([pt]() {
            if (g_app.paused || ocr::is_snipping()) return;
            if (selection::is_foreground_blacklisted(g_app.config.blacklist)) return;
            uint64_t seq = ++g_app.lookup_seq;
            AppConfig cfg_copy = g_app.config;
            std::thread([pt, seq, cfg_copy]() {
                std::string word = utf::normalize_pdf_text(selection::capture_word_at(pt, cfg_copy.ctrl_click_mode));
                if (!word.empty() && seq == g_app.lookup_seq.load()) {
                    run_lookup_pipeline(word, pt, seq, cfg_copy, false, false);
                }
            }).detach();
        });
    };
    cbs.on_ocr_trigger = []() {
        run_on_main([]() { trigger_ocr_snip(); });
    };
    cbs.on_dismiss_popup = []() {
        run_on_main([]() {
            if (!g_app.popup_pinned) {
                ++g_app.lookup_seq;
                g_app.popup_win.hide();
                sync_popup_monitor_state();
            }
        });
    };
    input_monitor::start(std::move(cbs));

    g_app.dict_mgr->warm_up(g_app.config);
    telemetry::start(g_app.config);

    if (explicit_action && cli_cmd == "lookup") {
        g_idle_add(+[](gpointer) -> gboolean {
            trigger_lookup_at(selection::get_cursor_pos(), true);
            return G_SOURCE_REMOVE;
        }, nullptr);
    } else if (explicit_action && cli_cmd == "ocr") {
        g_idle_add(+[](gpointer) -> gboolean {
            trigger_ocr_snip();
            return G_SOURCE_REMOVE;
        }, nullptr);
    } else {
        open_console_window();
    }

    // Silent update check shortly after startup
    std::thread([]() {
        std::this_thread::sleep_for(std::chrono::milliseconds(2500));
        if (!g_app.quitting.load()) start_update_check(true);
    }).detach();

    gtk_main();

    telemetry::stop();
    cancel_hold_timer();
    input_monitor::stop();
    stop_ipc_server();
    g_app.console_win.destroy();
    g_app.popup_win.destroy();
    g_app.dict_mgr.reset();
    g_app.storage.close();
    if (g_app.indicator_lib) {
        ::dlclose(g_app.indicator_lib);
        g_app.indicator_lib = nullptr;
    }
    return 0;
}
