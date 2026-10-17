# M1 判据（需要真音频设备与真实播放）
#
# 为什么是独立脚本而不是 ctest：这三条判据都要**真的把字节送进设备**（还要能出声），
# 无头环境/CI 上跑不了。所以它是"过程级判据"：本地验收与发布前必须跑一遍。
#
# 判据：
#   ① 位精确：16 位源 → 独占 16 位，转储与源 data **逐字节相同**（多余尾部必须全 0）
#   ② 格式被拒必须失败：--strict-format + 24 位源（本机端点不接受 24 位容器）⇒ 退出码 1
#   ③ 自报：输出里必须同时出现"实际格式"与"是否旁通"
#
# 用法：pwsh -File tools/dev/check-m1.ps1 [-Seconds 2] [-BufferMs 40]
# 退出码：0 = 全部通过；1 = 有判据失败；2 = 环境问题（没有播放器/没有设备）
param(
    [string]$Player = "build\bin\simpleplayer.exe",
    [int]$Seconds = 2,
    [int]$BufferMs = 40,
    [string]$Work = "sp_test_fixtures\m1check"
)

$ErrorActionPreference = 'Stop'
$fail = 0

function Say([string]$s) { Write-Output $s }

if (-not (Test-Path -LiteralPath $Player)) {
    Say "找不到播放器：$Player（先构建：cmake --build build）"
    exit 2
}
New-Item -ItemType Directory -Force -Path $Work | Out-Null

function New-TestWav([string]$path, [int]$bits, [double]$seconds, [int]$rate = 44100,
                     [double]$freq = 997.0, [double]$amp = 0.5) {
    $frames = [int]($seconds * $rate)
    $bps = $bits / 8
    $data = New-Object byte[] ($frames * 2 * $bps)
    for ($i = 0; $i -lt $frames; $i++) {
        $x = $amp * [math]::Sin(2 * [math]::PI * $freq * $i / $rate)
        if ($bits -eq 16) {
            $v = [int16][math]::Round($x * 32767)
            $b = [BitConverter]::GetBytes($v)
            [Array]::Copy($b, 0, $data, $i * 4, 2)
            [Array]::Copy($b, 0, $data, $i * 4 + 2, 2)
        } else {
            $v = [int][math]::Round($x * 8388607)
            if ($v -lt 0) { $v += 16777216 }
            $data[$i * 6 + 0] = [byte]($v -band 0xFF)
            $data[$i * 6 + 1] = [byte](($v -shr 8) -band 0xFF)
            $data[$i * 6 + 2] = [byte](($v -shr 16) -band 0xFF)
            [Array]::Copy($data, $i * 6, $data, $i * 6 + 3, 3)
        }
    }
    $ms = New-Object System.IO.MemoryStream
    $bw = New-Object System.IO.BinaryWriter($ms)
    $bw.Write([char[]]'RIFF'); $bw.Write([int](36 + $data.Length)); $bw.Write([char[]]'WAVE')
    $bw.Write([char[]]'fmt '); $bw.Write([int]16); $bw.Write([int16]1); $bw.Write([int16]2)
    $bw.Write([int]$rate); $bw.Write([int]($rate * 2 * $bps)); $bw.Write([int16](2 * $bps))
    $bw.Write([int16]$bits)
    $bw.Write([char[]]'data'); $bw.Write([int]$data.Length); $bw.Write($data)
    $bw.Flush()
    [System.IO.File]::WriteAllBytes($path, $ms.ToArray())
    $bw.Dispose(); $ms.Dispose()
    return $data
}

# ---------------- 判据 ①：位精确 ----------------
Say "=== 判据 ①：位精确（16 位源 → 独占 16 位）==="
$wav16 = Join-Path $Work 'm1_16.wav'
$src16 = New-TestWav -path $wav16 -bits 16 -seconds $Seconds
$dump16 = Join-Path $Work 'm1_16.raw'
Remove-Item -LiteralPath $dump16 -ErrorAction SilentlyContinue
$env:SP_DUMP_PCM = (Resolve-Path $Work).Path + '\m1_16.raw'
$out = & $Player $wav16 --seconds $Seconds --yes --buffer-ms $BufferMs 2>&1 | Out-String
$code = $LASTEXITCODE
Remove-Item Env:\SP_DUMP_PCM -ErrorAction SilentlyContinue
if ($code -ne 0) { Say "  ✗ 播放退出码 $code"; Say $out; $fail++ }
if (-not (Test-Path -LiteralPath $dump16)) { Say "  ✗ 没有生成转储"; $fail++ }
else {
    $dump = [System.IO.File]::ReadAllBytes($dump16)
    Say ("  源 data {0:N0} 字节；转储 {1:N0} 字节" -f $src16.Length, $dump.Length)
    if ($dump.Length -lt $src16.Length) { Say "  ✗ 转储比源短（有帧没送出去）"; $fail++ }
    else {
        $same = $true
        for ($i = 0; $i -lt $src16.Length; $i++) {
            if ($dump[$i] -ne $src16[$i]) { $same = $false; Say "  ✗ 首个差异在偏移 $i"; $fail++; break }
        }
        if ($same) { Say "  ✔ 与源 data 逐字节相同" }
        if ($dump.Length -gt $src16.Length) {
            $tailZero = $true
            for ($i = $src16.Length; $i -lt $dump.Length; $i++) { if ($dump[$i] -ne 0) { $tailZero = $false; break } }
            Say ("  尾部多出 {0:N0} 字节，全 0 = {1}" -f ($dump.Length - $src16.Length), $tailZero)
            if (-not $tailZero) { Say "  ✗ 尾部非 0（末尾补零段应全 0）"; $fail++ }
        }
    }
    # 自报（判据 ③ 的一部分）
    if ($out -match '实际格式' -and $out -match '是否旁通') { Say "  ✔ 自报含"实际格式"与"是否旁通"" }
    else { Say "  ✗ 自报缺少实际格式或旁通状态"; $fail++ }
}

# ---------------- 判据 ②：格式被拒必须失败 ----------------
Say ""
Say "=== 判据 ②：--strict-format + 24 位源 ⇒ 必须失败（退出码 1）==="
$wav24 = Join-Path $Work 'm1_24.wav'
[void](New-TestWav -path $wav24 -bits 24 -seconds 0.5)
$out2 = & $Player $wav24 --strict-format --yes 2>&1 | Out-String
$code2 = $LASTEXITCODE
if ($code2 -eq 1) { Say "  ✔ 退出码 1" } else { Say "  ✗ 退出码 $code2（期望 1）"; $fail++ }
$reason = ($out2 -split "`r?`n" | Where-Object { $_ -match '拒绝|失败' } | Select-Object -First 1)
if ($reason) { Say ("  原因：{0}" -f $reason.Trim()) } else { Say "  ✗ 没有说清原因"; $fail++ }

Say ""
if ($fail -eq 0) { Say "M1 判据：全部通过 ✔"; exit 0 }
Say ("M1 判据：{0} 项失败 ✗" -f $fail)
exit 1
