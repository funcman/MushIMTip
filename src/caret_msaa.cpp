#include "caret_msaa.h"

#include <oleacc.h>

#include "debug_log.h"

namespace mushimtip {

namespace {

// Window to query: prefer the focus window, then the caret owner.
bool QueryCaretOwner(HWND& hwnd) {
    GUITHREADINFO gti{};
    gti.cbSize = sizeof(gti);

    HWND hwndForeground = GetForegroundWindow();
    if (!hwndForeground)
        return false;
    DWORD threadId = GetWindowThreadProcessId(hwndForeground, nullptr);
    if (threadId == 0 || !GetGUIThreadInfo(threadId, &gti))
        return false;

    hwnd = gti.hwndFocus ? gti.hwndFocus : gti.hwndCaret;
    return hwnd != nullptr;
}

// Reads the caret's screen rectangle via the OBJID_CARET accessible object.
bool ReadCaretLocation(HWND hwnd, RECT& rect) {
    IAccessible* acc = nullptr;
    if (FAILED(AccessibleObjectFromWindow(hwnd, static_cast<DWORD>(OBJID_CARET),
                                          IID_IAccessible,
                                          reinterpret_cast<void**>(&acc))) ||
        !acc)
        return false;

    VARIANT vtSelf;
    vtSelf.vt   = VT_I4;
    vtSelf.lVal = CHILDID_SELF;

    long x = 0, y = 0, w = 0, h = 0;
    HRESULT hr = acc->accLocation(&x, &y, &w, &h, vtSelf);
    acc->Release();

    if (FAILED(hr) || w < 0 || h <= 0)
        return false;

    rect.left   = x;
    rect.top    = y;
    rect.right  = x + w;
    rect.bottom = y + h;
    return true;
}

// Sanity check mirroring the UIA one: reject rects that are not a plausible
// line-sized caret inside the container.
bool PlausibleCaretRect(const RECT& rect, const RECT* container) {
    const LONG height = rect.bottom - rect.top;
    if (height <= 0 || height > 400)
        return false;
    // 最小化窗口的光标矩形会落在屏幕外（典型 x=-32000），直接拒绝。
    if (MonitorFromPoint(POINT{ rect.left, rect.top }, MONITOR_DEFAULTTONULL) == nullptr)
        return false;
    if (!container)
        return true;
    if (container->right <= container->left || container->bottom <= container->top)
        return true;
    const LONG margin = height * 2 < 120 ? 120 : height * 2;
    return rect.left   >= container->left   - margin &&
           rect.top    >= container->top    - margin &&
           rect.right  <= container->right  + margin &&
           rect.bottom <= container->bottom + margin;
}

// Client area of hwnd in screen coordinates (fallback container).
bool ClientRectOnScreen(HWND hwnd, RECT& rect) {
    RECT rcClient{};
    if (!GetClientRect(hwnd, &rcClient))
        return false;
    if (rcClient.right <= rcClient.left || rcClient.bottom <= rcClient.top)
        return false;
    POINT tl{ rcClient.left, rcClient.top };
    POINT br{ rcClient.right, rcClient.bottom };
    if (!ClientToScreen(hwnd, &tl) || !ClientToScreen(hwnd, &br))
        return false;
    rect = RECT{ tl.x, tl.y, br.x, br.y };
    return true;
}

} // namespace

bool QueryCaretPosMsaa(CaretPos& caret, const RECT* containerRect) {
    HWND hwnd = nullptr;
    if (!QueryCaretOwner(hwnd))
        return false;

    RECT rect{};
    if (!ReadCaretLocation(hwnd, rect))
        return false;

    RECT fallbackContainer{};
    const RECT* container = containerRect;
    if (!container && ClientRectOnScreen(hwnd, fallbackContainer))
        container = &fallbackContainer;

    if (!PlausibleCaretRect(rect, container)) {
        DebugLog(L"[msaa] caret rect rejected: l=%ld t=%ld r=%ld b=%ld",
                 rect.left, rect.top, rect.right, rect.bottom);
        return false;
    }

    caret.valid    = true;
    caret.anchor.x = rect.left;
    caret.anchor.y = rect.bottom;
    caret.height   = rect.bottom - rect.top;
    return true;
}

} // namespace mushimtip
