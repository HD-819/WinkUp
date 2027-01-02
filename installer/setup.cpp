#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <shlobj.h>
#include <objbase.h>
#include <commctrl.h>
#include <filesystem>
#include <fstream>
#include <string>
#include "../src/version.h"

#pragma comment(linker,"\"/manifestdependency:type='win32' name='Microsoft.Windows.Common-Controls' version='6.0.0.0' processorArchitecture='*' publicKeyToken='6595b64144ccf1df' language='*'\"")

namespace fs = std::filesystem;

constexpr int IDR_PAYLOAD     = 201;
constexpr int IDI_SETUP_ICON  = 101;

constexpr int IDC_PATH_EDIT   = 1001;
constexpr int IDC_BROWSE_BTN  = 1002;
constexpr int IDC_CHK_DESKTOP = 1003;
constexpr int IDC_CHK_START   = 1004;
constexpr int IDC_CHK_STARTUP = 1005;
constexpr int IDC_CHK_LAUNCH  = 1006;
constexpr int IDC_INSTALL_BTN = 1007;
constexpr int IDC_STATUS_LBL  = 1008;

static HWND g_editPath = nullptr;
static HWND g_chkDesktop = nullptr;
static HWND g_chkStart = nullptr;
static HWND g_chkStartup = nullptr;
static HWND g_chkLaunch = nullptr;
static HWND g_btnInstall = nullptr;
static HWND g_lblStatus = nullptr;
static HFONT g_fontTitle = nullptr;
static HFONT g_fontBody = nullptr;
static HFONT g_fontSub = nullptr;

static std::wstring get_default_install_dir() {
    wchar_t* localAppData = nullptr;
    size_t len = 0;
    std::wstring base = L"C:\\WinkUp";
    if (_wdupenv_s(&localAppData, &len, L"LOCALAPPDATA") == 0 && localAppData) {
        base = std::wstring(localAppData) + L"\\Programs\\WinkUp";
        free(localAppData);
    }
    return base;
}

static bool create_shortcut(const std::wstring& lnk_path, const std::wstring& target_exe,
                            const std::wstring& work_dir, const std::wstring& desc) {
    IShellLinkW* psl = nullptr;
    if (FAILED(CoCreateInstance(CLSID_ShellLink, nullptr, CLSCTX_INPROC_SERVER, IID_IShellLinkW, reinterpret_cast<void**>(&psl)))) {
        return false;
    }
    psl->SetPath(target_exe.c_str());
    psl->SetWorkingDirectory(work_dir.c_str());
    psl->SetDescription(desc.c_str());
    psl->SetIconLocation(target_exe.c_str(), 0);

    IPersistFile* ppf = nullptr;
    bool ok = false;
    if (SUCCEEDED(psl->QueryInterface(IID_IPersistFile, reinterpret_cast<void**>(&ppf)))) {
        ok = SUCCEEDED(ppf->Save(lnk_path.c_str(), TRUE));
        ppf->Release();
    }
    psl->Release();
    return ok;
}

static bool run_hidden_cmd(std::wstring cmd, DWORD timeout_ms = 30000) {
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESHOWWINDOW;
    si.wShowWindow = SW_HIDE;
    PROCESS_INFORMATION pi{};
    if (!CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi)) {
        return false;
    }
    WaitForSingleObject(pi.hProcess, timeout_ms);
    DWORD exit_code = 1;
    GetExitCodeProcess(pi.hProcess, &exit_code);
    CloseHandle(pi.hProcess);
    CloseHandle(pi.hThread);
    return exit_code == 0;
}

