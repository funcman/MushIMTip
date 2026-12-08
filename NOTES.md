# 开发备忘 / 调查结论（2026-12-08）

## 本轮修复

### 1. 开启后桌面卡顿（拖动不流畅）
旧版每 60ms 无条件发起跨进程 UIA 查询（GetFocusedElement + GetCaretRange +
GetBoundingRectangles，失败再 GetSelection / 字符展开 / MSAA），这些调用都在
**前台程序**的辅助功能线程里执行；另外每 60ms 一次 `SetWindowPos(HWND_TOPMOST)`
反复触发置顶窗口的 Z 序运算。两者叠加导致拖动其他窗口时明显掉帧，退出本程序即恢复。

新方案：
- `input_monitor` 低级钩子线程（只记时间戳，回调不做任何重活，不拖慢系统输入）驱动节奏：
  - 按键/点击后 600ms 内：60ms 全速（跟手）
  - 空闲：300ms 一次
  - 按住鼠标按键（拖动）：保持慢速，避免和前台拖动模态循环抢 CPU
  - 前台切换：立即探测一次
- UIA 焦点会话缓存：焦点元素/TextPattern 只在焦点变化时重建，优先使用
  UIA focus-changed 事件携带的 sender 元素（比 GetFocusedElement 可靠）
- IME 状态 100ms 短缓存
- 提示窗位置/尺寸不变时跳过 SetWindowPos、Hide 去重

### 2. VS Code 位置跑偏
UIA 拿不到光标时旧版退到 MSAA `OBJID_CARET`，Chromium 的伪光标对象会返回过期
坐标（停在上一个控件的位置），提示因此出现在完全无关的地方。新版对光标矩形做
合法性校验（行高尺寸 + 落在焦点元素矩形/焦点窗口客户区附近），不合法直接丢弃——
宁可隐藏也不跑偏。

### 3. 诊断日志
`MUSHIMTIP_LOG=1` 环境变量，或 exe 旁 `MushIMTip.log.on` 标记文件启用；
日志写 exe 旁 `MushIMTip.log`（`_wfsopen(_SH_DENYNO)` 共享打开，外部可随时读）。

## Chromium/Electron 辅助功能调查结论（本机实测，2026-12-08）

目标：让提示在 VS Code/Chrome 等 Chromium 应用里跟随光标。结论：**原生 C++
UIA/MSAA 客户端全部走不通**，实测证据（`build/probe/` 下 probe1-13 可复现）：

- `IUIAutomation::GetFocusedElement` / `GetFocusedElementBuildCache` 对 VS Code
  只返回顶层窗口元素（Chrome_WidgetWin_1，无 TextPattern）。STA/MTA、有无消息泵、
  BuildCache/普通路径、缓存请求带不带 TextPattern，结果全部一样。
- UIA focus-changed 事件对 VS Code 只报窗口级 sender；DOM 焦点变化
  （点击文本、Ctrl+F、打字）完全不发事件。部分其他 Chromium 应用会发带
  负数 childId 的 `EVENT_OBJECT_FOCUS`（Chromium 自定义 childId 编码）。
- 新版 Chromium 已移除 web 内容的 MSAA 树：`OBJID_CLIENT` 只有 2 个窗口级
  子节点，`accFocus` 永远返回 root，等待/遍历均不物化；VS Code 连对象级
  WinEvent 都不发。
- `UiaProviderFromIAccessible` 对 Chromium 对象一律 `E_INVALIDARG`。
- 经典 API `UiaNodeFromFocus` 对 Chromium 前台焦点无条件 AV 崩溃
  （UIAutomationCore.dll 内部，CacheRequest 各种变体均崩）。
- `ElementFromHandle`（VS Code 主窗口）返回 `UIA_E_ELEMENTNOTAVAILABLE`。
- 对 web 树根节点主动请求 TextPattern 以触发 per-client AXMode：未生效。
- **对照组**：.NET Framework 的 System.Windows.Automation（PowerShell 5.1
  `Add-Type UIAutomationClient`）`FocusedElement` 每次都能拿到正确的
  `native-edit-context` 元素（带 TextPattern，继承链
  monaco-editor → workbench → document）。其机制未查明，原生 C++ 客户端复刻不出。
- VS Code 设置 `editor.accessibilitySupport: "on"`（状态栏显示“已为屏幕阅读器
  优化”）对原生客户端没有帮助；实验后已从 settings.json 移除恢复原状。

### 若将来要支持 Chromium 应用的光标定位，可行方向：
1. 为目标应用写扩展（VS Code extension / Chrome extension），通过本地
   socket / 命名管道主动上报光标位置，MushIMTip 读取。
2. 继续深挖托管 UIA 客户端（System.Windows.Automation）的握手段，弄清它如何
   让 Chromium 交出完整 web 树。
3. 关注 Chromium 上游对原生 UIA 客户端焦点解析的改进。

## 环境备忘
- 双 27" 显示器，系统缩放 125%（AppliedDPI=120），无 per-monitor 覆盖；
  VS Code 无 window.zoomLevel，wordWrap=on，cursorSmoothCaretAnimation=on。
- 在 DSH 沙箱内：用 `pwsh & exe` 启动 GUI 常驻程序（Start-Process 会挂死会话）；
  构建脚本用 `-ExecutionPolicy Bypass`；pwsh 不在 PATH，用
  `(Get-Process -Id $PID).Path` 取当前 PowerShell。
