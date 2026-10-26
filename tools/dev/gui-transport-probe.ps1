#requires -Version 7
# 播放键/停止键状态探针（开发期工具，★ 不进发布包 ★）
# 复现用户报的现象：列表里没焦点时按 ▶ 不播放；有焦点播放后 ▶ 不显示按下、■ 变灰无法停止。
# 读的是**控件真实状态**（IsWindowEnabled + BM_GETCHECK），不是看截图猜。
param([string]$Gui = 'build\bin\sp-gui.exe', [string]$Play = '', [switch]$SelectFirst, [switch]$ThenStop,
      [switch]$Asio, [int]$HoldSeconds = 0)

$ErrorActionPreference = 'Stop'
$repo = (Resolve-Path (Join-Path $PSScriptRoot '..\..')).Path
function Abs([string]$p) { if ([System.IO.Path]::IsPathRooted($p)) { $p } else { Join-Path $repo $p } }
$dir = Abs 'build\gui-transport-probe'
New-Item -ItemType Directory -Force -Path $dir | Out-Null
$exe = Join-Path $dir 'sp-gui.exe'
Copy-Item -LiteralPath (Abs $Gui) -Destination $exe -Force
if ($Play) {
    $media = Abs $Play
    if (-not (Test-Path -LiteralPath $media)) { throw "missing media: $media" }
    $cfg = @('version=1', 'gain_db=0.00', 'src_tier=0', 'bits_mode=0', 'last_index=-1') +
           (@($media) | ForEach-Object { 'track=' + $_ })
    [System.IO.File]::WriteAllText((Join-Path $dir 'sp-gui.cfg'), (($cfg -join "`n") + "`n"),
                                   [System.Text.UTF8Encoding]::new($false))
}

Add-Type -TypeDefinition @'
using System;
using System.Collections.Generic;
using System.Runtime.InteropServices;
using System.Text;
public class TP {
    public delegate bool EnumProc(IntPtr h, IntPtr p);
    [DllImport("user32.dll")] public static extern bool EnumChildWindows(IntPtr h, EnumProc cb, IntPtr p);
    [DllImport("user32.dll", CharSet = CharSet.Unicode)] public static extern int GetClassNameW(IntPtr h, StringBuilder sb, int n);
    [DllImport("user32.dll", CharSet = CharSet.Unicode)] public static extern int GetWindowTextW(IntPtr h, StringBuilder sb, int n);
    [DllImport("user32.dll")] public static extern bool PostMessageW(IntPtr h, uint msg, IntPtr w, IntPtr l);
    [DllImport("user32.dll")] public static extern bool IsWindowEnabled(IntPtr h);
    [DllImport("user32.dll", CharSet = CharSet.Unicode)] public static extern IntPtr SendMessageW(IntPtr h, uint msg, IntPtr w, IntPtr l);
    [DllImport("user32.dll", CharSet = CharSet.Unicode, EntryPoint = "SendMessageW")] public static extern IntPtr SendMessageStr(IntPtr h, uint msg, IntPtr w, System.Text.StringBuilder l);
    public static List<IntPtr> Kids(IntPtr r) { var l = new List<IntPtr>(); EnumChildWindows(r, delegate(IntPtr h, IntPtr p){ l.Add(h); return true; }, IntPtr.Zero); return l; }
    public static string C(IntPtr h) { var sb = new StringBuilder(256); GetClassNameW(h, sb, sb.Capacity); return sb.ToString(); }
    public static string T(IntPtr h) { var sb = new StringBuilder(2048); GetWindowTextW(h, sb, sb.Capacity); return sb.ToString(); }
}
'@

