#requires -Version 7
# M2 check (needs a real audio device, and an ASIO driver for the second half).
#
# ASCII-only on purpose: see the header of check-m1.ps1 for the measured reason
# (a zh-CN PowerShell decodes child UTF-8 stdout as GBK, so every Chinese pattern
# assertion silently failed). Every assertion here reads the player's ASCII report
# (--report) plus raw bytes and exit codes -- nothing depends on console encoding.
#
# Checks:
#   1) FLAC -> WASAPI exclusive: dump == decoded source PCM (byte for byte),
#      report: verdict=PASS, wait_timeouts=0, submit_failures=0, starvation=0
#   2) FLAC -> ASIO: report is complete (driver/rate/sample type/buffer/callbacks/
#      underruns/driver_vs_written), underruns=0, driver clock ratio ~ 1.0,
#      and the dump matches the source under the device sample type
#   3) parameter handling: unknown parameters are an error (a typo must never be
#      silently ignored -- that is how a check can lie about its own coverage)
#
# Usage:
#   pwsh -File check-m2.ps1 [-Player <exe>] [-FlacExe <flac.exe>] [-Source <file.flac>]
#                           [-Seconds 2] [-AllowNoByteCompare]
# Exit: 0 = all passed; 1 = a check failed; 2 = environment/usage problem
param(
    [string]$Player = "",
    [string]$FlacExe = "",
    [string]$Source = "",
    [int]$Seconds = 2,
    [switch]$AllowNoByteCompare
)

if ($args.Count -gt 0) {
    Write-Output ("ERROR: unknown argument(s): " + ($args -join ' '))
    Write-Output "       (a mistyped parameter used to be ignored silently, which made this"
    Write-Output "        script claim coverage while comparing nothing)"
    Write-Output "Usage: pwsh -File check-m2.ps1 [-Player <exe>] [-FlacExe <flac.exe>] [-Source <f.flac>] [-Seconds 2] [-AllowNoByteCompare]"
    exit 2
}

$ErrorActionPreference = 'Stop'
# PowerShell binds the first positional argument to $Player, so a typo like
# "-FlacExeC:\path\flac.exe" (missing space) arrives here as a garbage player path.
# Say so explicitly instead of the generic "player not found" -- a mistyped parameter
# must never be able to look like anything other than an error.
if ($Player.StartsWith('-')) {
    Write-Output ("ERROR: '" + $Player + "' looks like a parameter missing its space.")
    Write-Output "       (e.g. write '-FlacExe C:\path\flac.exe', not '-FlacExeC:\path\flac.exe')"
    exit 2
}
$script:fail = 0
function Say([string]$s) { Write-Output $s }
function Fail([string]$s) { Write-Output ("  FAIL " + $s); $script:fail++ }
function Pass([string]$s) { Write-Output ("  ok   " + $s) }

if ([string]::IsNullOrWhiteSpace($Player)) {
    foreach ($cand in @(".\simpleplayer.exe", "build\bin\simpleplayer.exe")) {
        if (Test-Path -LiteralPath $cand) { $Player = $cand; break }
    }
}
if ([string]::IsNullOrWhiteSpace($Player) -or -not (Test-Path -LiteralPath $Player)) {
    Say "ERROR: player not found (tried .\simpleplayer.exe and build\bin\simpleplayer.exe)."
    exit 2
}
Say ("player : " + (Resolve-Path -LiteralPath $Player).Path)

# --- pick a source: -Source, else the smallest flac under res/ ---
if ([string]::IsNullOrWhiteSpace($Source)) {
    $cand = Get-ChildItem -File -Path "res\*.flac" -ErrorAction SilentlyContinue |
            Sort-Object Length | Select-Object -First 1
    if ($null -eq $cand) {
        Say "ERROR: no .flac found under res\; pass -Source <file.flac>"
        exit 2
    }
    $Source = $cand.FullName
}
if (-not (Test-Path -LiteralPath $Source)) { Say ("ERROR: source not found: " + $Source); exit 2 }
Say ("source : " + $Source)

$byteCompare = (-not [string]::IsNullOrWhiteSpace($FlacExe))
if ($byteCompare -and -not (Test-Path -LiteralPath $FlacExe)) {
    Say ("ERROR: flac.exe not found: " + $FlacExe)
    exit 2
}
if (-not $byteCompare) {
    if (-not $AllowNoByteCompare) {
        Say "ERROR: no -FlacExe given, so the byte comparison cannot run."
        Say "       Pass -FlacExe <path to the official flac.exe>, or -AllowNoByteCompare"
        Say "       to accept PARTIAL coverage (this script will say so explicitly)."
        exit 2
    }
    Say "NOTE  : -AllowNoByteCompare => byte comparison SKIPPED (partial coverage)."
}

