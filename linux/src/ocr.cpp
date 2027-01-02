#include "ocr.h"
#include "input_monitor.h"
#include "selection.h"
#include "utf_util.h"
#include "json.hpp"
#include <cairo/cairo.h>
#include <curl/curl.h>
#include <gdk/gdk.h>
#include <gdk-pixbuf/gdk-pixbuf.h>
#include <gtk/gtk.h>
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <thread>
#include <unistd.h>
#include <vector>

using json = nlohmann::json;
namespace fs = std::filesystem;

namespace ocr {

namespace {

std::atomic<bool> g_snipping{false};

fs::path addon_dir() {
    return utf::data_dir() / "addons" / "ocr";
}

std::string find_in_path(const std::string& bin) {
    std::error_code ec;
    if (bin.find('/') != std::string::npos) {
        return (fs::exists(bin, ec) && ::access(bin.c_str(), X_OK) == 0) ? bin : std::string();
    }
    const char* path_env = std::getenv("PATH");
    std::string paths = path_env ? path_env : "/usr/local/bin:/usr/bin:/bin";
    std::stringstream ss(paths);
    std::string dir;
    while (std::getline(ss, dir, ':')) {
        if (dir.empty()) continue;
        fs::path cand = fs::path(dir) / bin;
        if (fs::exists(cand, ec) && ::access(cand.c_str(), X_OK) == 0) {
            return cand.string();
        }
    }
    return {};
}

std::string find_rapidocr_binary() {
    std::error_code ec;
    fs::path local_dir = addon_dir() / "rapidocr";
    if (fs::exists(local_dir, ec)) {
        for (const auto& entry : fs::recursive_directory_iterator(local_dir, ec)) {
            if (!entry.is_regular_file(ec)) continue;
            auto name = entry.path().filename().string();
            if ((name == "RapidOcrOnnx" || name == "rapidocr_onnxruntime") &&
                ::access(entry.path().c_str(), X_OK) == 0) {
                return entry.path().string();
            }
        }
    }
    std::string p = find_in_path("RapidOcrOnnx");
    if (!p.empty()) return p;
    return find_in_path("rapidocr_onnxruntime");
}

std::string base64_encode_file(const std::string& file_path) {
    std::ifstream in(file_path, std::ios::binary);
    if (!in.is_open()) return {};
    std::string bytes((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    static constexpr char kTbl[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out;
    out.reserve(((bytes.size() + 2) / 3) * 4);
    size_t i = 0;
    while (i + 2 < bytes.size()) {
        uint32_t n = (static_cast<uint32_t>(static_cast<unsigned char>(bytes[i])) << 16) |
                     (static_cast<uint32_t>(static_cast<unsigned char>(bytes[i + 1])) << 8) |
                      static_cast<uint32_t>(static_cast<unsigned char>(bytes[i + 2]));
        out.push_back(kTbl[(n >> 18) & 63]);
        out.push_back(kTbl[(n >> 12) & 63]);
        out.push_back(kTbl[(n >> 6) & 63]);
        out.push_back(kTbl[n & 63]);
        i += 3;
    }
    if (i < bytes.size()) {
        uint32_t n = static_cast<uint32_t>(static_cast<unsigned char>(bytes[i])) << 16;
        if (i + 1 < bytes.size()) {
            n |= static_cast<uint32_t>(static_cast<unsigned char>(bytes[i + 1])) << 8;
        }
        out.push_back(kTbl[(n >> 18) & 63]);
        out.push_back(kTbl[(n >> 12) & 63]);
        out.push_back((i + 1 < bytes.size()) ? kTbl[(n >> 6) & 63] : '=');
        out.push_back('=');
    }
    return out;
}

size_t curl_write_str(char* ptr, size_t size, size_t nmemb, void* ud) {
    auto* s = static_cast<std::string*>(ud);
    s->append(ptr, size * nmemb);
    return size * nmemb;
}

bool curl_post_request(const std::string& url, const std::string& body,
                       const std::vector<std::string>& headers, std::string& resp_out, long timeout_ms = 18000) {
    CURL* curl = curl_easy_init();
    if (!curl) return false;
    resp_out.clear();
    curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
    curl_easy_setopt(curl, CURLOPT_USERAGENT, "WinkUp-Linux/1.5.0");
    curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT_MS, 5000L);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT_MS, timeout_ms);
    curl_easy_setopt(curl, CURLOPT_POST, 1L);
    curl_easy_setopt(curl, CURLOPT_POSTFIELDS, body.data());
    curl_easy_setopt(curl, CURLOPT_POSTFIELDSIZE_LARGE, static_cast<curl_off_t>(body.size()));
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, curl_write_str);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &resp_out);

