#include <Windows.h>
#include <oleacc.h>
#include <servprov.h>
#include <uiautomation.h>
#include <wrl/client.h>

#include <cmath>

#include "caret_weixin.h"

using Microsoft::WRL::ComPtr;

namespace {

// 参考 CyrFlip 的 IA2 光标偏移方案与 GetCaretPosEx 的字符范围方案。
// 接口声明依据 IAccessible2 IDL，所有坐标均为物理屏幕像素。
struct __declspec(uuid("24FD2FFB-3AAD-4A08-8335-A3AD89C0FB4B")) AccessibleText : IUnknown {
    virtual HRESULT STDMETHODCALLTYPE addSelection(LONG, LONG) = 0;
    virtual HRESULT STDMETHODCALLTYPE getAttributes(LONG, LONG*, LONG*, BSTR*) = 0;
    virtual HRESULT STDMETHODCALLTYPE getCaretOffset(LONG*) = 0;
    virtual HRESULT STDMETHODCALLTYPE getCharacterExtents(LONG, int, LONG*, LONG*, LONG*, LONG*) = 0;
};

constexpr GUID accessible2Id{0xE89F726E, 0xC4F4, 0x4C19,
                            {0xBB, 0x19, 0xB6, 0x47, 0xD7, 0xFA, 0x84, 0x78}};

struct ProbeContext {
    HRESULT comResult = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    ComPtr<IUIAutomation> automation;

    ProbeContext() {
        if (SUCCEEDED(comResult) || comResult == RPC_E_CHANGED_MODE)
            CoCreateInstance(CLSID_CUIAutomation, nullptr, CLSCTX_INPROC_SERVER,
                             IID_PPV_ARGS(&automation));
    }

    ~ProbeContext() {
        automation.Reset();
        if (SUCCEEDED(comResult))
            CoUninitialize();
    }
};

bool readRangeRect(IUIAutomationTextRange* range, RECT& rect, bool direct) {
    SAFEARRAY* bounds = nullptr;
    if (FAILED(range->GetBoundingRectangles(&bounds)) || !bounds)
        return false;
    bool valid = false;
    LONG lower = 0, upper = -1;
    if (SafeArrayGetDim(bounds) == 1 &&
        SUCCEEDED(SafeArrayGetLBound(bounds, 1, &lower)) &&
        SUCCEEDED(SafeArrayGetUBound(bounds, 1, &upper)) && upper - lower == 3) {
        double* values = nullptr;
        if (SUCCEEDED(SafeArrayAccessData(bounds, reinterpret_cast<void**>(&values)))) {
            const double x = values[0], y = values[1], width = values[2], height = values[3];
            // 零长度范围若返回整行或输入框，就不是可靠的光标几何信息。
            if (std::isfinite(x) && std::isfinite(y) && std::isfinite(width) &&
                std::isfinite(height) && height >= 2 && height <= 400 && width >= 0 &&
                width <= (direct ? 4.0 : height * 2.0) &&
                x > -100000 && x < 100000 && y > -100000 && y < 100000) {
                rect = RECT{static_cast<LONG>(std::lround(x)), static_cast<LONG>(std::lround(y)),
                            static_cast<LONG>(std::lround(x + width)),
                            static_cast<LONG>(std::lround(y + height))};
                valid = true;
            }
            SafeArrayUnaccessData(bounds);
        }
    }
    SafeArrayDestroy(bounds);
    return valid;
}

bool readCaretRange(IUIAutomationTextRange* range, RECT& rect, bool allowDirect = true) {
    if (allowDirect && readRangeRect(range, rect, true))
        return true;

    // 仅改变克隆范围，不改变编辑器选区。优先使用光标后的字符。
    ComPtr<IUIAutomationTextRange> character;
    int moved = 0;
    if (SUCCEEDED(range->Clone(&character)) &&
        SUCCEEDED(character->MoveEndpointByUnit(TextPatternRangeEndpoint_End,
                                               TextUnit_Character, 1, &moved)) && moved == 1 &&
        readRangeRect(character.Get(), rect, false)) {
        rect.right = rect.left;
        return true;
    }
    character.Reset();
    // 文末没有后继字符时，用前一字符的右边缘；不跨越换行猜测光标。
    if (SUCCEEDED(range->Clone(&character)) &&
        SUCCEEDED(character->MoveEndpointByUnit(TextPatternRangeEndpoint_Start,
                                               TextUnit_Character, -1, &moved)) && moved == -1 &&
        readRangeRect(character.Get(), rect, false)) {
        rect.left = rect.right;
        return true;
    }
    return false;
}

bool queryAccessibleCaret(HWND foreground, RECT& rect) {
    GUITHREADINFO info{sizeof(info)};
    const DWORD thread = GetWindowThreadProcessId(foreground, nullptr);
    HWND focus = foreground;
    if (GetGUIThreadInfo(thread, &info) && info.hwndFocus)
        focus = info.hwndFocus;
    ComPtr<IAccessible> accessible;
    if (FAILED(AccessibleObjectFromWindow(focus, static_cast<DWORD>(OBJID_CLIENT),
                                         IID_PPV_ARGS(&accessible))))
        return false;
    for (int depth = 0; depth < 16; ++depth) {
        VARIANT child{};
        const HRESULT hr = accessible->get_accFocus(&child);
        ComPtr<IAccessible> next;
        if (SUCCEEDED(hr) && child.vt == VT_DISPATCH && child.pdispVal)
            child.pdispVal->QueryInterface(IID_PPV_ARGS(&next));
        else if (SUCCEEDED(hr) && child.vt == VT_I4 && child.lVal != CHILDID_SELF) {
            ComPtr<IDispatch> dispatch;
            if (SUCCEEDED(accessible->get_accChild(child, &dispatch)) && dispatch)
                dispatch.As(&next);
        }
        VariantClear(&child);
        if (!next || next.Get() == accessible.Get())
            break;
        accessible = next;
    }
    ComPtr<IServiceProvider> services;
    ComPtr<AccessibleText> text;
    if (FAILED(accessible.As(&services)) ||
        FAILED(services->QueryService(accessible2Id, IID_PPV_ARGS(&text))))
        return false;
    LONG offset = -1;
    if (FAILED(text->getCaretOffset(&offset)) || offset < 0)
        return false;
    LONG x = 0, y = 0, width = 0, height = 0;
    bool preceding = false;
    if (text->getCharacterExtents(offset, 0, &x, &y, &width, &height) != S_OK || height < 2) {
        if (offset == 0 ||
            text->getCharacterExtents(offset - 1, 0, &x, &y, &width, &height) != S_OK)
            return false;
        preceding = true;
    }
    if (height < 2 || height > 400 || width < 0 || width > height * 2)
        return false;
    if (preceding)
        x += width;
    rect = RECT{x, y, x, y + height};
    return true;
}

bool queryUiaCaret(IUIAutomation* automation, RECT& rect, int& source) {
    ComPtr<IUIAutomationElement> element;
    if (FAILED(automation->GetFocusedElement(&element)) || !element)
        return false;
    // 必须用 TextPattern2Id 请求，不能假设 TextPatternId 的对象能 QI 成版本 2。
    ComPtr<IUIAutomationTextPattern2> caretPattern;
    if (SUCCEEDED(element->GetCurrentPatternAs(UIA_TextPattern2Id, IID_PPV_ARGS(&caretPattern))) &&
        caretPattern) {
        BOOL active = FALSE;
        ComPtr<IUIAutomationTextRange> caret;
        if (SUCCEEDED(caretPattern->GetCaretRange(&active, &caret)) && active && caret &&
            readCaretRange(caret.Get(), rect)) {
            source = 2;
            return true;
        }
    }
    ComPtr<IUIAutomationTextPattern> textPattern;
    if (FAILED(element->GetCurrentPatternAs(UIA_TextPatternId, IID_PPV_ARGS(&textPattern))) || !textPattern)
        return false;
    ComPtr<IUIAutomationTextRangeArray> selections;
    if (FAILED(textPattern->GetSelection(&selections)) || !selections)
        return false;
    int count = 0;
    ComPtr<IUIAutomationTextRange> selection;
    if (FAILED(selections->get_Length(&count)) || count != 1 ||
        FAILED(selections->GetElement(0, &selection)) || !selection)
        return false;
    int order = 0;
    if (FAILED(selection->CompareEndpoints(TextPatternRangeEndpoint_Start, selection.Get(),
                                           TextPatternRangeEndpoint_End, &order)) || order != 0)
        return false;
    source = 3;
    // Chromium 的零长度选区可能给出过期矩形，必须重建相邻字符范围。
    return readCaretRange(selection.Get(), rect, false);
}

} // namespace

