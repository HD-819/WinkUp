#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <shellapi.h>
#include <commdlg.h>
#include <objbase.h>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <fstream>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "types.h"
#include "utf_util.h"
#include "storage.h"
#include "dict_manager.h"
#include "selection.h"
#include "hook.h"
#include "webview_host.h"
#include "ocr.h"
#include "updater.h"
#include "resource.h"
#include "../third_party/json/json.hpp"

using json = nlohmann::json;

constexpr UINT WM_TRAY_ICON           = WM_APP + 1;
constexpr UINT WM_APP_LOOKUP_DONE     = WM_APP + 201;
constexpr UINT WM_APP_DL_PROGRESS     = WM_APP + 202;
constexpr UINT WM_APP_INPUT_DONE      = WM_APP + 203;
constexpr UINT WM_APP_LOOKUP_UPDATE   = WM_APP + 204;
constexpr UINT WM_APP_UPDATE_RESULT   = WM_APP + 205;
constexpr UINT WM_APP_UPDATE_PROGRESS = WM_APP + 206;
constexpr UINT WM_APP_INSTALLED_APPS  = WM_APP + 207;
constexpr UINT WM_APP_CONSOLE_MSG     = WM_APP + 208;
constexpr UINT WM_APP_OCR_INSTALL_DONE = WM_APP + 209;

constexpr UINT_PTR TIMER_HOLD            = 1;
constexpr UINT_PTR TIMER_HOOK_WATCHDOG   = 3;
constexpr UINT_PTR TIMER_CONSOLE_REFRESH = 4;
constexpr UINT_PTR TIMER_IDLE_TRIM       = 5;

constexpr UINT ID_TRAY_CONSOLE     = 1001;
constexpr UINT ID_TRAY_INCOGNITO   = 1002;
constexpr UINT ID_TRAY_PAUSE       = 1003;
constexpr UINT ID_TRAY_EXIT        = 1004;
constexpr UINT ID_TRAY_GEEK        = 1005;

struct QueuedConsoleMsg {
    std::string json;
    bool refresh_state = false;
};

struct PendingOcrInstall {
    std::string provider;
    std::string status;
    bool ok = false;
};

struct AppState {
    HINSTANCE hInst = nullptr;
    HWND msg_hwnd = nullptr;
    NOTIFYICONDATAW nid{};

    Storage storage;
    std::unique_ptr<DictManager> dict_mgr;
    AppConfig config;
    bool paused = false;
    bool popup_pinned = false;

    WebViewWindow popup_win;
    WebViewWindow console_win;

    std::wstring ui_dir;
    std::wstring wv_data_dir;

    POINT hold_pt{0, 0};
    uint64_t hold_last_move_tick = 0;
    bool hold_triggered = false;
    bool hold_saw_ibeam = false;

    POINT last_watchdog_cursor{0, 0};
    bool has_watchdog_cursor = false;

    std::atomic<uint64_t> lookup_seq{0};
    std::atomic<uint64_t> input_seq{0};
    std::atomic<bool> update_busy{false};
    std::atomic<bool> apps_scan_busy{false};

    std::mutex pending_mu;
    std::string pending_popup_json;
    POINT pending_popup_anchor{0, 0};
    bool pending_popup_has_anchor = false;

    std::vector<QueuedConsoleMsg> pending_console_msgs;
    std::vector<PendingOcrInstall> pending_ocr_installs;
    std::string pending_input_json;
    std::string pending_update_json;
    std::string pending_update_prog_json;
    std::string pending_apps_json;
    std::string cached_apps_json;
};

static AppState g_app;

// Serialize JSON safely: legacy database rows may contain invalid UTF-8 bytes, which would
// otherwise make nlohmann::json::dump() throw and silently drop the whole payload.
static std::string dump_json(const json& j) {
    return j.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace);
}

static void schedule_idle_trim(UINT override_ms = 0) {
    if (!g_app.msg_hwnd) return;
    // Keep popup & SQLite hot during active reading; only deep-suspend after long idle (5 min, or 60s in Geek Mode)
    UINT delay_ms = override_ms > 0 ? override_ms : (g_app.config.geek_mode ? 60000u : 300000u);
    SetTimer(g_app.msg_hwnd, TIMER_IDLE_TRIM, delay_ms, nullptr);
}

static void enqueue_console_msg(std::string msg, bool refresh_state = false) {
    {
        std::lock_guard<std::mutex> lk(g_app.pending_mu);
        g_app.pending_console_msgs.push_back({std::move(msg), refresh_state});
    }
    PostMessageW(g_app.msg_hwnd, WM_APP_CONSOLE_MSG, 0, 0);
}

static void post_popup_payload(std::string payload, POINT pt, bool update_in_place) {
    {
        std::lock_guard<std::mutex> lk(g_app.pending_mu);
        g_app.pending_popup_json = std::move(payload);
        g_app.pending_popup_anchor = pt;
        g_app.pending_popup_has_anchor = true;
    }
    PostMessageW(g_app.msg_hwnd, update_in_place ? WM_APP_LOOKUP_UPDATE : WM_APP_LOOKUP_DONE, 0, 0);
}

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

static json lookup_to_json(const LookupResponse& r, const AppConfig& cfg, bool pending_online = false, bool privacy_confirm = false) {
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

static void sync_popup_hook_state() {
    input_hook::set_popup_state(g_app.popup_win.hwnd(), g_app.popup_win.is_visible(), g_app.popup_pinned);
}

static void handle_popup_message(const std::string& raw);

static void ensure_popup_created() {
    if (!g_app.popup_win.is_created()) {
        g_app.popup_win.create_popup(
            g_app.hInst, g_app.ui_dir, g_app.wv_data_dir,
            handle_popup_message, g_app.config.acrylic_enabled && !g_app.config.geek_mode);
        sync_popup_hook_state();
    }
}

static void copy_utf8_to_clipboard(const std::string& text) {
    std::wstring w = utf::to_wide(text);
    if (!OpenClipboard(g_app.msg_hwnd)) return;
    EmptyClipboard();
    size_t bytes = (w.size() + 1) * sizeof(wchar_t);
    HGLOBAL hMem = GlobalAlloc(GMEM_MOVEABLE, bytes);
    if (hMem) {
        void* dst = GlobalLock(hMem);
        if (dst) {
            memcpy(dst, w.c_str(), bytes);
            GlobalUnlock(hMem);
            if (!SetClipboardData(CF_UNICODETEXT, hMem)) {
                GlobalFree(hMem);
            }
        } else {
            GlobalFree(hMem);
        }
    }
    CloseClipboard();
}

static void open_console_window();

static void send_console_full_state() {
    if (!g_app.console_win.is_created()) return;
    auto vocab = g_app.storage.list_vocab("", 500);
    auto folders = g_app.storage.list_vocab_folders();
    auto hist  = g_app.storage.list_history("", 20, 0);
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
        {"platform", "windows"},
        {"app_version", updater::kCurrentVersion},
        {"config", config_to_json(g_app.config)},
        {"catalog", catalog_to_json(g_app.dict_mgr->get_catalog())},
        {"ocr_installed", ocr::is_installed()},
        {"ocr_providers", {
            {"winrt", ocr::is_provider_installed("winrt")},
            {"rapidocr", ocr::is_provider_installed("rapidocr")},
            {"ocrspace", ocr::is_provider_installed("ocrspace")},
            {"vision_ai", ocr::is_provider_installed("vision_ai")},
            {"tesseract", false}
        }},
        {"vocab", v_arr},
        {"vocab_folders", f_arr},
        {"history", h_arr},
        {"history_total", hist_total}
    };
    g_app.console_win.post_json(dump_json(payload));
}

