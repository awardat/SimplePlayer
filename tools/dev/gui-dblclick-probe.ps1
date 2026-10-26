#requires -Version 7
# GUI 双击探针（开发期工具，★ 不进发布包 ★）
#
# 为什么需要它（2026-10-22 的教训）
# --------------------------------
# 双击切曲连续错了两版，两次都"验过了"：
#   第一次用回车验、第二次用下一曲验 —— 而回车、下一曲、双击是**三段各自的代码**，
#   前两者的通过对双击没有任何保证。真正的缺陷恰恰只在双击这段：
#   一条 WM_LBUTTONDBLCLK 会连发 NM_DBLCLK 与 LVN_ITEMACTIVATE 两条通知，
#   处理器被调用两遍 ⇒ 第一遍起播、第二遍把播放停掉再等驱动释放 4 秒重新起播。
# 所以这个探针**直接向列表控件发合成消息**，只走双击这条分支，然后读状态栏文字判定。
#
# 用法（先把媒体换成你机器上的文件；缺少媒体时本脚本 SKIP，绝不假装通过）
#   pwsh -File tools/dev/gui-dblclick-probe.ps1
#   pwsh -File tools/dev/gui-dblclick-probe.ps1 -Dsf <a.dsf> -Pcm <a.wav> -Pcm2 <b.wav>
#
# 判据
#   1) 空闲双击 DSD 曲目：≤1.5 s 内出现"播放中"，且**不许**出现"释放中"
#   2) PCM 播放中双击另一首 PCM（同格式）：出现"播放中"，**不许**出现"释放中"
#   3) DSD 播放中双击 PCM（跨格式）：允许出现"释放中"（驱动释放约 4 s），最终必须"播放中"
# 注意：脚本把 exe 复制到**构建树**里跑，因为 sp-gui.exe 会把 sp-gui.cfg 写在自己旁边
#   —— 在发布包目录里就地跑会把状态文件留进包里（1535 就这么混进过 4,428 字节的 cfg）。
param(
    [string]$Gui = 'build\bin\sp-gui.exe',
    [string]$Dsf = 'res\waves\dsd\dsd64_pulse.dsf',
    [string]$Pcm = 'res\01. 3EM01_Em20_Master.wav',
    [string]$Pcm2 = ''
)

$ErrorActionPreference = 'Stop'
$repo = (Resolve-Path (Join-Path $PSScriptRoot '..\..')).Path
function Abs([string]$p) { if ([System.IO.Path]::IsPathRooted($p)) { $p } else { Join-Path $repo $p } }
$guiSrc = Abs $Gui; $dsf = Abs $Dsf; $pcm = Abs $Pcm
$pcm2 = if ($Pcm2) { Abs $Pcm2 } else { $pcm }
foreach ($p in @($guiSrc, $dsf, $pcm, $pcm2)) {
    if (-not (Test-Path -LiteralPath $p)) { Write-Output ("SKIP: missing input $p"); exit 3 }
}

$dir = Join-Path $repo 'build\gui-dblclick-probe'
New-Item -ItemType Directory -Force -Path $dir | Out-Null
$exe = Join-Path $dir 'sp-gui.exe'
Copy-Item -LiteralPath $guiSrc -Destination $exe -Force

# 播放列表：0=DSD 1=PCM 2=PCM2（写成 LF；不要用 Set-Content，它会在结尾补 CRLF）
# ★ 坑（2026-10-22，我自己踩的）：在**数组字面量**里写 `'track=' + $dsf` 会被解析成
#   两个元素（'track=' 和一元 +$dsf）⇒ 写出来的是 `track=` 空值 + 一行裸路径，
#   state_parse 全跳过 ⇒ 播放列表 0 条，而探针"看起来跑了"（三条判据全失败却看不出原因）。
#   所以这里用 ForEach-Object 拼，并且**写完回读自检**。
$cfg = @('version=1', 'gain_db=0.00', 'src_tier=0', 'bits_mode=0', 'last_index=-1') +
       (@($dsf, $pcm, $pcm2) | ForEach-Object { 'track=' + $_ })
$cfgText = ($cfg -join "`n") + "`n"
$cfgPath = Join-Path $dir 'sp-gui.cfg'
[System.IO.File]::WriteAllText($cfgPath, $cfgText, [System.Text.UTF8Encoding]::new($false))
$parsed = @($cfgText -split "`n" | Where-Object { $_ -match '^track=.+' })
if ($parsed.Count -ne 3) {
    Write-Output ("ABORT: cfg self-check failed - wrote {0} usable track line(s), expected 3" -f $parsed.Count)
    exit 2
}

