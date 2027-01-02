#pragma once
#include "storage.h"
#include "types.h"
#include <cstdint>
#include <functional>
#include <list>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

struct sqlite3;
struct sqlite3_stmt;

class DictManager {
public:
    using ProgressCallback = std::function<void(const std::string& dict_id, int progress, const std::string& status, bool done, bool ok)>;

    explicit DictManager(Storage& storage);
    ~DictManager();

    // Returns merged catalog (11 built-in + custom imported) with install/download state
    std::vector<DictCatalogItem> get_catalog();

    // Start async download & indexing of a catalog dictionary
    bool start_download(const std::string& dict_id, ProgressCallback cb);

    // Synchronous install for the built-in CS glossary (also used by automated tests)
    bool install_builtin_cs_sync(std::string& err_out);

    // Import a local .csv / .json / .sqlite / .db dictionary file
    bool import_local_file(const std::string& file_path, const std::string& display_name, std::string& err_out);

    // Uninstall a dictionary (removes DB file & metadata)
    bool uninstall_dict(const std::string& dict_id);

    // Toggle enabled / update priority
    bool set_enabled(const std::string& dict_id, bool enabled);
    bool set_priority(const std::string& dict_id, int priority);

    // Main lookup: local enabled dicts + optional deferred/sync online fallback
    LookupResponse lookup(const std::string& raw_query, const AppConfig& cfg, bool record_history = true,
                          bool* out_pending_online = nullptr);
    LookupResponse complete_online_lookup(const LookupResponse& partial, const AppConfig& cfg,
                                          bool record_history = true);

    void clear_cache();
    void close_open_dbs();
    void trim_memory(bool close_all_handles = false);
    void warm_up(const AppConfig& cfg);

private:
    struct OpenDbEntry {
        sqlite3* db = nullptr;
        sqlite3_stmt* stmt = nullptr;
        uint64_t last_used_ms = 0;
    };

    void init_builtin_catalog();
    std::vector<DictEntryResult> query_local_dicts(const std::string& word);
    bool query_single_sqlite(const Storage::InstalledDictMeta& meta, const std::string& word, DictEntryResult& out);
    std::vector<ExampleSentence> fetch_bilingual_examples(const std::string& word);
    DictEntryResult query_online(const std::string& text, const AppConfig& cfg);
    static std::string make_cache_key(const std::string& query, const AppConfig& cfg);
    void cache_put(const std::string& key, const std::vector<DictEntryResult>& entries);

    // Converters -> WinkUp SQLite format
    bool build_from_ecdict_csv(const std::string& csv_path, const std::string& out_db, int& count_out);
    bool build_from_webster_json(const std::string& json_path, const std::string& out_db, int& count_out);
    bool build_from_cedict_gz(const std::string& gz_path, const std::string& out_db, int& count_out);
    bool build_from_kengdic_tsv(const std::string& tsv_path, const std::string& out_db, int& count_out);
    bool build_from_freedict_tei_xz(const std::string& xz_path, const std::string& out_db, int& count_out);
    bool build_builtin_cs_dict(const std::string& out_db, int& count_out);

    // libcurl HTTP helpers
    bool http_download_file(const std::string& url, const std::string& dest_path,
                            std::function<void(int)> on_progress, std::string& err_out);
    bool http_request(const std::string& method, const std::string& url,
                      const std::string& body, const std::vector<std::string>& headers,
                      std::string& resp_out, long timeout_ms = 4000);

    Storage& storage_;
    std::mutex mu_;
    std::mutex db_mu_;
    std::mutex curl_mu_;
    std::unordered_map<std::string, OpenDbEntry> open_dbs_;
    void* curl_handle_ = nullptr; // persistent CURL* handle for HTTP/2 + TLS connection reuse
    std::vector<DictCatalogItem> catalog_;

    // Lightweight LRU cache (max 64 entries)
    struct CacheNode {
        std::string key;
        std::vector<DictEntryResult> entries;
    };
    std::list<CacheNode> lru_list_;
    std::unordered_map<std::string, std::list<CacheNode>::iterator> lru_map_;
    static constexpr size_t MAX_CACHE = 64;
};