    struct curl_slist* slist = nullptr;
    for (const auto& h : headers) slist = curl_slist_append(slist, h.c_str());
    if (slist) curl_easy_setopt(curl, CURLOPT_HTTPHEADER, slist);

    CURLcode res = curl_easy_perform(curl);
    long code = 0;
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &code);
    if (slist) curl_slist_free_all(slist);
    curl_easy_cleanup(curl);
    return res == CURLE_OK && code >= 200 && code < 300;
}

// Preprocesses screenshot for OCR: detects dark background -> inverts to black-on-white,
// upscales small UI text 2.5x~3x with high-quality Cairo filtering, and adds 28px white margin.
bool preprocess_image_for_ocr(const std::string& src_png, const std::string& dst_png) {
    GError* gerr = nullptr;
    GdkPixbuf* orig = gdk_pixbuf_new_from_file(src_png.c_str(), &gerr);
    if (gerr) g_error_free(gerr);
    if (!orig) return false;

    const int w = gdk_pixbuf_get_width(orig);
    const int h = gdk_pixbuf_get_height(orig);
    const int n_ch = gdk_pixbuf_get_n_channels(orig);
    const int rowstride = gdk_pixbuf_get_rowstride(orig);
    guchar* pixels = gdk_pixbuf_get_pixels(orig);

    if (w <= 0 || h <= 0 || n_ch < 3 || !pixels) {
        g_object_unref(orig);
        return false;
    }

    // Sample luminance across a 24x24 grid to detect dark-mode captures
    double sum_luma = 0.0;
    int samples = 0;
    const int step_x = std::max(1, w / 24);
    const int step_y = std::max(1, h / 24);
    for (int yy = 0; yy < h; yy += step_y) {
        const guchar* row = pixels + yy * rowstride;
        for (int xx = 0; xx < w; xx += step_x) {
            const guchar* p = row + xx * n_ch;
            sum_luma += 0.299 * p[0] + 0.587 * p[1] + 0.114 * p[2];
            ++samples;
        }
    }
    const bool is_dark = (samples > 0 && (sum_luma / samples) < 115.0);

    // Invert RGB pixels in-place when screenshot is dark-themed
    if (is_dark) {
        for (int yy = 0; yy < h; ++yy) {
            guchar* row = pixels + yy * rowstride;
            for (int xx = 0; xx < w; ++xx) {
                guchar* p = row + xx * n_ch;
                p[0] = static_cast<guchar>(255 - p[0]);
                p[1] = static_cast<guchar>(255 - p[1]);
                p[2] = static_cast<guchar>(255 - p[2]);
            }
        }
    }

    double scale = 3.0;
    if (std::max(w, h) > 1100) scale = 2.0;
    if (std::max(w, h) > 1800) scale = 1.4;
    const int nw = std::min(3200, std::max(1, static_cast<int>(std::lround(w * scale))));
    const int nh = std::min(3200, std::max(1, static_cast<int>(std::lround(h * scale))));
    const int pad = 28;

    cairo_surface_t* surf = cairo_image_surface_create(CAIRO_FORMAT_RGB24, nw + pad * 2, nh + pad * 2);
    cairo_t* cr = cairo_create(surf);

    // Crisp white canvas
    cairo_set_source_rgb(cr, 1.0, 1.0, 1.0);
    cairo_paint(cr);

    // Scale and draw pixbuf onto padded canvas
    cairo_save(cr);
    cairo_translate(cr, pad, pad);
    cairo_scale(cr, static_cast<double>(nw) / w, static_cast<double>(nh) / h);
    gdk_cairo_set_source_pixbuf(cr, orig, 0.0, 0.0);
    cairo_pattern_set_filter(cairo_get_source(cr), CAIRO_FILTER_BEST);
    cairo_paint(cr);
    cairo_restore(cr);

    cairo_status_t st = cairo_surface_write_to_png(surf, dst_png.c_str());
    cairo_destroy(cr);
    cairo_surface_destroy(surf);
    g_object_unref(orig);
    return st == CAIRO_STATUS_SUCCESS;
}

std::string detect_tesseract_langs(const std::string& tess_bin) {
    std::string out;
    if (!selection::run_command_capture({tess_bin, "--list-langs"}, out, 3000)) {
        return "eng";
    }
    bool has_chi = false;
    bool has_eng = false;
    std::istringstream iss(out);
    std::string line;
    while (std::getline(iss, line)) {
        std::string t = utf::trim(line);
        if (t == "chi_sim") has_chi = true;
        else if (t == "eng") has_eng = true;
    }
    if (has_chi && has_eng) return "chi_sim+eng";
    if (has_chi) return "chi_sim";
    if (has_eng) return "eng";
    return {};
}