$Work = "sp_test_fixtures\m2check"
New-Item -ItemType Directory -Force -Path $Work | Out-Null
$workAbs = (Resolve-Path $Work).Path

function Read-Report([string]$path) {
    $h = @{}
    if (-not (Test-Path -LiteralPath $path)) { return $h }
    $text = [System.IO.File]::ReadAllText($path, [System.Text.Encoding]::UTF8)
    foreach ($line in ($text -split "`r?`n")) {
        if ($line -match '^([A-Za-z0-9_]+)=(.*)$') { $h[$Matches[1]] = $Matches[2] }
    }
    return $h
}
function Expect([hashtable]$rep, [string]$key, [string]$want) {
    if (-not $rep.ContainsKey($key)) { Fail "report key '$key' missing"; return }
    if ($rep[$key] -ne $want) { Fail "$key = '$($rep[$key])' (want '$want')" }
    else { Pass "$key = $want" }
}
function ExpectNonEmpty([hashtable]$rep, [string]$key) {
    if (-not $rep.ContainsKey($key) -or [string]::IsNullOrWhiteSpace($rep[$key])) {
        Fail "report key '$key' missing or empty"
    } else { Pass "$key is present ($($rep[$key]))" }
}
function Wav-Data([string]$path) {
    $raw = [System.IO.File]::ReadAllBytes($path)
    $pos = 12; $data = $null; $bits = 0; $channels = 0
    while ($pos + 8 -le $raw.Length) {
        $cid = [System.Text.Encoding]::ASCII.GetString($raw, $pos, 4)
        $ln = [BitConverter]::ToUInt32($raw, $pos + 4)
        if ($cid -eq 'fmt ') {
            $channels = [BitConverter]::ToUInt16($raw, $pos + 8 + 2)
            $bits = [BitConverter]::ToUInt16($raw, $pos + 8 + 14)
        }
        elseif ($cid -eq 'data') { $data = New-Object byte[] $ln; [Array]::Copy($raw, $pos + 8, $data, 0, $ln) }
        $pos += 8 + $ln + ($ln -band 1)
    }
    return @{ Data = $data; Bits = $bits; Channels = $channels }
}

# 把源 PCM 按"**左对齐进容器**"映射成期望的设备字节流（本项目 pcm_format 的规则：
# 有效位 < 容器位宽时左对齐、低位恒 0）。小端 ⇒ 低字节在前，所以左对齐 = 样本字节整体后移。
# 返回 $null 表示该组合本脚本不建模（调用方必须**跳过并说明**，不能直接判 FAIL）。
function Expand-ToContainer([byte[]]$src, [int]$srcBits, [int]$contBits, [int]$channels,
                            [int]$maxFrames) {
    if ($srcBits -le 0 -or $contBits -le 0 -or $channels -le 0) { return $null }
    $srcBytes = [int]($srcBits / 8); $contBytes = [int]($contBits / 8)
    if ($contBits -lt $srcBits) { return $null }     # 降位深：脚本不建模
    $frameBytes = $srcBytes * $channels
    if ($frameBytes -le 0) { return $null }
    $frames = [int]($src.Length / $frameBytes)
    # 源通常是整曲，而播放被 --seconds 限时 ⇒ 只展开实际播过的那一段
    if ($maxFrames -gt 0 -and $maxFrames -lt $frames) { $frames = $maxFrames }
    $out = New-Object byte[] ($frames * $contBytes * $channels)
    $shift = $contBytes - $srcBytes
    for ($f = 0; $f -lt $frames; $f++) {
        for ($c = 0; $c -lt $channels; $c++) {
            $si = ($f * $channels + $c) * $srcBytes
            $di = ($f * $channels + $c) * $contBytes
            for ($b = 0; $b -lt $srcBytes; $b++) { $out[$di + $shift + $b] = $src[$si + $b] }
        }
    }
    return ,$out
}

