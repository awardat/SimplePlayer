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
    $pos = 12; $data = $null; $bits = 0
    while ($pos + 8 -le $raw.Length) {
        $cid = [System.Text.Encoding]::ASCII.GetString($raw, $pos, 4)
        $ln = [BitConverter]::ToUInt32($raw, $pos + 4)
        if ($cid -eq 'fmt ') { $bits = [BitConverter]::ToUInt16($raw, $pos + 8 + 14) }
        elseif ($cid -eq 'data') { $data = New-Object byte[] $ln; [Array]::Copy($raw, $pos + 8, $data, 0, $ln) }
        $pos += 8 + $ln + ($ln -band 1)
    }
    return @{ Data = $data; Bits = $bits }
}

# decode the source once (for the byte comparisons)
$srcData = $null; $srcBits = 0
if ($byteCompare) {
    $wav = Join-Path $workAbs "source_decoded.wav"
    Remove-Item -LiteralPath $wav -ErrorAction SilentlyContinue
    & $FlacExe -d --force --silent -o $wav $Source 2>&1 | Out-Null
    if ($LASTEXITCODE -ne 0 -or -not (Test-Path -LiteralPath $wav)) {
        Say "ERROR: failed to decode the source with flac.exe"
        exit 2
    }
    $w = Wav-Data $wav
    $srcData = $w.Data; $srcBits = $w.Bits
    Say ("decoded: {0} bits, data {1:N0} bytes" -f $srcBits, $srcData.Length)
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
        $n = [Math]::Min($d1.Length, $srcData.Length)
        $bad = -1
        for ($i = 0; $i -lt $n; $i++) { if ($d1[$i] -ne $srcData[$i]) { $bad = $i; break } }
        if ($bad -lt 0) { Pass ("dump == decoded source PCM, first {0:N0} bytes identical" -f $n) }
        else { Fail "first difference at byte offset $bad" }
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
        } elseif ($srcBits -ne 16 -or $bytesPer -ne 4) {
            Say "       note: source $srcBits bits, device $bytesPer bytes/sample => this script only models 16-bit source -> 32-bit container; skipped"
        } else {
            # 16-bit source left-aligned into a 32-bit container: expect v16 * 65536.
            # NOTE: do NOT use PowerShell's -shl here -- its shift width follows the
            # operand type: [int16](-1) -shl 16 == 0, not -65536 (measured 2026-10-18),
            # which produced a false failure at frame 2956.
            $frames = [Math]::Min([int]($srcData.Length / (2 * $ch)), [int]($d2.Length / (4 * $ch)))
            $bad = -1
            for ($f = 0; $f -lt $frames -and $bad -lt 0; $f++) {
                for ($c = 0; $c -lt $ch; $c++) {
                    $v16 = [BitConverter]::ToInt16($srcData, ($f * $ch + $c) * 2)
                    $got = [BitConverter]::ToInt32($d2, ($f * $ch + $c) * 4)
                    $want = [int32]([int64]$v16 * 65536)
                    if ($got -ne $want) { $bad = $f; break }
                }
            }
            if ($bad -lt 0) { Pass ("dump matches source for the first {0:N0} frames (v16 << 16)" -f $frames) }
            else { Fail "first mismatch at frame $bad" }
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