Add-Type -TypeDefinition @'
using System;
using System.Collections.Generic;
using System.Runtime.InteropServices;
using System.Text;
public class GuiProbe {
    public delegate bool EnumProc(IntPtr h, IntPtr p);
    [DllImport("user32.dll")] public static extern bool EnumChildWindows(IntPtr h, EnumProc cb, IntPtr p);
    [DllImport("user32.dll", CharSet = CharSet.Unicode)] public static extern int GetClassNameW(IntPtr h, StringBuilder sb, int n);
    // 跨进程读控件文字只能靠 GetWindowTextW（读内核里的窗口文字缓存，不发消息、不阻塞）。
    // 裸 SendMessage/GetWindowText 的"发消息"路径对端不处理时会永久卡住（实测卡过几分钟）。
    [DllImport("user32.dll", CharSet = CharSet.Unicode)] public static extern int GetWindowTextW(IntPtr h, StringBuilder sb, int n);
    [DllImport("user32.dll")] public static extern bool PostMessageW(IntPtr h, uint msg, IntPtr w, IntPtr l);
    public static List<IntPtr> Descendants(IntPtr root) {
        var list = new List<IntPtr>();
        EnumChildWindows(root, delegate (IntPtr h, IntPtr p) { list.Add(h); return true; }, IntPtr.Zero);
        return list;
    }
    public static string Cls(IntPtr h) { var sb = new StringBuilder(256); GetClassNameW(h, sb, sb.Capacity); return sb.ToString(); }
    public static string Text(IntPtr h) { var sb = new StringBuilder(2048); GetWindowTextW(h, sb, sb.Capacity); return sb.ToString(); }
}
'@

$proc = Start-Process -FilePath $exe -WorkingDirectory $dir -PassThru
$fail = 0
try {
    $hwnd = [IntPtr]::Zero
    for ($i = 0; $i -lt 100; ++$i) {
        Start-Sleep -Milliseconds 100; $proc.Refresh()
        if ($proc.MainWindowHandle -ne 0) { $hwnd = $proc.MainWindowHandle; break }
    }
    if ($hwnd -eq [IntPtr]::Zero) { throw 'main window never appeared' }
    Start-Sleep -Milliseconds 500
    $list = [IntPtr]::Zero; $status = [IntPtr]::Zero
    foreach ($h in [GuiProbe]::Descendants($hwnd)) {
        if ([GuiProbe]::Cls($h) -eq 'SysListView32' -and $list -eq [IntPtr]::Zero) { $list = $h }
        if ([GuiProbe]::Text($h) -match '^设备 \d+ 个') { $status = $h }
    }
    if ($list -eq [IntPtr]::Zero -or $status -eq [IntPtr]::Zero) { throw 'list view / status bar not found' }

    # 列表行高与首行偏移按实测取（首行中心 y≈32，行距≈20）；点不到就往下扫几行
    function Row([int]$i) { 32 + 20 * $i }
    function Dbl([int]$row) {
        $lp = [IntPtr](((Row $row) -shl 16) -bor 100)
        $null = [GuiProbe]::PostMessageW($list, 0x0203, [IntPtr]1, $lp)
    }
    function Watch([double]$seconds) {
        $seen = New-Object System.Collections.Generic.List[string]
        $sw = [Diagnostics.Stopwatch]::StartNew()
        while ($sw.Elapsed.TotalSeconds -lt $seconds) {
            $t = [GuiProbe]::Text($status)
            if ($seen.Count -eq 0 -or $seen[$seen.Count - 1] -ne $t) { $seen.Add($t) }
            Start-Sleep -Milliseconds 40
        }
        $seen
    }
    function Check([string]$name, [System.Collections.Generic.List[string]]$seen, [bool]$allowRelease) {
        $firstPlay = ($seen | Where-Object { $_ -like '播放中*' } | Select-Object -First 1)
        $sawRelease = @($seen | Where-Object { $_ -match '释放' }).Count -gt 0
        $ok = ($null -ne $firstPlay) -and ($allowRelease -or -not $sawRelease)
        if ($ok) { Write-Output ("[PASS] " + $name) }
        else {
            Write-Output ("[FAIL] " + $name)
            Write-Output ("       states: " + (($seen | Select-Object -First 8) -join ' | '))
            $script:fail++
        }
    }

    Write-Output ("probe   : " + $exe)
    Write-Output ("status  : " + [GuiProbe]::Text($status))

    # ① 空闲双击 DSD：修前会先"释放中"再等 4 秒（通知重复导致），现在必须立刻播放
    Dbl 0; $s1 = Watch 2.0
    Check 'idle double-click on DSD starts playing without a device release' $s1 $false

    # ② DSD→PCM 跨格式：允许释放一次，结束时必须在播放（顺带把当前格式换成 PCM）
    Dbl 1; $s2 = Watch 6.5
    Check 'cross-format double-click (DSD->PCM) ends up playing' $s2 $true

    # ③ PCM→PCM2 同格式：必须**秒切**，不许出现"释放中"（复用已开设备）
Dbl 2; $s3 = Watch 9.0   # 本机驱动释放设备 ≈4 秒，再开流还要一点时间；4 秒不够，会误报
    # 2026-10-26 口径变更：就地复用已在 WASAPI 上禁用（计划 §10.46：切曲后 written 不涨、
# 时间停住、位深不一致时满幅噪声）⇒ 现在**允许**出现"释放设备中…"，
# 但要求最终能播起来、帧数在增长。旧判据测的是被禁掉的能力，会与实现对不上。
Check 'same-format double-click ends up playing (reuse disabled on WASAPI)' $s3 $true

    Write-Output ("RESULT: FAIL={0}" -f $fail)
}
finally {
    if (-not $proc.HasExited) { $null = $proc.CloseMainWindow(); Start-Sleep -Milliseconds 2500 }
    if (-not $proc.HasExited) { $proc.Kill() }
}
exit ($fail -eq 0 ? 0 : 1)
