#requires -Version 7
# make-tones.ps1 -- generate the manual single-frequency observation set
#
# Purpose: build WAV files for PLAYING and OBSERVING ON AN OSCILLOSCOPE
# (time-domain observation and A/B comparison), not for FFT judgements.
# The numerical judgements live in check-resample.ps1 / check-m1 / check-m2.
#
# Design choices (rationale in Chinese: docs/计划.md section 2.8):
#   * EVERY tone is EXACTLY periodic in the digital domain:
#       t_low  : f0 = rate/32      -> 32 samples per cycle
#       t_edge : f0 = rate*29/64   -> 64 samples per cycle (= 0.4531*rate;
#                                     that is the 0.4535*fs point commercial ASRCs
#                                     use, ~19.98 kHz at 44.1k)
#     On a scope the trace is then rock-stable, so any THICKENING of the trace means
#     period-to-period variation (dropped samples, jitter, SRC boundary trouble) --
#     something an FFT-based check cannot show.
#   * frame count is a whole number of 64-sample periods -> the file ends exactly on
#     a cycle boundary, and all files of one set have the same length.
#   * default length is 5 minutes: enough time to work the scope by hand.
#   * amplitude -6 dBFS (0.5) by default: headroom, avoids intersample overshoot in
#     the DAC. Do NOT use 0 dBFS for this kind of observation.
#   * stereo, both channels identical (plays on any device).
#   * plain PCM header for 16/24/32. (WAVE_FORMAT_EXTENSIBLE is only needed for
#     24-in-32, which this script does not produce -- use sp-resample for that.)
#
# Implementation notes (measured constraints):
#   * writes STRAIGHT TO THE FILE in chunks -- a 5-minute 44.1k/16 stereo file is
#     ~53 MB, and 96k/24 would be ~173 MB: buffering that in memory is not OK.
#   * builds ONE PERIOD and repeats it (byte-level block copies) -- calling a
#     PowerShell script block per frame would mean 13 million calls for 5 minutes,
#     which is unusably slow.
#
# ASCII-only messages on purpose (console code pages must not break a dev tool).
#
# Usage:
#   pwsh -File tools/dev/make-tones.ps1                          # 44100/16, 5 min
#   pwsh -File tools/dev/make-tones.ps1 -Rate 48000
#   pwsh -File tools/dev/make-tones.ps1 -Rate 96000 -Bits 24
#   pwsh -File tools/dev/make-tones.ps1 -Seconds 60              # shorter
#
# Output (into <Dir>\<rate>-<bits>\):
#   t_low.wav       sine rate/32, amp 0.5     -- baseline: purity, steps, glitches
#   t_edge.wav      sine rate*29/64, amp 0.5  -- passband edge: amplitude vs source
#   t_silence.wav   all zeros                 -- DC offset and idle noise
#   t_dc.wav        constant +0.5             -- DC gain (must be a flat line)
#   t_step.wav      single 0 -> +0.5 step     -- ringing/overshoot (linear-phase FIR)
#   t_impulse.wav   single full-scale impulse -- impulse response on the scope

param(
    [int]$Rate = 44100,
    [int]$Bits = 16,
    [double]$Amp = 0.5,
    [double]$Seconds = 300.0,
    [string]$Dir = "res\waves",
    [switch]$NoImpulse
)

$ErrorActionPreference = "Stop"

if ($Bits -ne 16 -and $Bits -ne 24 -and $Bits -ne 32) {
    Write-Output "ERROR: -Bits only supports 16 / 24 / 32 (got $Bits)"
    exit 2
}
if ($Rate -lt 8000 -or $Rate -gt 768000) {
    Write-Output "ERROR: -Rate out of range (8000..768000)"
    exit 2
}
if ($Amp -le 0.0 -or $Amp -gt 1.0) {
    Write-Output "ERROR: -Amp must be in (0, 1]"
    exit 2
}
if ($Seconds -le 0.0) {
    Write-Output "ERROR: -Seconds must be positive"
    exit 2
}

$outDir = Join-Path $Dir ("{0}-{1}" -f $Rate, $Bits)
New-Item -ItemType Directory -Path $outDir -Force | Out-Null
$outAbs = (Resolve-Path $outDir).Path

$bytesPer = [int]($Bits / 8)
$half = [double][math]::Pow(2, $Bits - 1)
$bytesPerFrame = 2 * $bytesPer

# whole number of 64-sample periods -> all files share one length, ending on a cycle
$frames = [int]([math]::Round($Rate * $Seconds / 64.0) * 64)
$fLow = $Rate / 32.0
$fEdge = $Rate * 29.0 / 64.0
$fileBytes = $frames * $bytesPerFrame

