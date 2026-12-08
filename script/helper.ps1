# helper.ps1 - MushIMTip 光标探测辅助进程（由 MushIMTip.exe 启动，勿手动运行）
#
# 原理：Chromium 系应用（VS Code / Chrome / Electron）按客户端进程下发 UIA web
# 树，本机实测只有 pwsh.exe / powershell.exe 宿主能拿到完整树（见 NOTES.md
# 2026-12-08 第二轮调查）。本脚本在 pwsh 宿主内用 UIA legacy 平面 API 轮询
# 光标位置，写入内存映射文件；主程序读取后在光标旁显示提示。
#
# 通信（共享内存，均为主程序创建）：
#   MushroomTip.Activity.MM: [0]=lastKeyTick [1]=lastClickTick [2]=heldMask
#                            [3]=magic [4]=shutdownFlag [5]=mainPid
#   MushIMTip.Caret.MM:      [0]=magic [1]=helperTick [2]=valid
#                            [3]=anchorX [4]=anchorY [5]=caretHeight
# 节奏：与主程序一致——键入/点击后 600ms 内 60ms，其余 300ms；主程序退出
# （进程消失或 shutdownFlag）时自动结束。

$ErrorActionPreference = 'Stop'

$src = @'
using System;
using System.Runtime.InteropServices;
using System.Threading;

public static class Helper {
    // ---- 共享内存 ----
    [DllImport("kernel32.dll", CharSet = CharSet.Unicode, SetLastError = true)]
    static extern IntPtr OpenFileMappingW(uint access, bool inherit, string name);
    [DllImport("kernel32.dll", SetLastError = true)]
    static extern IntPtr MapViewOfFile(IntPtr h, uint access, uint hi, uint lo, UIntPtr size);
    [DllImport("kernel32.dll")]
    static extern bool UnmapViewOfFile(IntPtr p);
    [DllImport("kernel32.dll")]
    static extern bool CloseHandle(IntPtr h);

    static IntPtr _activity, _caret;
    static IntPtr _activityView, _caretView;

    // Activity: lastKey, lastClick, heldMask, magic, shutdown
    // Caret:    magic, tick, valid, x, y, h
    public static bool OpenShared() {
        _activity = OpenFileMappingW(0x0004, false, "MushIMTip.Activity.MM"); // FILE_MAP_READ
        if (_activity == IntPtr.Zero) return false;
        _activityView = MapViewOfFile(_activity, 0x0004, 0, 0, (UIntPtr)(8 * 4));
        _caret = OpenFileMappingW(0x0002, false, "MushIMTip.Caret.MM"); // FILE_MAP_WRITE
        if (_caret == IntPtr.Zero) return false;
        _caretView = MapViewOfFile(_caret, 0x0002, 0, 0, (UIntPtr)(8 * 4));
        return _activityView != IntPtr.Zero && _caretView != IntPtr.Zero;
    }

    public static int ReadActivityInt(int index) {
        return Marshal.ReadInt32(_activityView, index * 4);
    }

    public static void WriteCaret(int magic, int tick, int valid, int x, int y, int h) {
        Marshal.WriteInt32(_caretView, 0 * 4, magic);
        Marshal.WriteInt32(_caretView, 1 * 4, tick);
        Marshal.WriteInt32(_caretView, 2 * 4, valid);
        Marshal.WriteInt32(_caretView, 3 * 4, x);
        Marshal.WriteInt32(_caretView, 4 * 4, y);
        Marshal.WriteInt32(_caretView, 5 * 4, h);
    }

    public static void CloseShared() {
        if (_caretView != IntPtr.Zero) UnmapViewOfFile(_caretView);
        if (_activityView != IntPtr.Zero) UnmapViewOfFile(_activityView);
        if (_caret != IntPtr.Zero) CloseHandle(_caret);
        if (_activity != IntPtr.Zero) CloseHandle(_activity);
    }

