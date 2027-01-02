#include "dict_manager.h"
#include "storage.h"
#include "utf_util.h"
#include <cassert>
#include <filesystem>
#include <iostream>
#include <string>

namespace fs = std::filesystem;

static int g_failed = 0;

#define EXPECT_TRUE(cond, msg) do { \
    if (!(cond)) { \
        std::cerr << "[FAIL] " << msg << " (line " << __LINE__ << ")\n"; \
        ++g_failed; \
    } \
} while (0)

#define EXPECT_EQ(a, b, msg) do { \
    auto _va = (a); auto _vb = (b); \
    if (!(_va == _vb)) { \
        std::cerr << "[FAIL] " << msg << " (line " << __LINE__ << "): got [" << _va << "] expected [" << _vb << "]\n"; \
        ++g_failed; \
    } \
} while (0)

static void test_utf_util() {
    // 1. Hyphen join & soft line break unwrap
    EXPECT_EQ(utf::normalize_pdf_text("person-\nality"), std::string("personality"), "hyphen join");
    EXPECT_EQ(utf::normalize_pdf_text("hello\nworld"), std::string("hello world"), "latin soft unwrap");
    EXPECT_EQ(utf::normalize_pdf_text("中文\n换行"), std::string("中文换行"), "cjk soft unwrap");
    // European accented chars must NOT be treated as CJK
    EXPECT_EQ(utf::normalize_pdf_text("café\nüber"), std::string("café über"), "european accents unwrap");
    // ZWSP / BOM / NBSP cleanup
    EXPECT_EQ(utf::normalize_pdf_text("\xEF\xBB\xBFhello\xE2\x80\x8B\xC2\xA0world"), std::string("hello world"), "invisible chars");

    // 2. UTF-8 safe truncation (each CJK char is 3 bytes)
    std::string zh = "你好世界测试"; // 18 bytes
    std::string t7 = utf::truncate_utf8(zh, 7);
    EXPECT_EQ(t7, std::string("你好"), "truncate_utf8 boundary");
    EXPECT_TRUE(t7.size() <= 7 && t7.size() % 3 == 0, "truncate_utf8 valid byte len");

    // 3. Surrounding punctuation stripping (ASCII + CJK)
    EXPECT_EQ(utf::strip_surrounding_punct("“hello,”"), std::string("hello"), "strip smart quotes");
    EXPECT_EQ(utf::strip_surrounding_punct("「异步」。"), std::string("异步"), "strip cjk brackets");

    // 4. Word & meaningful query checks
    EXPECT_TRUE(utf::is_single_word("veteran"), "single english word");
    EXPECT_TRUE(utf::is_single_word("异步"), "single cjk word");
    EXPECT_TRUE(!utf::is_single_word("hello world"), "two words not single");
    EXPECT_TRUE(!utf::is_meaningful_query("...---123"), "punctuation not meaningful");
    EXPECT_TRUE(utf::is_meaningful_query("hello"), "english meaningful");
    EXPECT_TRUE(utf::is_meaningful_query("词"), "cjk meaningful");
}

static void test_storage_and_dict() {
    fs::path tmp_dir = fs::temp_directory_path() / ("winkup_test_" + std::to_string(utf::now_unix()));
    std::error_code ec;
    fs::create_directories(tmp_dir, ec);
    fs::path db_path = tmp_dir / "test_userdata.sqlite";

    Storage st;
    EXPECT_TRUE(st.init(db_path.string()), "storage init");

    AppConfig cfg = st.load_config();
    cfg.hold_duration_ms = 220;
    cfg.geek_mode = true;
    cfg.ocr_provider = "tesseract";
    cfg.blacklist = {"gimp", "blender"};
    EXPECT_TRUE(st.save_config(cfg), "save config");

    AppConfig cfg2 = st.load_config();
    EXPECT_EQ(cfg2.hold_duration_ms, 220, "config hold_duration_ms");
    EXPECT_TRUE(cfg2.geek_mode, "config geek_mode");
    EXPECT_EQ(cfg2.ocr_provider, std::string("tesseract"), "config ocr_provider");
    EXPECT_EQ(cfg2.blacklist.size(), size_t(2), "config blacklist size");

    // Vocab & folders
    int64_t fid = st.create_vocab_folder("Linux术语");
    EXPECT_TRUE(fid > 0, "create folder");
    VocabItem v;
    v.word = "mutex";
    v.phonetic = "ˈmjuːteks";
    v.translation = "n. 互斥锁";
    v.note = "并发原语\r\n测试";
    v.folder_id = fid;
    EXPECT_TRUE(st.add_vocab(v) > 0, "add vocab");
    EXPECT_TRUE(st.is_in_vocab("MUTEX"), "case-insensitive vocab check");
    std::string anki = st.export_vocab_anki_tsv();
    EXPECT_TRUE(anki.find('\r') == std::string::npos, "anki export strips CR");
    std::string csv = st.export_vocab_csv();
    EXPECT_TRUE(csv.find("mutex") != std::string::npos, "csv contains word");

    // History pagination
    HistoryItem h;
    h.query = "async";
    h.summary = "adj. 异步的";
    h.source_dict = "CS";
    EXPECT_TRUE(st.add_history(h) > 0, "add history");
    EXPECT_EQ(st.count_history(""), 1, "history count");

    // DictManager built-in CS glossary & lemma lookup
    DictManager dm(st);
    std::string err;
    EXPECT_TRUE(dm.install_builtin_cs_sync(err), "install builtin cs dict");

    cfg2.online_fallback = false;
    auto resp = dm.lookup("async", cfg2, false, nullptr);
    EXPECT_TRUE(!resp.entries.empty(), "lookup async hit");
    auto resp_lemma = dm.lookup("threads", cfg2, false, nullptr);
    EXPECT_TRUE(!resp_lemma.entries.empty(), "lookup lemma threads -> thread hit");

    dm.trim_memory(true);
    st.trim_memory();
    st.close();
    fs::remove_all(tmp_dir, ec);
}

int main() {
    test_utf_util();
    test_storage_and_dict();
    if (g_failed == 0) {
        std::cout << "[PASS] All WinkUp Linux core tests passed.\n";
        return 0;
    }
    std::cerr << "[FAIL] " << g_failed << " test(s) failed.\n";
    return 1;
}
