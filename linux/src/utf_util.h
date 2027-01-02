#pragma once
#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <iomanip>
#include <limits.h>
#include <sstream>
#include <string>
#include <unistd.h>

namespace utf {

// Decodes one UTF-8 codepoint starting at s[pos], advancing pos.
// Returns U+FFFD on invalid byte sequences.
inline uint32_t next_codepoint(const std::string& s, size_t& pos) {
    if (pos >= s.size()) return 0;
    unsigned char b0 = static_cast<unsigned char>(s[pos]);
    if (b0 < 0x80) {
        ++pos;
        return b0;
    }
    if ((b0 & 0xE0) == 0xC0 && pos + 1 < s.size()) {
        unsigned char b1 = static_cast<unsigned char>(s[pos + 1]);
        if ((b1 & 0xC0) == 0x80) {
            uint32_t cp = ((b0 & 0x1Fu) << 6) | (b1 & 0x3Fu);
            pos += 2;
            return cp >= 0x80 ? cp : 0xFFFDu;
        }
    } else if ((b0 & 0xF0) == 0xE0 && pos + 2 < s.size()) {
        unsigned char b1 = static_cast<unsigned char>(s[pos + 1]);
        unsigned char b2 = static_cast<unsigned char>(s[pos + 2]);
        if ((b1 & 0xC0) == 0x80 && (b2 & 0xC0) == 0x80) {
            uint32_t cp = ((b0 & 0x0Fu) << 12) | ((b1 & 0x3Fu) << 6) | (b2 & 0x3Fu);
            pos += 3;
            return cp >= 0x800 ? cp : 0xFFFDu;
        }
    } else if ((b0 & 0xF8) == 0xF0 && pos + 3 < s.size()) {
        unsigned char b1 = static_cast<unsigned char>(s[pos + 1]);
        unsigned char b2 = static_cast<unsigned char>(s[pos + 2]);
        unsigned char b3 = static_cast<unsigned char>(s[pos + 3]);
        if ((b1 & 0xC0) == 0x80 && (b2 & 0xC0) == 0x80 && (b3 & 0xC0) == 0x80) {
            uint32_t cp = ((b0 & 0x07u) << 18) | ((b1 & 0x3Fu) << 12) | ((b2 & 0x3Fu) << 6) | (b3 & 0x3Fu);
            pos += 4;
            return (cp >= 0x10000 && cp <= 0x10FFFF) ? cp : 0xFFFDu;
        }
    }
    ++pos;
    return 0xFFFDu;
}

inline uint32_t prev_codepoint(const std::string& s, size_t end_pos) {
    if (end_pos == 0 || end_pos > s.size()) return 0;
    size_t p = end_pos - 1;
    int walked = 0;
    while (p > 0 && walked < 3 && (static_cast<unsigned char>(s[p]) & 0xC0) == 0x80) {
        --p;
        ++walked;
    }
    size_t tmp = p;
    return next_codepoint(s, tmp);
}

inline bool is_cjk_codepoint(uint32_t cp) {
    return (cp >= 0x4E00 && cp <= 0x9FFF) ||
           (cp >= 0x3400 && cp <= 0x4DBF) ||
           (cp >= 0x3040 && cp <= 0x30FF) ||
           (cp >= 0xAC00 && cp <= 0xD7AF) ||
           (cp >= 0x20000 && cp <= 0x2A6DF) ||
           (cp >= 0xF900 && cp <= 0xFAFF);
}

inline bool is_surrounding_punct_cp(uint32_t cp) {
    if (cp < 0x80) {
        return std::ispunct(static_cast<unsigned char>(cp)) != 0;
    }
    switch (cp) {
        case 0x00A1: // inverted !
        case 0x00AB: // <<
        case 0x00BB: // >>
        case 0x00BF: // inverted ?
        case 0x2018: case 0x2019: case 0x201C: case 0x201D: // smart quotes
        case 0x2013: case 0x2014: case 0x2026: // dashes, ellipsis
        case 0x3001: case 0x3002: // 、。
        case 0x3008: case 0x3009: case 0x300A: case 0x300B: // 〈〉《》
        case 0x300C: case 0x300D: case 0x300E: case 0x300F: // 「」『』
        case 0x3010: case 0x3011: // 【】
        case 0xFF01: case 0xFF08: case 0xFF09: case 0xFF0C: // ！（），
        case 0xFF0E: case 0xFF1A: case 0xFF1B: case 0xFF1F: // ．：；？
        case 0xFF3B: case 0xFF3D: // ［］
            return true;
        default:
            return false;
    }
}

inline std::string trim(const std::string& s) {
    size_t start = 0;
    while (start < s.size() && std::isspace(static_cast<unsigned char>(s[start]))) ++start;
    size_t end = s.size();
    while (end > start && std::isspace(static_cast<unsigned char>(s[end - 1]))) --end;
    return s.substr(start, end - start);
}

inline std::string to_lower(std::string s) {
    std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) {
        return static_cast<char>(std::tolower(c));
    });
    return s;
}

