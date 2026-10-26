#requires -Version 7
# M1 check (needs a real audio device; it actually plays and makes sound).
#
# WHY THIS SCRIPT IS ASCII-ONLY, AND WHY IT READS A REPORT FILE
# ------------------------------------------------------------
# The first version matched the player's *Chinese* output, e.g. 'wait timeouts : 0'.
# Measured 2026-10-18: when the parent PowerShell decodes the child's UTF-8 stdout
# with a legacy code page (GBK/936 on a zh-CN system), every Chinese character turns
# into mojibake. Result: ALL Chinese assertions failed while the pure-binary ones
# (byte comparison, exit code) still passed -- i.e. the judgement silently measured
# the console encoding instead of the audio path.
#   => A judgement must never depend on console encoding. So:
#      * the player writes an ASCII key=value report (--report <path>);
#      * this script asserts only on that report + exit codes + raw bytes;
#      * this script's own messages are ASCII-only, and report/byte reads use
#        explicit UTF-8 / raw bytes.
#
# Checks:
#   1) bit-exact: 16-bit source -> exclusive 16-bit, dump == source data byte for byte
#      (plus: tail padding must be all zero, and the report must self-describe)
#   2) refused format must fail: --strict-format + 24-bit source -> exit code 1,
#      with verdict=FAIL and a non-empty reason in the report
#
# Usage: pwsh -File check-m1.ps1 [-Player <exe>] [-Seconds 2] [-BufferMs 40]
# Exit:  0 = all passed; 1 = a check failed; 2 = environment/usage problem
param(
    [string]$Player = "",
    [int]$Seconds = 2,
    [int]$BufferMs = 40,
    [string]$Work = "sp_test_fixtures\m1check"
)

if ($args.Count -gt 0) {
    Write-Output ("ERROR: unknown argument(s): " + ($args -join ' '))
    Write-Output "Usage: pwsh -File check-m1.ps1 [-Player <exe>] [-Seconds 2] [-BufferMs 40]"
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

# --- locate the player: packaged layout first, then the build tree ---
if ([string]::IsNullOrWhiteSpace($Player)) {
    foreach ($cand in @(".\simpleplayer.exe", "build\bin\simpleplayer.exe")) {
        if (Test-Path -LiteralPath $cand) { $Player = $cand; break }
    }
}
if ([string]::IsNullOrWhiteSpace($Player) -or -not (Test-Path -LiteralPath $Player)) {
    Say ("ERROR: player not found (tried .\simpleplayer.exe and build\bin\simpleplayer.exe).")
    Say "       Build it first: cmake --build build"
    exit 2
}
Say ("player : " + (Resolve-Path -LiteralPath $Player).Path)
Say ("seconds: $Seconds   buffer-ms: $BufferMs")

New-Item -ItemType Directory -Force -Path $Work | Out-Null
$workAbs = (Resolve-Path $Work).Path

# --- read the ASCII report (explicit UTF-8; keys are ASCII, values may be any text) ---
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
    if (-not $rep.ContainsKey($key)) { Fail ("report key '$key' missing"); return }
    if ($rep[$key] -ne $want) { Fail ("$key = '$($rep[$key])' (want '$want')") }
    else { Pass ("$key = $want") }
}

function ExpectNonEmpty([hashtable]$rep, [string]$key) {
    if (-not $rep.ContainsKey($key) -or [string]::IsNullOrWhiteSpace($rep[$key])) {
        Fail ("report key '$key' missing or empty")
    } else { Pass ("$key is present") }
}

# --- 16/24-bit test WAV writer (no external tool needed) ---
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

function Wav-Data([string]$path) {
    $raw = [System.IO.File]::ReadAllBytes($path)
    $pos = 12; $data = $null
    while ($pos + 8 -le $raw.Length) {
        $cid = [System.Text.Encoding]::ASCII.GetString($raw, $pos, 4)
        $ln = [BitConverter]::ToUInt32($raw, $pos + 4)
        if ($cid -eq 'data') { $data = New-Object byte[] $ln; [Array]::Copy($raw, $pos + 8, $data, 0, $ln) }
        $pos += 8 + $ln + ($ln -band 1)
    }
    return $data
}

