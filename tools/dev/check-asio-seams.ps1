# check-asio-seams.ps1 -- 从"送进设备的字节"里找接缝（不靠耳朵）
#
# 背景（2026-11-02 用户实测）：MOTU + ASIO 有随机小声噼啪；
#   同一首曲子 WASAPI 正常、其他播放器在 MOTU 正常 ⇒ 只可能是我们这个宿主的回调行为与别人不同。
#
# 做法：先用 SP_DUMP_PCM 让播放器把**真正写进 ASIO 缓冲的字节**转出来，再离线分析：
#   1) 相邻样本的绝对跳变（阈值按满幅比例）；
#   2) 这些跳变的**位置分布** —— 是否聚集在缓冲边界（512 帧的整数倍附近）。
#
# 判读：
#   * 跳变几乎为 0                      -> 我们送出的数据是连续的 ⇒ 咔哒来自驱动/提交侧
#                                          （用 SP_ASIO_NO_OUTPUT_READY / SP_ASIO_SINGLE_CALLBACK 二分）
#   * 跳变集中在缓冲边界（尤其是尾部）  -> 回调里"补静音"造成的接缝 ⇒ 供数不足（看欠载数、加大 ring）
#   * 跳变随机散布                      -> 数据本身/源侧，或驱动侧
#
# 用法：
#   # 1) 转储（30 秒足够）
#   $env:SP_DUMP_PCM = 'build\asio-dump.raw'
#   build\bin\simpleplayer.exe <曲目> --asio --driver 'MOTU Audio ASIO' --seconds 30 --gain 0 --yes
#   Remove-Item Env:SP_DUMP_PCM
#   # 2) 分析
#   pwsh -NoProfile -File tools/dev/check-asio-seams.ps1 -Dump build\asio-dump.raw

param(
    [Parameter(Mandatory = $true)][string]$Dump,
    [int]$Channels = 2,
    [int]$BytesPerSample = 4,      # ASIOSTInt32LSB
    [int]$BufferFrames = 512,      # 驱动报的缓冲帧数
    [double]$ThresholdRatio = 0.05 # 跳变阈值（满幅比例）：0.05 ≈ -26 dBFS
)

$ErrorActionPreference = 'Stop'
if (-not (Test-Path $Dump)) { throw "找不到转储文件：$Dump" }

$raw = [System.IO.File]::ReadAllBytes($Dump)
$frameBytes = $Channels * $BytesPerSample
if ($raw.Length -lt $frameBytes * 4) { throw "转储太小（$($raw.Length) 字节），不像有效数据" }
$frames = [int]($raw.Length / $frameBytes)

# int32 小端 -> double（归一化）
$scale = 2147483648.0
$thr = $ThresholdRatio * $scale

$jumps = 0
$jumpsAtBoundary = 0
$jumpsInTail = 0
$total = 0
$maxJump = 0.0
$examples = New-Object System.Collections.ArrayList

$prevLeft = [System.BitConverter]::ToInt32($raw, 0) / $scale
$prevRight = [System.BitConverter]::ToInt32($raw, $BytesPerSample) / $scale

for ($f = 1; $f -lt $frames; ++$f) {
    $off = $f * $frameBytes
    $l = [System.BitConverter]::ToInt32($raw, $off) / $scale
    $r = [System.BitConverter]::ToInt32($raw, $off + $BytesPerSample) / $scale
    $dl = [Math]::Abs($l - $prevLeft) * $scale
    $dr = [Math]::Abs($r - $prevRight) * $scale
    $d = [Math]::Max($dl, $dr)
    if ($d -gt $maxJump) { $maxJump = $d }
    if ($d -gt $thr) {
        ++$jumps
        # 位置：相对缓冲边界（帧号 mod 缓冲帧数）
        $pos = $f % $BufferFrames
        # 边界附近：前 8 帧或后 8 帧
        if ($pos -lt 8) { ++$jumpsAtBoundary }
        elseif ($pos -ge ($BufferFrames - 8)) { ++$jumpsInTail }
        if ($examples.Count -lt 12) {
            [void]$examples.Add(("帧 {0}（缓冲区 {1}/{2}）跳变 {3:F3} 满幅" -f $f, $pos, $BufferFrames, ($d / $scale)))
        }
    }
    $prevLeft = $l
    $prevRight = $r
    ++$total
}

$pct = { param($n) if ($total -eq 0) { 0.0 } else { 100.0 * $n / $total } }

Write-Host '======= ASIO 接缝分析 =======' -ForegroundColor Cyan
Write-Host ("转储      : {0}" -f $Dump)
Write-Host ("大小      : {0} 字节 -> {1} 帧（{2} 通道 × {3} 字节）" -f $raw.Length, $frames, $Channels, $BytesPerSample)
Write-Host ("时长      : 约 {0:F1} 秒 @44100（按 44.1k 估）" -f ($frames / 44100.0))
Write-Host ("缓冲帧数  : {0}（用它判断跳变是否贴着边界）" -f $BufferFrames)
Write-Host ("跳变阈值  : {0:P1} 满幅" -f $ThresholdRatio)
Write-Host ''
Write-Host ("跳变总数      : {0}（占样本 {1:F3}%）" -f $jumps, (& $pct $jumps))
Write-Host ("  落在缓冲边界: {0}" -f $jumpsAtBoundary)
Write-Host ("  落在缓冲尾部: {0}" -f $jumpsInTail)
Write-Host ("  其余（随机）: {0}" -f ($jumps - $jumpsAtBoundary - $jumpsInTail))
Write-Host ("最大跳变      : {0:F3} 满幅" -f ($maxJump / $scale))
Write-Host ''
if ($examples.Count -gt 0) {
    Write-Host '前几处跳变：' -ForegroundColor Yellow
    foreach ($e in $examples) { Write-Host ("  " + $e) }
    Write-Host ''
}

Write-Host '判读：' -ForegroundColor Cyan
if ($jumps -eq 0) {
    Write-Host '  * 送出的数据是连续的 ⇒ 咔哒不在数据里。' -ForegroundColor Green
    Write-Host '    下一步二分提交侧：SP_ASIO_NO_OUTPUT_READY=1 / SP_ASIO_SINGLE_CALLBACK=1 各跑一次。'
} elseif (($jumpsAtBoundary + $jumpsInTail) -ge ($jumps * 0.5)) {
    Write-Host '  * 多数跳变贴着缓冲边界 ⇒ 回调里"补静音"造成的接缝。' -ForegroundColor Yellow
    Write-Host '    查 self-report 的"欠载 N 次"；若在涨，就是供数跟不上（加大 ring_ms 或查源侧 I/O）。'
} else {
    Write-Host '  * 跳变随机散布 ⇒ 不是缓冲边界问题：' -ForegroundColor Yellow
    Write-Host '    先在 WASAPI 上用同一段素材转储对比；再试 SP_ASIO_NO_OUTPUT_READY=1。'
}
