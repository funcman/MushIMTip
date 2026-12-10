#include "caret_uia.h"

#include <objbase.h> // WIN32_LEAN_AND_MEAN 时 windows.h 不带 COM 头
#include <uiautomation.h>

#include <atomic>
#include <new>

#include "debug_log.h"

namespace mushimtip {

namespace {

IUIAutomation* g_uia = nullptr;
bool g_uiaFailed = false;

IUIAutomation* GetUia() {
    if (g_uia)
        return g_uia;
    if (g_uiaFailed)
        return nullptr;

    // CLSID_CUIAutomation8 is not required: the base CUIAutomation object
    // already exposes TextPattern2 on Windows 8+.
    HRESULT hr = CoCreateInstance(CLSID_CUIAutomation, nullptr,
                                  CLSCTX_INPROC_SERVER,
                                  IID_IUIAutomation,
                                  reinterpret_cast<void**>(&g_uia));
    if (FAILED(hr)) {
        g_uiaFailed = true;
        return nullptr;
    }
    return g_uia;
}

// ------------------------------------------------------------ focus events

// ------------------------------------------------------------
// Focus events: the focus-changed event carries the correctly resolved
// focused element. This matters because IUIAutomation::GetFocusedElement
// misresolves focus for Chromium/Electron apps (returns the top-level
// window element without TextPattern — verified against the .NET UIA
// client, which gets the real editor element on the same machine), while
// the event payload is correct. The handler therefore keeps the sender
// element; the polling path adopts it as the session element. The plain
// GetFocusedElement call remains as a fallback for providers that never
// raise focus events.
std::atomic<unsigned long> g_focusSeq{0};
std::atomic<IUIAutomationElement*> g_focusFromEvent{nullptr};

class FocusHandler : public IUIAutomationFocusChangedEventHandler {
public:
    IFACEMETHODIMP QueryInterface(REFIID riid, void** out) override {
        if (!out)
            return E_POINTER;
        if (riid == IID_IUnknown ||
            riid == IID_IUIAutomationFocusChangedEventHandler) {
            *out = static_cast<IUIAutomationFocusChangedEventHandler*>(this);
            AddRef();
            return S_OK;
        }
        *out = nullptr;
        return E_NOINTERFACE;
    }
    IFACEMETHODIMP_(ULONG) AddRef() override { return m_refs.fetch_add(1) + 1; }
    IFACEMETHODIMP_(ULONG) Release() override {
        const ULONG refs = m_refs.fetch_sub(1) - 1;
        if (refs == 0)
            delete this;
        return refs;
    }
    IFACEMETHODIMP HandleFocusChangedEvent(IUIAutomationElement* sender) override {
        // Cheap on purpose: one atomic pointer swap (plus a ref). The event
        // can arrive re-entrantly while the polling thread is inside a
        // cross-process UIA call; actual session rebuild happens on the
        // polling path only.
        if (sender)
            sender->AddRef();
        IUIAutomationElement* prev = g_focusFromEvent.exchange(sender);
        if (prev)
            prev->Release();
        g_focusSeq.fetch_add(1, std::memory_order_relaxed);
        return S_OK;
    }

private:
    std::atomic<ULONG> m_refs{1};
};

bool g_focusHooked = false;

// Subscribes once; UIA keeps the handler alive and delivers events through
// our message loop (STA).
void EnsureFocusHook() {
    if (g_focusHooked)
        return;
    IUIAutomation* uia = GetUia();
    if (!uia)
        return; // retry on a later poll unless CoCreateInstance failed for good

    auto* handler = new (std::nothrow) FocusHandler();
    g_focusHooked = true;
    if (!handler)
        return;
    const HRESULT hrAdd = uia->AddFocusChangedEventHandler(nullptr, handler);
    DebugLog(L"[uia] AddFocusChangedEventHandler hr=0x%08lX", static_cast<unsigned long>(hrAdd));
    handler->Release(); // UIA holds its own reference now
}

// ---------------------------------------------------------- focus session

IUIAutomationElement*      g_focusedElement = nullptr;
IUIAutomationTextPattern*  g_text  = nullptr;
IUIAutomationTextPattern2* g_text2 = nullptr;
RECT g_focusedRect{};
bool g_focusedRectValid = false;
DWORD g_cacheFillTick    = 0;
unsigned long g_cacheFocusSeq = 0;
bool g_sessionFromEvent  = false;

// Safety net for sessions built from the GetFocusedElement fallback (apps
// that never raise focus events): re-resolve focus at least this often.
// Event-derived sessions need no TTL — a new event invalidates them.
constexpr DWORD kFallbackSessionTtlMs = 1000;

void ClearSession() {
    if (g_text2)          { g_text2->Release();          g_text2 = nullptr; }
    if (g_text)           { g_text->Release();           g_text  = nullptr; }
    if (g_focusedElement) { g_focusedElement->Release(); g_focusedElement = nullptr; }
    g_focusedRectValid = false;
    g_sessionFromEvent = false;
}

bool SessionFresh() {
    if (!g_focusedElement)
        return false;
    if (g_focusSeq.load(std::memory_order_relaxed) != g_cacheFocusSeq)
        return false;
    if (!g_sessionFromEvent && GetTickCount() - g_cacheFillTick > kFallbackSessionTtlMs)
        return false;
    return true;
}

// Reads a UIA BoundingRectangle VARIANT (VT_R8 | VT_ARRAY of 4) into rect.
bool RectFromVariant(const VARIANT& vt, RECT& rect) {
    if (vt.vt != (VT_R8 | VT_ARRAY) || !vt.parray)
        return false;
    if (SafeArrayGetDim(vt.parray) != 1)
        return false;
    long lb = 0, ub = -1;
    SafeArrayGetLBound(vt.parray, 1, &lb);
    SafeArrayGetUBound(vt.parray, 1, &ub);
    if (ub - lb + 1 < 4)
        return false;
    double* values = nullptr;
    if (FAILED(SafeArrayAccessData(vt.parray, reinterpret_cast<void**>(&values))))
        return false;
    const double left  = values[lb + 0];
    const double top   = values[lb + 1];
    const double width = values[lb + 2];
    const double height = values[lb + 3];
    SafeArrayUnaccessData(vt.parray);
    if (!(width > 0) || !(height > 0))
        return false;
    rect.left   = static_cast<LONG>(left);
    rect.top    = static_cast<LONG>(top);
    rect.right  = static_cast<LONG>(left + width);
    rect.bottom = static_cast<LONG>(top + height);
    return true;
}

// Extracts the text pattern (both flavors) from the focused element.
void AttachTextPatterns(IUIAutomationElement* element, bool cached) {
    IUnknown* unk = nullptr;
    const HRESULT hr = cached
        ? element->GetCachedPatternAs(UIA_TextPatternId, IID_IUnknown,
                                      reinterpret_cast<void**>(&unk))
        : element->GetCurrentPatternAs(UIA_TextPatternId, IID_IUnknown,
                                       reinterpret_cast<void**>(&unk));
    if (FAILED(hr) || !unk)
        return;
    unk->QueryInterface(IID_IUIAutomationTextPattern2,
                        reinterpret_cast<void**>(&g_text2));
    unk->QueryInterface(IID_IUIAutomationTextPattern,
                        reinterpret_cast<void**>(&g_text));
    unk->Release();
}

bool FetchSession() {
    ClearSession();
    IUIAutomation* uia = GetUia();
    if (!uia)
        return false;

    bool ok = false;
    bool usedPlain = false;

    // Preferred: the element delivered by the latest focus-changed event.
    // (IUIAutomation::GetFocusedElement misresolves focus for Chromium/
    // Electron apps — it returns the top-level window element without
    // TextPattern. The event payload carries the real focused element, as
    // verified against the .NET UIA client on this machine.)
    IUIAutomationElement* element = g_focusFromEvent.exchange(nullptr);
    if (element) {
        g_focusedElement = element;
        VARIANT vt{};
        if (SUCCEEDED(element->GetCurrentPropertyValue(UIA_BoundingRectanglePropertyId, &vt))) {
            g_focusedRectValid = RectFromVariant(vt, g_focusedRect);
            VariantClear(&vt);
        }
        AttachTextPatterns(element, false);
        ok = true;
    }

    // Fallback: plain focused-element fetch for providers that never raise
    // focus events.
    if (!ok) {
        IUIAutomationElement* el = nullptr;
        if (SUCCEEDED(uia->GetFocusedElement(&el)) && el) {
            g_focusedElement = el;
            VARIANT vt{};
            if (SUCCEEDED(el->GetCurrentPropertyValue(UIA_BoundingRectanglePropertyId, &vt))) {
                g_focusedRectValid = RectFromVariant(vt, g_focusedRect);
                VariantClear(&vt);
            }
            AttachTextPatterns(el, false);
            usedPlain = true;
            ok = true;
        }
    }

    if (ok) {
        g_sessionFromEvent = !usedPlain;
        g_cacheFillTick = GetTickCount();
        g_cacheFocusSeq = g_focusSeq.load(std::memory_order_relaxed);
        wchar_t className[64] = L"?";
        VARIANT vtClass{};
        if (SUCCEEDED(g_focusedElement->GetCurrentPropertyValue(UIA_ClassNamePropertyId, &vtClass)) &&
            vtClass.vt == VT_BSTR && vtClass.bstrVal) {
            wcsncpy_s(className, vtClass.bstrVal, _TRUNCATE);
        }
        VariantClear(&vtClass);
        VARIANT vtPid{};
        int pid = -1;
        if (SUCCEEDED(g_focusedElement->GetCurrentPropertyValue(UIA_ProcessIdPropertyId, &vtPid)) &&
            vtPid.vt == VT_I4) {
            pid = vtPid.lVal;
        }
        VariantClear(&vtPid);
        DebugLog(L"[uia] session refreshed (%s text=%d text2=%d rectValid=%d pid=%d class=%s)",
                 g_sessionFromEvent ? L"event" : L"plain",
                 g_text != nullptr, g_text2 != nullptr, g_focusedRectValid, pid, className);
    }
    return ok;
}

// Reads the bounding rectangle of a text range. When a range spans a line
// break it produces several rects; preferLast picks the last group (for
// ranges expanded backwards the visible fragment is the final one).
bool ReadRangeRect(IUIAutomationTextRange* range, RECT& rect, bool preferLast) {
    SAFEARRAY* sa = nullptr;
    if (FAILED(range->GetBoundingRectangles(&sa)) || !sa)
        return false;

    bool ok = false;
    if (SafeArrayGetDim(sa) == 1) {
        long lb = 0, ub = -1;
        SafeArrayGetLBound(sa, 1, &lb);
        SafeArrayGetUBound(sa, 1, &ub);
        const long count = ub - lb + 1;
        if (count >= 4) {
            double* values = nullptr;
            if (SUCCEEDED(SafeArrayAccessData(sa, reinterpret_cast<void**>(&values)))) {
                const long base = preferLast ? lb + (count - 4) : lb;
                const double left  = values[base + 0];
                const double top   = values[base + 1];
                const double width = values[base + 2];
                const double height = values[base + 3];
                SafeArrayUnaccessData(sa);
                if (height > 0) {
                    rect.left   = static_cast<LONG>(left);
                    rect.top    = static_cast<LONG>(top);
                    rect.right  = static_cast<LONG>(left + width);
                    rect.bottom = static_cast<LONG>(top + height);
                    ok = true;
                }
            }
        }
    }
    SafeArrayDestroy(sa);
    return ok;
}

// Sanity check: the caret must be a line-sized rect roughly inside the
// focused element's own rect. Providers with stale or bogus caret geometry
// (e.g. Chromium's fake caret left over from a previously focused control)
// are rejected here instead of showing the tip in a wildly wrong place.
bool PlausibleCaretRect(const RECT& rect, const RECT* container) {
    const LONG height = rect.bottom - rect.top;
    if (height < 2 || height > 400)
        return false;
    // 最小化窗口的 rcCaret/光标矩形会落在屏幕外（典型 x=-32000），直接拒绝。
    if (MonitorFromPoint(POINT{ rect.left, rect.top }, MONITOR_DEFAULTTONULL) == nullptr)
        return false;
    if (!container)
        return true;
    if (container->right <= container->left || container->bottom <= container->top)
        return true; // element reported no usable rect; nothing to check against
    const LONG margin = height * 2 < 120 ? 120 : height * 2;
    return rect.left   >= container->left   - margin &&
           rect.top    >= container->top    - margin &&
           rect.right  <= container->right  + margin &&
           rect.bottom <= container->bottom + margin;
}

const RECT* FocusedRect() {
    return g_focusedRectValid ? &g_focusedRect : nullptr;
}

void ApplyRect(UiaProbe& probe, const RECT& rect, bool anchorRight) {
    probe.caretFound   = true;
    probe.caret.valid  = true;
    probe.caret.anchor.x = anchorRight ? rect.right : rect.left;
    probe.caret.anchor.y = rect.bottom;
    probe.caret.height   = rect.bottom - rect.top;
}

// TextPattern2 path: direct caret range (Chrome/Edge, WPF, modern Notepad).
bool QueryViaCaretRange(IUIAutomationTextPattern2* pattern, UiaProbe& probe) {
    BOOL isActive = FALSE;
    IUIAutomationTextRange* range = nullptr;
    HRESULT hr = pattern->GetCaretRange(&isActive, &range);
    if (FAILED(hr)) {
        probe.sessionBad = true;
        return false;
    }
    if (!isActive || !range) {
        if (range)
            range->Release();
        return false;
    }

    RECT rect{};
    bool ok = ReadRangeRect(range, rect, false);
    range->Release();
    if (!ok)
        return false;

    if (!PlausibleCaretRect(rect, FocusedRect())) {
        DebugLog(L"[uia] caret-range rect rejected: l=%ld t=%ld r=%ld b=%ld",
                 rect.left, rect.top, rect.right, rect.bottom);
        return false;
    }
    ApplyRect(probe, rect, false);
    return true;
}

// TextPattern path: providers without TextPattern2 (Windows Terminal, some
// Electron controls) expose the caret as a degenerate selection range.
// Such ranges often have no bounding rectangle, so the range is expanded
// to the character at the caret and that character's rect is used instead.
bool QueryViaSelection(IUIAutomationTextPattern* pattern, UiaProbe& probe) {
    IUIAutomationTextRangeArray* selection = nullptr;
    HRESULT hr = pattern->GetSelection(&selection);
    if (FAILED(hr) || !selection) {
        DebugLog(L"[uia] GetSelection failed hr=0x%08lX sel=%d", hr, selection != nullptr);
        if (selection)
            selection->Release();
        probe.sessionBad = true;
        return false;
    }

    IUIAutomationTextRange* range = nullptr;
    int length = 0;
    selection->get_Length(&length);
    if (length > 0)
        selection->GetElement(0, &range);
    selection->Release();
    if (!range) {
        DebugLog(L"[uia] GetSelection empty (length=%d)", length);
        return false;
    }

    // 选区矩形不代表活动端光标；真实光标已由前面的 GetCaretRange 路径尝试。
    int endpointOrder = 0;
    if (FAILED(range->CompareEndpoints(TextPatternRangeEndpoint_Start, range,
                                      TextPatternRangeEndpoint_End, &endpointOrder)) ||
        endpointOrder != 0) {
        range->Release();
        return false;
    }

    bool ok = false;
    RECT rect{};

    // 部分 provider 会直接提供零长度选区的光标矩形。
    if (ReadRangeRect(range, rect, false) && PlausibleCaretRect(rect, FocusedRect())) {
        ApplyRect(probe, rect, false);
        ok = true;
    } else {
        // Degenerate range without geometry: expand to the character at the
        // caret; its left edge is the caret position.
        IUIAutomationTextRange* clone = nullptr;
        if (SUCCEEDED(range->Clone(&clone)) && clone) {
            if (SUCCEEDED(clone->ExpandToEnclosingUnit(TextUnit_Character)) &&
                ReadRangeRect(clone, rect, false) &&
                PlausibleCaretRect(rect, FocusedRect())) {
                ApplyRect(probe, rect, false);
                ok = true;
            }
            clone->Release();
        }
        if (!ok) {
            // Caret may sit at the very end of the document with no character
            // to expand to: step one character back and anchor at the right
            // edge of the preceding character. Move() shifts a degenerate
            // range as a whole.
            IUIAutomationTextRange* back = nullptr;
            if (SUCCEEDED(range->Clone(&back)) && back) {
                int moved = 0;
                if (SUCCEEDED(back->Move(TextUnit_Character, -1, &moved)) && moved != 0 &&
                    SUCCEEDED(back->ExpandToEnclosingUnit(TextUnit_Character)) &&
                    ReadRangeRect(back, rect, true) &&
                    PlausibleCaretRect(rect, FocusedRect())) {
                    ApplyRect(probe, rect, true);
                    ok = true;
                }
                back->Release();
            }
        }
    }

    range->Release();
    return ok;
}

} // namespace

bool QueryCaretPosUia(UiaProbe& probe) {
    EnsureFocusHook();

    if (!SessionFresh() && !FetchSession())
        return false; // UIA unavailable: caller may try MSAA unvalidated

    probe.answered = true;
    probe.focusedRect      = g_focusedRect;
    probe.focusedRectKnown = g_focusedRectValid;

    if (!g_text)
        return true; // UIA answered but this element has no text pattern

    if (g_text2 && QueryViaCaretRange(g_text2, probe))
        return true;
    if (QueryViaSelection(g_text, probe))
        return true;

    return true; // answered, but no plausible caret this tick
}

void InvalidateUiaSession() {
    ClearSession();
}

} // namespace mushimtip