// Safely truncates a UTF-8 string to at most max_bytes without splitting a multi-byte sequence.
inline std::string truncate_utf8(const std::string& s, size_t max_bytes) {
    if (s.size() <= max_bytes) return s;
    size_t pos = 0;
    size_t last_valid = 0;
    while (pos < s.size()) {
        size_t next = pos;
        next_codepoint(s, next);
        if (next > max_bytes) break;
        last_valid = next;
        pos = next;
    }
    return s.substr(0, last_valid);
}

// Strips leading and trailing ASCII & CJK punctuation/quotes while preserving internal punctuation.
inline std::string strip_surrounding_punct(const std::string& raw) {
    std::string s = trim(raw);
    if (s.empty()) return {};

    // Strip leading punctuation codepoints
    size_t start = 0;
    while (start < s.size()) {
        size_t next = start;
        uint32_t cp = next_codepoint(s, next);
        if (cp < 0x80 && std::isspace(static_cast<unsigned char>(cp))) {
            start = next;
            continue;
        }
        if (is_surrounding_punct_cp(cp)) {
            start = next;
            continue;
        }
        break;
    }
    if (start >= s.size()) return {};

    // Strip trailing punctuation codepoints
    size_t end = s.size();
    while (end > start) {
        size_t p = end - 1;
        int walked = 0;
        while (p > start && walked < 3 && (static_cast<unsigned char>(s[p]) & 0xC0) == 0x80) {
            --p;
            ++walked;
        }
        size_t tmp = p;
        uint32_t cp = next_codepoint(s, tmp);
        if ((cp < 0x80 && std::isspace(static_cast<unsigned char>(cp))) || is_surrounding_punct_cp(cp)) {
            end = p;
            continue;
        }
        break;
    }
    return s.substr(start, end - start);
}