static void trigger_lookup_with_text_cfg(const std::string& raw_text, POINT pt, AppConfig cfg_copy,
                                         bool force_online = false, bool reuse_open_popup = false);
static void trigger_lookup_with_text(const std::string& raw_text, POINT pt,
                                     bool force_online = false, bool reuse_open_popup = false);

static void handle_popup_message(const std::string& raw) {
    try {
        auto j = json::parse(raw);
        std::string action = j.value("action", "");

        if (action == "ready") {
            g_app.popup_win.mark_page_ready();
            if (!g_app.popup_win.is_active()) {
                schedule_idle_trim(8000);
            }
        } else if (action == "close") {
            ++g_app.lookup_seq;
            g_app.popup_pinned = false;
            g_app.popup_win.hide();
            sync_popup_hook_state();
            schedule_idle_trim();
        } else if (action == "resize") {
            int w = j.value("width", 372);
            int h = j.value("height", 280);
            if (w < 240) w = 240; if (w > 540) w = 540;
            if (h < 56) h = 56; if (h > 560) h = 560;
            g_app.popup_win.resize_popup(w, h);
            sync_popup_hook_state();
        } else if (action == "set_pin") {
            g_app.popup_pinned = j.value("pinned", false);
            sync_popup_hook_state();
        } else if (action == "begin_drag") {
            g_app.popup_win.begin_drag();
        } else if (action == "open_console") {
            open_console_window();
        } else if (action == "copy_text") {
            copy_utf8_to_clipboard(j.value("text", ""));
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
                    // Non-empty note automatically saves/updates the word in vocabulary book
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
                POINT pt{};
                GetCursorPos(&pt);
                trigger_lookup_with_text(q, pt, /*force_online=*/true, /*reuse_open_popup=*/true);
            }
        }
    } catch (...) {}
}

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
        {
            std::lock_guard<std::mutex> lk(g_app.pending_mu);
            g_app.pending_update_json = dump_json(msg);
        }
        PostMessageW(g_app.msg_hwnd, WM_APP_UPDATE_RESULT, 0, 0);
    }).detach();
}

static void start_update_download(const std::string& url, const std::string& sha256) {
    if (g_app.update_busy.exchange(true)) return;
    std::thread([url, sha256]() {
        auto push_prog = [](int pct, const std::string& stage, bool done, bool ok, const std::string& err) {
            json msg = {
                {"type", "update_progress"},
                {"progress", pct},
                {"stage", stage},
                {"done", done},
                {"ok", ok},
                {"error", err}
            };
            {
                std::lock_guard<std::mutex> lk(g_app.pending_mu);
                g_app.pending_update_prog_json = dump_json(msg);
            }
            PostMessageW(g_app.msg_hwnd, WM_APP_UPDATE_PROGRESS, (done && ok) ? 1 : 0, 0);
        };

        std::string err;
        bool ok = updater::download_and_launch_installer(
            url, sha256,
            [&](int pct, const std::string& st) { push_prog(pct, st, false, false, ""); },
            err);
        g_app.update_busy.store(false);
        if (ok) {
            push_prog(100, "已启动新版安装程序，正在退出旧版…", true, true, "");
        } else {
            push_prog(0, "更新失败", true, false, err);
        }
    }).detach();
}

static void scan_installed_apps_async(bool force_refresh) {
    if (!force_refresh) {
        std::lock_guard<std::mutex> lk(g_app.pending_mu);
        if (!g_app.cached_apps_json.empty()) {
            g_app.pending_apps_json = g_app.cached_apps_json;
            PostMessageW(g_app.msg_hwnd, WM_APP_INSTALLED_APPS, 0, 0);
            return;
        }
    }
    if (g_app.apps_scan_busy.exchange(true)) return;

    std::thread([]() {
        struct BusyReset {
            ~BusyReset() { g_app.apps_scan_busy.store(false); }
        } guard;

        const char* ps_code = R"PS(
$ErrorActionPreference = 'SilentlyContinue'
[Console]::OutputEncoding = [System.Text.Encoding]::UTF8
Add-Type -AssemblyName System.Drawing

$map = @{}
function Add-App($name, $exePath) {
    if (-not $exePath) { return }
    $p = $exePath.Trim().Trim('"')
    if ($p -match '^([^,]+\.exe)') { $p = $Matches[1].Trim('"') }
    if (-not ($p -match '\.exe$')) { return }
    if (-not (Test-Path -LiteralPath $p)) { return }
    $proc = [IO.Path]::GetFileName($p)
    $low = $proc.ToLowerInvariant()
    if ($low -match '^(unins|uninstall|setup|install|update|updater|crash|helper|winkup)') { return }
    if ($map.ContainsKey($low)) { return }
    $disp = if ($name) { $name.Trim() } else { [IO.Path]::GetFileNameWithoutExtension($p) }
    $iconB64 = ""
    try {
        $ico = [System.Drawing.Icon]::ExtractAssociatedIcon($p)
        if ($ico) {
            $bmp = New-Object System.Drawing.Bitmap(20, 20)
            $g = [System.Drawing.Graphics]::FromImage($bmp)
            $g.InterpolationMode = [System.Drawing.Drawing2D.InterpolationMode]::HighQualityBicubic
            $g.DrawIcon($ico, (New-Object System.Drawing.Rectangle(0, 0, 20, 20)))
            $g.Dispose()
            $ms = New-Object System.IO.MemoryStream
            $bmp.Save($ms, [System.Drawing.Imaging.ImageFormat]::Png)
            $iconB64 = "data:image/png;base64," + [Convert]::ToBase64String($ms.ToArray())
            $ms.Dispose(); $bmp.Dispose(); $ico.Dispose()
        }
    } catch {}
    $map[$low] = [ordered]@{ name = $disp; proc = $proc; icon = $iconB64 }
}

# 1. Running windowed apps first
Get-Process | Where-Object { $_.MainWindowHandle -ne 0 -and $_.Path } | ForEach-Object {
    $desc = $_.MainModule.FileVersionInfo.FileDescription
    Add-App $(if ($desc) { $desc } else { $_.ProcessName }) $_.Path
}

# 2. Installed desktop apps from Uninstall registry hives
$hives = @(
    'HKLM:\SOFTWARE\Microsoft\Windows\CurrentVersion\Uninstall\*',
    'HKLM:\SOFTWARE\WOW6432Node\Microsoft\Windows\CurrentVersion\Uninstall\*',
    'HKCU:\SOFTWARE\Microsoft\Windows\CurrentVersion\Uninstall\*'
)
foreach ($h in $hives) {
    Get-ItemProperty $h | Where-Object { $_.DisplayName } | ForEach-Object {
        $exe = $_.DisplayIcon
        if (-not $exe -and $_.InstallLocation -and (Test-Path $_.InstallLocation)) {
            $cand = Get-ChildItem -LiteralPath $_.InstallLocation -Filter '*.exe' -File | Where-Object { $_.Name -notmatch 'unins|setup|update' } | Select-Object -First 1
            if ($cand) { $exe = $cand.FullName }
        }
        Add-App $_.DisplayName $exe
    }
}

$list = $map.Values | Sort-Object { $_.name } | Select-Object -First 160
$out = @{ type = "installed_apps"; apps = @($list) } | ConvertTo-Json -Depth 4 -Compress
[Console]::Out.Write($out)
)PS";
        wchar_t td[MAX_PATH] = {};
        GetTempPathW(MAX_PATH, td);
        std::wstring ps_path = std::wstring(td) + L"winkup_scan_apps_"
            + std::to_wstring(GetCurrentProcessId()) + L"_" + std::to_wstring(GetTickCount64()) + L".ps1";
        {
            std::ofstream fout(ps_path, std::ios::binary);
            if (!fout.is_open()) return;
            fout << ps_code;
        }
        SECURITY_ATTRIBUTES sa{}; sa.nLength = sizeof(sa); sa.bInheritHandle = TRUE;
        HANDLE hRead = nullptr, hWrite = nullptr;
        if (!CreatePipe(&hRead, &hWrite, &sa, 0)) {
            DeleteFileW(ps_path.c_str());
            return;
        }
        SetHandleInformation(hRead, HANDLE_FLAG_INHERIT, 0);

        std::wstring cmd = L"powershell.exe -NoProfile -NonInteractive -ExecutionPolicy Bypass -File \"" + ps_path + L"\"";
        STARTUPINFOW si{}; si.cb = sizeof(si);
        si.dwFlags = STARTF_USESHOWWINDOW | STARTF_USESTDHANDLES;
        si.wShowWindow = SW_HIDE;
        si.hStdOutput = hWrite;
        si.hStdError = hWrite;

        PROCESS_INFORMATION pi{};
        std::string output;
        if (CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi)) {
            CloseHandle(hWrite);
            char buf[8192];
            const uint64_t deadline = GetTickCount64() + 15000;
            while (true) {
                DWORD avail = 0;
                if (PeekNamedPipe(hRead, nullptr, 0, nullptr, &avail, nullptr) && avail > 0) {
                    DWORD to_read = avail > sizeof(buf) ? sizeof(buf) : avail;
                    DWORD rd = 0;
                    if (ReadFile(hRead, buf, to_read, &rd, nullptr) && rd > 0) {
                        output.append(buf, rd);
                        continue;
                    }
                }
                DWORD wait_res = WaitForSingleObject(pi.hProcess, 20);
                if (wait_res == WAIT_OBJECT_0) {
                    while (PeekNamedPipe(hRead, nullptr, 0, nullptr, &avail, nullptr) && avail > 0) {
                        DWORD to_read = avail > sizeof(buf) ? sizeof(buf) : avail;
                        DWORD rd = 0;
                        if (!ReadFile(hRead, buf, to_read, &rd, nullptr) || rd == 0) break;
                        output.append(buf, rd);
                    }
                    break;
                }
                if (GetTickCount64() >= deadline) {
                    TerminateProcess(pi.hProcess, 1);
                    WaitForSingleObject(pi.hProcess, 1000);
                    output.clear();
                    break;
                }
            }
            CloseHandle(pi.hProcess);
            CloseHandle(pi.hThread);
        } else {
            CloseHandle(hWrite);
        }
        CloseHandle(hRead);
        DeleteFileW(ps_path.c_str());

        output = utf::trim(output);
        if (!output.empty() && output.front() == '{') {
            std::lock_guard<std::mutex> lk(g_app.pending_mu);
            g_app.cached_apps_json = output;
            g_app.pending_apps_json = std::move(output);
            PostMessageW(g_app.msg_hwnd, WM_APP_INSTALLED_APPS, 0, 0);
        }
    }).detach();
}

