#include "telemetry.h"
#include "updater.h"
#include "../third_party/json/json.hpp"
#include <windows.h>
#include <winhttp.h>
#include <bcrypt.h>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <thread>
#include <vector>

using json = nlohmann::json;

namespace telemetry {
namespace {

constexpr wchar_t kTelemetryHost[] = L"backend.winkup.funcdle.win";
constexpr wchar_t kTelemetryPath[] = L"/api/v1/heartbeat";
constexpr int kHeartbeatIntervalSec = 300; // 5 minutes

std::mutex g_mu;
std::condition_variable g_cv;
std::thread g_thread;
bool g_running = false;
bool g_enabled = false;
bool g_trigger_now = false;
std::string g_device_id;

std::string bytes_to_hex(const unsigned char* data, size_t len) {
    static const char kHex[] = "0123456789abcdef";
    std::string out;
    out.reserve(len * 2);
    for (size_t i = 0; i < len; ++i) {
        out.push_back(kHex[(data[i] >> 4) & 0x0F]);
        out.push_back(kHex[data[i] & 0x0F]);
    }
    return out;
}

std::string sha256_hex(const std::string& input) {
    BCRYPT_ALG_HANDLE hAlg = nullptr;
    BCRYPT_HASH_HANDLE hHash = nullptr;
    unsigned char digest[32] = {};
    if (BCryptOpenAlgorithmProvider(&hAlg, BCRYPT_SHA256_ALGORITHM, nullptr, 0) != 0) return "";
    if (BCryptCreateHash(hAlg, &hHash, nullptr, 0, nullptr, 0, 0) == 0) {
        BCryptHashData(hHash, reinterpret_cast<PUCHAR>(const_cast<char*>(input.data())),
                       static_cast<ULONG>(input.size()), 0);
        BCryptFinishHash(hHash, digest, sizeof(digest), 0);
        BCryptDestroyHash(hHash);
    }
    BCryptCloseAlgorithmProvider(hAlg, 0);
    return bytes_to_hex(digest, sizeof(digest));
}

std::string read_machine_guid() {
    wchar_t buf[128] = {};
    DWORD sz = sizeof(buf);
    if (RegGetValueW(HKEY_LOCAL_MACHINE, L"SOFTWARE\\Microsoft\\Cryptography", L"MachineGuid",
                     RRF_RT_REG_SZ | RRF_SUBKEY_WOW6464KEY, nullptr, buf, &sz) == ERROR_SUCCESS) {
        int n = WideCharToMultiByte(CP_UTF8, 0, buf, -1, nullptr, 0, nullptr, nullptr);
        if (n > 1) {
            std::string s(static_cast<size_t>(n - 1), '\0');
            WideCharToMultiByte(CP_UTF8, 0, buf, -1, s.data(), n, nullptr, nullptr);
            return s;
        }
    }
    return "";
}

std::string current_arch() {
#if defined(_M_ARM64) || defined(__aarch64__)
    return "arm64";
#else
    return "x64";
#endif
}

void post_heartbeat(const std::string& device_id, int delta_sec) {
    if (device_id.size() < 32) return;
    json payload = {
        {"device_id", device_id},
        {"os", "windows"},
        {"arch", current_arch()},
        {"version", WINKUP_VERSION_STR},
        {"delta_sec", delta_sec}
    };
    std::string body = payload.dump();

    HINTERNET hSession = WinHttpOpen(L"WinkUp-Telemetry/1.5", WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY,
                                     WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    if (!hSession) return;
    WinHttpSetTimeouts(hSession, 2000, 2000, 2000, 3000);

    HINTERNET hConnect = WinHttpConnect(hSession, kTelemetryHost, INTERNET_DEFAULT_HTTPS_PORT, 0);
    if (hConnect) {
        HINTERNET hReq = WinHttpOpenRequest(hConnect, L"POST", kTelemetryPath, nullptr,
                                            WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES,
                                            WINHTTP_FLAG_SECURE);
        if (hReq) {
            const wchar_t* hdr = L"Content-Type: application/json\r\n";
            if (WinHttpSendRequest(hReq, hdr, static_cast<DWORD>(-1),
                                   const_cast<char*>(body.data()), static_cast<DWORD>(body.size()),
                                   static_cast<DWORD>(body.size()), 0)) {
                WinHttpReceiveResponse(hReq, nullptr);
            }
            WinHttpCloseHandle(hReq);
        }
        WinHttpCloseHandle(hConnect);
    }
    WinHttpCloseHandle(hSession);
}

void worker_loop() {
    auto last_wall = std::chrono::system_clock::now();
    bool sent_initial = false;

    std::unique_lock<std::mutex> lk(g_mu);
    // Brief initial delay so startup stays snappy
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
                    // Exclude system sleep/hibernate jumps (> interval + 60s)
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
    std::string guid = read_machine_guid();
    if (!guid.empty()) {
        cfg.device_id = sha256_hex("WinkUp-Telemetry-v1:" + guid);
    }
    if (cfg.device_id.size() < 32) {
        unsigned char rnd[16] = {};
        if (BCryptGenRandom(nullptr, rnd, sizeof(rnd), BCRYPT_USE_SYSTEM_PREFERRED_RNG) == 0) {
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
