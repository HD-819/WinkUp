#include "ocr.h"
#include "utf_util.h"
#include <algorithm>
#include <atomic>
#include <filesystem>
#include <fstream>
#include <thread>
#include <vector>

namespace fs = std::filesystem;

namespace ocr {

static fs::path addon_dir() {
    return utf::data_dir() / L"addons" / L"ocr";
}

static fs::path runner_script_path() {
    return addon_dir() / L"winkup_ocr.ps1";
}

bool is_installed() {
    return fs::exists(runner_script_path());
}

bool install_pack(std::string& status_out) {
    std::error_code ec;
    fs::create_directories(addon_dir(), ec);
    if (ec) {
        status_out = "无法创建拓展包目录";
        return false;
    }

    // Local Windows 10/11 WinRT Neural OCR bridge v2 (100% offline, zero cloud upload)
    // Features: auto dark-mode invert, 2.5x-3x HighQualityBicubic upscale, 28px white padding,
    // explicit zh-Hans + en bilingual recognition & CJK space cleanup.
    const char* ps_code = R"PS(
# WINKUP_OCR_V2
param([Parameter(Mandatory=$true)][string]$ImagePath)
$ErrorActionPreference = 'Stop'
[Console]::OutputEncoding = [System.Text.Encoding]::UTF8

Add-Type -AssemblyName System.Drawing
Add-Type -AssemblyName System.Runtime.WindowsRuntime

$asTaskGeneric = ([System.WindowsRuntimeSystemExtensions].GetMethods() | Where-Object {
    $_.Name -eq 'AsTask' -and $_.GetParameters().Count -eq 1 -and
    $_.GetParameters()[0].ParameterType.Name -eq 'IAsyncOperation`1'
})[0]

function Await($WinRtTask, $ResultType) {
    $asTask = $asTaskGeneric.MakeGenericMethod($ResultType)
    $netTask = $asTask.Invoke($null, @($WinRtTask))
    $netTask.Wait(-1) | Out-Null
    $netTask.Result
}

# 1. Preprocess image: upscale small crops + auto-invert dark themes + white margin padding
$prepPath = [System.IO.Path]::ChangeExtension($ImagePath, ".prep.png")
$srcBmp = [System.Drawing.Bitmap]::FromFile($ImagePath)
try {
    $w = $srcBmp.Width
    $h = $srcBmp.Height
    # Sample average luminance to detect dark-mode screenshots
    $sumLuma = 0.0
    $samples = 0
    $stepX = [Math]::Max(1, [int]($w / 24))
    $stepY = [Math]::Max(1, [int]($h / 24))
    for ($yy = 0; $yy -lt $h; $yy += $stepY) {
        for ($xx = 0; $xx -lt $w; $xx += $stepX) {
            $px = $srcBmp.GetPixel($xx, $yy)
            $sumLuma += (0.299 * $px.R + 0.587 * $px.G + 0.114 * $px.B)
            $samples++
        }
    }
    $avgLuma = if ($samples -gt 0) { $sumLuma / $samples } else { 255.0 }
    $isDark = ($avgLuma -lt 115.0)

    # Upscale small/normal screen text 2.5x~3x so WinRT OCR reads tiny fonts accurately
    $scale = 3.0
    if ([Math]::Max($w, $h) -gt 1100) { $scale = 2.0 }
    if ([Math]::Max($w, $h) -gt 1800) { $scale = 1.4 }
    $nw = [Math]::Min(3200, [int]([Math]::Round($w * $scale)))
    $nh = [Math]::Min(3200, [int]([Math]::Round($h * $scale)))
    $pad = 28

    $dstBmp = New-Object System.Drawing.Bitmap(($nw + $pad * 2), ($nh + $pad * 2), [System.Drawing.Imaging.PixelFormat]::Format24bppRgb)
    $g = [System.Drawing.Graphics]::FromImage($dstBmp)
    try {
        $g.Clear([System.Drawing.Color]::White)
        $g.InterpolationMode = [System.Drawing.Drawing2D.InterpolationMode]::HighQualityBicubic
        $g.SmoothingMode = [System.Drawing.Drawing2D.SmoothingMode]::HighQuality
        $g.PixelOffsetMode = [System.Drawing.Drawing2D.PixelOffsetMode]::HighQuality
        $g.CompositingQuality = [System.Drawing.Drawing2D.CompositingQuality]::HighQuality

        $attrs = New-Object System.Drawing.Imaging.ImageAttributes
        if ($isDark) {
            # Invert dark background -> white background with crisp dark text
            $cm = New-Object System.Drawing.Imaging.ColorMatrix (, @(
                [float[]]@(-1,  0,  0, 0, 0),
                [float[]]@( 0, -1,  0, 0, 0),
                [float[]]@( 0,  0, -1, 0, 0),
                [float[]]@( 0,  0,  0, 1, 0),
                [float[]]@( 1,  1,  1, 0, 1)
            ))
            $attrs.SetColorMatrix($cm)
        }
        $destRect = New-Object System.Drawing.Rectangle($pad, $pad, $nw, $nh)
        $g.DrawImage($srcBmp, $destRect, 0, 0, $w, $h, [System.Drawing.GraphicsUnit]::Pixel, $attrs)
        $attrs.Dispose()
    } finally {
        $g.Dispose()
    }
    $dstBmp.Save($prepPath, [System.Drawing.Imaging.ImageFormat]::Png)
    $dstBmp.Dispose()
} finally {
    $srcBmp.Dispose()
}

try {
    [Windows.Storage.StorageFile, Windows.Storage, ContentType=WindowsRuntime] | Out-Null
    [Windows.Graphics.Imaging.BitmapDecoder, Windows.Graphics.Imaging, ContentType=WindowsRuntime] | Out-Null
    [Windows.Graphics.Imaging.SoftwareBitmap, Windows.Graphics.Imaging, ContentType=WindowsRuntime] | Out-Null
    [Windows.Media.Ocr.OcrEngine, Windows.Foundation, ContentType=WindowsRuntime] | Out-Null
    [Windows.Media.Ocr.OcrResult, Windows.Foundation, ContentType=WindowsRuntime] | Out-Null

    $file = Await ([Windows.Storage.StorageFile]::GetFileFromPathAsync($prepPath)) ([Windows.Storage.StorageFile])
    $stream = Await ($file.OpenAsync([Windows.Storage.FileAccessMode]::Read)) ([Windows.Storage.Streams.IRandomAccessStream])
    $decoder = Await ([Windows.Graphics.Imaging.BitmapDecoder]::CreateAsync($stream)) ([Windows.Graphics.Imaging.BitmapDecoder])
    $bitmap = Await ($decoder.GetSoftwareBitmapAsync()) ([Windows.Graphics.Imaging.SoftwareBitmap])

    $langs = [Windows.Media.Ocr.OcrEngine]::AvailableRecognizerLanguages
    $zhLang = $langs | Where-Object { $_.LanguageTag -like 'zh-Hans*' } | Select-Object -First 1
    if (-not $zhLang) { $zhLang = $langs | Where-Object { $_.LanguageTag -like 'zh*' } | Select-Object -First 1 }
    $enLang = $langs | Where-Object { $_.LanguageTag -like 'en*' } | Select-Object -First 1

    function Run-Ocr($langObj) {
        if (-not $langObj) { return "" }
        $eng = [Windows.Media.Ocr.OcrEngine]::TryCreateFromLanguage($langObj)
        if (-not $eng) { return "" }
        $r = Await ($eng.RecognizeAsync($bitmap)) ([Windows.Media.Ocr.OcrResult])
        $ls = @()
        foreach ($ln in $r.Lines) { if ($ln.Text) { $ls += $ln.Text } }
        return ($ls -join "`n")
    }

    $zhText = Run-Ocr $zhLang
    $finalText = $zhText

    # Check if zh-Hans engine found CJK characters; if purely Latin/empty, cross-check with en engine
    $hasCjk = ($zhText -match '[\u4e00-\u9fff]')
    if (-not $hasCjk -and $enLang) {
        $enText = Run-Ocr $enLang
        if ($enText.Trim().Length -ge $zhText.Trim().Length) {
            $finalText = $enText
        }
    }
    if (-not $finalText -and -not $zhLang -and -not $enLang) {
        $eng = [Windows.Media.Ocr.OcrEngine]::TryCreateFromUserProfileLanguages()
        if (-not $eng -and $langs.Count -gt 0) { $eng = [Windows.Media.Ocr.OcrEngine]::TryCreateFromLanguage($langs[0]) }
        if (-not $eng) { throw "NO_OCR_LANG" }
        $r = Await ($eng.RecognizeAsync($bitmap)) ([Windows.Media.Ocr.OcrResult])
        $ls = @()
        foreach ($ln in $r.Lines) { if ($ln.Text) { $ls += $ln.Text } }
        $finalText = ($ls -join "`n")
    }

    # Remove artificial spaces that Windows zh-Hans OCR inserts between adjacent CJK characters
    if ($finalText -match '[\u4e00-\u9fff]') {
        $finalText = [regex]::Replace($finalText, '(?<=[\u4e00-\u9fff\u3000-\u303f\uff00-\uffef])[ \t]+(?=[\u4e00-\u9fff\u3000-\u303f\uff00-\uffef])', '')
    }

    [Console]::Out.Write($finalText.Trim())
    $stream.Dispose()
} finally {
    if (Test-Path $prepPath) { Remove-Item -Force $prepPath -ErrorAction SilentlyContinue }
}
)PS";

