#pragma once

#include <Windows.h>
#include <cwchar>

// 仅对新版微信的 Qt 窗口启用专用通道，其他 Qt 应用不受影响。
inline bool isWeixinWindow(HWND window) {
    wchar_t className[64] = {};
    if (!window || GetClassNameW(window, className, 64) == 0 ||
        std::wcsncmp(className, L"Qt", 2) != 0)
        return false;
    DWORD processId = 0;
    GetWindowThreadProcessId(window, &processId);
    HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, processId);
    if (!process)
        return false;
    wchar_t path[MAX_PATH] = {};
    DWORD length = MAX_PATH;
    const bool found = QueryFullProcessImageNameW(process, 0, path, &length) != FALSE;
    CloseHandle(process);
    const wchar_t* name = found ? std::wcsrchr(path, L'\\') : nullptr;
    return name && (_wcsicmp(name + 1, L"Weixin.exe") == 0 ||
                    _wcsicmp(name + 1, L"WeChat.exe") == 0);
}

bool queryWeixinCaret(HWND foreground, RECT& rect);
