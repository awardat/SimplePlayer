# SimplePlayer

**Windows 上的位精确（bit-perfect）音频播放器。**

SimplePlayer 只专注一件事：**把文件里的样值原封不动地送进声卡**。
它只播 WAV / FLAC / DSF，只走 **WASAPI 独占** 或 **ASIO**；默认路径不经过任何处理级 ——
没有重采样、没有 EQ、没有增益乘法。需要升频时，用自研的多相 FIR 滤波器做 2×–16× 升采样。
提供图形界面与命令行工具，并把设备协商、位深/有效位、升频与播放状态完整地自报出来。

> ⚠ **默认满幅输出（`0 dB` 真旁通）**：独占模式下 Windows 侧音量是否生效并不确定，
> 首次播放前请先把后级（DAC / 前级 / 功放）音量调好；需要软件音量时用 `--gain <dB>`
> （`0 dB` = 不进入增益级，样值逐位不变）。

## 亮点

- **位精确是可验证的判据，不是一句宣传**：默认路径不进入任何处理级；
  `SP_DUMP_PCM` 转储**真正送进设备的字节**，与源（解码后的样值）逐字节对照。
  实测：16 位 WAV 逐字节相同、24 位走 `32 容器 + 24 有效`（左移 8 位）逐样本相同；WASAPI 与 ASIO 两条路都有判据。
- **真旁通**：音量 `0 dB`、SRC 与源率相同时，**不进入那一级**（不做运算、不引入延迟）——
  不是 `×1.0`，也不是系数为 delta 的 FIR；旁通状态有单元判据与端到端转储双重覆盖。
- **双输出通路**：**WASAPI 独占** 与 **ASIO**（PCM + DSD 原样直送）；支持多路 ASIO 设备的**输出端口选择**
  （如 Analog 3-4 / S/PDIF / Phones）。
- **DSD 原样播放**：`.dsf` 走 **ASIO native**（按驱动采样类型逐字节映射）或 **DoP**
  （24 位字 = 8 位标记 + 16 位载荷，标记 `0x05/0xFA` 交替）。不做 PCM↔DSD 或 DSD 升频。
- **自研 SRC 升频**：2× / 4× / 8× / 16× / auto，多相 FIR（默认 taps_per_phase 160、阻带 −160 dB、
  double 内部精度、整数比走精确多相）；规格由我们定义，每档指标都有实测记录。
- **不静默降级**：设备不接受请求的格式就明确失败；协商退让（容器 / 有效位 / 采样率）逐级说明原因。
- **位深档位齐全**：旁通 / auto / 16 / 24 / 32 / **24 in 32**（32 位容器 + 24 位有效、左对齐补零，
  适配只收 4 字节对齐容器的设备）。
- **采样率切换更稳**：ASIO 切率前先预热会话并等硬件内部时钟锁定（约 3 秒），避免开流后断流或噼啪。
- **只读电平表**：增益之后的峰值测量，两根柱 + 峰值保持，不改一个样值（DSD 不测）。
- **GUI 只是壳**：图形界面（播放列表 / 曲目信息 / 电平表 / 设备与端口选择）调用同一套后端；
  界面里显示的协商结果与实际播放走的是同一条路。命令行工具支持全部功能。
- **工程纪律**：222 个自包含单元用例（另含链路上各阶段的判据）、`ctest` 1/1、零编译警告；
  每条新判据都做过"装回缺陷必须失败"的验证。

## 支持范围

| 类别 | 支持 |
|---|---|
| 格式 | **WAV**（16 / 24 / 32 位整数 PCM）、**FLAC**（16 / 24 位，内建流 MD5 校验）、**DSF**（DSD64–DSD512） |
| 输出 | **WASAPI 独占**、**ASIO**（PCM + DSD native / DoP） |
| 升频 | 2× / 4× / 8× / 16× / auto（自研多相 FIR；旁通 = 不进入） |
| 音量 | `--gain <dB>`（0 dB = 真旁通）；只读电平表 |
| 平台 | Windows（WASAPI / ASIO） |

**明确不做**（不是"还没做"）：EQ、耳机曲线校准、CD/cue/ISO、SACD 抓轨、媒体库、遥控、i18n、
滤波器"口味"选择、任何染色（暖声 / 谐波）；DSD 升频、PCM↔DSD 转换、DFF/ISO/DST；
ASIO 采样类型 40（NER8）—— 语义不明，明确拒绝。

## 下载

- 发布页：<https://github.com/awardat/SimplePlayer/releases>
- 包内文件：`sp-gui.exe`、`simpleplayer.exe`、`README.md`（使用说明与规格）、`发布说明.md`、`更新内容.md`、`SHA256SUMS.txt`

## 快速开始

**图形界面**：运行 `sp-gui.exe`，双击或拖入文件/文件夹建立播放列表；上方选设备与位深/升频档位，右上调音量并看电平表。

**命令行**：

```powershell
simpleplayer.exe "曲目.flac" --wasapi          # WASAPI 独占
simpleplayer.exe "曲目.dsf" --asio --dop       # DSD 走 DoP
simpleplayer.exe "曲目.flac" --resample 8 --gain -6
simpleplayer.exe --list                        # 列出输出设备与独占格式能力
```

常用选项：`--list`、`--device <名字或编号>`、`--wasapi` / `--asio`、`--asio-port <序号或名字>`、
`--dop`、`--gain <dB>`、`--resample 2|4|8|16|auto`、`--bits bypass|auto|16|24|32`、
`--seconds <N>`、`--device-timeout-ms <N>`。完整选项与行为见 [docs/使用说明.md](docs/使用说明.md)。

## 构建

环境：Windows + MinGW-w64 g++（实测 16.2.0）+ CMake + Ninja；RelWithDebInfo。

```powershell
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=RelWithDebInfo
cmake --build build
ctest --test-dir build --output-on-failure
.\build\bin\sp-tests.exe        # 222 个用例，期望 0 失败
```

## 文档

- [docs/使用说明.md](docs/使用说明.md) — 使用说明与规格（包内 README 的来源）
- [docs/详细说明.md](docs/详细说明.md) — 详细说明：定位、三条不变量、验收口径、里程碑、**已知坑**（原 README 的详细部分）
- [docs/计划.md](docs/计划.md) — 执行计划与依据索引
- [docs/测试用例.md](docs/测试用例.md) — 人工测试用例
- [docs/](docs/) — 全部文档

## 许可

[MIT License](LICENSE) © 2026 ZhangCheng