    std::ofstream out(runner_script_path(), std::ios::binary);
    if (!out.is_open()) {
        status_out = "写入 OCR 拓展包失败";
        return false;
    }
    out << ps_code;
    out.close();

    status_out = "已安装（本地离线 WinRT 轻量 OCR 引擎）";
    return true;
}

bool uninstall_pack() {
    std::error_code ec;
    fs::remove_all(addon_dir(), ec);
    return !fs::exists(runner_script_path());
}

static bool save_crop_bmp24(HBITMAP src_bmp, int x, int y, int w, int h, const std::wstring& out_path) {
    if (!src_bmp || w <= 4 || h <= 4) return false;
    HDC screen = GetDC(nullptr);
    HDC src_dc = CreateCompatibleDC(screen);
    HDC dst_dc = CreateCompatibleDC(screen);

    BITMAPINFO bmi{};
    bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bmi.bmiHeader.biWidth = w;
    bmi.bmiHeader.biHeight = h; // bottom-up standard BMP
    bmi.bmiHeader.biPlanes = 1;
    bmi.bmiHeader.biBitCount = 24;
    bmi.bmiHeader.biCompression = BI_RGB;

    void* bits = nullptr;
    HBITMAP crop_bmp = CreateDIBSection(dst_dc, &bmi, DIB_RGB_COLORS, &bits, nullptr, 0);
    bool ok = false;
    if (crop_bmp && bits) {
        HGDIOBJ old_src = SelectObject(src_dc, src_bmp);
        HGDIOBJ old_dst = SelectObject(dst_dc, crop_bmp);
        BitBlt(dst_dc, 0, 0, w, h, src_dc, x, y, SRCCOPY);
        SelectObject(src_dc, old_src);
        SelectObject(dst_dc, old_dst);

        DWORD stride = ((w * 3 + 3) & ~3);
        DWORD img_size = stride * h;
        BITMAPFILEHEADER bfh{};
        bfh.bfType = 0x4D42; // 'BM'
        bfh.bfOffBits = sizeof(BITMAPFILEHEADER) + sizeof(BITMAPINFOHEADER);
        bfh.bfSize = bfh.bfOffBits + img_size;
        bmi.bmiHeader.biSizeImage = img_size;

        std::ofstream f(out_path, std::ios::binary);
        if (f.is_open()) {
            f.write(reinterpret_cast<const char*>(&bfh), sizeof(bfh));
            f.write(reinterpret_cast<const char*>(&bmi.bmiHeader), sizeof(BITMAPINFOHEADER));
            f.write(static_cast<const char*>(bits), img_size);
            ok = f.good();
        }
    }
    if (crop_bmp) DeleteObject(crop_bmp);
    DeleteDC(dst_dc);
    DeleteDC(src_dc);
    ReleaseDC(nullptr, screen);
    return ok;
}