    // ---- UIA legacy 平面 API ----
    [StructLayout(LayoutKind.Sequential)]
    public class MiniCacheRequest { public IntPtr pCondition; public int scope; public IntPtr pProperties; public int propertyCount; public IntPtr pPatterns; public int patternCount; public int automationElementMode; }
    [DllImport("UIAutomationCore.dll", EntryPoint = "UiaNodeFromFocus", CharSet = CharSet.Unicode)]
    static extern int RawUiaNodeFromFocus(MiniCacheRequest req, [MarshalAs(UnmanagedType.SafeArray)] out object[,] data, [MarshalAs(UnmanagedType.BStr)] out string tree);
    [DllImport("UIAutomationCore.dll", EntryPoint = "UiaHUiaNodeFromVariant")]
    static extern int RawUiaHUiaNodeFromVariant(ref object var, out IntPtr node);
    [DllImport("UIAutomationCore.dll", EntryPoint = "UiaGetPatternProvider")]
    static extern int RawUiaGetPatternProvider(IntPtr node, int patternId, out IntPtr pattern);
    [DllImport("UIAutomationCore.dll", EntryPoint = "UiaPatternRelease")]
    static extern bool RawUiaPatternRelease(IntPtr pattern);
    [DllImport("UIAutomationCore.dll", EntryPoint = "UiaNodeRelease")]
    static extern bool RawUiaNodeRelease(IntPtr node);
    [DllImport("UIAutomationCore.dll", EntryPoint = "TextPattern_GetSelection")]
    static extern int PTextPattern_GetSelection(IntPtr pattern, [MarshalAs(UnmanagedType.SafeArray)] out object[] ranges);
    [DllImport("UIAutomationCore.dll", EntryPoint = "UiaHTextRangeFromVariant")]
    static extern int RawUiaHTextRangeFromVariant(ref object var, out IntPtr range);
    [DllImport("UIAutomationCore.dll", EntryPoint = "TextRange_GetBoundingRectangles")]
    static extern int PTextRange_GetBoundingRectangles(IntPtr range, [MarshalAs(UnmanagedType.SafeArray)] out double[] rects);
    [DllImport("UIAutomationCore.dll", EntryPoint = "UiaTextRangeRelease")]
    static extern bool RawUiaTextRangeRelease(IntPtr range);
    [DllImport("kernel32.dll")]
    static extern uint GetTickCount();

    // 最近一次 TryGetCaret 的失败点（诊断用，helper.log）
    public static string LastStatus = "";

    // 返回 (valid, x, y, h)：x/y 为光标左下角屏幕坐标，h 为光标高度。
    // 查询失败时返回 valid=0（调用方写共享内存，主程序按过期处理）。
    public static bool TryGetCaret(out int x, out int y, out int h) {
        x = 0; y = 0; h = 0;
        LastStatus = "start";
        IntPtr cond = Marshal.AllocHGlobal(4);
        Marshal.WriteInt32(cond, 0);             // ConditionType_True
        IntPtr props = Marshal.AllocHGlobal(4);
        Marshal.WriteInt32(props, 30012);        // UIA_ClassNamePropertyId
        try {
            var req = new MiniCacheRequest();
            req.pCondition = cond; req.scope = 1;
            req.pProperties = props; req.propertyCount = 1;
            req.automationElementMode = 1;
            object[,] data; string tree;
            int hr = RawUiaNodeFromFocus(req, out data, out tree);
            LastStatus = "focus hr=0x" + hr.ToString("X8");
            if (hr != 0 || data == null || data.GetLength(0) < 1) return false;
            object nodeVar = data[0, 0];
            IntPtr node;
            hr = RawUiaHUiaNodeFromVariant(ref nodeVar, out node);
            LastStatus = "node hr=0x" + hr.ToString("X8");
            if (hr != 0) return false;
            try {
                IntPtr pat;
                hr = RawUiaGetPatternProvider(node, 10014, out pat); // UIA_TextPatternId
                LastStatus = "pat hr=0x" + hr.ToString("X8");
                if (hr != 0 || pat == IntPtr.Zero) return false;
                try {
                    object[] ranges;
                    hr = PTextPattern_GetSelection(pat, out ranges);
                    LastStatus = "sel hr=0x" + hr.ToString("X8") + " n=" + (ranges == null ? -1 : ranges.Length);
                    if (hr != 0 || ranges == null || ranges.Length == 0) return false;
                    object rv = ranges[0];
                    IntPtr range;
                    hr = RawUiaHTextRangeFromVariant(ref rv, out range);
                    LastStatus = "range hr=0x" + hr.ToString("X8");
                    if (hr != 0) return false;
                    try {
                        double[] rects;
                        hr = PTextRange_GetBoundingRectangles(range, out rects);
                        LastStatus = "rects hr=0x" + hr.ToString("X8");
                        if (hr != 0 || rects == null || rects.Length < 4) return false;
                        double l = rects[0], t = rects[1], w = rects[2], hh = rects[3];
                        if (hh <= 0) { LastStatus = "h<=0"; return false; }
                        x = (int)l; y = (int)(t + hh); h = (int)hh;
                        LastStatus = "ok";
                        return true;
                    } finally { RawUiaTextRangeRelease(range); }
                } finally { RawUiaPatternRelease(pat); }
            } finally { RawUiaNodeRelease(node); }
        } finally {
            Marshal.FreeHGlobal(cond);
            Marshal.FreeHGlobal(props);
        }
    }
}
'@

