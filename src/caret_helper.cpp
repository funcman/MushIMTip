#include "caret_helper.h"

#include <cstdio> // swprintf_s

#include "debug_log.h"

namespace mushimtip {

namespace {

// 共享内存 magic（'TIMI'），与 scripts/helper.ps1 中的 $mushMagic 一致。
constexpr int kSharedMagic = 0x4D494D54;
constexpr int kCaretMagic = 0x4D494D55;
constexpr DWORD kCaretMapBytes = 10 * sizeof(int);

// Activity 布局（int32 × 8）：
//   [0] lastKeyTick [1] lastClickTick [2] heldMask
//   [3] magic [4] shutdownFlag [5] mainPid
// Caret V2 布局（int32 × 10）：
//   [0] magic [1] helperTick [2] valid [3] x [4] y [5] h
//   [6] foregroundLow [7] foregroundHigh [8] source [9] sequence

// helper 空闲节流 300ms、主程序远端轮询 300ms，最坏叠加 ~600ms；
// 空闲期光标本就不动，700ms 内的结果都可安全采用。
constexpr DWORD kCaretMaxAgeMs = 700;

// 定位 pwsh.exe：SearchPath（PATH / scoop shims 都覆盖），其次 scoop 默认位置。
bool FindPwsh(wchar_t* path, DWORD cch) {
    if (SearchPathW(nullptr, L"pwsh.exe", nullptr, cch, path, nullptr) > 0)
        return true;

    wchar_t home[MAX_PATH] = {};
    if (GetEnvironmentVariableW(L"USERPROFILE", home, MAX_PATH) > 0) {
        if (swprintf_s(path, cch, L"%s\\scoop\\shims\\pwsh.exe", home) > 0 &&
            GetFileAttributesW(path) != INVALID_FILE_ATTRIBUTES)
            return true;
    }
    return false;
}

// helper.ps1 与 exe 同目录（构建时由 CMake 复制）。
bool FindHelperScript(wchar_t* path, DWORD cch) {
    wchar_t module[MAX_PATH] = {};
    if (GetModuleFileNameW(nullptr, module, MAX_PATH) == 0)
        return false;
    wchar_t* slash = wcsrchr(module, L'\\');
    if (!slash)
        return false;
    *slash = L'\0';
    return swprintf_s(path, cch, L"%s\\helper.ps1", module) > 0 &&
           GetFileAttributesW(path) != INVALID_FILE_ATTRIBUTES;
}

} // namespace

void CaretHelper::Start() {
    wchar_t pwsh[MAX_PATH] = {};
    wchar_t script[MAX_PATH] = {};
    if (!FindPwsh(pwsh, MAX_PATH)) {
        DebugLog(L"[helper] pwsh.exe not found; helper channel disabled");
        return;
    }
    if (!FindHelperScript(script, MAX_PATH)) {
        DebugLog(L"[helper] helper.ps1 not found next to exe; helper channel disabled");
        return;
    }

    // 共享内存：Activity 由本进程创建并写入，Caret 由本进程创建、helper 写入。
    m_activityMap = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE,
                                       0, 8 * sizeof(int), L"MushIMTip.Activity.MM");
    m_caretMap = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE,
                                    0, kCaretMapBytes, L"MushIMTip.Caret.V2.MM");
    if (!m_activityMap || !m_caretMap) {
        DebugLog(L"[helper] CreateFileMapping failed gle=%lu", GetLastError());
        return;
    }
    m_activityView = MapViewOfFile(m_activityMap, FILE_MAP_WRITE, 0, 0, 8 * sizeof(int));
    m_caretView = MapViewOfFile(m_caretMap, FILE_MAP_WRITE, 0, 0, kCaretMapBytes);
    if (!m_activityView || !m_caretView) {
        DebugLog(L"[helper] MapViewOfFile failed gle=%lu", GetLastError());
        return;
    }

    // 初始化 Activity 布局（先写 magic/shutdown/mainPid 再启动 helper）。
    auto* act = static_cast<volatile int*>(m_activityView);
    act[0] = 0;
    act[1] = 0;
    act[2] = 0;
    act[3] = kSharedMagic;
    act[4] = 0; // shutdownFlag
    act[5] = static_cast<int>(GetCurrentProcessId());

    // 启动 helper：经 cmd /c start 分离启动。
    // 关键：不能以本进程为直接父进程——UIA 客户端上下文会随父子进程关系
    // 传递（本机实测：直接子进程的 pwsh 与本进程一样只拿到 Chromium 顶层
    // 元素；经 cmd start 分离后的 pwsh 能拿到完整 web 树，见 NOTES.md）。
    wchar_t cmdline[MAX_PATH * 3] = {};
    swprintf_s(cmdline,
               L"cmd.exe /c start \"MushIMTip helper\" /min \"%s\" "
               L"-NoProfile -NonInteractive -ExecutionPolicy Bypass "
               L"-WindowStyle Hidden -File \"%s\"",
               pwsh, script);

    STARTUPINFOW si{};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESHOWWINDOW;
    si.wShowWindow = SW_HIDE;
    PROCESS_INFORMATION pi{};
    if (!CreateProcessW(nullptr, cmdline, nullptr, nullptr, TRUE,
                        CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi)) {
        DebugLog(L"[helper] CreateProcess(cmd) failed gle=%lu", GetLastError());
        return;
    }
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess); // cmd 立即退出；helper 经 mainPid 检测自行退出
    DebugLog(L"[helper] launched via cmd: %s", cmdline);
}

