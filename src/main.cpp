#include <Windows.h>
#include <objbase.h> // CoInitializeEx / CoUninitialize（WIN32_LEAN_AND_MEAN 不带）
#include <shellapi.h>

#include <iterator>

#include "caps_lock.h"
#include "config.h"
#include "debug_log.h"
#include "ime.h"
#include "input_monitor.h"
#include "settings_dialog.h"
#include "tip_window.h"

namespace mushimtip {

namespace {

constexpr wchar_t kAppName[]   = L"MushIMTip";
constexpr wchar_t kClassName[] = L"MushIMTipMessageWindow";

constexpr UINT     kTrayMessage    = WM_APP + 1;
constexpr UINT_PTR kTimerId        = 1;
constexpr UINT     kPollIntervalMs = 60;

constexpr WORD IDM_SETTINGS = 1001;
constexpr WORD IDM_EXIT     = 1002;

HINSTANCE g_hInstance = nullptr;
HWND      g_hwndMsg   = nullptr;
HICON     g_trayIcon  = nullptr;
UINT      g_taskbarCreated = 0;
TipWindow g_tip;
Config    g_config;
bool      g_enabled = true;
bool      g_menuOpen = false;
bool      g_pollInProgress = false;
bool      g_shuttingDown = false;

// COM 调用可能泵送消息；用作用域保护避免定时器重入后释放外层仍在使用的会话。
class PollScope {
public:
    PollScope() { g_pollInProgress = true; }
    ~PollScope() { g_pollInProgress = false; }
};

// ---------------------------------------------------------------- DPI

void EnableDpiAwareness() {
    // Prefer Per-Monitor V2 (Win10 1703+), fall back to system awareness.
    if (HMODULE user32 = GetModuleHandleW(L"user32.dll")) {
        using SetContextFn = BOOL(WINAPI*)(HANDLE);
        if (auto fn = reinterpret_cast<SetContextFn>(
                GetProcAddress(user32, "SetProcessDpiAwarenessContext"))) {
            if (fn(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2))
                return;
        }
    }
    SetProcessDPIAware();
}

// ------------------------------------------------------------ settings

// 配置对话框的变更回调：任何设置变化立即生效并持久化。
void OnSettingsApply(const Config& config, bool autoStart, void*) {
    g_config  = config;
    g_enabled = config.followCaret;
    if (!g_enabled)
        g_tip.Hide();
    g_tip.ApplyConfig(config);
    SetAutoStart(autoStart);
    SaveConfig(config);
}

void ShowSettings() {
    ShowSettingsDialog(g_hInstance, g_hwndMsg,
                       g_config, IsAutoStartEnabled(),
                       &OnSettingsApply, nullptr);
}

// ---------------------------------------------------------- tray icon

// Draws the tray icon at runtime (red square with a white "中"),
// so the binary needs no embedded resources.
HICON CreateTrayIcon() {
    const int size = GetSystemMetrics(SM_CXSMICON);

    HDC hdcScreen = GetDC(nullptr);
    HDC hdcColor  = CreateCompatibleDC(hdcScreen);
    HDC hdcMask   = CreateCompatibleDC(hdcScreen);

    HBITMAP hbmColor = CreateCompatibleBitmap(hdcScreen, size, size);
    HBITMAP hbmMask  = CreateBitmap(size, size, 1, 1, nullptr);

    HGDIOBJ oldColor = SelectObject(hdcColor, hbmColor);
    RECT rc{ 0, 0, size, size };
    HBRUSH bg = CreateSolidBrush(RGB(0xE5, 0x39, 0x35));
    FillRect(hdcColor, &rc, bg);
    DeleteObject(bg);

    HFONT font = CreateFontW(-MulDiv(11, size, 16), 0, 0, 0, FW_BOLD,
                             FALSE, FALSE, FALSE, DEFAULT_CHARSET,
                             OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                             CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_SWISS,
                             L"Microsoft YaHei UI");
    HGDIOBJ oldFont = SelectObject(hdcColor, font);
    SetBkMode(hdcColor, TRANSPARENT);
    SetTextColor(hdcColor, RGB(0xFF, 0xFF, 0xFF));
    DrawTextW(hdcColor, L"中", 1, &rc, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
    SelectObject(hdcColor, oldFont);
    DeleteObject(font);
    SelectObject(hdcColor, oldColor);

    // AND mask: 0 bits keep the color bitmap -> fully opaque icon.
    HGDIOBJ oldMask = SelectObject(hdcMask, hbmMask);
    BitBlt(hdcMask, 0, 0, size, size, nullptr, 0, 0, BLACKNESS);
    SelectObject(hdcMask, oldMask);

    DeleteDC(hdcMask);
    DeleteDC(hdcColor);
    ReleaseDC(nullptr, hdcScreen);

    ICONINFO ii{};
    ii.fIcon    = TRUE;
    ii.hbmMask  = hbmMask;
    ii.hbmColor = hbmColor;
    HICON icon = CreateIconIndirect(&ii);

    DeleteObject(hbmColor);
    DeleteObject(hbmMask);
    return icon;
}

void TrayAdd() {
    NOTIFYICONDATAW nid{ sizeof(nid) };
    nid.hWnd             = g_hwndMsg;
    nid.uID              = 1;
    nid.uFlags           = NIF_MESSAGE | NIF_ICON | NIF_TIP | NIF_SHOWTIP;
    nid.uCallbackMessage = kTrayMessage;
    nid.hIcon            = g_trayIcon;
    lstrcpynW(nid.szTip, L"MushIMTip - 输入法状态提示", static_cast<int>(std::size(nid.szTip)));
    Shell_NotifyIconW(NIM_ADD, &nid);
    nid.uVersion = NOTIFYICON_VERSION_4;
    Shell_NotifyIconW(NIM_SETVERSION, &nid);
}

void TrayRemove() {
    NOTIFYICONDATAW nid{ sizeof(nid) };
    nid.hWnd = g_hwndMsg;
    nid.uID  = 1;
    Shell_NotifyIconW(NIM_DELETE, &nid);
}

// ------------------------------------------------------------- polling

void Poll() {
    // KillTimer 不会删除已排队的 WM_TIMER，菜单期间仍需显式跳过。
    if (g_menuOpen || g_pollInProgress || g_shuttingDown || IsSettingsDialogOpen())
        return;
    PollScope pollScope;

    // helper 共享输入活动时间戳（helper 据此 60/300ms 节流）。
    PublishCaretHelperActivity();

    if (!g_enabled) {
        g_tip.Hide();
        return;
    }

    // 廉价通道：系统光标（GetGUIThreadInfo），每轮都查。
    if (CaretPos caret = QueryCaretPosSystem(); caret.valid) {
        g_tip.ShowState(QueryImeState(), CapsLockOn(), caret);
        return;
    }

    // 昂贵通道：跨进程 UIA/MSAA。两次探测之间保持现状——既不打扰前台
    // 进程，也让已显示的提示不至于闪烁。
    if (!ShouldPollRemote())
        return;

    if (CaretPos caret = QueryCaretPosRemote(); caret.valid) {
        g_tip.ShowState(QueryImeState(), CapsLockOn(), caret);
        DebugLog(L"[poll] remote caret x=%ld y=%ld h=%d",
                 caret.anchor.x, caret.anchor.y, caret.height);
    } else {
        g_tip.Hide();
    }
}

// --------------------------------------------------------------- menu

void ShowTrayMenu() {
    if (g_menuOpen || g_shuttingDown)
        return;

    DebugLog(L"[menu] ShowTrayMenu enter, hwndMsg=%p", (void*)g_hwndMsg);
    HMENU menu = CreatePopupMenu();
    if (!menu)
        return;

    AppendMenuW(menu, MF_STRING, IDM_SETTINGS, L"设置(&S)...");
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, MF_STRING, IDM_EXIT, L"退出(&X)");

    POINT pt;
    GetCursorPos(&pt);

    // 菜单的模态循环仍会分发消息，暂停轮询并屏蔽重复的托盘回调。
    g_menuOpen = true;
    KillTimer(g_hwndMsg, kTimerId);
    g_tip.Hide();

    // SetForegroundWindow 需要真实（可激活的）窗口；主窗口现在是隐藏的
    // 普通顶层窗口，具备激活能力。
    SetForegroundWindow(g_hwndMsg);
    const UINT command = TrackPopupMenu(menu, TPM_RIGHTBUTTON | TPM_RETURNCMD | TPM_NONOTIFY,
                                       pt.x, pt.y, 0, g_hwndMsg, nullptr);
    DebugLog(L"[menu] TrackPopupMenu returned");
    PostMessageW(g_hwndMsg, WM_NULL, 0, 0);
    DestroyMenu(menu);
    g_menuOpen = false;

    // 退出会销毁窗口；命令必须在菜单清理后再交给外层消息循环执行。
    if (!g_shuttingDown) {
        if (command != 0)
            PostMessageW(g_hwndMsg, WM_COMMAND, command, 0);
        SetTimer(g_hwndMsg, kTimerId, kPollIntervalMs, nullptr);
    }
}

// ---------------------------------------------------------- window proc

LRESULT CALLBACK MainWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    if (msg == g_taskbarCreated) {
        // Explorer restarted: re-register the tray icon.
        TrayAdd();
        return 0;
    }

