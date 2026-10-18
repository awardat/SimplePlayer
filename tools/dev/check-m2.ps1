# M2 判据（需要真音频设备；逐字节对照还需要一个 flac.exe）
#
# 为什么是独立脚本：三条判据都要**真的把字节送进设备**（还会出声），无头环境跑不了。
#
# 判据：
#   ① FLAC → WASAPI 独占：转储的字节 == 源 FLAC 解码出的 PCM（逐字节，含左对齐规则）
#   ② FLAC → ASIO：同上（采样类型 ASIOSTInt32LSB ⇒ 16 位源左移 16 位）
#   ③ ASIO 自报清单：驱动名 / 读回采样率 / 采样类型 / 缓冲长度 / **欠载 0 次**
#
# 逐字节对照需要一个解码器：给 `-FlacExe <path>`（官方 flac.exe，属"开发期离线工具"）。
# 不给它时脚本只做"播放成功 + 转储非空 + ASIO 自报清单"，并在末尾明说覆盖度。
#
# 用法：
#   pwsh -File tools/dev/check-m2.ps1 [-FlacExe <flac.exe>] [-Source <某个.flac>] [-Seconds 2]
# 退出码：0 = 全部通过；1 = 有判据失败；2 = 环境问题（没有播放器/没有素材）
param(
    [string]$Player = "build\bin\simpleplayer.exe",
    [string]$FlacExe = "",
    [string]$Source = "",
    [int]$Seconds = 2,
    [string]$Work = "sp_test_fixtures\m2check"
)

$ErrorActionPreference = 'Stop'
$fail = 0
function Say([string]$s) { Write-Output $s }

if (-not (Test-Path -LiteralPath $Player)) {
    Say "找不到播放器：$Player（先构建：cmake --build build）"
    exit 2
}
New-Item -ItemType Directory -Force -Path $Work | Out-Null
$workAbs = (Resolve-Path $Work).Path

if ([string]::IsNullOrWhiteSpace($Source)) {
    $cand = Get-ChildItem -File -Path "res\*.flac" -ErrorAction SilentlyContinue |
            Sort-Object Length | Select-Object -First 1
    if ($null -eq $cand) {
        Say "res/ 里没有 .flac 素材，也没有用 -Source 指定"
        exit 2
    }
    $Source = $cand.FullName
}
Say "源素材：$Source"

function Run-Play([string]$extra, [string]$dumpName) {
    $dump = Join-Path $workAbs $dumpName
    Remove-Item -LiteralPath $dump -ErrorAction SilentlyContinue
    $env:SP_DUMP_PCM = $dump
    $out = & $Player $Source --seconds $Seconds --yes $extra 2>&1 | Out-String
    $code = $LASTEXITCODE
    Remove-Item Env:\SP_DUMP_PCM -ErrorAction SilentlyContinue
    return [pscustomobject]@{ Text = $out; Code = $code; Dump = $dump }
}

# ---------------- 判据 ①：FLAC → WASAPI ----------------
Say ""
Say "=== 判据 ①：FLAC → WASAPI 独占 ==="
$r1 = Run-Play "" "m2_wasapi.raw"
if ($r1.Code -ne 0) { Say ("  ✗ 播放退出码 {0}" -f $r1.Code); Say $r1.Text; $fail++ }
if (-not (Test-Path -LiteralPath $r1.Dump)) { Say "  ✗ 没有生成转储"; $fail++ }
else {
    $len = (Get-Item -LiteralPath $r1.Dump).Length
    Say ("  转储：{0:N0} 字节" -f $len)
    if ($len -le 0) { Say "  ✗ 转储为空"; $fail++ }
}
# ★ 注意：判定必须匹配"提交失败 : N 次"这一行，不能只匹配"提交失败"字样 ——
# 播放器的 PASS 行里写着"无超时、无提交失败"，直接 -match 会把成功判成失败（实测踩过）。
if ($r1.Text -match '提交失败\s*:\s*\d+ 次') {
    Say "  ✗ WASAPI 有提交失败"
    $fail++
} elseif ($r1.Text -match '等待超时\s*:\s*0 次') {
    Say "  ✔ WASAPI 无等待超时、无提交失败"
} else {
    Say "  ✗ WASAPI 等待超时不为 0"; $fail++
}