static bool do_install(HWND hwnd) {
    wchar_t path_buf[MAX_PATH] = {};
    GetWindowTextW(g_editPath, path_buf, MAX_PATH);
    std::wstring install_dir = path_buf;
    if (install_dir.empty()) {
        MessageBoxW(hwnd, L"请输入有效的安装路径。", L"WinkUp 安装程序", MB_ICONWARNING);
        return false;
    }

    EnableWindow(g_btnInstall, FALSE);
    SetWindowTextW(g_lblStatus, L"正在停止旧版本并解压程序文件...");
    UpdateWindow(hwnd);

    // 1. Stop any running WinkUp instance
    run_hidden_cmd(L"taskkill /F /IM WinkUp.exe", 5000);
    Sleep(250);

    // 2. Create install directory
    std::error_code ec;
    fs::create_directories(install_dir, ec);
    if (ec) {
        MessageBoxW(hwnd, L"无法创建目标安装目录，请更换路径重试。", L"WinkUp 安装程序", MB_ICONERROR);
        EnableWindow(g_btnInstall, TRUE);
        return false;
    }

    // 3. Dump embedded ZIP resource to temp file
    HRSRC hRes = FindResourceW(nullptr, MAKEINTRESOURCEW(IDR_PAYLOAD), RT_RCDATA);
    if (!hRes) {
        MessageBoxW(hwnd, L"安装包数据损坏（未找到内嵌载荷）。", L"WinkUp 安装程序", MB_ICONERROR);
        EnableWindow(g_btnInstall, TRUE);
        return false;
    }
    HGLOBAL hMem = LoadResource(nullptr, hRes);
    DWORD res_size = SizeofResource(nullptr, hRes);
    const void* res_ptr = hMem ? LockResource(hMem) : nullptr;
    if (!res_ptr || res_size == 0) {
        MessageBoxW(hwnd, L"无法读取安装包载荷。", L"WinkUp 安装程序", MB_ICONERROR);
        EnableWindow(g_btnInstall, TRUE);
        return false;
    }

    wchar_t temp_dir[MAX_PATH] = {};
    GetTempPathW(MAX_PATH, temp_dir);
    std::wstring zip_path = std::wstring(temp_dir) + L"WinkUp_Setup_Payload.zip";
    {
        std::ofstream out(zip_path, std::ios::binary);
        out.write(static_cast<const char*>(res_ptr), res_size);
    }

    // 4. Extract payload using Windows built-in tar.exe
    bool ok = run_hidden_cmd(L"tar -xf \"" + zip_path + L"\" -C \"" + install_dir + L"\"", 30000);
    fs::remove(zip_path, ec);

    std::wstring exe_path = install_dir + L"\\WinkUp.exe";
    if (!ok || !fs::exists(exe_path)) {
        MessageBoxW(hwnd, L"解压安装文件失败，请确认目标目录未被占用。", L"WinkUp 安装程序", MB_ICONERROR);
        EnableWindow(g_btnInstall, TRUE);
        return false;
    }

    SetWindowTextW(g_lblStatus, L"正在创建快捷方式与卸载信息...");
    UpdateWindow(hwnd);

    // 5. Create Uninstall.bat
    std::wstring uninst_bat = install_dir + L"\\Uninstall.bat";
    {
        std::ofstream u(uninst_bat);
        u << "@echo off\r\n"
          << "taskkill /F /IM WinkUp.exe >nul 2>&1\r\n"
          << "reg delete \"HKCU\\Software\\Microsoft\\Windows\\CurrentVersion\\Uninstall\\WinkUp\" /f >nul 2>&1\r\n"
          << "reg delete \"HKCU\\Software\\Microsoft\\Windows\\CurrentVersion\\Run\" /v WinkUp /f >nul 2>&1\r\n"
          << "del /f /q \"%USERPROFILE%\\Desktop\\WinkUp.lnk\" >nul 2>&1\r\n"
          << "del /f /q \"%APPDATA%\\Microsoft\\Windows\\Start Menu\\Programs\\WinkUp.lnk\" >nul 2>&1\r\n"
          << "echo WinkUp uninstalled.\r\n"
          << "timeout /t 1 /nobreak >nul\r\n"
          << "start \"\" /b cmd /c \"ping 127.0.0.1 -n 2 >nul & rmdir /s /q \\\"%~dp0\\\"\"\r\n";
    }

    // 6. Register Add/Remove Programs (HKCU - no admin required)
    HKEY hKey = nullptr;
    if (RegCreateKeyExW(HKEY_CURRENT_USER,
        L"Software\\Microsoft\\Windows\\CurrentVersion\\Uninstall\\WinkUp",
        0, nullptr, 0, KEY_WRITE, nullptr, &hKey, nullptr) == ERROR_SUCCESS) {
        auto set_str = [&](const wchar_t* name, const std::wstring& val) {
            RegSetValueExW(hKey, name, 0, REG_SZ,
                reinterpret_cast<const BYTE*>(val.c_str()),
                static_cast<DWORD>((val.size() + 1) * sizeof(wchar_t)));
        };
        set_str(L"DisplayName", L"WinkUp 全局划词翻译");
        set_str(L"DisplayVersion", WINKUP_VERSION_WSTR);
        set_str(L"Publisher", L"WinkUp");
        set_str(L"InstallLocation", install_dir);
        set_str(L"DisplayIcon", exe_path);
        set_str(L"UninstallString", L"cmd /c \"" + uninst_bat + L"\"");
        DWORD noMod = 1;
        RegSetValueExW(hKey, L"NoModify", 0, REG_DWORD, reinterpret_cast<const BYTE*>(&noMod), sizeof(noMod));
        RegSetValueExW(hKey, L"NoRepair", 0, REG_DWORD, reinterpret_cast<const BYTE*>(&noMod), sizeof(noMod));
        RegCloseKey(hKey);
    }

    // 7. Shortcuts
    if (SendMessageW(g_chkDesktop, BM_GETCHECK, 0, 0) == BST_CHECKED) {
        wchar_t desktop[MAX_PATH] = {};
        if (SUCCEEDED(SHGetFolderPathW(nullptr, CSIDL_DESKTOPDIRECTORY, nullptr, 0, desktop))) {
            create_shortcut(std::wstring(desktop) + L"\\WinkUp.lnk", exe_path, install_dir, L"WinkUp 全局划词翻译");
        }
    }
    if (SendMessageW(g_chkStart, BM_GETCHECK, 0, 0) == BST_CHECKED) {
        wchar_t start_menu[MAX_PATH] = {};
        if (SUCCEEDED(SHGetFolderPathW(nullptr, CSIDL_PROGRAMS, nullptr, 0, start_menu))) {
            create_shortcut(std::wstring(start_menu) + L"\\WinkUp.lnk", exe_path, install_dir, L"WinkUp 全局划词翻译");
        }
    }

    // 8. Auto-start registry key (optional)
    if (SendMessageW(g_chkStartup, BM_GETCHECK, 0, 0) == BST_CHECKED) {
        HKEY hRun = nullptr;
        if (RegOpenKeyExW(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\Run", 0, KEY_WRITE, &hRun) == ERROR_SUCCESS) {
            std::wstring val = L"\"" + exe_path + L"\"";
            RegSetValueExW(hRun, L"WinkUp", 0, REG_SZ,
                reinterpret_cast<const BYTE*>(val.c_str()),
                static_cast<DWORD>((val.size() + 1) * sizeof(wchar_t)));
            RegCloseKey(hRun);
        }
    }

    SetWindowTextW(g_lblStatus, L"安装完成！");

    // 9. Launch WinkUp with --first-run to trigger the Region/Provider picker & 5-step guide
    if (SendMessageW(g_chkLaunch, BM_GETCHECK, 0, 0) == BST_CHECKED) {
        ShellExecuteW(nullptr, L"open", exe_path.c_str(), L"--first-run", install_dir.c_str(), SW_SHOWNORMAL);
    } else {
        MessageBoxW(hwnd, L"WinkUp 已安装完成！", L"WinkUp 安装程序", MB_ICONINFORMATION);
    }

    PostQuitMessage(0);
    return true;
}

static LRESULT CALLBACK setup_wnd_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
        case WM_CREATE: {
            UINT dpi = GetDpiForWindow(hwnd);
            auto S = [&](int v) { return MulDiv(v, static_cast<int>(dpi), 96); };

            g_fontTitle = CreateFontW(-S(20), 0, 0, 0, FW_SEMIBOLD, FALSE, FALSE, FALSE,
                DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH, L"Segoe UI");
            g_fontBody = CreateFontW(-S(14), 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
                DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH, L"Segoe UI");
            g_fontSub = CreateFontW(-S(12), 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
                DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH, L"Segoe UI");

            auto make = [&](const wchar_t* cls, const wchar_t* txt, DWORD style, int x, int y, int w, int h, int id, HFONT f) {
                HWND c = CreateWindowExW(0, cls, txt, WS_CHILD | WS_VISIBLE | style,
                    S(x), S(y), S(w), S(h), hwnd, reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)), nullptr, nullptr);
                SendMessageW(c, WM_SETFONT, reinterpret_cast<WPARAM>(f), TRUE);
                return c;
            };

            make(L"STATIC", L"WinkUp " WINKUP_VERSION_WSTR L" 安装向导", 0, 24, 18, 360, 28, 0, g_fontTitle);
            make(L"STATIC", L"全局划词翻译工具 · 轻量化架构，极低内存占用", 0, 24, 50, 420, 20, 0, g_fontSub);

            make(L"STATIC", L"安装位置：", 0, 24, 84, 100, 20, 0, g_fontBody);
            g_editPath = CreateWindowExW(WS_EX_CLIENTEDGE, L"EDIT", get_default_install_dir().c_str(),
                WS_CHILD | WS_VISIBLE | ES_AUTOHSCROLL,
                S(24), S(108), S(338), S(28), hwnd, reinterpret_cast<HMENU>(IDC_PATH_EDIT), nullptr, nullptr);
            SendMessageW(g_editPath, WM_SETFONT, reinterpret_cast<WPARAM>(g_fontBody), TRUE);

            make(L"BUTTON", L"浏览...", BS_PUSHBUTTON, 370, 107, 74, 30, IDC_BROWSE_BTN, g_fontBody);

            g_chkDesktop = make(L"BUTTON", L"创建桌面快捷方式", BS_AUTOCHECKBOX, 24, 152, 200, 24, IDC_CHK_DESKTOP, g_fontBody);
            g_chkStart   = make(L"BUTTON", L"创建开始菜单快捷方式", BS_AUTOCHECKBOX, 240, 152, 200, 24, IDC_CHK_START, g_fontBody);
            g_chkStartup = make(L"BUTTON", L"开机自动启动 WinkUp", BS_AUTOCHECKBOX, 24, 182, 200, 24, IDC_CHK_STARTUP, g_fontBody);
            g_chkLaunch  = make(L"BUTTON", L"安装后立即启动并打开首次引导", BS_AUTOCHECKBOX, 24, 212, 300, 24, IDC_CHK_LAUNCH, g_fontBody);

            SendMessageW(g_chkDesktop, BM_SETCHECK, BST_CHECKED, 0);
            SendMessageW(g_chkStart, BM_SETCHECK, BST_CHECKED, 0);
            SendMessageW(g_chkLaunch, BM_SETCHECK, BST_CHECKED, 0);

            g_lblStatus = make(L"STATIC", L"点击「立即安装」开始部署（无需管理员权限）", 0, 24, 256, 300, 22, IDC_STATUS_LBL, g_fontSub);
            g_btnInstall = make(L"BUTTON", L"立即安装", BS_DEFPUSHBUTTON, 336, 248, 108, 34, IDC_INSTALL_BTN, g_fontBody);
            return 0;
        }
        case WM_CTLCOLORSTATIC: {
            HDC hdc = reinterpret_cast<HDC>(wp);
            SetBkMode(hdc, TRANSPARENT);
            return reinterpret_cast<LRESULT>(GetSysColorBrush(COLOR_WINDOW));
        }
        case WM_COMMAND:
            if (LOWORD(wp) == IDC_BROWSE_BTN) {
                BROWSEINFOW bi{};
                bi.hwndOwner = hwnd;
                bi.lpszTitle = L"选择 WinkUp 安装目录";
                bi.ulFlags = BIF_RETURNONLYFSDIRS | BIF_NEWDIALOGSTYLE;
                PIDLIST_ABSOLUTE pidl = SHBrowseForFolderW(&bi);
                if (pidl) {
                    wchar_t dir[MAX_PATH] = {};
                    if (SHGetPathFromIDListW(pidl, dir)) {
                        std::wstring p = dir;
                        if (p.find(L"WinkUp") == std::wstring::npos) p += L"\\WinkUp";
                        SetWindowTextW(g_editPath, p.c_str());
                    }
                    CoTaskMemFree(pidl);
                }
            } else if (LOWORD(wp) == IDC_INSTALL_BTN) {
                do_install(hwnd);
            }
            return 0;
        case WM_DESTROY:
            if (g_fontTitle) DeleteObject(g_fontTitle);
            if (g_fontBody) DeleteObject(g_fontBody);
            if (g_fontSub) DeleteObject(g_fontSub);
            PostQuitMessage(0);
            return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

