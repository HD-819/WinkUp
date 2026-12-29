#include "selection.h"
#include "utf_util.h"
#include <uiautomation.h>
#include <psapi.h>
#include <wrl/client.h>
#include <thread>
#include <chrono>

using Microsoft::WRL::ComPtr;

namespace selection {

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

static bool get_clipboard_unicode(std::wstring& out) {
    if (!OpenClipboard(nullptr)) return false;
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

static void set_clipboard_unicode(const std::wstring& text) {
    if (!OpenClipboard(nullptr)) return;
    EmptyClipboard();
    size_t bytes = (text.size() + 1) * sizeof(wchar_t);
    HGLOBAL hMem = GlobalAlloc(GMEM_MOVEABLE, bytes);
    if (hMem) {
        void* dst = GlobalLock(hMem);
        if (dst) {
            memcpy(dst, text.c_str(), bytes);
            GlobalUnlock(hMem);
            SetClipboardData(CF_UNICODETEXT, hMem);
        }
    }
    CloseClipboard();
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
    std::wstring saved;
    bool had_text = get_clipboard_unicode(saved);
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

    // Restore user's original clipboard text if changed
    if (GetClipboardSequenceNumber() != seq_before && had_text) {
        set_clipboard_unicode(saved);
    }

    return utf::normalize_pdf_text(utf::to_utf8(captured));
}

std::string capture_text(POINT cursor_pt, bool allow_word_at_cursor) {
    // Skip desktop / shell tray
    HWND fg = GetForegroundWindow();
    if (fg) {
        wchar_t cls[64] = {};
        GetClassNameW(fg, cls, 64);
        if (wcscmp(cls, L"Progman") == 0 || wcscmp(cls, L"WorkerW") == 0 || wcscmp(cls, L"Shell_TrayWnd") == 0) {
            return {};
        }
    }

    // 1. Prefer safe Ctrl+C with backup/restore first: guarantees exact visual selection in
    //    PDF viewers (Edge/Chrome PDFium), EPUB readers, and zoomed pages where UIA text offsets drift.
    std::string text = try_clipboard_fallback();
    if (!text.empty()) return text;

    // 2. Fallback to UI Automation (for apps blocking Ctrl+C or hovering/pointing a word with no selection)
    return try_uia_selection(cursor_pt, allow_word_at_cursor);
}

std::string capture_word_at(POINT cursor_pt, RECT* out_rect, bool* out_has_rect) {
    if (out_has_rect) *out_has_rect = false;
    HWND fg = GetForegroundWindow();
    if (fg) {
        wchar_t cls[64] = {};
        GetClassNameW(fg, cls, 64);
        if (wcscmp(cls, L"Progman") == 0 || wcscmp(cls, L"WorkerW") == 0 || wcscmp(cls, L"Shell_TrayWnd") == 0) {
            return {};
        }
    }

    // 1. Try UI Automation word-at-point + bounding rectangle directly (zero interference)
    ComPtr<IUIAutomation> uia;
    if (SUCCEEDED(CoCreateInstance(CLSID_CUIAutomation, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&uia))) && uia) {
        ComPtr<IUIAutomationElement> pt_elem;
        if (SUCCEEDED(uia->ElementFromPoint(cursor_pt, &pt_elem)) && pt_elem) {
            ComPtr<IUIAutomationTextPattern> tp;
            if (SUCCEEDED(pt_elem->GetCurrentPatternAs(UIA_TextPatternId, IID_PPV_ARGS(&tp))) && tp) {
                ComPtr<IUIAutomationTextRange> range;
                if (SUCCEEDED(tp->RangeFromPoint(cursor_pt, &range)) && range) {
                    if (SUCCEEDED(range->ExpandToEnclosingUnit(TextUnit_Word))) {
                        BSTR bstr = nullptr;
                        if (SUCCEEDED(range->GetText(80, &bstr)) && bstr) {
                            std::wstring ws(bstr, SysStringLen(bstr));
                            SysFreeString(bstr);
                            std::string word = utf::normalize_pdf_text(utf::to_utf8(ws));
                            if (!word.empty() && word.size() <= 45) {
                                if (out_rect && out_has_rect) {
                                    SAFEARRAY* psa = nullptr;
                                    if (SUCCEEDED(range->GetBoundingRectangles(&psa)) && psa) {
                                        LONG lbound = 0, ubound = -1;
                                        SafeArrayGetLBound(psa, 1, &lbound);
                                        SafeArrayGetUBound(psa, 1, &ubound);
                                        if (ubound - lbound + 1 >= 4) {
                                            double* vals = nullptr;
                                            if (SUCCEEDED(SafeArrayAccessData(psa, reinterpret_cast<void**>(&vals))) && vals) {
                                                // [left, top, width, height] in screen pixels
                                                int pad = 4;
                                                out_rect->left   = static_cast<LONG>(vals[0]) - pad;
                                                out_rect->top    = static_cast<LONG>(vals[1]) - pad;
                                                out_rect->right  = static_cast<LONG>(vals[0] + vals[2]) + pad;
                                                out_rect->bottom = static_cast<LONG>(vals[1] + vals[3]) + pad;
                                                *out_has_rect = (vals[2] > 2 && vals[3] > 2);
                                                SafeArrayUnaccessData(psa);
                                            }
                                        }
                                        SafeArrayDestroy(psa);
                                    }
                                }
                                return word;
                            }
                        }
                    }
                }
            }
        }
    }

    // 2. Fast fallback for PDF viewers / web canvas / apps without UIA TextPattern:
    //    release Ctrl logically, double-click at cursor_pt to select the word, then safe Ctrl+C.
    if (GetAsyncKeyState(VK_CONTROL) & 0x8000) {
        INPUT up{};
        up.type = INPUT_KEYBOARD;
        up.ki.wVk = VK_CONTROL;
        up.ki.dwFlags = KEYEVENTF_KEYUP;
        SendInput(1, &up, sizeof(INPUT));
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }

    INPUT clicks[4] = {};
    clicks[0].type = INPUT_MOUSE; clicks[0].mi.dwFlags = MOUSEEVENTF_LEFTDOWN;
    clicks[1].type = INPUT_MOUSE; clicks[1].mi.dwFlags = MOUSEEVENTF_LEFTUP;
    clicks[2].type = INPUT_MOUSE; clicks[2].mi.dwFlags = MOUSEEVENTF_LEFTDOWN;
    clicks[3].type = INPUT_MOUSE; clicks[3].mi.dwFlags = MOUSEEVENTF_LEFTUP;
    SendInput(4, clicks, sizeof(INPUT));
    std::this_thread::sleep_for(std::chrono::milliseconds(28));

    std::string word = try_clipboard_fallback();
    if (!word.empty() && out_rect && out_has_rect) {
        // Estimate a neat pill box around cursor_pt proportional to word length
        int char_w = 10;
        int half_w = (std::min)(140, (std::max)(26, static_cast<int>(word.size() * char_w) / 2 + 6));
        int half_h = 15;
        out_rect->left   = cursor_pt.x - half_w;
        out_rect->top    = cursor_pt.y - half_h;
        out_rect->right  = cursor_pt.x + half_w;
        out_rect->bottom = cursor_pt.y + half_h;
        *out_has_rect = true;
    }
    return word;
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