bool run_tesseract_ocr(const std::string& img_path, std::string& text_out, std::string& err_out) {
    std::string tess = find_in_path("tesseract");
    if (tess.empty()) {
        err_out = "未检测到 tesseract 命令，请运行：sudo apt install tesseract-ocr tesseract-ocr-chi-sim";
        return false;
    }
    std::string prep = img_path + ".prep.png";
    const std::string& input_img = preprocess_image_for_ocr(img_path, prep) ? prep : img_path;

    std::string langs = detect_tesseract_langs(tess);
    std::vector<std::string> argv = {tess, input_img, "stdout"};
    if (!langs.empty()) {
        argv.push_back("-l");
        argv.push_back(langs);
    }
    argv.push_back("--psm");
    argv.push_back("6");

    std::string raw;
    bool ok = selection::run_command_capture(argv, raw, 15000);
    std::error_code ec;
    if (input_img == prep) fs::remove(prep, ec);

    if (!ok) {
        err_out = "Tesseract 识别失败，请检查语言包（tesseract-ocr-chi-sim / eng）";
        return false;
    }
    text_out = strip_cjk_spaces(utf::trim(raw));
    return true;
}

bool run_rapidocr(const std::string& img_path, std::string& text_out, std::string& err_out) {
    std::string bin = find_rapidocr_binary();
    if (bin.empty()) {
        err_out = "未检测到本地 RapidOCR 可执行文件（RapidOcrOnnx / rapidocr_onnxruntime）";
        return false;
    }

    std::vector<std::string> argv;
    fs::path mod_dir = addon_dir() / "rapidocr" / "models";
    std::error_code ec;
    if (fs::path(bin).filename() == "RapidOcrOnnx" && fs::exists(mod_dir, ec)) {
        argv = {
            bin,
            "--models", mod_dir.string(),
            "--det", "ch_PP-OCRv4_det_infer.onnx",
            "--cls", "ch_ppocr_mobile_v2.0_cls_infer.onnx",
            "--rec", "ch_PP-OCRv4_rec_infer.onnx",
            "--keys", "ppocr_keys_v1.txt",
            "--image", img_path,
            "--numThread", "4",
            "--padding", "40",
            "--maxSideLen", "1280"
        };
    } else {
        argv = {bin, img_path};
    }

    std::string raw;
    if (!selection::run_command_capture(argv, raw, 20000)) {
        err_out = "RapidOCR 执行失败";
        return false;
    }

    // Filter out RapidOcrOnnx diagnostic banner lines
    const bool has_marker = (raw.find("FullDetectTime(") != std::string::npos);
    bool after_marker = !has_marker;
    std::istringstream iss(raw);
    std::string line, joined;
    while (std::getline(iss, line)) {
        std::string t = utf::trim(line);
        if (has_marker && !after_marker) {
            if (t.find("FullDetectTime(") != std::string::npos) after_marker = true;
            continue;
        }
        if (t.empty()) continue;
        if (t.rfind("=====", 0) == 0 || t.rfind("-----", 0) == 0 ||
            t.rfind("modelsPath=", 0) == 0 || t.rfind("TextBox[", 0) == 0 ||
            t.rfind("angle[", 0) == 0 || t.rfind("textLine[", 0) == 0 ||
            t.rfind("crnnTime(", 0) == 0 || t.rfind("dbNetTime(", 0) == 0) {
            continue;
        }
        if (!joined.empty()) joined.push_back('\n');
        joined += t;
    }
    text_out = utf::trim(joined);
    return true;
}

