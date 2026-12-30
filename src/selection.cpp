#include "selection.h"
#include "utf_util.h"
#include <uiautomation.h>
#include <psapi.h>
#include <wrl/client.h>
#include <thread>
#include <chrono>
#include <utility>
#include <cstdint>

using Microsoft::WRL::ComPtr;

namespace selection {

bool is_text_cursor() {
    CURSORINFO ci{};
    ci.cbSize = sizeof(ci);
    if (!GetCursorInfo(&ci) || (ci.flags & CURSOR_SHOWING) == 0 || !ci.hCursor) return false;
    static HCURSOR hIBeam = LoadCursorW(nullptr, IDC_IBEAM);
    return ci.hCursor == hIBeam;
}

bool is_non_text_action_cursor() {
    CURSORINFO ci{};
    ci.cbSize = sizeof(ci);
    if (!GetCursorInfo(&ci) || (ci.flags & CURSOR_SHOWING) == 0 || !ci.hCursor) return false;
    static HCURSOR hHand     = LoadCursorW(nullptr, IDC_HAND);
    static HCURSOR hSizeAll  = LoadCursorW(nullptr, IDC_SIZEALL);
    static HCURSOR hSizeNS   = LoadCursorW(nullptr, IDC_SIZENS);
    static HCURSOR hSizeWE   = LoadCursorW(nullptr, IDC_SIZEWE);
    static HCURSOR hSizeNWSE = LoadCursorW(nullptr, IDC_SIZENWSE);
    static HCURSOR hSizeNESW = LoadCursorW(nullptr, IDC_SIZENESW);
    static HCURSOR hCross    = LoadCursorW(nullptr, IDC_CROSS);
    static HCURSOR hNo       = LoadCursorW(nullptr, IDC_NO);
    static HCURSOR hWait     = LoadCursorW(nullptr, IDC_WAIT);
    static HCURSOR hAppStart = LoadCursorW(nullptr, IDC_APPSTARTING);
    HCURSOR c = ci.hCursor;
    return c == hHand || c == hSizeAll || c == hSizeNS || c == hSizeWE ||
           c == hSizeNWSE || c == hSizeNESW || c == hCross || c == hNo ||
           c == hWait || c == hAppStart;
}

static bool is_non_text_uia_control(POINT pt) {
    ComPtr<IUIAutomation> uia;
    if (FAILED(CoCreateInstance(CLSID_CUIAutomation, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&uia))) || !uia) {
        return false;
    }
    ComPtr<IUIAutomationElement> elem;
    if (FAILED(uia->ElementFromPoint(pt, &elem)) || !elem) return false;
    // If the element explicitly supports TextPattern, treat it as text-capable
    ComPtr<IUIAutomationTextPattern> tp;
    if (SUCCEEDED(elem->GetCurrentPatternAs(UIA_TextPatternId, IID_PPV_ARGS(&tp))) && tp) {
        return false;
    }
    CONTROLTYPEID ct = 0;
    if (FAILED(elem->get_CurrentControlType(&ct))) return false;
    switch (ct) {
        case UIA_ButtonControlTypeId:
        case UIA_SplitButtonControlTypeId:
        case UIA_SliderControlTypeId:
        case UIA_ThumbControlTypeId:
        case UIA_ScrollBarControlTypeId:
        case UIA_ImageControlTypeId:
        case UIA_MenuItemControlTypeId:
        case UIA_TabItemControlTypeId:
        case UIA_TitleBarControlTypeId:
        case UIA_CheckBoxControlTypeId:
        case UIA_RadioButtonControlTypeId:
        case UIA_ComboBoxControlTypeId:
        case UIA_ToolBarControlTypeId:
            return true;
        default:
            return false;
    }
}

std::string get_foreground_process_name() {
    HWND fg = GetForegroundWindow();
    if (!fg) return {};
    DWORD pid = 0;
    GetWindowThreadProcessId(fg, &pid);
    if (!pid) return {};

    HANDLE hProc = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!hProc) return {};

    wchar_t path[MAX_PATH] = {};
    DWORD sz = MAX_PATH;
    std::string name;
    if (QueryFullProcessImageNameW(hProc, 0, path, &sz)) {
        std::filesystem::path p(path);
        name = utf::to_utf8(p.filename().wstring());
    }
    CloseHandle(hProc);
    return name;
}