# quantize exactly like the project does: llround(clamp(x) * 2^(bits-1))
function To-Int([double]$x) {
    if ($x -lt -1.0) { $x = -1.0 }
    if ($x -gt 1.0) { $x = 1.0 }
    return [int64][math]::Round($x * $half)
}

# one sample -> little-endian container bytes (int64 arithmetic shift + mask:
# casting a negative value to uint64 throws in PowerShell -- measured)
function Put-Sample([byte[]]$dst, [int]$at, [int64]$v) {
    for ($b = 0; $b -lt $bytesPer; $b++) {
        $dst[$at + $b] = [byte](($v -shr (8 * $b)) -band 0xFF)
    }
}

function Write-Header([System.IO.BinaryWriter]$bw, [int]$dataLen) {
    $bw.Write([char[]]"RIFF"); $bw.Write([uint32](36 + $dataLen)); $bw.Write([char[]]"WAVE")
    $bw.Write([char[]]"fmt "); $bw.Write([uint32]16); $bw.Write([uint16]1); $bw.Write([uint16]2)
    $bw.Write([uint32]$Rate); $bw.Write([uint32]($Rate * $bytesPerFrame))
    $bw.Write([uint16]$bytesPerFrame); $bw.Write([uint16]$Bits)
    $bw.Write([char[]]"data"); $bw.Write([uint32]$dataLen)
}

$chunkFrames = 65536
$chunk = New-Object byte[] ($chunkFrames * $bytesPerFrame)

# ---- periodic waveform: build ONE period, then repeat it block by block ----
function Write-Periodic([string]$path, [int]$periodFrames, [double[]]$periodValues) {
    $periodBytes = New-Object byte[] ($periodFrames * $bytesPerFrame)
    for ($i = 0; $i -lt $periodFrames; $i++) {
        $iv = To-Int $periodValues[$i]
        for ($c = 0; $c -lt 2; $c++) { Put-Sample $periodBytes (($i * 2 + $c) * $bytesPer) $iv }
    }
    $fs = [System.IO.File]::Create($path)
    $bw = New-Object System.IO.BinaryWriter($fs)
    Write-Header $bw ($frames * $bytesPerFrame)
    $done = 0
    while ($done -lt $frames) {
        $n = [math]::Min($chunkFrames, $frames - $done)
        $k = 0
        for ($j = 0; $j -lt $n; $j++) {
            $src = (($done + $j) % $periodFrames) * $bytesPerFrame
            [Array]::Copy($periodBytes, $src, $chunk, $k, $bytesPerFrame)
            $k += $bytesPerFrame
        }
        $bw.Write($chunk, 0, $k)
        $done += $n
    }
    $bw.Dispose(); $fs.Dispose()
}

# ---- constant waveform (silence / DC) ----
function Write-Constant([string]$path, [int64]$value) {
    $fs = [System.IO.File]::Create($path)
    $bw = New-Object System.IO.BinaryWriter($fs)
    Write-Header $bw ($frames * $bytesPerFrame)
    $one = New-Object byte[] $bytesPerFrame
    for ($c = 0; $c -lt 2; $c++) { Put-Sample $one ($c * $bytesPer) $value }
    $k = 0
    for ($j = 0; $j -lt $chunkFrames; $j++) {
        [Array]::Copy($one, 0, $chunk, $k, $bytesPerFrame)
        $k += $bytesPerFrame
    }
    $done = 0
    while ($done -lt $frames) {
        $n = [math]::Min($chunkFrames, $frames - $done)
        $bw.Write($chunk, 0, $n * $bytesPerFrame)
        $done += $n
    }
    $bw.Dispose(); $fs.Dispose()
}

# ---- silence with ONE non-zero frame (step / impulse) ----
function Write-Pulse([string]$path, [int]$atFrame, [int64]$value) {
    Write-Constant $path 0
    $fs = [System.IO.File]::Open($path, [System.IO.FileMode]::Open,
                                 [System.IO.FileAccess]::Write, [System.IO.FileShare]::None)
    $fs.Seek((44 + $atFrame * $bytesPerFrame), [System.IO.SeekOrigin]::Begin) | Out-Null
    $one = New-Object byte[] $bytesPerFrame
    for ($c = 0; $c -lt 2; $c++) { Put-Sample $one ($c * $bytesPer) $value }
    $fs.Write($one, 0, $bytesPerFrame)
    $fs.Dispose()
}

