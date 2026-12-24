#pragma once

#include <Windows.h>

namespace mushimtip {
namespace input_monitor {

// Installs low-level keyboard / mouse hooks on a dedicated thread whose only
// job is recording timestamps, then pumps messages for the lifetime of the
// process. The hook procedures do no work beyond storing a tick, so they
// never delay system input delivery.
void Start();

// GetTickCount() of the most recent key-down (0 = none seen yet).
DWORD LastKeyboardTick();

// GetTickCount() of the most recent mouse button press (0 = none seen yet).
// Mouse moves are deliberately NOT tracked: hovering must not count as
// "the caret may have moved" activity.
DWORD LastClickTick();

// True while any mouse button is held down (dragging windows / selecting
// text). Polling the expensive cross-process caret channels while a button
// is held competes with the dragged foreground app's modal move loop and
// makes the whole desktop feel sluggish, so callers drop to a slow cadence.
bool MouseButtonsHeld();

// 钩子观察到的 Caps Lock 键按下累计次数（只增不减）。
ULONG CapsLockPressCount();

// 键盘钩子是否安装成功。
bool KeyboardHookInstalled();

} // namespace input_monitor
} // namespace mushimtip