static void handle_console_message(const std::string& raw) {
    try {
        auto j = json::parse(raw);
        std::string action = j.value("action", "");

        if (action == "get_state") {
            send_console_full_state();
        } else if (action == "hide_to_tray") {
            g_app.console_win.destroy();
            schedule_idle_trim();
        } else if (action == "exit_app") {
            g_app.console_win.destroy();
            PostQuitMessage(0);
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
            g_app.config.hold_duration_ms = c.value("hold_duration_ms", g_app.config.hold_duration_ms);
            if (g_app.config.hold_duration_ms < 120) g_app.config.hold_duration_ms = 120;
            if (g_app.config.hold_duration_ms > 1000) g_app.config.hold_duration_ms = 1000;
            g_app.config.trigger_middle_click = c.value("trigger_middle_click", g_app.config.trigger_middle_click);
            g_app.config.trigger_ctrl_click = c.value("trigger_ctrl_click", g_app.config.trigger_ctrl_click);
            g_app.config.ctrl_click_mode = c.value("ctrl_click_mode", g_app.config.ctrl_click_mode);
            g_app.config.trigger_hotkey = c.value("trigger_hotkey", g_app.config.trigger_hotkey);
            g_app.config.hotkey_mode = c.value("hotkey_mode", g_app.config.hotkey_mode);
            g_app.config.theme = c.value("theme", g_app.config.theme);
            g_app.config.ui_lang = c.value("ui_lang", g_app.config.ui_lang);
            g_app.config.acrylic_enabled = c.value("acrylic_enabled", g_app.config.acrylic_enabled);
            g_app.config.incognito_mode = c.value("incognito_mode", g_app.config.incognito_mode);
            g_app.config.font_size = c.value("font_size", g_app.config.font_size);
            if (g_app.config.font_size < 11) g_app.config.font_size = 11;
            if (g_app.config.font_size > 20) g_app.config.font_size = 20;
            g_app.config.animations_enabled = c.value("animations_enabled", g_app.config.animations_enabled);
            g_app.config.preferred_source = c.value("preferred_source", g_app.config.preferred_source);
            g_app.config.silent_on_close = c.value("silent_on_close", g_app.config.silent_on_close);
            g_app.config.online_fallback = c.value("online_fallback", g_app.config.online_fallback);
            g_app.config.online_engine = c.value("online_engine", g_app.config.online_engine);
            g_app.config.tts_source = c.value("tts_source", g_app.config.tts_source);
            g_app.config.privacy_mode = c.value("privacy_mode", g_app.config.privacy_mode);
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
            input_hook::update_config(g_app.config);
            g_app.dict_mgr->clear_cache();

            bool dark = (g_app.config.theme == "dark");
            if (g_app.config.theme == "auto") {
                DWORD val = 1, sz = sizeof(val);
                if (RegGetValueW(HKEY_CURRENT_USER,
                    L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize",
                    L"AppsUseLightTheme", RRF_RT_REG_DWORD, nullptr, &val, &sz) == ERROR_SUCCESS) {
                    dark = (val == 0);
                }
            }
            g_app.popup_win.apply_backdrop(dark, g_app.config.acrylic_enabled && !g_app.config.geek_mode);
            g_app.console_win.apply_backdrop(dark, g_app.config.acrylic_enabled);
            if (g_app.config.geek_mode) schedule_idle_trim();
            send_console_full_state();
        } else if (action == "set_geek_mode") {
            g_app.config.geek_mode = j.value("enabled", false);
            g_app.storage.save_config(g_app.config);
            bool dark = (g_app.config.theme == "dark");
            if (g_app.config.theme == "auto") {
                DWORD val = 1, sz = sizeof(val);
                if (RegGetValueW(HKEY_CURRENT_USER,
                    L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize",
                    L"AppsUseLightTheme", RRF_RT_REG_DWORD, nullptr, &val, &sz) == ERROR_SUCCESS) {
                    dark = (val == 0);
                }
            }
            g_app.popup_win.apply_backdrop(dark, g_app.config.acrylic_enabled && !g_app.config.geek_mode);
            if (g_app.config.geek_mode) schedule_idle_trim();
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
            std::string prov = j.value("provider", "winrt");
            if (prov == "rapidocr") {
                json tip = {{"type", "toast"}, {"ok", true}, {"message", "正在下载 RapidOCR (PP-OCRv4 ~24 MB)，请稍候…"}};
                g_app.console_win.post_json(dump_json(tip));
            }
            std::thread([prov]() {
                std::string status;
                bool ok = ocr::install_pack(status, prov);
                // Marshal config mutation & UI toast back to STA UI thread (zero data race on g_app.config)
                {
                    std::lock_guard<std::mutex> lk(g_app.pending_mu);
                    g_app.pending_ocr_installs.push_back({prov, std::move(status), ok});
                }
                PostMessageW(g_app.msg_hwnd, WM_APP_OCR_INSTALL_DONE, 0, 0);
            }).detach();
        } else if (action == "uninstall_ocr_pack") {
            std::string prov = j.value("provider", "winrt");
            ocr::uninstall_pack(prov);
            json toast = {{"type", "toast"}, {"ok", true}, {"message", "OCR 拓展包已卸载"}};
            g_app.console_win.post_json(dump_json(toast));
            send_console_full_state();
        } else if (action == "set_ocr_provider") {
            std::string prov = j.value("provider", "winrt");
            g_app.config.ocr_provider = prov;
            g_app.storage.save_config(g_app.config);
            send_console_full_state();
        } else if (action == "start_ocr_snip") {
            PostMessageW(g_app.msg_hwnd, WM_APP_OCR_TRIGGER, 0, 0);
        } else if (action == "load_history") {
            std::string filter = j.value("filter", "");
            int limit  = j.value("limit", 20);
            int offset = j.value("offset", 0);
            if (limit < 1) limit = 20; if (limit > 100) limit = 100;
            if (offset < 0) offset = 0;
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
            json resp = {
                {"type", "history_page"},
                {"items", h_arr},
                {"total", total},
                {"offset", offset},
                {"filter", filter}
            };
            g_app.console_win.post_json(dump_json(resp));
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
                        json msg = lookup_to_json(resp, cfg_copy, false, /*privacy_confirm=*/true);
                        msg["type"] = "input_result";
                        {
                            std::lock_guard<std::mutex> lk(g_app.pending_mu);
                            g_app.pending_input_json = dump_json(msg);
                        }
                        PostMessageW(g_app.msg_hwnd, WM_APP_INPUT_DONE, 0, 0);
                        return;
                    }
                    if (pending) {
                        resp = g_app.dict_mgr->complete_online_lookup(resp, cfg_copy, !cfg_copy.incognito_mode);
                        if (seq != g_app.input_seq.load()) return;
                    }
                    json msg = lookup_to_json(resp, cfg_copy, false, false);
                    msg["type"] = "input_result";
                    {
                        std::lock_guard<std::mutex> lk(g_app.pending_mu);
                        g_app.pending_input_json = dump_json(msg);
                    }
                    PostMessageW(g_app.msg_hwnd, WM_APP_INPUT_DONE, 0, 0);
                }).detach();
            }
        } else if (action == "download_dict") {
            std::string id = j.value("id", "");
            g_app.dict_mgr->start_download(id, [](const std::string& did, int pct, const std::string& st, bool done, bool ok) {
                json msg = {
                    {"type", "download_progress"},
                    {"id", did}, {"progress", pct}, {"status", st}, {"done", done}, {"ok", ok}
                };
                enqueue_console_msg(dump_json(msg), done);
            });
        } else if (action == "import_dict_dialog") {
            wchar_t file_buf[MAX_PATH] = {};
            OPENFILENAMEW ofn{};
            ofn.lStructSize = sizeof(ofn);
            ofn.hwndOwner = g_app.console_win.hwnd();
            ofn.lpstrFilter = L"词典文件 (*.csv;*.json;*.sqlite;*.db)\0*.csv;*.json;*.sqlite;*.db\0所有文件 (*.*)\0*.*\0";
            ofn.lpstrFile = file_buf;
            ofn.nMaxFile = MAX_PATH;
            ofn.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST;
            if (GetOpenFileNameW(&ofn)) {
                std::string err;
                bool ok = g_app.dict_mgr->import_local_file(utf::to_utf8(file_buf), "", err);
                json toast = {{"type", "toast"}, {"ok", ok}, {"message", ok ? "本地词典导入成功" : err}};
                g_app.console_win.post_json(dump_json(toast));
                send_console_full_state();
            }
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
                json toast = {{"type", "toast"}, {"ok", false}, {"message", "文件夹名称已存在或无效"}};
                g_app.console_win.post_json(dump_json(toast));
            }
        } else if (action == "rename_vocab_folder") {
            bool ok = g_app.storage.rename_vocab_folder(j.value("id", int64_t(0)), utf::trim(j.value("name", "")));
            send_console_full_state();
            if (!ok) {
                json toast = {{"type", "toast"}, {"ok", false}, {"message", "重命名失败：名称可能重复"}};
                g_app.console_win.post_json(dump_json(toast));
            }
        } else if (action == "delete_vocab_folder") {
            g_app.storage.delete_vocab_folder(j.value("id", int64_t(0)));
            send_console_full_state();
        } else if (action == "move_vocab_folder") {
            g_app.storage.move_vocab_folder(j.value("id", int64_t(0)), j.value("direction", 0));
            send_console_full_state();
        } else if (action == "export_vocab") {
            std::string fmt = j.value("format", "csv");
            wchar_t file_buf[MAX_PATH] = {};
            wcscpy_s(file_buf, fmt == "anki" ? L"winkup_anki.txt" : L"winkup_vocab.csv");
            OPENFILENAMEW ofn{};
            ofn.lStructSize = sizeof(ofn);
            ofn.hwndOwner = g_app.console_win.hwnd();
            ofn.lpstrFilter = fmt == "anki"
                ? L"Anki 制表符文本 (*.txt)\0*.txt\0"
                : L"CSV 表格 (*.csv)\0*.csv\0";
            ofn.lpstrFile = file_buf;
            ofn.nMaxFile = MAX_PATH;
            ofn.Flags = OFN_OVERWRITEPROMPT;
            if (GetSaveFileNameW(&ofn)) {
                std::string content = (fmt == "anki")
                    ? g_app.storage.export_vocab_anki_tsv()
                    : g_app.storage.export_vocab_csv();
                std::ofstream out(file_buf, std::ios::binary);
                out << content;
                out.close();
                json toast = {{"type", "toast"}, {"ok", true}, {"message", "生词本已导出"}};
                g_app.console_win.post_json(dump_json(toast));
            }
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
            scan_installed_apps_async(j.value("force", false));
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
        g_app.hInst, g_app.ui_dir, g_app.wv_data_dir,
        handle_console_message,
        []() {
            // Console closed by the user: exit when background-silent mode is unchecked
            if (!g_app.config.silent_on_close) {
                PostQuitMessage(0);
            } else {
                schedule_idle_trim();
            }
        },
        g_app.config.acrylic_enabled
    );
}