    switch (msg) {
    case WM_TIMER:
        if (wParam == kTimerId)
            Poll();
        return 0;

    case kTrayMessage:
        if (LOWORD(lParam) == WM_RBUTTONUP || LOWORD(lParam) == WM_CONTEXTMENU)
            ShowTrayMenu();
        return 0;

    case WM_COMMAND:
        switch (LOWORD(wParam)) {
        case IDM_SETTINGS:
            ShowSettings();
            return 0;
        case IDM_EXIT:
            DestroyWindow(hwnd);
            return 0;
        }
        break;

    case WM_DESTROY:
        g_shuttingDown = true;
        KillTimer(hwnd, kTimerId);
        TrayRemove();
        StopCaretHelper();
        g_tip.Destroy();
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

} // namespace

// ------------------------------------------------------------- entry

int WINAPI wWinMain(HINSTANCE hInstance, HINSTANCE, PWSTR, int) {
    DebugLogInit();
    EnableDpiAwareness();

    // UI Automation fallback needs COM on this thread.
    HRESULT comHr = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);

    HANDLE mutex = CreateMutexW(nullptr, TRUE, L"Local\\MushIMTip.SingleInstance");
    if (!mutex)
        return 1;
    if (GetLastError() == ERROR_ALREADY_EXISTS) {
        CloseHandle(mutex);
        return 0; // already running
    }

