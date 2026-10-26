#requires -Version 7
# check-resample.ps1 -- judgements for the offline resampler (sp-resample)
#
# ASCII-only messages on purpose (console code pages must not decide pass/fail).
#
# What it pins:
#   1) same-format pass  -> output must be BYTE-IDENTICAL to the input (true bypass)
#   2) 44.1k -> 48k      -> frame count ~= target_rate * duration (+-2 frames), duration kept
#   3) 24-in-32          -> container 32 / valid 24, and the low 8 bits must be zero
#   4) teeth             -> a deliberately wrong target rate must produce a DIFFERENT file
#   5) FLAC input        -> a 24-bit FLAC fixture converts without error
#
# Usage:
#   pwsh -File check-resample.ps1 [-Exe <path to sp-resample.exe>] [-Work <dir>]

param(
    [string]$Exe = "",
    [string]$Work = "sp_test_fixtures\resample"
)

$ErrorActionPreference = "Stop"
$script:fail = 0
$script:pass = 0

function Say([string]$s) { Write-Output $s }
function Pass([string]$s) { $script:pass++; Say ("  ok   " + $s) }
function Fail([string]$s) { $script:fail++; Say ("  FAIL " + $s) }

# ---- locate the tool: packaged layout first, then the build tree ----
if ([string]::IsNullOrWhiteSpace($Exe)) {
    $cand = @("sp-resample.exe", "..\sp-resample.exe", "build\bin\sp-resample.exe",
              "..\..\build\bin\sp-resample.exe")
    foreach ($c in $cand) { if (Test-Path -LiteralPath $c) { $Exe = (Resolve-Path $c).Path; break } }
}
if ([string]::IsNullOrWhiteSpace($Exe) -or -not (Test-Path -LiteralPath $Exe)) {
    Say "ERROR: sp-resample.exe not found (pass -Exe <path>)"
    exit 2
}
Say ("tool  : " + $Exe)

if (-not (Test-Path -LiteralPath $Work)) { New-Item -ItemType Directory -Path $Work -Force | Out-Null }
$workAbs = (Resolve-Path $Work).Path

# ---- build a 2-second 44.1k/16 stereo WAV as the source (self-contained; no external material) ----
function Write-ToneWav([string]$path, [int]$rate, [double]$seconds, [double]$freq, [int]$bits) {
    $frames = [int]($rate * $seconds)
    $bytesPer = [int]($bits / 8)
    $dataLen = $frames * 2 * $bytesPer
    $ms = New-Object System.IO.MemoryStream
    $bw = New-Object System.IO.BinaryWriter($ms)
    $bw.Write([char[]]"RIFF"); $bw.Write([uint32](36 + $dataLen)); $bw.Write([char[]]"WAVE")
    $bw.Write([char[]]"fmt "); $bw.Write([uint32]16); $bw.Write([uint16]1); $bw.Write([uint16]2)
    $bw.Write([uint32]$rate); $bw.Write([uint32]($rate * 2 * $bytesPer))
    $bw.Write([uint16](2 * $bytesPer)); $bw.Write([uint16]$bits)
    $bw.Write([char[]]"data"); $bw.Write([uint32]$dataLen)
    for ($i = 0; $i -lt $frames; $i++) {
        $v = [math]::Sin(2.0 * [math]::PI * $freq * $i / $rate) * 0.5
        $iv = [int64][math]::Round($v * ([math]::Pow(2, $bits - 1)))
        for ($c = 0; $c -lt 2; $c++) {
            for ($b = 0; $b -lt $bytesPer; $b++) {
                # int64 arithmetic shift + mask gives the correct little-endian byte
                # (casting a negative value to uint64 throws in PowerShell -- measured)
                $bw.Write([byte](($iv -shr (8 * $b)) -band 0xFF))
            }
        }
    }
    $bw.Flush()
    [System.IO.File]::WriteAllBytes($path, $ms.ToArray())
    $bw.Dispose(); $ms.Dispose()
    return $frames
}

function Invoke-Tool([string[]]$toolArgs) {
    $out = & $Exe @toolArgs 2>&1 | Out-String
    return @{ Code = $LASTEXITCODE; Text = $out }
}