static void run_lookup_pipeline(const std::string& text, POINT pt, uint64_t seq,
                                AppConfig cfg_copy, bool force_online, bool show_loading_first,
                                bool reuse_open_popup = false) {
    if (cfg_copy.privacy_mode) cfg_copy.incognito_mode = true;
    if (force_online) {
        cfg_copy.online_fallback = true;
        cfg_copy.preferred_source = "online";
    }

    // Phase 1: check local SQLite dicts first (< 1ms indexed lookup).
    // If local dicts hit immediately, emit the real result directly in ONE shot (skipping the
    // redundant "解析中…" frame and extra WebView2 DOM reflow). Only show "解析中…" first when
    // local lookup misses and we genuinely need to wait for the network.
    bool pending_online = false;
    auto resp = g_app.dict_mgr->lookup(text, cfg_copy, !cfg_copy.incognito_mode, &pending_online);
    if (seq != g_app.lookup_seq.load()) return;

    // Privacy mode gate: if local lookup misses and user has not confirmed online lookup,
    // pause and prompt before sending text to external servers.
    if (!force_online && cfg_copy.privacy_mode && resp.entries.empty() && pending_online) {
        bool in_place = reuse_open_popup && g_app.popup_win.is_active();
        post_popup_payload(dump_json(lookup_to_json(resp, cfg_copy, false, /*privacy_confirm=*/true)), pt, in_place);
        return;
    }

    const bool will_run_phase2 = pending_online && (force_online || !cfg_copy.privacy_mode);
    const bool waiting_pure_online = resp.entries.empty() && will_run_phase2;
    auto phase1_time = std::chrono::steady_clock::now();

    if (waiting_pure_online && show_loading_first) {
        // Local dict missed -> show loading card immediately while online request runs
        json lj = lookup_to_json(resp, cfg_copy, true, false);
        lj["loading_text"] = force_online ? "正在请求在线翻译…" : "解析中…";
        bool in_place = (force_online || reuse_open_popup) && g_app.popup_win.is_active();
        post_popup_payload(dump_json(lj), pt, in_place);
    } else if (!force_online || !will_run_phase2) {
        // Local dict hit (or cache hit) -> pop up the complete result directly in one shot
        bool in_place = reuse_open_popup && g_app.popup_win.is_active();
        post_popup_payload(dump_json(lookup_to_json(resp, cfg_copy, will_run_phase2, false)), pt, in_place);
    }

    // Phase 2: fetch online translation / bilingual examples
    if (will_run_phase2) {
        auto full = g_app.dict_mgr->complete_online_lookup(resp, cfg_copy, !cfg_copy.incognito_mode);
        if (seq != g_app.lookup_seq.load()) return;
        if (waiting_pure_online && !force_online) {
            while (seq == g_app.lookup_seq.load()) {
                auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
                    std::chrono::steady_clock::now() - phase1_time).count();
                if (elapsed >= 120) break;
                std::this_thread::sleep_for(std::chrono::milliseconds(20));
            }
            if (seq != g_app.lookup_seq.load()) return;
        }
        post_popup_payload(dump_json(lookup_to_json(full, cfg_copy, false, false)), pt, /*update_in_place=*/true);
    }
}