extern "C" __declspec(dllexport) BOOL __cdecl queryCaret(int* x, int* y, int* height, int* source) {
    if (!x || !y || !height || !source)
        return FALSE;
    *x = *y = *height = *source = 0;
    // DPI 上下文属于调用线程，不修改 pwsh 宿主或其他线程的设置。
    const auto previousDpi = SetThreadDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    thread_local ProbeContext context;
    const HWND foreground = GetForegroundWindow();
    RECT rect{};
    bool valid = false;
    // 非微信前台时也调用，以便及时卸载上一个微信线程钩子。
    if (!isWeixinWindow(foreground))
        queryWeixinCaret(foreground, rect);
    if (foreground) {
        valid = queryAccessibleCaret(foreground, rect);
        if (valid)
            *source = 1;
        else if (context.automation)
            valid = queryUiaCaret(context.automation.Get(), rect, *source);
        if (!valid && queryWeixinCaret(foreground, rect)) {
            valid = true;
            *source = 4;
        }
    }
    RECT windowRect{};
    // 前台切换、窗口外矩形和最小化窗口的残留坐标全部作废。
    valid = valid && foreground == GetForegroundWindow() && !IsIconic(foreground) &&
            GetWindowRect(foreground, &windowRect) && rect.left >= windowRect.left &&
            rect.right <= windowRect.right && rect.top >= windowRect.top &&
            rect.bottom <= windowRect.bottom &&
            MonitorFromPoint(POINT{rect.left, rect.top}, MONITOR_DEFAULTTONULL);
    if (valid) {
        *x = rect.left;
        *y = rect.bottom;
        *height = rect.bottom - rect.top;
    }
    if (previousDpi)
        SetThreadDpiAwarenessContext(previousDpi);
    return valid ? TRUE : FALSE;
}
