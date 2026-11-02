# check-asio-bitperfect.ps1 -- 判据：ASIO 转储是否**位精确**等于源样本
#
# 为什么需要它（2026-11-02）：
#   接缝分析（check-asio-seams.ps1）只能看出"跳变是否贴着缓冲边界"。
#   但在真实音乐上，音乐本身的跳变会淹没"咔哒"，所以它只能证明"没有边界聚集"，
#   不能证明"写进设备的字节是对的"。
#   要证明后者，只有一条硬判据：**位精确**——
#   0 dB 旁通、无 SRC 时，写进设备的每个 int32 应当恰好等于 `源样本 << 16`
#   （16 位源 → 32 位容器 = 左移 16 位；24 位源 → 左移 8 位）。
#
# 参考怎么来：`sp-resample <源> <ref.wav>`（目标率 == 源率、位深不变）
#   —— 它自己保证"同格式输出与输入逐字节相同"，所以 ref.wav 的 data 就是源 PCM。
#
# 用法：
#   # 1) 参考（同格式 ⇒ 逐字节等于源）
#   build\bin\sp-resample.exe "曲目.flac" build\ref.wav
#   # 2) 转储（旁通、0 dB、无 SRC）
#   $env:SP_DUMP_PCM = 'build\asio-dump.raw'
#   build\bin\simpleplayer.exe "曲目.flac" --asio --driver 'MOTU Audio ASIO' --seconds 30 --gain 0 --yes
#   Remove-Item Env:SP_DUMP_PCM
#   # 3) 比对
#   pwsh -NoProfile -File tools/dev/check-asio-bitperfect.ps1 -Dump build\asio-dump.raw -Ref build\ref.wav
#
# 判读：
#   * 全部匹配  -> 我们写进设备的字节与源**位精确**一致 ⇒ 咔哒不可能来自数据，
#                  去查驱动/提交侧（SP_ASIO_NO_OUTPUT_READY=1 / SP_ASIO_SINGLE_CALLBACK=1）
#   * 有不匹配  -> 我们的写入路径有错（量化/清零/错位/边界补静音），看前几处不匹配的位置与形态

param(
    [Parameter(Mandatory = $true)][string]$Dump,
    [Parameter(Mandatory = $true)][string]$Ref,
    [int]$Shift = 16,          # 源位深 -> 容器位深的左移位数（16 位源 = 16，24 位源 = 8）
    [int]$MaxReport = 10
)

$ErrorActionPreference = 'Stop'
if (-not (Test-Path $Dump)) { throw "找不到转储：$Dump" }
if (-not (Test-Path $Ref))  { throw "找不到参考：$Ref（先用 sp-resample 生成）" }

$code = @'
using System;
using System.IO;
using System.Text;

public static class BpCheck {
    public static string Run(string dumpPath, string refPath, int shift, int maxReport) {
        byte[] dump = File.ReadAllBytes(dumpPath);
        byte[] wav  = File.ReadAllBytes(refPath);

        // ---- 解析 WAV：找 fmt（位深/通道）与 data ----
        if (wav.Length < 44 || Encoding.ASCII.GetString(wav, 0, 4) != "RIFF")
            return "参考文件不是 WAV（RIFF 头缺失）";
        int bits = 0, chans = 0, dataOff = -1, dataLen = 0;
        int p = 12;
        while (p + 8 <= wav.Length) {
            string id = Encoding.ASCII.GetString(wav, p, 4);
            int size = BitConverter.ToInt32(wav, p + 4);
            if (id == "fmt ") {
                chans = BitConverter.ToInt16(wav, p + 10);
                bits  = BitConverter.ToInt16(wav, p + 22);
            } else if (id == "data") {
                dataOff = p + 8;
                dataLen = size;
                if (dataOff + dataLen > wav.Length) dataLen = wav.Length - dataOff;
                break;
            }
            p += 8 + size + (size & 1);
        }
        if (dataOff < 0 || bits == 0 || chans == 0) return "参考 WAV 缺 fmt/data";

        int srcBytes = bits / 8;
        long refFrames  = dataLen / (srcBytes * chans);
        long dumpFrames = dump.Length / (4L * chans);
        long frames = Math.Min(refFrames, dumpFrames);

        long mismatch = 0;
        long firstBad = -1;
        var sb = new StringBuilder();
        int reported = 0;

        for (long f = 0; f < frames; ++f) {
            for (int c = 0; c < chans; ++c) {
                long ri = dataOff + (f * chans + c) * srcBytes;
                long di = (f * chans + c) * 4L;

                long expect;
                if (srcBytes == 2) expect = (long)BitConverter.ToInt16(wav, (int)ri) << shift;
                else if (srcBytes == 3) {
                    int v = wav[ri] | (wav[ri + 1] << 8) | (wav[ri + 2] << 16);
                    if ((v & 0x800000) != 0) v |= unchecked((int)0xFF000000);
                    expect = (long)v << shift;
                } else if (srcBytes == 4) expect = (long)BitConverter.ToInt32(wav, (int)ri) << shift;
                else return "参考位深不支持：" + bits + " 位";

                int actual = BitConverter.ToInt32(dump, (int)di);
                if (actual != expect) {
                    ++mismatch;
                    if (firstBad < 0) firstBad = f;
                    if (reported < maxReport) {
                        sb.AppendLine(string.Format(
                            "  帧 {0} 通道 {1}：期望 {2}，实际 {3}（差 {4}）",
                            f, c, expect, actual, (long)actual - expect));
                        ++reported;
                    }
                }
            }
        }

        var o = new StringBuilder();
        o.AppendLine("参考        : " + Path.GetFileName(refPath) + "（" + bits + " 位 / " + chans + " 通道）");
        o.AppendLine("比对帧数    : " + frames + "（参考 " + refFrames + " 帧，转储 " + dumpFrames + " 帧）");
        o.AppendLine("位移        : 左移 " + shift + " 位（16 位源=16，24 位源=8）");
        o.AppendLine("不匹配样本  : " + mismatch + (mismatch == 0 ? "  ← 位精确" : ""));
        if (firstBad >= 0) o.AppendLine("首个不匹配  : 帧 " + firstBad);
        if (miss_reported(sb)) o.Append(sb.ToString());
        return o.ToString();
    }
    static bool miss_reported(StringBuilder sb) { return sb.Length > 0; }
}
'@
Add-Type -TypeDefinition $code -ErrorAction Stop

Write-Host '======= ASIO 位精确比对 =======' -ForegroundColor Cyan
$out = [BpCheck]::Run((Resolve-Path $Dump).Path, (Resolve-Path $Ref).Path, $Shift, $MaxReport)
Write-Host $out
if ($out -match '不匹配样本  : 0') {
    Write-Host '判读：数据位精确 ⇒ 咔哒不在数据里，去查驱动/提交侧。' -ForegroundColor Green
    Write-Host '      试：SP_ASIO_NO_OUTPUT_READY=1 / SP_ASIO_SINGLE_CALLBACK=1'
} else {
    Write-Host '判读：写入路径有错（量化/清零/错位/边界补静音），看上面的位置与形态。' -ForegroundColor Yellow
}