static void trigger_lookup_with_text_cfg(const std::string& raw_text, POINT pt, AppConfig cfg_copy,
                                         bool force_online, bool reuse_open_popup) {
    uint64_t seq = ++g_app.lookup_seq;
    std::thread([raw_text, pt, seq, cfg_copy, force_online, reuse_open_popup]() {
        CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
        run_lookup_pipeline(raw_text, pt, seq, cfg_copy, force_online, true, reuse_open_popup);
        CoUninitialize();
    }).detach();
}

static void trigger_lookup_with_text(const std::string& raw_text, POINT pt, bool force_online, bool reuse_open_popup) {
    trigger_lookup_with_text_cfg(raw_text, pt, g_app.config, force_online, reuse_open_popup);
}

static void trigger_lookup_at(POINT pt, bool verify_stable = false, bool initial_saw_ibeam = false,
                              uint64_t already_settled_ms = 0) {
    if (g_app.paused || ocr::is_snipping()) return;
    if (selection::is_foreground_blacklisted(g_app.config.blacklist)) return;

    uint64_t seq = ++g_app.lookup_seq;
    AppConfig cfg_copy = g_app.config;

    std::thread([pt, seq, cfg_copy, verify_stable, initial_saw_ibeam, already_settled_ms]() {
        CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
        POINT anchor = pt;
        bool saw_ibeam = initial_saw_ibeam || selection::is_text_cursor();

        if (verify_stable) {
            // Respect user's hold_duration_ms accurately (floor 120ms, no artificial 350ms+60ms inflation)
            const int target_ms = (std::max)(120, cfg_copy.hold_duration_ms);
            constexpr int step_ms = 25;
            int settled_ms = static_cast<int>(already_settled_ms);

            while (settled_ms < target_ms) {
                std::this_thread::sleep_for(std::chrono::milliseconds(step_ms));
                if (seq != g_app.lookup_seq.load() || !(GetAsyncKeyState(VK_LBUTTON) & 0x8000)) {
                    CoUninitialize();
                    return;
                }
                if (!saw_ibeam && selection::is_text_cursor()) {
                    saw_ibeam = true;
                }
                POINT cur{};
                GetCursorPos(&cur);
                int dx = cur.x - anchor.x;
                int dy = cur.y - anchor.y;
                if (dx * dx + dy * dy > 64) { // ~8px forgiving jitter radius
                    anchor = cur;
                    settled_ms = 0;
                    continue;
                }
                settled_ms += step_ms;
            }

            // Do NOT gate Ctrl+C on saw_ibeam (OneNote, PDF viewers, Electron apps often show custom cursors).
            // Only reject explicit non-text action cursors or verified non-text controls when not over I-beam.
            if (selection::is_non_text_action_cursor() ||
                (!saw_ibeam && selection::is_non_text_control_at(anchor))) {
                CoUninitialize();
                return;
            }

            // Detect OneNote specifically: OneNote ignores Ctrl+C while LBUTTON is held down (and may Ctrl+Drag).
            std::string fg_proc = utf::to_lower(selection::get_foreground_process_name());
            bool is_onenote = (fg_proc == "onenote.exe" || fg_proc == "onenoteim.exe");

            if (!is_onenote) {
                // Fast path (browsers, PDF, Electron, Word, editors): capture immediately while still holding!
                std::string text = utf::normalize_pdf_text(
                    selection::capture_text(anchor, /*allow_word_at_cursor=*/false, /*allow_ctrl_c=*/true));
                if (!text.empty() && seq == g_app.lookup_seq.load()) {
                    run_lookup_pipeline(text, anchor, seq, cfg_copy, false, true);
                    CoUninitialize();
                    return;
                }
            } else {
                // OneNote: try silent read-only UIA first; if empty while LBUTTON is down, defer to LBUTTONUP.
                std::string text = utf::normalize_pdf_text(
                    selection::capture_uia_only(anchor, /*allow_word_at_cursor=*/false));
                if (!text.empty() && seq == g_app.lookup_seq.load()) {
                    run_lookup_pipeline(text, anchor, seq, cfg_copy, false, true);
                    CoUninitialize();
                    return;
                }
            }

            // Fallback: if VK_LBUTTON is still held down (e.g. OneNote or app that commits selection on mouse-up),
            // arm pending release capture so releasing the mouse button triggers instant lookup.
            if ((GetAsyncKeyState(VK_LBUTTON) & 0x8000) != 0) {
                input_hook::set_pending_release_capture(true);
                if ((GetAsyncKeyState(VK_LBUTTON) & 0x8000) == 0 && input_hook::consume_pending_release_capture()) {
                    std::this_thread::sleep_for(std::chrono::milliseconds(15));
                    if (seq == g_app.lookup_seq.load()) {
                        std::string text = utf::normalize_pdf_text(
                            selection::capture_text(anchor, /*allow_word_at_cursor=*/false, /*allow_ctrl_c=*/true));
                        if (!text.empty() && seq == g_app.lookup_seq.load()) {
                            run_lookup_pipeline(text, anchor, seq, cfg_copy, false, true);
                        }
                    }
                }
                CoUninitialize();
                return;
            }

            // VK_LBUTTON was already released: capture directly with Ctrl+C fallback.
            std::string text = utf::normalize_pdf_text(
                selection::capture_text(anchor, /*allow_word_at_cursor=*/false, /*allow_ctrl_c=*/true));
            if (!text.empty() && seq == g_app.lookup_seq.load()) {
                run_lookup_pipeline(text, anchor, seq, cfg_copy, false, true);
            }
            CoUninitialize();
            return;
        }

        // Force trigger (hotkey / middle click): full UIA + Ctrl+C capture (including word-at-cursor)
        std::string text = utf::normalize_pdf_text(
            selection::capture_text(anchor, /*allow_word_at_cursor=*/true, /*allow_ctrl_c=*/true));
        if (text.empty() || seq != g_app.lookup_seq.load()) {
            CoUninitialize();
            return;
        }

        run_lookup_pipeline(text, anchor, seq, cfg_copy, false, true);
        CoUninitialize();
    }).detach();
}

