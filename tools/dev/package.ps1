#requires -Version 7
# Packaging for a release (repeatable; run from the repo root).
#
# WHY THIS SCRIPT EXISTS
# ----------------------
# Packaging used to be typed by hand each time, which produced a real defect once:
# a package whose binaries no longer matched the repo build (we edited a string and
# forgot to re-package). So the mechanical steps live here and always run in order:
#
#   1. build first (unless -SkipBuild)  -- never package a stale binary
#   2. copy the executables
#   3. **strip the copies** (safe approach, 2026-10-18):
#        * the repo build keeps DWARF (RelWithDebInfo) for crash diagnosis;
#        * the PACKAGED copies carry no debug info / symbols;
#        * measured on this machine: 5,412,067 -> 578,062 bytes (89.3% smaller, 9.36x)
#          and behaviour is unchanged (--help byte-identical, playback PASS, 0 underruns).
#      Each stripped binary is smoke-tested before it is accepted.
#   4. copy the judgement scripts
#   5. write SHA256SUMS.txt over the PACKAGED (stripped) binaries
#   6. verify the package is COMPLETE and exit non-zero if anything is missing
#      (per AGENTS section 5: executables + judgement + changelog + manual test cases,
#       and old packages are never deleted)
#
# ★ NEVER REWRITE A PACKAGE (measured 2026-10-18) ★
#   `strip` rewrites the COFF TimeDateStamp (to "now") and the derived CheckSum.
#   Stripping the identical input twice 2 seconds apart differs in exactly 2 bytes
#   (offset 0x88 and 0xD8), so the package hash changes on every run.
#   Therefore: once a package is written, its recorded SHA-256 is only valid for
#   those exact bytes -- this script refuses to overwrite an existing package unless
#   -Force is given. Re-run only with -VerifyOnly to re-check an existing package.
#
# ★ DO NOT RUN THE PACKAGED GUI IN PLACE (measured 2026-10-22) ★
#   sp-gui.exe writes its state file sp-gui.cfg NEXT TO ITSELF. Smoke-testing the
#   packaged copy where it lies therefore drops that file INTO the package: the
#   v0.5-20261022-1535 package gained a 4,428-byte sp-gui.cfg 21 minutes after it was
#   written (14:37 -> 14:58), so unpacking it would inherit someone else's playlist,
#   volume and device choice. Copy the exe to a temp directory if you must run it.
#   The completeness check below now also asserts that a package contains NOTHING
#   except $required and the files listed in its own SHA256SUMS.txt.
#
# Messages are ASCII-only on purpose: this script may run from a console whose code
# page is not UTF-8, and a release tool must not depend on that.
#
# Usage:
#   pwsh -File tools/dev/package.ps1                        # tag = vX.Y-<yyyyMMdd-HHmm>
#   pwsh -File tools/dev/package.ps1 -Tag v0.2-20261018-1   # explicit tag
#   pwsh -File tools/dev/package.ps1 -Tag <tag> -VerifyOnly # verify an existing package
#   pwsh -File tools/dev/package.ps1 -SkipBuild -NoStrip -Force
# Exit: 0 = package complete; 1 = incomplete or a step failed; 2 = usage/environment
param(
    [string]$Tag = "",
    [switch]$SkipBuild,
    [switch]$NoStrip,
    [switch]$Force,
    [switch]$VerifyOnly,
    [string]$Version = "v0.2"
)

if ($args.Count -gt 0) {
    Write-Output ("ERROR: unknown argument(s): " + ($args -join ' '))
    Write-Output "Usage: pwsh -File tools/dev/package.ps1 [-Tag vX.Y-stamp] [-Version vX.Y] [-SkipBuild] [-NoStrip] [-Force] [-VerifyOnly]"
    exit 2
}
$ErrorActionPreference = 'Stop'
function Say([string]$s) { Write-Output $s }
function Die([string]$s) { Write-Output ("ERROR: " + $s); exit 1 }

$repo = (Get-Location).Path
if (-not (Test-Path -LiteralPath (Join-Path $repo 'CMakeLists.txt'))) {
    Die "run this from the repository root (CMakeLists.txt not found in $repo)"
}
# ★ 版本号只用两段（vX.Y）；同一版本的不同发布**靠时间戳区分**（用户口径 2026-10-19）★
# 为什么做成硬检查：写成 v0.3.1 会让"同版本靠时间戳"这条约定失效，
# 而发布物的命名一旦不统一，回溯"哪个包对哪次改动"就要靠猜。
if ($Version -match '^v\d+\.\d+\.\d+') {
    Die ("版本号不要第三段（收到 " + $Version + "）：同一版本靠时间戳区分，例如 -Version v0.3")
}