# ---- step: silence, then the constant from `atFrame` on (patched in place) ----
function Write-Step([string]$path, [int]$atFrame, [int64]$value) {
    Write-Constant $path 0
    $fs = [System.IO.File]::Open($path, [System.IO.FileMode]::Open,
                                 [System.IO.FileAccess]::Write, [System.IO.FileShare]::None)
    $fs.Seek((44 + $atFrame * $bytesPerFrame), [System.IO.SeekOrigin]::Begin) | Out-Null
    $one = New-Object byte[] $bytesPerFrame
    for ($c = 0; $c -lt 2; $c++) { Put-Sample $one ($c * $bytesPer) $value }
    # write the tail in chunks
    $tailFrames = $frames - $atFrame
    $done = 0
    while ($done -lt $tailFrames) {
        $n = [math]::Min($chunkFrames, $tailFrames - $done)
        $k = 0
        for ($j = 0; $j -lt $n; $j++) {
            [Array]::Copy($one, 0, $chunk, $k, $bytesPerFrame)
            $k += $bytesPerFrame
        }
        $fs.Write($chunk, 0, $k)
        $done += $n
    }
    $fs.Dispose()
}

Write-Output ("rate      : {0} Hz / {1} bit / 2 ch" -f $Rate, $Bits)
Write-Output ("length    : {0:N0} frames = {1:N1} s (whole 64-sample periods)" -f $frames, ($frames / [double]$Rate))
Write-Output ("t_low f0  : {0:N3} Hz  (rate/32      -> 32 samples/cycle, {1:N1} us/cycle)" -f $fLow, (1e6 / $fLow))
Write-Output ("t_edge f0 : {0:N3} Hz  (rate*29/64   -> 64 samples/cycle, {1:N1} us/cycle)" -f $fEdge, (1e6 / $fEdge))
Write-Output ("per file  : {0:N1} MB" -f ($fileBytes / 1MB))
Write-Output ("out dir   : {0}" -f $outAbs)
Write-Output ""

$mid = [int]($frames / 2)

# t_low: 32-sample period
$pv = New-Object double[] 32
for ($i = 0; $i -lt 32; $i++) { $pv[$i] = $Amp * [math]::Sin(2.0 * [math]::PI * $i / 32.0) }
Write-Periodic (Join-Path $outAbs "t_low.wav") 32 $pv
Write-Output ("  t_low.wav       sine {0:N3} Hz, amp {1}   -> purity / steps / glitches" -f $fLow, $Amp)

# t_edge: 64-sample period, 29 cycles per period
$pv2 = New-Object double[] 64
for ($i = 0; $i -lt 64; $i++) { $pv2[$i] = $Amp * [math]::Sin(2.0 * [math]::PI * 29.0 * $i / 64.0) }
Write-Periodic (Join-Path $outAbs "t_edge.wav") 64 $pv2
Write-Output ("  t_edge.wav      sine {0:N3} Hz, amp {1}   -> passband edge amplitude" -f $fEdge, $Amp)

Write-Constant (Join-Path $outAbs "t_silence.wav") 0
Write-Output "  t_silence.wav   all zeros                 -> DC offset / idle noise"

Write-Constant (Join-Path $outAbs "t_dc.wav") (To-Int 0.5)
Write-Output "  t_dc.wav        constant +0.5             -> DC gain (must be a flat line)"

Write-Step (Join-Path $outAbs "t_step.wav") $mid (To-Int 0.5)
Write-Output ("  t_step.wav      single step at frame {0:N0} -> ringing / overshoot" -f $mid)

if (-not $NoImpulse) {
    Write-Pulse (Join-Path $outAbs "t_impulse.wav") $mid (To-Int 1.0)
    Write-Output ("  t_impulse.wav   single impulse at frame {0:N0} -> impulse response" -f $mid)
}

Write-Output ""
Write-Output "Play + observe (one file is 5 minutes: enough time to work the scope):"
Write-Output ("  .\build\bin\simpleplayer.exe `"" + (Join-Path $outAbs "t_low.wav") + "`" --yes")
Write-Output ("  .\build\bin\simpleplayer.exe `"" + (Join-Path $outAbs "t_low.wav") + "`" --src 8x --yes")
Write-Output ""
Write-Output "Upsampled twin (same waveform, different target rate) -- for A/B on the scope:"
Write-Output ("  .\build\bin\sp-resample.exe `"" + (Join-Path $outAbs "t_low.wav") + "`" t_low_8x.wav --rate " + ($Rate * 8))
Write-Output ""
Write-Output "Scope notes:"
Write-Output "  * t_low / t_edge are exactly periodic -> the trace must be rock-stable."
Write-Output "    A thickening trace means period-to-period variation (FFT cannot show that)."
Write-Output "  * t_dc must be a FLAT line; any slope or sag means high-pass leakage."
Write-Output "  * compare the SAME output rate with two SRC settings (e.g. --taps-per-phase"
Write-Output "    160 vs 256): that isolates the SRC from the DAC's reconstruction filter,"
Write-Output "    which itself changes with the sample rate."
Write-Output "  * -6 dBFS class amplitudes; 0 dBFS can hit intersample overshoot."