void CaretHelper::Stop() {
    if (m_activityView) {
        auto* act = static_cast<volatile int*>(m_activityView);
        act[4] = 1; // shutdownFlag
    }
    if (m_helperProcess) {
        // 给 helper 最多 2s 自行退出，超时强杀。
        if (WaitForSingleObject(m_helperProcess, 2000) != WAIT_OBJECT_0)
            TerminateProcess(m_helperProcess, 0);
        CloseHandle(m_helperProcess);
        m_helperProcess = nullptr;
    }
    if (m_activityView) { UnmapViewOfFile(m_activityView); m_activityView = nullptr; }
    if (m_caretView) { UnmapViewOfFile(m_caretView); m_caretView = nullptr; }
    if (m_activityMap) { CloseHandle(m_activityMap); m_activityMap = nullptr; }
    if (m_caretMap) { CloseHandle(m_caretMap); m_caretMap = nullptr; }
}

void CaretHelper::PublishActivity(DWORD lastKeyTick, DWORD lastClickTick, bool mouseHeld) {
    if (!m_activityView)
        return;
    auto* act = static_cast<volatile int*>(m_activityView);
    act[0] = static_cast<int>(lastKeyTick);
    act[1] = static_cast<int>(lastClickTick);
    act[2] = mouseHeld ? 1 : 0;
    // magic / shutdownFlag / mainPid 只在 Start 写入，此处不动。
}

bool CaretHelper::ReadSharedCaret(CaretPos& caret) {
    if (!m_caretView)
        return false;
    auto* data = static_cast<volatile int*>(m_caretView);
    const int sequence = data[9];
    if ((sequence & 1) != 0)
        return false;
    MemoryBarrier();
    const int magic = data[0];
    const int tick = data[1];
    const int valid = data[2];
    const int x = data[3], y = data[4], height = data[5];
    const ULONGLONG foregroundBits = static_cast<DWORD>(data[6]) |
        (static_cast<ULONGLONG>(static_cast<DWORD>(data[7])) << 32);
    const int source = data[8];
    MemoryBarrier();
    if (sequence != data[9] || magic != kCaretMagic ||
        reinterpret_cast<HWND>(static_cast<ULONG_PTR>(foregroundBits)) != GetForegroundWindow() ||
        height < 2 || height > 400)
        return false;
    const DWORD now = GetTickCount();
    // GetTickCount 环绕安全比较（50 天周期）。
    if (valid != 1 || static_cast<int>(now - static_cast<DWORD>(tick)) > static_cast<int>(kCaretMaxAgeMs) ||
        static_cast<int>(now - static_cast<DWORD>(tick)) < -1000)
        return false;

    caret.valid  = true;
    caret.anchor.x = x;
    caret.anchor.y = y;
    caret.height   = height;
    DebugLog(L"[helper] caret source=%d x=%d y=%d h=%d", source, x, y, height);
    return true;
}

} // namespace mushimtip