bool is_foreground_blacklisted(const std::vector<std::string>& blacklist) {
    if (blacklist.empty()) return false;
    std::string proc = utf::to_lower(get_foreground_process_name());
    if (proc.empty()) return false;
    for (const auto& item : blacklist) {
        if (utf::to_lower(utf::trim(item)) == proc) return true;
    }
    return false;
}

static std::string try_uia_selection(POINT cursor_pt, bool allow_word_at_cursor) {
    ComPtr<IUIAutomation> uia;
    if (FAILED(CoCreateInstance(CLSID_CUIAutomation, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&uia))) || !uia) {
        return {};
    }

    auto read_selected_from_element = [](IUIAutomationElement* elem) -> std::string {
        if (!elem) return {};
        ComPtr<IUIAutomationTextPattern> tp;
        if (SUCCEEDED(elem->GetCurrentPatternAs(UIA_TextPatternId, IID_PPV_ARGS(&tp))) && tp) {
            ComPtr<IUIAutomationTextRangeArray> sel;
            if (SUCCEEDED(tp->GetSelection(&sel)) && sel) {
                int len = 0;
                if (SUCCEEDED(sel->get_Length(&len)) && len > 0) {
                    ComPtr<IUIAutomationTextRange> range;
                    if (SUCCEEDED(sel->GetElement(0, &range)) && range) {
                        BSTR bstr = nullptr;
                        if (SUCCEEDED(range->GetText(2000, &bstr)) && bstr) {
                            std::wstring ws(bstr, SysStringLen(bstr));
                            SysFreeString(bstr);
                            std::string out = utf::trim(utf::to_utf8(ws));
                            if (!out.empty()) return out;
                        }
                    }
                }
            }
        }
        return {};
    };

    // 1. Focused element selection
    ComPtr<IUIAutomationElement> focused;
    if (SUCCEEDED(uia->GetFocusedElement(&focused)) && focused) {
        std::string text = read_selected_from_element(focused.Get());
        if (!text.empty()) return text;
    }

    // 2. Element under cursor (selection or word-at-point)
    ComPtr<IUIAutomationElement> pt_elem;
    if (SUCCEEDED(uia->ElementFromPoint(cursor_pt, &pt_elem)) && pt_elem) {
        std::string text = read_selected_from_element(pt_elem.Get());
        if (!text.empty()) return text;

        if (allow_word_at_cursor) {
            ComPtr<IUIAutomationTextPattern> tp;
            if (SUCCEEDED(pt_elem->GetCurrentPatternAs(UIA_TextPatternId, IID_PPV_ARGS(&tp))) && tp) {
                ComPtr<IUIAutomationTextRange> range;
                if (SUCCEEDED(tp->RangeFromPoint(cursor_pt, &range)) && range) {
                    if (SUCCEEDED(range->ExpandToEnclosingUnit(TextUnit_Word))) {
                        BSTR bstr = nullptr;
                        if (SUCCEEDED(range->GetText(80, &bstr)) && bstr) {
                            std::wstring ws(bstr, SysStringLen(bstr));
                            SysFreeString(bstr);
                            std::string word = utf::trim(utf::to_utf8(ws));
                            if (!word.empty() && word.size() <= 45) return word;
                        }
                    }
                }
            }
        }
    }
    return {};
}

static bool open_clipboard_retry(int retries = 10, int delay_ms = 5) {
    for (int i = 0; i < retries; ++i) {
        if (OpenClipboard(nullptr)) return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(delay_ms));
    }
    return false;
}

static bool is_non_hglobal_clipboard_format(UINT fmt) {
    switch (fmt) {
        case CF_BITMAP:
        case CF_ENHMETAFILE:
        case CF_METAFILEPICT:
        case CF_PALETTE:
        case CF_OWNERDISPLAY:
        case CF_DSPBITMAP:
        case CF_DSPENHMETAFILE:
        case CF_DSPMETAFILEPICT:
            return true;
        default:
            return false;
    }
}

