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
    virtual HRESULT STDMETHODCALLTYPE getSelectionCount(LONG*) = 0;
    virtual HRESULT STDMETHODCALLTYPE getOffsetAtPoint(LONG, LONG, int, LONG*) = 0;
    virtual HRESULT STDMETHODCALLTYPE getSelection(LONG, LONG*, LONG*) = 0;
};

// IAccessible2 的前八个扩展方法；状态位用于区分输入框与可选择的网页正文。
struct __declspec(uuid("E89F726E-C4F4-4C19-BB19-B647D7FA8478")) AccessibleState : IAccessible {
    virtual HRESULT STDMETHODCALLTYPE getRelationCount(LONG*) = 0;
    virtual HRESULT STDMETHODCALLTYPE getRelation(LONG, IUnknown**) = 0;
    virtual HRESULT STDMETHODCALLTYPE getRelations(LONG, IUnknown**, LONG*) = 0;
    virtual HRESULT STDMETHODCALLTYPE getRole(LONG*) = 0;
    virtual HRESULT STDMETHODCALLTYPE scrollTo(int) = 0;
    virtual HRESULT STDMETHODCALLTYPE scrollToPoint(int, LONG, LONG) = 0;
    virtual HRESULT STDMETHODCALLTYPE getGroupPosition(LONG*, LONG*, LONG*) = 0;
    virtual HRESULT STDMETHODCALLTYPE getStates(LONG*) = 0;
};

constexpr GUID accessible2Id{0xE89F726E, 0xC4F4, 0x4C19,
                            {0xBB, 0x19, 0xB6, 0x47, 0xD7, 0xFA, 0x84, 0x78}};

enum class InputState { Unknown, Editable, NotEditable };

bool isEditableAccessibleState(LONG extendedStates, LONG states) {
    constexpr LONG editable = 0x8; // IA2_STATE_EDITABLE
    constexpr LONG defunct = 0x4; // IA2_STATE_DEFUNCT
    return (extendedStates & editable) != 0 && (extendedStates & defunct) == 0 &&
        (states & (STATE_SYSTEM_READONLY | STATE_SYSTEM_UNAVAILABLE | STATE_SYSTEM_INVISIBLE)) == 0;
}

bool isWebElement(IUIAutomationElement* element) {
    if (!element)
        return false;
    BSTR framework = nullptr;
    const HRESULT hr = element->get_CurrentFrameworkId(&framework);
    const bool web = SUCCEEDED(hr) && framework && _wcsicmp(framework, L"Chrome") == 0;
    SysFreeString(framework);
    return web;
}

InputState queryUiaInputState(IUIAutomationElement* element) {
    if (!element)
        return InputState::Unknown;
    BOOL enabled = FALSE;
    if (SUCCEEDED(element->get_CurrentIsEnabled(&enabled)) && !enabled)
        return InputState::NotEditable;
    ComPtr<IUIAutomationValuePattern> value;
    BOOL readOnly = TRUE;
    if (SUCCEEDED(element->GetCurrentPatternAs(UIA_ValuePatternId, IID_PPV_ARGS(&value))) && value &&
        SUCCEEDED(value->get_CurrentIsReadOnly(&readOnly)))
        return readOnly ? InputState::NotEditable : InputState::Editable;
    ComPtr<IUIAutomationTextPattern> text;
    ComPtr<IUIAutomationTextRange> document;
    if (SUCCEEDED(element->GetCurrentPatternAs(UIA_TextPatternId, IID_PPV_ARGS(&text))) && text &&
        SUCCEEDED(text->get_DocumentRange(&document)) && document) {
        VARIANT attribute{};
        const HRESULT hr = document->GetAttributeValue(UIA_IsReadOnlyAttributeId, &attribute);
        InputState state = InputState::Unknown;
        if (SUCCEEDED(hr) && attribute.vt == VT_BOOL)
            state = attribute.boolVal == VARIANT_FALSE ? InputState::Editable : InputState::NotEditable;
        VariantClear(&attribute);
        return state;
    }
    return InputState::Unknown;
}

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

ActiveEnd findSelectionActiveEnd(LONG caretOffset, LONG startOffset, LONG endOffset) {
    if (caretOffset < 0 || startOffset < 0 || endOffset < 0 || startOffset == endOffset)
        return ActiveEnd_None;
    if (startOffset > endOffset) {
        const LONG previousStart = startOffset;
        startOffset = endOffset;
        endOffset = previousStart;
    }
    if (caretOffset == startOffset)
        return ActiveEnd_Start;
    if (caretOffset == endOffset)
        return ActiveEnd_End;
    return ActiveEnd_None;
}