# ---------------- 判据 ②③：FLAC → ASIO ----------------
Say ""
Say "=== 判据 ②③：FLAC → ASIO ==="
$r2 = Run-Play "--asio" "m2_asio.raw"
if ($r2.Code -ne 0) { Say ("  ✗ 播放退出码 {0}" -f $r2.Code); Say $r2.Text; $fail++ }
foreach ($field in @('ASIO 驱动', '采样率', '采样类型', '缓冲', '欠载', '样本时钟')) {
    if ($r2.Text -match [regex]::Escape($field)) { Say ("  ✔ 自报含「{0}」" -f $field) }
    else { Say ("  ✗ 自报缺少「{0}」" -f $field); $fail++ }
}
if ($r2.Text -match '欠载\s*:\s*0 次') { Say "  ✔ 欠载 0 次" } else { Say "  ✗ 欠载不为 0"; $fail++ }
if ($r2.Text -match '判定\s*:\s*PASS') { Say "  ✔ 判定 PASS" } else { Say "  ✗ 判定不是 PASS"; $fail++ }
if (-not (Test-Path -LiteralPath $r2.Dump)) { Say "  ✗ 没有生成 ASIO 转储"; $fail++ }

# ---------------- 逐字节对照（需要 flac.exe）----------------
Say ""
if ([string]::IsNullOrWhiteSpace($FlacExe) -or -not (Test-Path -LiteralPath $FlacExe)) {
    Say "=== 逐字节对照：**跳过**（未提供 -FlacExe）==="
    Say "  覆盖度说明：本脚本只验证了「能播 / 无欠载 / 自报完整 / 转储非空」。"
    Say "  要验证「送进设备的字节 == 源 PCM」，请加 -FlacExe <官方 flac.exe 的路径>。"
} else {
    Say "=== 逐字节对照（解码源 PCM）==="
    $wav = Join-Path $workAbs "source_decoded.wav"
    Remove-Item -LiteralPath $wav -ErrorAction SilentlyContinue
    & $FlacExe -d --force --silent -o $wav $Source 2>&1 | Out-String | Out-Null
    if ($LASTEXITCODE -ne 0 -or -not (Test-Path -LiteralPath $wav)) {
        Say "  ✗ 解码源失败"; $fail++
    } else {
        $raw = [System.IO.File]::ReadAllBytes($wav)
        # 找 data 块与 fmt（位深）
        $pos = 12; $data = $null; $bits = 0
        while ($pos + 8 -le $raw.Length) {
            $cid = [System.Text.Encoding]::ASCII.GetString($raw, $pos, 4)
            $ln = [BitConverter]::ToUInt32($raw, $pos + 4)
            if ($cid -eq 'fmt ') {
                $bits = [BitConverter]::ToUInt16($raw, $pos + 8 + 14)
            } elseif ($cid -eq 'data') {
                $data = New-Object byte[] $ln
                [Array]::Copy($raw, $pos + 8, $data, 0, $ln)
            }
            $pos += 8 + $ln + ($ln -band 1)
        }
        Say ("  源：{0} 位，data {1:N0} 字节" -f $bits, $data.Length)

        # ① WASAPI：转储应与源 PCM **逐字节**相同
        $d1 = [System.IO.File]::ReadAllBytes($r1.Dump)
        $n1 = [Math]::Min($d1.Length, $data.Length)
        $bad = -1
        for ($i = 0; $i -lt $n1; $i++) { if ($d1[$i] -ne $data[$i]) { $bad = $i; break } }
        if ($bad -lt 0) { Say ("  ✔ WASAPI：前 {0:N0} 字节逐字节相同" -f $n1) }
        else { Say ("  ✗ WASAPI：首个差异在偏移 {0}" -f $bad); $fail++ }

        # ② ASIO：16 位源 ⇒ 设备 ASIOSTInt32LSB ⇒ 期望 源16位 << 16
        $d2 = [System.IO.File]::ReadAllBytes($r2.Dump)
        $frames = [Math]::Min([int]($data.Length / 4), [int]($d2.Length / 8))
        $bad2 = -1; $ch = 2
        for ($f = 0; $f -lt $frames -and $bad2 -lt 0; $f++) {
            for ($c = 0; $c -lt $ch; $c++) {
                $o1 = ($f * $ch + $c) * 2
                $v16 = [BitConverter]::ToInt16($data, $o1)
                $got = [BitConverter]::ToInt32($d2, ($f * $ch + $c) * 4)
                # ★ 必须先提升到 int64 再移位 ★
                # PowerShell 的 -shl 按**操作数的类型宽度**移位：实测 `[int16](-1) -shl 16` 得 0，
                # 而期望是 -65536（16 位宽度的左移把高位移丢了）。这会制造**假失败**。
                $expect = [int32]([int64]$v16 * 65536)
                if ($got -ne $expect) { $bad2 = $f; break }
            }
        }
        if ($bad2 -lt 0) { Say ("  ✔ ASIO：前 {0:N0} 帧逐样本相同（源16位 << 16）" -f $frames) }
        else { Say ("  ✗ ASIO：首个不符在第 {0} 帧" -f $bad2); $fail++ }
    }
}

Say ""
if ($fail -eq 0) { Say "M2 判据：全部通过 ✔"; exit 0 }
Say ("M2 判据：{0} 项失败 ✗" -f $fail)
exit 1
