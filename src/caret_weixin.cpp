#include "caret_weixin.h"

#include <imm.h>
#include <cstdio>

namespace {

constexpr DWORD requestMagic = 0x57435431;
volatile LONG nextRequestId = 0;

struct CaretRequest {
    DWORD magic;
    HWND foreground;
    RECT rect;
    volatile LONG valid;
};

UINT getQueryMessage() {
    static const UINT message = RegisterWindowMessageW(L"MushIMTip.WeixinCaret.Query.V1");
    return message;
}

void getMapName(wchar_t (&name)[96], DWORD processId, DWORD threadId) {
    swprintf_s(name, L"Local\\MushIMTip.WeixinCaret.%lu.%lu", processId, threadId);
}

bool readInputCaret(HWND foreground, RECT& rect) {
    const HWND focus = GetFocus();
    if (!focus || GetAncestor(focus, GA_ROOT) != foreground)
        return false;
    // Qt 在非输入控件获得焦点时解除输入法上下文，避免在聊天列表等区域沿用旧坐标。
    HIMC inputContext = ImmGetContext(focus);
    if (!inputContext)
        return false;
    CANDIDATEFORM candidate{};
    const bool hasCandidate = ImmGetCandidateWindow(inputContext, 0, &candidate) != FALSE;
    COMPOSITIONFORM composition{};
    const bool hasComposition = ImmGetCompositionWindow(inputContext, &composition) != FALSE;
    ImmReleaseContext(focus, inputContext);

    GUITHREADINFO info{sizeof(info)};
    POINT point{};
    const int defaultHeight = MulDiv(16, static_cast<int>(GetDpiForWindow(focus)), 96);
    int height = defaultHeight;
    if (hasCandidate && candidate.dwStyle == CFS_EXCLUDE &&
        candidate.rcArea.bottom > candidate.rcArea.top &&
        candidate.rcArea.bottom - candidate.rcArea.top <= 400)
        height = candidate.rcArea.bottom - candidate.rcArea.top;

    // Qt 可能维护透明的 2×2 系统光标，不能以其高度作为文本行高。
    if (GetGUIThreadInfo(GetCurrentThreadId(), &info) && info.hwndCaret && GetCaretPos(&point)) {
        if (!ClientToScreen(info.hwndCaret, &point))
            return false;
    } else if (hasCandidate && candidate.dwStyle == CFS_EXCLUDE &&
               candidate.rcArea.bottom > candidate.rcArea.top) {
        point = POINT{candidate.rcArea.left, candidate.rcArea.top};
        if (!ClientToScreen(focus, &point))
            return false;
    } else if (hasComposition &&
               (composition.dwStyle == CFS_POINT || composition.dwStyle == CFS_FORCE_POSITION)) {
        point = composition.ptCurrentPos;
        if (!ClientToScreen(focus, &point))
            return false;
    } else {
        return false;
    }
    rect = RECT{point.x, point.y, point.x, point.y + height};
    return height >= 2 && height <= 400;
}

} // namespace

// Windows 只将本模块加载到指定的微信 UI 线程；回调不读取聊天内容、不修改输入。
extern "C" __declspec(dllexport) LRESULT CALLBACK weixinCaretHook(int code, WPARAM wParam, LPARAM lParam) {
    if (code == HC_ACTION && lParam) {
        const auto* message = reinterpret_cast<const CWPSTRUCT*>(lParam);
        if (message->message == getQueryMessage()) {
            wchar_t name[96] = {};
            getMapName(name, static_cast<DWORD>(message->wParam), static_cast<DWORD>(message->lParam));
            HANDLE map = OpenFileMappingW(FILE_MAP_ALL_ACCESS, FALSE, name);
            if (map) {
                auto* request = static_cast<CaretRequest*>(MapViewOfFile(
                    map, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(CaretRequest)));
                if (request) {
                    RECT rect{};
                    if (request->magic == requestMagic && request->foreground == GetForegroundWindow() &&
                        readInputCaret(request->foreground, rect)) {
                        request->rect = rect;
                        InterlockedExchange(&request->valid, 1);
                    }
                    UnmapViewOfFile(request);
                }
                CloseHandle(map);
            }
        }
    }
    return CallNextHookEx(nullptr, code, wParam, lParam);
}

namespace {

struct HookClient {
    HANDLE map = nullptr;
    CaretRequest* request = nullptr;
    HHOOK hook = nullptr;
    DWORD targetThread = 0;
    DWORD requestId = 0;

    ~HookClient() {
        if (hook)
            UnhookWindowsHookEx(hook);
        clearRequest();
    }

    void clearHook() {
        if (hook)
            UnhookWindowsHookEx(hook);
        hook = nullptr;
        targetThread = 0;
    }

    void clearRequest() {
        if (request)
            UnmapViewOfFile(request);
        if (map)
            CloseHandle(map);
        request = nullptr;
        map = nullptr;
    }

    bool prepareRequest(DWORD thread) {
        if (!map) {
            requestId = static_cast<DWORD>(InterlockedIncrement(&nextRequestId));
            wchar_t name[96] = {};
            getMapName(name, GetCurrentProcessId(), requestId);
            map = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0,
                                     sizeof(CaretRequest), name);
            if (map)
                request = static_cast<CaretRequest*>(MapViewOfFile(
                    map, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(CaretRequest)));
        }
        if (!request) {
            clearRequest();
            return false;
        }
        if (targetThread != thread || !hook) {
            clearHook();
            HMODULE module = nullptr;
            if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                                    GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                                    reinterpret_cast<LPCWSTR>(&weixinCaretHook), &module))
                return false;
            hook = SetWindowsHookExW(WH_CALLWNDPROC, &weixinCaretHook, module, thread);
            if (!hook)
                return false;
            targetThread = thread;
        }
        return true;
    }
};

} // namespace

bool queryWeixinCaret(HWND foreground, RECT& rect) {
    thread_local HookClient client;
    if (!isWeixinWindow(foreground)) {
        client.clearHook();
        return false;
    }
    const DWORD thread = GetWindowThreadProcessId(foreground, nullptr);
    if (!thread || !client.prepareRequest(thread))
        return false;
    // 超时后旧请求可能仍在处理，放弃该线程钩子，下一次不复用未完成的快照。
    client.request->magic = requestMagic;
    client.request->foreground = foreground;
    InterlockedExchange(&client.request->valid, 0);
    DWORD_PTR result = 0;
    if (!SendMessageTimeoutW(foreground, getQueryMessage(), GetCurrentProcessId(),
                             client.requestId, SMTO_ABORTIFHUNG | SMTO_BLOCK, 50, &result)) {
        client.clearHook();
        client.clearRequest();
        return false;
    }
    if (InterlockedCompareExchange(&client.request->valid, 0, 0) != 1 ||
        GetForegroundWindow() != foreground)
        return false;
    rect = client.request->rect;
    return true;
}