    g_hInstance = hInstance;
    g_taskbarCreated = RegisterWindowMessageW(L"TaskbarCreated");

    // 键盘/鼠标活动时间戳：驱动远程探测的自适应节奏。
    input_monitor::Start();

    // pwsh helper 通道（Chromium 系应用的 web 光标，见 caret_helper.h）。
    StartCaretHelper();

    g_config  = LoadConfig();
    g_enabled = g_config.followCaret;

    if (!g_tip.Create(hInstance))
        return 1;
    g_tip.ApplyConfig(g_config);

    WNDCLASSEXW wc{};
    wc.cbSize        = sizeof(wc);
    wc.lpfnWndProc   = &MainWndProc;
    wc.hInstance     = hInstance;
    wc.lpszClassName = kClassName;
    if (!RegisterClassExW(&wc))
        return 1;

    // 主窗口用普通隐藏窗口而非 message-only（HWND_MESSAGE）：
    // message-only 窗口不能 SetForegroundWindow / 接收激活，导致托盘菜单
    // 无法以前台状态弹出（瞬间消失）、菜单项点击无效。隐藏窗口不显示、
    // 无任务栏按钮，但具备完整的窗口交互能力。
    g_hwndMsg = CreateWindowExW(0, kClassName, kAppName, 0,
                                0, 0, 0, 0,
                                nullptr, nullptr, hInstance, nullptr);
    if (!g_hwndMsg)
        return 1;

    g_trayIcon = CreateTrayIcon();
    TrayAdd();
    SetTimer(g_hwndMsg, kTimerId, kPollIntervalMs, nullptr);

    MSG msg;
    while (GetMessageW(&msg, nullptr, 0, 0)) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }

    if (g_trayIcon)
        DestroyIcon(g_trayIcon);
    ReleaseMutex(mutex);
    CloseHandle(mutex);
    if (SUCCEEDED(comHr))
        CoUninitialize();
    return 0;
}

} // namespace mushimtip

// Global entry point expected by the linker (wWinMainCRTStartup).
int WINAPI wWinMain(HINSTANCE hInstance, HINSTANCE hPrevInstance,
                    PWSTR lpCmdLine, int nCmdShow) {
    return mushimtip::wWinMain(hInstance, hPrevInstance, lpCmdLine, nCmdShow);
}
