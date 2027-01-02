#pragma once
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <string>
#include <algorithm>
#include <cctype>
#include <cstdint>
#include <chrono>
#include <filesystem>
#include <sstream>
#include <iomanip>

namespace utf {

inline std::wstring to_wide(const std::string& s) {
    if (s.empty()) return {};
    int len = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    if (len <= 0) return {};
    std::wstring out(static_cast<size_t>(len), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), out.data(), len);
    return out;
}

inline std::string to_utf8(const std::wstring& w) {
    if (w.empty()) return {};
    int len = WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
    if (len <= 0) return {};
    std::string out(static_cast<size_t>(len), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), out.data(), len, nullptr, nullptr);
    return out;
}

inline std::string trim(const std::string& s) {
    size_t start = 0;
    while (start < s.size() && std::isspace(static_cast<unsigned char>(s[start]))) ++start;
    size_t end = s.size();
    while (end > start && std::isspace(static_cast<unsigned char>(s[end - 1]))) --end;
    return s.substr(start, end - start);
}

// Truncates a UTF-8 string to at most max_bytes strictly on codepoint boundaries
// (never slicing a multi-byte UTF-8 sequence).
inline std::string truncate_utf8(const std::string& s, size_t max_bytes) {
    if (s.size() <= max_bytes) return s;
    if (max_bytes == 0) return {};
    size_t len = max_bytes;
    // Back up past any continuation bytes at the cut position (10xxxxxx)
    while (len > 0 && (static_cast<unsigned char>(s[len]) & 0xC0) == 0x80) {
        --len;
    }
    // Verify the final codepoint ending at len is complete
    if (len > 0) {
        size_t pos = len;
        while (pos > 0 && (static_cast<unsigned char>(s[pos - 1]) & 0xC0) == 0x80) {
            --pos;
        }
        if (pos > 0) {
            unsigned char lead = static_cast<unsigned char>(s[pos - 1]);
            size_t expected = 0;
            if ((lead & 0x80) == 0x00) expected = 1;
            else if ((lead & 0xE0) == 0xC0) expected = 2;
            else if ((lead & 0xF0) == 0xE0) expected = 3;
            else if ((lead & 0xF8) == 0xF0) expected = 4;
            if (expected == 0 || (pos - 1 + expected) > len) {
                len = pos - 1;
            }
        }
    }
    return s.substr(0, len);
}

// Trims leading and trailing ASCII whitespace/punctuation as well as common
// Unicode/CJK smart quotes, brackets, and punctuation.
inline std::string strip_surrounding_punct(const std::string& s) {
    if (s.empty()) return {};
    std::wstring w = to_wide(s);
    if (w.empty()) return {};

    auto is_trim_char = [](wchar_t ch) -> bool {
        if (ch < 0x80) {
            unsigned char c = static_cast<unsigned char>(ch);
            return std::isspace(c) != 0 || std::ispunct(c) != 0;
        }
        switch (ch) {
            // Unicode spaces & zero-width invisibles
            case 0x00A0: // NBSP
            case 0x200B: // ZWSP
            case 0x200C: // ZWNJ
            case 0x200D: // ZWJ
            case 0x3000: // Ideographic space
            case 0xFEFF: // BOM
            // Smart quotes, guillemets, dashes, middle dots, ellipsis
            case 0x00AB: // «
            case 0x00B7: // ·
            case 0x00BB: // »
            case 0x2013: // –
            case 0x2014: // —
            case 0x2018: // ‘
            case 0x2019: // ’
            case 0x201C: // “
            case 0x201D: // ”
            case 0x2022: // •
            case 0x2026: // …
            case 0x2027: // ‧
            case 0x2039: // ‹
            case 0x203A: // ›
            // CJK brackets & punctuation
            case 0x3001: // 、
            case 0x3002: // 。
            case 0x3008: // 〈
            case 0x3009: // 〉
            case 0x300A: // 《
            case 0x300B: // 》
            case 0x300C: // 「
            case 0x300D: // 」
            case 0x300E: // 『
            case 0x300F: // 』
            case 0x3010: // 【
            case 0x3011: // 】
            case 0x3014: // 〔
            case 0x3015: // 〕
            case 0x30FB: // ・
            // Fullwidth punctuation & brackets
            case 0xFF01: // ！
            case 0xFF08: // （
            case 0xFF09: // ）
            case 0xFF0C: // ，
            case 0xFF0E: // ．
            case 0xFF1A: // ：
            case 0xFF1B: // ；
            case 0xFF1F: // ？
            case 0xFF3B: // ［
            case 0xFF3D: // ］
            case 0xFF5B: // ｛
            case 0xFF5D: // ｝
                return true;
            default:
                return false;
        }
    };

    size_t start = 0;
    while (start < w.size() && is_trim_char(w[start])) ++start;
    size_t end = w.size();
    while (end > start && is_trim_char(w[end - 1])) --end;
    if (start >= end) return {};
    return to_utf8(w.substr(start, end - start));
}