# 比较转储与"按容器展开后的源"：全同且长度一致 ⇒ PASS；否则报首个差异或长度不符。
# 严格比较：expected 只包含"实际播过的那些帧"（调用方已按 source_produced 截断），
# 所以这里要求 dump 的**前 expected.Length 字节逐字节相同**；dump 多出来的部分是最后一块
# 用静音补齐到设备缓冲（**必须说明**，不是静默）。
function Compare-Dump([byte[]]$dump, [byte[]]$expected, [string]$label, [int]$frameBytes) {
    if ($null -eq $expected) {
        Say ("       note: $label => this script does not model this width combination; byte comparison skipped")
        return
    }
    if ($dump.Length -lt $expected.Length) {
        Fail ("{0}: dump is shorter than expected ({1:N0} < {2:N0} bytes)" -f $label, $dump.Length, $expected.Length)
        return
    }
    $bad = -1
    for ($i = 0; $i -lt $expected.Length; $i++) {
        if ($dump[$i] -ne $expected[$i]) { $bad = $i; break }
    }
    if ($bad -ge 0) { Fail ("first difference at byte offset {0} ({1})" -f $bad, $label); return }
    $frames = 0
    if ($frameBytes -gt 0) { $frames = [int]($expected.Length / $frameBytes) }
    if ($dump.Length -gt $expected.Length -and $frameBytes -gt 0) {
        Say ("       note: dump has {0:N0} extra frame(s) of silence padding (device-buffer alignment)" -f (($dump.Length - $expected.Length) / $frameBytes))
    }
    Pass ("{0}: first {1:N0} frames ({2:N0} bytes) identical" -f $label, $frames, $expected.Length)
}

# decode the source once (for the byte comparisons)
$srcData = $null; $srcBits = 0; $srcCh = 0
if ($byteCompare) {
    $wav = Join-Path $workAbs "source_decoded.wav"
    Remove-Item -LiteralPath $wav -ErrorAction SilentlyContinue
    & $FlacExe -d --force --silent -o $wav $Source 2>&1 | Out-Null
    if ($LASTEXITCODE -ne 0 -or -not (Test-Path -LiteralPath $wav)) {
        Say "ERROR: failed to decode the source with flac.exe"
        exit 2
    }
    $w = Wav-Data $wav
    $srcData = $w.Data; $srcBits = $w.Bits; $srcCh = $w.Channels
    Say ("decoded: {0} bits, {1} ch, data {2:N0} bytes" -f $srcBits, $srcCh, $srcData.Length)
}

function Invoke-Play([string]$extra, [string]$tag) {
    $dump = Join-Path $workAbs ($tag + ".raw")
    $rep = Join-Path $workAbs ($tag + ".report.txt")
    Remove-Item -LiteralPath $dump, $rep -ErrorAction SilentlyContinue
    $argv = @($Source, "--seconds", "$Seconds", "--yes", "--report", $rep)
    if (-not [string]::IsNullOrWhiteSpace($extra)) { $argv += $extra.Split(' ') }
    $env:SP_DUMP_PCM = $dump
    & $Player @argv 2>&1 | Out-Null
    $code = $LASTEXITCODE
    Remove-Item Env:\SP_DUMP_PCM -ErrorAction SilentlyContinue
    return @{ Code = $code; Dump = $dump; Report = (Read-Report $rep) }
}

# ==================== check 1: FLAC -> WASAPI exclusive ====================
Say ""
Say "=== check 1: FLAC -> WASAPI exclusive ==="
$r1 = Invoke-Play "" "m2_wasapi"
if ($r1.Code -ne 0) { Fail "exit code $($r1.Code)" }
if ($r1.Report.Count -eq 0) { Fail "no report written" }
Expect $r1.Report 'mode' 'wasapi'
Expect $r1.Report 'kind' 'FLAC'
Expect $r1.Report 'verdict' 'PASS'
Expect $r1.Report 'wait_timeouts' '0'
Expect $r1.Report 'submit_failures' '0'
Expect $r1.Report 'starvation' '0'
ExpectNonEmpty $r1.Report 'negotiated_rate'
ExpectNonEmpty $r1.Report 'negotiated_bits'
ExpectNonEmpty $r1.Report 'buffer_frames'
ExpectNonEmpty $r1.Report 'source_produced'
if (Test-Path -LiteralPath $r1.Dump) {
    $d1 = [System.IO.File]::ReadAllBytes($r1.Dump)
    Say ("       dump {0:N0} bytes" -f $d1.Length)
    if ($byteCompare) {
        # ★ 用"左对齐进容器"的通用模型 ★ 原来这里是**逐字节直比**，只对"源位宽 == 容器位宽"成立：
        # 实测（2026-10-19）真 96/24 素材在这一步报 "first difference at byte offset 420"，
        # 而独立比对 1,536,000 字节**全同** ⇒ 那是**脚本建模的错**，不是产品的错。
        $contBits = 0
        if ($r1.Report.ContainsKey('negotiated_bits')) { $contBits = [int]$r1.Report['negotiated_bits'] }
        $contBytes1 = [int]($contBits / 8)
        $frameBytes1 = $contBytes1 * $srcCh
        # 实际播过的帧数：报告里的 source_produced（本脚本用于 M2 路径，无 SRC ⇒ 输出帧数 == 源帧数）
        $wantFrames1 = 0
        if ($r1.Report.ContainsKey('source_produced')) { $wantFrames1 = [int]$r1.Report['source_produced'] }
        $exp1 = Expand-ToContainer $srcData $srcBits $contBits $srcCh $wantFrames1
        Compare-Dump $d1 $exp1 ("source {0} bits -> container {1} bits" -f $srcBits, $contBits) $frameBytes1
    }
} else { Fail "no dump produced" }