bool run_ocrspace(const std::string& img_path, const AppConfig& cfg, std::string& text_out, std::string& err_out) {
    if (cfg.privacy_mode) {
        err_out = "隐私模式已开启，已拦截云端 OCR 上传；请切换为本地 Tesseract 或 RapidOCR 引擎。";
        return false;
    }
    std::string b64 = base64_encode_file(img_path);
    if (b64.empty()) {
        err_out = "无法读取截图文件";
        return false;
    }
    std::string api_key = cfg.ocr_api_key.empty() ? "helloworld" : cfg.ocr_api_key;
    std::string body = "apikey=" + utf::url_encode(api_key)
        + "&language=chs&OCREngine=2&scale=true&base64Image="
        + utf::url_encode("data:image/png;base64," + b64);

    std::string resp;
    if (!curl_post_request("https://api.ocr.space/parse/image", body,
                           {"Content-Type: application/x-www-form-urlencoded"}, resp, 18000)) {
        err_out = "OCR.space 云端请求失败，请检查网络";
        return false;
    }
    try {
        auto j = json::parse(resp);
        if (j.value("IsErroredOnProcessing", false)) {
            err_out = "OCR.space 识别出错";
            return false;
        }
        std::string combined;
        if (j.contains("ParsedResults") && j["ParsedResults"].is_array()) {
            for (const auto& item : j["ParsedResults"]) {
                std::string pt = item.value("ParsedText", "");
                if (!pt.empty()) {
                    if (!combined.empty()) combined.push_back('\n');
                    combined += pt;
                }
            }
        }
        text_out = strip_cjk_spaces(utf::trim(combined));
        return true;
    } catch (...) {
        err_out = "解析 OCR.space 响应失败";
        return false;
    }
}

bool run_vision_ai(const std::string& img_path, const AppConfig& cfg, std::string& text_out, std::string& err_out) {
    if (cfg.privacy_mode) {
        err_out = "隐私模式已开启，已拦截云端 AI 视觉上传；请切换为本地 Tesseract 或 RapidOCR 引擎。";
        return false;
    }
    std::string api_key = !cfg.ocr_api_key.empty() ? cfg.ocr_api_key : cfg.api_key;
    if (api_key.empty()) {
        err_out = "未配置 AI 视觉 OCR API Key（请在设置页填写 OCR API Key 或 AI API Key）";
        return false;
    }
    std::string b64 = base64_encode_file(img_path);
    if (b64.empty()) {
        err_out = "无法读取截图文件";
        return false;
    }
    std::string endpoint = cfg.api_endpoint.empty()
        ? "https://api.openai.com/v1/chat/completions" : cfg.api_endpoint;
    std::string model = cfg.api_model.empty() ? "gpt-4o-mini" : cfg.api_model;

    json payload = {
        {"model", model},
        {"temperature", 0},
        {"messages", {
            {
                {"role", "user"},
                {"content", {
                    {{"type", "text"}, {"text", "Extract all text from this image verbatim. Preserve natural line breaks and spacing. Output ONLY the extracted text with no commentary."}},
                    {{"type", "image_url"}, {"image_url", {{"url", "data:image/png;base64," + b64}}}}
                }}
            }
        }}
    };

    std::string resp;
    std::vector<std::string> hdrs = {
        "Content-Type: application/json",
        "Authorization: Bearer " + api_key
    };
    if (!curl_post_request(endpoint, payload.dump(-1, ' ', false, json::error_handler_t::replace), hdrs, resp, 22000)) {
        err_out = "AI 视觉 OCR 请求失败，请检查接口地址与 API Key";
        return false;
    }
    try {
        auto j = json::parse(resp);
        text_out = utf::trim(j["choices"][0]["message"]["content"].get<std::string>());
        return true;
    } catch (...) {
        err_out = "解析 AI 视觉 OCR 返回失败";
        return false;
    }
}

void run_ocr_on_image_async(std::string img_path, ScreenPoint anchor, AppConfig cfg,
                            std::function<void(std::string, ScreenPoint, std::string)> on_done) {
    std::thread([img_path = std::move(img_path), anchor, cfg, on_done = std::move(on_done)]() {
        std::string provider = cfg.ocr_provider.empty() ? "tesseract" : cfg.ocr_provider;
        if (provider == "winrt") provider = "tesseract";
        if (cfg.privacy_mode && (provider == "ocrspace" || provider == "vision_ai")) {
            // Enforce local-only OCR in privacy mode if a local engine is available
            if (is_provider_installed("tesseract")) provider = "tesseract";
            else if (is_provider_installed("rapidocr")) provider = "rapidocr";
        }

        std::string text, err;
        bool ok = false;
        if (provider == "rapidocr") {
            ok = run_rapidocr(img_path, text, err);
        } else if (provider == "ocrspace") {
            ok = run_ocrspace(img_path, cfg, text, err);
        } else if (provider == "vision_ai") {
            ok = run_vision_ai(img_path, cfg, text, err);
        } else {
            ok = run_tesseract_ocr(img_path, text, err);
        }

        std::error_code ec;
        fs::remove(img_path, ec);

        if (on_done) {
            on_done(ok ? text : std::string(), anchor, ok ? std::string() : err);
        }
    }).detach();
}