namespace detail {

// Returns true if the UTF-8 character starting at `pos` is in the CJK range
// (UTF-8 lead bytes 0xE3..0xE9 cover U+3000..U+9FFF: CJK punctuation, Hiragana,
// Katakana, CJK Ext-A, and CJK Unified Ideographs; also matches fullwidth CJK punct).
// European accented Latin (0xC2..0xDF) and smart quotes (0xE2) return false.
inline bool is_utf8_cjk_at(const std::string& str, size_t pos) {
    if (pos >= str.size()) return false;
    unsigned char lead = static_cast<unsigned char>(str[pos]);
    if (lead >= 0xE3 && lead <= 0xE9) return true;
    if (lead == 0xEF && pos + 2 < str.size()) {
        unsigned char b1 = static_cast<unsigned char>(str[pos + 1]);
        if (b1 == 0xBC || b1 == 0xBD) return true;
    }
    return false;
}

inline bool ends_with_utf8_cjk(const std::string& str) {
    if (str.empty()) return false;
    size_t pos = str.size() - 1;
    while (pos > 0 && (static_cast<unsigned char>(str[pos]) & 0xC0) == 0x80) {
        --pos;
    }
    return is_utf8_cjk_at(str, pos);
}

} // namespace detail

// Reconstructs fluent sentences from PDF/EPUB hard line wraps:
// - Joins hyphenated word breaks across lines: "person-\nality" -> "personality"
// - Keeps genuine blank-line paragraph breaks ("\n\n")
// - Unwraps single soft line breaks into a space (or empty string between CJK chars)
inline std::string normalize_pdf_text(const std::string& raw) {
    // 0. Strip PDF OCR invisible artifacts (ZWSP U+200B, ZWNJ U+200C, ZWJ U+200D, BOM U+FEFF, soft hyphen U+00AD)
    //    and normalize NBSP (U+00A0) / Ideographic space (U+3000) to ASCII space.
    std::string cleaned;
    cleaned.reserve(raw.size());
    for (size_t i = 0; i < raw.size(); ) {
        unsigned char c = static_cast<unsigned char>(raw[i]);
        // UTF-8 2-byte sequences: C2 A0 (NBSP), C2 AD (soft hyphen)
        if (c == 0xC2 && i + 1 < raw.size()) {
            unsigned char c2 = static_cast<unsigned char>(raw[i + 1]);
            if (c2 == 0xA0) { cleaned.push_back(' '); i += 2; continue; }
            if (c2 == 0xAD) { i += 2; continue; }
        }
        // UTF-8 3-byte sequences: E2 80 8B..8D (zero-width), EF BB BF (BOM), E3 80 80 (fullwidth space)
        if (i + 2 < raw.size()) {
            unsigned char c2 = static_cast<unsigned char>(raw[i + 1]);
            unsigned char c3 = static_cast<unsigned char>(raw[i + 2]);
            if (c == 0xE2 && c2 == 0x80 && (c3 == 0x8B || c3 == 0x8C || c3 == 0x8D)) { i += 3; continue; }
            if (c == 0xEF && c2 == 0xBB && c3 == 0xBF) { i += 3; continue; }
            if (c == 0xE3 && c2 == 0x80 && c3 == 0x80) { cleaned.push_back(' '); i += 3; continue; }
        }
        cleaned.push_back(raw[i++]);
    }

    // 1. Normalize CRLF / CR -> LF
    std::string s;
    s.reserve(cleaned.size());
    for (size_t i = 0; i < cleaned.size(); ++i) {
        if (cleaned[i] == '\r') {
            if (i + 1 < cleaned.size() && cleaned[i + 1] == '\n') ++i;
            s.push_back('\n');
        } else {
            s.push_back(cleaned[i]);
        }
    }

    // 2. Process line breaks intelligently
    std::string out;
    out.reserve(s.size());
    size_t i = 0;
    while (i < s.size()) {
        if (s[i] == '\n') {
            // Count consecutive newlines (ignoring spaces/tabs between them)
            size_t j = i;
            int nl_count = 0;
            while (j < s.size() && (s[j] == '\n' || s[j] == ' ' || s[j] == '\t')) {
                if (s[j] == '\n') ++nl_count;
                ++j;
            }
            if (nl_count >= 2) {
                // Real paragraph break
                while (!out.empty() && (out.back() == ' ' || out.back() == '\t')) out.pop_back();
                out += "\n\n";
                i = j;
                continue;
            }
            // Single newline: check for hyphenated English word split ("person-\nality")
            // Strip trailing spaces before checking hyphen
            size_t trim_end = out.size();
            while (trim_end > 0 && (out[trim_end - 1] == ' ' || out[trim_end - 1] == '\t')) --trim_end;
            bool is_hyphen_break = (trim_end >= 2 &&
                                    out[trim_end - 1] == '-' &&
                                    std::isalpha(static_cast<unsigned char>(out[trim_end - 2])) &&
                                    j < s.size() &&
                                    std::isalpha(static_cast<unsigned char>(s[j])));
            if (is_hyphen_break) {
                out.resize(trim_end - 1); // drop the soft hyphen & join word directly
            } else {
                // Unwrap soft line break into a single space (unless CJK-to-CJK)
                out.resize(trim_end);
                bool prev_cjk = detail::ends_with_utf8_cjk(out);
                bool next_cjk = detail::is_utf8_cjk_at(s, j);
                if (!out.empty() && j < s.size() && !(prev_cjk && next_cjk)) {
                    out.push_back(' ');
                }
            }
            i = j;
        } else {
            out.push_back(s[i++]);
        }
    }
    return trim(out);
}

