#pragma once
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <string>
#include <algorithm>
#include <cctype>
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

// Reconstructs fluent sentences from PDF/EPUB hard line wraps:
// - Joins hyphenated word breaks across lines: "person-\nality" -> "personality"
// - Keeps genuine blank-line paragraph breaks ("\n\n")
// - Unwraps single soft line breaks into a space (or empty string between CJK chars)
inline std::string normalize_pdf_text(const std::string& raw) {
    // 1. Normalize CRLF / CR -> LF
    std::string s;
    s.reserve(raw.size());
    for (size_t i = 0; i < raw.size(); ++i) {
        if (raw[i] == '\r') {
            if (i + 1 < raw.size() && raw[i + 1] == '\n') ++i;
            s.push_back('\n');
        } else {
            s.push_back(raw[i]);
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
                bool prev_cjk = !out.empty() && (static_cast<unsigned char>(out.back()) >= 0x80);
                bool next_cjk = (j < s.size()) && (static_cast<unsigned char>(s[j]) >= 0x80);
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
    for (unsigned char c : s) {
        if (std::isspace(c)) return false;
        if (!(std::isalpha(c) || c == '-' || c == '\'')) return false;
    }
    return true;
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