// GTK3 + Cairo interactive fullscreen snipping overlay (X11)
struct SnipOverlay {
    GtkWidget* win = nullptr;
    GtkWidget* area = nullptr;
    GdkPixbuf* screen_buf = nullptr;
    int screen_w = 0;
    int screen_h = 0;
    bool dragging = false;
    int start_x = 0, start_y = 0;
    int cur_x = 0, cur_y = 0;
    AppConfig cfg;
    std::function<void(std::string, ScreenPoint, std::string)> on_done;
    std::function<void(ScreenPoint)> on_captured;
};

void close_overlay(SnipOverlay* ov) {
    if (!ov) return;
    if (ov->win) {
        gtk_widget_destroy(ov->win);
        ov->win = nullptr;
    }
    if (ov->screen_buf) {
        g_object_unref(ov->screen_buf);
        ov->screen_buf = nullptr;
    }
    g_snipping.store(false);
    input_monitor::set_snipping(false);
    delete ov;
}

gboolean on_overlay_draw(GtkWidget*, cairo_t* cr, gpointer data) {
    auto* ov = static_cast<SnipOverlay*>(data);
    if (!ov || !ov->screen_buf) return FALSE;

    // 1. Frozen screenshot
    gdk_cairo_set_source_pixbuf(cr, ov->screen_buf, 0, 0);
    cairo_paint(cr);

    // 2. Dimmed veil
    cairo_set_source_rgba(cr, 0.0, 0.0, 0.0, 0.42);
    cairo_rectangle(cr, 0, 0, ov->screen_w, ov->screen_h);
    cairo_fill(cr);

    // 3. Top instruction pill
    const char* hint = "拖拽框选需要识别翻译的文字区域 · Esc 或右键取消";
    cairo_select_font_face(cr, "Sans", CAIRO_FONT_SLANT_NORMAL, CAIRO_FONT_WEIGHT_BOLD);
    cairo_set_font_size(cr, 14.0);
    cairo_text_extents_t ext{};
    cairo_text_extents(cr, hint, &ext);
    double bx = (ov->screen_w - ext.width - 32.0) * 0.5;
    double by = 22.0;
    cairo_set_source_rgba(cr, 0.08, 0.09, 0.12, 0.84);
    cairo_rectangle(cr, bx, by, ext.width + 32.0, 34.0);
    cairo_fill(cr);
    cairo_set_source_rgba(cr, 1.0, 1.0, 1.0, 0.96);
    cairo_move_to(cr, bx + 16.0, by + 22.0);
    cairo_show_text(cr, hint);

    // 4. Active bright selection rectangle
    if (ov->dragging) {
        int x1 = std::min(ov->start_x, ov->cur_x);
        int y1 = std::min(ov->start_y, ov->cur_y);
        int rw = std::abs(ov->cur_x - ov->start_x);
        int rh = std::abs(ov->cur_y - ov->start_y);
        if (rw > 2 && rh > 2) {
            cairo_save(cr);
            cairo_rectangle(cr, x1, y1, rw, rh);
            cairo_clip(cr);
            gdk_cairo_set_source_pixbuf(cr, ov->screen_buf, 0, 0);
            cairo_paint(cr);
            cairo_restore(cr);

            cairo_set_source_rgba(cr, 0.04, 0.52, 1.0, 0.98);
            cairo_set_line_width(cr, 2.0);
            cairo_rectangle(cr, x1 + 0.5, y1 + 0.5, rw - 1.0, rh - 1.0);
            cairo_stroke(cr);

            // Live pixel size label
            char sz_buf[48];
            std::snprintf(sz_buf, sizeof(sz_buf), "%d × %d", rw, rh);
            cairo_set_font_size(cr, 12.0);
            cairo_text_extents(cr, sz_buf, &ext);
            double lx = x1;
            double ly = (y1 > 28) ? (y1 - 24.0) : (y1 + rh + 6.0);
            cairo_set_source_rgba(cr, 0.04, 0.52, 1.0, 0.92);
            cairo_rectangle(cr, lx, ly, ext.width + 14.0, 20.0);
            cairo_fill(cr);
            cairo_set_source_rgba(cr, 1.0, 1.0, 1.0, 1.0);
            cairo_move_to(cr, lx + 7.0, ly + 14.5);
            cairo_show_text(cr, sz_buf);
        }
    }
    return TRUE;
}

gboolean on_overlay_button_press(GtkWidget*, GdkEventButton* ev, gpointer data) {
    auto* ov = static_cast<SnipOverlay*>(data);
    if (ev->button == 3) {
        close_overlay(ov);
        return TRUE;
    }
    if (ev->button == 1) {
        ov->dragging = true;
        ov->start_x = ov->cur_x = static_cast<int>(ev->x);
        ov->start_y = ov->cur_y = static_cast<int>(ev->y);
        gtk_widget_queue_draw(ov->area);
    }
    return TRUE;
}