struct ClipboardBackup {
    std::vector<std::pair<UINT, std::vector<uint8_t>>> entries;
    bool captured = false;
    bool was_empty = true;

    void save() {
        entries.clear();
        captured = false;
        was_empty = true;
        if (!open_clipboard_retry()) return;

        captured = true;
        UINT fmt = 0;
        constexpr SIZE_T kMaxFormatBytes = 64u * 1024u * 1024u; // 64 MB cap per format
        while ((fmt = EnumClipboardFormats(fmt)) != 0) {
            was_empty = false;
            if (is_non_hglobal_clipboard_format(fmt)) continue;
            HANDLE hData = GetClipboardData(fmt);
            if (!hData) continue;
            SIZE_T sz = GlobalSize(hData);
            if (sz == 0 || sz > kMaxFormatBytes) continue;
            const void* ptr = GlobalLock(hData);
            if (ptr) {
                std::vector<uint8_t> buf(sz);
                memcpy(buf.data(), ptr, sz);
                GlobalUnlock(hData);
                entries.emplace_back(fmt, std::move(buf));
            }
        }
        CloseClipboard();
    }

    void restore() const {
        if (!captured) return;
        if (!open_clipboard_retry(12, 6)) return;

        EmptyClipboard();
        if (!was_empty) {
            for (const auto& [fmt, buf] : entries) {
                HGLOBAL hMem = GlobalAlloc(GMEM_MOVEABLE, buf.size());
                if (!hMem) continue;
                void* dst = GlobalLock(hMem);
                if (dst) {
                    memcpy(dst, buf.data(), buf.size());
                    GlobalUnlock(hMem);
                    if (!SetClipboardData(fmt, hMem)) {
                        GlobalFree(hMem);
                    }
                } else {
                    GlobalFree(hMem);
                }
            }
        }
        // Ask Windows Clipboard History not to record the restoration as a duplicate entry
        static UINT fmtExclude = RegisterClipboardFormatW(L"ExcludeClipboardContentFromMonitorProcessing");
        static UINT fmtNoHist  = RegisterClipboardFormatW(L"CanIncludeInClipboardHistory");
        auto set_dword_fmt = [](UINT f, DWORD v) {
            if (!f) return;
            HGLOBAL h = GlobalAlloc(GMEM_MOVEABLE, sizeof(DWORD));
            if (!h) return;
            void* p = GlobalLock(h);
            if (p) {
                memcpy(p, &v, sizeof(DWORD));
                GlobalUnlock(h);
                if (!SetClipboardData(f, h)) GlobalFree(h);
            } else {
                GlobalFree(h);
            }
        };
        set_dword_fmt(fmtExclude, 1);
        set_dword_fmt(fmtNoHist, 0);

        CloseClipboard();
    }
};

static bool get_clipboard_unicode(std::wstring& out) {
    if (!open_clipboard_retry(6, 4)) return false;
    bool ok = false;
    HANDLE hData = GetClipboardData(CF_UNICODETEXT);
    if (hData) {
        const wchar_t* ptr = static_cast<const wchar_t*>(GlobalLock(hData));
        if (ptr) {
            out.assign(ptr);
            ok = true;
            GlobalUnlock(hData);
        }
    }
    CloseClipboard();
    return ok;
}

static void send_ctrl_c() {
    // Release Alt/Shift if user triggered via hotkey so Ctrl+C works cleanly
    INPUT inputs[6] = {};
    int idx = 0;
    auto push_key = [&](WORD vk, DWORD flags) {
        inputs[idx].type = INPUT_KEYBOARD;
        inputs[idx].ki.wVk = vk;
        inputs[idx].ki.dwFlags = flags;
        ++idx;
    };
    if (GetAsyncKeyState(VK_MENU) & 0x8000) push_key(VK_MENU, KEYEVENTF_KEYUP);
    if (GetAsyncKeyState(VK_SHIFT) & 0x8000) push_key(VK_SHIFT, KEYEVENTF_KEYUP);

    push_key(VK_CONTROL, 0);
    push_key('C', 0);
    push_key('C', KEYEVENTF_KEYUP);
    push_key(VK_CONTROL, KEYEVENTF_KEYUP);

    SendInput(static_cast<UINT>(idx), inputs, sizeof(INPUT));
}

