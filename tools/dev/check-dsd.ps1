#requires -Version 7
# check-dsd.ps1 -- M4 的自动判据（**不需要声卡**）
#
# 判据链（全部走 CLI，不碰设备）：
#   1. --dsf-info --json ：几何自报必须正确（DSD64 / 2ch / 块 4096 / DoP 载体 176400 / verdict PASS）
#   2. --dump-dop       ：转储的标记交替必须全对（marker_bad=0）、verdict PASS
#   3. 真样本（若存在） ：头里的样本数与数据不一致时，必须**自报** sample_count_matches=false
#                        （这正是 §8.3-补 记录的现实情况；判据要能认出它而不是被它绊倒）
#
# 输出约定：ASCII only（避免控制台编码问题）；每条一行 `[PASS]/[FAIL]/[SKIP]`；末尾给总结。
# 退出码：0 = 全 PASS 或 SKIP；1 = 有 FAIL。

[CmdletBinding()]
param(
    [string]$Exe = (Join-Path $PSScriptRoot '..\..\build\bin\simpleplayer.exe'),
    [string]$PatternDir = (Join-Path $PSScriptRoot '..\..\res\waves\dsd'),
    [string]$RealDsf = (Join-Path $PSScriptRoot '..\..\res\05 - Symphony No. 4 in F minor, op. 36_ 1. Andante sostenuto - Moderato con anima.dsf'),
    [string]$ReportDir = (Join-Path $PSScriptRoot '..\..\build')
)

$ErrorActionPreference = 'Stop'
$script:fail = 0
$script:skip = 0
$script:pass = 0

function Step([string]$name, [scriptblock]$body) {
    try {
        & $body
        Write-Output ("[PASS] {0}" -f $name)
        $script:pass++
    } catch {
        Write-Output ("[FAIL] {0} -- {1}" -f $name, $_.Exception.Message)
        $script:fail++
    }
}
function Skip([string]$name, [string]$why) {
    Write-Output ("[SKIP] {0} -- {1}" -f $name, $why)
    $script:skip++
}
function AssertEq($got, $want, [string]$what) {
    if ("$got" -ne "$want") { throw ("{0}: got '{1}', want '{2}'" -f $what, $got, $want) }
}

if (-not (Test-Path -LiteralPath $Exe)) { throw "simpleplayer.exe not found: $Exe" }
if (-not (Test-Path -LiteralPath $ReportDir)) { New-Item -ItemType Directory -Path $ReportDir | Out-Null }

$sq = Join-Path $PatternDir 'dsd64_square.dsf'
if (-not (Test-Path -LiteralPath $sq)) {
    Skip 'pattern fixtures' "no dsd64_square.dsf in $PatternDir (run tools/dev/make-dsd-patterns.py)"
} else {
    $jsonPath = Join-Path $ReportDir 'dsf_square_info.json'
    & $Exe --dsf-info $sq --json 2>&1 | Set-Content -LiteralPath $jsonPath -Encoding utf8
    $j = Get-Content -LiteralPath $jsonPath -Raw | ConvertFrom-Json

    Step 'geometry self-report' {
        AssertEq $j.dsd_rate 2822400 'dsd_rate'
        AssertEq $j.dsd_multiple_of_44k1 64 'dsd_multiple_of_44k1'
        AssertEq $j.channels 2 'channels'
        AssertEq $j.block_size 4096 'block_size'
        AssertEq $j.dop_available 'True' 'dop_available'
        AssertEq $j.dop_carrier_rate 176400 'dop_carrier_rate'
        AssertEq $j.verdict 'PASS' 'verdict'
    }

    $dopPath = Join-Path $ReportDir 'dsf_square.dop'
    $json2 = Join-Path $ReportDir 'dsf_square_dump.json'
    & $Exe --dsf-info $sq --json --dump-dop $dopPath --dump-frames 4096 2>&1 |
        Set-Content -LiteralPath $json2 -Encoding utf8
    $d = Get-Content -LiteralPath $json2 -Raw | ConvertFrom-Json

    Step 'dop dump markers + verdict' {
        AssertEq $d.dump.frames 4096 'dump.frames'
        AssertEq $d.dump.bytes (4096 * 2 * 3) 'dump.bytes'
        AssertEq $d.dump.marker_bad 0 'dump.marker_bad'
        AssertEq $d.dump.verdict 'PASS' 'dump.verdict'
        AssertEq $d.verdict 'PASS' 'verdict'
        if ((Get-Item -LiteralPath $dopPath).Length -ne (4096 * 6)) { throw 'dump file size mismatch' }
    }
}

if (-not (Test-Path -LiteralPath $RealDsf)) {
    Skip 'real sample (header/data mismatch reported)' 'no real .dsf in res/'
} else {
    $json3 = Join-Path $ReportDir 'dsf_real_info.json'
    & $Exe --dsf-info $RealDsf --json 2>&1 | Set-Content -LiteralPath $json3 -Encoding utf8
    $r = Get-Content -LiteralPath $json3 -Raw | ConvertFrom-Json
    Step 'real sample: mismatch is reported, not hidden' {
        AssertEq $r.dsd_rate 2822400 'dsd_rate'
        AssertEq $r.dsd_multiple_of_44k1 64 'dsd_multiple_of_44k1'
        AssertEq $r.channels 2 'channels'
        AssertEq $r.block_size 4096 'block_size'
        AssertEq $r.sample_count_matches 'False' 'sample_count_matches (must be false for this file)'
        if ([uint64]$r.data_samples -le [uint64]$r.sample_count) {
            throw "data_samples ($($r.data_samples)) should exceed header sample_count ($($r.sample_count))"
        }
        AssertEq $r.dop_carrier_rate 176400 'dop_carrier_rate'
        AssertEq $r.verdict 'PASS' 'verdict'
    }
}

# 4. DSD + 软件音量：必须**明确失败**（2026-10-21，用户实测发现 DoP 被增益毁掉后补）
#    为什么这是一条判据而不是"顺手支持"：DSD 的样值不是音频幅度 —— native 是 1 位流
#    （改密度等于重调制），DoP 是打包后的 24 位字（乘增益会毁掉标记与载荷 ⇒ DAC 掉锁、间隔蜂鸣）。
#    语义（2026-10-21 用户口径）：**不退出**，而是**忽略 --gain 并自报**（保持直出）。
#    判据因此做成设备无关：`--dsf-info --gain` 的 JSON 必须给出 gain_ignored=true；
#    不带 --gain 时必须为 false（否则"忽略"就成了"总是忽略"，那也会掩盖问题）。
Step 'dsd + --gain is IGNORED (reported, stream kept bit-exact)' {
    $jg = Join-Path $ReportDir 'dsf_gain_ignored.json'
    & $Exe --dsf-info $sq --gain -12 --json 2>&1 | Set-Content -LiteralPath $jg -Encoding utf8
    $gj = Get-Content -LiteralPath $jg -Raw | ConvertFrom-Json
    AssertEq $gj.gain_ignored 'True' 'gain_ignored with --gain -12'
    $jn = Join-Path $ReportDir 'dsf_gain_none.json'
    & $Exe --dsf-info $sq --json 2>&1 | Set-Content -LiteralPath $jn -Encoding utf8
    $gn = Get-Content -LiteralPath $jn -Raw | ConvertFrom-Json
    AssertEq $gn.gain_ignored 'False' 'gain_ignored without --gain'
}

Write-Output ''
Write-Output ("RESULT: PASS={0} FAIL={1} SKIP={2}" -f $script:pass, $script:fail, $script:skip)
if ($script:fail -gt 0) { exit 1 }
exit 0
