#requires -Version 7
# 量控件几何（开发期工具）：GetWindowRect / GetComboBoxInfo 都是**结构化查询**，
# 跨进程安全、不发会阻塞的编辑类消息。用来在改界面前后对比"下拉框到底多高"。
param([string]$Gui = 'build\bin\sp-gui.exe')

$ErrorActionPreference = 'Stop'
$repo = (Resolve-Path (Join-Path $PSScriptRoot '..\..')).Path
function Abs([string]$p) { if ([System.IO.Path]::IsPathRooted($p)) { $p } else { Join-Path $repo $p } }
$dir = Abs 'build\gui-metrics'
New-Item -ItemType Directory -Force -Path $dir | Out-Null
$exe = Join-Path $dir 'sp-gui.exe'
Copy-Item -LiteralPath (Abs $Gui) -Destination $exe -Force

Add-Type -TypeDefinition @'
using System;
using System.Collections.Generic;
using System.Runtime.InteropServices;
using System.Text;
public class Met {
    public delegate bool EnumProc(IntPtr h, IntPtr p);
    [StructLayout(LayoutKind.Sequential)] public struct RECT { public int L, T, R, B; }
    [StructLayout(LayoutKind.Sequential)] public struct COMBOBOXINFO {
        public int cbSize; public RECT rcItem; public RECT rcButton; public int stateButton;
        public IntPtr hwndCombo, hwndItem, hwndList;
    }
    [DllImport("user32.dll")] public static extern bool EnumChildWindows(IntPtr h, EnumProc cb, IntPtr p);
    [DllImport("user32.dll", CharSet = CharSet.Unicode)] public static extern int GetClassNameW(IntPtr h, StringBuilder sb, int n);
    [DllImport("user32.dll", CharSet = CharSet.Unicode)] public static extern int GetWindowTextW(IntPtr h, StringBuilder sb, int n);
    [DllImport("user32.dll")] public static extern bool GetWindowRect(IntPtr h, out RECT r);
    [DllImport("user32.dll")] public static extern bool GetComboBoxInfo(IntPtr h, ref COMBOBOXINFO info);
    public static List<IntPtr> Kids(IntPtr r) { var l = new List<IntPtr>(); EnumChildWindows(r, delegate(IntPtr h, IntPtr p){ l.Add(h); return true; }, IntPtr.Zero); return l; }
    public static string C(IntPtr h) { var sb = new StringBuilder(256); GetClassNameW(h, sb, sb.Capacity); return sb.ToString(); }
    public static string T(IntPtr h) { var sb = new StringBuilder(256); GetWindowTextW(h, sb, sb.Capacity); return sb.ToString(); }
    public static COMBOBOXINFO Combo(IntPtr h) { var ci = new COMBOBOXINFO(); ci.cbSize = Marshal.SizeOf(typeof(COMBOBOXINFO)); GetComboBoxInfo(h, ref ci); return ci; }
}
'@

$proc = Start-Process -FilePath $exe -WorkingDirectory $dir -PassThru
try {
    $hwnd = [IntPtr]::Zero
    for ($i = 0; $i -lt 100; ++$i) { Start-Sleep -Milliseconds 100; $proc.Refresh(); if ($proc.MainWindowHandle -ne 0) { $hwnd = $proc.MainWindowHandle; break } }
    Start-Sleep -Milliseconds 600
    $cr = New-Object Met+RECT; $null = [Met]::GetWindowRect($hwnd, [ref]$cr)
    Write-Output ("window rect: {0},{1} .. {2},{3}" -f $cr.L, $cr.T, $cr.R, $cr.B)
    foreach ($h in [Met]::Kids($hwnd)) {
        $c = [Met]::C($h); $t = [Met]::T($h)
        $r = New-Object Met+RECT; $null = [Met]::GetWindowRect($h, [ref]$r)
        $w = $r.R - $r.L; $ht = $r.B - $r.T
        $x = $r.L - $cr.L; $y = $r.T - $cr.T
        if ($c -eq 'ComboBox') {
            $ci = [Met]::Combo($h)
            $closed = $ci.rcItem.T + $ci.rcItem.B
            Write-Output ("{0,-14} pos=({1,4},{2,3}) size={3,4}x{4,3}  rcItem=T{5} B{6} R{7}  closed_h={8}" -f $c, $x, $y, $w, $ht, $ci.rcItem.T, $ci.rcItem.B, $ci.rcItem.R, $closed)
        } elseif ($t) {
            Write-Output ("{0,-14} pos=({1,4},{2,3}) size={3,4}x{4,3}  `"{5}`"" -f $c, $x, $y, $w, $ht, $t.Replace("`n", ' / ').Substring(0, [Math]::Min(30, $t.Length)))
        } else {
            Write-Output ("{0,-14} pos=({1,4},{2,3}) size={3,4}x{4,3}" -f $c, $x, $y, $w, $ht)
        }
    }
}
finally {
    if (-not $proc.HasExited) { $null = $proc.CloseMainWindow(); Start-Sleep -Milliseconds 2500 }
    if (-not $proc.HasExited) { $proc.Kill() }
}
