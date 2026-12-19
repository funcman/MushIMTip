#pragma once

#include <Windows.h>

#include "ime.h"

namespace mushimtip {

// 光标探测辅助进程（pwsh）通道。
//
// Chromium 系应用（VS Code / Chrome / Electron）按客户端进程下发 UIA web 树，
// 原生 C++ 客户端只能拿到顶层窗口元素；实测 pwsh.exe / powershell.exe 宿主
// 内的 UIA legacy 平面 API 能拿到完整树与光标矩形（详见 NOTES.md 2026-12-08
// 第二轮调查）。本模块启动 scripts/helper.ps1（需 pwsh），经内存映射文件
// 交换数据：
//   MushIMTip.Activity.MM（本进程写）：lastKeyTick / lastClickTick / heldMask /
//     magic / shutdownFlag / mainPid —— 供 helper 自适应节流与退出检测。
//   MushIMTip.Caret.V2.MM（helper 写）：magic / helperTick / valid / x / y / h /
//     foregroundLow / foregroundHigh / source / sequence。
// 探测算法由 MushIMTipCaret.dll 提供：IA2 光标偏移、UIA TextPattern2、字符范围。
// helper 不可用（无 pwsh、启动失败）时本通道静默禁用，行为退回原生三通道。

class CaretHelper {
public:
    // 定位 pwsh 并启动 helper；失败静默（Enabled() 为 false）。
    void Start();
    // 通知 helper 退出并等待片刻（关机/退出流程调用）。
    void Stop();

    bool Enabled() const { return m_caretView != nullptr; }

    // 每个轮询 tick 调用：把输入活动时间戳写给 helper（helper 据此节流）。
    void PublishActivity(DWORD lastKeyTick, DWORD lastClickTick, bool mouseHeld);

    // 读取 helper 最近一次光标结果。要求结果新鲜（helperTick 距今
    // kCaretMaxAgeMs 内且 valid），快照完整且属于当前前台窗口；否则返回 false。
    bool ReadSharedCaret(CaretPos& caret);

private:
    HANDLE m_caretMap    = nullptr;
    HANDLE m_activityMap = nullptr;
    HANDLE m_caretView   = nullptr;
    HANDLE m_activityView = nullptr;
    HANDLE m_helperProcess = nullptr;
};

} // namespace mushimtip
