#include "dict_manager.h"
#include "utf_util.h"
#include "../third_party/sqlite/sqlite3.h"
#include "../third_party/json/json.hpp"
#include <winhttp.h>
#include <algorithm>
#include <atomic>
#include <fstream>
#include <filesystem>
#include <thread>
#include <sstream>

using json = nlohmann::json;
namespace fs = std::filesystem;

// After a failed online request (e.g. translate endpoint unreachable without a proxy) skip further
// attempts for a short while so every lookup fails fast instead of stalling on network timeouts.
static std::atomic<uint64_t> g_online_down_until{0};

static bool is_mostly_cjk(const std::string& text) {
    size_t cjk_lead = 0;
    for (unsigned char c : text) {
        if (c >= 0xE4 && c <= 0xE9) ++cjk_lead;
    }
    // A CJK character is 3 UTF-8 bytes; treat the text as Chinese when >= 60% of bytes are CJK.
    return cjk_lead > 0 && cjk_lead * 5 >= text.size();
}

static std::vector<wchar_t> build_env_block_with_overrides(
    const std::vector<std::pair<std::wstring, std::wstring>>& overrides) {
    std::vector<std::wstring> entries;
    LPWCH raw_env = GetEnvironmentStringsW();
    if (raw_env) {
        const wchar_t* p = raw_env;
        while (*p) {
            std::wstring entry(p);
            size_t eq = entry.find(L'=');
            bool replaced = false;
            if (eq != std::wstring::npos && eq > 0) {
                std::wstring key = entry.substr(0, eq);
                for (const auto& [ok, ov] : overrides) {
                    if (_wcsicmp(key.c_str(), ok.c_str()) == 0) {
                        replaced = true;
                        break;
                    }
                }
            }
            if (!replaced) entries.push_back(std::move(entry));
            p += wcslen(p) + 1;
        }
        FreeEnvironmentStringsW(raw_env);
    }
    for (const auto& [ok, ov] : overrides) {
        entries.push_back(ok + L"=" + ov);
    }
    std::vector<wchar_t> block;
    for (const auto& e : entries) {
        block.insert(block.end(), e.begin(), e.end());
        block.push_back(L'\0');
    }
    block.push_back(L'\0');
    return block;
}

DictManager::DictManager(Storage& storage) : storage_(storage) {
    init_builtin_catalog();
    HINTERNET hs = WinHttpOpen(L"WinkUp/1.0", WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY,
                               WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    if (hs) {
        WinHttpSetTimeouts(hs, 1200, 1500, 1500, 4000);
        DWORD proto = WINHTTP_PROTOCOL_FLAG_HTTP2;
        WinHttpSetOption(hs, WINHTTP_OPTION_ENABLE_HTTP_PROTOCOL, &proto, sizeof(proto));
        DWORD redirect_policy = WINHTTP_OPTION_REDIRECT_POLICY_ALWAYS;
        WinHttpSetOption(hs, WINHTTP_OPTION_REDIRECT_POLICY, &redirect_policy, sizeof(redirect_policy));
        http_session_ = hs;
    }
}

DictManager::~DictManager() {
    close_open_dbs();
    if (http_session_) {
        WinHttpCloseHandle(static_cast<HINTERNET>(http_session_));
        http_session_ = nullptr;
    }
}

void DictManager::warm_up(const AppConfig& cfg) {
    // Do NOT pre-open all SQLite dicts on startup (dicts open lazily on demand with low cache).
    // Optionally pre-warm DNS + TLS 1.3 connection pool off the UI thread.
    if (cfg.privacy_mode || !cfg.online_fallback) return;
    std::thread([this, cfg]() {
        std::string pre_url = "https://api.mymemory.translated.net/";
        if (cfg.online_engine == "youdao_free") pre_url = "https://dict.youdao.com/";
        else if (cfg.online_engine == "google") pre_url = "https://translate.googleapis.com/";
        else if (!cfg.api_endpoint.empty() && cfg.online_engine != "bing" && cfg.online_engine != "mymemory") {
            pre_url = cfg.api_endpoint;
        }
        std::string resp;
        http_request("HEAD", pre_url, "", {}, resp, 2500);
    }).detach();
}

void DictManager::close_open_dbs() {
    std::lock_guard<std::mutex> lk(db_mu_);
    for (auto& [path, od] : open_dbs_) {
        if (od.stmt) {
            sqlite3_finalize(od.stmt);
            od.stmt = nullptr;
        }
        if (od.db) {
            sqlite3_db_release_memory(od.db);
            sqlite3_close(od.db);
            od.db = nullptr;
        }
    }
    open_dbs_.clear();
}

void DictManager::trim_memory() {
    close_open_dbs();
}

void DictManager::init_builtin_catalog() {
    catalog_ = {
        {
            "ecdict-standard",
            "ECDICT 标准英汉词典 (77万词·推荐)",
            "开源完整英汉词库，77万+词条，含音标、词性、中英双语释义、四六级/雅思/托福标签与词形变化。",
            "EN -> ZH",
            "ecdict_csv",
            "https://raw.githubusercontent.com/skywind3000/ECDICT/master/ecdict.csv",
            "63 MB",
            0, false, true, 10, false, 0, ""
        },
        {
            "ecdict-full",
            "ECDICT 预建 SQLite 版 (免解析)",
            "官方预构建 SQLite 数据库压缩包（77万词条），解压即用无需建立索引。",
            "EN -> ZH",
            "ecdict_sqlite_zip",
            "https://github.com/skywind3000/ECDICT/releases/download/1.0.28/ecdict-sqlite-28.zip",
            "207 MB",
            0, false, true, 20, false, 0, ""
        },
        {
            "webster-en",
            "Webster 英英词典 (10万+词)",
            "经典开源英英释义词典，适合对照阅读英文原版详细释义。",
            "EN -> EN",
            "webster_json",
            "https://raw.githubusercontent.com/matthewreagan/WebstersEnglishDictionary/master/dictionary_compact.json",
            "21.4 MB",
            0, false, true, 30, false, 0, ""
        },
        {
            "cs-glossary",
            "计算机与开发高频词典 (离线内置)",
            "专为程序员整理的架构、系统、网络与前端高频术语中英对照，无需联网瞬间安装。",
            "EN -> ZH",
            "builtin_cs",
            "builtin://cs-glossary",
            "0.1 MB",
            0, false, true, 5, false, 0, ""
        },
        {
            "cc-cedict-zh-en",
            "CC-CEDICT 汉英开源词典 (12万+词·中译英)",
            "权威开源汉英词典，支持简体/繁体中文词汇离线查询拼音与精准英文释义，按需下载。",
            "ZH -> EN",
            "cedict_gz",
            "https://www.mdbg.net/chinese/export/cedict/cedict_1_0_ts_utf-8_mdbg.txt.gz",
            "4.2 MB",
            0, false, true, 15, false, 0, ""
        },
        {
            "freedict-ja-en",
            "FreeDict 日语离线词典 (JA -> EN)",
            "开源日语双语离线词库，支持日文假名与汉字词汇离线查询英文释义，按需下载。",
            "JA -> EN",
            "freedict_tei_xz",
            "https://download.freedict.org/dictionaries/jpn-eng/0.1/freedict-jpn-eng-0.1.src.tar.xz",
            "5.9 MB",
            0, false, true, 40, false, 0, ""
        },
        {
            "kengdic-ko-en",
            "Kengdic 韩语离线词典 (10万+词)",
            "开源韩英离线词库，收录 10 万+韩语词汇及汉字词对照与英文释义，按需下载。",
            "KO -> EN",
            "kengdic_tsv",
            "https://raw.githubusercontent.com/garfieldnate/kengdic/master/kengdic.tsv",
            "11.1 MB",
            0, false, true, 45, false, 0, ""
        },
        {
            "freedict-de-en",
            "FreeDict 德语离线词典 (DE -> EN)",
            "开源德英离线词典，含音标与多义项对照，适合德语文献离线划词，按需下载。",
            "DE -> EN",
            "freedict_tei_xz",
            "https://download.freedict.org/dictionaries/deu-eng/1.9-fd1/freedict-deu-eng-1.9-fd1.src.tar.xz",
            "13.5 MB",
            0, false, true, 50, false, 0, ""
        },
        {
            "freedict-fr-en",
            "FreeDict 法语离线词典 (FR -> EN)",
            "开源法英离线词典，支持法语常用词离线查询，按需下载。",
            "FR -> EN",
            "freedict_tei_xz",
            "https://download.freedict.org/dictionaries/fra-eng/0.4.1/freedict-fra-eng-0.4.1.src.tar.xz",
            "1.2 MB",
            0, false, true, 55, false, 0, ""
        },
        {
            "freedict-es-en",
            "FreeDict 西班牙语离线词典 (ES -> EN)",
            "开源西英离线词典，支持西班牙语常用词汇离线查询，按需下载。",
            "ES -> EN",
            "freedict_tei_xz",
            "https://download.freedict.org/dictionaries/spa-eng/0.3.1/freedict-spa-eng-0.3.1.src.tar.xz",
            "0.4 MB",
            0, false, true, 60, false, 0, ""
        },
        {
            "freedict-it-en",
            "FreeDict 意大利语离线词典 (IT -> EN)",
            "开源意英离线词典，支持意大利语基础词汇离线查询，按需下载。",
            "IT -> EN",
            "freedict_tei_xz",
            "https://download.freedict.org/dictionaries/ita-eng/0.2/freedict-ita-eng-0.2.src.tar.xz",
            "0.1 MB",
            0, false, true, 65, false, 0, ""
        }
    };
}

std::vector<DictCatalogItem> DictManager::get_catalog() {
    std::lock_guard<std::mutex> lk(mu_);
    auto installed = storage_.list_installed_dicts();
    std::unordered_map<std::string, Storage::InstalledDictMeta> inst_map;
    for (const auto& m : installed) inst_map[m.id] = m;

    std::vector<DictCatalogItem> out = catalog_;
    for (auto& item : out) {
        auto it = inst_map.find(item.id);
        if (it != inst_map.end()) {
            item.installed = true;
            item.enabled = it->second.enabled;
            item.priority = it->second.priority;
            item.entry_count = it->second.entry_count;
            inst_map.erase(it);
        } else {
            item.installed = false;
        }
    }
    // Append user-imported local dictionaries
    for (const auto& [id, m] : inst_map) {
        DictCatalogItem custom;
        custom.id = m.id;
        custom.name = m.name;
        custom.description = "本地导入词典";
        custom.lang_pair = m.lang_pair;
        custom.format = "local_sqlite";
        custom.size_label = "本地";
        custom.entry_count = m.entry_count;
        custom.installed = true;
        custom.enabled = m.enabled;
        custom.priority = m.priority;
        out.push_back(std::move(custom));
    }
    std::sort(out.begin(), out.end(), [](const DictCatalogItem& a, const DictCatalogItem& b) {
        if (a.installed != b.installed) return a.installed > b.installed;
        return a.priority < b.priority;
    });
    return out;
}

void DictManager::clear_cache() {
    {
        std::lock_guard<std::mutex> lk(mu_);
        lru_list_.clear();
        lru_map_.clear();
    }
    close_open_dbs();
}

bool DictManager::set_enabled(const std::string& dict_id, bool enabled) {
    clear_cache();
    return storage_.set_dict_enabled(dict_id, enabled);
}

bool DictManager::set_priority(const std::string& dict_id, int priority) {
    clear_cache();
    return storage_.set_dict_priority(dict_id, priority);
}

bool DictManager::uninstall_dict(const std::string& dict_id) {
    clear_cache();
    auto installed = storage_.list_installed_dicts();
    for (const auto& m : installed) {
        if (m.id == dict_id) {
            std::error_code ec;
            fs::remove(utf::to_wide(m.file_path), ec);
            break;
        }
    }
    return storage_.remove_installed_dict(dict_id);
}

static std::vector<std::string> parse_csv_line(const std::string& line) {
    std::vector<std::string> fields;
    std::string cur;
    bool in_quotes = false;
    for (size_t i = 0; i < line.size(); ++i) {
        char c = line[i];
        if (in_quotes) {
            if (c == '"') {
                if (i + 1 < line.size() && line[i + 1] == '"') {
                    cur.push_back('"');
                    ++i;
                } else {
                    in_quotes = false;
                }
            } else {
                cur.push_back(c);
            }
        } else {
            if (c == '"') {
                in_quotes = true;
            } else if (c == ',') {
                fields.push_back(std::move(cur));
                cur.clear();
            } else if (c != '\r') {
                cur.push_back(c);
            }
        }
    }
    fields.push_back(std::move(cur));
    return fields;
}

static std::string unescape_newlines(const std::string& s) {
    std::string out;
    out.reserve(s.size());
    for (size_t i = 0; i < s.size(); ++i) {
        if (s[i] == '\\' && i + 1 < s.size() && s[i + 1] == 'n') {
            out.push_back('\n');
            ++i;
        } else {
            out.push_back(s[i]);
        }
    }
    return out;
}

static bool init_dict_sqlite_schema(sqlite3* db) {
    const char* sql = R"SQL(
        PRAGMA synchronous = OFF;
        PRAGMA journal_mode = MEMORY;
        CREATE TABLE IF NOT EXISTS stardict (
            word TEXT NOT NULL COLLATE NOCASE,
            phonetic TEXT DEFAULT '',
            definition TEXT DEFAULT '',
            translation TEXT DEFAULT '',
            pos TEXT DEFAULT '',
            tag TEXT DEFAULT '',
            exchange TEXT DEFAULT ''
        );
    )SQL";
    char* err = nullptr;
    int rc = sqlite3_exec(db, sql, nullptr, nullptr, &err);
    if (err) sqlite3_free(err);
    return rc == SQLITE_OK;
}

