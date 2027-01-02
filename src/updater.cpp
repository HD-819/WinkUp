#include "updater.h"
#include "utf_util.h"
#include "../third_party/json/json.hpp"
#include <winhttp.h>
#include <bcrypt.h>
#include <shellapi.h>
#include <algorithm>
#include <fstream>
#include <iomanip>
#include <sstream>
#include <vector>

using json = nlohmann::json;

namespace updater {

static std::vector<int> parse_ver_parts(const std::string& v) {
    std::string s = utf::trim(v);
    if (!s.empty() && (s[0] == 'v' || s[0] == 'V')) s.erase(s.begin());
    std::vector<int> parts;
    std::stringstream ss(s);
    std::string seg;
    while (std::getline(ss, seg, '.')) {
        int val = 0;
        try { val = std::stoi(seg); } catch (...) { val = 0; }
        parts.push_back(val);
    }
    while (parts.size() < 3) parts.push_back(0);
    return parts;
}

int compare_versions(const std::string& a, const std::string& b) {
    auto pa = parse_ver_parts(a);
    auto pb = parse_ver_parts(b);
    size_t n = (std::max)(pa.size(), pb.size());
    for (size_t i = 0; i < n; ++i) {
        int va = i < pa.size() ? pa[i] : 0;
        int vb = i < pb.size() ? pb[i] : 0;
        if (va != vb) return va > vb ? 1 : -1;
    }
    return 0;
}

static bool crack_url(const std::string& url, std::wstring& host, std::wstring& path,
                      INTERNET_PORT& port, bool& is_https) {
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

static bool compute_file_sha256(const std::wstring& file_path, std::string& hex_out) {
    std::ifstream in(file_path, std::ios::binary);
    if (!in.is_open()) return false;

    BCRYPT_ALG_HANDLE hAlg = nullptr;
    BCRYPT_HASH_HANDLE hHash = nullptr;
    if (BCryptOpenAlgorithmProvider(&hAlg, BCRYPT_SHA256_ALGORITHM, nullptr, 0) != 0) return false;

    DWORD obj_len = 0, cb_data = 0, hash_len = 0;
    BCryptGetProperty(hAlg, BCRYPT_OBJECT_LENGTH, reinterpret_cast<PUCHAR>(&obj_len), sizeof(obj_len), &cb_data, 0);
    BCryptGetProperty(hAlg, BCRYPT_HASH_LENGTH, reinterpret_cast<PUCHAR>(&hash_len), sizeof(hash_len), &cb_data, 0);

    std::vector<UCHAR> hash_obj(obj_len);
    std::vector<UCHAR> hash_val(hash_len);
    bool ok = false;

    if (BCryptCreateHash(hAlg, &hHash, hash_obj.data(), obj_len, nullptr, 0, 0) == 0) {
        char buf[32768];
        while (in.good()) {
            in.read(buf, sizeof(buf));
            std::streamsize n = in.gcount();
            if (n > 0) {
                BCryptHashData(hHash, reinterpret_cast<PUCHAR>(buf), static_cast<ULONG>(n), 0);
            }
        }
        if (BCryptFinishHash(hHash, hash_val.data(), hash_len, 0) == 0) {
            std::ostringstream oss;
            oss << std::hex << std::setfill('0');
            for (UCHAR b : hash_val) oss << std::setw(2) << static_cast<int>(b);
            hex_out = oss.str();
            ok = true;
        }
        BCryptDestroyHash(hHash);
    }
    BCryptCloseAlgorithmProvider(hAlg, 0);
    return ok;
}

UpdateInfo check_for_update() {
    UpdateInfo info;
    info.current_version = kCurrentVersion;

    std::wstring host, path;
    INTERNET_PORT port = 443;
    bool is_https = true;
    if (!crack_url(kUpdateManifestUrl, host, path, port, is_https)) {
        info.error = "无效的更新地址";
        return info;
    }

    HINTERNET hSession = WinHttpOpen(L"WinkUp-Updater/1.0", WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY,
                                     WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    if (!hSession) {
        info.error = "无法初始化网络会话";
        return info;
    }
    WinHttpSetTimeouts(hSession, 3000, 4000, 4000, 6000);
    DWORD redirect = WINHTTP_OPTION_REDIRECT_POLICY_ALWAYS;
    WinHttpSetOption(hSession, WINHTTP_OPTION_REDIRECT_POLICY, &redirect, sizeof(redirect));

    HINTERNET hConnect = WinHttpConnect(hSession, host.c_str(), port, 0);
    if (!hConnect) {
        WinHttpCloseHandle(hSession);
        info.error = "连接更新服务器失败";
        return info;
    }

    DWORD flags = is_https ? WINHTTP_FLAG_SECURE : 0;
    HINTERNET hReq = WinHttpOpenRequest(hConnect, L"GET", path.c_str(), nullptr,
                                        WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, flags);
    if (!hReq) {
        WinHttpCloseHandle(hConnect);
        WinHttpCloseHandle(hSession);
        info.error = "创建更新请求失败";
        return info;
    }

    const wchar_t* hdr = L"Cache-Control: no-cache\r\n";
    WinHttpAddRequestHeaders(hReq, hdr, static_cast<DWORD>(wcslen(hdr)), WINHTTP_ADDREQ_FLAG_ADD);

    std::string body;
    bool req_ok = false;
    if (WinHttpSendRequest(hReq, WINHTTP_NO_ADDITIONAL_HEADERS, 0, WINHTTP_NO_REQUEST_DATA, 0, 0, 0) &&
        WinHttpReceiveResponse(hReq, nullptr)) {
        DWORD status = 0, sz = sizeof(status);
        WinHttpQueryHeaders(hReq, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                            WINHTTP_HEADER_NAME_BY_INDEX, &status, &sz, WINHTTP_NO_HEADER_INDEX);
        if (status >= 200 && status < 300) {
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
                DWORD rd = 0;
                if (!WinHttpReadData(hReq, buf, to_read, &rd)) {
                    read_ok = false;
                    break;
                }
                if (rd == 0) break;
                body.append(buf, rd);
            }
            if (read_ok && !body.empty()) {
                req_ok = true;
            } else {
                info.error = "读取更新清单失败，网络连接中断";
            }
        } else {
            info.error = "更新服务器返回状态码 " + std::to_string(status);
        }
    } else {
        info.error = "无法连接到更新服务器，请检查网络";
    }

    WinHttpCloseHandle(hReq);
    WinHttpCloseHandle(hConnect);
    WinHttpCloseHandle(hSession);

    if (!req_ok) return info;

    try {
        auto j = json::parse(body);
        info.latest_version = j.value("version", "");
        info.released_at = j.value("released_at", "");
        info.notes = j.value("notes", "");
        info.download_url = j.value("download_url", "");
        info.sha256 = utf::to_lower(utf::trim(j.value("sha256", "")));
        if (info.latest_version.empty() || info.download_url.empty()) {
            info.error = "更新清单格式不完整";
            return info;
        }
        info.ok = true;
        info.has_update = (compare_versions(info.latest_version, kCurrentVersion) > 0);
    } catch (...) {
        info.error = "解析更新清单失败";
    }
    return info;
}

bool download_and_launch_installer(
    const std::string& url,
    const std::string& expected_sha256,
    std::function<void(int pct, const std::string& stage)> on_progress,
    std::string& err_out) {

    std::wstring host, path;
    INTERNET_PORT port = 443;
    bool is_https = true;
    if (!crack_url(url, host, path, port, is_https)) {
        err_out = "无效的下载地址";
        return false;
    }

    if (on_progress) on_progress(2, "正在连接下载服务器…");

    HINTERNET hSession = WinHttpOpen(L"WinkUp-Updater/1.0", WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY,
                                     WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    if (!hSession) { err_out = "无法初始化网络会话"; return false; }
    WinHttpSetTimeouts(hSession, 5000, 8000, 10000, 30000);
    DWORD redirect = WINHTTP_OPTION_REDIRECT_POLICY_ALWAYS;
    WinHttpSetOption(hSession, WINHTTP_OPTION_REDIRECT_POLICY, &redirect, sizeof(redirect));

    HINTERNET hConnect = WinHttpConnect(hSession, host.c_str(), port, 0);
    if (!hConnect) { WinHttpCloseHandle(hSession); err_out = "连接下载服务器失败"; return false; }

    DWORD flags = is_https ? WINHTTP_FLAG_SECURE : 0;
    HINTERNET hReq = WinHttpOpenRequest(hConnect, L"GET", path.c_str(), nullptr,
                                        WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, flags);
    if (!hReq) {
        WinHttpCloseHandle(hConnect);
        WinHttpCloseHandle(hSession);
        err_out = "创建下载请求失败";
        return false;
    }

    wchar_t td[MAX_PATH] = {};
    GetTempPathW(MAX_PATH, td);
    std::wstring dest_path = std::wstring(td) + L"WinkUp_Setup_Update.exe";

    bool ok = false;
    if (WinHttpSendRequest(hReq, WINHTTP_NO_ADDITIONAL_HEADERS, 0, WINHTTP_NO_REQUEST_DATA, 0, 0, 0) &&
        WinHttpReceiveResponse(hReq, nullptr)) {
        DWORD status = 0, sz = sizeof(status);
        WinHttpQueryHeaders(hReq, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                            WINHTTP_HEADER_NAME_BY_INDEX, &status, &sz, WINHTTP_NO_HEADER_INDEX);
        if (status >= 200 && status < 300) {
            uint64_t total_len = 0;
            wchar_t len_buf[64] = {};
            DWORD len_sz = sizeof(len_buf);
            if (WinHttpQueryHeaders(hReq, WINHTTP_QUERY_CONTENT_LENGTH, WINHTTP_HEADER_NAME_BY_INDEX,
                                    len_buf, &len_sz, WINHTTP_NO_HEADER_INDEX)) {
                total_len = _wcstoui64(len_buf, nullptr, 10);
            }

            std::ofstream out(dest_path, std::ios::binary | std::ios::trunc);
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
                    DWORD rd = 0;
                    if (!WinHttpReadData(hReq, buf, to_read, &rd)) {
                        read_ok = false;
                        break;
                    }
                    if (rd == 0) break;
                    out.write(buf, rd);
                    if (!out.good()) {
                        read_ok = false;
                        break;
                    }
                    downloaded += rd;
                    if (total_len > 0 && on_progress) {
                        int pct = static_cast<int>((downloaded * 90) / total_len);
                        if (pct > 90) pct = 90;
                        if (pct != last_pct) {
                            last_pct = pct;
                            on_progress(pct, "正在下载安装包 " + std::to_string(pct) + "%");
                        }
                    }
                }
                out.close();
                if (!read_ok || downloaded < 10240 || (total_len > 0 && downloaded != total_len)) {
                    ok = false;
                    DeleteFileW(dest_path.c_str());
                    err_out = "下载的安装包不完整或网络中断";
                } else {
                    ok = true;
                }
            } else {
                err_out = "无法写入临时安装包文件";
            }
        } else {
            err_out = "下载失败，状态码 " + std::to_string(status);
        }
    } else {
        err_out = "下载安装包时网络中断";
    }

    WinHttpCloseHandle(hReq);
    WinHttpCloseHandle(hConnect);
    WinHttpCloseHandle(hSession);

    if (!ok) return false;

    if (!expected_sha256.empty()) {
        if (on_progress) on_progress(95, "正在校验安装包完整性 (SHA-256)…");
        std::string actual;
        if (!compute_file_sha256(dest_path, actual) || actual != utf::to_lower(expected_sha256)) {
            DeleteFileW(dest_path.c_str());
            err_out = "安装包校验失败，请稍后重试";
            return false;
        }
    }

    if (on_progress) on_progress(100, "校验完成，正在启动新版安装程序…");
    HINSTANCE res = ShellExecuteW(nullptr, L"open", dest_path.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
    if (reinterpret_cast<INT_PTR>(res) <= 32) {
        err_out = "无法启动新版安装程序";
        return false;
    }
    return true;
}

} // namespace updater