static std::string run_local_ocr_on_file(const std::wstring& img_path, std::string& err_out) {
    if (!is_installed()) {
        err_out = "尚未安装「本地轻量 OCR 拓展包」，请前往下载中心 -> 可选功能一键安装";
        return {};
    }
    // Auto-upgrade legacy v1 OCR script silently when detected
    {
        std::ifstream chk(runner_script_path(), std::ios::binary);
        std::string head(64, '\0');
        chk.read(head.data(), 64);
        if (head.find("WINKUP_OCR_V2") == std::string::npos) {
            std::string dummy;
            install_pack(dummy);
        }
    }

    SECURITY_ATTRIBUTES sa{};
    sa.nLength = sizeof(sa);
    sa.bInheritHandle = TRUE;
    HANDLE hRead = nullptr, hWrite = nullptr;
    if (!CreatePipe(&hRead, &hWrite, &sa, 0)) {
        err_out = "无法启动 OCR 管道";
        return {};
    }
    SetHandleInformation(hRead, HANDLE_FLAG_INHERIT, 0);

    std::wstring cmd = L"powershell.exe -NoProfile -NonInteractive -ExecutionPolicy Bypass -File \""
        + runner_script_path().wstring() + L"\" -ImagePath \"" + img_path + L"\"";

    STARTUPINFOW si{};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESHOWWINDOW | STARTF_USESTDHANDLES;
    si.wShowWindow = SW_HIDE;
    si.hStdOutput = hWrite;
    si.hStdError = hWrite;

    PROCESS_INFORMATION pi{};
    if (!CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi)) {
        CloseHandle(hRead);
        CloseHandle(hWrite);
        err_out = "启动本地 OCR 引擎失败";
        return {};
    }
    CloseHandle(hWrite);

    std::string output;
    char buf[4096];
    DWORD bytes = 0;
    while (ReadFile(hRead, buf, sizeof(buf), &bytes, nullptr) && bytes > 0) {
        output.append(buf, bytes);
    }
    WaitForSingleObject(pi.hProcess, 15000);
    DWORD code = 0;
    GetExitCodeProcess(pi.hProcess, &code);
    CloseHandle(pi.hProcess);
    CloseHandle(pi.hThread);
    CloseHandle(hRead);

    std::string trimmed = utf::trim(output);
    if (code != 0) {
        if (trimmed.find("NO_OCR_LANG") != std::string::npos) {
            err_out = "系统未安装 OCR 语言包，请在 Windows 语言设置中添加英文/中文包";
        } else {
            err_out = "本地 OCR 识别失败";
        }
        return {};
    }
    if (trimmed.empty()) {
        err_out = "选区内未识别到清晰文字";
        return {};
    }
    return trimmed;
}

