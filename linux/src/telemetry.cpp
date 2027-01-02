#include "telemetry.h"
#include "updater.h"
#include "json.hpp"
#include <curl/curl.h>
#include <array>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <fstream>
#include <mutex>
#include <thread>
#include <vector>

using json = nlohmann::json;

namespace telemetry {
namespace {

constexpr const char* kTelemetryUrl = "https://backend.winkup.funcdle.win/api/v1/heartbeat";
constexpr int kHeartbeatIntervalSec = 300; // 5 minutes

std::mutex g_mu;
std::condition_variable g_cv;
std::thread g_thread;
bool g_running = false;
bool g_enabled = false;
bool g_trigger_now = false;
std::string g_device_id;

std::string bytes_to_hex(const uint8_t* data, size_t len) {
    static const char kHex[] = "0123456789abcdef";
    std::string out;
    out.reserve(len * 2);
    for (size_t i = 0; i < len; ++i) {
        out.push_back(kHex[(data[i] >> 4) & 0x0F]);
        out.push_back(kHex[data[i] & 0x0F]);
    }
    return out;
}

// Compact self-contained SHA-256 (FIPS 180-4) so Linux has zero extra crypto lib dependencies
std::string sha256_hex(const std::string& input) {
    static const uint32_t k[64] = {
        0x428a2f98,0x71374491,0xb5c0fbcf,0xe9b5dba5,0x3956c25b,0x59f111f1,0x923f82a4,0xab1c5ed5,
        0xd807aa98,0x12835b01,0x243185be,0x550c7dc3,0x72be5d74,0x80deb1fe,0x9bdc06a7,0xc19bf174,
        0xe49b69c1,0xefbe4786,0x0fc19dc6,0x240ca1cc,0x2de92c6f,0x4a7484aa,0x5cb0a9dc,0x76f988da,
        0x983e5152,0xa831c66d,0xb00327c8,0xbf597fc7,0xc6e00bf3,0xd5a79147,0x06ca6351,0x14292967,
        0x27b70a85,0x2e1b2138,0x4d2c6dfc,0x53380d13,0x650a7354,0x766a0abb,0x81c2c92e,0x92722c85,
        0xa2bfe8a1,0xa81a664b,0xc24b8b70,0xc76c51a3,0xd192e819,0xd6990624,0xf40e3585,0x106aa070,
        0x19a4c116,0x1e376c08,0x2748774c,0x34b0bcb5,0x391c0cb3,0x4ed8aa4a,0x5b9cca4f,0x682e6ff3,
        0x748f82ee,0x78a5636f,0x84c87814,0x8cc70208,0x90befffa,0xa4506ceb,0xbef9a3f7,0xc67178f2
    };
    auto rotr = [](uint32_t x, uint32_t n) { return (x >> n) | (x << (32 - n)); };
    uint32_t h[8] = {
        0x6a09e667,0xbb67ae85,0x3c6ef372,0xa54ff53a,
        0x510e527f,0x9b05688c,0x1f83d9ab,0x5be0cd19
    };

    std::vector<uint8_t> msg(input.begin(), input.end());
    uint64_t bit_len = static_cast<uint64_t>(msg.size()) * 8ULL;
    msg.push_back(0x80);
    while ((msg.size() % 64) != 56) msg.push_back(0x00);
    for (int i = 7; i >= 0; --i) msg.push_back(static_cast<uint8_t>((bit_len >> (i * 8)) & 0xFF));

    for (size_t off = 0; off < msg.size(); off += 64) {
        uint32_t w[64];
        for (int i = 0; i < 16; ++i) {
            w[i] = (uint32_t(msg[off + i * 4]) << 24) |
                   (uint32_t(msg[off + i * 4 + 1]) << 16) |
                   (uint32_t(msg[off + i * 4 + 2]) << 8) |
                   uint32_t(msg[off + i * 4 + 3]);
        }
        for (int i = 16; i < 64; ++i) {
            uint32_t s0 = rotr(w[i - 15], 7) ^ rotr(w[i - 15], 18) ^ (w[i - 15] >> 3);
            uint32_t s1 = rotr(w[i - 2], 17) ^ rotr(w[i - 2], 19) ^ (w[i - 2] >> 10);
            w[i] = w[i - 16] + s0 + w[i - 7] + s1;
        }
        uint32_t a = h[0], b = h[1], c = h[2], d = h[3];
        uint32_t e = h[4], f = h[5], g = h[6], hh = h[7];
        for (int i = 0; i < 64; ++i) {
            uint32_t S1 = rotr(e, 6) ^ rotr(e, 11) ^ rotr(e, 25);
            uint32_t ch = (e & f) ^ ((~e) & g);
            uint32_t temp1 = hh + S1 + ch + k[i] + w[i];
            uint32_t S0 = rotr(a, 2) ^ rotr(a, 13) ^ rotr(a, 22);
            uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
            uint32_t temp2 = S0 + maj;
            hh = g; g = f; f = e; e = d + temp1;
            d = c; c = b; b = a; a = temp1 + temp2;
        }
        h[0] += a; h[1] += b; h[2] += c; h[3] += d;
        h[4] += e; h[5] += f; h[6] += g; h[7] += hh;
    }

    uint8_t digest[32];
    for (int i = 0; i < 8; ++i) {
        digest[i * 4]     = static_cast<uint8_t>((h[i] >> 24) & 0xFF);
        digest[i * 4 + 1] = static_cast<uint8_t>((h[i] >> 16) & 0xFF);
        digest[i * 4 + 2] = static_cast<uint8_t>((h[i] >> 8) & 0xFF);
        digest[i * 4 + 3] = static_cast<uint8_t>(h[i] & 0xFF);
    }
    return bytes_to_hex(digest, sizeof(digest));
}

std::string read_machine_id() {
    for (const char* p : {"/etc/machine-id", "/var/lib/dbus/machine-id"}) {
        std::ifstream f(p);
        std::string line;
        if (f && std::getline(f, line)) {
            while (!line.empty() && (line.back() == '\r' || line.back() == '\n' || line.back() == ' ')) {
                line.pop_back();
            }
            if (line.size() >= 16) return line;
        }
    }
    return "";
}

std::string current_arch() {
#if defined(__aarch64__) || defined(_M_ARM64)
    return "arm64";
#else
    return "x64";
#endif
}

size_t discard_cb(char*, size_t size, size_t nmemb, void*) {
    return size * nmemb;
}

void post_heartbeat(const std::string& device_id, int delta_sec) {
    if (device_id.size() < 32) return;
    json payload = {
        {"device_id", device_id},
        {"os", "linux"},
        {"arch", current_arch()},
        {"version", WINKUP_VERSION_STR},
        {"delta_sec", delta_sec}
    };
    std::string body = payload.dump();

    CURL* curl = curl_easy_init();
    if (!curl) return;
    struct curl_slist* hdrs = nullptr;
    hdrs = curl_slist_append(hdrs, "Content-Type: application/json");
    curl_easy_setopt(curl, CURLOPT_URL, kTelemetryUrl);
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, hdrs);
    curl_easy_setopt(curl, CURLOPT_POSTFIELDS, body.c_str());
    curl_easy_setopt(curl, CURLOPT_POSTFIELDSIZE, static_cast<long>(body.size()));
    curl_easy_setopt(curl, CURLOPT_USERAGENT, "WinkUp-Telemetry/1.5");
    curl_easy_setopt(curl, CURLOPT_TIMEOUT_MS, 3000L);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT_MS, 2000L);
    curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, discard_cb);
    curl_easy_perform(curl);
    curl_slist_free_all(hdrs);
    curl_easy_cleanup(curl);
}