inline std::string to_lower(std::string s) {
    std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) {
        return static_cast<char>(std::tolower(c));
    });
    return s;
}

inline bool is_single_word(const std::string& raw) {
    std::string s = trim(raw);
    if (s.empty() || s.size() > 45) return false;
    bool has_non_ascii = false;
    size_t non_ascii_lead = 0;
    for (unsigned char c : s) {
        if (std::isspace(c)) return false;
        if (c < 0x80) {
            if (!(std::isalpha(c) || c == '-' || c == '\'')) return false;
        } else {
            has_non_ascii = true;
            if ((c & 0xC0) != 0x80) ++non_ascii_lead; // count UTF-8 codepoints
        }
    }
    if (has_non_ascii) {
        // Reject common CJK sentence punctuation so sentences stay in sentence mode
        static const char* const kCjkPunct[] = {"，", "。", "！", "？", "；", "：", "、", "（", "）", "《", "》", "“", "”"};
        for (const char* p : kCjkPunct) {
            if (s.find(p) != std::string::npos) return false;
        }
        // Short CJK/Japanese/Korean/European word (<= 8 non-ASCII chars)
        return non_ascii_lead <= 8;
    }
    return true;
}

// Filters out meaningless punctuation-only / whitespace / pure-symbol queries from history
inline bool is_meaningful_query(const std::string& raw) {
    std::wstring w = to_wide(trim(raw));
    if (w.empty()) return false;
    int letters_or_cjk = 0;
    int cjk_count = 0;
    for (wchar_t ch : w) {
        // CJK Unified Ideographs, Hiragana, Katakana, Hangul
        if ((ch >= 0x4E00 && ch <= 0x9FFF) ||
            (ch >= 0x3400 && ch <= 0x4DBF) ||
            (ch >= 0x3040 && ch <= 0x30FF) ||
            (ch >= 0xAC00 && ch <= 0xD7AF)) {
            ++letters_or_cjk;
            ++cjk_count;
            continue;
        }
        // Basic Latin / Extended Latin / Cyrillic / Greek letters
        if ((ch >= L'A' && ch <= L'Z') || (ch >= L'a' && ch <= L'z') ||
            (ch >= 0x00C0 && ch <= 0x024F) || (ch >= 0x0370 && ch <= 0x04FF)) {
            ++letters_or_cjk;
        }
    }
    if (cjk_count >= 1) return true;
    // Require at least 2 real letters for Latin/non-CJK queries so stray "a", ".", "---", "123" are skipped
    return letters_or_cjk >= 2;
}

