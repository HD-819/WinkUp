#include "storage.h"
#include "utf_util.h"
#include "../third_party/sqlite/sqlite3.h"
#include "../third_party/json/json.hpp"
#include <sstream>

using json = nlohmann::json;

Storage::~Storage() {
    close();
}

void Storage::close() {
    std::lock_guard<std::mutex> lk(mu_);
    if (db_) {
        sqlite3_close(db_);
        db_ = nullptr;
    }
}

bool Storage::exec_sql(const char* sql) {
    char* err = nullptr;
    int rc = sqlite3_exec(db_, sql, nullptr, nullptr, &err);
    if (err) sqlite3_free(err);
    return rc == SQLITE_OK;
}

bool Storage::init(const std::string& db_path) {
    std::lock_guard<std::mutex> lk(mu_);
    if (sqlite3_open(db_path.c_str(), &db_) != SQLITE_OK) {
        return false;
    }
    exec_sql("PRAGMA journal_mode=WAL;");
    exec_sql("PRAGMA synchronous=NORMAL;");

    const char* schema = R"SQL(
        CREATE TABLE IF NOT EXISTS kv_config (
            k TEXT PRIMARY KEY,
            v TEXT NOT NULL
        );
        CREATE TABLE IF NOT EXISTS installed_dicts (
            id TEXT PRIMARY KEY,
            name TEXT NOT NULL,
            lang_pair TEXT NOT NULL DEFAULT 'EN -> ZH',
            file_path TEXT NOT NULL,
            entry_count INTEGER NOT NULL DEFAULT 0,
            enabled INTEGER NOT NULL DEFAULT 1,
            priority INTEGER NOT NULL DEFAULT 100
        );
        CREATE TABLE IF NOT EXISTS vocabulary (
            id INTEGER PRIMARY KEY AUTOINCREMENT,
            word TEXT NOT NULL UNIQUE COLLATE NOCASE,
            phonetic TEXT DEFAULT '',
            translation TEXT NOT NULL,
            source_dict TEXT DEFAULT '',
            note TEXT DEFAULT '',
            created_at INTEGER NOT NULL
        );
        CREATE TABLE IF NOT EXISTS history (
            id INTEGER PRIMARY KEY AUTOINCREMENT,
            query TEXT NOT NULL,
            summary TEXT NOT NULL,
            source_dict TEXT DEFAULT '',
            is_word INTEGER NOT NULL DEFAULT 1,
            created_at INTEGER NOT NULL
        );
        CREATE INDEX IF NOT EXISTS idx_history_created ON history(created_at DESC);
        CREATE INDEX IF NOT EXISTS idx_vocab_created ON vocabulary(created_at DESC);
    )SQL";

    bool ok = exec_sql(schema);
    if (ok) {
        // Clean up any legacy meaningless punctuation/symbol-only history rows
        std::vector<int64_t> bad_ids;
        sqlite3_stmt* s = nullptr;
        if (sqlite3_prepare_v2(db_, "SELECT id, query FROM history;", -1, &s, nullptr) == SQLITE_OK) {
            while (sqlite3_step(s) == SQLITE_ROW) {
                int64_t id = sqlite3_column_int64(s, 0);
                const char* q = reinterpret_cast<const char*>(sqlite3_column_text(s, 1));
                if (!q || !utf::is_meaningful_query(q)) bad_ids.push_back(id);
            }
            sqlite3_finalize(s);
        }
        if (!bad_ids.empty()) {
            exec_sql("BEGIN TRANSACTION;");
            sqlite3_stmt* del = nullptr;
            if (sqlite3_prepare_v2(db_, "DELETE FROM history WHERE id=?;", -1, &del, nullptr) == SQLITE_OK) {
                for (int64_t id : bad_ids) {
                    sqlite3_reset(del);
                    sqlite3_bind_int64(del, 1, id);
                    sqlite3_step(del);
                }
                sqlite3_finalize(del);
            }
            exec_sql("COMMIT;");
        }
    }
    return ok;
}

