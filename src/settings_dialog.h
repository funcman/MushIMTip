#pragma once

#include <Windows.h>

#include "config.h"

namespace mushimtip {

// 配置变更回调：对话框中任一设置变化即触发（所见即所得）。
using SettingsApplyCallback = void (*)(const Config& config, bool autoStart, void* userData);

// 打开（或激活已打开的）配置窗口。非模态，全局最多一个实例。
void ShowSettingsDialog(HINSTANCE hInstance, HWND owner,
                        const Config& config, bool autoStart,
                        SettingsApplyCallback onApply, void* userData);

// 设置窗口当前是否打开。Poll 在其打开期间跳过轮询，避免跨进程查询
// 阻塞同线程的消息处理使窗口失去响应。
bool IsSettingsDialogOpen();

} // namespace mushimtip