// ===== Fullscreen Dimmed Snipping Overlay =====
struct SnipState {
    HWND hwnd = nullptr;
    HBITMAP screen_bmp = nullptr;
    HBITMAP dim_bmp = nullptr;
    int vx = 0, vy = 0, vw = 0, vh = 0;
    bool dragging = false;
    POINT start_pt{0, 0};
    POINT cur_pt{0, 0};
    std::function<void(std::string, POINT, std::string)> callback;
    std::function<void(POINT)> on_start;
};

static std::atomic<bool> g_snipping{false};
static SnipState* g_snip = nullptr;

bool is_snipping() {
    return g_snipping.load();
}

static void cleanup_snip() {
    if (!g_snip) return;
    if (g_snip->screen_bmp) DeleteObject(g_snip->screen_bmp);
    if (g_snip->dim_bmp) DeleteObject(g_snip->dim_bmp);
    delete g_snip;
    g_snip = nullptr;
    g_snipping.store(false);
}

static HBITMAP build_dimmed_copy(HBITMAP src, int w, int h) {
    HDC screen = GetDC(nullptr);
    HDC src_dc = CreateCompatibleDC(screen);
    HDC dst_dc = CreateCompatibleDC(screen);
    HDC blk_dc = CreateCompatibleDC(screen);

    HBITMAP dst = CreateCompatibleBitmap(screen, w, h);
    HBITMAP blk = CreateCompatibleBitmap(screen, 1, 1);

    HGDIOBJ o1 = SelectObject(src_dc, src);
    HGDIOBJ o2 = SelectObject(dst_dc, dst);
    HGDIOBJ o3 = SelectObject(blk_dc, blk);

    BitBlt(dst_dc, 0, 0, w, h, src_dc, 0, 0, SRCCOPY);
    RECT r1{0, 0, 1, 1};
    FillRect(blk_dc, &r1, static_cast<HBRUSH>(GetStockObject(BLACK_BRUSH)));

    BLENDFUNCTION bf{};
    bf.BlendOp = AC_SRC_OVER;
    bf.SourceConstantAlpha = 118; // ~46% dim scrim
    AlphaBlend(dst_dc, 0, 0, w, h, blk_dc, 0, 0, 1, 1, bf);

    SelectObject(src_dc, o1);
    SelectObject(dst_dc, o2);
    SelectObject(blk_dc, o3);
    DeleteObject(blk);
    DeleteDC(blk_dc);
    DeleteDC(dst_dc);
    DeleteDC(src_dc);
    ReleaseDC(nullptr, screen);
    return dst;
}