gboolean on_overlay_motion(GtkWidget*, GdkEventMotion* ev, gpointer data) {
    auto* ov = static_cast<SnipOverlay*>(data);
    if (ov->dragging) {
        ov->cur_x = static_cast<int>(ev->x);
        ov->cur_y = static_cast<int>(ev->y);
        gtk_widget_queue_draw(ov->area);
    }
    return TRUE;
}

gboolean on_overlay_button_release(GtkWidget*, GdkEventButton* ev, gpointer data) {
    auto* ov = static_cast<SnipOverlay*>(data);
    if (ev->button != 1 || !ov->dragging) return TRUE;
    ov->dragging = false;
    ov->cur_x = static_cast<int>(ev->x);
    ov->cur_y = static_cast<int>(ev->y);

    int x1 = std::clamp(std::min(ov->start_x, ov->cur_x), 0, std::max(0, ov->screen_w - 1));
    int y1 = std::clamp(std::min(ov->start_y, ov->cur_y), 0, std::max(0, ov->screen_h - 1));
    int x2 = std::clamp(std::max(ov->start_x, ov->cur_x), 0, ov->screen_w);
    int y2 = std::clamp(std::max(ov->start_y, ov->cur_y), 0, ov->screen_h);
    int rw = x2 - x1;
    int rh = y2 - y1;

    if (rw < 8 || rh < 8) {
        close_overlay(ov);
        return TRUE;
    }

    ScreenPoint anchor{(x1 + x2) / 2, y2};
    std::string img_path = "/tmp/winkup_snip_" + std::to_string(::getpid()) + "_" + std::to_string(utf::now_ms()) + ".png";
    GdkPixbuf* sub = gdk_pixbuf_new_subpixbuf(ov->screen_buf, x1, y1, rw, rh);
    GError* gerr = nullptr;
    gboolean saved = sub ? gdk_pixbuf_save(sub, img_path.c_str(), "png", &gerr, nullptr) : FALSE;
    if (gerr) g_error_free(gerr);
    if (sub) g_object_unref(sub);

    auto cfg = ov->cfg;
    auto on_done = std::move(ov->on_done);
    auto on_captured = std::move(ov->on_captured);
    close_overlay(ov);

    if (!saved) {
        if (on_done) on_done("", anchor, "保存截图区域失败");
        return TRUE;
    }
    if (on_captured) on_captured(anchor);
    run_ocr_on_image_async(std::move(img_path), anchor, cfg, std::move(on_done));
    return TRUE;
}

gboolean on_overlay_key_press(GtkWidget*, GdkEventKey* ev, gpointer data) {
    auto* ov = static_cast<SnipOverlay*>(data);
    if (ev->keyval == GDK_KEY_Escape) {
        close_overlay(ov);
        return TRUE;
    }
    return FALSE;
}

void start_wayland_snip(
    const AppConfig& cfg,
    std::function<void(std::string, ScreenPoint, std::string)> on_done,
    std::function<void(ScreenPoint)> on_captured) {
    std::thread([cfg, on_done = std::move(on_done), on_captured = std::move(on_captured)]() {
        std::string img_path = "/tmp/winkup_snip_" + std::to_string(::getpid()) + "_" + std::to_string(utf::now_ms()) + ".png";
        ScreenPoint anchor{480, 320};
        bool captured = false;
        std::string cap_err;

        std::string slurp_bin = find_in_path("slurp");
        std::string grim_bin  = find_in_path("grim");
        if (!slurp_bin.empty() && !grim_bin.empty()) {
            std::string geom;
            if (selection::run_command_capture({slurp_bin}, geom, 60000)) {
                geom = utf::trim(geom);
                if (!geom.empty()) {
                    // Parse "X,Y WxH" to position popup near selection
                    int gx = 0, gy = 0, gw = 0, gh = 0;
                    if (std::sscanf(geom.c_str(), "%d,%d %dx%d", &gx, &gy, &gw, &gh) == 4) {
                        anchor = {gx + gw / 2, gy + gh};
                    }
                    std::string dummy;
                    captured = selection::run_command_capture({grim_bin, "-g", geom, img_path}, dummy, 10000);
                }
            }
        } else if (std::string gs = find_in_path("gnome-screenshot"); !gs.empty()) {
            std::string dummy;
            captured = selection::run_command_capture({gs, "-a", "-f", img_path}, dummy, 60000);
        } else if (std::string sp = find_in_path("spectacle"); !sp.empty()) {
            std::string dummy;
            captured = selection::run_command_capture({sp, "-b", "-n", "-r", "-o", img_path}, dummy, 60000);
        } else {
            cap_err = "Wayland 截图需要安装 slurp + grim（或 gnome-screenshot / spectacle）";
        }

        g_snipping.store(false);
        input_monitor::set_snipping(false);

        std::error_code ec;
        if (!captured || !fs::exists(img_path, ec)) {
            if (!cap_err.empty() && on_done) on_done("", anchor, cap_err);
            return;
        }
        if (on_captured) on_captured(anchor);
        run_ocr_on_image_async(std::move(img_path), anchor, cfg, std::move(on_done));
    }).detach();
}

} // namespace