AppConfig Storage::load_config() {
    std::lock_guard<std::mutex> lk(mu_);
    AppConfig cfg;
    if (!db_) return cfg;

    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(db_, "SELECT v FROM kv_config WHERE k='app_config';", -1, &stmt, nullptr) == SQLITE_OK) {
        if (sqlite3_step(stmt) == SQLITE_ROW) {
            const char* txt = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 0));
            if (txt) {
                try {
                    auto j = json::parse(txt);
                    cfg.trigger_hold = j.value("trigger_hold", cfg.trigger_hold);
                    cfg.hold_duration_ms = j.value("hold_duration_ms", cfg.hold_duration_ms);
                    cfg.trigger_middle_click = j.value("trigger_middle_click", cfg.trigger_middle_click);
                    cfg.trigger_hotkey = j.value("trigger_hotkey", cfg.trigger_hotkey);
                    cfg.hotkey_mode = j.value("hotkey_mode", cfg.hotkey_mode);
                    cfg.theme = j.value("theme", cfg.theme);
                    cfg.acrylic_enabled = j.value("acrylic_enabled", cfg.acrylic_enabled);
                    cfg.incognito_mode = j.value("incognito_mode", cfg.incognito_mode);
                    cfg.font_size = j.value("font_size", cfg.font_size);
                    cfg.animations_enabled = j.value("animations_enabled", cfg.animations_enabled);
                    cfg.preferred_source = j.value("preferred_source", cfg.preferred_source);
                    cfg.silent_on_close = j.value("silent_on_close", cfg.silent_on_close);
                    cfg.onboarding_done = j.value("onboarding_done", cfg.onboarding_done);
                    cfg.region = j.value("region", cfg.region);
                    cfg.tts_source = j.value("tts_source", cfg.tts_source);
                    cfg.privacy_mode = j.value("privacy_mode", cfg.privacy_mode);
                    cfg.enter_to_translate = j.value("enter_to_translate", cfg.enter_to_translate);
                    cfg.ocr_hotkey_enabled = j.value("ocr_hotkey_enabled", cfg.ocr_hotkey_enabled);
                    cfg.ocr_hotkey = j.value("ocr_hotkey", cfg.ocr_hotkey);
                    cfg.ocr_chord_enabled = j.value("ocr_chord_enabled", cfg.ocr_chord_enabled);
                    cfg.popup_style_json = j.value("popup_style_json", cfg.popup_style_json);
                    if (cfg.font_size < 11) cfg.font_size = 11;
                    if (cfg.font_size > 20) cfg.font_size = 20;
                    cfg.online_fallback = j.value("online_fallback", cfg.online_fallback);
                    cfg.online_engine = j.value("online_engine", cfg.online_engine);
                    cfg.target_lang = j.value("target_lang", cfg.target_lang);
                    cfg.api_endpoint = j.value("api_endpoint", cfg.api_endpoint);
                    cfg.api_key = j.value("api_key", cfg.api_key);
                    cfg.api_model = j.value("api_model", cfg.api_model);
                    if (j.contains("blacklist") && j["blacklist"].is_array()) {
                        cfg.blacklist = j["blacklist"].get<std::vector<std::string>>();
                    }
                } catch (...) {}
            }
        }
        sqlite3_finalize(stmt);
    }
    return cfg;
}