static LRESULT CALLBACK snip_wnd_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
        case WM_ERASEBKGND:
            return 1;
        case WM_PAINT: {
            PAINTSTRUCT ps{};
            HDC hdc = BeginPaint(hwnd, &ps);
            if (g_snip && g_snip->dim_bmp && g_snip->screen_bmp) {
                HDC mem = CreateCompatibleDC(hdc);
                HBITMAP back = CreateCompatibleBitmap(hdc, g_snip->vw, g_snip->vh);
                HGDIOBJ old_back = SelectObject(mem, back);

                // 1. Draw dimmed desktop
                HDC src = CreateCompatibleDC(hdc);
                HGDIOBJ old_src = SelectObject(src, g_snip->dim_bmp);
                BitBlt(mem, 0, 0, g_snip->vw, g_snip->vh, src, 0, 0, SRCCOPY);

                // 2. If dragging, reveal bright original pixels inside selection rect
                if (g_snip->dragging) {
                    int x1 = std::min(g_snip->start_pt.x, g_snip->cur_pt.x);
                    int y1 = std::min(g_snip->start_pt.y, g_snip->cur_pt.y);
                    int x2 = std::max(g_snip->start_pt.x, g_snip->cur_pt.x);
                    int y2 = std::max(g_snip->start_pt.y, g_snip->cur_pt.y);
                    int rw = x2 - x1;
                    int rh = y2 - y1;
                    if (rw > 2 && rh > 2) {
                        SelectObject(src, g_snip->screen_bmp);
                        BitBlt(mem, x1, y1, rw, rh, src, x1, y1, SRCCOPY);

                        HPEN pen = CreatePen(PS_SOLID, 2, RGB(10, 132, 255));
                        HGDIOBJ old_pen = SelectObject(mem, pen);
                        HGDIOBJ old_br = SelectObject(mem, GetStockObject(NULL_BRUSH));
                        Rectangle(mem, x1, y1, x2, y2);
                        SelectObject(mem, old_br);
                        SelectObject(mem, old_pen);
                        DeleteObject(pen);

                        // Size badge
                        std::wstring sz_txt = std::to_wstring(rw) + L" × " + std::to_wstring(rh);
                        SetBkMode(mem, OPAQUE);
                        SetBkColor(mem, RGB(20, 24, 32));
                        SetTextColor(mem, RGB(255, 255, 255));
                        int ty = (y1 > 28) ? (y1 - 24) : (y2 + 6);
                        TextOutW(mem, x1, ty, sz_txt.c_str(), static_cast<int>(sz_txt.size()));
                    }
                } else {
                    // Subtle top instruction pill
                    const wchar_t* tip = L"  拖动框选需要识别翻译的文字 · 右键或 Esc 取消  ";
                    SetBkMode(mem, OPAQUE);
                    SetBkColor(mem, RGB(20, 24, 32));
                    SetTextColor(mem, RGB(245, 245, 247));
                    int sx = GetSystemMetrics(SM_CXSCREEN);
                    TextOutW(mem, sx / 2 - 170, 28, tip, static_cast<int>(wcslen(tip)));
                }

                SelectObject(src, old_src);
                DeleteDC(src);

                BitBlt(hdc, 0, 0, g_snip->vw, g_snip->vh, mem, 0, 0, SRCCOPY);
                SelectObject(mem, old_back);
                DeleteObject(back);
                DeleteDC(mem);
            }
            EndPaint(hwnd, &ps);
            return 0;
        }
        case WM_LBUTTONDOWN:
            if (g_snip) {
                g_snip->dragging = true;
                g_snip->start_pt = {static_cast<short>(LOWORD(lp)), static_cast<short>(HIWORD(lp))};
                g_snip->cur_pt = g_snip->start_pt;
                SetCapture(hwnd);
                InvalidateRect(hwnd, nullptr, FALSE);
            }
            return 0;
        case WM_MOUSEMOVE:
            if (g_snip && g_snip->dragging) {
                g_snip->cur_pt = {static_cast<short>(LOWORD(lp)), static_cast<short>(HIWORD(lp))};
                InvalidateRect(hwnd, nullptr, FALSE);
            }
            return 0;
        case WM_LBUTTONUP:
            if (g_snip && g_snip->dragging) {
                ReleaseCapture();
                g_snip->dragging = false;
                int x1 = std::min(g_snip->start_pt.x, g_snip->cur_pt.x);
                int y1 = std::min(g_snip->start_pt.y, g_snip->cur_pt.y);
                int x2 = std::max(g_snip->start_pt.x, g_snip->cur_pt.x);
                int y2 = std::max(g_snip->start_pt.y, g_snip->cur_pt.y);
                int rw = x2 - x1;
                int rh = y2 - y1;
                POINT anchor{g_snip->vx + (x1 + x2) / 2, g_snip->vy + y2};
                auto cb = g_snip->callback;
                auto start_cb = g_snip->on_start;

                std::wstring crop_path;
                bool saved = false;
                if (rw >= 10 && rh >= 10) {
                    wchar_t td[MAX_PATH] = {};
                    GetTempPathW(MAX_PATH, td);
                    crop_path = std::wstring(td) + L"winkup_ocr_" + std::to_wstring(GetTickCount64()) + L".bmp";
                    saved = save_crop_bmp24(g_snip->screen_bmp, x1, y1, rw, rh, crop_path);
                }

                DestroyWindow(hwnd);
                cleanup_snip();

                if (saved && cb) {
                    if (start_cb) start_cb(anchor);
                    std::thread([crop_path, anchor, cb]() {
                        std::string err;
                        std::string text = run_local_ocr_on_file(crop_path, err);
                        std::error_code ec;
                        fs::remove(crop_path, ec);
                        cb(std::move(text), anchor, std::move(err));
                    }).detach();
                }
            }
            return 0;
        case WM_RBUTTONDOWN:
            DestroyWindow(hwnd);
            cleanup_snip();
            return 0;
        case WM_KEYDOWN:
            if (wp == VK_ESCAPE) {
                DestroyWindow(hwnd);
                cleanup_snip();
            }
            return 0;
        case WM_DESTROY:
            cleanup_snip();
            return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

