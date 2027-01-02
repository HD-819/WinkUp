#include "updater.h"
#include "utf_util.h"
#include "json.hpp"
#include <curl/curl.h>
#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <sstream>
#include <unistd.h>
#include <vector>

using json = nlohmann::json;
namespace fs = std::filesystem;

namespace updater {

namespace {

std::vector<int> parse_ver_parts(const std::string& v) {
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

size_t write_str_cb(char* ptr, size_t size, size_t nmemb, void* ud) {
    auto* s = static_cast<std::string*>(ud);
    s->append(ptr, size * nmemb);
    return size * nmemb;
}

size_t write_file_cb(char* ptr, size_t size, size_t nmemb, void* ud) {
    auto* f = static_cast<std::ofstream*>(ud);
    if (!f || !f->good()) return 0;
    const size_t n = size * nmemb;
    f->write(ptr, static_cast<std::streamsize>(n));
    return f->good() ? n : 0;
}

struct ProgCtx {
    std::function<void(int, const std::string&)> cb;
    int last_pct = -1;
};

int xfer_cb(void* clientp, curl_off_t dltotal, curl_off_t dlnow, curl_off_t, curl_off_t) {
    auto* ctx = static_cast<ProgCtx*>(clientp);
    if (ctx && ctx->cb && dltotal > 0) {
        int pct = static_cast<int>((dlnow * 90) / dltotal);
        pct = std::clamp(pct, 0, 90);
        if (pct != ctx->last_pct) {
            ctx->last_pct = pct;
            ctx->cb(pct, "正在下载安装包 " + std::to_string(pct) + "%");
        }
    }
    return 0;
}

// Compact RFC 6234 SHA-256 implementation (no extra library dependency)
class Sha256 {
public:
    Sha256() { reset(); }

    void reset() {
        h_ = {0x6a09e667u, 0xbb67ae85u, 0x3c6ef372u, 0xa54ff53au,
              0x510e527fu, 0x9b05688cu, 0x1f83d9abu, 0x5be0cd19u};
        buf_len_ = 0;
        total_bits_ = 0;
    }

    void update(const uint8_t* data, size_t len) {
        for (size_t i = 0; i < len; ++i) {
            buf_[buf_len_++] = data[i];
            if (buf_len_ == 64) {
                compress(buf_.data());
                total_bits_ += 512;
                buf_len_ = 0;
            }
        }
    }

    std::string final_hex() {
        total_bits_ += static_cast<uint64_t>(buf_len_) * 8ULL;
        buf_[buf_len_++] = 0x80;
        if (buf_len_ > 56) {
            while (buf_len_ < 64) buf_[buf_len_++] = 0;
            compress(buf_.data());
            buf_len_ = 0;
        }
        while (buf_len_ < 56) buf_[buf_len_++] = 0;
        for (int i = 7; i >= 0; --i) {
            buf_[buf_len_++] = static_cast<uint8_t>((total_bits_ >> (i * 8)) & 0xFFu);
        }
        compress(buf_.data());

        std::ostringstream oss;
        oss << std::hex << std::setfill('0');
        for (uint32_t v : h_) oss << std::setw(8) << v;
        return oss.str();
    }

private:
    static uint32_t rotr(uint32_t x, uint32_t n) { return (x >> n) | (x << (32 - n)); }

    void compress(const uint8_t* block) {
        static constexpr uint32_t k[64] = {
            0x428a2f98u,0x71374491u,0xb5c0fbcfu,0xe9b5dba5u,0x3956c25bu,0x59f111f1u,0x923f82a4u,0xab1c5ed5u,
            0xd807aa98u,0x12835b01u,0x243185beu,0x550c7dc3u,0x72be5d74u,0x80deb1feu,0x9bdc06a7u,0xc19bf174u,
            0xe49b69c1u,0xefbe4786u,0x0fc19dc6u,0x240ca1ccu,0x2de92c6fu,0x4a7484aau,0x5cb0a9dcu,0x76f988dau,
            0x983e5152u,0xa831c66du,0xb00327c8u,0xbf597fc7u,0xc6e00bf3u,0xd5a79147u,0x06ca6351u,0x14292967u,
            0x27b70a85u,0x2e1b2138u,0x4d2c6dfcu,0x53380d13u,0x650a7354u,0x766a0abbu,0x81c2c92eu,0x92722c85u,
            0xa2bfe8a1u,0xa81a664bu,0xc24b8b70u,0xc76c51a3u,0xd192e819u,0xd6990624u,0xf40e3585u,0x106aa070u,
            0x19a4c116u,0x1e376c08u,0x2748774cu,0x34b0bcb5u,0x391c0cb3u,0x4ed8aa4au,0x5b9cca4fu,0x682e6ff3u,
            0x748f82eeu,0x78a5636fu,0x84c87814u,0x8cc70208u,0x90befffau,0xa4506cebu,0xbef9a3f7u,0xc67178f2u
        };
        uint32_t w[64]{};
        for (int i = 0; i < 16; ++i) {
            w[i] = (static_cast<uint32_t>(block[i * 4]) << 24) |
                   (static_cast<uint32_t>(block[i * 4 + 1]) << 16) |
                   (static_cast<uint32_t>(block[i * 4 + 2]) << 8) |
                    static_cast<uint32_t>(block[i * 4 + 3]);
        }
        for (int i = 16; i < 64; ++i) {
            uint32_t s0 = rotr(w[i - 15], 7) ^ rotr(w[i - 15], 18) ^ (w[i - 15] >> 3);
            uint32_t s1 = rotr(w[i - 2], 17) ^ rotr(w[i - 2], 19) ^ (w[i - 2] >> 10);
            w[i] = w[i - 16] + s0 + w[i - 7] + s1;
        }
        uint32_t a = h_[0], b = h_[1], c = h_[2], d = h_[3];
        uint32_t e = h_[4], f = h_[5], g = h_[6], h = h_[7];
        for (int i = 0; i < 64; ++i) {
            uint32_t S1 = rotr(e, 6) ^ rotr(e, 11) ^ rotr(e, 25);
            uint32_t ch = (e & f) ^ ((~e) & g);
            uint32_t t1 = h + S1 + ch + k[i] + w[i];
            uint32_t S0 = rotr(a, 2) ^ rotr(a, 13) ^ rotr(a, 22);
            uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
            uint32_t t2 = S0 + maj;
            h = g; g = f; f = e; e = d + t1;
            d = c; c = b; b = a; a = t1 + t2;
        }
        h_[0] += a; h_[1] += b; h_[2] += c; h_[3] += d;
        h_[4] += e; h_[5] += f; h_[6] += g; h_[7] += h;
    }

    std::array<uint32_t, 8> h_{};
    std::array<uint8_t, 64> buf_{};
    size_t buf_len_ = 0;
    uint64_t total_bits_ = 0;
};

bool compute_file_sha256(const std::string& path, std::string& hex_out) {
    std::ifstream in(path, std::ios::binary);
    if (!in.is_open()) return false;
    Sha256 sha;
    char buf[32768];
    while (in.good()) {
        in.read(buf, sizeof(buf));
        std::streamsize n = in.gcount();
        if (n > 0) sha.update(reinterpret_cast<const uint8_t*>(buf), static_cast<size_t>(n));
    }
    hex_out = sha.final_hex();
    return true;
}

void spawn_xdg_open_detached(const std::string& target) {
    pid_t pid = ::fork();
    if (pid == 0) {
        ::setsid();
        int devnull = ::open("/dev/null", O_RDWR);
        if (devnull >= 0) {
            ::dup2(devnull, STDIN_FILENO);
            ::dup2(devnull, STDOUT_FILENO);
            ::dup2(devnull, STDERR_FILENO);
            if (devnull > 2) ::close(devnull);
        }
        ::execlp("xdg-open", "xdg-open", target.c_str(), static_cast<char*>(nullptr));
        _exit(127);
    }
}

bool is_debian_based() {
    std::error_code ec;
    return fs::exists("/usr/bin/dpkg", ec) || fs::exists("/bin/dpkg", ec);
}

} // namespace

int compare_versions(const std::string& a, const std::string& b) {
    auto pa = parse_ver_parts(a);
    auto pb = parse_ver_parts(b);
    size_t n = std::max(pa.size(), pb.size());
    for (size_t i = 0; i < n; ++i) {
        int va = i < pa.size() ? pa[i] : 0;
        int vb = i < pb.size() ? pb[i] : 0;
        if (va != vb) return va > vb ? 1 : -1;
    }
    return 0;
}

UpdateInfo check_for_update() {
    UpdateInfo info;
    info.current_version = kCurrentVersion;

    CURL* curl = curl_easy_init();
    if (!curl) {
        info.error = "无法初始化网络会话";
        return info;
    }

    std::string body;
    struct curl_slist* hdrs = curl_slist_append(nullptr, "Cache-Control: no-cache");
    curl_easy_setopt(curl, CURLOPT_URL, kUpdateManifestUrl);
    curl_easy_setopt(curl, CURLOPT_USERAGENT, "WinkUp-Updater-Linux/1.5.0");
    curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 4L);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, 6L);
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, hdrs);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, write_str_cb);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &body);

    CURLcode res = curl_easy_perform(curl);
    long code = 0;
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &code);
    curl_slist_free_all(hdrs);
    curl_easy_cleanup(curl);

    if (res != CURLE_OK) {
        info.error = "无法连接到更新服务器，请检查网络";
        return info;
    }
    if (code < 200 || code >= 300) {
        info.error = "更新服务器返回状态码 " + std::to_string(code);
        return info;
    }

    try {
        auto j = json::parse(body);
        info.latest_version = j.value("version", "");
        info.released_at = j.value("released_at", "");
        info.notes = j.value("notes", "");

        std::string deb_url = j.value("linux_deb_url", "");
        std::string tar_url = j.value("linux_tar_url", "");
        std::string deb_sha = utf::to_lower(utf::trim(j.value("linux_deb_sha256", "")));
        std::string tar_sha = utf::to_lower(utf::trim(j.value("linux_tar_sha256", "")));

        if (is_debian_based() && !deb_url.empty()) {
            info.download_url = deb_url;
            info.sha256 = deb_sha;
        } else if (!tar_url.empty()) {
            info.download_url = tar_url;
            info.sha256 = tar_sha;
        } else if (!deb_url.empty()) {
            info.download_url = deb_url;
            info.sha256 = deb_sha;
        } else {
            info.download_url = j.value("release_url", j.value("download_url", ""));
        }

        if (info.latest_version.empty()) {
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

bool download_and_open_update(
    const std::string& url,
    const std::string& expected_sha256,
    std::function<void(int pct, const std::string& stage)> on_progress,
    std::string& saved_path_out,
    std::string& err_out) {

    if (url.empty()) {
        err_out = "无效的下载地址";
        return false;
    }

    // If the URL is a web release page (not .deb/.tar.gz), open directly in browser
    if (url.find(".deb") == std::string::npos && url.find(".tar.gz") == std::string::npos &&
        url.find(".AppImage") == std::string::npos) {
        if (on_progress) on_progress(100, "正在打开新版本发布页面…");
        spawn_xdg_open_detached(url);
        saved_path_out = url;
        return true;
    }

    if (on_progress) on_progress(2, "正在连接下载服务器…");

    fs::path dl_dir = "/tmp";
    if (const char* home = std::getenv("HOME"); home && home[0] != '\0') {
        fs::path cand = fs::path(home) / "Downloads";
        std::error_code ec;
        if (fs::exists(cand, ec) || fs::create_directories(cand, ec)) {
            dl_dir = cand;
        }
    }
    std::string filename = "WinkUp_Linux_Update.tar.gz";
    size_t slash = url.rfind('/');
    if (slash != std::string::npos && slash + 1 < url.size()) {
        std::string tail = url.substr(slash + 1);
        size_t q = tail.find('?');
        if (q != std::string::npos) tail.resize(q);
        if (!tail.empty() && tail.find("..") == std::string::npos) filename = tail;
    }
    fs::path dest = dl_dir / filename;

    std::ofstream out(dest, std::ios::binary | std::ios::trunc);
    if (!out.is_open()) {
        err_out = "无法写入下载文件：" + dest.string();
        return false;
    }

    CURL* curl = curl_easy_init();
    if (!curl) {
        out.close();
        err_out = "无法初始化网络会话";
        return false;
    }

    ProgCtx pctx{on_progress, -1};
    curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
    curl_easy_setopt(curl, CURLOPT_USERAGENT, "WinkUp-Updater-Linux/1.5.0");
    curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 10L);
    curl_easy_setopt(curl, CURLOPT_LOW_SPEED_LIMIT, 1024L);
    curl_easy_setopt(curl, CURLOPT_LOW_SPEED_TIME, 30L);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, write_file_cb);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &out);
    curl_easy_setopt(curl, CURLOPT_NOPROGRESS, 0L);
    curl_easy_setopt(curl, CURLOPT_XFERINFOFUNCTION, xfer_cb);
    curl_easy_setopt(curl, CURLOPT_XFERINFODATA, &pctx);

    CURLcode res = curl_easy_perform(curl);
    long code = 0;
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &code);
    curl_easy_cleanup(curl);
    out.close();

    std::error_code ec;
    if (res != CURLE_OK || code < 200 || code >= 300 || fs::file_size(dest, ec) < 4096) {
        fs::remove(dest, ec);
        err_out = (res != CURLE_OK)
            ? (std::string("下载安装包中断：") + curl_easy_strerror(res))
            : ("下载失败，HTTP 状态码 " + std::to_string(code));
        return false;
    }

    if (!expected_sha256.empty()) {
        if (on_progress) on_progress(95, "正在校验安装包完整性 (SHA-256)…");
        std::string actual;
        if (!compute_file_sha256(dest.string(), actual) || actual != utf::to_lower(expected_sha256)) {
            fs::remove(dest, ec);
            err_out = "安装包 SHA-256 校验失败，请稍后重试";
            return false;
        }
    }

    saved_path_out = dest.string();
    if (on_progress) on_progress(100, "下载完成，已打开安装包所在位置：" + saved_path_out);
    spawn_xdg_open_detached(dl_dir.string());
    return true;
}

} // namespace updater
