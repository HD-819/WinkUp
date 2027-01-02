#pragma once
#include <cstdint>
#include <string>
#include <vector>

struct ScreenPoint {
    int x = 0;
    int y = 0;
};

struct AppConfig {
    // Trigger settings (Mode C: default hold + optional middle/hotkey)
    bool trigger_hold = true;
    int hold_duration_ms = 250;
    bool trigger_middle_click = false;
    bool trigger_ctrl_click = true;
    std::string ctrl_click_mode = "word"; // "word" or "sentence"
    bool trigger_hotkey = true;
    std::string hotkey_mode = "alt"; // "alt", "shift", "ctrl_d"

    // Appearance
    std::string theme = "auto";      // "auto", "light", "dark"
    bool acrylic_enabled = true;
    bool incognito_mode = false;     // Global no-history toggle
    int font_size = 14;              // Popup reading font size (px), 11-20
    bool animations_enabled = true;  // Popup & UI transitions
    std::string preferred_source = "auto"; // "auto", "online", or dictionary id
    bool silent_on_close = true;     // Keep running in tray after console closes
    bool onboarding_done = false;    // First-run region/provider wizard completed
    std::string region = "cn";       // "cn", "us", "eu", "other"
    std::string ui_lang = "zh";      // "zh", "en"
    std::string tts_source = "auto"; // "auto", "youdao_us", "youdao_uk", "baidu", "google", "system"

    // Privacy & Input behavior
    bool privacy_mode = false;       // Incognito + ask user before sending unmatched query online
    bool telemetry_consent_asked = false; // Whether first-run anonymous telemetry consent was answered
    bool telemetry_enabled = false;       // Strictly opt-in anonymous device & online-duration telemetry
    std::string device_id;                // Local one-way hashed anonymous device ID
    bool enter_to_translate = true;  // true: Enter=translate & Ctrl+Enter=newline; false: reverse
    bool geek_mode = false;          // Minimalist low-overhead mode (no glass/anim/online examples)

    // Screenshot OCR triggers & provider (Linux defaults to local Tesseract)
    bool ocr_hotkey_enabled = true;
    std::string ocr_hotkey = "alt_s";     // "alt_s", "ctrl_shift_s", "f2"
    bool ocr_chord_enabled = true;        // Left + Right mouse button simultaneously
    std::string ocr_provider = "tesseract"; // "tesseract", "rapidocr", "ocrspace", "vision_ai"
    std::string ocr_api_key;              // Optional custom OCR key (fallback to free/AI key)

    // Personalization JSON (colors, fonts, layout, size, opacity, visible sections)
    std::string popup_style_json;

    // Online translation fallback & custom API
    bool online_fallback = true;
    std::string online_engine = "google"; // "google", "bing", "mymemory", "youdao_free", "deepseek", "qwen", "zhipu", "siliconflow", "openai", "deepl"
    std::string target_lang = "zh-CN";
    std::string api_endpoint = "https://api.openai.com/v1/chat/completions";
    std::string api_key;
    std::string api_model = "gpt-4o-mini";

    // App blacklist (process names, e.g. "gimp", "blender", "steam")
    std::vector<std::string> blacklist;
};

struct DictCatalogItem {
    std::string id;
    std::string name;
    std::string description;
    std::string lang_pair;     // e.g. "EN -> ZH", "EN -> EN"
    std::string format;        // "ecdict_csv", "ecdict_sqlite_zip", "webster_json", "builtin_cs", "cedict_gz", "kengdic_tsv", "freedict_tei_xz"
    std::string download_url;
    std::string size_label;    // e.g. "0.1 MB", "63 MB"
    int entry_count = 0;
    bool installed = false;
    bool enabled = true;
    int priority = 100;
    bool downloading = false;
    int download_progress = 0; // 0..100
    std::string status_text;
};

struct ExampleSentence {
    std::string en;
    std::string zh;
};

struct DictEntryResult {
    std::string dict_id;
    std::string dict_name;
    std::string word;
    std::string phonetic;
    std::string translation;
    std::string definition;
    std::string pos;
    std::string tag;           // e.g. "cet4 cet6 ky ielts"
    std::string exchange;      // word forms
    std::vector<ExampleSentence> examples;
    bool is_online = false;
};

struct LookupResponse {
    std::string query;
    bool is_word = true;
    std::vector<DictEntryResult> entries;
    int64_t history_id = 0;    // 0 if incognito or not saved
    bool in_vocab = false;
    std::string vocab_note;    // existing note if word is already in vocabulary
    int64_t vocab_folder_id = 0;
    bool incognito = false;
    bool pending_online = false;
    std::string error;
};

struct VocabFolder {
    int64_t id = 0;
    std::string name;
    int sort_order = 0;
    int64_t created_at = 0;
};

struct VocabItem {
    int64_t id = 0;
    std::string word;
    std::string phonetic;
    std::string translation;
    std::string source_dict;
    std::string note;
    int64_t folder_id = 0;     // 0 = uncategorized
    int64_t created_at = 0;
};

struct HistoryItem {
    int64_t id = 0;
    std::string query;
    std::string summary;
    std::string source_dict;
    bool is_word = true;
    int64_t created_at = 0;
};
