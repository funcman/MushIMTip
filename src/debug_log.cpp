#include "debug_log.h"

#include <Windows.h>

#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <share.h> // _SH_DENYNO

namespace mushimtip {

namespace {

FILE* g_log = nullptr;

} // namespace

void DebugLogInit() {
    // 启用方式二选一：环境变量 MUSHIMTIP_LOG=1，或存在 exe 旁边的
    // MushIMTip.log.on 标记文件。日志写在 exe 旁边，方便查找与清理。
    wchar_t flag[8] = {};
    const bool envOn = GetEnvironmentVariableW(L"MUSHIMTIP_LOG", flag, 8) != 0 && flag[0] != L'0';

    wchar_t module[MAX_PATH] = {};
    if (GetModuleFileNameW(nullptr, module, MAX_PATH) == 0)
        return;
    wchar_t* slash = wcsrchr(module, L'\\');
    if (!slash)
        return;
    *slash = L'\0';

    wchar_t marker[MAX_PATH] = {};
    swprintf_s(marker, L"%s\\MushIMTip.log.on", module);
    if (!envOn && GetFileAttributesW(marker) == INVALID_FILE_ATTRIBUTES)
        return;

    wchar_t path[MAX_PATH] = {};
    swprintf_s(path, L"%s\\MushIMTip.log", module);

    // 共享模式打开，外部工具（或本工具的其他实例）可以随时读取。
    g_log = _wfsopen(path, L"a", _SH_DENYNO);
    if (!g_log)
        g_log = nullptr;

    SYSTEMTIME st;
    GetLocalTime(&st);
    fwprintf(g_log, L"---- %04u-%02u-%02u %02u:%02u:%02u pid=%lu ----\n",
             st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond,
             GetCurrentProcessId());
    fflush(g_log);
}

void DebugLog(const wchar_t* fmt, ...) {
    if (!g_log)
        return;

    va_list args;
    va_start(args, fmt);
    vfwprintf(g_log, fmt, args);
    va_end(args);
    fputwc(L'\n', g_log);
    fflush(g_log);
}

} // namespace mushimtip
