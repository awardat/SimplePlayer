# SimplePlayer

**把文件里的样值逐位送进设备；自己只做一件事 —— 用自研的滤波器算法做升频。**

Windows 上的位精确（bit perfect）音频播放器：只播 WAV / FLAC / DSF，输出走 **WASAPI 独占** 或 **ASIO**。

> ⚠ **默认满幅输出（`0 dB` 真旁通）**：独占模式下 Windows 侧音量是否生效并不确定，
> 首次播放前请先把后级（DAC / 前级 / 功放）音量调好。需要软件音量时用 `--gain <dB>`（`0 dB` 不进入增益级）。

## 功能

- **格式**：WAV（16/24/32 位整数）、FLAC（16/24 位）、DSF（DSD64–DSD512 原样播放；ASIO native 或 DoP）
- **输出**：WASAPI 独占 / ASIO；可选输出设备、ASIO 多路输出端口
- **升频（SRC）**：2× / 4× / 8× / 16× / auto —— 自研多相 FIR
- **音量**：`--gain <dB>`；`0 dB` = 真旁通（不进入增益级、样值逐位不变）
- **只读电平表**（不改样值）
- **图形界面**（播放列表 / 曲目信息 / 电平表 / 设备与端口选择）与**命令行**
- **自报**：实际协商的格式、退让原因、是否旁通

明确**不做**：EQ、媒体库、DSD 升频 / PCM↔DSD、染色类处理等（详见文档）。

## 下载

- 发布页：<https://github.com/awardat/SimplePlayer/releases>
- 包内文件：`sp-gui.exe`、`simpleplayer.exe`、`README.md`（使用说明）、`发布说明.md`、`更新内容.md`、`SHA256SUMS.txt`

## 快速开始

- 图形界面：运行 `sp-gui.exe`
- 命令行：`simpleplayer.exe <文件> [选项]`
  - 常用：`--list`、`--device <名字或编号>`、`--wasapi` / `--asio`、`--dop`、`--gain <dB>`、`--resample 2|4|8|16|auto`、`--bits bypass|auto|16|24|32`
  - 完整选项见 [docs/使用说明.md](docs/使用说明.md)

## 构建（Windows，MinGW-w64 g++ + CMake + Ninja）

```powershell
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=RelWithDebInfo
cmake --build build
ctest --test-dir build --output-on-failure
```

- 判据：`build\bin\sp-tests.exe`（222 个用例）
- 开发约定与脚本见 [AGENTS.md](AGENTS.md)、[docs/计划.md](docs/计划.md)

## 文档

- [docs/使用说明.md](docs/使用说明.md) — 使用说明与规格
- [docs/详细说明.md](docs/详细说明.md) — 详细说明：定位、三条不变量、验收口径、里程碑、已知坑
- [docs/计划.md](docs/计划.md) — 执行计划与依据索引
- [docs/测试用例.md](docs/测试用例.md) — 人工测试用例
- [docs/](docs/) — 全部文档

## 许可

[MIT License](LICENSE)