bool Storage::save_config(const AppConfig& cfg) {
    std::lock_guard<std::mutex> lk(mu_);
    if (!db_) return false;

    json j = {
        {"trigger_hold", cfg.trigger_hold},
        {"hold_duration_ms", cfg.hold_duration_ms},
        {"trigger_middle_click", cfg.trigger_middle_click},
        {"trigger_hotkey", cfg.trigger_hotkey},
        {"hotkey_mode", cfg.hotkey_mode},
        {"theme", cfg.theme},
        {"acrylic_enabled", cfg.acrylic_enabled},
        {"incognito_mode", cfg.incognito_mode},
        {"font_size", cfg.font_size},
        {"animations_enabled", cfg.animations_enabled},
        {"preferred_source", cfg.preferred_source},
        {"silent_on_close", cfg.silent_on_close},
        {"onboarding_done", cfg.onboarding_done},
        {"region", cfg.region},
        {"tts_source", cfg.tts_source},
        {"privacy_mode", cfg.privacy_mode},
        {"enter_to_translate", cfg.enter_to_translate},
        {"ocr_hotkey_enabled", cfg.ocr_hotkey_enabled},
        {"ocr_hotkey", cfg.ocr_hotkey},
        {"ocr_chord_enabled", cfg.ocr_chord_enabled},
        {"popup_style_json", cfg.popup_style_json},
        {"online_fallback", cfg.online_fallback},
        {"online_engine", cfg.online_engine},
        {"target_lang", cfg.target_lang},
        {"api_endpoint", cfg.api_endpoint},
        {"api_key", cfg.api_key},
        {"api_model", cfg.api_model},
        {"blacklist", cfg.blacklist}
    };
    std::string dump = j.dump();

    sqlite3_stmt* stmt = nullptr;
    const char* sql = "INSERT INTO kv_config(k, v) VALUES('app_config', ?) ON CONFLICT(k) DO UPDATE SET v=excluded.v;";
    if (sqlite3_prepare_v2(db_, sql, -1, &stmt, nullptr) != SQLITE_OK) return false;
    sqlite3_bind_text(stmt, 1, dump.c_str(), -1, SQLITE_TRANSIENT);
    bool ok = (sqlite3_step(stmt) == SQLITE_DONE);
    sqlite3_finalize(stmt);
    return ok;
}

std::vector<Storage::InstalledDictMeta> Storage::list_installed_dicts() {
    std::lock_guard<std::mutex> lk(mu_);
    std::vector<InstalledDictMeta> out;
    if (!db_) return out;

    sqlite3_stmt* stmt = nullptr;
    const char* sql = "SELECT id, name, lang_pair, file_path, entry_count, enabled, priority FROM installed_dicts ORDER BY priority ASC, name ASC;";
    if (sqlite3_prepare_v2(db_, sql, -1, &stmt, nullptr) == SQLITE_OK) {
        while (sqlite3_step(stmt) == SQLITE_ROW) {
            InstalledDictMeta m;
            m.id = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 0));
            m.name = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 1));
            m.lang_pair = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 2));
            m.file_path = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 3));
            m.entry_count = sqlite3_column_int(stmt, 4);
            m.enabled = sqlite3_column_int(stmt, 5) != 0;
            m.priority = sqlite3_column_int(stmt, 6);
            out.push_back(std::move(m));
        }
        sqlite3_finalize(stmt);
    }
    return out;
}

bool Storage::upsert_installed_dict(const InstalledDictMeta& meta) {
    std::lock_guard<std::mutex> lk(mu_);
    if (!db_) return false;
    const char* sql = R"SQL(
        INSERT INTO installed_dicts(id, name, lang_pair, file_path, entry_count, enabled, priority)
        VALUES(?, ?, ?, ?, ?, ?, ?)
        ON CONFLICT(id) DO UPDATE SET
            name=excluded.name,
            lang_pair=excluded.lang_pair,
            file_path=excluded.file_path,
            entry_count=excluded.entry_count,
            enabled=excluded.enabled,
            priority=excluded.priority;
    )SQL";
    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(db_, sql, -1, &stmt, nullptr) != SQLITE_OK) return false;
    sqlite3_bind_text(stmt, 1, meta.id.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 2, meta.name.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 3, meta.lang_pair.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 4, meta.file_path.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_int(stmt, 5, meta.entry_count);
    sqlite3_bind_int(stmt, 6, meta.enabled ? 1 : 0);
    sqlite3_bind_int(stmt, 7, meta.priority);
    bool ok = (sqlite3_step(stmt) == SQLITE_DONE);
    sqlite3_finalize(stmt);
    return ok;
}