bool queryAccessibleCaret(HWND foreground, RECT& rect, bool* notEditable = nullptr,
                          ActiveEnd* activeEnd = nullptr) {
    if (notEditable)
        *notEditable = false;
    if (activeEnd)
        *activeEnd = ActiveEnd_None;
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
    ComPtr<AccessibleState> stateProvider;
    ComPtr<AccessibleText> text;
    if (FAILED(accessible.As(&services)) || !services ||
        FAILED(services->QueryService(accessible2Id, IID_PPV_ARGS(&stateProvider))) || !stateProvider)
        return false;
    LONG extendedStates = 0;
    VARIANT self{}, states{};
    self.vt = VT_I4;
    self.lVal = CHILDID_SELF;
    const HRESULT extendedHr = stateProvider->getStates(&extendedStates);
    const HRESULT stateHr = accessible->get_accState(self, &states);
    const bool known = SUCCEEDED(extendedHr) && SUCCEEDED(stateHr) && states.vt == VT_I4;
    const bool editable = known && isEditableAccessibleState(extendedStates, states.lVal);
    VariantClear(&states);
    if (!editable) {
        if (notEditable)
            *notEditable = known;
        return false;
    }
    if (FAILED(services->QueryService(accessible2Id, IID_PPV_ARGS(&text))) || !text)
        return false;
    LONG offset = -1;
    if (FAILED(text->getCaretOffset(&offset)) || offset < 0)
        return false;
    if (activeEnd) {
        LONG count = 0, startOffset = -1, endOffset = -1;
        if (SUCCEEDED(text->getSelectionCount(&count)) && count == 1 &&
            SUCCEEDED(text->getSelection(0, &startOffset, &endOffset)))
            *activeEnd = findSelectionActiveEnd(offset, startOffset, endOffset);
    }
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

bool alignCaretToLine(const RECT& line, RECT& caret, const RECT* selection = nullptr) {
    const LONG height = line.bottom - line.top;
    const LONG left = selection ? selection->left : caret.left;
    const LONG right = selection ? selection->left : caret.right;
    if (height < 2 || height > 400 || line.right <= line.left ||
        left < line.left || left > line.right || right < left || right > line.right ||
        (selection && (selection->right < selection->left || selection->right - selection->left > 4)))
        return false;
    caret.left = left;
    caret.right = right;
    caret.top = line.top;
    caret.bottom = line.bottom;
    return true;
}

bool alignMonacoCaret(IUIAutomationElement* element, RECT& rect, int& source, ActiveEnd activeEnd) {
    if (!element)
        return true;
    BSTR className = nullptr;
    if (FAILED(element->get_CurrentClassName(&className)))
        return true;
    const bool nativeContext = className && std::wcscmp(className, L"native-edit-context") == 0;
    const bool suggestion = className && std::wcsncmp(className, L"monaco-list-row", 15) == 0;
    SysFreeString(className);
    // 自动补全的活动建议项不是输入光标，不能采用它的文字坐标。
    if (suggestion)
        return false;
    if (!nativeContext)
        return true;
    // Monaco 的辅助文本会独立滚动，IA2 字符矩形可能偏离实际光标行。
    // ScreenReaderSupport.render 将此节点自身定位到光标行；1px 高表示光标不可见。
    RECT line{};
    BOOL focused = FALSE;
    if (FAILED(element->get_CurrentHasKeyboardFocus(&focused)) || !focused ||
        FAILED(element->get_CurrentBoundingRectangle(&line)))
        return false;
    // 行末的 IA2 字符可能是换行符，其横坐标会退到行首。
    // 将 UIA 查询范围折叠到活动光标，纵坐标仍由当前行校正。
    RECT selectionRect{};
    ComPtr<IUIAutomationTextPattern> pattern;
    ComPtr<IUIAutomationTextRangeArray> selections;
    ComPtr<IUIAutomationTextRange> selection;
    int count = 0;
    if (FAILED(element->GetCurrentPatternAs(UIA_TextPatternId, IID_PPV_ARGS(&pattern))) || !pattern ||
        FAILED(pattern->GetSelection(&selections)) || !selections ||
        FAILED(selections->get_Length(&count)) || count != 1 ||
        FAILED(selections->GetElement(0, &selection)) || !selection)
        return false;
    int order = 0;
    if (FAILED(selection->CompareEndpoints(TextPatternRangeEndpoint_Start, selection.Get(),
                                           TextPatternRangeEndpoint_End, &order)))
        return false;
    if (order != 0) {
        VARIANT attribute{};
        if (SUCCEEDED(selection->GetAttributeValue(UIA_SelectionActiveEndAttributeId, &attribute)) &&
            attribute.vt == VT_I4 &&
            (attribute.lVal == ActiveEnd_Start || attribute.lVal == ActiveEnd_End))
            activeEnd = static_cast<ActiveEnd>(attribute.lVal);
        VariantClear(&attribute);
        if (activeEnd == ActiveEnd_None)
            return false;
        ComPtr<IUIAutomationTextRange> caretRange;
        const auto target = activeEnd == ActiveEnd_Start
            ? TextPatternRangeEndpoint_Start : TextPatternRangeEndpoint_End;
        const auto moving = activeEnd == ActiveEnd_Start
            ? TextPatternRangeEndpoint_End : TextPatternRangeEndpoint_Start;
        // 只移动范围副本，不改变编辑器的真实选区；反向选择使用起点。
        if (FAILED(selection->Clone(&caretRange)) || !caretRange ||
            FAILED(caretRange->MoveEndpointByRange(moving, selection.Get(), target)))
            return false;
        selection = caretRange;
    }
    if (!readRangeRect(selection.Get(), selectionRect, true) ||
        !alignCaretToLine(line, rect, &selectionRect))
        return false;
    source = 5;
    return true;
}

bool queryUiaCaret(IUIAutomationElement* element, RECT& rect, int& source) {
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

bool buildEmptyFieldCaret(const RECT& bounds, RECT& rect) {
    const LONG height = bounds.bottom - bounds.top;
    if (bounds.right <= bounds.left || height < 2 || height > 64)
        return false;
    // 空框没有字符范围时，贴输入框左下缘显示；有文字后仍使用真实光标。
    rect = RECT{bounds.left, bounds.top, bounds.left, bounds.bottom};
    return true;
}

bool queryEmptyXamlCaret(IUIAutomationElement* element, RECT& rect) {
    if (!element)
        return false;
    BOOL focused = FALSE, offscreen = TRUE;
    CONTROLTYPEID type = 0;
    if (FAILED(element->get_CurrentHasKeyboardFocus(&focused)) || !focused ||
        FAILED(element->get_CurrentIsOffscreen(&offscreen)) || offscreen ||
        FAILED(element->get_CurrentControlType(&type)) || type != UIA_EditControlTypeId)
        return false;
    BSTR framework = nullptr, className = nullptr;
    element->get_CurrentFrameworkId(&framework);
    element->get_CurrentClassName(&className);
    const bool xamlTextBox = framework && className &&
        _wcsicmp(framework, L"XAML") == 0 && std::wcscmp(className, L"TextBox") == 0;
    SysFreeString(framework);
    SysFreeString(className);
    if (!xamlTextBox || queryUiaInputState(element) != InputState::Editable)
        return false;
    ComPtr<IUIAutomationValuePattern> value;
    if (FAILED(element->GetCurrentPatternAs(UIA_ValuePatternId, IID_PPV_ARGS(&value))) || !value)
        return false;
    BSTR content = nullptr;
    const HRESULT hr = value->get_CurrentValue(&content);
    const bool empty = SUCCEEDED(hr) && SysStringLen(content) == 0;
    SysFreeString(content);
    RECT bounds{};
    return empty && SUCCEEDED(element->get_CurrentBoundingRectangle(&bounds)) &&
        buildEmptyFieldCaret(bounds, rect);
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
    ActiveEnd activeEnd = ActiveEnd_None;
    ComPtr<IUIAutomationElement> element;
    if (context.automation)
        context.automation->GetFocusedElement(&element);
    const bool webElement = isWebElement(element.Get());
    const InputState inputState = webElement ? queryUiaInputState(element.Get()) : InputState::Unknown;
    // 非微信前台时也调用，以便及时卸载上一个微信线程钩子。
    if (!isWeixinWindow(foreground))
        queryWeixinCaret(foreground, rect);
    if (foreground && inputState != InputState::NotEditable) {
        bool notEditable = false;
        valid = queryAccessibleCaret(foreground, rect, &notEditable, &activeEnd);
        if (valid)
            *source = 1;
        else if (!notEditable && element && (!webElement || inputState == InputState::Editable))
            valid = queryUiaCaret(element.Get(), rect, *source);
        if (!valid && !notEditable && queryEmptyXamlCaret(element.Get(), rect)) {
            valid = true;
            *source = 6;
        }
        if (!valid && queryWeixinCaret(foreground, rect)) {
            valid = true;
            *source = 4;
        }
    }
    if (valid)
        valid = alignMonacoCaret(element.Get(), rect, *source, activeEnd);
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