$proc = Start-Process -FilePath $exe -WorkingDirectory $dir -PassThru
try {
    $hwnd = [IntPtr]::Zero
    for ($i = 0; $i -lt 100; ++$i) { Start-Sleep -Milliseconds 100; $proc.Refresh(); if ($proc.MainWindowHandle -ne 0) { $hwnd = $proc.MainWindowHandle; break } }
    if ($hwnd -eq [IntPtr]::Zero) { throw 'no main window' }
    Start-Sleep -Milliseconds 800

    $byText = @{}; $list = [IntPtr]::Zero; $status = [IntPtr]::Zero
    foreach ($h in [TP]::Kids($hwnd)) {
        $c = [TP]::C($h); $t = [TP]::T($h)
        if ($c -eq 'SysListView32') { $list = $h }
        elseif ($c -eq 'Button') { $byText[$t] = $h }
        if ($t -match '^设备 \d+ 个|^停止|^播放中|^已暂停') { $status = $h }
    }
    function Snap([string]$tag) {
        $st = if ($status -ne [IntPtr]::Zero) { [TP]::T($status) } else { '<none>' }
        $parts = @()
        foreach ($k in '◀◀', '▶', '❚❚', '■', '▶▶') {
            if ($byText.ContainsKey($k)) {
                $h = $byText[$k]
                $chk = [int]([TP]::SendMessageW($h, 0x00F0, [IntPtr]0, [IntPtr]0))   # BM_GETCHECK
                $en = [TP]::IsWindowEnabled($h)
                $parts += ('{0}:chk={1},en={2}' -f $k, $chk, $(if ($en) { 1 } else { 0 }))
            }
        }
        # 信息面板里的"时间"那一行（ASIO 下曾经永远 0:00）
        $timeLine = ''
        foreach ($h in [TP]::Kids($hwnd)) {
            if ([TP]::C($h) -eq 'Static') {
                $txt = [TP]::T($h)
                if ($txt -match '(?m)^时间') { $timeLine = ($txt -split "`r?`n" | Where-Object { $_ -match '^时间' } | Select-Object -First 1); break }
            }
        }
        Write-Output ('{0,-22} status="{1}"  {2}  [{3}]' -f $tag, $st, ($parts -join '  '), $timeLine)
    }

    Snap 't=-1 (startup)'

    # -Asio：把 Output 下拉切到第一个含 "ASIO" 的条目（界面上选 ASIO，才能验 ASIO 那条路）
    if ($Asio) {
        $combo = [IntPtr]::Zero
        foreach ($h in [TP]::Kids($hwnd)) { if ([TP]::C($h) -eq 'ComboBox') { $combo = $h; break } }
        if ($combo -ne [IntPtr]::Zero) {
            $n = [int]([TP]::SendMessageW($combo, 0x0146, [IntPtr]0, [IntPtr]0))   # CB_GETCOUNT
            $picked = -1
            for ($i = 0; $i -lt $n; ++$i) {
                $len = [int]([TP]::SendMessageW($combo, 0x0149, [IntPtr]$i, [IntPtr]0))   # CB_GETLBTEXTLEN
                $sb = New-Object System.Text.StringBuilder ($len + 2)
                $null = [TP]::SendMessageStr($combo, [uint32]0x0148, [IntPtr]$i, $sb)     # CB_GETLBTEXT
                if ($sb.ToString() -match 'ASIO') { $picked = $i; break }
            }
            if ($picked -ge 0) {
                $null = [TP]::SendMessageW($combo, 0x014E, [IntPtr]$picked, [IntPtr]0)    # CB_SETCURSEL
                Start-Sleep -Milliseconds 400
                Write-Output ("asio    : 选中 Output 第 {0} 项" -f $picked)
            } else {
                Write-Output 'asio    : 下拉里没有 ASIO 条目'
            }
        }
        Start-Sleep -Milliseconds 200
        Snap 'after selecting ASIO'
    }
    if ($SelectFirst) {
        $lp = [IntPtr]((32 -shl 16) -bor 100)
        $null = [TP]::PostMessageW($list, 0x0201, [IntPtr]1, $lp)   # 单击选中第 1 行
        $null = [TP]::PostMessageW($list, 0x0202, [IntPtr]0, $lp)
        Start-Sleep -Milliseconds 600
        Snap 'after selecting row 0'
    }

    if ($byText.ContainsKey('▶')) {
        $null = [TP]::PostMessageW($byText['▶'], 0x00F5, [IntPtr]0, [IntPtr]0)   # BM_CLICK
        Start-Sleep -Milliseconds 1500
        Snap 'after clicking ▶'
        Start-Sleep -Milliseconds 1500
        Snap 'after 1.5 s more'
    }

    # -HoldSeconds：再多等 n 秒后补一次快照（用来验"播 N 秒会不会被提前掐断"）
    if ($HoldSeconds -gt 0) {
        Start-Sleep -Seconds $HoldSeconds
        Snap ("after {0} s more" -f $HoldSeconds)
    }

    # 停止 → 释放：这正是"停止后释放"那条流程，用户 2026-10-23 报过它没法试
    if ($ThenStop -and $byText.ContainsKey('■')) {
        $null = [TP]::PostMessageW($byText['■'], 0x00F5, [IntPtr]0, [IntPtr]0)
        $sw = [Diagnostics.Stopwatch]::StartNew()
        $prev = ''
        while ($sw.Elapsed.TotalSeconds -lt 7.5) {
            Start-Sleep -Milliseconds 250
            $st = if ($status -ne [IntPtr]::Zero) { [TP]::T($status) } else { '<none>' }
            $enStop = if ($byText.ContainsKey('■')) { [TP]::IsWindowEnabled($byText['■']) } else { $false }
            $enPlay = if ($byText.ContainsKey('▶')) { [TP]::IsWindowEnabled($byText['▶']) } else { $false }
            $sig = "$st|$enStop|$enPlay"
            if ($sig -ne $prev) {
                Write-Output ('  t={0,4:N1}s  status="{1}"  ■en={2}  ▶en={3}' -f $sw.Elapsed.TotalSeconds, $st,
                              $(if ($enStop) { 1 } else { 0 }), $(if ($enPlay) { 1 } else { 0 }))
                $prev = $sig
            }
        }
    }
}
finally {
    if (-not $proc.HasExited) { $null = $proc.CloseMainWindow(); Start-Sleep -Milliseconds 7000 }
    if (-not $proc.HasExited) { $proc.Kill(); Start-Sleep -Milliseconds 3000 }
}
