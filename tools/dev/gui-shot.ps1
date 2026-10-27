#requires -Version 7
# GUI 截图（开发期工具，★ 不进发布包 ★）
# 用途：改界面之前先量、改完再量 —— 不许凭"看起来差不多"下结论。
# 为什么用 PrintWindow：窗口可能被别的窗口挡住；PrintWindow 让窗口自己把自己画到内存 DC 上。
# 注意：把 exe 复制到**构建树**里跑，sp-gui.exe 会把 sp-gui.cfg 写在自己旁边。
param(
    [string]$Gui = 'build\bin\sp-gui.exe',
    [string]$Out = 'build\gui-shot\shot.png',
    [string]$Play = '',      # 给一个媒体路径：写进 cfg 并双击第一行，截"播放中"的样子
    [string]$Click = '',     # 点一个按钮（按文字包含匹配）后再截图，例如 -Click 清空
    [string]$Click2 = '',    # 可选：同一进程内**第二次**点击（例如先 ▶ 再 ▶▶）
    [int]$WaitMs2 = 3000,      # 第二次点击后等多久
    [int]$WaitMs = 1200,     # 点完按钮后再等多久才截图（默认 1200 ms）
    [string]$Open = '',      # 用**命令行参数**打开一个媒体文件（不写 cfg，避免上一次实例退出时把 cfg 覆盖掉）
    # print  = PrintWindow(hdc, 0)：让窗口自己画到内存 DC（子控件不一定响应 WM_PRINTCLIENT）
    # full   = PrintWindow(hdc, 2)：PW_RENDERFULLCONTENT，DWM 合成后的真实外观
    # screen = 直接从屏幕抓（需要窗口在最前；最接近肉眼所见）
    [ValidateSet('print', 'full', 'screen')][string]$Mode = 'full',
    [switch]$KeepOpen
)
$ErrorActionPreference = 'Stop'
$repo = (Resolve-Path (Join-Path $PSScriptRoot '..\..')).Path
function Abs([string]$p) { if ([System.IO.Path]::IsPathRooted($p)) { $p } else { Join-Path $repo $p } }
$guiSrc = Abs $Gui
$outPath = Abs $Out
$dir = Split-Path -Parent $outPath
New-Item -ItemType Directory -Force -Path $dir | Out-Null
$exe = Join-Path $dir 'sp-gui.exe'
Copy-Item -LiteralPath $guiSrc -Destination $exe -Force

# 播放态截图：先写一份只有一首曲子的 cfg（列表才有行可双击）
if ($Play) {
    $media = Abs $Play
    if (-not (Test-Path -LiteralPath $media)) { throw "missing media: $media" }
    $cfg = @('version=1', 'gain_db=0.00', 'src_tier=0', 'bits_mode=0', 'last_index=-1') +
           (@($media) | ForEach-Object { 'track=' + $_ })
    [System.IO.File]::WriteAllText((Join-Path $dir 'sp-gui.cfg'), (($cfg -join "`n") + "`n"),
                                   [System.Text.UTF8Encoding]::new($false))
}

Add-Type -AssemblyName System.Drawing
Add-Type -TypeDefinition @'
using System;
using System.Collections.Generic;
using System.Runtime.InteropServices;
using System.Text;
public class Shot {
    [StructLayout(LayoutKind.Sequential)] public struct RECT { public int L, T, R, B; }
    [DllImport("user32.dll")] public static extern bool GetWindowRect(IntPtr h, out RECT r);
    [DllImport("user32.dll")] public static extern bool GetClientRect(IntPtr h, out RECT r);
    [DllImport("user32.dll")] public static extern bool PrintWindow(IntPtr h, IntPtr hdc, uint flags);
    public delegate bool EnumProc(IntPtr h, IntPtr p);
    [DllImport("user32.dll")] public static extern bool EnumChildWindows(IntPtr h, EnumProc cb, IntPtr p);
    [DllImport("user32.dll", CharSet = CharSet.Unicode)] public static extern int GetClassNameW(IntPtr h, StringBuilder sb, int n);
    [DllImport("user32.dll", CharSet = CharSet.Unicode)] public static extern int GetWindowTextW(IntPtr h, StringBuilder sb, int n);
    [DllImport("user32.dll")] public static extern bool PostMessageW(IntPtr h, uint msg, IntPtr w, IntPtr l);
    [DllImport("user32.dll")] public static extern bool SetForegroundWindow(IntPtr h);
    public static List<IntPtr> Kids(IntPtr r) { var l = new List<IntPtr>(); EnumChildWindows(r, delegate(IntPtr h, IntPtr p){ l.Add(h); return true; }, IntPtr.Zero); return l; }
    public static string C(IntPtr h) { var sb = new StringBuilder(256); GetClassNameW(h, sb, sb.Capacity); return sb.ToString(); }
    public static string T(IntPtr h) { var sb = new StringBuilder(512); GetWindowTextW(h, sb, sb.Capacity); return sb.ToString(); }
}
'@