bool Storage::set_dict_enabled(const std::string& id, bool enabled) {
    std::lock_guard<std::mutex> lk(mu_);
    if (!db_) return false;
    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(db_, "UPDATE installed_dicts SET enabled=? WHERE id=?;", -1, &stmt, nullptr) != SQLITE_OK) return false;
    sqlite3_bind_int(stmt, 1, enabled ? 1 : 0);
    sqlite3_bind_text(stmt, 2, id.c_str(), -1, SQLITE_TRANSIENT);
    bool ok = (sqlite3_step(stmt) == SQLITE_DONE);
    sqlite3_finalize(stmt);
    return ok;
}

bool Storage::set_dict_priority(const std::string& id, int priority) {
    std::lock_guard<std::mutex> lk(mu_);
    if (!db_) return false;
    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(db_, "UPDATE installed_dicts SET priority=? WHERE id=?;", -1, &stmt, nullptr) != SQLITE_OK) return false;
    sqlite3_bind_int(stmt, 1, priority);
    sqlite3_bind_text(stmt, 2, id.c_str(), -1, SQLITE_TRANSIENT);
    bool ok = (sqlite3_step(stmt) == SQLITE_DONE);
    sqlite3_finalize(stmt);
    return ok;
}

bool Storage::remove_installed_dict(const std::string& id) {
    std::lock_guard<std::mutex> lk(mu_);
    if (!db_) return false;
    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(db_, "DELETE FROM installed_dicts WHERE id=?;", -1, &stmt, nullptr) != SQLITE_OK) return false;
    sqlite3_bind_text(stmt, 1, id.c_str(), -1, SQLITE_TRANSIENT);
    bool ok = (sqlite3_step(stmt) == SQLITE_DONE);
    sqlite3_finalize(stmt);
    return ok;
}

bool Storage::is_in_vocab(const std::string& word) {
    std::lock_guard<std::mutex> lk(mu_);
    if (!db_) return false;
    sqlite3_stmt* stmt = nullptr;
    bool found = false;
    if (sqlite3_prepare_v2(db_, "SELECT 1 FROM vocabulary WHERE word=? LIMIT 1;", -1, &stmt, nullptr) == SQLITE_OK) {
        sqlite3_bind_text(stmt, 1, word.c_str(), -1, SQLITE_TRANSIENT);
        found = (sqlite3_step(stmt) == SQLITE_ROW);
        sqlite3_finalize(stmt);
    }
    return found;
}

int64_t Storage::add_vocab(const VocabItem& item) {
    std::lock_guard<std::mutex> lk(mu_);
    if (!db_) return 0;
    const char* sql = R"SQL(
        INSERT INTO vocabulary(word, phonetic, translation, source_dict, note, created_at)
        VALUES(?, ?, ?, ?, ?, ?)
        ON CONFLICT(word) DO UPDATE SET
            phonetic=excluded.phonetic,
            translation=excluded.translation,
            source_dict=excluded.source_dict,
            created_at=excluded.created_at;
    )SQL";
    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(db_, sql, -1, &stmt, nullptr) != SQLITE_OK) return 0;
    sqlite3_bind_text(stmt, 1, item.word.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 2, item.phonetic.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 3, item.translation.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 4, item.source_dict.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 5, item.note.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_int64(stmt, 6, item.created_at > 0 ? item.created_at : utf::now_unix());
    int64_t id = 0;
    if (sqlite3_step(stmt) == SQLITE_DONE) {
        id = sqlite3_last_insert_rowid(db_);
    }
    sqlite3_finalize(stmt);
    return id;
}

bool Storage::remove_vocab_by_word(const std::string& word) {
    std::lock_guard<std::mutex> lk(mu_);
    if (!db_) return false;
    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(db_, "DELETE FROM vocabulary WHERE word=?;", -1, &stmt, nullptr) != SQLITE_OK) return false;
    sqlite3_bind_text(stmt, 1, word.c_str(), -1, SQLITE_TRANSIENT);
    bool ok = (sqlite3_step(stmt) == SQLITE_DONE);
    sqlite3_finalize(stmt);
    return ok;
}

