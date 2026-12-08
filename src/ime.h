#pragma once

#include <Windows.h>

namespace mushimtip {

// IME conversion state of the focused control in the foreground thread.
enum class ImeState {
    English, // IME closed / alphanumeric mode, or the layout has no IME at all
    Chinese, // IME open and in a native (e.g. Chinese) conversion mode
};

// Where the text caret of the foreground thread currently is.
struct CaretPos {
    bool  valid = false; // a caret exists and is currently visible (blinking on)
    POINT anchor{};      // screen coordinates of the caret's bottom-left corner
    int   height = 0;    // caret height in pixels
};

// Cheap probe: the system caret of the foreground thread via GetGUIThreadInfo.
// Works across processes as long as the target window belongs to the same
// desktop and is not elevated above us. Runs on every poll tick.
CaretPos QueryCaretPosSystem();

// Expensive probe: cross-process UIA + MSAA fallback. Only call this when
// ShouldPollRemote() returned true — the calls land in the foreground app's
// accessibility provider (very expensive for Chromium/Electron apps), so the
// cadence is gated on input activity.
CaretPos QueryCaretPosRemote();

// Whether this poll tick should run the expensive remote probe. Fast while
// the user is typing or just clicked; slow while idle or holding a mouse
// button (dragging). Foreground switches trigger an immediate probe.
bool ShouldPollRemote();

ImeState QueryImeState();

// 光标探测辅助进程（pwsh helper）生命周期，见 caret_helper.h。
// StartCaretHelper 在入口处调用一次；StopCaretHelper 在退出流程调用。
void StartCaretHelper();
void StopCaretHelper();

// 每个 Poll tick 把输入活动时间戳共享给 helper（无条件调用）。
void PublishCaretHelperActivity();

} // namespace mushimtip
