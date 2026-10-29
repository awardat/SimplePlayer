# asio-zero-callback-matrix.ps1 -- 一条命令跑完"零回调"的对照矩阵
#
# 为什么数字从 --report 文件读，而不是抓中文 stdout：
#   实测（2026-10-29，用户机器）：第一版脚本用中文正则抓管道输出，四项全变 "?" --
#   播放器往管道写的是 UTF-8，PowerShell 按控制台编码（GBK）解码 => 中文乱码 => 匹配失败。
#   而探针是纯 ASCII，所以它那行一直正常（这正是误导人的地方）。
#   => 所有判据数字都来自 --report（ASCII 键、显式 UTF-8 读），中文输出只用于给人看。

param(
    [string]$PlayerExe = 'build\bin\simpleplayer.exe',
    [string]$AsioProbe = 'D:\code\MotuULmk3\asio_host\asio_probe.exe',
    [string]$AsioDll   = 'C:\Program Files\MOTU\MFWAASIO.DRV',
    [string]$DriverName = 'MOTU Audio ASIO',
    [string]$Track     = '',
    [int]$Seconds      = 2,
    [int]$GainDb       = -20,
    [string]$OutDir    = 'build\asio-matrix'
)

$ErrorActionPreference = 'Stop'
try { [Console]::OutputEncoding = New-Object System.Text.UTF8Encoding($false) } catch { }

if (-not (Test-Path $PlayerExe)) { throw "找不到播放器：$PlayerExe" }
if (-not $Track) {
    $cand = Get-ChildItem 'D:\Music' -Recurse -Filter '*.wav' -ErrorAction SilentlyContinue | Select-Object -First 1
    if (-not $cand) { $cand = Get-ChildItem 'res' -Filter '*.wav' -ErrorAction SilentlyContinue | Select-Object -First 1 }
    if (-not $cand) { throw '没有指定 -Track，也找不到默认素材' }
    $Track = $cand.FullName
}
if (-not (Test-Path $OutDir)) { New-Item -ItemType Directory -Path $OutDir -Force | Out-Null }
$stamp = Get-Date -Format 'HHmmss'

function Parse-Report([string]$path) {
    $h = @{}
    if (-not (Test-Path $path)) { return $h }
    foreach ($line in (Get-Content $path -Encoding utf8)) {
        $i = $line.IndexOf('=')
        if ($i -gt 0) { $h[$line.Substring(0, $i).Trim()] = $line.Substring($i + 1).Trim() }
    }
    return $h
}
function Val($h, [string]$key, [string]$default = '?') {
    if ($h.ContainsKey($key) -and $h[$key] -ne '') { return $h[$key] }
    return $default
}

Write-Host "======= ASIO 零回调对照矩阵 =======" -ForegroundColor Cyan
Write-Host ("track  : {0}" -f (Split-Path $Track -Leaf))
Write-Host ("driver : {0}" -f $DriverName)
Write-Host ''

Write-Host '[基线] 参考探针 ...' -ForegroundColor Yellow
if (Test-Path $AsioProbe) {
    $probe = (& $AsioProbe $AsioDll --seconds 1 --minimal 2>&1 | Out-String)
    $m = [regex]::Match($probe, 'bufferSwitch callbacks\s*:\s*(\d+)')
    $pCb = if ($m.Success) { [int]$m.Groups[1].Value } else { -1 }
    $mc = [regex]::Match($probe, 'channels\s*:\s*in=(\d+) out=(\d+)')
    $pCh = if ($mc.Success) { "$($mc.Groups[1].Value)进/$($mc.Groups[2].Value)出" } else { '?' }
    if ($pCb -gt 0) {
        Write-Host ("  OK   探针 callbacks={0}（{1}）" -f $pCb, $pCh) -ForegroundColor Green
    } else {
        Write-Host ("  FAIL 探针 callbacks={0}（{1}）" -f $pCb, $pCh) -ForegroundColor Red
        Write-Host '  >>> 探针也是 0 回调 => 设备数据面当前不可用，先重插/重启驱动，别下结论。' -ForegroundColor Red
    }
} else {
    Write-Host ("  跳过（找不到探针：{0}）" -f $AsioProbe) -ForegroundColor DarkYellow
}
Write-Host ''