bool start_snip(HINSTANCE hInst,
                std::function<void(std::string text, POINT anchor, std::string err)> on_result,
                std::function<void(POINT anchor)> on_start) {
    if (g_snipping.exchange(true)) return false;

    int vx = GetSystemMetrics(SM_XVIRTUALSCREEN);
    int vy = GetSystemMetrics(SM_YVIRTUALSCREEN);
    int vw = GetSystemMetrics(SM_CXVIRTUALSCREEN);
    int vh = GetSystemMetrics(SM_CYVIRTUALSCREEN);
    if (vw <= 0 || vh <= 0) {
        g_snipping.store(false);
        return false;
    }

    // Freeze desktop screenshot before showing overlay
    HDC screen = GetDC(nullptr);
    HDC mem = CreateCompatibleDC(screen);
    HBITMAP bmp = CreateCompatibleBitmap(screen, vw, vh);
    HGDIOBJ old = SelectObject(mem, bmp);
    BitBlt(mem, 0, 0, vw, vh, screen, vx, vy, SRCCOPY | CAPTUREBLT);
    SelectObject(mem, old);
    DeleteDC(mem);
    ReleaseDC(nullptr, screen);

    g_snip = new SnipState();
    g_snip->vx = vx; g_snip->vy = vy; g_snip->vw = vw; g_snip->vh = vh;
    g_snip->screen_bmp = bmp;
    g_snip->dim_bmp = build_dimmed_copy(bmp, vw, vh);
    g_snip->callback = std::move(on_result);
    g_snip->on_start = std::move(on_start);

    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = snip_wnd_proc;
    wc.hInstance = hInst;
    wc.hCursor = LoadCursorW(nullptr, IDC_CROSS);
    wc.lpszClassName = L"WinkUpOcrSnipOverlay";
    RegisterClassExW(&wc);

    g_snip->hwnd = CreateWindowExW(
        WS_EX_TOPMOST | WS_EX_TOOLWINDOW,
        L"WinkUpOcrSnipOverlay", L"WinkUp OCR",
        WS_POPUP | WS_VISIBLE,
        vx, vy, vw, vh,
        nullptr, nullptr, hInst, nullptr);

    if (!g_snip->hwnd) {
        cleanup_snip();
        return false;
    }

    SetForegroundWindow(g_snip->hwnd);
    SetFocus(g_snip->hwnd);
    return true;
}

} // namespace ocr