bool Storage::remove_vocab_by_id(int64_t id) {
    std::lock_guard<std::mutex> lk(mu_);
    if (!db_) return false;
    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(db_, "DELETE FROM vocabulary WHERE id=?;", -1, &stmt, nullptr) != SQLITE_OK) return false;
    sqlite3_bind_int64(stmt, 1, id);
    bool ok = (sqlite3_step(stmt) == SQLITE_DONE);
    sqlite3_finalize(stmt);
    return ok;
}

std::vector<VocabItem> Storage::list_vocab(const std::string& filter, int limit) {
    std::lock_guard<std::mutex> lk(mu_);
    std::vector<VocabItem> out;
    if (!db_) return out;

    sqlite3_stmt* stmt = nullptr;
    std::string sql = filter.empty()
        ? "SELECT id, word, phonetic, translation, source_dict, note, created_at FROM vocabulary ORDER BY created_at DESC LIMIT ?;"
        : "SELECT id, word, phonetic, translation, source_dict, note, created_at FROM vocabulary WHERE word LIKE ? OR translation LIKE ? ORDER BY created_at DESC LIMIT ?;";

    if (sqlite3_prepare_v2(db_, sql.c_str(), -1, &stmt, nullptr) == SQLITE_OK) {
        if (filter.empty()) {
            sqlite3_bind_int(stmt, 1, limit);
        } else {
            std::string pat = "%" + filter + "%";
            sqlite3_bind_text(stmt, 1, pat.c_str(), -1, SQLITE_TRANSIENT);
            sqlite3_bind_text(stmt, 2, pat.c_str(), -1, SQLITE_TRANSIENT);
            sqlite3_bind_int(stmt, 3, limit);
        }
        while (sqlite3_step(stmt) == SQLITE_ROW) {
            VocabItem v;
            v.id = sqlite3_column_int64(stmt, 0);
            auto col = [&](int idx) -> std::string {
                const char* t = reinterpret_cast<const char*>(sqlite3_column_text(stmt, idx));
                return t ? t : "";
            };
            v.word = col(1);
            v.phonetic = col(2);
            v.translation = col(3);
            v.source_dict = col(4);
            v.note = col(5);
            v.created_at = sqlite3_column_int64(stmt, 6);
            out.push_back(std::move(v));
        }
        sqlite3_finalize(stmt);
    }
    return out;
}

static std::string csv_escape(const std::string& s) {
    std::string r = "\"";
    for (char c : s) {
        if (c == '"') r += "\"\"";
        else if (c == '\r') continue;
        else if (c == '\n') r += " ";
        else r += c;
    }
    r += "\"";
    return r;
}

std::string Storage::export_vocab_csv() {
    auto items = list_vocab("", 10000);
    std::ostringstream oss;
    oss << "\xEF\xBB\xBF" << "Word,Phonetic,Translation,Source\n";
    for (const auto& v : items) {
        oss << csv_escape(v.word) << ","
            << csv_escape(v.phonetic) << ","
            << csv_escape(v.translation) << ","
            << csv_escape(v.source_dict) << "\n";
    }
    return oss.str();
}

std::string Storage::export_vocab_anki_tsv() {
    auto items = list_vocab("", 10000);
    std::ostringstream oss;
    for (const auto& v : items) {
        std::string trans = v.translation;
        std::replace(trans.begin(), trans.end(), '\n', ' ');
        std::replace(trans.begin(), trans.end(), '\t', ' ');
        oss << v.word << "\t"
            << (v.phonetic.empty() ? "" : "[" + v.phonetic + "] ") << trans << "\n";
    }
    return oss.str();
}

int64_t Storage::add_history(const HistoryItem& item) {
    if (!utf::is_meaningful_query(item.query)) return 0;
    std::lock_guard<std::mutex> lk(mu_);
    if (!db_) return 0;
    const char* sql = "INSERT INTO history(query, summary, source_dict, is_word, created_at) VALUES(?, ?, ?, ?, ?);";
    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(db_, sql, -1, &stmt, nullptr) != SQLITE_OK) return 0;
    sqlite3_bind_text(stmt, 1, item.query.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 2, item.summary.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 3, item.source_dict.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_int(stmt, 4, item.is_word ? 1 : 0);
    sqlite3_bind_int64(stmt, 5, item.created_at > 0 ? item.created_at : utf::now_unix());
    int64_t id = 0;
    if (sqlite3_step(stmt) == SQLITE_DONE) {
        id = sqlite3_last_insert_rowid(db_);
    }
    sqlite3_finalize(stmt);
    return id;
}

