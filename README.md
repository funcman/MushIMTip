# MushIMTip

跟随输入光标显示当前输入法状态（中文 / 英文 × 小写 / 大写）的 Win32 小工具，纯 Win32 + IMM 实现，无任何第三方依赖。

## 功能

- 在文本光标旁实时显示当前输入法状态，底色区分中 / 英，字符区分大小写（Caps Lock）：

  | 状态 | 小写（Caps Lock 关） | 大写（Caps Lock 开） |
  | --- | --- | --- |
  | IME 中文模式 | `中`（中文状态颜色，默认红） | `A`（同左） |
  | 英文模式或无 IME 布局 | `英`（英文状态颜色，默认蓝） | `A`（同左） |

- 光标消失时提示自动隐藏；背景跟随不透明度，文字与边框可选同步（默认开启）
- 系统托盘图标，右键菜单「设置…」打开配置窗口，改动即时生效并写入注册表（`HKCU\Software\MushIMTip`）：
  - 跟随输入光标、开机自启动、提示大小跟随光标高度
  - 缩放（50%–200%）、不透明度、文字和边框跟随不透明度
  - 中 / 英状态颜色（系统颜色选择对话框）
- Per-Monitor V2 DPI 感知；单实例运行

## 实现原理

主循环每 60ms 一轮，按输入活动自适应调节跨进程查询的频率（此前无条件的全速轮询是「开启后桌面变卡」的根源——跨进程 UIA 查询会在前台程序的辅助功能线程里执行，持续轮询等于持续打扰它）：

- **廉价通道**：系统光标（`GetGUIThreadInfo`），每轮都查，不受节流影响
- **昂贵通道**：UIA / MSAA 回退，按节奏节流——
  - 按键或鼠标点击后 600ms 内：与轮询同速（60ms），保证跟手
  - 其余空闲时间：300ms 一次
  - 按住鼠标按键期间（拖动窗口、拖选文本）：保持慢速，避免与前台程序的拖动模态循环抢 CPU
  - 前台窗口切换：立即探测一次
- 键盘/鼠标活动时间戳由 `input_monitor` 的低级钩子在独立线程记录（钩子回调只写一个时间戳，不阻塞系统输入）
- IME 状态查询带 100ms 短缓存；Caps Lock 状态由钩子计数加系统采样维护（见下）；提示窗位置尺寸不变时跳过 `SetWindowPos`（避免每轮重复触发置顶窗口的 Z 序运算）

光标位置按以下顺序逐级回退检测（前一个拿不到就用下一个）：

1. **系统光标**（`GetGUIThreadInfo` → `hwndCaret` / `rcCaret`）：传统 Win32 控件。`GUI_CARETBLINKING` 标志随闪烁相位开合，因此加了一个闪烁周期的宽限期，避免提示跟着光标一起闪
2. **UI Automation**（`TextPattern2::GetCaretRange` + 包围矩形；不支持 TextPattern2 的 provider 回退到「选区 → 字符展开」）：Chrome/Edge/Electron、新版记事本、WPF 等自绘光标的应用
   - 焦点元素与 TextPattern 做**会话缓存**，只在焦点变化（UIA focus-changed 事件携带的元素，或前台切换）时重建，而不是每轮重新解析——把每轮的跨进程调用从 4-6 次降到 2 次
   - 焦点变化事件的 sender 元素比 `GetFocusedElement` 更可靠（后者在部分 Chromium 应用上只返回顶层窗口元素）
3. **后台探测模块**（`MushIMTipCaret.dll` + `scripts/helper.ps1`，构建时部署到 exe 旁，需 PATH 或 scoop shims 中有 pwsh）：在独立 pwsh 中用 Windows SDK 类型化 COM 接口查询 IAccessible2 的光标偏移与字符位置，或明确请求 `TextPattern2Id` 后调用 `GetCaretRange`；只有零长度选区可用于字符范围回退，不直接把选区矩形当光标。探测线程启用 Per-Monitor V2 DPI 感知，结果为物理屏幕坐标。共享快照带前台窗口归属与序号校验，避免混读或沿用其他窗口坐标。仍使用 60/300ms 自适应节流，主程序退出时 helper 自动结束。
4. **MSAA**（`AccessibleObjectFromWindow` + `OBJID_CARET` + `accLocation`）：传统应用的最后回退通道；Chromium/Electron 统一使用后台探测，不在原生 UIA、helper 与 MSAA 之间切换。

**网页输入区域限制**：IAccessible2 通道要求可编辑状态，同时拒绝只读、禁用及不可见对象；Chromium 的 UIA 回退也须确认输入区域可编辑。普通网页正文、链接和按钮不会仅因存在文本插入点而显示提示，输入框和 `contenteditable` 编辑区仍可显示。

**Windows XAML 搜索框**：空的 `TextBox` 可能没有可用光标矩形。仅在控件确实获得焦点、可编辑、可见且内容为空时，提示贴输入框左下缘显示；输入文字后恢复真实光标定位。更高权限应用的内部控件可能无法读取，需让 MushIMTip 以相同权限运行。