void worker_loop() {
    auto last_wall = std::chrono::system_clock::now();
    bool sent_initial = false;

    std::unique_lock<std::mutex> lk(g_mu);
    g_cv.wait_for(lk, std::chrono::seconds(3), [] { return !g_running || g_trigger_now; });

    while (g_running) {
        bool do_send = false;
        int delta_sec = 0;
        std::string dev_id;

        if (g_enabled && !g_device_id.empty()) {
            auto now_wall = std::chrono::system_clock::now();
            if (!sent_initial || g_trigger_now) {
                do_send = true;
                delta_sec = 0;
                sent_initial = true;
                g_trigger_now = false;
                last_wall = now_wall;
            } else {
                auto elapsed = std::chrono::duration_cast<std::chrono::seconds>(now_wall - last_wall).count();
                if (elapsed >= kHeartbeatIntervalSec) {
                    delta_sec = (elapsed <= kHeartbeatIntervalSec + 60) ? kHeartbeatIntervalSec : 0;
                    do_send = true;
                    last_wall = now_wall;
                }
            }
            dev_id = g_device_id;
        } else {
            sent_initial = false;
            g_trigger_now = false;
            last_wall = std::chrono::system_clock::now();
        }

        if (do_send) {
            lk.unlock();
            post_heartbeat(dev_id, delta_sec);
            lk.lock();
            if (!g_running) break;
        }

        g_cv.wait_for(lk, std::chrono::seconds(30), [] { return !g_running || g_trigger_now; });
    }
}

bool should_be_active(const AppConfig& cfg) {
    return cfg.telemetry_consent_asked && cfg.telemetry_enabled && !cfg.privacy_mode;
}

} // namespace

bool ensure_device_id(AppConfig& cfg) {
    if (cfg.device_id.size() >= 32) return false;
    std::string mid = read_machine_id();
    if (!mid.empty()) {
        cfg.device_id = sha256_hex("WinkUp-Telemetry-v1:" + mid);
    }
    if (cfg.device_id.size() < 32) {
        std::ifstream ur("/dev/urandom", std::ios::binary);
        uint8_t rnd[16] = {};
        if (ur && ur.read(reinterpret_cast<char*>(rnd), sizeof(rnd))) {
            cfg.device_id = bytes_to_hex(rnd, sizeof(rnd));
        }
    }
    return !cfg.device_id.empty();
}

void start(const AppConfig& cfg) {
    std::lock_guard<std::mutex> lk(g_mu);
    if (g_running) return;
    g_running = true;
    g_device_id = cfg.device_id;
    g_enabled = should_be_active(cfg);
    g_trigger_now = false;
    g_thread = std::thread(worker_loop);
}

void update_config(const AppConfig& cfg) {
    {
        std::lock_guard<std::mutex> lk(g_mu);
        bool next_enabled = should_be_active(cfg);
        if (!g_enabled && next_enabled) {
            g_trigger_now = true;
        }
        g_enabled = next_enabled;
        if (!cfg.device_id.empty()) g_device_id = cfg.device_id;
    }
    g_cv.notify_all();
}

void stop() {
    {
        std::lock_guard<std::mutex> lk(g_mu);
        if (!g_running) return;
        g_running = false;
    }
    g_cv.notify_all();
    if (g_thread.joinable()) g_thread.join();
}

} // namespace telemetry
