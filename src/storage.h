#pragma once
#include "types.h"
#include <mutex>
#include <optional>
#include <string>
#include <vector>

struct sqlite3;

class Storage {
public:
    Storage() = default;
    ~Storage();

    Storage(const Storage&) = delete;
    Storage& operator=(const Storage&) = delete;

    bool init(const std::string& db_path);
    void close();
    void trim_memory();

    // Config
    AppConfig load_config();
    bool save_config(const AppConfig& cfg);

    // Dictionary state (installed/enabled/priority/entry_count)
    struct InstalledDictMeta {
        std::string id;
        std::string name;
        std::string lang_pair;
        std::string file_path;
        int entry_count = 0;
        bool enabled = true;
        int priority = 100;
    };
    std::vector<InstalledDictMeta> list_installed_dicts();
    bool upsert_installed_dict(const InstalledDictMeta& meta);
    bool set_dict_enabled(const std::string& id, bool enabled);
    bool set_dict_priority(const std::string& id, int priority);
    bool remove_installed_dict(const std::string& id);

    // Vocabulary book & custom folders
    bool is_in_vocab(const std::string& word);
    bool get_vocab_by_word(const std::string& word, VocabItem& out);
    int64_t add_vocab(const VocabItem& item);
    bool update_vocab_note_by_id(int64_t id, const std::string& note);
    bool move_vocab_to_folder(int64_t id, int64_t folder_id);
    bool remove_vocab_by_word(const std::string& word);
    bool remove_vocab_by_id(int64_t id);
    std::vector<VocabItem> list_vocab(const std::string& filter = "", int limit = 500);
    std::string export_vocab_csv();
    std::string export_vocab_anki_tsv();

    std::vector<VocabFolder> list_vocab_folders();
    int64_t create_vocab_folder(const std::string& name);
    bool rename_vocab_folder(int64_t id, const std::string& new_name);
    bool delete_vocab_folder(int64_t id);
    bool move_vocab_folder(int64_t id, int direction); // -1 = up, +1 = down

    // History (paginated + full search)
    int64_t add_history(const HistoryItem& item);
    bool remove_history(int64_t id);
    bool clear_history();
    std::vector<HistoryItem> list_history(const std::string& filter = "", int limit = 20, int offset = 0);
    int count_history(const std::string& filter = "");

private:
    bool exec_sql(const char* sql);
    sqlite3* db_ = nullptr;
    std::mutex mu_;
};