// Reconstructs fluent sentences from PDF/EPUB hard line wraps:
// - Strips invisible OCR/PDF artifacts (ZWSP, ZWNJ, ZWJ, BOM, soft hyphen)
// - Joins hyphenated English word breaks across lines: "person-\nality" -> "personality"
// - Keeps genuine blank-line paragraph breaks ("\n\n")
// - Unwraps single soft line breaks into a space for Latin/mixed text, or directly between CJK chars
inline std::string normalize_pdf_text(const std::string& raw) {
    std::string cleaned;
    cleaned.reserve(raw.size());
    for (size_t i = 0; i < raw.size(); ) {
        unsigned char c = static_cast<unsigned char>(raw[i]);
        if (c == 0xC2 && i + 1 < raw.size()) {
            unsigned char c2 = static_cast<unsigned char>(raw[i + 1]);
            if (c2 == 0xA0) { cleaned.push_back(' '); i += 2; continue; }
            if (c2 == 0xAD) { i += 2; continue; }
        }
        if (i + 2 < raw.size()) {
            unsigned char c2 = static_cast<unsigned char>(raw[i + 1]);
            unsigned char c3 = static_cast<unsigned char>(raw[i + 2]);
            if (c == 0xE2 && c2 == 0x80 && (c3 == 0x8B || c3 == 0x8C || c3 == 0x8D)) { i += 3; continue; }
            if (c == 0xEF && c2 == 0xBB && c3 == 0xBF) { i += 3; continue; }
            if (c == 0xE3 && c2 == 0x80 && c3 == 0x80) { cleaned.push_back(' '); i += 3; continue; }
        }
        cleaned.push_back(raw[i++]);
    }

    // Normalize CRLF / CR -> LF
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

    // Process line breaks intelligently
    std::string out;
    out.reserve(s.size());
    size_t i = 0;
    while (i < s.size()) {
        if (s[i] == '\n') {
            size_t j = i;
            int nl_count = 0;
            while (j < s.size() && (s[j] == '\n' || s[j] == ' ' || s[j] == '\t')) {
                if (s[j] == '\n') ++nl_count;
                ++j;
            }
            if (nl_count >= 2) {
                while (!out.empty() && (out.back() == ' ' || out.back() == '\t')) out.pop_back();
                out += "\n\n";
                i = j;
                continue;
            }
            size_t trim_end = out.size();
            while (trim_end > 0 && (out[trim_end - 1] == ' ' || out[trim_end - 1] == '\t')) --trim_end;
            bool is_hyphen_break = (trim_end >= 2 &&
                                    out[trim_end - 1] == '-' &&
                                    std::isalpha(static_cast<unsigned char>(out[trim_end - 2])) &&
                                    j < s.size() &&
                                    std::isalpha(static_cast<unsigned char>(s[j])));
            if (is_hyphen_break) {
                out.resize(trim_end - 1);
            } else {
                out.resize(trim_end);
                uint32_t prev_cp = prev_codepoint(out, out.size());
                size_t next_pos = j;
                uint32_t next_cp = (j < s.size()) ? next_codepoint(s, next_pos) : 0;
                bool both_cjk = is_cjk_codepoint(prev_cp) && is_cjk_codepoint(next_cp);
                if (!out.empty() && j < s.size() && !both_cjk) {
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

inline bool is_single_word(const std::string& raw) {
    std::string s = trim(raw);
    if (s.empty() || s.size() > 45) return false;
    bool has_non_ascii = false;
    size_t non_ascii_cp = 0;
    size_t pos = 0;
    while (pos < s.size()) {
        uint32_t cp = next_codepoint(s, pos);
        if (cp < 0x80) {
            unsigned char c = static_cast<unsigned char>(cp);
            if (std::isspace(c)) return false;
            if (!(std::isalpha(c) || c == '-' || c == '\'')) return false;
        } else {
            if (is_surrounding_punct_cp(cp)) return false;
            has_non_ascii = true;
            ++non_ascii_cp;
        }
    }
    if (has_non_ascii) {
        return non_ascii_cp <= 8;
    }
    return true;
}

inline bool is_meaningful_query(const std::string& raw) {
    std::string s = trim(raw);
    if (s.empty()) return false;
    int letters_or_cjk = 0;
    int cjk_count = 0;
    size_t pos = 0;
    while (pos < s.size()) {
        uint32_t cp = next_codepoint(s, pos);
        if (is_cjk_codepoint(cp)) {
            ++letters_or_cjk;
            ++cjk_count;
            continue;
        }
        if ((cp >= 'A' && cp <= 'Z') || (cp >= 'a' && cp <= 'z') ||
            (cp >= 0x00C0 && cp <= 0x024F) || (cp >= 0x0370 && cp <= 0x04FF)) {
            ++letters_or_cjk;
        }
    }
    if (cjk_count >= 1) return true;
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

inline uint64_t now_ms() {
    return static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now().time_since_epoch()
        ).count());
}

inline std::filesystem::path exe_dir() {
    char buf[PATH_MAX] = {};
    ssize_t len = ::readlink("/proc/self/exe", buf, sizeof(buf) - 1);
    if (len > 0) {
        buf[len] = '\0';
        return std::filesystem::path(buf).parent_path();
    }
    std::error_code ec;
    return std::filesystem::current_path(ec);
}

inline std::filesystem::path ui_dir() {
    std::error_code ec;
    const auto ed = exe_dir();
    const std::filesystem::path candidates[] = {
        ed / "ui",
        std::filesystem::path("/usr/share/winkup/ui"),
        ed / "../share/winkup/ui",
        ed / "../ui",
        ed / "../../ui",
        std::filesystem::current_path(ec) / "ui"
    };
    for (const auto& c : candidates) {
        if (std::filesystem::exists(c / "popup.html", ec)) {
            auto canon = std::filesystem::weakly_canonical(c, ec);
            return ec ? c : canon;
        }
    }
    return ed / "ui";
}

inline std::filesystem::path data_dir() {
    std::filesystem::path base;
    if (const char* xdg = std::getenv("XDG_DATA_HOME"); xdg && xdg[0] != '\0') {
        base = std::filesystem::path(xdg) / "winkup";
    } else if (const char* home = std::getenv("HOME"); home && home[0] != '\0') {
        base = std::filesystem::path(home) / ".local" / "share" / "winkup";
    } else {
        base = std::filesystem::path("/tmp") / ("winkup-" + std::to_string(::getuid()));
    }
    std::error_code ec;
    std::filesystem::create_directories(base, ec);
    std::filesystem::create_directories(base / "dicts", ec);
    std::filesystem::create_directories(base / "addons" / "ocr", ec);
    return base;
}

} // namespace utf
