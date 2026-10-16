# tests/fixtures —— 入库的只读素材夹具

> **与 `sp_test_fixtures/` 的区别（别混）**
> - `sp_test_fixtures/`：判据**运行时自己生成**的临时文件（落在构建树内、`.gitignore` 排除、用完即弃）；
> - `tests/fixtures/`（本目录）：**入库的只读素材**，只用于"判据无法自己生成"的格式 —— 目前就是 **FLAC**（我们没有编码器）。
>
> **生成链**（离线、一次性；**判据运行时不需要任何外部工具**）：
> 我们自己的 WAV（`tests/test_wav_reader.cpp` 的 `WavSpec` + `build_wav()`）
> → 官方 `flac.exe` 压缩 → 入库本目录。

## 编码器身份（属 `../../docs/依赖与实现来源.md` §0 的 **E 类"开发期工具（离线）"**）

| 项 | 值 |
|---|---|
| 工具 | `flac.exe`（Xiph FLAC，Windows **Win64** 构建） |
| 版本 | **1.5.0** |
| SHA-256 | `FF23D9CBC11D18C02F262C3EE455830EA13FBE8D9876249F0BDF101E3AD66709` |
| 来源包 | `res/flac-1.5.0-win.zip`（SHA-256 `53F1500F0D6E7C61379D7FEE50D4A9F7F504C650009506D9BA015530D76C0DDE`），**不入库**（`res/*.zip` 已排除） |
| 许可 | 编解码库 Xiph BSD-like（`COPYING.Xiph`）；程序 LGPL/GPL；文档 FDL —— **仅作离线生成工具**，不进构建、不进产物、不进运行时 |
| 生成命令 | `flac --force --best --verify --silent -o <out.flac> <in.wav>` |
| 运行时依赖 | 与 `libFLAC.dll` 同目录（zip 内自带） |

## 夹具清单

| 夹具 | 大小 | SHA-256 | 来源 WAV（我们生成的） | 用途 |
|---|---|---|---|---|
| `fix_pcm16.flac` | 8,327 B | `C105BBD06BD20F53C052923F2DE2C6809E581F18016F5CCAAA332B68DC93C70E` | `hrp_wav_pcm16_0.wav`（16 位 / 48k / 2ch / 3 帧） | 判据 a（MD5）、解码正确性 |
| `fix_pcm24.flac` | 8,333 B | `2C21DC85AD6C07C37A52ABCD37C80849E1B9B653C751BCC5DC394A1BCDBB9B46` | `hrp_wav_pcm24_1.wav`（24 位 / 48k / 2ch / 3 帧） | **判据 c（24 位对齐）** |
| `fix_ext24.flac` | 8,377 B | `C31D39C02CC452914F03781675B362515150AA912B1643987AC9948CBE50698C` | `hrp_wav_ext_ext_6.wav`（EXTENSIBLE / valid=24 / 48k / 2ch） | 判据 c + EXTENSIBLE 路径 |
| `fix_pcm32.flac` | 8,334 B | `28107AB98EFD3E23D56845B6E6198EDBF1D847481EF9453B0B3C2086E361A41B` | `hrp_wav_pcm32_3.wav`（32 位 / 48k / **1ch** / 5 帧） | 单声道 + 32 位路径 |

对应 WAV 的 SHA-256（用于复现生成链）：
`hrp_wav_pcm16_0.wav` = `5FE0DFF1…`、`hrp_wav_pcm24_1.wav` = `79E248AC…`、
`hrp_wav_ext_ext_6.wav` = `FAE81A57…`、`hrp_wav_pcm32_3.wav` = `522B5C78…`（完整值见提交记录与本节表格来源）。

## 已实测确立的两件事（2026-10-16）

1. **判据 a 的 MD5 对象定义**（**4/4 一致**）：`STREAMINFO` 记录的 MD5 = **"原始 PCM 样本按原位深、小端、交错、有符号"排列的字节流**的 MD5，与 WAV `data` 区（去掉填充字节）逐字节对应。
   对 **16 位 / 24 位 / EXTENSIBLE-24 / 32 位（单声道）都成立** ⇒ 判据 a 的算法不再依赖"查规范原文"，是**实测钉住的**。
   > 注意：这同时说明 **FLAC 内部存的是"裸 24 位样本"**（不是左对齐到 32 位）—— 因此解码器用 `s32` 返回 24 位数据时**必须左对齐**才符合我们的"32 位容器 / 24 位有效"约定；这正是判据 c 要实测的那一条。
2. **WAV 侧的一个真实观察**：我们 `build_wav()` 生成的 24/32 位 WAV 用的是 **format tag 1（legacy PCM）**，`flac.exe` 会警告
   `legacy WAVE file has format type 1 but bits-per-sample=24`（**仍然正确解码**）。真实素材更常见的是 **EXTENSIBLE**（本目录两种形态都有）。
   ⇒ M1 的 WAV 路径必须两种都正确（现有 `tests/test_wav_reader.cpp` 已覆盖）。

## 纪律

- 本目录的文件**只读**：判据不得写入、不得删除（运行时夹具请用 `sp_test_fixtures/`）。
- 新增夹具必须：① 记进上表（含 SHA-256）与生成命令；② 编码器版本写进本文件的"编码器身份"表；③ 说明它支撑哪条判据。
- 夹具必须**小**（KB 级）：大素材留在 `res/`（本地、不入库）。
