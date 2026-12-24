# 开发备忘 / 调查结论（2026-12-08）

## 第二轮调查（2026-12-08 下午，针对“修复后仍不能正常运转”）

### 症状
修复提交 fbcb3bb 后：提示窗在几乎所有现代应用里都不显示（记事本/VS Code/Obsidian/
Windows Terminal 全部无效），比“位置不准”更严重。

### 新证据链（本轮实测）
1. **现代记事本 RichEditD2DPT 无系统光标**（GetGUIThreadInfo 全线程 hwndCaret=0），
   也拿不到 TextPattern —— 系统光标与 UIA 通道全部失败。
2. VS Code 带参数 `--force-renderer-accessibility` 启动后，**web 树对部分客户端
   物化**：.NET 托管 UIA 客户端能拿到 8 个 TextPattern 元素，焦点元素是
   `native-edit-context`（带 TextPattern）。
3. `WM_GETOBJECT(UiaRootObjectId)` 握手对 Electron 无效（树不物化，CPU 不变）。
4. `--force-renderer-accessibility` 下原生 COM UIA 客户端仍只拿到
   `Chrome_WidgetWin_1` 顶层元素（GetFocusedElement / ElementFromHandle+遍历 /
   FindAll(TextPattern) 均如此）；**同一时刻 .NET 托管客户端能拿到
   native-edit-context**。树是按客户端下发（per-client 剪枝）的。
5. legacy 平面 API（UIAutomationCoreApi.h）调查：
   - `UiaNodeFromFocus` 的 `pViewCondition=NULL` 必 AV（0xC0000005）——
     NOTES 里“无条件必崩”的真正原因是 CacheRequest 形态；给 TrueCondition 不崩。
   - 返回的 SAFEARRAY 是 **2 维** `[node][prop]`（SDK 头文件未更新），
     [x,0] 是 VT_I8 打包 runtimeId。
   - 用 TrueCondition + 正确解码后，原生客户端依然只拿到顶层元素。
6. **宿主进程是唯一开关**（大量对照实验后）：
   - pwsh.exe（.NET 11）/ powershell.exe（Framework 4.8）进程内：焦点解析直通
     web 元素；pwsh 里 raw P/Invoke 全链路（UiaNodeFromFocus → GetSelection →
     GetBoundingRectangles）**能拿到实时光标矩形**（已验证 l/t/w/h 正确）。
   - 等价代码在独立 exe（MSVC C++ / csc C# / dotnet C#）里全部被剪枝，
     无论：STA/MTA、是否加载托管 UIA、程序集版本、manifest supportedOS、
     进程名（改名 pwsh.exe 无效）、父进程、AppDomain 隔离、焦点事件订阅
     （事件根本不到达）、消息泵。
   - AppDomain 实验：同一 exe 内托管客户端也失败 → 与托管初始化无关，纯进程级。
7. powershell.exe 5.1 能解析到 native-edit-context 但 GetSelection 无矩形；
   pwsh 全链路有矩形 → helper 宿主应选 pwsh（或继续调 5.1）。

### 结论
Chromium（本机 VS Code 实测）按客户端进程下发 UIA web 树，判定依据不明
（非 manifest/非进程名/非托管初始化/非 COM 套间）。**pwsh.exe 宿主是已验证
可用的全功能客户端**。

### 若采用 helper 进程方案（2026-12-08 下午已实现，状态见下）
- 实现：src/caret_helper.* + scripts/helper.ps1（CMake 自动部署到 exe 旁）。
  - 主程序创建两个共享内存：Activity.MM（lastKeyTick/lastClickTick/heldMask/
    magic/shutdownFlag/mainPid）与 Caret.MM（magic/helperTick/valid/x/y/h）。
  - helper（pwsh -NoProfile）经 cmd /c start 分离启动，读 Activity 自适应节流
    （键入后 600ms 内 60ms、其余 300ms，与主程序一致），raw P/Invoke 全链路
    （UiaNodeFromFocus→GetSelection→GetBoundingRectangles）查光标写 Caret.MM；
    主程序退出（pid 消失/shutdownFlag）自动结束。
  - 主程序检测链顺序：系统光标 → UIA → **helper(MMF)** → MSAA（MSAA 最后，
    因 Chromium 的 MSAA 伪光标返回过期坐标）。
  - helper 失效时（valid=0/过期）自动退回原生链路，无副作用。
- **实测限制（本沙箱内）**：只有 DSH 沙箱进程树的后代 pwsh 能拿到完整 web 树
  （键入点见下）；MushIMTip 直接子进程、cmd /c start 分离子进程（无论
  bInheritHandles 真假）一律被剪枝（VS Code 下 GetPatternProvider 返回 S_OK
  但 pattern=null）。计划任务（完全脱离沙箱树）能拿到焦点元素与 TextPattern
  但 GetBoundingRectangles 返回空数组（可能是剪枝也可能是选择为空，未定论）。
- 机制假说：Chromium/UIACore 按客户端进程继承链下发 web 树；特权沿
  Chromium（DSH harness 即 Electron）→ 子进程传递（可能经句柄继承），独立
  C++/C# 进程无法获得。**在用户真实桌面（无 DSH）行为未知**——helper 无害
  （失效即回退），若真实环境对新客户端下发完整树则功能自动生效。
- 已排除变量：COM 套间（STA/MTA）、托管 UIA 初始化、UIA 程序集版本、
  manifest supportedOS、进程名（改名 pwsh.exe 无效）、消息泵时机、焦点事件
  订阅、cmd 分离、句柄继承、AppDomain 隔离。
- 关键工程结论（对实现有用）：
  - `UiaNodeFromFocus` 的 `pViewCondition=NULL` 必 AV；必须传 TrueCondition。
  - 返回 SAFEARRAY 是 2 维 `[node][prop]`（SDK 头未更新），[x,0] 为 VT_I8
    打包 runtimeId，按 1 维下标读会 AV。
  - VS Code 需 `editor.accessibilitySupport: "on"`（用户已加入 settings.json）
    web 树才对客户端物化；`--force-renderer-accessibility` 启动参数等效。
  - 最小化窗口的光标矩形 x=-32000：PlausibleCaretRect 增加
    MonitorFromPoint(NULL) 校验拒绝。

## 本轮修复（fbcb3bb，2026-12-08 上午）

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

### 2026-12-24 补充
- 沙箱内 `cmake --build --parallel`（即 `script\build.ps1` 的构建步骤）会在
  "Checking Build System" 处以 exit 1 失败且没有任何错误信息；改用
  `cmake --build build --config Release -- /m:1 /nodeReuse:false` 可正常构建。
- 沙箱内 `SendInput` 注入的按键不会到达系统：`SendInput` 返回成功，但低级键盘
  钩子收不到事件，异步键盘状态也不变。因此无法在沙箱里模拟按键做测试。
- 实测（用户反馈）：`GetAsyncKeyState(VK_CAPITAL)` 的低位是“自上次读取以来是否
  按下”，读一次就清零，轮询只会闪一下，不能表示 Caps Lock 开关状态。已改为
  `src/caps_lock.cpp`：低级键盘钩子计数（每按一次翻转）+ 新建线程读 `GetKeyState`
  采样（取初始状态、纠正钩子看不到的按下）；采样器报告过“开”之后才用于纠正。
  沙箱内无法模拟按键（见上一条），跟踪逻辑另用临时探针做了状态机模拟验证
  （探针未入库）。
