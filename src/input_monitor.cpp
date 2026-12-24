#include "input_monitor.h"

#include <atomic>

namespace mushimtip {
namespace input_monitor {

namespace {

std::atomic<DWORD> g_lastKeyTick{0};
std::atomic<DWORD> g_lastClickTick{0};
std::atomic<ULONG> g_heldMask{0};
std::atomic<ULONG> g_capsPresses{0};
std::atomic<bool>  g_keyboardHooked{false};

void NoteKey()   { g_lastKeyTick.store(GetTickCount(), std::memory_order_relaxed); }
void NoteClick() { g_lastClickTick.store(GetTickCount(), std::memory_order_relaxed); }

LRESULT CALLBACK LowLevelKeyboardProc(int code, WPARAM wParam, LPARAM lParam) {
    if (code == HC_ACTION) {
        const auto* info = reinterpret_cast<const KBDLLHOOKSTRUCT*>(lParam);
        if (info && (wParam == WM_KEYDOWN || wParam == WM_SYSKEYDOWN)) {
            NoteKey();
            if (info->vkCode == VK_CAPITAL)
                g_capsPresses.fetch_add(1, std::memory_order_relaxed);
        }
    }
    return CallNextHookEx(nullptr, code, wParam, lParam);
}

LRESULT CALLBACK LowLevelMouseProc(int code, WPARAM wParam, LPARAM lParam) {
    if (code == HC_ACTION) {
        ULONG mask = g_heldMask.load(std::memory_order_relaxed);
        switch (wParam) {
        case WM_LBUTTONDOWN: mask |= 0x1ul; NoteClick(); break;
        case WM_LBUTTONUP:   mask &= ~0x1ul; break;
        case WM_RBUTTONDOWN: mask |= 0x2ul; NoteClick(); break;
        case WM_RBUTTONUP:   mask &= ~0x2ul; break;
        case WM_MBUTTONDOWN: mask |= 0x4ul; NoteClick(); break;
        case WM_MBUTTONUP:   mask &= ~0x4ul; break;
        case WM_XBUTTONDOWN: mask |= 0x8ul; NoteClick(); break;
        case WM_XBUTTONUP:   mask &= ~0x8ul; break;
        default: break;
        }
        g_heldMask.store(mask, std::memory_order_relaxed);
    }
    return CallNextHookEx(nullptr, code, wParam, lParam);
}

DWORD WINAPI HookThreadProc(void* /*param*/) {
    // Low-level hooks are delivered while the installing thread pumps
    // messages; this thread does nothing else, so hook callbacks are always
    // serviced promptly and system-wide input is never delayed by us.
    HHOOK keyboardHook = SetWindowsHookExW(WH_KEYBOARD_LL, &LowLevelKeyboardProc,
                                           GetModuleHandleW(nullptr), 0);
    if (keyboardHook)
        g_keyboardHooked.store(true, std::memory_order_relaxed);
    HHOOK mouseHook = SetWindowsHookExW(WH_MOUSE_LL, &LowLevelMouseProc,
                                        GetModuleHandleW(nullptr), 0);

    MSG msg;
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }

    if (keyboardHook) UnhookWindowsHookEx(keyboardHook);
    if (mouseHook) UnhookWindowsHookEx(mouseHook);
    return 0;
}

} // namespace

void Start() {
    // Handle intentionally not kept: the thread lives for the process
    // lifetime and Windows cleans up hooks on process exit.
    CreateThread(nullptr, 0, &HookThreadProc, nullptr, 0, nullptr);
}

DWORD LastKeyboardTick() { return g_lastKeyTick.load(std::memory_order_relaxed); }
DWORD LastClickTick()    { return g_lastClickTick.load(std::memory_order_relaxed); }
bool  MouseButtonsHeld() { return g_heldMask.load(std::memory_order_relaxed) != 0; }
ULONG CapsLockPressCount()    { return g_capsPresses.load(std::memory_order_relaxed); }
bool  KeyboardHookInstalled() { return g_keyboardHooked.load(std::memory_order_relaxed); }

} // namespace input_monitor
} // namespace mushimtip