$combos = @(
    @{ Name = '默认（全部修复）'; Args = @();                     Env = @{} },
    @{ Name = '整条输出总线';     Args = @('--asio-register-all'); Env = @{} },
    @{ Name = '不注册输入';       Args = @('--asio-no-inputs');    Env = @{} },
    @{ Name = '不切采样率';       Args = @(); Env = @{ SP_ASIO_NO_SETRATE = '1' } }
)

$rows = @()
$n = 0
foreach ($c in $combos) {
    ++$n
    Write-Host ("[播放器] {0} ..." -f $c.Name) -ForegroundColor Yellow
    foreach ($k in $c.Env.Keys) { Set-Item -Path ("Env:" + $k) -Value $c.Env[$k] }
    $rep = Join-Path $OutDir ("pcm-{0}-{1}.txt" -f $stamp, $n)
    $log = Join-Path $OutDir ("pcm-{0}-{1}.log" -f $stamp, $n)
    $argv = @($Track, '--asio', '--driver', $DriverName, '--seconds', $Seconds,
              '--gain', $GainDb, '--yes', '--report', $rep) + $c.Args
    (& $PlayerExe @argv 2>&1 | Out-String) | Set-Content -Path $log -Encoding utf8
    foreach ($k in $c.Env.Keys) { Remove-Item -Path ("Env:" + $k) -ErrorAction SilentlyContinue }

    $r = Parse-Report $rep
    $cb   = Val $r 'callbacks' '-'
    $inr  = Val $r 'inputs_registered' '-'
    $outr = Val $r 'outputs_registered' '-'
    $orok = Val $r 'output_ready_ok' '-'
    $mesg = Val $r 'asio_message_total' '-'
    $m7   = Val $r 'asio_message_timeinfo' '-'
    $verd = Val $r 'verdict' '(无 report)'

    $ok = ($verd -eq 'PASS')
    Write-Host ("  {0} verdict={1} callbacks={2} 注册={3}进/{4}出 outputReady={5} asioMessage={6}(7={7})" `
        -f $(if ($ok) { 'OK  ' } else { 'FAIL' }), $verd, $cb, $inr, $outr, $orok, $mesg, $m7)
    if (-not (Test-Path $rep)) {
        Write-Host ("        （没有 report 文件；原始输出见 {0}）" -f $log) -ForegroundColor DarkYellow
    }
    $rows += [pscustomobject]@{
        组合 = $c.Name; 判定 = $verd; 回调 = $cb
        注册进 = $inr; 注册出 = $outr; outputReady = $orok
        asioMsg = $mesg; sel7 = $m7; 日志 = (Split-Path $log -Leaf)
    }
}

Write-Host ''
Write-Host '======= 汇总 =======' -ForegroundColor Cyan
$rows | Format-Table -AutoSize | Out-String -Width 200 | Write-Host
Write-Host ("原始报告/日志目录：{0}" -f (Resolve-Path $OutDir))

$tips = @(
    '',
    '怎么读：',
    '  * 基线探针 FAIL          -> 设备当前不可用，先别下结论（重插 USB / 重启驱动后重跑）。',
    '  * 默认 OK                -> 修好了。',
    '  * 只有"整条输出总线"OK   -> 该驱动要求把整条输出总线交给它（已支持，可改默认）。',
    '  * 只有"不注册输入"OK     -> 注册输入反而触发问题（按驱动分支处理）。',
    '  * 只有"不切采样率"OK     -> 切率让它不回调（切率失败时应回退到设备原率）。',
    '  * 四种全 FAIL 而探针 OK  -> 还有别的差异：把这张表 + build\asio-matrix\pcm-*.log 贴回来。'
)
foreach ($t in $tips) { Write-Host $t }