std::string strip_cjk_spaces(const std::string& input) {
    // Strip artificial spaces inserted by Tesseract between adjacent CJK characters
    std::vector<uint32_t> cps;
    std::vector<size_t> starts;
    size_t pos = 0;
    while (pos < input.size()) {
        starts.push_back(pos);
        cps.push_back(utf::next_codepoint(input, pos));
    }
    starts.push_back(input.size());

    std::string out;
    out.reserve(input.size());
    for (size_t i = 0; i < cps.size(); ++i) {
        if (cps[i] == ' ' && i > 0 && i + 1 < cps.size() &&
            utf::is_cjk_codepoint(cps[i - 1]) && utf::is_cjk_codepoint(cps[i + 1])) {
            continue;
        }
        out.append(input, starts[i], starts[i + 1] - starts[i]);
    }
    return out;
}

bool is_provider_installed(const std::string& provider) {
    std::error_code ec;
    if (provider == "winrt") return false;
    if (provider == "tesseract") {
        return !find_in_path("tesseract").empty();
    }
    if (provider == "rapidocr") {
        return !find_rapidocr_binary().empty();
    }
    if (provider == "ocrspace") {
        return fs::exists(addon_dir() / "ocrspace.enabled", ec);
    }
    if (provider == "vision_ai") {
        return fs::exists(addon_dir() / "vision_ai.enabled", ec);
    }
    return false;
}

bool is_installed() {
    return is_provider_installed("tesseract")
        || is_provider_installed("rapidocr")
        || is_provider_installed("ocrspace")
        || is_provider_installed("vision_ai");
}

bool is_snipping() {
    return g_snipping.load(std::memory_order_acquire);
}

bool install_pack(std::string& status_out, const std::string& provider) {
    std::error_code ec;
    fs::create_directories(addon_dir(), ec);

    if (provider == "tesseract" || provider == "winrt") {
        std::string tess = find_in_path("tesseract");
        if (tess.empty()) {
            status_out = "未检测到系统 tesseract，请运行：sudo apt install tesseract-ocr tesseract-ocr-chi-sim";
            return false;
        }
        std::string langs = detect_tesseract_langs(tess);
        std::ofstream f(addon_dir() / "tesseract.conf", std::ios::trunc);
        f << "bin=" << tess << "\nlangs=" << langs << "\n";
        status_out = "Tesseract 本地 OCR 已就绪（语言包：" + (langs.empty() ? "default" : langs) + "）";
        return true;
    }

    if (provider == "rapidocr") {
        std::string bin = find_rapidocr_binary();
        if (!bin.empty()) {
            status_out = "已检测到本地 RapidOCR 引擎：" + bin;
            return true;
        }
        status_out = "未找到 RapidOcrOnnx / rapidocr_onnxruntime，请将其放入 " +
                     (addon_dir() / "rapidocr").string() + " 或使用系统 Tesseract OCR";
        return false;
    }

    if (provider == "ocrspace") {
        std::ofstream f(addon_dir() / "ocrspace.enabled", std::ios::trunc);
        if (!f.is_open()) { status_out = "无法写入 OCR.space 配置"; return false; }
        f << "enabled=1\n";
        status_out = "已启用（OCR.space 多语种云端 OCR）";
        return true;
    }

    if (provider == "vision_ai") {
        std::ofstream f(addon_dir() / "vision_ai.enabled", std::ios::trunc);
        if (!f.is_open()) { status_out = "无法写入 AI 视觉 OCR 配置"; return false; }
        f << "enabled=1\n";
        status_out = "已启用（AI 多模态视觉 OCR 引擎）";
        return true;
    }

    status_out = "不支持的 OCR 引擎：" + provider;
    return false;
}

