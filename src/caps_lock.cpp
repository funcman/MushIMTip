#include "caps_lock.h"

#include <atomic>

#include "input_monitor.h"

// Caps Lock 开关状态的读法（实测结论见 NOTES.md）：
//
//   - GetAsyncKeyState(VK_CAPITAL) 的低位是“自上次读取以来是否按下”，读一次就
//     清零，轮询只会闪一下，不能表示开关状态。
//   - GetKeyState 读的是调用线程消息队列里的键盘状态。队列创建时从系统状态拷贝
//     一次，之后只随本线程处理键盘消息更新；提示窗的轮询线程是隐藏窗口，收不到
//     键盘消息，读数停在启动那一刻。
//
// 所以以低级键盘钩子看到的 Caps Lock 按下事件为准（每按一次翻转一次）。初始状态
// 以及钩子看不到的按下（锁屏、UAC 安全桌面、管理员窗口）用“新建线程读
// GetKeyState”补：新建线程的队列刚创建，读到的是此刻的系统状态。
//
// 采样器要先证明可用才用来纠正：它报告过“开”就说明读到的确实是系统状态（不是
// 恒为关的无效读数），此后周期采样。最坏情况只是不启用纠正，普通按键仍由钩子
// 实时跟踪。

namespace mushimtip {

namespace {

constexpr DWORD kSettleMs = 30;          // 钩子看到按下后，等系统状态落定再采样
constexpr DWORD kResyncIntervalMs = 500; // 采样器证明可用后的周期采样间隔

std::atomic<bool>  g_sampling{false};     // 采样线程在跑
std::atomic<bool>  g_sampleReady{false};  // 最近一次采样已完成
std::atomic<bool>  g_sampleValue{false};
std::atomic<ULONG> g_sampleGen{0};        // 已启动的采样次数（只有轮询线程读写）

DWORD WINAPI SampleThread(LPVOID) {
    MSG msg;
    PeekMessageW(&msg, nullptr, 0, 0, PM_NOREMOVE); // 创建本线程的消息队列
    g_sampleValue.store((GetKeyState(VK_CAPITAL) & 0x0001) != 0, std::memory_order_relaxed);
    g_sampleReady.store(true, std::memory_order_release);
    g_sampling.store(false, std::memory_order_release);
    return 0;
}

// 启动一次采样；上一次还没回来就放弃本次。立即返回，不阻塞轮询线程。
void StartSample() {
    bool expected = false;
    if (!g_sampling.compare_exchange_strong(expected, true, std::memory_order_acq_rel))
        return;
    g_sampleReady.store(false, std::memory_order_relaxed);
    HANDLE thread = CreateThread(nullptr, 0, &SampleThread, nullptr, 0, nullptr);
    if (thread) {
        g_sampleGen.fetch_add(1, std::memory_order_acq_rel);
        CloseHandle(thread);
    } else {
        g_sampling.store(false, std::memory_order_release);
    }
}

} // namespace

bool CapsLockTracker::Update(const Input& in, bool* needSample) {
    *needSample = false;

    if (!m_started) {
        m_started = true;
        m_seenPresses = in.presses;
        m_minGen = in.sampleGen + 1;
        m_proved = !in.hookInstalled; // 没有钩子时只能相信采样
        *needSample = true;
    }

    if (in.presses != m_seenPresses) {
        // 钩子看到了 Caps Lock 按下：开关状态必然翻转。
        if ((in.presses - m_seenPresses) & 1u)
            m_caps = !m_caps;
        m_seenPresses = in.presses;
        m_minGen = in.sampleGen + 1; // 此前启动的采样都是按下之前的旧结果
        m_checkPending = true;
        m_checkAt = in.now + kSettleMs;
    }

    // 只认“最近一次按下之后才启动”的采样。
    if (in.sampleReady && in.sampleGen >= m_minGen) {
        const bool sample = in.sampleValue;
        if (!m_hasState) {
            m_caps = sample; // 第一份采样：初始状态
            m_hasState = true;
        } else if (sample != m_caps && (sample || m_proved)) {
            // 与钩子推导的状态不一致：钩子漏掉过按下，以系统状态为准。
            // 采样器还没证明可用且采样为“关”时，无法区分“采样器恒为关”和
            // “钩子漏按”，保持钩子推导的状态。
            m_caps = sample;
        }
        if (sample)
            m_proved = true;
        m_checkPending = false;
    }

    // 钩子看到按下后取一份采样：采样器未证明时靠它找证据，已证明时用来确认。
    if (m_checkPending && static_cast<LONG>(in.now - m_checkAt) >= 0 &&
        in.sampleGen < m_minGen) {
        *needSample = true;
    }

    // 采样器已证明可用：周期采样，纠正钩子看不到的按下。
    if (m_proved && in.now - m_lastResync >= kResyncIntervalMs) {
        m_lastResync = in.now;
        *needSample = true;
    }

    return m_caps;
}

bool CapsLockOn() {
    static CapsLockTracker tracker;

    CapsLockTracker::Input in;
    in.presses = input_monitor::CapsLockPressCount();
    in.hookInstalled = input_monitor::KeyboardHookInstalled();
    in.sampleReady = g_sampleReady.load(std::memory_order_acquire);
    in.sampleGen = g_sampleGen.load(std::memory_order_relaxed);
    in.sampleValue = g_sampleValue.load(std::memory_order_relaxed);
    in.now = GetTickCount();

    bool needSample = false;
    const bool on = tracker.Update(in, &needSample);
    if (needSample)
        StartSample();
    return on;
}

} // namespace mushimtip