static void show_tray_menu(HWND hwnd) {
    HMENU menu = CreatePopupMenu();
    AppendMenuW(menu, MF_STRING, ID_TRAY_CONSOLE, L"打开 WinkUp 控制台...");
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, MF_STRING | (g_app.config.geek_mode ? MF_CHECKED : 0),
                ID_TRAY_GEEK, L"极客模式 (极简低占用)");
    AppendMenuW(menu, MF_STRING | (g_app.config.incognito_mode ? MF_CHECKED : 0),
                ID_TRAY_INCOGNITO, L"无痕查词模式 (不计入历史)");
    AppendMenuW(menu, MF_STRING | (g_app.paused ? MF_CHECKED : 0),
                ID_TRAY_PAUSE, L"暂停全局划词");
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, MF_STRING, ID_TRAY_EXIT, L"退出 WinkUp");

    POINT pt{};
    GetCursorPos(&pt);
    SetForegroundWindow(hwnd);
    TrackPopupMenu(menu, TPM_RIGHTBUTTON, pt.x, pt.y, 0, hwnd, nullptr);
    DestroyMenu(menu);
}

static LRESULT CALLBACK tray_wnd_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
        case WM_TRAY_ICON:
            if (lp == WM_LBUTTONUP || lp == WM_LBUTTONDBLCLK) {
                open_console_window();
            } else if (lp == WM_RBUTTONUP) {
                show_tray_menu(hwnd);
            }
            return 0;

        case WM_COMMAND:
            switch (LOWORD(wp)) {
                case ID_TRAY_CONSOLE:
                    open_console_window();
                    break;
                case ID_TRAY_GEEK: {
                    g_app.config.geek_mode = !g_app.config.geek_mode;
                    g_app.storage.save_config(g_app.config);
                    bool dark = (g_app.config.theme == "dark");
                    if (g_app.config.theme == "auto") {
                        DWORD val = 1, sz = sizeof(val);
                        if (RegGetValueW(HKEY_CURRENT_USER,
                            L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize",
                            L"AppsUseLightTheme", RRF_RT_REG_DWORD, nullptr, &val, &sz) == ERROR_SUCCESS) {
                            dark = (val == 0);
                        }
                    }
                    g_app.popup_win.apply_backdrop(dark, g_app.config.acrylic_enabled && !g_app.config.geek_mode);
                    if (g_app.config.geek_mode) schedule_idle_trim();
                    send_console_full_state();
                    break;
                }
                case ID_TRAY_INCOGNITO:
                    g_app.config.incognito_mode = !g_app.config.incognito_mode;
                    g_app.storage.save_config(g_app.config);
                    send_console_full_state();
                    break;
                case ID_TRAY_PAUSE:
                    g_app.paused = !g_app.paused;
                    break;
                case ID_TRAY_EXIT:
                    PostQuitMessage(0);
                    break;
            }
            return 0;

        case WM_APP_START_HOLD:
            g_app.hold_pt = {static_cast<LONG>(wp), static_cast<LONG>(lp)};
            g_app.hold_last_move_tick = GetTickCount64();
            g_app.hold_triggered = false;
            g_app.hold_saw_ibeam = selection::is_text_cursor();
            input_hook::set_pending_release_capture(false);
            // Cheap 25ms poll: the mouse hook itself stays completely free of mouse-move work.
            SetTimer(hwnd, TIMER_HOLD, 25, nullptr);
            return 0;

        case WM_APP_CANCEL_HOLD:
            KillTimer(hwnd, TIMER_HOLD);
            return 0;

        case WM_POWERBROADCAST:
            if (wp == PBT_APMRESUMEAUTOMATIC || wp == PBT_APMRESUMESUSPEND) {
                input_hook::reinstall();
            }
            return TRUE;

        case WM_TIMER:
            if (wp == TIMER_CONSOLE_REFRESH) {
                KillTimer(hwnd, TIMER_CONSOLE_REFRESH);
                if (g_app.console_win.is_created()) send_console_full_state();
                return 0;
            }
            if (wp == TIMER_IDLE_TRIM) {
                KillTimer(hwnd, TIMER_IDLE_TRIM);
                const bool popup_idle = !g_app.popup_win.is_active();
                const bool console_closed = !g_app.console_win.is_created();
                if (popup_idle) {
                    g_app.popup_win.trim_memory(/*suspend_now=*/true);
                }
                if (g_app.dict_mgr) g_app.dict_mgr->trim_memory();
                g_app.storage.trim_memory();
                if (console_closed) {
                    std::lock_guard<std::mutex> lk(g_app.pending_mu);
                    g_app.cached_apps_json.clear();
                    g_app.cached_apps_json.shrink_to_fit();
                }
                WebViewWindow::trim_process_working_sets();
                return 0;
            }
            if (wp == TIMER_HOOK_WATCHDOG) {
                // Detect if Windows silently unhooked WH_MOUSE_LL/WH_KEYBOARD_LL (e.g. after UAC, lock, or spike):
                // Require recent OS input (<5s), actual cursor movement across ticks (prevents false triggers from
                // touch/gamepad), and >25s hook silence before reinstalling.
                POINT cur_pt{};
                GetCursorPos(&cur_pt);
                bool cursor_moved = g_app.has_watchdog_cursor &&
                                    (cur_pt.x != g_app.last_watchdog_cursor.x || cur_pt.y != g_app.last_watchdog_cursor.y);
                g_app.last_watchdog_cursor = cur_pt;
                g_app.has_watchdog_cursor = true;

                LASTINPUTINFO lii{};
                lii.cbSize = sizeof(lii);
                if (GetLastInputInfo(&lii)) {
                    DWORD now32 = GetTickCount();
                    DWORD since_user_input = now32 - lii.dwTime;
                    uint64_t hook_tick = input_hook::last_event_tick();
                    uint64_t now64 = GetTickCount64();
                    if (since_user_input < 5000 && cursor_moved && hook_tick > 0 && (now64 - hook_tick) > 25000) {
                        input_hook::reinstall();
                    }
                }
                return 0;
            }
            if (wp == TIMER_HOLD) {
                if (!(GetAsyncKeyState(VK_LBUTTON) & 0x8000)) {
                    KillTimer(hwnd, TIMER_HOLD);
                    return 0;
                }
                if (!g_app.hold_saw_ibeam && selection::is_text_cursor()) {
                    g_app.hold_saw_ibeam = true;
                }
                POINT cur{};
                GetCursorPos(&cur);
                uint64_t now = GetTickCount64();
                int dx = cur.x - g_app.hold_pt.x;
                int dy = cur.y - g_app.hold_pt.y;
                if (dx * dx + dy * dy > 64) {
                    if (g_app.hold_triggered) {
                        KillTimer(hwnd, TIMER_HOLD);
                        return 0;
                    }
                    g_app.hold_pt = cur;
                    g_app.hold_last_move_tick = now;
                    return 0;
                }
                uint64_t settled = now - g_app.hold_last_move_tick;
                if (!g_app.hold_triggered && settled >= 50) {
                    g_app.hold_triggered = true;
                    KillTimer(hwnd, TIMER_HOLD);
                    trigger_lookup_at(g_app.hold_pt, true, g_app.hold_saw_ibeam, settled);
                }
            }
            return 0;

        case WM_APP_FORCE_TRIGGER: {
            POINT pt{static_cast<LONG>(wp), static_cast<LONG>(lp)};
            trigger_lookup_at(pt);
            return 0;
        }

        case WM_APP_HOLD_RELEASE_LOOKUP: {
            if (g_app.paused || ocr::is_snipping()) return 0;
            if (selection::is_foreground_blacklisted(g_app.config.blacklist)) return 0;
            POINT pt{static_cast<LONG>(wp), static_cast<LONG>(lp)};
            uint64_t seq = ++g_app.lookup_seq;
            AppConfig cfg_copy = g_app.config;
            std::thread([pt, seq, cfg_copy]() {
                CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
                // Brief settle so OneNote/Word/Electron commits selection after WM_LBUTTONUP
                std::this_thread::sleep_for(std::chrono::milliseconds(15));
                if (seq != g_app.lookup_seq.load()) {
                    CoUninitialize();
                    return;
                }
                std::string text = utf::normalize_pdf_text(
                    selection::capture_text(pt, /*allow_word_at_cursor=*/false, /*allow_ctrl_c=*/true));
                if (!text.empty() && seq == g_app.lookup_seq.load()) {
                    run_lookup_pipeline(text, pt, seq, cfg_copy, false, true);
                }
                CoUninitialize();
            }).detach();
            return 0;
        }

        case WM_APP_CTRL_CLICK_TRIGGER: {
            if (g_app.paused || ocr::is_snipping()) return 0;
            if (selection::is_foreground_blacklisted(g_app.config.blacklist)) return 0;
            POINT pt{static_cast<LONG>(wp), static_cast<LONG>(lp)};
            uint64_t down_tick = input_hook::last_ctrl_click_down_tick();
            uint64_t now_tick = GetTickCount64();
            uint64_t elapsed_ms = (down_tick > 0 && now_tick >= down_tick) ? (now_tick - down_tick) : 100;
            uint64_t seq = ++g_app.lookup_seq;
            AppConfig cfg_copy = g_app.config;
            std::thread([pt, seq, cfg_copy, elapsed_ms]() {
                CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
                std::string word = utf::normalize_pdf_text(
                    selection::capture_word_at(pt, cfg_copy.ctrl_click_mode, elapsed_ms));
                if (!word.empty() && seq == g_app.lookup_seq.load()) {
                    run_lookup_pipeline(word, pt, seq, cfg_copy, false, true);
                }
                CoUninitialize();
            }).detach();
            return 0;
        }

        case WM_APP_OCR_TRIGGER: {
            if (g_app.paused || ocr::is_snipping()) return 0;
            g_app.popup_win.hide();
            sync_popup_hook_state();
            // Snapshot config on UI thread so worker OCR callbacks never race on g_app.config
            AppConfig cfg_snapshot = g_app.config;
            if (!ocr::is_installed()) {
                POINT pt{};
                GetCursorPos(&pt);
                LookupResponse r;
                r.query = "截图 OCR 翻译";
                r.error = "尚未安装「本地轻量 OCR 拓展包」，请点右下角齿轮前往「下载中心 -> 可选功能」一键安装。";
                post_popup_payload(dump_json(lookup_to_json(r, cfg_snapshot, false, false)), pt, false);
                return 0;
            }
            ocr::start_snip(
                g_app.hInst,
                cfg_snapshot,
                [cfg_snapshot](std::string text, POINT anchor, std::string err) {
                    if (!err.empty() || text.empty()) {
                        LookupResponse r;
                        r.query = "截图识别";
                        r.error = err.empty() ? "未识别到清晰文字" : err;
                        post_popup_payload(dump_json(lookup_to_json(r, cfg_snapshot, false, false)),
                                           anchor, g_app.popup_win.is_active());
                    } else {
                        trigger_lookup_with_text_cfg(text, anchor, cfg_snapshot, false, /*reuse_open_popup=*/true);
                    }
                },
                [cfg_snapshot](POINT anchor) {
                    // Immediately pop up the card showing "检测中…" right after selection release
                    ++g_app.lookup_seq;
                    LookupResponse r;
                    r.query = "截图识别";
                    r.is_word = true;
                    r.incognito = cfg_snapshot.incognito_mode || cfg_snapshot.privacy_mode;
                    json lj = lookup_to_json(r, cfg_snapshot, true, false);
                    lj["loading_text"] = "检测中，正在识别选区文字…";
                    post_popup_payload(dump_json(lj), anchor, false);
                }
            );
            return 0;
        }

        case WM_APP_DISMISS_POPUP:
            if (!g_app.popup_pinned) {
                ++g_app.lookup_seq;
                g_app.popup_win.hide();
                sync_popup_hook_state();
                schedule_idle_trim();
            }
            return 0;

        case WM_APP_LOOKUP_DONE: {
            std::string payload;
            POINT pt{0, 0};
            {
                std::lock_guard<std::mutex> lk(g_app.pending_mu);
                payload = std::move(g_app.pending_popup_json);
                g_app.pending_popup_json.clear();
                pt = g_app.pending_popup_anchor;
                g_app.pending_popup_has_anchor = false;
            }
            if (!payload.empty()) {
                KillTimer(hwnd, TIMER_IDLE_TRIM);
                ensure_popup_created();
                if (!g_app.popup_pinned || !g_app.popup_win.is_visible()) {
                    int init_w = g_app.config.geek_mode ? 344 : 372;
                    int init_h = g_app.config.geek_mode ? 200 : 280;
                    bool anim = g_app.config.animations_enabled && !g_app.config.geek_mode;
                    g_app.popup_win.show_popup_near(pt, init_w, init_h, anim);
                }
                g_app.popup_win.post_json(payload);
                sync_popup_hook_state();
                // Defer console refresh so popup reveal gets 100% of UI & WebView2 frame budget
                if (g_app.console_win.is_created()) {
                    SetTimer(hwnd, TIMER_CONSOLE_REFRESH, 750, nullptr);
                }
            }
            return 0;
        }

        case WM_APP_LOOKUP_UPDATE: {
            std::string payload;
            POINT pt{0, 0};
            bool has_anchor = false;
            {
                std::lock_guard<std::mutex> lk(g_app.pending_mu);
                payload = std::move(g_app.pending_popup_json);
                g_app.pending_popup_json.clear();
                pt = g_app.pending_popup_anchor;
                has_anchor = g_app.pending_popup_has_anchor;
                g_app.pending_popup_has_anchor = false;
            }
            if (!payload.empty()) {
                if (!g_app.popup_win.is_active()) {
                    // If the popup was closed or suspended while an async lookup/OCR was running,
                    // reopen it at the saved anchor point (including valid (0, 0) coordinates).
                    if (has_anchor) {
                        KillTimer(hwnd, TIMER_IDLE_TRIM);
                        ensure_popup_created();
                        int init_w = g_app.config.geek_mode ? 344 : 372;
                        int init_h = g_app.config.geek_mode ? 200 : 280;
                        bool anim = g_app.config.animations_enabled && !g_app.config.geek_mode;
                        g_app.popup_win.show_popup_near(pt, init_w, init_h, anim);
                    } else {
                        return 0;
                    }
                }
                g_app.popup_win.post_json(payload);
                sync_popup_hook_state();
                if (g_app.console_win.is_created()) {
                    SetTimer(hwnd, TIMER_CONSOLE_REFRESH, 750, nullptr);
                }
            }
            return 0;
        }

        case WM_APP_INPUT_DONE: {
            std::string payload;
            {
                std::lock_guard<std::mutex> lk(g_app.pending_mu);
                payload = std::move(g_app.pending_input_json);
                g_app.pending_input_json.clear();
            }
            if (g_app.console_win.is_created() && !payload.empty()) {
                g_app.console_win.post_json(payload);
                send_console_full_state();
            }
            return 0;
        }

        case WM_APP_CONSOLE_MSG: {
            std::vector<QueuedConsoleMsg> msgs;
            {
                std::lock_guard<std::mutex> lk(g_app.pending_mu);
                msgs.swap(g_app.pending_console_msgs);
            }
            bool need_refresh = false;
            if (g_app.console_win.is_created()) {
                for (const auto& m : msgs) {
                    if (!m.json.empty()) g_app.console_win.post_json(m.json);
                    if (m.refresh_state) need_refresh = true;
                }
                if (need_refresh) send_console_full_state();
            }
            return 0;
        }

        case WM_APP_OCR_INSTALL_DONE: {
            std::vector<PendingOcrInstall> installs;
            {
                std::lock_guard<std::mutex> lk(g_app.pending_mu);
                installs.swap(g_app.pending_ocr_installs);
            }
            for (const auto& item : installs) {
                if (item.ok) {
                    g_app.config.ocr_provider = item.provider;
                    g_app.storage.save_config(g_app.config);
                }
                if (g_app.console_win.is_created()) {
                    json toast = {{"type", "toast"}, {"ok", item.ok}, {"message", item.status}};
                    g_app.console_win.post_json(dump_json(toast));
                }
            }
            if (!installs.empty() && g_app.console_win.is_created()) {
                send_console_full_state();
            }
            return 0;
        }

        case WM_APP_DL_PROGRESS:
            return 0;

        case WM_APP_UPDATE_RESULT: {
            std::string payload;
            {
                std::lock_guard<std::mutex> lk(g_app.pending_mu);
                payload = std::move(g_app.pending_update_json);
                g_app.pending_update_json.clear();
            }
            if (g_app.console_win.is_created() && !payload.empty()) {
                g_app.console_win.post_json(payload);
            }
            return 0;
        }

        case WM_APP_UPDATE_PROGRESS: {
            std::string payload;
            {
                std::lock_guard<std::mutex> lk(g_app.pending_mu);
                payload = std::move(g_app.pending_update_prog_json);
                g_app.pending_update_prog_json.clear();
            }
            if (g_app.console_win.is_created() && !payload.empty()) {
                g_app.console_win.post_json(payload);
            }
            if (wp == 1) {
                // Installer launched successfully; exit current instance so files can be replaced cleanly
                PostQuitMessage(0);
            }
            return 0;
        }

        case WM_APP_INSTALLED_APPS: {
            std::string payload;
            {
                std::lock_guard<std::mutex> lk(g_app.pending_mu);
                payload = std::move(g_app.pending_apps_json);
                g_app.pending_apps_json.clear();
            }
            if (g_app.console_win.is_created() && !payload.empty()) {
                g_app.console_win.post_json(payload);
            }
            return 0;
        }

        case WM_DESTROY:
            PostQuitMessage(0);
            return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