bool uninstall_pack(const std::string& provider) {
    std::error_code ec;
    if (provider == "ocrspace") {
        fs::remove(addon_dir() / "ocrspace.enabled", ec);
        return true;
    }
    if (provider == "vision_ai") {
        fs::remove(addon_dir() / "vision_ai.enabled", ec);
        return true;
    }
    if (provider == "rapidocr") {
        fs::remove_all(addon_dir() / "rapidocr", ec);
        return true;
    }
    if (provider == "tesseract") {
        fs::remove(addon_dir() / "tesseract.conf", ec);
        return true;
    }
    return false;
}

void start_snip(
    const AppConfig& cfg,
    std::function<void(std::string text, ScreenPoint anchor, std::string err)> on_done,
    std::function<void(ScreenPoint anchor)> on_captured) {

    if (g_snipping.exchange(true)) return;
    input_monitor::set_snipping(true);

    if (selection::is_wayland()) {
        start_wayland_snip(cfg, std::move(on_done), std::move(on_captured));
        return;
    }

    // X11: capture frozen root window via GdkPixbuf and present fullscreen Cairo overlay
    GdkWindow* root = gdk_get_default_root_window();
    if (!root) {
        g_snipping.store(false);
        input_monitor::set_snipping(false);
        if (on_done) on_done("", selection::get_cursor_pos(), "无法获取屏幕画面");
        return;
    }
    int sw = gdk_window_get_width(root);
    int sh = gdk_window_get_height(root);
    if (sw <= 0 || sh <= 0) {
        g_snipping.store(false);
        input_monitor::set_snipping(false);
        if (on_done) on_done("", selection::get_cursor_pos(), "无效的屏幕分辨率");
        return;
    }

    GdkPixbuf* shot = gdk_pixbuf_get_from_window(root, 0, 0, sw, sh);
    if (!shot) {
        g_snipping.store(false);
        input_monitor::set_snipping(false);
        if (on_done) on_done("", selection::get_cursor_pos(), "截取屏幕画面失败");
        return;
    }

    auto* ov = new SnipOverlay();
    ov->screen_buf = shot;
    ov->screen_w = sw;
    ov->screen_h = sh;
    ov->cfg = cfg;
    ov->on_done = std::move(on_done);
    ov->on_captured = std::move(on_captured);

    ov->win = gtk_window_new(GTK_WINDOW_TOPLEVEL);
    gtk_window_set_title(GTK_WINDOW(ov->win), "WinkUp OCR");
    gtk_window_set_decorated(GTK_WINDOW(ov->win), FALSE);
    gtk_window_set_skip_taskbar_hint(GTK_WINDOW(ov->win), TRUE);
    gtk_window_set_skip_pager_hint(GTK_WINDOW(ov->win), TRUE);
    gtk_window_set_keep_above(GTK_WINDOW(ov->win), TRUE);
    gtk_window_stick(GTK_WINDOW(ov->win));
    gtk_window_set_default_size(GTK_WINDOW(ov->win), sw, sh);
    gtk_window_move(GTK_WINDOW(ov->win), 0, 0);
    gtk_window_resize(GTK_WINDOW(ov->win), sw, sh);

    ov->area = gtk_drawing_area_new();
    gtk_widget_set_size_request(ov->area, sw, sh);
    gtk_widget_add_events(ov->area,
        GDK_BUTTON_PRESS_MASK | GDK_BUTTON_RELEASE_MASK | GDK_POINTER_MOTION_MASK);
    gtk_container_add(GTK_CONTAINER(ov->win), ov->area);

    g_signal_connect(ov->area, "draw", G_CALLBACK(on_overlay_draw), ov);
    g_signal_connect(ov->area, "button-press-event", G_CALLBACK(on_overlay_button_press), ov);
    g_signal_connect(ov->area, "motion-notify-event", G_CALLBACK(on_overlay_motion), ov);
    g_signal_connect(ov->area, "button-release-event", G_CALLBACK(on_overlay_button_release), ov);
    g_signal_connect(ov->win, "key-press-event", G_CALLBACK(on_overlay_key_press), ov);

    gtk_widget_show_all(ov->win);
    gtk_window_present(GTK_WINDOW(ov->win));

    if (GdkWindow* gwin = gtk_widget_get_window(ov->area)) {
        GdkCursor* cross = gdk_cursor_new_for_display(gdk_display_get_default(), GDK_CROSSHAIR);
        if (cross) {
            gdk_window_set_cursor(gwin, cross);
            g_object_unref(cross);
        }
    }
}

} // namespace ocr