if ([string]::IsNullOrWhiteSpace($Tag)) {
    if ($VerifyOnly) { Die "-VerifyOnly needs an explicit -Tag (there is no default package to verify)" }
    $Tag = "{0}-{1}" -f $Version, (Get-Date).ToString('yyyyMMdd-HHmm')
}
$rel = Join-Path $repo ("release\" + $Tag)

# ★ 完整性检查按"**包自己的清单**"来，不按"当前仓库有什么" ★
# 教训（2026-10-19）：把 sp-resample.exe / check-resample.ps1 直接塞进 $required 之后，
# **所有旧包**都变成 INCOMPLETE —— 旧包当然没有后来才有的东西。
# 现在的规矩：
    #   · $required = 每个包都必须有的**核心件**（发布说明 + 更新内容 + README + SHA256SUMS）；
#     ★ 那 3 份文档是**每次发布现写**进包里的（描述"本次"），脚本只**校验存在**、不复制、也没有模板 ——
#       所以别指望"补个模板"就能让旧包通过；缺了就是这次发布没写。
#   · 每个**二进制**由 SHA256SUMS.txt 定义（那份清单是随包生成的）⇒ 逐条校验存在与哈希；
#   · **条件件**：包里若有 sp-resample.exe（见 sums），就必须同时有 判据\check-resample.ps1。
$required = @(
    'SHA256SUMS.txt',
    '发布说明.md', '更新内容.md', 'README.md'   # ★ 2026-10-27 用户口径：测试用例不再随版本发布（放 docs/）
)
# ★ 2026-10-21：release 不再包含判据脚本（用户口径：只含程序本身 + 文档）★
#   判据仍在仓库里、仍由 CI/本地 check-*.ps1 跑；它不属于**用户**的发布物。

# NOTE ON STYLE (a bug we already hit, 2026-10-18):
#   These helpers must NOT "print AND return a value". PowerShell turns every
#   Write-Output of a function into part of its return value, so
#   `if (Test-Completeness $dir)` sees a non-empty array and is ALWAYS TRUE --
#   the completeness check silently passed while files were missing, and
#   `$ok = Test-RecordedSums $dir` would make -VerifyOnly report OK unconditionally.
#   => results go into script-scope variables; helpers may print freely, but the
#      caller only ever calls them as a statement, never inside if/assignment.
$script:missingFiles = @()
$script:strayFiles = @()
$script:legacyFiles = @()
$script:sumChecked = 0
$script:sumBad = 0

function Update-MissingFiles([string]$dir) {
    $script:missingFiles = @()
    foreach ($r in $required) {
        if (-not (Test-Path -LiteralPath (Join-Path $dir $r))) { $script:missingFiles += $r }
    }
}

# ★ 2026-10-22：包里不许有"清单外"的文件 ★
#   为什么：打包后我用包内那份 sp-gui.exe 做了就地冒烟，GUI 把自己的状态文件写进了包目录
#   （v0.5-20261022-1535 实际发生过：4,428 字节的 sp-gui.cfg）。用户解包首次启动就会看到
#   别人的播放列表/音量/声卡选择。允许的集合 = $required + 包自己 SHA256SUMS.txt 里列的文件；
#   其余（状态文件、日志、崩溃转储、临时文件）一律 STRAY。
#   ★ 例外只有一处：2026-10-21 之前的发布契约里**包含**判据脚本目录 `判据\`（用户此后口径改为
#     "只含程序 + 文档"）。历史包不该因为契约变过就报失败，所以那一层子树算 legacy 并单独列出；
#     顶层的 sp-gui.cfg / sp-gui-state.txt / s8.txt 之类仍然照抓（它们确实是事故产物）。
#   ★ 归档（release\old\）只报告、不判失败 ★
#     "不许有清单外文件"是**发布时**的契约；归档包是不可变的历史记录，不是待发布的包。
#     所以归档里的残留（当年的 sp_test_fixtures\、s8.txt、sp-gui-state.txt）单独列出、不影响退出码；
#     当前待发布的包（release\<tag>）仍然一票否决。
function Update-StrayFiles([string]$dir, [bool]$archive) {
    $script:strayFiles = @()
    $script:legacyFiles = @()
    $allowed = @{}
    foreach ($r in $required) { $allowed[$r.ToLowerInvariant()] = $true }
    $sumFile = Join-Path $dir 'SHA256SUMS.txt'
    if (Test-Path -LiteralPath $sumFile) {
        foreach ($line in (Get-Content -LiteralPath $sumFile)) {
            if ($line -match '^([0-9a-fA-F]{64})\s+\*?(.+)$') {
                $allowed[$Matches[2].Trim().ToLowerInvariant()] = $true
            }
        }
    }
    foreach ($f in (Get-ChildItem -Recurse -File -LiteralPath $dir)) {
        $reln = $f.FullName.Substring($dir.Length).TrimStart('\')
        if ($allowed.ContainsKey($reln.ToLowerInvariant())) { continue }
        if ($reln.ToLowerInvariant().StartsWith('判据\')) { $script:legacyFiles += $reln; continue }
        if ($archive) { $script:legacyFiles += $reln; continue }
        $script:strayFiles += $reln
    }
}

function Update-RecordedSums([string]$dir) {
    $script:sumChecked = 0
    $script:sumBad = 0
    $sumFile = Join-Path $dir 'SHA256SUMS.txt'
    if (-not (Test-Path -LiteralPath $sumFile)) { Say "no SHA256SUMS.txt to verify"; $script:sumBad = 1; return }
    foreach ($line in (Get-Content -LiteralPath $sumFile)) {
        if ($line -notmatch '^([0-9a-fA-F]{64})\s+\*?(.+)$') { continue }
        $want = $Matches[1].ToLower(); $name = $Matches[2].Trim()
        $p = Join-Path $dir $name
        if (-not (Test-Path -LiteralPath $p)) { Say ("  MISSING  " + $name); $script:sumBad++; continue }
        $got = (Get-FileHash -LiteralPath $p -Algorithm SHA256).Hash.ToLower()
        $script:sumChecked++
        if ($got -eq $want) { Say ("  ok       " + $name) }
        else {
            Say ("  MISMATCH " + $name)
            Say ("      recorded " + $want)
            Say ("      actual   " + $got)
            $script:sumBad++
        }
    }
    Say ("  verified {0} file(s); mismatches/missing = {1}" -f $script:sumChecked, $script:sumBad)
}

function Show-PackageSummary([string]$dir) {
    $total = (Get-ChildItem -Recurse -File -LiteralPath $dir | Measure-Object -Property Length -Sum).Sum
    Say ""
    Say ("package   : " + $dir)
    Say ("total size: {0:N0} bytes" -f $total)
}

# ---------------- verify-only mode ----------------
if ($VerifyOnly) {
    if (-not (Test-Path -LiteralPath $rel)) { Die "package not found: $rel" }
    Say ("[verify-only] " + $rel)
    Say ""
    Say "SHA256SUMS.txt:"
    Update-RecordedSums $rel
    Update-MissingFiles $rel
    $isArchive = ($rel -match '\\old\\')
    Update-StrayFiles $rel $isArchive
    Show-PackageSummary $rel
    if ($script:missingFiles.Count -gt 0) {
        Say ""
        Say "INCOMPLETE - missing:"
        $script:missingFiles | ForEach-Object { Say ("  - " + $_) }
    }
    if ($script:strayFiles.Count -gt 0) {
        Say ""
        Say "STRAY FILES - a release contains nothing but the programs, the docs and SHA256SUMS.txt:"
        $script:strayFiles | ForEach-Object { Say ("  - " + $_) }
    }
    if ($script:legacyFiles.Count -gt 0) {
        if ($isArchive) {
            Say ""
            Say ("historical leftovers (archive = immutable record, not part of the publish contract): {0} file(s)" -f $script:legacyFiles.Count)
        } else {
            Say ""
            Say ("legacy 判据\ subtree (allowed: pre-2026-10-21 release contract): {0} file(s)" -f $script:legacyFiles.Count)
        }
        $script:legacyFiles | ForEach-Object { Say ("  ~ " + $_) }
    }
    $ok = ($script:sumBad -eq 0) -and ($script:sumChecked -gt 0) -and
          ($script:missingFiles.Count -eq 0) -and ($script:strayFiles.Count -eq 0)
    Say ""
    if ($ok) { Say "VERIFY OK"; exit 0 }
    Say "VERIFY FAILED"
    exit 1
}

# ---------------- refuse to rewrite an existing package ----------------
if (Test-Path -LiteralPath $rel) {
    if (-not $Force) {
        Say ("ERROR: package already exists: " + $rel)
        Say "       Published packages are never rewritten: strip rewrites the PE TimeDateStamp"
        Say "       and the derived CheckSum, so re-running changes the binaries (measured: exactly"
        Say "       2 bytes at offset 0x88 and 0xD8) and invalidates the recorded SHA-256."
        Say "       Use a new -Tag, or -VerifyOnly to re-check this one, or -Force to discard it."
        exit 2
    }
    Say ("[force] discarding existing package: " + $rel)
    Remove-Item -Recurse -Force -LiteralPath $rel
}

# ---- 1. build ----
if (-not $SkipBuild) {
    # ★ GUI 标题栏 = 本次发布的文件夹名（$Tag）（2026-12-31 用户口径）★
    #   把发布文件夹名作为 CMake 缓存变量传进构建，打包出的 sp-gui.exe 标题栏
    #   就显示 "SimplePlayer <Tag>"，与解压出来的文件夹名一致。
    Say ("[1/6] configure (SP_RELEASE_TAG=" + $Tag + ")")
    $cfg = & cmake -S . -B build ("-DSP_RELEASE_TAG:STRING=" + $Tag) 2>&1
    if ($LASTEXITCODE -ne 0) {
        $cfg | Select-Object -First 10 | ForEach-Object { '      ' + $_ }
        Die "cmake configure failed (SP_RELEASE_TAG)"
    }
    Say "[1/6] build (cmake --build build)"
    $out = & cmake --build build 2>&1
    $warn = ($out | Select-String 'warning|error').Count
    Say ("      cmake --build exit={0}; warning/error lines={1}" -f $LASTEXITCODE, $warn)
    if ($LASTEXITCODE -ne 0) { $out | Select-String 'error' | Select-Object -First 10 | ForEach-Object { '      ' + $_.Line.Trim() }; Die "build failed" }
    if ($warn -ne 0) { Die "build is not warning-clean ($warn lines) - the project requires zero warnings" }
} else {
    Say "[1/6] build SKIPPED (-SkipBuild)"
    # -SkipBuild 时标题由构建缓存里的 SP_RELEASE_TAG 决定；与 $Tag 不一致就直接拒绝打包
    $cacheTag = ''
    $cachePath = Join-Path $repo 'build\CMakeCache.txt'
    if (Test-Path -LiteralPath $cachePath) {
        $m = Select-String -LiteralPath $cachePath -Pattern '^SP_RELEASE_TAG:STRING=(.*)$' | Select-Object -First 1
        if ($null -ne $m) { $cacheTag = $m.Matches[0].Groups[1].Value }
    }
    if ($cacheTag -ne $Tag) {
        Die ("-SkipBuild: build\CMakeCache.txt has SP_RELEASE_TAG='" + $cacheTag + "' but the package tag is '" + $Tag + "' (GUI title would not match the folder). Build without -SkipBuild.")
    }
}

# ---- 2. copy executables ----
Say "[2/6] copy executables"
New-Item -ItemType Directory -Force -Path $rel | Out-Null
# ★ 2026-10-21 用户口径：release **不包含测试/诊断工具**，只含程序本身 + 文档 ★
#   去掉 sp-tests（判据）、sp-null、sp-resample、sp-engine-play；它们留在 build/bin 供开发用。
$exes = @('simpleplayer.exe', 'sp-gui.exe')
foreach ($e in $exes) {
    $src = Join-Path $repo ("build\bin\" + $e)
    if (-not (Test-Path -LiteralPath $src)) { Die "missing build output: $src" }
    Copy-Item -LiteralPath $src -Destination (Join-Path $rel $e) -Force
}

# ---- 3. strip the copies ----
Say "[3/6] strip the packaged copies (repo build keeps debug info)"
if ($NoStrip) {
    Say "      SKIPPED (-NoStrip): packaged binaries still contain DWARF/symbols"
} else {
    $strip = (Get-Command strip -ErrorAction SilentlyContinue).Source
    if ([string]::IsNullOrWhiteSpace($strip)) { Die "strip not found on PATH (needed for the safe packaging layout)" }
    foreach ($e in $exes) {
        $p = Join-Path $rel $e
        $before = (Get-Item -LiteralPath $p).Length
        & $strip $p 2>&1 | Out-Null
        if ($LASTEXITCODE -ne 0) { Die "strip failed on $e" }
        $after = (Get-Item -LiteralPath $p).Length
        Say ("      {0,-18} {1,12:N0} -> {2,10:N0} bytes  ({3:P1} smaller)" -f $e, $before, $after, (1 - ($after / $before)))
    }
    # sp-gui.exe 的 smoke：非空 + PE 头（GUI 不跑 --help，见下）
    $gui = Join-Path $rel 'sp-gui.exe'
    if (-not (Test-Path -LiteralPath $gui)) { Die 'missing sp-gui.exe in package' }
    $gbytes = [System.IO.File]::ReadAllBytes($gui)
    if ($gbytes.Length -lt 100000) { Die ("sp-gui.exe looks truncated: {0} bytes" -f $gbytes.Length) }
    if ($gbytes[0] -ne 0x4D -or $gbytes[1] -ne 0x5A) { Die 'sp-gui.exe is not a PE image (no MZ)' }
    Say ("      smoke test sp-gui.exe: {0:N0} bytes, PE header OK" -f $gbytes.Length)

    # smoke test: the stripped binaries must still run
    # ★ sp-gui.exe 不在这个循环里 ★ 它是 GUI（-mwindows），没有 --help、也没有控制台输出；
    #   启动它来"测一下"会让打包脚本等一个窗口。它的 smoke 判据是：文件非空 + PE 头完好（下面单独查）。
    foreach ($e in @('simpleplayer.exe')) {
        $null = & (Join-Path $rel $e) --help 2>&1 | Out-String
        if ($LASTEXITCODE -ne 0) { Die "stripped $e does not run (--help exit $LASTEXITCODE)" }

        # M4：--dsf-info 不需要设备；对不存在的文件必须明确失败（exit 1），不能静默成功
        if ($e -eq 'simpleplayer.exe') {
            $null = & (Join-Path $rel $e) --dsf-info (Join-Path $rel "__no_such_file__.dsf") --json 2>&1 | Out-String
            if ($LASTEXITCODE -eq 0) { Die "simpleplayer.exe --dsf-info accepted a missing file (should exit 1)" }
        }
        Say ("      smoke test {0}: exit 0" -f $e)
    }
    # ★ 2026-10-21：sp-tests 不再进包（用户口径：release 只含程序本身 + 文档），
    #   所以这里不再对"包里的 sp-tests.exe"做冒烟；它仍由构建后的本地判据跑。
}

# ---- 4. judgement scripts: NOT shipped (2026-10-21 用户口径) ----
#   release 只含"程序本身 + 文档"。判据脚本留在仓库（tools/dev/check-*.ps1），
#   开发与本地验证照旧跑；它们不属于用户发布物。
Say "[4/6] docs: product README (from docs\使用说明.md)"
# ★ 2026-10-27 用户口径 ★ 包内文档 = 发布说明 + 更新内容 + README；
#   **测试用例不再随版本发布**（需要时看仓库 docs\测试用例.md）。
#   README 的**唯一来源**是 docs\使用说明.md —— 不另存一份，避免两处内容漂移。
$readmeSrc = Join-Path $repo "docs\使用说明.md"
if (-not (Test-Path -LiteralPath $readmeSrc)) { Die "missing docs\使用说明.md (package README source)" }
Copy-Item -LiteralPath $readmeSrc -Destination (Join-Path $rel "README.md") -Force
Say "      README.md <= docs\使用说明.md"

# ---- 5. checksums over the packaged binaries ----
Say "[5/6] SHA256SUMS.txt (over the packaged binaries)"
$sums = $exes | ForEach-Object {
    "{0}  {1}" -f (Get-FileHash -LiteralPath (Join-Path $rel $_) -Algorithm SHA256).Hash.ToLower(), $_
}
Set-Content -LiteralPath (Join-Path $rel 'SHA256SUMS.txt') -Value ($sums -join "`n") -Encoding utf8
$sums | ForEach-Object { Say ("      " + $_) }

# ---- 6. completeness ----
Say "[6/6] package completeness"
Say ("stripped  : " + (-not $NoStrip))
Update-MissingFiles $rel
Update-StrayFiles $rel $false
Show-PackageSummary $rel
if ($script:strayFiles.Count -gt 0) {
    Say ""
    Say "STRAY FILES (must not be in a release):"
    $script:strayFiles | ForEach-Object { Say ("  - " + $_) }
}
if ($script:missingFiles.Count -eq 0 -and $script:strayFiles.Count -eq 0) { Say ""; Say "PACKAGE COMPLETE"; exit 0 }
Say ""
Say "INCOMPLETE - still missing (AGENTS section 5 requires all of them):"
$script:missingFiles | ForEach-Object { Say ("  - " + $_) }
Say ("Add them, then re-run: pwsh -File tools/dev/package.ps1 -Tag " + $Tag + " -VerifyOnly")
exit 1