static std::string try_clipboard_fallback() {
    ClipboardBackup backup;
    backup.save();
    DWORD seq_before = GetClipboardSequenceNumber();

    send_ctrl_c();

    std::wstring captured;
    for (int i = 0; i < 16; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(6));
        if (GetClipboardSequenceNumber() != seq_before) {
            get_clipboard_unicode(captured);
            break;
        }
    }

    // Restore all original clipboard formats (text, images, files, rich text, or empty)
    if (GetClipboardSequenceNumber() != seq_before) {
        backup.restore();
    }

    return utf::normalize_pdf_text(utf::to_utf8(captured));
}

std::string capture_text(POINT cursor_pt, bool allow_word_at_cursor, bool allow_ctrl_c) {
    // Skip desktop / shell tray
    HWND fg = GetForegroundWindow();
    if (fg) {
        wchar_t cls[64] = {};
        GetClassNameW(fg, cls, 64);
        if (wcscmp(cls, L"Progman") == 0 || wcscmp(cls, L"WorkerW") == 0 || wcscmp(cls, L"Shell_TrayWnd") == 0) {
            return {};
        }
    }

    if (!allow_ctrl_c) {
        // Non-text context (e.g. timeline/canvas drag in video or image editors):
        // do not inject Ctrl+C; only read an existing UIA text selection silently.
        return try_uia_selection(cursor_pt, false);
    }

    // 1. Prefer safe Ctrl+C with full-format backup/restore first: guarantees exact visual selection in
    //    PDF viewers (Edge/Chrome PDFium), EPUB readers, and zoomed pages where UIA text offsets drift.
    std::string text = try_clipboard_fallback();
    if (!text.empty()) return text;

    // 2. Fallback to UI Automation (for apps blocking Ctrl+C or hovering/pointing a word with no selection)
    return try_uia_selection(cursor_pt, allow_word_at_cursor);
}

static std::string try_uia_unit_at(POINT cursor_pt, TextUnit unit, int max_chars) {
    ComPtr<IUIAutomation> uia;
    if (FAILED(CoCreateInstance(CLSID_CUIAutomation, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&uia))) || !uia) {
        return {};
    }
    ComPtr<IUIAutomationElement> pt_elem;
    if (SUCCEEDED(uia->ElementFromPoint(cursor_pt, &pt_elem)) && pt_elem) {
        ComPtr<IUIAutomationTextPattern> tp;
        if (SUCCEEDED(pt_elem->GetCurrentPatternAs(UIA_TextPatternId, IID_PPV_ARGS(&tp))) && tp) {
            ComPtr<IUIAutomationTextRange> range;
            if (SUCCEEDED(tp->RangeFromPoint(cursor_pt, &range)) && range) {
                if (SUCCEEDED(range->ExpandToEnclosingUnit(unit))) {
                    BSTR bstr = nullptr;
                    if (SUCCEEDED(range->GetText(max_chars, &bstr)) && bstr) {
                        std::wstring ws(bstr, SysStringLen(bstr));
                        SysFreeString(bstr);
                        return utf::trim(utf::to_utf8(ws));
                    }
                }
            }
        }
    }
    return {};
}

static bool looks_like_multiword_sentence(const std::string& s) {
    int spaces = 0;
    bool has_sent_punct = false;
    for (unsigned char ch : s) {
        if (ch == ' ' || ch == '\t' || ch == '\n') ++spaces;
        else if (ch == '.' || ch == '?' || ch == '!' || ch == ';' || ch == ',') has_sent_punct = true;
    }
    return spaces >= 2 || (spaces >= 1 && has_sent_punct) || s.size() > 36;
}