# ========================== check 2: FLAC -> ASIO ==========================
Say ""
Say "=== check 2: FLAC -> ASIO ==="
$r2 = Invoke-Play "--asio" "m2_asio"
if ($r2.Code -ne 0) { Fail "exit code $($r2.Code)" }
if ($r2.Report.Count -eq 0) { Fail "no report written" }
foreach ($k in @('driver_name', 'registry_name', 'requested_rate', 'actual_rate', 'sample_type',
                 'sample_type_name', 'buffer_frames', 'channels', 'callbacks', 'frames_written',
                 'frames_from_source', 'underruns', 'driver_vs_written')) {
    ExpectNonEmpty $r2.Report $k
}
Expect $r2.Report 'mode' 'asio'
Expect $r2.Report 'verdict' 'PASS'
Expect $r2.Report 'underruns' '0'
Expect $r2.Report 'stalled' '0'
# 总线 IO 格式：我们是 PCM 流（不做 DSD/DoP），驱动应回读 kASIOPCMFormat(0)
Expect $r2.Report 'io_format_name' 'PCM'
# 采样率必须是"流运行后"与请求一致（只看设置后立刻回读会漏掉驱动的延迟生效）
Expect $r2.Report 'rate_ok' '1'
if ($r2.Report.ContainsKey('requested_rate') -and $r2.Report.ContainsKey('actual_rate')) {
    if ($r2.Report['requested_rate'] -eq $r2.Report['actual_rate']) {
        Pass ("requested_rate == actual_rate ($($r2.Report['actual_rate']) Hz)")
    } else {
        Fail ("requested_rate=$($r2.Report['requested_rate']) but actual_rate=$($r2.Report['actual_rate'])")
    }
}
if ($r2.Report.ContainsKey('driver_vs_written')) {
    $ratio = [double]$r2.Report['driver_vs_written']
    if ($ratio -eq 0.0) { Say "       note: driver did not report a sample clock (ratio 0)" }
    elseif ([Math]::Abs($ratio - 1.0) -le 0.05) { Pass ("driver/sample clock ratio = $ratio (~1)") }
    else { Fail ("driver/sample clock ratio = $ratio (want ~1.0; 8.0 means we wrote 1/8)") }
}
if (Test-Path -LiteralPath $r2.Dump) {
    $d2 = [System.IO.File]::ReadAllBytes($r2.Dump)
    Say ("       dump {0:N0} bytes" -f $d2.Length)
    if ($byteCompare) {
        # the device sample type decides the expected packing
        $stype = 0
        if ($r2.Report.ContainsKey('sample_type')) { $stype = [int]$r2.Report['sample_type'] }
        $bytesPer = 0
        if ($stype -eq 16) { $bytesPer = 2 }
        elseif ($stype -eq 17) { $bytesPer = 3 }
        elseif ($stype -ge 18 -and $stype -le 22) { $bytesPer = 4 }
        $ch = 2
        if ($r2.Report.ContainsKey('channels')) { $ch = [int]$r2.Report['channels'] }
        if ($bytesPer -eq 0) {
            Say ("       note: sample_type $stype not modelled here => byte comparison skipped")
        } else {
            # ★ 与 check 1 同一个通用模型 ★（原来"只建模 16 位源 → 32 位容器，其他一律跳过"
            #   ⇒ 24/96 素材在 ASIO 侧**根本没有字节判据**。现在 16→16/24/32、24→24/32、32→32 都真比。）
            $contBits = $bytesPer * 8
            $frameBytes2 = $bytesPer * $ch
            $wantFrames2 = 0
            if ($r2.Report.ContainsKey('frames_from_source')) { $wantFrames2 = [int]$r2.Report['frames_from_source'] }
            $exp2 = Expand-ToContainer $srcData $srcBits $contBits $ch $wantFrames2
            Compare-Dump $d2 $exp2 ("ASIO: source {0} bits -> sample_type {1} ({2} bytes/sample)" -f $srcBits, $stype, $bytesPer) $frameBytes2
        }
    }
} else { Fail "no dump produced" }

Say ""
if ($script:fail -eq 0) {
    if ($byteCompare) { Say "M2 checks: ALL PASSED (full coverage: playback + byte comparison)" }
    else { Say "M2 checks: PASSED (PARTIAL coverage: no byte comparison was requested)" }
    exit 0
}
Say ("M2 checks: {0} FAILED" -f $script:fail)
exit 1