function Get-WavInfo([string]$path) {
    $d = [System.IO.File]::ReadAllBytes($path)
    $pos = 12; $ch = 0; $rate = 0; $bits = 0; $valid = 0; $data = 0; $tag = 0
    while ($pos + 8 -le $d.Length) {
        $cid = [System.Text.Encoding]::ASCII.GetString($d, $pos, 4)
        $sz = [BitConverter]::ToUInt32($d, $pos + 4)
        if ($cid -eq 'fmt ') {
            $tag = [BitConverter]::ToUInt16($d, $pos + 8)
            $ch = [BitConverter]::ToUInt16($d, $pos + 10)
            $rate = [BitConverter]::ToUInt32($d, $pos + 12)
            $bits = [BitConverter]::ToUInt16($d, $pos + 22)
            $valid = $bits
            if ($tag -eq 0xFFFE -and $sz -ge 40) { $valid = [BitConverter]::ToUInt16($d, $pos + 26) }
        } elseif ($cid -eq 'data') { $data = $sz; break }
        $pos += 8 + $sz + ($sz -band 1)
    }
    return @{ Tag = $tag; Channels = $ch; Rate = $rate; Bits = $bits; Valid = $valid
              DataBytes = $data; DataOffset = ($pos + 8) }
}

$src = Join-Path $workAbs "src44k16.wav"
$srcFrames = Write-ToneWav $src 44100 2.0 1000.0 16
Say ("source: 44100 Hz / 16 bits / 2 ch / " + $srcFrames + " frames")
Say ""

# ================= 1) same-format pass must be byte-identical =================
Say "=== check 1: same-format pass -> byte-identical (true bypass) ==="
$same = Join-Path $workAbs "same.wav"
Remove-Item -LiteralPath $same -ErrorAction SilentlyContinue
$r = Invoke-Tool @($src, $same)
if ($r.Code -ne 0) { Fail "exit code $($r.Code)" }
else {
    $h1 = (Get-FileHash -LiteralPath $src -Algorithm SHA256).Hash
    $h2 = (Get-FileHash -LiteralPath $same -Algorithm SHA256).Hash
    if ($h1 -eq $h2) { Pass "SHA256 identical ($($h1.Substring(0,16))...)" }
    else { Fail "SHA256 differs: $($h1.Substring(0,16))... vs $($h2.Substring(0,16))..." }
}

# ================= 2) 44.1k -> 48k : frames and duration =================
Say ""
Say "=== check 2: 44100 -> 48000 (ratio 160/147) ==="
$out48 = Join-Path $workAbs "out48k.wav"
Remove-Item -LiteralPath $out48 -ErrorAction SilentlyContinue
$r = Invoke-Tool @($src, $out48, "--rate", "48000")
if ($r.Code -ne 0) { Fail "exit code $($r.Code)" }
else {
    $i = Get-WavInfo $out48
    if ($i.Rate -ne 48000) { Fail "target rate is $($i.Rate), want 48000" }
    else { Pass "target rate 48000" }
    # 输出 = (N + 2) * ratio：多出来的 2 个输入帧来自**排空块**（喂 taps+2 个零，
    # 让线性相位滤波器的尾巴排出来，否则末尾会被截断）。所以容差按这个界给，而不是随手放大。
    $want = $srcFrames * 48000.0 / 44100.0
    $tol = [math]::Ceiling(2 * 48000.0 / 44100.0) + 2
    $got = $i.DataBytes / ($i.Channels * ($i.Bits / 8))
    if ([math]::Abs($got - $want) -le $tol) { Pass ("frames $got (want ~{0:N0}, tolerance +-$tol from the drain block)" -f $want) }
    else { Fail "frames $got, want ~$want (+-$tol)" }
    $secs = $got / $i.Rate
    if ([math]::Abs($secs - 2.0) -le 0.001) { Pass ("duration {0:N4} s (source 2.0000 s)" -f $secs) }
    else { Fail ("duration {0:N4} s, want 2.0000 s" -f $secs) }
}