int WINAPI wWinMain(HINSTANCE hInst, HINSTANCE, PWSTR, int) {
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);

    INITCOMMONCONTROLSEX icc{sizeof(icc), ICC_STANDARD_CLASSES};
    InitCommonControlsEx(&icc);

    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = setup_wnd_proc;
    wc.hInstance = hInst;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.hbrBackground = GetSysColorBrush(COLOR_WINDOW);
    wc.hIcon = LoadIconW(hInst, MAKEINTRESOURCEW(IDI_SETUP_ICON));
    wc.hIconSm = wc.hIcon;
    wc.lpszClassName = L"WinkUpSetupWndClass";
    RegisterClassExW(&wc);

    HDC screen = GetDC(nullptr);
    int dpi = GetDeviceCaps(screen, LOGPIXELSX);
    ReleaseDC(nullptr, screen);
    int w = MulDiv(476, dpi, 96);
    int h = MulDiv(334, dpi, 96);
    int x = (GetSystemMetrics(SM_CXSCREEN) - w) / 2;
    int y = (GetSystemMetrics(SM_CYSCREEN) - h) / 2;

    HWND hwnd = CreateWindowExW(
        0, L"WinkUpSetupWndClass", L"WinkUp " WINKUP_VERSION_WSTR L" 安装程序",
        WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX,
        x, y, w, h, nullptr, nullptr, hInst, nullptr);

    ShowWindow(hwnd, SW_SHOW);
    UpdateWindow(hwnd);

    MSG msg{};
    while (GetMessageW(&msg, nullptr, 0, 0)) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }

    CoUninitialize();
    return 0;
}