$proc = if ($Open) {
    # ★ 带空格的路径必须自己加引号 ★ 实测（2026-10-23）：不加引号时 PowerShell 把参数按空格传下去，
    #   程序那边的命令行解析就把它拆成 26 段，界面上出现 26 条假曲目。
    $quoted = '"' + (Abs $Open) + '"'
    Start-Process -FilePath $exe -WorkingDirectory $dir -ArgumentList @($quoted) -PassThru
} else {
    Start-Process -FilePath $exe -WorkingDirectory $dir -PassThru
}
try {
    $hwnd = [IntPtr]::Zero
    for ($i = 0; $i -lt 100; ++$i) {
        Start-Sleep -Milliseconds 100; $proc.Refresh()
        if ($proc.MainWindowHandle -ne 0) { $hwnd = $proc.MainWindowHandle; break }
    }
    if ($hwnd -eq [IntPtr]::Zero) { throw 'main window never appeared' }
    Start-Sleep -Milliseconds 700

    if ($Play) {
        # 双击列表第一行（行 0 的行中心：表头 21 px + 行高约 20 px ⇒ 客户端 y≈32）
        $list = [IntPtr]::Zero
        foreach ($h in [Shot]::Kids($hwnd)) { if ([Shot]::C($h) -eq 'SysListView32') { $list = $h; break } }
        if ($list -eq [IntPtr]::Zero) { throw 'no SysListView32' }
        $lp = [IntPtr]((32 -shl 16) -bor 100)
        $null = [Shot]::PostMessageW($list, 0x0203, [IntPtr]1, $lp)
        Start-Sleep -Milliseconds 2000
    }

    # 点一个按钮（按文字包含匹配）：用 PostMessage(BM_CLICK)，不阻塞。
    # 跨进程 SendMessage 会等对端处理完，遇到长操作就卡住（踩过），所以一律 Post。
    if ($Click) {
        $target = [IntPtr]::Zero
        foreach ($h in [Shot]::Kids($hwnd)) {
            if ([Shot]::C($h) -eq 'Button' -and [Shot]::T($h).Contains($Click)) { $target = $h; break }
        }
        if ($target -eq [IntPtr]::Zero) { throw "no button containing '$Click'" }
        Write-Output ("click   : '" + [Shot]::T($target) + "'")
        $null = [Shot]::PostMessageW($target, 0x00F5, [IntPtr]0, [IntPtr]0)   # BM_CLICK
        Start-Sleep -Milliseconds $WaitMs
    }
    if ($Click2) {
        $t2 = [IntPtr]::Zero
        foreach ($h in [Shot]::Kids($hwnd)) {
            if ([Shot]::C($h) -eq 'Button' -and [Shot]::T($h).Contains($Click2)) { $t2 = $h; break }
        }
        if ($t2 -eq [IntPtr]::Zero) { throw "no button containing '$Click2'" }
        Write-Output ("click2  : '" + [Shot]::T($t2) + "'")
        $null = [Shot]::PostMessageW($t2, 0x00F5, [IntPtr]0, [IntPtr]0)
        Start-Sleep -Milliseconds $WaitMs2
    }

    $r = New-Object Shot+RECT
    $null = [Shot]::GetWindowRect($hwnd, [ref]$r)
    $w = $r.R - $r.L; $h = $r.B - $r.T
    $bmp = New-Object System.Drawing.Bitmap($w, $h)
    $g = [System.Drawing.Graphics]::FromImage($bmp)
    $ok = $true
    if ($Mode -eq 'screen') {
        # 直接抓屏幕：先置前 + 稍等，再按窗口矩形抓
        $null = [Shot]::SetForegroundWindow($hwnd)
        Start-Sleep -Milliseconds 400
        $g.CopyFromScreen($r.L, $r.T, 0, 0, (New-Object System.Drawing.Size($w, $h)))
    } else {
        $hdc = $g.GetHdc()
        $ok = [Shot]::PrintWindow($hwnd, $hdc, $(if ($Mode -eq 'full') { 2 } else { 0 }))
        $g.ReleaseHdc($hdc)
    }
    $g.Dispose()
    $bmp.Save($outPath, [System.Drawing.Imaging.ImageFormat]::Png)
    $bmp.Dispose()
    Write-Output ("mode={0} ok={1}  size={2}x{3}  file={4}" -f $Mode, $ok, $w, $h, $outPath)

    $c = New-Object Shot+RECT
    $null = [Shot]::GetClientRect($hwnd, [ref]$c)
    Write-Output ("client={0}x{1}" -f ($c.R - $c.L), ($c.B - $c.T))
}
finally {
    if (-not $KeepOpen) {
        # ★ 等够时间再 Kill ★ 关窗口后程序要等驱动真的释放完（实测 ≈4 s、最多等 20 s）才退进程；
        #   2.5 s 就 Kill 会让端点在随后几秒里仍被占着，下一次启动直接报
        #   AUDCLNT_E_DEVICE_IN_USE（0x8889000A）—— 我一开始被这个假象误导过一次。
        if (-not $proc.HasExited) { $null = $proc.CloseMainWindow(); Start-Sleep -Milliseconds 7000 }
        if (-not $proc.HasExited) { $proc.Kill(); Start-Sleep -Milliseconds 3000 }
    }
}
