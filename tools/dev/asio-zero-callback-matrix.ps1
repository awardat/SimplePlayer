# asio-zero-callback-matrix.ps1 —— 一条命令跑完"零回调"的对照矩阵
#
# 背景：同一台机器上，参考探针（asio_probe.exe）能拿到回调，SimplePlayer 拿到 0 次。
# 已经补上的差异（selector 7 应答 / 启动后轮询 outputReady / 注册输入通道 / init 传窗口）
# 都需要在**设备正常**的机器上验证；本脚本把验证做成一次可复现的矩阵。
#
# 它做两件事：
#   1) 先跑参考探针 —— **基线**：探针也必须 > 0 回调，否则设备本身是坏的，后面的结论无效；
#   2) 再用播放器跑四种组合，逐个抓自报里的关键数字。
#
# 用法：
#   pwsh -NoProfile -File tools/dev/asio-zero-callback-matrix.ps1
#   pwsh -NoProfile -File tools/dev/asio-zero-callback-matrix.ps1 -Track 'D:\Music\x.wav' -Seconds 2
#
# 判读见输出末尾的"怎么读"。

param(
    [string]$PlayerExe = 'build\bin\simpleplayer.exe',
    [string]$AsioProbe = 'D:\code\MotuULmk3\asio_host\asio_probe.exe',
    [string]$AsioDll   = 'C:\Program Files\MOTU\MFWAASIO.DRV',
    [string]$DriverName = 'MOTU Audio ASIO',
    [string]$Track     = '',
    [int]$Seconds      = 2,
    [int]$GainDb       = -20
)

$ErrorActionPreference = 'Stop'
if (-not (Test-Path $PlayerExe)) { throw "找不到播放器：$PlayerExe（先构建）" }
if (-not $Track) {
    $cand = Get-ChildItem 'D:\Music' -Recurse -Filter '*.wav' -ErrorAction SilentlyContinue |
            Select-Object -First 1
    if (-not $cand) { $cand = Get-ChildItem 'res' -Filter '*.wav' -ErrorAction SilentlyContinue |
                              Select-Object -First 1 }
    if (-not $cand) { throw '没有指定 -Track，也找不到默认素材' }
    $Track = $cand.FullName
}

function Grab([string]$text, [string]$pattern, [string]$default = '?') {
    $m = [regex]::Match($text, $pattern)
    if ($m.Success) { return $m.Groups[1].Value.Trim() }
    return $default
}

Write-Host "======= ASIO 零回调对照矩阵 =======" -ForegroundColor Cyan
Write-Host ("track  : {0}" -f (Split-Path $Track -Leaf))
Write-Host ("driver : {0}" -f $DriverName)
Write-Host ''

# ---------------------------------------------------------------- 基线：探针
Write-Host '[基线] 参考探针 ...' -ForegroundColor Yellow
if (Test-Path $AsioProbe) {
    $probe = (& $AsioProbe $AsioDll --seconds 1 --minimal 2>&1 | Out-String)
    $pCb = Grab $probe 'bufferSwitch callbacks\s*:\s*(\d+)'
    $pCh = Grab $probe 'channels\s*:\s*in=(\d+) out=(\d+)'
    $pOk = if ($pCb -match '^\d+$' -and [int]$pCb -gt 0) { 'OK  ' } else { 'FAIL' }
    Write-Host ("  {0} 探针 callbacks={1}  (channels in/out={2})" -f $pOk, $pCb, ($pCh -replace ' ', '/'))
    if ($pOk -eq 'FAIL') {
        Write-Host '  >>> 探针也是 0 回调 ⇒ 这台机器的 ASIO 数据面当前是坏的。' -ForegroundColor Red
        Write-Host '      先重插/重启驱动，直到探针 > 0，再看下面的播放器结果。' -ForegroundColor Red
    }
} else {
    Write-Host ("  跳过（找不到探针：{0}）" -f $AsioProbe) -ForegroundColor DarkYellow
}
Write-Host ''

# ---------------------------------------------------------------- 播放器组合
$combos = @(
    @{ Name = '默认（补齐全部修复）';   Args = @();                     Env = @{} },
    @{ Name = '整条输出总线';           Args = @('--asio-register-all'); Env = @{} },
    @{ Name = '不注册输入（对照）';     Args = @('--asio-no-inputs');    Env = @{} },
    @{ Name = '不切采样率（对照）';     Args = @();  Env = @{ SP_ASIO_NO_SETRATE = '1' } }
)

$rows = @()
foreach ($c in $combos) {
    Write-Host ("[播放器] {0} ..." -f $c.Name) -ForegroundColor Yellow
    foreach ($k in $c.Env.Keys) { Set-Item -Path ("Env:" + $k) -Value $c.Env[$k] }
    $argv = @($Track, '--asio', '--driver', $DriverName, '--seconds', $Seconds,
              '--gain', $GainDb, '--yes') + $c.Args
    $out = (& $PlayerExe @argv 2>&1 | Out-String)
    foreach ($k in $c.Env.Keys) { Remove-Item -Path ("Env:" + $k) -ErrorAction SilentlyContinue }

    $cb    = Grab $out '回调\s*:\s*(\d+)\s*次'
    $oreg  = Grab $out '注册输入\s*:\s*(\d+)\s*个'
    $orok  = Grab $out 'outputReady\s*:\s*成功\s*(\d+)\s*次'
    $mesg  = Grab $out 'asioMessage 共 (\d+) 次'
    $setup = Grab $out 'ASIOCreateBuffers 成功（([^）]+)）'
    $ok    = if ($cb -match '^\d+$' -and [int]$cb -gt 0) { 'OK  ' } else { 'FAIL' }

    Write-Host ("  {0} callbacks={1}  注册输入={2}  outputReady成功={3}  asioMessage={4}  [{5}]" `
                -f $ok, $cb, $oreg, $orok, $mesg, $setup)
    $rows += [pscustomobject]@{
        组合 = $c.Name; 结果 = $ok.Trim(); 回调 = $cb; 注册输入 = $oreg
        outputReady = $orok; asioMessage = $mesg; 注册 = $setup
    }
}

Write-Host ''
Write-Host '======= 汇总 =======' -ForegroundColor Cyan
$rows | Format-Table -AutoSize | Out-String -Width 160 | Write-Host

Write-Host @'
怎么读：

  * 基线探针 FAIL          → 设备当前是坏的，先别下结论（重插 USB / 重启驱动后重跑）。
  * 默认就 OK              → 修好了；把这一行贴回来即可。
  * 只有"整条输出总线"OK   → 该驱动要求把整条输出总线交给它（我们已支持，只是默认不开）。
  * 只有"不注册输入"OK     → 注册输入反而触发问题（把这几行贴回来，我按驱动分支处理）。
  * 只有"不切采样率"OK     → 切率让它不回调（需要在切率失败时回退到设备原率）。
  * 四种全 FAIL 而探针 OK  → 还有别的差异；请把**这一整段输出**贴回来，
                             并附 `sp-list --no-input` 的输出（我要看驱动报的通道/类型/缓冲）。
'@ | Write-Host