bool Storage::remove_history(int64_t id) {
    std::lock_guard<std::mutex> lk(mu_);
    if (!db_) return false;
    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(db_, "DELETE FROM history WHERE id=?;", -1, &stmt, nullptr) != SQLITE_OK) return false;
    sqlite3_bind_int64(stmt, 1, id);
    bool ok = (sqlite3_step(stmt) == SQLITE_DONE);
    sqlite3_finalize(stmt);
    return ok;
}

bool Storage::clear_history() {
    std::lock_guard<std::mutex> lk(mu_);
    if (!db_) return false;
    return exec_sql("DELETE FROM history;");
}

std::vector<HistoryItem> Storage::list_history(const std::string& filter, int limit, int offset) {
    std::lock_guard<std::mutex> lk(mu_);
    std::vector<HistoryItem> out;
    if (!db_) return out;

    sqlite3_stmt* stmt = nullptr;
    std::string sql = filter.empty()
        ? "SELECT id, query, summary, source_dict, is_word, created_at FROM history ORDER BY created_at DESC, id DESC LIMIT ? OFFSET ?;"
        : "SELECT id, query, summary, source_dict, is_word, created_at FROM history WHERE query LIKE ? OR summary LIKE ? ORDER BY created_at DESC, id DESC LIMIT ? OFFSET ?;";

    if (sqlite3_prepare_v2(db_, sql.c_str(), -1, &stmt, nullptr) == SQLITE_OK) {
        if (filter.empty()) {
            sqlite3_bind_int(stmt, 1, limit);
            sqlite3_bind_int(stmt, 2, offset);
        } else {
            std::string pat = "%" + filter + "%";
            sqlite3_bind_text(stmt, 1, pat.c_str(), -1, SQLITE_TRANSIENT);
            sqlite3_bind_text(stmt, 2, pat.c_str(), -1, SQLITE_TRANSIENT);
            sqlite3_bind_int(stmt, 3, limit);
            sqlite3_bind_int(stmt, 4, offset);
        }
        while (sqlite3_step(stmt) == SQLITE_ROW) {
            HistoryItem h;
            h.id = sqlite3_column_int64(stmt, 0);
            auto col = [&](int idx) -> std::string {
                const char* t = reinterpret_cast<const char*>(sqlite3_column_text(stmt, idx));
                return t ? t : "";
            };
            h.query = col(1);
            h.summary = col(2);
            h.source_dict = col(3);
            h.is_word = sqlite3_column_int(stmt, 4) != 0;
            h.created_at = sqlite3_column_int64(stmt, 5);
            out.push_back(std::move(h));
        }
        sqlite3_finalize(stmt);
    }
    return out;
}

int Storage::count_history(const std::string& filter) {
    std::lock_guard<std::mutex> lk(mu_);
    if (!db_) return 0;
    sqlite3_stmt* stmt = nullptr;
    std::string sql = filter.empty()
        ? "SELECT COUNT(*) FROM history;"
        : "SELECT COUNT(*) FROM history WHERE query LIKE ? OR summary LIKE ?;";
    int total = 0;
    if (sqlite3_prepare_v2(db_, sql.c_str(), -1, &stmt, nullptr) == SQLITE_OK) {
        if (!filter.empty()) {
            std::string pat = "%" + filter + "%";
            sqlite3_bind_text(stmt, 1, pat.c_str(), -1, SQLITE_TRANSIENT);
            sqlite3_bind_text(stmt, 2, pat.c_str(), -1, SQLITE_TRANSIENT);
        }
        if (sqlite3_step(stmt) == SQLITE_ROW) total = sqlite3_column_int(stmt, 0);
        sqlite3_finalize(stmt);
    }
    return total;
}
