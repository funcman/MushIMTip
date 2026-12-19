# 光标探测在独立 pwsh 中执行，跨进程辅助功能调用不会阻塞提示窗口。
# 探测算法位于 MushIMTipCaret.dll，脚本只负责调度和发布完整快照。
$ErrorActionPreference = 'Stop'

Add-Type -TypeDefinition @'
using System;
using System.IO.MemoryMappedFiles;
using System.Runtime.InteropServices;
using System.Threading;

public static class Helper {
    [DllImport("kernel32.dll", CharSet = CharSet.Unicode, SetLastError = true)]
    public static extern IntPtr LoadLibraryW(string path);
    [DllImport("user32.dll")]
    public static extern IntPtr GetForegroundWindow();
    [DllImport("MushIMTipCaret.dll", CallingConvention = CallingConvention.Cdecl)]
    [return: MarshalAs(UnmanagedType.Bool)]
    public static extern bool queryCaret(out int x, out int y, out int height, out int source);

    static MemoryMappedFile activityMap, caretMap;
    static MemoryMappedViewAccessor activityView, caretView;
    static int sequence;

    public static void OpenShared() {
        activityMap = MemoryMappedFile.OpenExisting("MushIMTip.Activity.MM", MemoryMappedFileRights.Read);
        activityView = activityMap.CreateViewAccessor(0, 32, MemoryMappedFileAccess.Read);
        caretMap = MemoryMappedFile.OpenExisting("MushIMTip.Caret.V2.MM", MemoryMappedFileRights.ReadWrite);
        caretView = caretMap.CreateViewAccessor(0, 40, MemoryMappedFileAccess.ReadWrite);
    }

    public static int ReadActivityInt(int index) {
        return activityView.ReadInt32(index * 4);
    }

    public static bool IsRecent(int now, int previous, int interval) {
        return unchecked((uint)(now - previous)) < (uint)interval;
    }

    public static void WriteCaret(int tick, int valid, int x, int y, int height, IntPtr foreground, int source) {
        // 奇数表示正在写；序号最后提交，避免主程序读到新旧混合坐标。
        int nextSequence = unchecked(sequence + 2);
        caretView.Write(36, unchecked(nextSequence - 1));
        Thread.MemoryBarrier();
        long window = foreground.ToInt64();
        caretView.Write(0, 0x4D494D55);
        caretView.Write(4, tick);
        caretView.Write(8, valid);
        caretView.Write(12, x);
        caretView.Write(16, y);
        caretView.Write(20, height);
        caretView.Write(24, unchecked((int)window));
        caretView.Write(28, unchecked((int)(window >> 32)));
        caretView.Write(32, source);
        Thread.MemoryBarrier();
        caretView.Write(36, nextSequence);
        sequence = nextSequence;
    }

    public static void CloseShared() {
        caretView?.Dispose();
        activityView?.Dispose();
        caretMap?.Dispose();
        activityMap?.Dispose();
    }
}
'@

if ([Helper]::LoadLibraryW((Join-Path $PSScriptRoot 'MushIMTipCaret.dll')) -eq [IntPtr]::Zero) {
    throw '无法加载 MushIMTipCaret.dll'
}

try {
    [Helper]::OpenShared()
    if ([Helper]::ReadActivityInt(3) -ne 0x4D494D54) { throw '活动共享内存版本不匹配' }
    $mainPid = [Helper]::ReadActivityInt(5)
    $lastPoll = [Environment]::TickCount
    $lastForeground = [IntPtr]::Zero
    while ([Helper]::ReadActivityInt(4) -eq 0) {
        if (-not (Get-Process -Id $mainPid -ErrorAction SilentlyContinue)) { break }
        $now = [Environment]::TickCount
        $foreground = [Helper]::GetForegroundWindow()
        $recentKey = [Helper]::IsRecent($now, [Helper]::ReadActivityInt(0), 600)
        $recentClick = [Helper]::IsRecent($now, [Helper]::ReadActivityInt(1), 600)
        $held = [Helper]::ReadActivityInt(2) -ne 0
        $interval = 300
        if (($recentKey -or $recentClick) -and -not $held) { $interval = 60 }
        if ($foreground -eq $lastForeground -and [Helper]::IsRecent($now, $lastPoll, $interval)) {
            Start-Sleep -Milliseconds 15
            continue
        }
        $lastPoll = $now
        $lastForeground = $foreground
        $x = 0; $y = 0; $height = 0; $source = 0; $valid = 0
        try {
            if ([Helper]::queryCaret([ref]$x, [ref]$y, [ref]$height, [ref]$source) -and
                $foreground -eq [Helper]::GetForegroundWindow()) { $valid = 1 }
        } catch {
            $valid = 0
        }
        [Helper]::WriteCaret([Environment]::TickCount, $valid, $x, $y, $height, $foreground, $source)
        if (Test-Path (Join-Path $PSScriptRoot 'MushIMTip.log.on')) {
            try {
                "$now v=$valid x=$x y=$y h=$height source=$source hwnd=$foreground" |
                    Add-Content -LiteralPath (Join-Path $PSScriptRoot 'helper.log') -Encoding UTF8
            } catch {}
        }
    }
} finally {
    [Helper]::CloseShared()
}