**VS Code / Monaco**：`native-edit-context` 中的辅助文本会独立滚动，IAccessible2 的字符纵坐标可能偏离实际光标行，行末字符的横坐标也可能退到行首。后台模块使用折叠到光标的 UIA 范围横坐标、节点自身当前行矩形的纵坐标；有选中文字时根据活动端属性或 IA2 光标偏移确定实际活动端，兼容正向、反向及行尾选区，不修改真实选区。无法确定活动端时隐藏提示。光标移出可视区时节点退化为 1px 高，此时隐藏提示。补全列表项不作为输入光标使用。

**微信 4.x**：Qt 输入框统一由后台模块定位。UIA / IAccessible2 不可用时，仅针对 `Weixin.exe` / `WeChat.exe` 的 Qt 窗口安装 UI 线程钩子，在该线程内读取 `GetCaretPos`、`ImmGetCandidateWindow` 或 `ImmGetCompositionWindow`。透明的 2×2 系统光标使用候选区行高或 DPI 缩放后的默认行高；离开微信后卸载钩子，查询超时或非输入区域不显示提示。此通道需要主程序与微信架构一致、权限允许加载钩子模块。

定位结果带**合法性校验**：光标矩形必须是行高尺寸、且大致落在焦点元素（或焦点窗口客户区）范围内。范围外的坐标视为过期/伪造数据（典型：Chromium 伪光标停在上一个控件位置），直接丢弃而不显示——宁可隐藏也不跑偏。

IME 状态通过 `ImmGetDefaultIMEWnd` + `WM_IME_CONTROL`（`IMC_GETOPENSTATUS` / `IMC_GETCONVERSIONMODE`）查询；无 IME 的键盘布局（如纯英文）按英文状态显示。

大小写取 Caps Lock 的开关状态（`caps_lock.cpp`），不随 Shift 变化。`GetAsyncKeyState(VK_CAPITAL)` 的低位读一次就清零，不能用来轮询开关状态，所以以低级键盘钩子看到的 Caps Lock 按下为准，每按一次翻转一次；初始状态和钩子看不到的按下（锁屏、UAC 安全桌面、管理员窗口）用新建线程读 `GetKeyState` 纠正——新线程的消息队列刚创建，读到的是此刻的系统状态。采样器报告过“开”之后才用于纠正。

提示窗为置顶、不可激活、点击穿透的分层（`WS_EX_LAYERED`）小窗，逐像素透明渲染：圆角背景应用用户设置的不透明度；勾选「文字和边框跟随不透明度」（默认开启）时整体同步，取消勾选时文字和边框保持不透明。贴近屏幕边缘时自动翻转到光标另一侧。字符按字形本身的墨迹框居中（先把字符画到临时位图上量出墨迹框），字体用灰度抗锯齿。

诊断日志（可选）：启动前设置环境变量 `MUSHIMTIP_LOG=1`，或在 exe 旁边放一个名为 `MushIMTip.log.on` 的空文件；日志写在 exe 旁边的 `MushIMTip.log`。

已知限制：

- 对以更高权限（管理员）运行的目标进程，跨进程查询会被拒绝，提示自动隐藏
- TSF（`ITfContextView::GetTextExt`）只能查询调用线程自身的上下文，跨进程不可用，故未采用
- **Chromium/Electron 应用（Chrome、VS Code 等）**：web 内容树按客户端进程下发，部分环境下原生客户端只能拿到顶层窗口元素。pwsh 辅助进程通道（见上）在这类环境可用时提供光标定位；VS Code 需在设置中开启 `editor.accessibilitySupport: "on"` 才会对客户端开放 web 树。所有通道拿不到光标时提示自动隐藏（不会显示在过期位置）

## 构建

需要 Windows + CMake + Visual Studio（MSVC）。cmake 优先取 PATH，其次自动探测 Visual Studio 自带的 CMake。
生成器由 vswhere 自动选择最新的**完整** VS 实例（如 Visual Studio 17 2022 / 18 2026；安装未完成或待重启的实例会被跳过），生成器或实例变化时自动清理 build/ 重新配置。

```powershell
scripts\build.bat               # Release 构建（批处理入口，任何终端可用）
scripts\build.bat Debug         # Debug 构建
scripts\build.bat -Clean        # 清理后重新构建
scripts\build.bat -CleanOnly    # 只清理不构建
```

或直接调用 PowerShell 脚本（执行策略允许时）：

```powershell
.\scripts\build.ps1             # Release 构建
powershell -ExecutionPolicy Bypass -File scripts\build.ps1  # 策略受限时
```

产物：`bin\<Config>\MushIMTip.exe`、`MushIMTipCaret.dll`、`helper.ps1`，部署时三者须放在同一目录。

## 目录结构

```
src/      源代码（main / ime / caret_uia / caret_msaa / caret_helper / input_monitor / debug_log / config / settings_dialog / tip_window）
scripts/  构建脚本与 pwsh 辅助进程脚本（helper.ps1，构建时自动复制到 exe 旁）
build/    CMake 构建目录（git 忽略）
bin/      构建产物（git 忽略）
```
