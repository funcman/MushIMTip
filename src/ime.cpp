#include "ime.h"

#include <imm.h>
#include <cwchar>

#include "caret_helper.h"
#include "caret_msaa.h"
#include "caret_uia.h"
#include "caret_weixin.h"
#include "debug_log.h"
#include "input_monitor.h"

// WM_IME_CONTROL query codes. Recent Windows SDKs dropped these legacy
// constants from imm.h, but the IME window messages still use them.
#ifndef IMC_GETCONVERSIONMODE
#define IMC_GETCONVERSIONMODE 0x0001
#endif
#ifndef IMC_GETOPENSTATUS
#define IMC_GETOPENSTATUS 0x0005
#endif

namespace mushimtip {

namespace {

// 远程探测节奏：按键/点击后的短时间内与轮询同速（60ms），其余时间
// （空闲阅读、按住拖动）降到 300ms，避免持续打扰前台进程的 UI 线程——
// 跨进程 UIA 查询必须在目标进程里执行，这正是“开了本程序桌面变卡”的根源。
constexpr DWORD kActiveWindowMs = 600;
constexpr DWORD kFastIntervalMs = 60;
constexpr DWORD kSlowIntervalMs = 300;

HWND  g_lastForeground  = nullptr;
bool  g_forceRemotePoll = false;
DWORD g_lastRemotePoll  = 0;

// pwsh helper 通道（生命周期由 main 通过 Start/StopCaretHelper 控制）。
CaretHelper g_helper;

// IME 状态短缓存：状态只能被键盘输入或前台切换改变，不需要每轮跨线程查询。
ImeState g_imeCached           = ImeState::English;
DWORD    g_imeCachedTick       = 0;
HWND     g_imeCachedForeground = nullptr;

bool isChromiumWindow(HWND window) {
    wchar_t className[64] = {};
    return GetClassNameW(window, className, 64) > 0 &&
        std::wcsncmp(className, L"Chrome_WidgetWin_", 16) == 0;
}

// Fills gti with the GUI thread info of the thread owning the foreground window.
bool QueryForegroundGuiInfo(GUITHREADINFO& gti) {
    gti = {};
    gti.cbSize = sizeof(gti);

    HWND hwndForeground = GetForegroundWindow();
    if (!hwndForeground)
        return false;

    DWORD threadId = GetWindowThreadProcessId(hwndForeground, nullptr);
    if (threadId == 0)
        return false;

    return GetGUIThreadInfo(threadId, &gti) != FALSE;
}

// Polls the system caret of the foreground thread. The GUI_CARETBLINKING
// flag toggles with the caret's blink phase, so an "off" phase is treated
// as still visible for a grace period (one blink cycle + slack) instead of
// hiding the tip on every other poll.
CaretPos QueryCaretPosSystemImpl() {
    CaretPos result;

    // Chromium 的系统伪光标可能过期，微信的透明光标可能只有 2×2。
    // 两者从入口处统一使用后台定位，不能先被系统通道截获。
    const HWND foreground = GetForegroundWindow();
    if (isChromiumWindow(foreground) || isWeixinWindow(foreground))
        return result;

    GUITHREADINFO gti;
    if (!QueryForegroundGuiInfo(gti))
        return result;
    if (!gti.hwndCaret)
        return result;

    static DWORD s_lastBlinkSeen = 0;
    static HWND  s_lastCaret     = nullptr;
    const DWORD now = GetTickCount();

    if (gti.flags & GUI_CARETBLINKING) {
        s_lastBlinkSeen = now;
        s_lastCaret     = gti.hwndCaret;
    } else {
        const DWORD grace = GetCaretBlinkTime() + 200;
        if (s_lastCaret != gti.hwndCaret || now - s_lastBlinkSeen > grace)
            return result;
    }

    // rcCaret is relative to the client area of hwndCaret.
    POINT anchor{ gti.rcCaret.left, gti.rcCaret.bottom };
    if (!ClientToScreen(gti.hwndCaret, &anchor))
        return result;

    result.valid  = true;
    result.anchor = anchor;
    result.height = gti.rcCaret.bottom - gti.rcCaret.top;
    return result;
}

} // namespace

CaretPos QueryCaretPosSystem() {
    return QueryCaretPosSystemImpl();
}

void StartCaretHelper() { g_helper.Start(); }
void StopCaretHelper() { g_helper.Stop(); }

// 每个 Poll tick 把输入活动时间戳共享给 helper（helper 据此节流）。
// 必须无条件调用：系统光标有效时 ShouldPollRemote 不会执行。
void PublishCaretHelperActivity() {
    g_helper.PublishActivity(input_monitor::LastKeyboardTick(),
                             input_monitor::LastClickTick(),
                             input_monitor::MouseButtonsHeld());
}

bool ShouldPollRemote() {
    // 前台变化：立刻探测一次，并丢弃旧会话（焦点事件偶尔会晚到）。
    const HWND fg = GetForegroundWindow();
    if (fg != g_lastForeground) {
        g_lastForeground = fg;
        InvalidateUiaSession();
        g_forceRemotePoll = true;
    }

    const DWORD now = GetTickCount();
    const bool recentlyTyped   = now - input_monitor::LastKeyboardTick() < kActiveWindowMs;
    const bool recentlyClicked = now - input_monitor::LastClickTick()   < kActiveWindowMs &&
                                 !input_monitor::MouseButtonsHeld();
    const bool active   = recentlyTyped || recentlyClicked;
    const DWORD interval = active ? kFastIntervalMs : kSlowIntervalMs;

    if (g_forceRemotePoll || now - g_lastRemotePoll >= interval) {
        g_lastRemotePoll = now;
        g_forceRemotePoll = false;
        return true;
    }
    return false;
}

CaretPos QueryCaretPosRemote() {
    // Chromium 统一使用后台探测，避免原生会话缓存与 helper 在不同几何结果间切换。
    const HWND foreground = GetForegroundWindow();
    if (isChromiumWindow(foreground) || isWeixinWindow(foreground)) {
        CaretPos caret;
        g_helper.ReadSharedCaret(caret);
        return caret;
    }

    UiaProbe probe;
    QueryCaretPosUia(probe); // false 只表示 UIA 不可用，probe 内仍有结论
    if (probe.sessionBad)
        InvalidateUiaSession();
    if (probe.caretFound) {
        DebugLog(L"[remote] uia caret x=%ld y=%ld h=%ld",
                 probe.caret.anchor.x, probe.caret.anchor.y, probe.caret.height);
        return probe.caret;
    }

    // 其他应用在原生 UIA 失败后也可使用后台探测结果。
    CaretPos caret;
    if (g_helper.ReadSharedCaret(caret))
        return caret;

    // UIA 没有给出光标时才尝试 MSAA。若 UIA 给出了焦点元素矩形，用它拦截
    // 过期/伪造的光标坐标（典型：Chromium 的伪光标停在上一个控件的位置，
    // 焦点移到侧边栏后提示却留在编辑器里）。
    if (QueryCaretPosMsaa(caret, probe.focusedRectKnown ? &probe.focusedRect : nullptr))
        return caret;
    return caret;
}

ImeState QueryImeState() {
    const DWORD now = GetTickCount();
    const HWND fg = GetForegroundWindow();
    if (fg != g_imeCachedForeground) {
        g_imeCachedForeground = fg;
        g_imeCachedTick = 0; // 换前台立即重新查询
    }
    if (now - g_imeCachedTick < 100)
        return g_imeCached;

    ImeState state = ImeState::English;

    HWND hwndTarget = nullptr;
    GUITHREADINFO gti;
    if (QueryForegroundGuiInfo(gti))
        hwndTarget = gti.hwndFocus ? gti.hwndFocus : gti.hwndActive;
    if (!hwndTarget)
        hwndTarget = GetForegroundWindow();

    if (hwndTarget) {
        // The default IME window handles WM_IME_CONTROL queries for the thread.
        // A null window means the keyboard layout has no IME (e.g. plain US).
        HWND hwndIme = ImmGetDefaultIMEWnd(hwndTarget);
        if (hwndIme) {
            if (SendMessageW(hwndIme, WM_IME_CONTROL, IMC_GETOPENSTATUS, 0)) {
                LRESULT mode = SendMessageW(hwndIme, WM_IME_CONTROL, IMC_GETCONVERSIONMODE, 0);
                if (mode & IME_CMODE_NATIVE)
                    state = ImeState::Chinese;
            }
        }
    }

    g_imeCached     = state;
    g_imeCachedTick = now;
    return state;
}

} // namespace mushimtip
