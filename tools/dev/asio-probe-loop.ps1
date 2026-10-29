# asio-probe-loop.ps1 —— 反复探测 ASIO 的 init，观察"反复调用是否会把它弄坏"
#
# 为什么需要它：本机 MOTU Audio ASIO 出现过两种失败 ——
#   ① `init()` 直接返回 ASIOFalse(0)（2 ms，无错误串）；
#   ② `init()` 成功、`createBuffers`/`start` 都成功，但**驱动一次回调也没有**（5 秒看门狗判 FAIL）。
# 从"能用"变成"init 恒失败"之后，等 30 秒也不恢复 ⇒ 需要区分是
#   (a) 我们的会话收尾不当把驱动留在了坏状态，还是
#   (b) 设备/驱动本身的状态问题。
#
# 做法：只调"探测"（init + 查询 + Release，**不 createBuffers、不 start**）N 次，记每次结果。
# 如果 N 次全成功 ⇒ 探测是干净的；那么"播放一次之后 init 就坏"就指向收尾路径。
#
# 用法：
#   pwsh -File tools/dev/asio-probe-loop.ps1 -N 10
#   pwsh -File tools/dev/asio-probe-loop.ps1 -N 10 -Driver 'MOTU Audio ASIO'

param(
    [int]$N = 10,
    [string]$Driver = '',
    [int]$GapMs = 500,
    [string]$Exe = 'build\bin\sp-list.exe'
)

if (-not (Test-Path $Exe)) { throw "找不到 $Exe（先构建）" }

$ok = 0
$fail = 0
for ($i = 1; $i -le $N; ++$i) {
    $sw = [System.Diagnostics.Stopwatch]::StartNew()
    $out = & $Exe --no-input 2>&1
    $sw.Stop()
    $ms = $sw.ElapsedMilliseconds

    # 从输出里找出目标驱动的两行：名字行 + 紧随的"探测"或"探测耗时"
    $lines = @($out | ForEach-Object { $_.ToString() })
    $idx = -1
    for ($k = 0; $k -lt $lines.Count; ++$k) {
        if ($Driver -eq '') {
            if ($lines[$k] -match '^\s*\[\d+\]\s+\S') { $idx = $k; break }
        } elseif ($lines[$k] -match [regex]::Escape($Driver)) {
            $idx = $k
            break
        }
    }
    $name = if ($idx -ge 0) { $lines[$idx].Trim() } else { '（没找到驱动）' }
    $err = ''
    if ($idx -ge 0) {
        for ($k = $idx + 1; $k -lt [Math]::Min($idx + 6, $lines.Count); ++$k) {
            if ($lines[$k] -match '探测\s+:\s*失败：(.+)$') { $err = $Matches[1].Trim() }
        }
    }
    if ($err -eq '') {
        ++$ok
        Write-Output ("[{0,2}/{1}] OK   {2}  总耗时 {3} ms   {4}" -f $i, $N, $name, $ms, '')
    } else {
        ++$fail
        Write-Output ("[{0,2}/{1}] FAIL {2}  总耗时 {3} ms   错误：{4}" -f $i, $N, $name, $ms, $err)
    }
    if ($i -lt $N) { Start-Sleep -Milliseconds $GapMs }
}

Write-Output ''
Write-Output ("结果：成功 {0} 次，失败 {1} 次（共 {2} 次）" -f $ok, $fail, $N)
if ($fail -eq 0) {
    Write-Output '⇒ 探测路径本身干净；接下来要验"播放一次之后 init 是否还正常"（见报告里的实验 B）'
} else {
    Write-Output '⇒ 探测本身就会失败 ⇒ 先排除设备/驱动状态（重启驱动或重新上电后重跑）'
}