int WINAPI wWinMain(HINSTANCE hInst, HINSTANCE, PWSTR lpCmdLine, int) {
    // Single instance check
    HANDLE hMutex = CreateMutexW(nullptr, TRUE, L"Global\\WinkUpSingleInstanceMutex");
    if (GetLastError() == ERROR_ALREADY_EXISTS) {
        HWND existing = FindWindowW(L"WinkUpConsoleClass", nullptr);
        if (existing) {
            ShowWindow(existing, SW_RESTORE);
            SetForegroundWindow(existing);
        } else if (HWND tray = FindWindowW(L"WinkUpTrayClass", nullptr)) {
            PostMessageW(tray, WM_COMMAND, ID_TRAY_CONSOLE, 0);
        }
        if (hMutex) CloseHandle(hMutex);
        return 0;
    }

    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);

    g_app.hInst = hInst;
    auto data_root = utf::data_dir();
    g_app.ui_dir = (utf::exe_dir() / L"ui").wstring();
    g_app.wv_data_dir = (data_root / L"webview2").wstring();

    // Init SQLite storage & dict manager
    std::string user_db = utf::to_utf8((data_root / L"userdata.sqlite").wstring());
    g_app.storage.init(user_db);
    g_app.config = g_app.storage.load_config();
    if (lpCmdLine && wcsstr(lpCmdLine, L"--first-run") != nullptr) {
        g_app.config.onboarding_done = false;
    }
    g_app.dict_mgr = std::make_unique<DictManager>(g_app.storage);

    // Create message-only coordinator window
    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = tray_wnd_proc;
    wc.hInstance = hInst;
    wc.lpszClassName = L"WinkUpTrayClass";
    RegisterClassExW(&wc);

    g_app.msg_hwnd = CreateWindowExW(0, L"WinkUpTrayClass", L"WinkUpHost",
                                     0, 0, 0, 0, 0, nullptr, nullptr, hInst, nullptr);
    selection::set_owner_hwnd(g_app.msg_hwnd);

    // Setup System Tray Icon
    HICON hTrayIcon = static_cast<HICON>(LoadImageW(
        hInst, MAKEINTRESOURCEW(IDI_APP_ICON), IMAGE_ICON,
        GetSystemMetrics(SM_CXSMICON), GetSystemMetrics(SM_CYSMICON), LR_DEFAULTCOLOR));
    g_app.nid.cbSize = sizeof(g_app.nid);
    g_app.nid.hWnd = g_app.msg_hwnd;
    g_app.nid.uID = 1;
    g_app.nid.uFlags = NIF_ICON | NIF_MESSAGE | NIF_TIP;
    g_app.nid.uCallbackMessage = WM_TRAY_ICON;
    g_app.nid.hIcon = hTrayIcon ? hTrayIcon : LoadIconW(nullptr, IDI_APPLICATION);
    wcscpy_s(g_app.nid.szTip, L"WinkUp - 全局划词翻译");
    Shell_NotifyIconW(NIM_ADD, &g_app.nid);

    // Pre-create hidden lightweight popup window (kept invisible & auto-suspended after 8s idle)
    g_app.popup_win.create_popup(hInst, g_app.ui_dir, g_app.wv_data_dir, handle_popup_message,
                                 g_app.config.acrylic_enabled && !g_app.config.geek_mode);

    // Install global mouse & keyboard hooks + lightweight 15s watchdog for silent OS unhook recovery
    input_hook::update_config(g_app.config);
    input_hook::install(g_app.msg_hwnd);
    SetTimer(g_app.msg_hwnd, TIMER_HOOK_WATCHDOG, 15000, nullptr);
    sync_popup_hook_state();

    // Warm up TLS pool lightly & UIA off the UI thread (SQLite dicts open lazily on demand)
    g_app.dict_mgr->warm_up(g_app.config);
    selection::warm_up();

    // Always open console window on app launch (no silent startup)
    open_console_window();

    // Schedule initial idle trim so hidden popup suspends shortly after startup
    schedule_idle_trim(8000);

    // Perform one silent background update check shortly after launch
    std::thread([]() {
        std::this_thread::sleep_for(std::chrono::milliseconds(2500));
        start_update_check(true);
    }).detach();

    MSG msg{};
    while (GetMessageW(&msg, nullptr, 0, 0)) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }

    input_hook::uninstall();
    selection::shutdown();
    Shell_NotifyIconW(NIM_DELETE, &g_app.nid);
    if (hTrayIcon) DestroyIcon(hTrayIcon);
    g_app.console_win.destroy();
    g_app.popup_win.destroy();
    WebViewWindow::release_shared_environment();
    g_app.dict_mgr.reset();
    g_app.storage.close();
    CoUninitialize();
    if (hMutex) CloseHandle(hMutex);
    return 0;
}