# ============================ check 1: bit-exact ============================
Say ""
Say "=== check 1: bit-exact (16-bit source -> exclusive 16-bit) ==="
$wav16 = Join-Path $workAbs 'm1_16.wav'
$src16 = New-TestWav -path $wav16 -bits 16 -seconds $Seconds
$dump16 = Join-Path $workAbs 'm1_16.raw'
$rep16 = Join-Path $workAbs 'm1_16.report.txt'
Remove-Item -LiteralPath $dump16, $rep16 -ErrorAction SilentlyContinue
$env:SP_DUMP_PCM = $dump16
& $Player $wav16 --seconds $Seconds --yes --buffer-ms $BufferMs --report $rep16 2>&1 | Out-Null
$code = $LASTEXITCODE
Remove-Item Env:\SP_DUMP_PCM -ErrorAction SilentlyContinue

$rep = Read-Report $rep16
if ($code -ne 0) { Fail "playback exit code $code" }
if ($rep.Count -eq 0) { Fail "no report written (--report)" }

Expect $rep 'mode' 'wasapi'
Expect $rep 'kind' 'WAV'
Expect $rep 'verdict' 'PASS'
Expect $rep 'exit_code' '0'
Expect $rep 'bypass' '1'
Expect $rep 'wait_timeouts' '0'
Expect $rep 'submit_failures' '0'
Expect $rep 'starvation' '0'
ExpectNonEmpty $rep 'negotiated_rate'
ExpectNonEmpty $rep 'buffer_frames'
ExpectNonEmpty $rep 'dump_path'
ExpectNonEmpty $rep 'dump_bytes'
Expect $rep 'allowance' '0'   # no concession should be needed for 16-bit -> 16-bit
ExpectNonEmpty $rep 'negotiated_channels'

if (-not (Test-Path -LiteralPath $dump16)) {
    Fail "no dump produced"
} else {
    $dump = [System.IO.File]::ReadAllBytes($dump16)
    Say ("       source data {0:N0} bytes; dump {1:N0} bytes" -f $src16.Length, $dump.Length)
    if ($rep.ContainsKey('dump_bytes') -and $rep['dump_bytes'] -ne "$($dump.Length)") {
        Fail ("report dump_bytes=$($rep['dump_bytes']) but file is $($dump.Length)")
    }
    if ($dump.Length -lt $src16.Length) {
        Fail "dump shorter than source (frames were dropped)"
    } else {
        $same = $true
        for ($i = 0; $i -lt $src16.Length; $i++) {
            if ($dump[$i] -ne $src16[$i]) { Fail "first difference at offset $i"; $same = $false; break }
        }
        if ($same) { Pass ("dump == source data, byte for byte ({0:N0} bytes)" -f $src16.Length) }
        if ($dump.Length -gt $src16.Length) {
            $tailZero = $true
            for ($i = $src16.Length; $i -lt $dump.Length; $i++) { if ($dump[$i] -ne 0) { $tailZero = $false; break } }
            Say ("       tail beyond source: {0:N0} bytes, all zero = {1}" -f ($dump.Length - $src16.Length), $tailZero)
            if (-not $tailZero) { Fail "tail padding is not zero" }
        }
    }
}

# ==================== check 2: refused format must fail ====================
Say ""
Say "=== check 2: --strict-format + 24-bit source => must fail with exit 1 ==="
$wav24 = Join-Path $workAbs 'm1_24.wav'
[void](New-TestWav -path $wav24 -bits 24 -seconds 0.5)
$rep24 = Join-Path $workAbs 'm1_24.report.txt'
Remove-Item -LiteralPath $rep24 -ErrorAction SilentlyContinue
& $Player $wav24 --strict-format --yes --report $rep24 2>&1 | Out-Null
$code2 = $LASTEXITCODE
$rep2 = Read-Report $rep24
if ($code2 -eq 1) { Pass "exit code 1" } else { Fail "exit code $code2 (want 1)" }
if ($rep2.Count -eq 0) {
    Fail "no report written on the failure path"
} else {
    Expect $rep2 'verdict' 'FAIL'
    Expect $rep2 'exit_code' '1'
    Expect $rep2 'requested_bits' '24'
    ExpectNonEmpty $rep2 'error'
}

Say ""
if ($script:fail -eq 0) { Say "M1 checks: ALL PASSED"; exit 0 }
Say ("M1 checks: {0} FAILED" -f $script:fail)
exit 1