# ================= 3) 24-in-32 : container/valid + low bits zero =================
Say ""
Say "=== check 3: 44100 -> 384000 with 24-in-32 ==="
$out384 = Join-Path $workAbs "out384k24.wav"
Remove-Item -LiteralPath $out384 -ErrorAction SilentlyContinue
$r = Invoke-Tool @($src, $out384, "--rate", "384000", "--bits", "32", "--valid-bits", "24")
if ($r.Code -ne 0) { Fail "exit code $($r.Code)" }
else {
    $i = Get-WavInfo $out384
    if ($i.Bits -ne 32) { Fail "container is $($i.Bits), want 32" } else { Pass "container 32" }
    if ($i.Valid -ne 24) { Fail "valid bits is $($i.Valid), want 24" } else { Pass "valid bits 24 (extensible header)" }
    $want = $srcFrames * 384000.0 / 44100.0
    $tol = [math]::Ceiling(2 * 384000.0 / 44100.0) + 2
    $got = $i.DataBytes / ($i.Channels * 4)
    if ([math]::Abs($got - $want) -le $tol) { Pass ("frames $got (want ~{0:N0}, tolerance +-$tol from the drain block)" -f $want) }
    else { Fail "frames $got, want ~$want (+-$tol)" }
    # low 8 bits of every 4-byte container sample must be zero
    $d = [System.IO.File]::ReadAllBytes($out384)
    $bad = -1
    $limit = [math]::Min($d.Length, $i.DataOffset + 200000)
    for ($p = $i.DataOffset; $p + 3 -lt $limit; $p += 4) {
        if ($d[$p] -ne 0) { $bad = $p; break }
    }
    if ($bad -lt 0) { Pass "low 8 bits are zero (checked first 50000 samples)" }
    else { Fail "non-zero low byte at offset $bad (24-in-32 must left-align)" }
}

# ================= 4) teeth: a wrong rate must differ =================
Say ""
Say "=== check 4 (teeth): deliberately wrong rate must differ from the source ==="
$wrong = Join-Path $workAbs "wrong96k.wav"
Remove-Item -LiteralPath $wrong -ErrorAction SilentlyContinue
$r = Invoke-Tool @($src, $wrong, "--rate", "96000")
if ($r.Code -ne 0) { Fail "exit code $($r.Code)" }
else {
    $h1 = (Get-FileHash -LiteralPath $src -Algorithm SHA256).Hash
    $h2 = (Get-FileHash -LiteralPath $wrong -Algorithm SHA256).Hash
    if ($h1 -ne $h2) { Pass "output differs from source (the judgement has teeth)" }
    else { Fail "output equals source although the rate changed -- judgement is toothless" }
    $i = Get-WavInfo $wrong
    if ($i.Rate -eq 96000) { Pass "target rate 96000" } else { Fail "target rate is $($i.Rate)" }
}

# ================= 5) FLAC input =================
Say ""
Say "=== check 5: FLAC input (24-bit fixture) ==="
$flac = $null
foreach ($c in @("tests\fixtures\fix_pcm24.flac", "..\tests\fixtures\fix_pcm24.flac",
                 "..\..\tests\fixtures\fix_pcm24.flac")) {
    if (Test-Path -LiteralPath $c) { $flac = (Resolve-Path $c).Path; break }
}
if ($null -eq $flac) { Say "  note: fixture not found -> FLAC input check skipped" }
else {
    $fromFlac = Join-Path $workAbs "from_flac.wav"
    Remove-Item -LiteralPath $fromFlac -ErrorAction SilentlyContinue
    $r = Invoke-Tool @($flac, $fromFlac, "--rate", "48000")
    if ($r.Code -ne 0) { Fail "exit code $($r.Code) on FLAC input" }
    else {
        $i = Get-WavInfo $fromFlac
        if ($i.Bits -eq 24 -and $i.Rate -eq 48000) { Pass "FLAC 24-bit -> WAV 24-bit @ 48000" }
        else { Fail "unexpected output format: $($i.Bits) bits @ $($i.Rate)" }
    }
}

Say ""
if ($script:fail -eq 0) { Say ("resample checks: ALL PASSED (" + $script:pass + " checks)"); exit 0 }
Say ("resample checks: " + $script:fail + " FAILED"); exit 1
