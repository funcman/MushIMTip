#pragma once

#include <Windows.h>

namespace mushimtip {

// Caps Lock（大写锁定）当前是否开启。轮询线程每轮调用一次，开销很小。
bool CapsLockOn();

// Caps Lock 状态的跟踪逻辑：纯状态机，不直接调用系统 API（钩子计数和系统采样
// 由 CapsLockOn 喂进来）。单独暴露出来是为了能脱离真实键盘做验证。
//
//   钩子计数  低级键盘钩子看到的 Caps Lock 按下次数，每按一次开关状态必然翻转；
//             钩子看不到锁屏、安全桌面、管理员窗口里的按下。
//   系统采样  新建线程读到的 GetKeyState（此刻的系统状态），用来取初始状态，
//             并纠正钩子漏掉的按下。
class CapsLockTracker {
public:
    struct Input {
        ULONG presses = 0;          // 钩子看到的 Caps Lock 按下累计次数
        bool  hookInstalled = true; // 键盘钩子是否已安装
        bool  sampleReady = false;  // 有一份已完成的系统采样
        bool  sampleValue = false;  // 采样结果：Caps Lock 是否开启
        ULONG sampleGen = 0;        // 已启动的系统采样次数
        DWORD now = 0;              // GetTickCount()
    };

    // 返回当前状态。*needSample 为 true 时调用方应启动一次新的系统采样
    // （启动成功后 sampleGen 加一）。
    bool Update(const Input& in, bool* needSample);

    // 采样器是否已被证明可用（诊断用）。
    bool Proved() const { return m_proved; }

private:
    bool  m_started = false;
    bool  m_hasState = false;    // 已拿到初始状态
    bool  m_caps = false;
    ULONG m_seenPresses = 0;
    ULONG m_minGen = 0;          // “最近一次按下之后才启动”的采样序号下限
    bool  m_checkPending = false;
    DWORD m_checkAt = 0;
    bool  m_proved = false;
    DWORD m_lastResync = 0;
};

} // namespace mushimtip
