#include "highlight.h"
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <vector>

namespace highlight {

static HWND g_hl_hwnd = nullptr;

static void parse_hex_rgb(const std::string& hex, uint8_t& r, uint8_t& g, uint8_t& b) {
    r = 255; g = 223; b = 93; // Default Look Up warm yellow (#ffdf5d)
    if (hex.size() == 7 && hex[0] == '#') {
        try {
            r = static_cast<uint8_t>(std::stoi(hex.substr(1, 2), nullptr, 16));
            g = static_cast<uint8_t>(std::stoi(hex.substr(3, 2), nullptr, 16));
            b = static_cast<uint8_t>(std::stoi(hex.substr(5, 2), nullptr, 16));
        } catch (...) {}
    }
}

static LRESULT CALLBACK hl_wnd_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    if (msg == WM_MOUSEACTIVATE) return MA_NOACTIVATE;
    return DefWindowProcW(hwnd, msg, wp, lp);
}

static void ensure_window(HINSTANCE hInst) {
    if (g_hl_hwnd && IsWindow(g_hl_hwnd)) return;
    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = hl_wnd_proc;
    wc.hInstance = hInst;
    wc.lpszClassName = L"WinkUpWordHighlightClass";
    RegisterClassExW(&wc);

    g_hl_hwnd = CreateWindowExW(
        WS_EX_LAYERED | WS_EX_TRANSPARENT | WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE,
        L"WinkUpWordHighlightClass", L"",
        WS_POPUP,
        0, 0, 10, 10,
        nullptr, nullptr, hInst, nullptr);
}

// Signed distance to a rounded rectangle centered at (cx, cy) with half-extents (hx, hy) and radius rad
static float rounded_rect_sdf(float px, float py, float cx, float cy, float hx, float hy, float rad) {
    float qx = std::fabs(px - cx) - (hx - rad);
    float qy = std::fabs(py - cy) - (hy - rad);
    float ox = (std::max)(qx, 0.0f);
    float oy = (std::max)(qy, 0.0f);
    return std::sqrt(ox * ox + oy * oy) + (std::min)((std::max)(qx, qy), 0.0f) - rad;
}

void show(HINSTANCE hInst, RECT rect_px, const std::string& hex_color) {
    int w = rect_px.right - rect_px.left;
    int h = rect_px.bottom - rect_px.top;
    if (w < 8 || h < 8) return;
    if (w > 600) w = 600;
    if (h > 120) h = 120;

    ensure_window(hInst);
    if (!g_hl_hwnd) return;

    uint8_t cr = 255, cg = 223, cb = 93;
    parse_hex_rgb(hex_color, cr, cg, cb);

    HDC screen = GetDC(nullptr);
    HDC mem_dc = CreateCompatibleDC(screen);

    BITMAPINFO bmi{};
    bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bmi.bmiHeader.biWidth = w;
    bmi.bmiHeader.biHeight = -h; // top-down
    bmi.bmiHeader.biPlanes = 1;
    bmi.bmiHeader.biBitCount = 32;
    bmi.bmiHeader.biCompression = BI_RGB;

    uint32_t* bits = nullptr;
    HBITMAP dib = CreateDIBSection(mem_dc, &bmi, DIB_RGB_COLORS, reinterpret_cast<void**>(&bits), nullptr, 0);
    if (dib && bits) {
        HGDIOBJ old = SelectObject(mem_dc, dib);

        float cx = w * 0.5f;
        float cy = h * 0.5f;
        float hx = w * 0.5f - 1.0f;
        float hy = h * 0.5f - 1.0f;
        float rad = (std::min)(6.0f, (std::min)(hx, hy));

        // Translucent fill (~36% alpha) + crisp 1.5px border (~85% alpha)
        for (int y = 0; y < h; ++y) {
            for (int x = 0; x < w; ++x) {
                float d = rounded_rect_sdf(x + 0.5f, y + 0.5f, cx, cy, hx, hy, rad);
                float alpha = 0.0f;
                if (d < 0.7f) {
                    // Anti-aliased outer edge
                    float cov = std::clamp(0.7f - d, 0.0f, 1.0f);
                    // Border band: [-1.5, 0]
                    float border_t = std::clamp((d + 1.6f) / 1.0f, 0.0f, 1.0f);
                    float base_a = 0.36f + (0.82f - 0.36f) * border_t;
                    alpha = base_a * cov;
                }
                uint8_t a = static_cast<uint8_t>(std::clamp(alpha * 255.0f, 0.0f, 255.0f));
                uint8_t pr = static_cast<uint8_t>((static_cast<uint32_t>(cr) * a) / 255);
                uint8_t pg = static_cast<uint8_t>((static_cast<uint32_t>(cg) * a) / 255);
                uint8_t pb = static_cast<uint8_t>((static_cast<uint32_t>(cb) * a) / 255);
                bits[y * w + x] = (static_cast<uint32_t>(a) << 24) |
                                  (static_cast<uint32_t>(pr) << 16) |
                                  (static_cast<uint32_t>(pg) << 8)  |
                                  static_cast<uint32_t>(pb);
            }
        }

        POINT pt_dst{rect_px.left, rect_px.top};
        SIZE sz_dst{w, h};
        POINT pt_src{0, 0};
        BLENDFUNCTION bf{};
        bf.BlendOp = AC_SRC_OVER;
        bf.SourceConstantAlpha = 255;
        bf.AlphaFormat = AC_SRC_ALPHA;

        UpdateLayeredWindow(g_hl_hwnd, screen, &pt_dst, &sz_dst, mem_dc, &pt_src, 0, &bf, ULW_ALPHA);
        SetWindowPos(g_hl_hwnd, HWND_TOPMOST, rect_px.left, rect_px.top, w, h,
                     SWP_NOACTIVATE | SWP_SHOWWINDOW | SWP_NOOWNERZORDER);

        SelectObject(mem_dc, old);
        DeleteObject(dib);
    }

    DeleteDC(mem_dc);
    ReleaseDC(nullptr, screen);
}

void hide() {
    if (g_hl_hwnd && IsWindow(g_hl_hwnd)) {
        ShowWindow(g_hl_hwnd, SW_HIDE);
    }
}

} // namespace highlight