Add-Type -TypeDefinition $src

# 共享内存 magic（'TIMI'），与 C++ 端 kSharedMagic 一致
$mushMagic = 0x4D494D54

# 主进程 pid 写在 activity[5]（主程序启动 helper 时写入）；
# 每 2 秒检查一次主进程是否还活着，退出避免孤儿进程。
$mainPid = 0

if (-not [Helper]::OpenShared()) {
    # 共享内存不可用：直接退出（主程序会记录）
    exit 1
}

$activityMagic = [Helper]::ReadActivityInt(3)
if ($activityMagic -ne $mushMagic) {
    # 主程序尚未写好 magic（版本不符或时序问题）
    [Helper]::CloseShared()
    exit 1
}
$mainPid = [Helper]::ReadActivityInt(5)

$lastFast = 0
while ($true) {
    try {
        $shutdown = [Helper]::ReadActivityInt(4)
        if ($shutdown -ne 0) { break }
        if ($mainPid -gt 0) {
            $proc = $null
            try { $proc = Get-Process -Id $mainPid -ErrorAction Stop } catch {}
            if (-not $proc) { break } # 主程序已退出
        }

        # 自适应节奏：与主程序 ShouldPollRemote 相同的参数
        $now = [Environment]::TickCount
        $lastKey = [Helper]::ReadActivityInt(0)
        $lastClick = [Helper]::ReadActivityInt(1)
        $held = [Helper]::ReadActivityInt(2)
        $recent = (($now - $lastKey) -lt 600) -or ((($now - $lastClick) -lt 600) -and $held -eq 0)
        $interval = 60
        if (-not $recent) { $interval = 300 }
        if (($now - $lastFast) -lt $interval) {
            Start-Sleep -Milliseconds 15
            continue
        }
        $lastFast = $now

        $valid = 0; $x = 0; $y = 0; $h = 0
        try {
            if ([Helper]::TryGetCaret([ref]$x, [ref]$y, [ref]$h)) { $valid = 1 }
        } catch {
            $valid = 0
            [Helper]::LastStatus = "EXC $($_.Exception.GetType().Name): $($_.Exception.Message)"
        }
        # 诊断日志：MushIMTip.log.on 存在时记录每轮状态
        try {
            if (Test-Path (Join-Path $PSScriptRoot 'MushIMTip.log.on')) {
                "$now v=$valid x=$x y=$y h=$h st=$([Helper]::LastStatus)" |
                    Add-Content -Path (Join-Path $PSScriptRoot 'helper.log') -Encoding UTF8
            }
        } catch {}
        [Helper]::WriteCaret($mushMagic, $now, $valid, $x, $y, $h)
    } catch {
        # 任何异常都不退出循环；下一轮重试
        Start-Sleep -Milliseconds 200
    }
}
[Helper]::CloseShared()
exit 0
