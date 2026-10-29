#requires -Version 7
# 文档链接检查器
#
# 为什么要有它：本项目把结论都沉淀在 markdown 里（docs/ 与根目录），而 markdown 链接不会因为
# 文件被移动/改名而报错 —— 断链只能靠人发现。这个脚本把它变成**有退出码的判据**：
#   · 扫描仓库内所有 .md 的 markdown 链接 `](目标)`（跳过 http(s)、纯锚点、mailto）
#   · 对每个相对路径，检查目标文件是否真的存在
#   · 输出全部断链；有断链 ⇒ 退出码 1（可直接进 ctest / 提交前检查）
#
# 用法：pwsh -File tools/check-doc-links.ps1
param(
    [string]$Root = (Resolve-Path (Join-Path $PSScriptRoot '..')).Path
)

$ErrorActionPreference = 'Stop'
$broken = @()
$checked = 0
$skipped = 0

$files = Get-ChildItem -Recurse -File -LiteralPath $Root -Filter *.md |
    Where-Object { $_.FullName -notmatch '\\build\\|\\\.git\\|\\third_party\\|\\res\\libsamplerate-master\\|\\reference\\|\\release\\' }

foreach ($f in $files) {
    $text = Get-Content -LiteralPath $f.FullName -Raw -Encoding utf8
    foreach ($m in [regex]::Matches($text, '\]\(([^)]+)\)')) {
        $target = $m.Groups[1].Value.Trim()
        if ($target -match '^(https?:|mailto:|#)') { continue }
        $path = ($target -split '#')[0]
        if ([string]::IsNullOrWhiteSpace($path)) { continue }
        # 只把"像路径"的目标当路径检查（含 . 或 /）：避免把正文里的 `[+0xB8](0x10000000)` 之类误判为链接
        if ($path -notmatch '[./]') { $skipped++; continue }
        $checked++
        $resolved = Join-Path $f.DirectoryName ($path -replace '/', '\')
        if (-not (Test-Path -LiteralPath $resolved)) {
            $rel = $f.FullName.Replace($Root + '\', '')
            $broken += [pscustomobject]@{ File = $rel; Target = $target }
        }
    }
}

Write-Output ("扫描 {0} 个 markdown 文件，检查 {1} 条链接" -f $files.Count, $checked)
if ($broken.Count -eq 0) {
    Write-Output '全部链接可解析。'
    exit 0
}
Write-Output ("断链 {0} 条：" -f $broken.Count)
$broken | ForEach-Object { Write-Output ("  {0}  ->  {1}" -f $_.File, $_.Target) }
exit 1