inline std::string url_encode(const std::string& value) {
    std::ostringstream escaped;
    escaped.fill('0');
    escaped << std::hex << std::uppercase;
    for (unsigned char c : value) {
        if (std::isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~') {
            escaped << static_cast<char>(c);
        } else {
            escaped << '%' << std::setw(2) << static_cast<int>(c);
        }
    }
    return escaped.str();
}

inline int64_t now_unix() {
    return std::chrono::duration_cast<std::chrono::seconds>(
        std::chrono::system_clock::now().time_since_epoch()
    ).count();
}

inline std::filesystem::path exe_dir() {
    wchar_t buf[MAX_PATH] = {};
    GetModuleFileNameW(nullptr, buf, MAX_PATH);
    return std::filesystem::path(buf).parent_path();
}

inline std::filesystem::path data_dir() {
    wchar_t* appdata = nullptr;
    size_t len = 0;
    std::filesystem::path base;
    if (_wdupenv_s(&appdata, &len, L"LOCALAPPDATA") == 0 && appdata) {
        std::filesystem::path local_dir(appdata);
        free(appdata);
        base = local_dir / L"WinkUp";
        std::filesystem::path legacy = local_dir / L"ForceLook";
        std::error_code ec;
        // One-time migration from the legacy ForceLook data directory
        if (!std::filesystem::exists(base, ec) && std::filesystem::exists(legacy, ec)) {
            std::filesystem::rename(legacy, base, ec);
            if (ec) {
                // Rename failed (e.g. legacy files are locked): copy the essential data
                ec.clear();
                std::filesystem::create_directories(base, ec);
                for (const wchar_t* name : {L"userdata.sqlite", L"userdata.sqlite-wal", L"userdata.sqlite-shm"}) {
                    std::filesystem::path src = legacy / name;
                    if (std::filesystem::exists(src, ec)) {
                        std::filesystem::copy_file(src, base / name, std::filesystem::copy_options::overwrite_existing, ec);
                    }
                }
                std::filesystem::path old_dicts = legacy / L"dicts";
                if (std::filesystem::exists(old_dicts, ec)) {
                    std::filesystem::create_directories(base / L"dicts", ec);
                    std::filesystem::copy(old_dicts, base / L"dicts",
                                          std::filesystem::copy_options::recursive |
                                          std::filesystem::copy_options::overwrite_existing, ec);
                }
            }
        }
    } else {
        base = exe_dir() / L"data";
    }
    std::filesystem::create_directories(base);
    std::filesystem::create_directories(base / L"dicts");
    return base;
}

} // namespace utf