std::string capture_word_at(POINT cursor_pt, const std::string& mode, uint64_t click_elapsed_ms) {
    HWND fg = GetForegroundWindow();
    if (fg) {
        wchar_t cls[64] = {};
        GetClassNameW(fg, cls, 64);
        if (wcscmp(cls, L"Progman") == 0 || wcscmp(cls, L"WorkerW") == 0 || wcscmp(cls, L"Shell_TrayWnd") == 0) {
            return {};
        }
    }

    // Avoid interfering with links, resize handles, sliders, buttons, or canvas controls
    if (is_non_text_action_cursor()) {
        return {};
    }
    if (!is_text_cursor() && is_non_text_uia_control(cursor_pt)) {
        return {};
    }

    // Release both left and right Ctrl keys cleanly so synthetic clicks are not treated as Ctrl+Click
    INPUT ups[3] = {};
    int up_cnt = 0;
    auto push_up = [&](WORD vk) {
        if (GetAsyncKeyState(vk) & 0x8000) {
            ups[up_cnt].type = INPUT_KEYBOARD;
            ups[up_cnt].ki.wVk = vk;
            ups[up_cnt].ki.dwFlags = KEYEVENTF_KEYUP;
            ++up_cnt;
        }
    };
    push_up(VK_LCONTROL);
    push_up(VK_RCONTROL);
    push_up(VK_CONTROL);
    if (up_cnt > 0) {
        SendInput(static_cast<UINT>(up_cnt), ups, sizeof(INPUT));
        std::this_thread::sleep_for(std::chrono::milliseconds(8));
    }

    const UINT dbl_ms = GetDoubleClickTime();
    const uint64_t dbl_window = (dbl_ms > 80) ? static_cast<uint64_t>(dbl_ms - 60) : 350;
    const bool within_dbl = (click_elapsed_ms > 0 && click_elapsed_ms < dbl_window);
    const bool sentence_mode = (mode == "sentence");

    // User's physical Ctrl+Click already delivered Click #1.
    // - Word mode: 1 synthetic click within double-click window completes a true DOUBLE-CLICK (single word).
    //   Sending 2 clicks within the window caused a TRIPLE-CLICK (entire sentence/paragraph).
    // - Sentence mode: 2 synthetic clicks within double-click window completes a TRIPLE-CLICK (whole sentence/paragraph).
    int num_clicks = sentence_mode ? (within_dbl ? 2 : 3) : (within_dbl ? 1 : 2);
    INPUT clicks[6] = {};
    for (int i = 0; i < num_clicks; ++i) {
        clicks[i * 2].type = INPUT_MOUSE;     clicks[i * 2].mi.dwFlags = MOUSEEVENTF_LEFTDOWN;
        clicks[i * 2 + 1].type = INPUT_MOUSE; clicks[i * 2 + 1].mi.dwFlags = MOUSEEVENTF_LEFTUP;
    }
    SendInput(static_cast<UINT>(num_clicks * 2), clicks, sizeof(INPUT));
    std::this_thread::sleep_for(std::chrono::milliseconds(48));

    std::string text = try_clipboard_fallback();

    if (!sentence_mode) {
        // Guard against apps (e.g. Microsoft Word) where Click #1 with Ctrl held already selected a full sentence:
        // narrow down to the exact word under cursor via UIA TextUnit_Word when a multi-word sentence is returned.
        if (text.empty() || looks_like_multiword_sentence(text)) {
            std::string uia_word = try_uia_unit_at(cursor_pt, TextUnit_Word, 80);
            if (!uia_word.empty() && uia_word.size() <= 45) {
                return uia_word;
            }
        }
        return text;
    }

    // Sentence mode fallback via UIA TextUnit_Paragraph if triple-click returned nothing
    if (text.empty()) {
        std::string uia_sent = try_uia_unit_at(cursor_pt, TextUnit_Paragraph, 1200);
        if (!uia_sent.empty()) return uia_sent;
    }
    return text;
}

void warm_up() {
    std::thread([]() {
        CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
        ComPtr<IUIAutomation> uia;
        if (SUCCEEDED(CoCreateInstance(CLSID_CUIAutomation, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&uia))) && uia) {
            POINT pt{};
            GetCursorPos(&pt);
            ComPtr<IUIAutomationElement> elem;
            // A single cheap query spins up UIAutomationCore and its providers ahead of the first lookup.
            uia->ElementFromPoint(pt, &elem);
        }
        CoUninitialize();
    }).detach();
}

} // namespace selection