bool DictManager::build_from_ecdict_csv(const std::string& csv_path, const std::string& out_db, int& count_out) {
    count_out = 0;
    std::ifstream in(utf::to_wide(csv_path), std::ios::binary);
    if (!in.is_open()) return false;

    std::error_code ec;
    fs::remove(utf::to_wide(out_db), ec);

    sqlite3* db = nullptr;
    if (sqlite3_open(out_db.c_str(), &db) != SQLITE_OK) return false;
    if (!init_dict_sqlite_schema(db)) { sqlite3_close(db); return false; }

    sqlite3_exec(db, "BEGIN TRANSACTION;", nullptr, nullptr, nullptr);
    sqlite3_stmt* stmt = nullptr;
    const char* ins = "INSERT INTO stardict(word, phonetic, definition, translation, pos, tag, exchange) VALUES(?,?,?,?,?,?,?);";
    if (sqlite3_prepare_v2(db, ins, -1, &stmt, nullptr) != SQLITE_OK) {
        sqlite3_close(db);
        return false;
    }

    std::string line;
    bool first = true;
    while (std::getline(in, line)) {
        if (first) {
            first = false;
            if (line.rfind("word,", 0) == 0 || line.rfind("\xEF\xBB\xBFword,", 0) == 0) continue;
        }
        auto cols = parse_csv_line(line);
        if (cols.size() < 4 || cols[0].empty()) continue;

        auto get = [&](size_t idx) -> std::string {
            return idx < cols.size() ? unescape_newlines(cols[idx]) : "";
        };

        std::string word = cols[0];
        std::string phonetic = get(1);
        std::string def = get(2);
        std::string trans = get(3);
        std::string pos = get(4);
        std::string tag = get(7);
        std::string exch = get(10);

        sqlite3_reset(stmt);
        sqlite3_bind_text(stmt, 1, word.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(stmt, 2, phonetic.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(stmt, 3, def.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(stmt, 4, trans.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(stmt, 5, pos.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(stmt, 6, tag.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(stmt, 7, exch.c_str(), -1, SQLITE_TRANSIENT);
        if (sqlite3_step(stmt) == SQLITE_DONE) ++count_out;
    }
    sqlite3_finalize(stmt);
    sqlite3_exec(db, "CREATE INDEX IF NOT EXISTS idx_word ON stardict(word COLLATE NOCASE);", nullptr, nullptr, nullptr);
    sqlite3_exec(db, "COMMIT;", nullptr, nullptr, nullptr);
    sqlite3_close(db);
    return count_out > 0;
}

bool DictManager::build_from_webster_json(const std::string& json_path, const std::string& out_db, int& count_out) {
    count_out = 0;
    std::ifstream in(utf::to_wide(json_path), std::ios::binary);
    if (!in.is_open()) return false;

    json j;
    try { in >> j; } catch (...) { return false; }
    if (!j.is_object()) return false;

    std::error_code ec;
    fs::remove(utf::to_wide(out_db), ec);

    sqlite3* db = nullptr;
    if (sqlite3_open(out_db.c_str(), &db) != SQLITE_OK) return false;
    if (!init_dict_sqlite_schema(db)) { sqlite3_close(db); return false; }

    sqlite3_exec(db, "BEGIN TRANSACTION;", nullptr, nullptr, nullptr);
    sqlite3_stmt* stmt = nullptr;
    const char* ins = "INSERT INTO stardict(word, phonetic, definition, translation, pos, tag, exchange) VALUES(?, '', ?, '', '', 'en-en', '');";
    if (sqlite3_prepare_v2(db, ins, -1, &stmt, nullptr) != SQLITE_OK) {
        sqlite3_close(db);
        return false;
    }

    for (auto it = j.begin(); it != j.end(); ++it) {
        if (!it.value().is_string()) continue;
        std::string w = it.key();
        std::string d = it.value().get<std::string>();
        sqlite3_reset(stmt);
        sqlite3_bind_text(stmt, 1, w.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(stmt, 2, d.c_str(), -1, SQLITE_TRANSIENT);
        if (sqlite3_step(stmt) == SQLITE_DONE) ++count_out;
    }

    sqlite3_finalize(stmt);
    sqlite3_exec(db, "CREATE INDEX IF NOT EXISTS idx_word ON stardict(word COLLATE NOCASE);", nullptr, nullptr, nullptr);
    sqlite3_exec(db, "COMMIT;", nullptr, nullptr, nullptr);
    sqlite3_close(db);
    return count_out > 0;
}

bool DictManager::build_from_cedict_gz(const std::string& gz_path, const std::string& out_db, int& count_out) {
    count_out = 0;
    fs::path tmp_txt = utf::to_wide(gz_path + ".txt");
    // Decompress .gz using Windows built-in PowerShell .NET GZipStream with paths passed safely via env vars
    auto env_block = build_env_block_with_overrides({
        {L"WINKUP_GZ_SRC", utf::to_wide(gz_path)},
        {L"WINKUP_GZ_DST", tmp_txt.wstring()}
    });
    std::wstring ps = L"powershell.exe -NoProfile -NonInteractive -Command \""
        L"$in=[IO.File]::OpenRead($env:WINKUP_GZ_SRC); "
        L"$gz=New-Object IO.Compression.GZipStream($in,[IO.Compression.CompressionMode]::Decompress); "
        L"$out=[IO.File]::Create($env:WINKUP_GZ_DST); "
        L"$gz.CopyTo($out); $out.Close(); $gz.Close(); $in.Close()\"";
    STARTUPINFOW si{}; si.cb = sizeof(si); si.dwFlags = STARTF_USESHOWWINDOW; si.wShowWindow = SW_HIDE;
    PROCESS_INFORMATION pi{};
    if (CreateProcessW(nullptr, ps.data(), nullptr, nullptr, FALSE,
                       CREATE_NO_WINDOW | CREATE_UNICODE_ENVIRONMENT,
                       env_block.data(), nullptr, &si, &pi)) {
        WaitForSingleObject(pi.hProcess, 60000);
        CloseHandle(pi.hProcess);
        CloseHandle(pi.hThread);
    }

    std::ifstream in(tmp_txt, std::ios::binary);
    if (!in.is_open()) return false;

    std::error_code ec;
    fs::remove(utf::to_wide(out_db), ec);

    sqlite3* db = nullptr;
    if (sqlite3_open(out_db.c_str(), &db) != SQLITE_OK) { in.close(); fs::remove(tmp_txt, ec); return false; }
    if (!init_dict_sqlite_schema(db)) { sqlite3_close(db); in.close(); fs::remove(tmp_txt, ec); return false; }

    sqlite3_exec(db, "BEGIN TRANSACTION;", nullptr, nullptr, nullptr);
    sqlite3_stmt* stmt = nullptr;
    const char* ins = "INSERT INTO stardict(word, phonetic, definition, translation, pos, tag, exchange) VALUES(?, ?, '', ?, '', 'zh-en', '');";
    if (sqlite3_prepare_v2(db, ins, -1, &stmt, nullptr) != SQLITE_OK) {
        sqlite3_close(db); in.close(); fs::remove(tmp_txt, ec); return false;
    }

    std::string line;
    while (std::getline(in, line)) {
        if (line.empty() || line[0] == '#') continue;
        if (!line.empty() && line.back() == '\r') line.pop_back();
        // Format: Traditional Simplified [pin1 yin1] /def1/def2/
        size_t sp1 = line.find(' ');
        if (sp1 == std::string::npos) continue;
        size_t sp2 = line.find(' ', sp1 + 1);
        if (sp2 == std::string::npos) continue;
        size_t lb = line.find('[', sp2);
        size_t rb = line.find(']', lb == std::string::npos ? sp2 : lb);
        size_t sl = line.find('/', rb == std::string::npos ? sp2 : rb);
        if (lb == std::string::npos || rb == std::string::npos || sl == std::string::npos) continue;

        std::string trad = line.substr(0, sp1);
        std::string simp = line.substr(sp1 + 1, sp2 - sp1 - 1);
        std::string pinyin = line.substr(lb + 1, rb - lb - 1);
        std::string defs = line.substr(sl + 1);
        if (!defs.empty() && defs.back() == '/') defs.pop_back();
        // Replace '/' with "; " for clean readable English senses
        std::string clean_defs;
        clean_defs.reserve(defs.size());
        for (char c : defs) {
            if (c == '/') clean_defs += "; ";
            else clean_defs.push_back(c);
        }

        auto insert_word = [&](const std::string& w) {
            sqlite3_reset(stmt);
            sqlite3_bind_text(stmt, 1, w.c_str(), -1, SQLITE_TRANSIENT);
            sqlite3_bind_text(stmt, 2, pinyin.c_str(), -1, SQLITE_TRANSIENT);
            sqlite3_bind_text(stmt, 3, clean_defs.c_str(), -1, SQLITE_TRANSIENT);
            if (sqlite3_step(stmt) == SQLITE_DONE) ++count_out;
        };
        insert_word(simp);
        if (trad != simp) insert_word(trad);
    }

    sqlite3_finalize(stmt);
    sqlite3_exec(db, "CREATE INDEX IF NOT EXISTS idx_word ON stardict(word COLLATE NOCASE);", nullptr, nullptr, nullptr);
    sqlite3_exec(db, "COMMIT;", nullptr, nullptr, nullptr);
    sqlite3_close(db);
    in.close();
    fs::remove(tmp_txt, ec);
    return count_out > 0;
}

bool DictManager::build_from_kengdic_tsv(const std::string& tsv_path, const std::string& out_db, int& count_out) {
    count_out = 0;
    std::ifstream in(utf::to_wide(tsv_path), std::ios::binary);
    if (!in.is_open()) return false;

    std::error_code ec;
    fs::remove(utf::to_wide(out_db), ec);

    sqlite3* db = nullptr;
    if (sqlite3_open(out_db.c_str(), &db) != SQLITE_OK) return false;
    if (!init_dict_sqlite_schema(db)) { sqlite3_close(db); return false; }

    sqlite3_exec(db, "BEGIN TRANSACTION;", nullptr, nullptr, nullptr);
    sqlite3_stmt* stmt = nullptr;
    const char* ins = "INSERT INTO stardict(word, phonetic, definition, translation, pos, tag, exchange) VALUES(?, ?, '', ?, '', 'ko-en', '');";
    if (sqlite3_prepare_v2(db, ins, -1, &stmt, nullptr) != SQLITE_OK) { sqlite3_close(db); return false; }

    std::string line;
    bool first = true;
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (first) { first = false; if (line.rfind("id\t", 0) == 0) continue; }
        std::vector<std::string> cols;
        size_t start = 0;
        while (true) {
            size_t tab = line.find('\t', start);
            if (tab == std::string::npos) { cols.push_back(line.substr(start)); break; }
            cols.push_back(line.substr(start, tab - start));
            start = tab + 1;
        }
        if (cols.size() < 4) continue;
        std::string surface = utf::trim(cols[1]);
        std::string hanja = utf::trim(cols[2]);
        std::string gloss = utf::trim(cols[3]);
        if (surface.empty() || gloss.empty()) continue;
        if (hanja == "NULL") hanja.clear();

        sqlite3_reset(stmt);
        sqlite3_bind_text(stmt, 1, surface.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(stmt, 2, hanja.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(stmt, 3, gloss.c_str(), -1, SQLITE_TRANSIENT);
        if (sqlite3_step(stmt) == SQLITE_DONE) ++count_out;
    }

    sqlite3_finalize(stmt);
    sqlite3_exec(db, "CREATE INDEX IF NOT EXISTS idx_word ON stardict(word COLLATE NOCASE);", nullptr, nullptr, nullptr);
    sqlite3_exec(db, "COMMIT;", nullptr, nullptr, nullptr);
    sqlite3_close(db);
    return count_out > 0;
}

static std::string extract_xml_tag_text(const std::string& block, const std::string& tag, size_t from_pos, size_t& next_pos) {
    std::string open = "<" + tag;
    size_t p = block.find(open, from_pos);
    if (p == std::string::npos) return {};
    size_t gt = block.find('>', p + open.size());
    if (gt == std::string::npos) return {};
    std::string close = "</" + tag + ">";
    size_t end = block.find(close, gt + 1);
    if (end == std::string::npos) return {};
    next_pos = end + close.size();
    std::string raw = block.substr(gt + 1, end - gt - 1);
    // Strip any nested tags
    std::string out;
    out.reserve(raw.size());
    bool in_tag = false;
    for (char c : raw) {
        if (c == '<') in_tag = true;
        else if (c == '>') in_tag = false;
        else if (!in_tag) out.push_back(c);
    }
    return utf::trim(out);
}

bool DictManager::build_from_freedict_tei_xz(const std::string& xz_path, const std::string& out_db, int& count_out) {
    count_out = 0;
    fs::path ext_dir = utf::data_dir() / L"dicts" / (L"tmp_tei_" + std::to_wstring(GetTickCount64()));
    std::error_code ec;
    fs::create_directories(ext_dir, ec);

    std::wstring cmd = L"tar -xf \"" + utf::to_wide(xz_path) + L"\" -C \"" + ext_dir.wstring() + L"\"";
    STARTUPINFOW si{}; si.cb = sizeof(si); si.dwFlags = STARTF_USESHOWWINDOW; si.wShowWindow = SW_HIDE;
    PROCESS_INFORMATION pi{};
    if (CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi)) {
        WaitForSingleObject(pi.hProcess, 90000);
        CloseHandle(pi.hProcess);
        CloseHandle(pi.hThread);
    }

    fs::path tei_file;
    try {
        std::error_code iter_ec;
        for (const auto& entry : fs::recursive_directory_iterator(ext_dir, iter_ec)) {
            if (iter_ec) break;
            auto ext = utf::to_lower(utf::to_utf8(entry.path().extension().wstring()));
            if (ext == ".tei" || ext == ".xml") {
                tei_file = entry.path();
                break;
            }
        }
    } catch (...) {}
    if (tei_file.empty()) { fs::remove_all(ext_dir, ec); return false; }

    std::ifstream in(tei_file, std::ios::binary);
    if (!in.is_open()) { fs::remove_all(ext_dir, ec); return false; }

    fs::remove(utf::to_wide(out_db), ec);
    sqlite3* db = nullptr;
    if (sqlite3_open(out_db.c_str(), &db) != SQLITE_OK) { in.close(); fs::remove_all(ext_dir, ec); return false; }
    if (!init_dict_sqlite_schema(db)) { sqlite3_close(db); in.close(); fs::remove_all(ext_dir, ec); return false; }

    sqlite3_exec(db, "BEGIN TRANSACTION;", nullptr, nullptr, nullptr);
    sqlite3_stmt* stmt = nullptr;
    const char* ins = "INSERT INTO stardict(word, phonetic, definition, translation, pos, tag, exchange) VALUES(?, ?, '', ?, '', 'freedict', '');";
    if (sqlite3_prepare_v2(db, ins, -1, &stmt, nullptr) != SQLITE_OK) {
        sqlite3_close(db); in.close(); fs::remove_all(ext_dir, ec); return false;
    }

    std::string line, entry_buf;
    bool in_entry = false;
    while (std::getline(in, line)) {
        if (!in_entry) {
            if (line.find("<entry") != std::string::npos) {
                in_entry = true;
                entry_buf = line;
            }
        } else {
            entry_buf += "\n";
            entry_buf += line;
        }
        if (in_entry && line.find("</entry>") != std::string::npos) {
            in_entry = false;
            size_t pos = 0;
            std::string orth = extract_xml_tag_text(entry_buf, "orth", 0, pos);
            size_t p2 = 0;
            std::string pron = extract_xml_tag_text(entry_buf, "pron", 0, p2);
            std::string trans;
            size_t qp = 0;
            int qcount = 0;
            while (qcount < 6) {
                std::string q = extract_xml_tag_text(entry_buf, "quote", qp, qp);
                if (q.empty()) break;
                if (!trans.empty()) trans += "; ";
                trans += q;
                ++qcount;
            }
            if (trans.empty()) {
                size_t dp = 0;
                trans = extract_xml_tag_text(entry_buf, "def", 0, dp);
            }
            if (!orth.empty() && !trans.empty()) {
                sqlite3_reset(stmt);
                sqlite3_bind_text(stmt, 1, orth.c_str(), -1, SQLITE_TRANSIENT);
                sqlite3_bind_text(stmt, 2, pron.c_str(), -1, SQLITE_TRANSIENT);
                sqlite3_bind_text(stmt, 3, trans.c_str(), -1, SQLITE_TRANSIENT);
                if (sqlite3_step(stmt) == SQLITE_DONE) ++count_out;
            }
            entry_buf.clear();
        }
    }

    sqlite3_finalize(stmt);
    sqlite3_exec(db, "CREATE INDEX IF NOT EXISTS idx_word ON stardict(word COLLATE NOCASE);", nullptr, nullptr, nullptr);
    sqlite3_exec(db, "COMMIT;", nullptr, nullptr, nullptr);
    sqlite3_close(db);
    in.close();
    fs::remove_all(ext_dir, ec);
    return count_out > 0;
}

bool DictManager::build_builtin_cs_dict(const std::string& out_db, int& count_out) {
    count_out = 0;
    struct Entry { const char* w; const char* ph; const char* tr; const char* def; };
    static const Entry items[] = {
        {"async", "eɪˈsɪŋk", "adj. 异步的；非阻塞的", "Asynchronous execution that does not block the calling thread."},
        {"mutex", "ˈmjuːteks", "n. 互斥锁；互斥量", "Mutual exclusion object used to synchronize shared resource access."},
        {"thread", "θred", "n. 线程；线索", "Smallest sequence of programmed instructions managed by a scheduler."},
        {"kernel", "ˈkɜːrnl", "n. 内核；核心", "Core component of an operating system managing hardware and memory."},
        {"latency", "ˈleɪtənsi", "n. 延迟；潜伏期", "Time interval between stimulation and response in a system."},
        {"throughput", "ˈθruːpʊt", "n. 吞吐量；处理能力", "Amount of data or operations processed in a given time period."},
        {"idempotent", "ˌaɪdɛmˈpoʊtənt", "adj. 幂等的", "Operation producing the same result regardless of repeated invocations."},
        {"heuristic", "hjʊəˈrɪstɪk", "n./adj. 启发式（算法）", "Practical problem-solving approach not guaranteed optimal but sufficient."},
        {"polymorphism", "ˌpɒliˈmɔːfɪzəm", "n. 多态（性）", "Provision of a single interface to entities of different types."},
        {"serialization", "ˌsɪəriəlaɪˈzeɪʃn", "n. 序列化", "Process of converting data structures into a storable or transmittable format."},
        {"concurrency", "kənˈkʌrənsi", "n. 并发（性）", "Ability of different parts of a program to execute out-of-order or simultaneously."},
        {"deadlock", "ˈdedlɒk", "n. 死锁", "State where two or more threads wait indefinitely for each other's resources."},
        {"pipeline", "ˈpaɪplaɪn", "n. 流水线；管道", "Set of data processing elements connected in series."},
        {"middleware", "ˈmɪdlweər", "n. 中间件", "Software providing services to applications beyond those of the OS."},
        {"immutable", "ɪˈmjuːtəbl", "adj. 不可变的", "Object whose state cannot be modified after it is created."},
        {"closure", "ˈkloʊʒər", "n. 闭包", "Function bundled together with references to its lexical environment."},
        {"sharding", "ˈʃɑːrdɪŋ", "n. 分片；水平切分", "Database architecture pattern separating large datasets into smaller partitions."},
        {"telemetry", "təˈlemətri", "n. 遥测；运行指标采集", "Automated collection and transmission of runtime metrics and logs."},
        {"callback", "ˈkɔːlbæk", "n. 回调函数", "Executable code passed as an argument to be invoked at a later time."},
        {"ephemeral", "ɪˈfemərəl", "adj. 临时的；短暂的", "Short-lived resource such as an ephemeral port or container."},
        {"deterministic", "dɪˌtɜːrmɪˈnɪstɪk", "adj. 确定性的", "Algorithm that always produces the same output for a given input."},
        {"abstraction", "æbˈstrækʃn", "n. 抽象（层）", "Hiding complex implementation details behind a simplified interface."},
        {"allocator", "ˈæləkeɪtər", "n. 内存分配器", "Component responsible for managing dynamic memory allocation."},
        {"debounce", "diːˈbaʊns", "v./n. 防抖", "Limiting the rate at which a function fires after rapid repeated events."},
        {"throttle", "ˈθrɒtl", "v./n. 节流；限流", "Enforcing a maximum execution rate over a specified time interval."},
        {"hydration", "haɪˈdreɪʃn", "n. 水合（前端注水激活）", "Attaching client-side event listeners to server-rendered HTML."},
        {"sandbox", "ˈsændbɒks", "n. 沙箱；隔离环境", "Security mechanism separating running programs from host resources."},
        {"payload", "ˈpeɪloʊd", "n. 有效载荷；请求体", "Actual transmitted data excluding protocol headers or metadata."},
        {"regression", "rɪˈɡreʃn", "n. 回归（缺陷）；回归分析", "Bug that causes a previously working feature to stop functioning."},
        {"refactoring", "riːˈfæktərɪŋ", "n. 代码重构", "Restructuring existing code without changing its external behavior."}
    };

    std::error_code ec;
    fs::remove(utf::to_wide(out_db), ec);

    sqlite3* db = nullptr;
    if (sqlite3_open(out_db.c_str(), &db) != SQLITE_OK) return false;
    if (!init_dict_sqlite_schema(db)) { sqlite3_close(db); return false; }

    sqlite3_exec(db, "BEGIN TRANSACTION;", nullptr, nullptr, nullptr);
    sqlite3_stmt* stmt = nullptr;
    const char* ins = "INSERT INTO stardict(word, phonetic, definition, translation, pos, tag, exchange) VALUES(?,?,?,?, '', 'cs tech', '');";
    if (sqlite3_prepare_v2(db, ins, -1, &stmt, nullptr) != SQLITE_OK) { sqlite3_close(db); return false; }

    for (const auto& e : items) {
        sqlite3_reset(stmt);
        sqlite3_bind_text(stmt, 1, e.w, -1, SQLITE_STATIC);
        sqlite3_bind_text(stmt, 2, e.ph, -1, SQLITE_STATIC);
        sqlite3_bind_text(stmt, 3, e.def, -1, SQLITE_STATIC);
        sqlite3_bind_text(stmt, 4, e.tr, -1, SQLITE_STATIC);
        if (sqlite3_step(stmt) == SQLITE_DONE) ++count_out;
    }
    sqlite3_finalize(stmt);
    sqlite3_exec(db, "CREATE INDEX IF NOT EXISTS idx_word ON stardict(word COLLATE NOCASE);", nullptr, nullptr, nullptr);
    sqlite3_exec(db, "COMMIT;", nullptr, nullptr, nullptr);
    sqlite3_close(db);
    return count_out > 0;
}

static bool parse_url(const std::string& url, std::wstring& host, std::wstring& path, INTERNET_PORT& port, bool& is_https) {
    std::wstring wurl = utf::to_wide(url);
    URL_COMPONENTS uc{};
    uc.dwStructSize = sizeof(uc);
    wchar_t host_buf[256] = {};
    wchar_t path_buf[2048] = {};
    uc.lpszHostName = host_buf;
    uc.dwHostNameLength = 256;
    uc.lpszUrlPath = path_buf;
    uc.dwUrlPathLength = 2048;

    if (!WinHttpCrackUrl(wurl.c_str(), static_cast<DWORD>(wurl.size()), 0, &uc)) return false;
    host.assign(uc.lpszHostName, uc.dwHostNameLength);
    path.assign(uc.lpszUrlPath, uc.dwUrlPathLength);
    port = uc.nPort;
    is_https = (uc.nScheme == INTERNET_SCHEME_HTTPS);
    return true;
}

bool DictManager::http_download_file(const std::string& url, const std::string& dest_path,
                                     std::function<void(int)> on_progress, std::string& err_out) {
    std::wstring host, path;
    INTERNET_PORT port = 443;
    bool is_https = true;
    if (!parse_url(url, host, path, port, is_https)) {
        err_out = "无效的下载地址";
        return false;
    }

    HINTERNET hSession = WinHttpOpen(L"WinkUp/1.0", WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY,
                                     WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    if (!hSession) { err_out = "无法初始化网络会话"; return false; }

    WinHttpSetTimeouts(hSession, 5000, 10000, 15000, 60000);
    DWORD redirect_policy = WINHTTP_OPTION_REDIRECT_POLICY_ALWAYS;
    WinHttpSetOption(hSession, WINHTTP_OPTION_REDIRECT_POLICY, &redirect_policy, sizeof(redirect_policy));

    HINTERNET hConnect = WinHttpConnect(hSession, host.c_str(), port, 0);
    if (!hConnect) { WinHttpCloseHandle(hSession); err_out = "连接服务器失败"; return false; }

    DWORD flags = is_https ? WINHTTP_FLAG_SECURE : 0;
    HINTERNET hReq = WinHttpOpenRequest(hConnect, L"GET", path.c_str(), nullptr,
                                        WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, flags);
    if (!hReq) {
        WinHttpCloseHandle(hConnect);
        WinHttpCloseHandle(hSession);
        err_out = "创建请求失败";
        return false;
    }

    bool ok = false;
    if (WinHttpSendRequest(hReq, WINHTTP_NO_ADDITIONAL_HEADERS, 0, WINHTTP_NO_REQUEST_DATA, 0, 0, 0) &&
        WinHttpReceiveResponse(hReq, nullptr)) {

        DWORD status_code = 0;
        DWORD sz = sizeof(status_code);
        WinHttpQueryHeaders(hReq, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                            WINHTTP_HEADER_NAME_BY_INDEX, &status_code, &sz, WINHTTP_NO_HEADER_INDEX);

        if (status_code >= 200 && status_code < 300) {
            uint64_t total_len = 0;
            wchar_t len_buf[64] = {};
            DWORD len_sz = sizeof(len_buf);
            if (WinHttpQueryHeaders(hReq, WINHTTP_QUERY_CONTENT_LENGTH, WINHTTP_HEADER_NAME_BY_INDEX,
                                    len_buf, &len_sz, WINHTTP_NO_HEADER_INDEX)) {
                total_len = _wcstoui64(len_buf, nullptr, 10);
            }

            std::ofstream out(utf::to_wide(dest_path), std::ios::binary | std::ios::trunc);
            if (out.is_open()) {
                uint64_t downloaded = 0;
                int last_pct = -1;
                char buf[32768];
                bool read_ok = true;
                while (true) {
                    DWORD avail = 0;
                    if (!WinHttpQueryDataAvailable(hReq, &avail)) {
                        read_ok = false;
                        break;
                    }
                    if (avail == 0) break;
                    DWORD to_read = avail > sizeof(buf) ? sizeof(buf) : avail;
                    DWORD read = 0;
                    if (!WinHttpReadData(hReq, buf, to_read, &read)) {
                        read_ok = false;
                        break;
                    }
                    if (read == 0) break;
                    out.write(buf, read);
                    if (!out.good()) {
                        read_ok = false;
                        break;
                    }
                    downloaded += read;
                    if (total_len > 0 && on_progress) {
                        int pct = static_cast<int>((downloaded * 85) / total_len);
                        if (pct > 85) pct = 85;
                        if (pct != last_pct) {
                            last_pct = pct;
                            on_progress(pct);
                        }
                    }
                }
                out.close();
                if (!read_ok || downloaded == 0 || (total_len > 0 && downloaded != total_len)) {
                    ok = false;
                    err_out = "下载中断或文件不完整，请重试";
                    std::error_code ec;
                    fs::remove(utf::to_wide(dest_path), ec);
                } else {
                    ok = true;
                }
            } else {
                err_out = "无法写入本地临时文件";
            }
        } else {
            err_out = "HTTP 状态码: " + std::to_string(status_code);
        }
    } else {
        err_out = "网络请求失败，请检查网络连接或代理";
    }

    WinHttpCloseHandle(hReq);
    WinHttpCloseHandle(hConnect);
    WinHttpCloseHandle(hSession);
    return ok;
}

bool DictManager::http_request(const std::string& method, const std::string& url,
                               const std::string& body, const std::vector<std::wstring>& headers,
                               std::string& resp_out, int receive_timeout_ms) {
    std::wstring host, path;
    INTERNET_PORT port = 443;
    bool is_https = true;
    if (!parse_url(url, host, path, port, is_https)) return false;

    HINTERNET hSession = static_cast<HINTERNET>(http_session_);
    bool temp_session = false;
    if (!hSession) {
        hSession = WinHttpOpen(L"WinkUp/1.0", WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY,
                               WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
        if (!hSession) return false;
        WinHttpSetTimeouts(hSession, 1200, 1500, 1500, receive_timeout_ms);
        temp_session = true;
    }

    HINTERNET hConnect = WinHttpConnect(hSession, host.c_str(), port, 0);
    if (!hConnect) { if (temp_session) WinHttpCloseHandle(hSession); return false; }

    DWORD flags = is_https ? WINHTTP_FLAG_SECURE : 0;
    std::wstring wmethod = utf::to_wide(method);
    HINTERNET hReq = WinHttpOpenRequest(hConnect, wmethod.c_str(), path.c_str(), nullptr,
                                        WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, flags);
    if (!hReq) { WinHttpCloseHandle(hConnect); if (temp_session) WinHttpCloseHandle(hSession); return false; }

    WinHttpSetTimeouts(hReq, 1500, 2000, 2000, receive_timeout_ms);
    DWORD redirect_policy = WINHTTP_OPTION_REDIRECT_POLICY_ALWAYS;
    WinHttpSetOption(hReq, WINHTTP_OPTION_REDIRECT_POLICY, &redirect_policy, sizeof(redirect_policy));

    for (const auto& h : headers) {
        WinHttpAddRequestHeaders(hReq, h.c_str(), static_cast<DWORD>(h.size()), WINHTTP_ADDREQ_FLAG_ADD);
    }

    BOOL sent = WinHttpSendRequest(
        hReq, WINHTTP_NO_ADDITIONAL_HEADERS, 0,
        body.empty() ? WINHTTP_NO_REQUEST_DATA : const_cast<char*>(body.data()),
        static_cast<DWORD>(body.size()), static_cast<DWORD>(body.size()), 0);

    bool ok = false;
    if (sent && WinHttpReceiveResponse(hReq, nullptr)) {
        DWORD status_code = 0, sz = sizeof(status_code);
        WinHttpQueryHeaders(hReq, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                            WINHTTP_HEADER_NAME_BY_INDEX, &status_code, &sz, WINHTTP_NO_HEADER_INDEX);
        if (status_code >= 200 && status_code < 300) {
            resp_out.clear();
            char buf[8192];
            bool read_ok = true;
            while (true) {
                DWORD avail = 0;
                if (!WinHttpQueryDataAvailable(hReq, &avail)) {
                    read_ok = false;
                    break;
                }
                if (avail == 0) break;
                DWORD to_read = avail > sizeof(buf) ? sizeof(buf) : avail;
                DWORD read = 0;
                if (!WinHttpReadData(hReq, buf, to_read, &read)) {
                    read_ok = false;
                    break;
                }
                if (read == 0) break;
                resp_out.append(buf, read);
            }
            ok = read_ok;
        }
    }

    WinHttpCloseHandle(hReq);
    WinHttpCloseHandle(hConnect);
    if (temp_session) WinHttpCloseHandle(hSession);
    return ok;
}

bool DictManager::start_download(const std::string& dict_id, ProgressCallback cb) {
    DictCatalogItem target;
    {
        std::lock_guard<std::mutex> lk(mu_);
        bool found = false;
        for (auto& item : catalog_) {
            if (item.id == dict_id) {
                if (item.downloading) return false;
                item.downloading = true;
                item.download_progress = 1;
                item.status_text = "准备下载...";
                target = item;
                found = true;
                break;
            }
        }
        if (!found) return false;
    }

    std::thread([this, target, cb]() {
        auto update_state = [&](int pct, const std::string& st, bool done, bool ok) {
            {
                std::lock_guard<std::mutex> lk(mu_);
                for (auto& item : catalog_) {
                    if (item.id == target.id) {
                        item.download_progress = pct;
                        item.status_text = st;
                        if (done) item.downloading = false;
                        break;
                    }
                }
            }
            if (cb) cb(target.id, pct, st, done, ok);
        };

        fs::path dict_dir = utf::data_dir() / L"dicts";
        std::string out_db = utf::to_utf8((dict_dir / utf::to_wide(target.id + ".sqlite")).wstring());
        int count = 0;
        bool ok = false;
        std::string err;

        if (target.format == "builtin_cs") {
            update_state(40, "正在构建词库索引...", false, false);
            ok = build_builtin_cs_dict(out_db, count);
            if (!ok) err = "构建内置词库失败";
        } else {
            std::string tmp_file = utf::to_utf8((dict_dir / utf::to_wide(target.id + ".tmp")).wstring());
            update_state(5, "正在下载...", false, false);
            if (http_download_file(target.download_url, tmp_file, [&](int pct) {
                update_state(pct, "正在下载 " + std::to_string(pct) + "%", false, false);
            }, err)) {
                update_state(88, "正在建立 SQLite 索引...", false, false);
                if (target.format == "ecdict_csv") {
                    ok = build_from_ecdict_csv(tmp_file, out_db, count);
                    if (!ok) err = "解析 CSV 词典失败";
                } else if (target.format == "webster_json") {
                    ok = build_from_webster_json(tmp_file, out_db, count);
                    if (!ok) err = "解析 JSON 词典失败";
                } else if (target.format == "cedict_gz") {
                    ok = build_from_cedict_gz(tmp_file, out_db, count);
                    if (!ok) err = "解析汉英词典失败";
                } else if (target.format == "kengdic_tsv") {
                    ok = build_from_kengdic_tsv(tmp_file, out_db, count);
                    if (!ok) err = "解析韩语词典失败";
                } else if (target.format == "freedict_tei_xz") {
                    ok = build_from_freedict_tei_xz(tmp_file, out_db, count);
                    if (!ok) err = "解析 FreeDict 词典失败";
                } else if (target.format == "ecdict_sqlite_zip") {
                    // Extract zip using Windows built-in tar.exe
                    fs::path ext_dir = dict_dir / L"tmp_extract";
                    std::error_code ec;
                    fs::remove_all(ext_dir, ec);
                    fs::create_directories(ext_dir, ec);
                    std::wstring cmd = L"tar -xf \"" + utf::to_wide(tmp_file) + L"\" -C \"" + ext_dir.wstring() + L"\"";
                    STARTUPINFOW si{}; si.cb = sizeof(si); si.dwFlags = STARTF_USESHOWWINDOW; si.wShowWindow = SW_HIDE;
                    PROCESS_INFORMATION pi{};
                    if (CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi)) {
                        WaitForSingleObject(pi.hProcess, 60000);
                        CloseHandle(pi.hProcess);
                        CloseHandle(pi.hThread);
                    }
                    // Find .db or .sqlite inside ext_dir
                    try {
                        std::error_code iter_ec;
                        for (const auto& entry : fs::recursive_directory_iterator(ext_dir, iter_ec)) {
                            if (iter_ec) break;
                            auto ext = utf::to_lower(utf::to_utf8(entry.path().extension().wstring()));
                            if (ext == ".db" || ext == ".sqlite") {
                                fs::copy_file(entry.path(), utf::to_wide(out_db), fs::copy_options::overwrite_existing, ec);
                                if (!ec) {
                                    // Count rows
                                    sqlite3* db = nullptr;
                                    if (sqlite3_open(out_db.c_str(), &db) == SQLITE_OK) {
                                        sqlite3_stmt* s = nullptr;
                                        if (sqlite3_prepare_v2(db, "SELECT COUNT(*) FROM stardict;", -1, &s, nullptr) == SQLITE_OK) {
                                            if (sqlite3_step(s) == SQLITE_ROW) count = sqlite3_column_int(s, 0);
                                            sqlite3_finalize(s);
                                        }
                                        sqlite3_close(db);
                                    }
                                    ok = (count > 0);
                                }
                                break;
                            }
                        }
                    } catch (...) {}
                    fs::remove_all(ext_dir, ec);
                    if (!ok) err = "解压 SQLite 词典失败";
                }
                std::error_code ec;
                fs::remove(utf::to_wide(tmp_file), ec);
            }
        }

        if (ok) {
            Storage::InstalledDictMeta meta;
            meta.id = target.id;
            meta.name = target.name;
            meta.lang_pair = target.lang_pair;
            meta.file_path = out_db;
            meta.entry_count = count;
            meta.enabled = true;
            meta.priority = target.priority;
            storage_.upsert_installed_dict(meta);
            clear_cache();
            update_state(100, "已安装 (" + std::to_string(count) + " 词)", true, true);
        } else {
            update_state(0, "失败: " + err, true, false);
        }
    }).detach();

    return true;
}

bool DictManager::import_local_file(const std::string& file_path, const std::string& display_name, std::string& err_out) {
    fs::path src = utf::to_wide(file_path);
    if (!fs::exists(src)) { err_out = "文件不存在"; return false; }

    std::string ext = utf::to_lower(utf::to_utf8(src.extension().wstring()));
    std::string id = "local-" + std::to_string(utf::now_unix());
    std::string name = display_name.empty() ? utf::to_utf8(src.stem().wstring()) : display_name;
    fs::path dest = utf::data_dir() / L"dicts" / utf::to_wide(id + ".sqlite");
    std::string out_db = utf::to_utf8(dest.wstring());

    int count = 0;
    bool ok = false;
    if (ext == ".csv") {
        ok = build_from_ecdict_csv(file_path, out_db, count);
    } else if (ext == ".json") {
        ok = build_from_webster_json(file_path, out_db, count);
    } else if (ext == ".sqlite" || ext == ".db") {
        std::error_code ec;
        fs::copy_file(src, dest, fs::copy_options::overwrite_existing, ec);
        if (!ec) {
            sqlite3* db = nullptr;
            if (sqlite3_open(out_db.c_str(), &db) == SQLITE_OK) {
                sqlite3_stmt* s = nullptr;
                if (sqlite3_prepare_v2(db, "SELECT COUNT(*) FROM stardict;", -1, &s, nullptr) == SQLITE_OK) {
                    if (sqlite3_step(s) == SQLITE_ROW) count = sqlite3_column_int(s, 0);
                    sqlite3_finalize(s);
                }
                sqlite3_close(db);
            }
            ok = (count > 0);
        }
    } else {
        err_out = "仅支持 .csv / .json / .sqlite / .db 格式";
        return false;
    }

    if (!ok) { err_out = "导入失败：词典格式不兼容或无有效词条"; return false; }

    Storage::InstalledDictMeta meta;
    meta.id = id;
    meta.name = name;
    meta.lang_pair = "LOCAL";
    meta.file_path = out_db;
    meta.entry_count = count;
    meta.enabled = true;
    meta.priority = 50;
    storage_.upsert_installed_dict(meta);
    clear_cache();
    return true;
}

static std::vector<std::string> generate_lemma_candidates(const std::string& w) {
    std::vector<std::string> cands;
    std::string lw = utf::to_lower(w);
    cands.push_back(lw);
    auto ends_with = [&](const std::string& suf) {
        return lw.size() > suf.size() + 2 && lw.compare(lw.size() - suf.size(), suf.size(), suf) == 0;
    };
    if (ends_with("ies")) cands.push_back(lw.substr(0, lw.size() - 3) + "y");
    if (ends_with("es"))  cands.push_back(lw.substr(0, lw.size() - 2));
    if (ends_with("s"))   cands.push_back(lw.substr(0, lw.size() - 1));
    if (ends_with("ied")) cands.push_back(lw.substr(0, lw.size() - 3) + "y");
    if (ends_with("ed")) {
        cands.push_back(lw.substr(0, lw.size() - 2));
        cands.push_back(lw.substr(0, lw.size() - 1));
    }
    if (ends_with("ing")) {
        std::string base = lw.substr(0, lw.size() - 3);
        cands.push_back(base);
        cands.push_back(base + "e");
        if (base.size() >= 2 && base[base.size() - 1] == base[base.size() - 2]) {
            cands.push_back(base.substr(0, base.size() - 1));
        }
    }
    return cands;
}

bool DictManager::query_single_sqlite(const Storage::InstalledDictMeta& meta, const std::string& word, DictEntryResult& out) {
    std::lock_guard<std::mutex> lk(db_mu_);
    sqlite3_stmt* stmt = nullptr;
    auto it = open_dbs_.find(meta.file_path);
    if (it != open_dbs_.end()) {
        stmt = it->second.stmt;
    } else {
        sqlite3* db = nullptr;
        if (sqlite3_open_v2(meta.file_path.c_str(), &db, SQLITE_OPEN_READONLY, nullptr) != SQLITE_OK) {
            if (db) sqlite3_close(db);
            return false;
        }
        // Lightweight 16MB mmap + 1.5MB page cache: eliminates read() syscall overhead on ARM64/NVMe without RAM bloat
        sqlite3_exec(db, "PRAGMA mmap_size = 16777216; PRAGMA cache_size = -1500; PRAGMA temp_store = MEMORY; PRAGMA query_only = ON;", nullptr, nullptr, nullptr);
        const char* sql = "SELECT word, phonetic, definition, translation, pos, tag, exchange FROM stardict WHERE word = ? COLLATE NOCASE LIMIT 1;";
        if (sqlite3_prepare_v2(db, sql, -1, &stmt, nullptr) != SQLITE_OK) {
            if (stmt) sqlite3_finalize(stmt);
            sqlite3_close(db);
            return false;
        }
        open_dbs_[meta.file_path] = OpenDict{db, stmt};
    }

    if (!stmt) return false;
    auto candidates = generate_lemma_candidates(word);
    bool found = false;
    for (const auto& cand : candidates) {
        sqlite3_reset(stmt);
        sqlite3_bind_text(stmt, 1, cand.c_str(), static_cast<int>(cand.size()), SQLITE_STATIC);
        if (sqlite3_step(stmt) == SQLITE_ROW) {
            auto col = [&](int idx) -> std::string {
                const char* t = reinterpret_cast<const char*>(sqlite3_column_text(stmt, idx));
                return t ? t : "";
            };
            out.dict_id = meta.id;
            out.dict_name = meta.name;
            out.word = col(0);
            out.phonetic = col(1);
            out.definition = col(2);
            out.translation = col(3);
            out.pos = col(4);
            out.tag = col(5);
            out.exchange = col(6);
            out.is_online = false;
            found = true;
            break;
        }
    }
    sqlite3_reset(stmt);
    return found;
}

std::vector<DictEntryResult> DictManager::query_local_dicts(const std::string& word) {
    std::vector<DictEntryResult> results;
    auto dicts = storage_.list_installed_dicts();
    for (const auto& d : dicts) {
        if (!d.enabled) continue;
        DictEntryResult r;
        if (query_single_sqlite(d, word, r)) {
            results.push_back(std::move(r));
        }
    }
    return results;
}

std::vector<ExampleSentence> DictManager::fetch_bilingual_examples(const std::string& word) {
    std::vector<ExampleSentence> out;
    std::string url = "https://dict.youdao.com/jsonapi?q=" + utf::url_encode(word)
        + "&dicts=%7B%22count%22:1,%22dicts%22:[[%22blng_sents_part%22]]%7D";
    std::string resp;
    if (!http_request("GET", url, "", {}, resp)) return out;
    try {
        auto j = json::parse(resp);
        if (j.contains("blng_sents_part") && j["blng_sents_part"].contains("sentence-pair")) {
            for (const auto& sp : j["blng_sents_part"]["sentence-pair"]) {
                ExampleSentence ex;
                ex.en = sp.value("sentence", "");
                ex.zh = sp.value("sentence-translation", "");
                if (!ex.en.empty()) {
                    out.push_back(std::move(ex));
                    if (out.size() >= 3) break;
                }
            }
        }
    } catch (...) {}
    return out;
}

DictEntryResult DictManager::query_online(const std::string& text, const AppConfig& cfg) {
    DictEntryResult r;
    r.word = text;
    r.is_online = true;

    // 1. OpenAI-compatible engines (OpenAI + Mainland China providers: DeepSeek, Qwen, Zhipu, SiliconFlow)
    auto is_openai_compat = [](const std::string& eng) {
        return eng == "openai" || eng == "deepseek" || eng == "qwen" || eng == "zhipu" || eng == "siliconflow";
    };
    if (is_openai_compat(cfg.online_engine) && !cfg.api_key.empty()) {
        std::string endpoint = cfg.api_endpoint;
        std::string model = cfg.api_model;
        if (cfg.online_engine == "deepseek") {
            if (endpoint.empty()) endpoint = "https://api.deepseek.com/chat/completions";
            if (model.empty()) model = "deepseek-chat";
            r.dict_name = "DeepSeek (" + model + ")";
        } else if (cfg.online_engine == "qwen") {
            if (endpoint.empty()) endpoint = "https://dashscope.aliyuncs.com/compatible-mode/v1/chat/completions";
            if (model.empty()) model = "qwen-turbo";
            r.dict_name = "通义千问 (" + model + ")";
        } else if (cfg.online_engine == "zhipu") {
            if (endpoint.empty()) endpoint = "https://open.bigmodel.cn/api/paas/v4/chat/completions";
            if (model.empty()) model = "glm-4-flash";
            r.dict_name = "智谱 GLM (" + model + ")";
        } else if (cfg.online_engine == "siliconflow") {
            if (endpoint.empty()) endpoint = "https://api.siliconflow.cn/v1/chat/completions";
            if (model.empty()) model = "Qwen/Qwen2.5-7B-Instruct";
            r.dict_name = "硅基流动 (" + model + ")";
        } else {
            if (endpoint.empty()) endpoint = "https://api.openai.com/v1/chat/completions";
            if (model.empty()) model = "gpt-4o-mini";
            r.dict_name = "AI 翻译 (" + model + ")";
        }
        r.dict_id = "online-" + cfg.online_engine;
        json payload = {
            {"model", model},
            {"temperature", 0.2},
            {"messages", {
                {{"role", "system"}, {"content", "You are a concise dictionary & translator. Translate the user's text into natural Simplified Chinese (or English if input is Chinese). If it is a single English word, give IPA phonetic on the first line and concise part-of-speech definitions below. No extra chatter."}},
                {{"role", "user"}, {"content", text}}
            }}
        };
        std::string resp;
        std::vector<std::wstring> hdrs = {
            L"Content-Type: application/json",
            L"Authorization: Bearer " + utf::to_wide(cfg.api_key)
        };
        std::string payload_str = payload.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace);
        if (http_request("POST", endpoint, payload_str, hdrs, resp, 15000)) {
            try {
                auto j = json::parse(resp);
                r.translation = j["choices"][0]["message"]["content"].get<std::string>();
            } catch (...) {}
        }
        return r;
    }

    // 2. Mainland China direct free engine: MyMemory (also aliased as "bing" for existing configs)
    auto query_mymemory = [&](const std::string& input) -> std::string {
        // MyMemory free API accepts up to ~500 bytes per GET request; chunk strictly on UTF-8 boundaries
        std::string langpair = is_mostly_cjk(input) ? "zh-CN|en" : "en|zh-CN";
        std::vector<std::string> chunks;
        constexpr size_t kMaxChunkBytes = 400;
        if (input.size() <= 420) {
            std::string part = utf::trim(input);
            if (!part.empty()) chunks.push_back(std::move(part));
        } else {
            size_t pos = 0;
            while (pos < input.size()) {
                if (input.size() - pos <= kMaxChunkBytes) {
                    std::string part = utf::trim(input.substr(pos));
                    if (!part.empty()) chunks.push_back(std::move(part));
                    break;
                }
                size_t limit = pos + kMaxChunkBytes;
                while (limit > pos && (static_cast<unsigned char>(input[limit]) & 0xC0) == 0x80) {
                    --limit;
                }
                if (limit == pos) {
                    limit = pos + 1;
                    while (limit < input.size() && (static_cast<unsigned char>(input[limit]) & 0xC0) == 0x80) {
                        ++limit;
                    }
                }
                size_t best_cut = 0;
                size_t best_space = 0;
                size_t min_cut = pos + (std::min<size_t>)(60, (limit - pos) / 2);
                for (size_t i = pos; i < limit; ) {
                    unsigned char c = static_cast<unsigned char>(input[i]);
                    size_t clen = 1;
                    if ((c & 0x80) == 0) clen = 1;
                    else if ((c & 0xE0) == 0xC0) clen = 2;
                    else if ((c & 0xF0) == 0xE0) clen = 3;
                    else if ((c & 0xF8) == 0xF0) clen = 4;
                    if (i + clen > limit) break;
                    size_t next = i + clen;
                    if (next >= min_cut) {
                        if (clen == 1) {
                            if (c == '.' || c == '!' || c == '?' || c == ';' || c == '\n') {
                                best_cut = next;
                            } else if (c == ' ' || c == '\t') {
                                best_space = next;
                            }
                        } else if (clen == 3) {
                            unsigned char c2 = static_cast<unsigned char>(input[i + 1]);
                            unsigned char c3 = static_cast<unsigned char>(input[i + 2]);
                            // CJK sentence punctuation: 。(E3 80 82), ！(EF BC 81), ？(EF BC 9F), ；(EF BC 9B)
                            if ((c == 0xE3 && c2 == 0x80 && c3 == 0x82) ||
                                (c == 0xEF && c2 == 0xBC && (c3 == 0x81 || c3 == 0x9F || c3 == 0x9B))) {
                                best_cut = next;
                            }
                        }
                    }
                    i = next;
                }
                size_t cut = best_cut ? best_cut : (best_space ? best_space : limit);
                std::string part = utf::trim(input.substr(pos, cut - pos));
                if (!part.empty()) chunks.push_back(std::move(part));
                pos = cut;
                while (pos < input.size() && (input[pos] == ' ' || input[pos] == '\t' || input[pos] == '\n' || input[pos] == '\r')) {
                    ++pos;
                }
            }
        }
        std::string combined;
        for (const auto& chunk : chunks) {
            std::string url = "https://api.mymemory.translated.net/get?q=" + utf::url_encode(chunk)
                + "&langpair=" + utf::url_encode(langpair);
            std::string resp;
            if (http_request("GET", url, "", {}, resp)) {
                try {
                    auto j = json::parse(resp);
                    if (j.contains("responseData") && j["responseData"].contains("translatedText") &&
                        j["responseData"]["translatedText"].is_string()) {
                        std::string seg = utf::trim(j["responseData"]["translatedText"].get<std::string>());
                        if (!seg.empty()) {
                            if (!combined.empty()) combined += " ";
                            combined += seg;
                        }
                    }
                } catch (...) {}
            }
        }
        return combined;
    };

    if (cfg.online_engine == "bing" || cfg.online_engine == "mymemory") {
        r.dict_id = "online-cn-direct";
        r.dict_name = "国内直连翻译";
        r.translation = query_mymemory(text);
        if (!r.translation.empty()) return r;
        // Fallback to Google GTX below if MyMemory fails
    }

    // 3. Mainland China direct free engine: Youdao Dict (words/phrases) + MyMemory/Google fallback (long sentences)
    if (cfg.online_engine == "youdao_free") {
        r.dict_id = "online-youdao";
        r.dict_name = "有道翻译";
        std::string url = "https://dict.youdao.com/jsonapi?q=" + utf::url_encode(text);
        std::string resp;
        if (http_request("GET", url, "", {}, resp)) {
            try {
                auto j = json::parse(resp);
                if (j.contains("fanyi") && j["fanyi"].contains("tran") && j["fanyi"]["tran"].is_string()) {
                    r.translation = j["fanyi"]["tran"].get<std::string>();
                } else if (j.contains("ec") && j["ec"].contains("word") && j["ec"]["word"].is_array() && !j["ec"]["word"].empty()) {
                    const auto& w = j["ec"]["word"][0];
                    if (w.contains("usphone") && w["usphone"].is_string()) r.phonetic = w["usphone"].get<std::string>();
                    else if (w.contains("ukphone") && w["ukphone"].is_string()) r.phonetic = w["ukphone"].get<std::string>();
                    std::ostringstream oss;
                    if (w.contains("trs") && w["trs"].is_array()) {
                        for (const auto& tr : w["trs"]) {
                            if (tr.contains("tr") && tr["tr"].is_array() && !tr["tr"].empty()) {
                                const auto& l = tr["tr"][0]["l"]["i"];
                                if (l.is_array() && !l.empty() && l[0].is_string()) {
                                    oss << l[0].get<std::string>() << "\n";
                                }
                            }
                        }
                    }
                    r.translation = utf::trim(oss.str());
                } else if (j.contains("ce") && j["ce"].contains("word") && j["ce"]["word"].is_array() && !j["ce"]["word"].empty()) {
                    const auto& w = j["ce"]["word"][0];
                    if (w.contains("phone") && w["phone"].is_string()) r.phonetic = w["phone"].get<std::string>();
                    std::ostringstream oss;
                    if (w.contains("trs") && w["trs"].is_array()) {
                        for (const auto& tr : w["trs"]) {
                            if (tr.contains("tr") && tr["tr"].is_array() && !tr["tr"].empty()) {
                                const auto& l = tr["tr"][0]["l"]["i"];
                                if (l.is_array()) {
                                    for (const auto& part : l) {
                                        if (part.is_string()) oss << part.get<std::string>();
                                        else if (part.is_object() && part.contains("#text") && part["#text"].is_string())
                                            oss << part["#text"].get<std::string>();
                                    }
                                    oss << "\n";
                                }
                            }
                        }
                    }
                    r.translation = utf::trim(oss.str());
                } else if (j.contains("web_trans") && j["web_trans"].contains("web-translation") &&
                           j["web_trans"]["web-translation"].is_array() && !j["web_trans"]["web-translation"].empty()) {
                    const auto& wt = j["web_trans"]["web-translation"][0];
                    if (wt.contains("trans") && wt["trans"].is_array() && !wt["trans"].empty()) {
                        r.translation = wt["trans"][0].value("value", "");
                    }
                }
            } catch (...) {}
        }
        if (!r.translation.empty()) return r;
        // Long sentence not covered by Youdao dict endpoint -> fall back to MyMemory / Google GTX
        r.translation = query_mymemory(text);
        if (!r.translation.empty()) return r;
    }

    if (cfg.online_engine == "deepl" && !cfg.api_key.empty()) {
        r.dict_id = "online-deepl";
        r.dict_name = "DeepL 翻译";
        std::string url = cfg.api_endpoint.find("deepl") != std::string::npos
            ? cfg.api_endpoint : "https://api-free.deepl.com/v2/translate";
        json payload = {
            {"text", {text}},
            {"target_lang", is_mostly_cjk(text) ? "EN" : "ZH"}
        };
        std::string resp;
        std::vector<std::wstring> hdrs = {
            L"Content-Type: application/json",
            L"Authorization: DeepL-Auth-Key " + utf::to_wide(cfg.api_key)
        };
        std::string payload_str = payload.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace);
        if (http_request("POST", url, payload_str, hdrs, resp, 8000)) {
            try {
                auto j = json::parse(resp);
                r.translation = j["translations"][0]["text"].get<std::string>();
            } catch (...) {}
        }
        return r;
    }

    // Default: Free Google Translate GTX endpoint (auto bidirectional: CJK -> EN, other -> ZH)
    r.dict_id = "online-google";
    r.dict_name = "在线翻译";
    std::string tl = is_mostly_cjk(text) ? "en" : (cfg.target_lang.empty() ? "zh-CN" : cfg.target_lang);
    std::string url = "https://translate.googleapis.com/translate_a/single?client=gtx&sl=auto&tl="
        + utf::url_encode(tl) + "&dt=t&dt=bd&q=" + utf::url_encode(text);

    uint64_t now_tick = GetTickCount64();
    std::string resp;
    bool req_ok = false;
    if (now_tick >= g_online_down_until.load()) {
        req_ok = http_request("GET", url, "", {}, resp);
        if (!req_ok) {
            g_online_down_until.store(now_tick + 15000);
        } else {
            g_online_down_until.store(0);
        }
    }
    if (!req_ok) {
        // Fallback to MyMemory direct endpoint when Google GTX is unreachable
        r.translation = query_mymemory(text);
        if (!r.translation.empty()) {
            r.dict_id = "online-cn-direct";
            r.dict_name = "在线翻译";
        }
        return r;
    }
    if (req_ok) {
        try {
            auto j = json::parse(resp);
            std::string translated;
            if (j.is_array() && !j.empty() && j[0].is_array()) {
                for (const auto& seg : j[0]) {
                    if (seg.is_array() && !seg.empty() && seg[0].is_string()) {
                        translated += seg[0].get<std::string>();
                    }
                }
            }
            // Also append brief dictionary POS entries if available (j[1])
            if (j.size() > 1 && j[1].is_array() && !j[1].empty()) {
                std::ostringstream oss;
                if (!translated.empty()) oss << translated << "\n";
                for (const auto& pos_block : j[1]) {
                    if (pos_block.is_array() && pos_block.size() >= 2 && pos_block[0].is_string() && pos_block[1].is_array()) {
                        oss << pos_block[0].get<std::string>() << ". ";
                        int c = 0;
                        for (const auto& w : pos_block[1]) {
                            if (w.is_string()) {
                                if (c > 0) oss << "；";
                                oss << w.get<std::string>();
                                if (++c >= 4) break;
                            }
                        }
                        oss << "\n";
                    }
                }
                r.translation = utf::trim(oss.str());
            } else {
                r.translation = utf::trim(translated);
            }
        } catch (...) {}
    }
    return r;
}

std::string DictManager::make_cache_key(const std::string& query, const AppConfig& cfg) {
    return utf::to_lower(query) + "|" + cfg.online_engine + "|" + cfg.target_lang
        + "|" + cfg.preferred_source + "|" + (cfg.online_fallback ? "1" : "0")
        + "|" + cfg.api_model + "|" + cfg.api_endpoint
        + "|" + (cfg.geek_mode ? "1" : "0");
}

void DictManager::cache_put(const std::string& key, const std::vector<DictEntryResult>& entries) {
    std::lock_guard<std::mutex> lk(mu_);
    auto it = lru_map_.find(key);
    if (it != lru_map_.end()) {
        it->second->entries = entries;
        lru_list_.splice(lru_list_.begin(), lru_list_, it->second);
        return;
    }
    if (lru_list_.size() >= MAX_CACHE) {
        lru_map_.erase(lru_list_.back().key);
        lru_list_.pop_back();
    }
    lru_list_.push_front({key, entries});
    lru_map_[key] = lru_list_.begin();
}

static void apply_preferred_order(std::vector<DictEntryResult>& entries, const AppConfig& cfg) {
    if (entries.empty() || cfg.preferred_source.empty() || cfg.preferred_source == "auto") return;
    const std::string& pref = cfg.preferred_source;
    auto is_preferred = [&](const DictEntryResult& e) {
        if (pref == "online") return e.is_online || e.dict_id.rfind("online", 0) == 0;
        return e.dict_id == pref;
    };
    std::stable_partition(entries.begin(), entries.end(), is_preferred);
}

static int64_t record_history_for(Storage& storage, const LookupResponse& resp, const AppConfig& cfg) {
    if (cfg.incognito_mode || resp.entries.empty()) return 0;
    HistoryItem h;
    h.query = resp.query;
    h.is_word = resp.is_word;
    h.source_dict = resp.entries[0].dict_name;
    h.summary = !resp.entries[0].translation.empty()
        ? resp.entries[0].translation : resp.entries[0].definition;
    if (h.summary.size() > 180) h.summary = utf::truncate_utf8(h.summary, 180) + "...";
    h.created_at = utf::now_unix();
    return storage.add_history(h);
}

LookupResponse DictManager::lookup(const std::string& raw_query, const AppConfig& cfg, bool record_history,
                                   bool* out_pending_online) {
    if (out_pending_online) *out_pending_online = false;
    LookupResponse resp;
    resp.query = utf::normalize_pdf_text(raw_query);
    if (resp.query.empty()) {
        resp.error = "未检测到选中文本";
        return resp;
    }

    // Strip surrounding ASCII/CJK punctuation & smart quotes for clean single-word lookup
    std::string cleaned = utf::strip_surrounding_punct(resp.query);
    if (!cleaned.empty() && utf::is_single_word(cleaned)) {
        resp.query = cleaned;
        resp.is_word = true;
    } else {
        resp.is_word = false;
    }
    resp.incognito = cfg.incognito_mode;
    VocabItem existing_vocab;
    if (storage_.get_vocab_by_word(resp.query, existing_vocab)) {
        resp.in_vocab = true;
        resp.vocab_note = existing_vocab.note;
        resp.vocab_folder_id = existing_vocab.folder_id;
    } else {
        resp.in_vocab = false;
    }

    // 1. Check LRU cache
    const std::string cache_key = make_cache_key(resp.query, cfg);
    bool cache_hit = false;
    {
        std::lock_guard<std::mutex> lk(mu_);
        auto it = lru_map_.find(cache_key);
        if (it != lru_map_.end()) {
            lru_list_.splice(lru_list_.begin(), lru_list_, it->second);
            resp.entries = it->second->entries;
            cache_hit = true;
        }
    }

    // 2. Local dicts first; online work is either deferred (popup path) or done synchronously.
    if (!cache_hit) {
        if (resp.is_word) {
            resp.entries = query_local_dicts(resp.query);
        } else if (resp.query.size() <= 32 && resp.query.find(' ') != std::string::npos) {
            // Scanned PDF OCR layers may split single English words with spaces
            // (e.g. "b l o w n"). If collapsing spaces matches a local dictionary entry, use it.
            std::string collapsed;
            bool all_latin_or_space = true;
            for (unsigned char c : resp.query) {
                if (std::isspace(c)) continue;
                if (std::isalpha(c) || c == '-' || c == '\'') collapsed.push_back(static_cast<char>(c));
                else { all_latin_or_space = false; break; }
            }
            if (all_latin_or_space && collapsed.size() >= 2 && collapsed.size() <= 28) {
                auto repaired = query_local_dicts(collapsed);
                if (!repaired.empty()) {
                    resp.query = collapsed;
                    resp.is_word = true;
                    VocabItem repaired_vocab;
                    if (storage_.get_vocab_by_word(resp.query, repaired_vocab)) {
                        resp.in_vocab = true;
                        resp.vocab_note = repaired_vocab.note;
                        resp.vocab_folder_id = repaired_vocab.folder_id;
                    } else {
                        resp.in_vocab = false;
                        resp.vocab_note.clear();
                        resp.vocab_folder_id = 0;
                    }
                    resp.entries = std::move(repaired);
                }
            }
        }
        const bool prefer_online = (cfg.preferred_source == "online");
        const bool need_online_translate = cfg.online_fallback && (resp.entries.empty() || !resp.is_word || prefer_online);
        bool has_online = false;
        for (const auto& e : resp.entries) {
            if (e.is_online) { has_online = true; break; }
        }
        bool has_examples = false;
        for (const auto& e : resp.entries) {
            if (!e.examples.empty()) { has_examples = true; break; }
        }
        const bool need_examples = !cfg.geek_mode && resp.is_word && !resp.entries.empty() && cfg.online_fallback && !has_examples;
        const bool wants_online = (need_online_translate && !has_online) || need_examples;

        if (out_pending_online && wants_online) {
            // Defer all network work so the popup can appear immediately with the local result
            // (or a loading state for pure sentences) and update in place once online data arrives.
            *out_pending_online = true;
            resp.pending_online = true;
            if (record_history && !resp.entries.empty()) {
                resp.history_id = record_history_for(storage_, resp, cfg);
            }
            return resp;
        }

        if (need_online_translate && !has_online) {
            auto online = query_online(resp.query, cfg);
            if (!online.translation.empty() || !online.definition.empty()) {
                if (prefer_online) {
                    resp.entries.insert(resp.entries.begin(), std::move(online));
                } else {
                    resp.entries.push_back(std::move(online));
                }
            }
        }
        apply_preferred_order(resp.entries, cfg);
        if (need_examples) {
            auto exs = fetch_bilingual_examples(resp.query);
            if (!exs.empty()) {
                for (auto& e : resp.entries) {
                    if (e.examples.empty()) e.examples = exs;
                }
            }
        }
        if (!resp.entries.empty()) cache_put(cache_key, resp.entries);
    }

    if (resp.entries.empty()) {
        resp.error = "未找到释义（请在控制台下载本地词典或开启在线翻译）";
    } else if (record_history && !cfg.incognito_mode) {
        resp.history_id = record_history_for(storage_, resp, cfg);
    }
    return resp;
}

LookupResponse DictManager::complete_online_lookup(const LookupResponse& partial, const AppConfig& cfg,
                                                   bool record_history) {
    LookupResponse full = partial;
    full.pending_online = false;

    const std::string cache_key = make_cache_key(full.query, cfg);
    bool cache_hit = false;
    {
        std::lock_guard<std::mutex> lk(mu_);
        auto it = lru_map_.find(cache_key);
        if (it != lru_map_.end()) {
            lru_list_.splice(lru_list_.begin(), lru_list_, it->second);
            full.entries = it->second->entries;
            cache_hit = true;
        }
    }

    if (!cache_hit) {
        const bool prefer_online = (cfg.preferred_source == "online");
        const bool want_translate = cfg.online_fallback && (full.entries.empty() || !full.is_word || prefer_online);
        bool has_online = false;
        for (const auto& e : full.entries) {
            if (e.is_online) { has_online = true; break; }
        }
        if (want_translate && !has_online) {
            auto online = query_online(full.query, cfg);
            if (!online.translation.empty() || !online.definition.empty()) {
                if (prefer_online) full.entries.insert(full.entries.begin(), std::move(online));
                else full.entries.push_back(std::move(online));
            }
        }
        apply_preferred_order(full.entries, cfg);

        bool has_examples = false;
        for (const auto& e : full.entries) {
            if (!e.examples.empty()) { has_examples = true; break; }
        }
        if (!cfg.geek_mode && full.is_word && !full.entries.empty() && cfg.online_fallback && !has_examples) {
            auto exs = fetch_bilingual_examples(full.query);
            if (!exs.empty()) {
                for (auto& e : full.entries) {
                    if (e.examples.empty()) e.examples = exs;
                }
            }
        }
        if (!full.entries.empty()) cache_put(cache_key, full.entries);
    }

    if (full.entries.empty()) {
        full.error = "未找到释义（请在控制台下载本地词典或开启在线翻译）";
    } else {
        full.error.clear();
        if (record_history && full.history_id == 0 && !cfg.incognito_mode) {
            full.history_id = record_history_for(storage_, full, cfg);
        }
    }
    return full;
}
