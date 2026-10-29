# grab-window.ps1 —— 截一个**已运行**的窗口（不启动、不 Kill）
#
# 为什么需要它：`gui-shot.ps1` 是"启动 + 点击 + 截图"一体的；而验证 ASIO 端口探测时，
# 探测要 ~5 秒且需要在进程自然运行时观察 —— 用一体脚本反复重启会干扰设备状态。
# 这个脚本只做一件事：找到窗口、截它、存 PNG。
#
# 用法：pwsh -File tools/dev/grab-window.ps1 -Title 'SimplePlayer' -Out build\shot.png

param(
    [string]$Title = 'SimplePlayer',
    [string]$Out = 'build\grab.png'
)

Add-Type -AssemblyName System.Drawing | Out-Null
$sig = @'
using System;
using System.Runtime.InteropServices;
public class Grab {
    [StructLayout(LayoutKind.Sequential)] public struct RECT { public int L, T, R, B; }
    [DllImport("user32.dll")] public static extern bool GetWindowRect(IntPtr h, out RECT r);
    [DllImport("user32.dll")] public static extern bool SetForegroundWindow(IntPtr h);
    [DllImport("user32.dll")] public static extern bool IsWindowVisible(IntPtr h);
}
'@
if (-not ([System.Management.Automation.PSTypeName]'Grab').Type) {
    Add-Type -TypeDefinition $sig | Out-Null
}

$proc = Get-Process sp-gui -ErrorAction SilentlyContinue | Select-Object -First 1
if ($null -eq $proc) { throw '没有正在运行的 sp-gui' }
$hwnd = $proc.MainWindowHandle
if ($hwnd -eq [IntPtr]::Zero) { throw '拿不到窗口句柄' }
[void][Grab]::SetForegroundWindow($hwnd)
Start-Sleep -Milliseconds 400

$r = New-Object Grab+RECT
if (-not [Grab]::GetWindowRect($hwnd, [ref]$r)) { throw 'GetWindowRect 失败' }
$w = $r.R - $r.L
$h = $r.B - $r.T
if ($w -le 0 -or $h -le 0) { throw "窗口尺寸异常：${w}x${h}" }

$bmp = New-Object System.Drawing.Bitmap($w, $h)
$g = [System.Drawing.Graphics]::FromImage($bmp)
$g.CopyFromScreen($r.L, $r.T, 0, 0, (New-Object System.Drawing.Size($w, $h)))
$g.Dispose()
$full = Join-Path (Get-Location) $Out
$dir = Split-Path $full -Parent
if (-not (Test-Path $dir)) { New-Item -ItemType Directory -Path $dir -Force | Out-Null }
$bmp.Save($full, [System.Drawing.Imaging.ImageFormat]::Png)
$bmp.Dispose()
Write-Output ("saved: $full  (${w}x${h})")
