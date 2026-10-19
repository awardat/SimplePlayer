# HQPlayer Desktop 6 逆向分析报告（侧重音频算法）

> **来源**：旧仓库 `..\HRPlayer\reports\HQPlayer6Desktop-REA-逆向分析报告.md`（上一方案 HRPlayer 的研究记录）。
> **搬入日期**：2026-10-19；**搬入清单**见 [`依据-旧仓库结论.md`](依据-旧仓库结论.md) §8。
> **为什么搬**：**"为什么不能复刻 HQPlayer 的滤波器"的证据存档** —— 报告尽职地找到了系数表，但结论是"**具体系数与滤波器阶数未读取**"（在数据段，需进一步 dump）。这正是本项目取消"滤波器菜单/口味"那条决定的原始依据（`AGENTS.md` §1）。
> **阅读注意**：★ 这是**证据，不是实施方案**。本项目**已明确不做**滤波器菜单/口味（理由：系数不可观察 ⇒ 复刻不可验收）。报告里那些实现细节（overlap-save、AVX2 FMA、实倒谱求最小相位等）**只作参考**，我们 M3 的 SRC 是**自定规格 + 实测**，不去追与它位等价。
> **状态**：**归档**。这是历史记录，**不是队列** —— 不含本仓库的待做项、不排期。
> **原文**：除本抬头外未改动内容。

---

- **分析目标**：`D:\code\HRPlayer\res\HQPlayer6Desktop-setup-611`
- **主分析对象**：`HQPlayer6Desktop.exe`（14,726,432 字节）
  - SHA-256：`64059b61c6a5c4ac0ab061deb39490dc5b1dab9c26abbef15d49b6a8eb832688`
  - 格式：PE32+ / x86-64
- **分析工具**：REA 6.4.0，provider `ida`（IDA Pro 9.3 idalib 无头 + Hex-Rays 9.3.0.260213），模式 `database-supervisor`
- **参考对照**：Ghidra 12.1.4 已配置但本报告结论均出自 IDA provider（每次操作返回 Evidence ID）
- **报告性质**：静态分析。**未执行目标程序**；所有"实现"结论均为反编译/符号/常量级观察或标注清楚的推断。

---

## 0. 结论速览

HQPlayer Desktop 6 是一个**自研 DSP 引擎 + 第三方编解码 + Qt 界面**的音频播放/处理软件，作者署名 **Jussi Laako / Signalyst**（`ReadCD.dll` 版本信息）。

关键结论：

1. **音频算法全部位于 `HQPlayer6Desktop.exe` 内部**，不在任何独立 DSP DLL 中。`double128Proj.dll`（四倍精度浮点）与 `SGLW64.dll`（SG-Lock 加密狗）是第三方组件，`qml/` 下 1381 个文件全部是 Qt 自带模块 —— 界面是 **Qt Widgets**，不是 QML 应用。
2. 主程序内嵌 **CUDA fatbin**，把 4 个 GPU 计算内核（FIR、多相、复乘、闭环插值）的源码文件名与 C++ 修饰名直接暴露出来：`FIRCuda.cu`、`PolyphaseCuda.cu`、`FilterCuda.cu`、`ClosedInterpolatorCuda.cu`。
3. 内部计算是**双精度（double）**，输出前才转 float；噪声整形/调制器噪声源是自建 PRNG（LCG + xorshift + Marsaglia MWC 混合）。
4. 卷积明确写着 **overlap-save**（重叠保留法 FFT 卷积）；多相重采样核心使用 **AVX2 FMA 四点累加**，并对半带滤波器走"只取中心抽头"的免算路径。
5. 最小相位 FIR 用的是**实倒谱 + Hilbert 变换**的经典做法（详见 §6.3）。
6. 调制器（SDM/DSD）有 **20+ 个独立核函数**按类型编号分派，系数表按输出采样率分成两档。

---

## 1. 方法与证据等级

| 项 | 值 |
|---|---|
| REA 版本 / 技能版本 | 6.4.0 / 39（aligned） |
| Provider | `ida`，adapter version 1，compatibility profile `database-supervisor` |
| 引擎 | IDA Pro 9.3（`9.3.26.0213`），idalib `(9,3,260213)`，Hex-Rays 9.3.0.260213 |
| 数据库 | 会话私有 IDB，`auto_analysis_ready=true`，`hexrays_ready=true`，strings cache 18,692 条 |
| 目标副本 | REA 私有工作区（原文件只读，未被修改） |

**证据等级约定**（本报告统一使用）：
- **[观察]** — 来自 REA/IDA 的直接输出（反编译文本、断言字符串、xref、导入表、RTTI）。
- **[推断]** — 由常量、算术关系或命名约定推出的结论，已标注。
- **[未知]** — 未观察到，或本报告未覆盖。

**局限**（REA 对 IDA provider 的固定限制，逐字保留其含义）：
- IDA adapter **不提供**完整函数体范围、类型化引用边、CFG、被引用数据、源码局部变量、注释种类、数据库修订号。因此"空的不支持字段"表示**未知**，不等于"未观察到"。
- 结果描述的是**当前 IDA 数据库**，不能证明数据库未被修改；实时结果不从快照重放。
- 本 adapter 不覆盖：`binary_overview`、全量符号清单、修改类操作、调试、任意 Python 转发、GUI 导航。
- 现代（database-supervisor）档**不支持**直接调用者（`procedure_callers` 不可用），原因是上游只报告 code/data 引用而不证明调用边。

---

## 2. 目标身份与目录构成

目录共 **1621 个文件 / 656 MB**。文件类型分布：`.png` 804、`.qml` 513、`.dll` 132、`.pak` 57、`.qmltypes` 35、`.qm` 33、`.exe` 4。

| 文件 | 大小 | 说明 |
|---|---|---|
| `HQPlayer6Desktop.exe` | 14.0 MB | **主程序，DSP 引擎所在** |
| `HQPlayer6Client.exe` | 9.4 MB | 客户端 |
| `hqp6-control.exe` | 2.4 MB | 控制程序（FileVer 4.1.1.0） |
| `cufft64_12.dll` | 221.8 MB | NVIDIA cuFFT 12（FFT 库） |
| `Qt6WebEngineCore.dll` | 194.1 MB | Qt WebEngine |
| `double128Proj.dll` | 643 KB | **第三方**：`Computations & Graphics, Inc.`，产品名 "128-bit floating point type (quad precision)" [观察] |
| `SGLW64.dll` | 90 KB | **第三方**：`SG Intec Ltd & Co. KG`，"SG-Lock Library for XP64/VISTA64"（软件保护/加密狗）[观察] |
| `ReadCD.dll` | 104 KB | `Signalyst HQPlayer` / **`Jussi Laako / Signalyst`**（作者身份证据）[观察] |
| `FLAC.dll` / `libmp3lame.dll` / `mpg123.dll` / `wavpackdll.dll` / `ogg.dll` | — | 编解码库 |
| `libmicrohttpd.dll` | 210 KB | 内嵌 HTTP 服务 |
| `libomp.dll` | 757 KB | OpenMP 运行时 |
| `hqplayer6desktop-manual.pdf` | 5.1 MB | 官方手册（本报告未使用其内容） |

**版本字符串** [观察]：字符串表中同时存在 `6.1.1` 与 `6.2.4`，以及 `qt_version_tag_6_12`（→ Qt 6.12）。目录名 `...611` 与 `6.1.1` 一致，但**本报告不主张已确证产品版本号**（未定位到版本字符串的代码引用点）。

---

## 3. 技术栈（导入表证据）

`HQPlayer6Desktop.exe` 的导入 DLL 清单 [观察]：

```
nvcuda.dll  nvcudart_hybrid64.dll  cufft64_12.dll     ← GPU 计算
libomp.dll                                            ← OpenMP
double128Proj.dll                                     ← 四倍精度浮点
SGLW64.dll                                            ← 加密狗
AVRT.dll                                              ← WASAPI 专业音频线程
WINMM.dll                                             ← 传统多媒体音频
qwave.dll                                             ← 网络 QoS（NAA 实时流）
libmicrohttpd.dll                                     ← 内嵌 HTTP
ReadCD.dll  FLAC.dll  libmp3lame.DLL  mpg123.dll  wavpackdll.dll
hid.dll                                               ← USB HID（硬件音量/遥控）
SETUPAPI.dll  NETAPI32.dll  IPHLPAPI.DLL  WS2_32.dll
Qt6Core/Gui/Widgets/Network/Charts.dll                 ← 界面（Widgets 路线）
```

另有 `Botan` 与 BoringSSL 两套 TLS/密码学实现并存 [观察]（大量 `Botan::*` RTTI 与 BoringSSL 握手字符串），对应 `clSocketTLS::tls_verify_cert_chain()`。

---

## 4. 软件架构（`cl*` 自研类库）

从 RTTI（`.?AVclXxx@@`）与断言字符串可重建出以下分层 [观察]：

**DSP 层（核心）**
`clDSPOp`（DSP 核心/滤波设计）、`clProcessorSet`、`clTransformS` / `clTransformST<T>`（变换）、`clDelayLine`、`clReBufferT`、`clItemBuffer`、`clSyncBuffer`

**重采样 / 过采样**
`clInterpolator`（基类：`SetRatio` / `SetType` / `Process`）、`clReSampler`、`clRecInterpolator`、`clRecDecimator`、`clFFTInterpolator`、`clFFTDecimator`、`clFIRDecimator`、`clClosedInterpolator`

**多相滤波器族**
`clPolyphase`、`clPolyphaseExt`、`clPolyphaseGauss`、`clPolyphaseHalfBand`、`clPolyphaseMQA`、`clPolyphaseOcta`、`clPolyphaseXtr`

**卷积 / IIR**
`clFilter`、`clCombFilter`、`clIIRT`、`clMatrixPluginConvolution`、`clMatrixPluginIIR`

**SDM / DSD**
`clDeltaSigma`、`clDeltaSigmaModulator`、`clHQPlayerDeltaSigma`、`clDSD`、`clDSDIFF`（含 `Form`/`Prop`/`Vers`/`Data` chunk）、`clDSF`、`clReadDSD`

**抖动 / 电平**
`clDither`、`clLimiter`、`clLimiterRamp`、`clRamp<T>`、`clMeterThread`、`clMeterServerThread`

**音频 I/O**
`clAudioEngine`、`clWinEngine`、`clWinMiniEngine`、`clASIOEngine`、`clXASIOEngine`、`clNullEngine`、`clComboEngine`、`clNetEngine`、`clNoiseTransport`、`clAudioTransport`

**编解码 / 容器**
`clReadAudio`、`clReadFLAC/WAV/WV/MP3/RAW/CD/DSD`、`clWriteFLAC/MP3/WV`、`clWaveIO`（`clWaveChunk`/`Format`/`Data`/`Main`）、`clWavpackStream`、`clID3tag`/`frame`/`frame2`/`frame3`、`clFileIO`、`clStreamReader`（`File`/`HTTP`）

**网络 / 控制**
`clWebServer`、`clControlThread`、`clControlServerThread`、`clUPnP*`（`Renderer`/`Control`/`EventSubscriber`/`NotifyThread`/`SearchResponder`/`HTTPClient`/`Worker`）、`clSocket*`（`TLS`/`Op`/`AddrIPv4`/`AddrIPv6`/`AddrDualStack`/`AddrDetect`）

**UI（Qt Widgets）**
`clMainWindow`、`clDialogAbout`、`clDialogSettings`、`clDialogChannelBalance`、`clDialogComboEdit`、`clDialogConvolution`、`clDialogLog`、`clDialogMatrix`、`clDialogPaths`、`clDialogProgress`

**基础设施**
`clThread`、`clThreadPool`、`clMutex`、`clSemaphore`、`clQueue`、`clSyncQueue`、`clAlloc`/`clAllocT`/`clAlignedAlloc`/`clDSPAlloc`/`clCudaAlloc`/`clWeakCudaAlloc`、`clString`、`clXmlElement`、`clDateTime`、`clEnvironment`、`clLibrary`、`clDirEntry`、`clPlaylist`、`clScanThread`

**GPU 镜像类**：`clPolyphaseCuda`、`clFIRCuda`、`clFilterCuda`、`clClosedInterpolatorCuda`（与 CPU 类同名，Cuda 后缀）

---

## 5. 音频算法详解（重点）

### 5.1 重采样 / 过采样总览

| 观察 | 证据 |
|---|---|
| 插值/抽取统一由 `clReSampler::Interpolate()` / `Decimate()` 实现 | 断言串 `clReSampler::Interpolate(): lDstIdx > lDestLen` 等 |
| 滤波器组按 **L 个相位**索引，并有"LP"变体 | `clReSampler::GetFilt(): ni >= L`、`GetFilt(): ni < 0`、`GetFiltLP(): P > 1` |
| 采样率比值通过 **LCM** 化为整数比 | `clDSPOp::SmallestCommonMultiple()`（含 `maximum factor exceeded` 溢出保护） |
| `clInterpolator` 是带类型分派的基类 | `clInterpolator::SetType(): unknown type`、`SetRatio(): incorrect ratio`、`Process(): destination too short` |
| 存在三族插值器：递归 / FFT / FIR | `clRecInterpolator::Put()`、`clFFTInterpolator::Put()`、`clFIRDecimator::Get()` 各自的初始化断言 |
| 变体滤波器各自初始化校验 | `clPolyphaseExt::Initialize(): unknown filter`、`clPolyphaseOcta/MQA::Initialize(): decimation` |

**[推断]** `SmallestCommonMultiple` + "L 相位" 组合表明：任意输入/输出采样率首先被约化为整数上/下采样比（L/M），再用 L 相多相滤波器组完成，这正是 HQPlayer 系列"任意比率转换"的实现骨架。

### 5.2 多相滤波器组核心（clPolyphase::Interpolate）

**证据**：`ev_731a1f657ac5bac63c02987a45db65ec9e7362abf57ed99bc371224ac680621e`（providereverse 伪代码，`sub_1403B2A20`，0x474 字节）

反编译还原的流程 [观察]：

1. **分配双精度环形延迟线**：`8 * (srcLen + *(a1+132))` 字节，其中 `*(a1+132)` = 滤波器半长（taps/2）。
2. 先**拷贝历史**（vtable +1136）再把本次输入**追加**上去（vtable +1920）。
3. **相位累加循环**：
   - `phase = *(a1+152)`；当 `phase >= *(a1+140)` 时环形指针前进 8 字节（一个 double）并递减剩余输入计数，然后 `phase -= *(a1+140)`。
   - **子滤波器索引**：`idx = phase % *(a1+136)`（`*(a1+136)` = 相位总数 L），系数指针 `coef = *(*(a1+176) + 8*idx)` —— 即**每相位一张系数表**。
   - **相位步进**：`phase += *(a1+144)`。
   - **特殊分支**：若标志 `*(a1+65)==1` 且 `idx == *(a1+148)`，则 `coef = 0`。
4. **卷积**（每个输出样本）：
   - `coef != 0`：对 `taps = *(a1+132)` 长度做点积，**AVX2 FMA 实现**：
     `vfmadd231pd ymm0..ymm3`（4 路 256 位 = 16 个 double 并行），循环步进 128 字节，最后 `vaddpd` 树形归约 + `vextractf128` + `vshufpd` 水平相加。
   - `coef == 0`：**完全跳过点积**，直接 `out = data[(int)taps/2]` —— 即**只取中心抽头**。
5. **输出转换**：`vcvtsd2ss` → 以 **float** 写出（`*(r12 + 4*idx)`）。**[观察]** 即内部 double、外部 float。
6. **批量/向量化路径**：若 `*(a1+66)==1` 且已产出样本数 ≥ `*(a1+68)`，则构造 **40 字节描述符记录** `{coefPtr, dataPtr, 0, startIdx, endIdx, taps}` 数组，调用 `sub_1403014E0(this, count, descArray)` 做统一派发（分片/并行/CUDA 的统一入口）[观察+推断]。

**[推断]** 第 3、4 步中"coef==0 只取中心抽头"是**半带滤波器（half-band）**的典型免算优化：半带滤波器约一半系数为 0，对应相位无需乘加。这与类清单中 `clPolyphaseHalfBand`、以及 UI 中的 "halfband poly sinc" 系列完全对应。

### 5.3 FIR 滤波器设计（clDSPOp）

**FIR 设计有 6 个同规模实现** `sub_1402C8290`(0x4fe)、`sub_1402C8870`(0x5fd)、`sub_1402CB590`(0x4cc)、`sub_1402CBB40`(0x5bb)、`sub_1402CC250`(0x4cf)、`sub_1402CC800`(0x5be)，它们都引用同一条断言 `clDSPOp::FIRDesign(): lTaps <= 0`。
**证据**：`ev_f41acf212081bea364286144cf61b41e1c8e41ab30685e3beb9b5e4880c3185e`（xrefs）
**[推断]** 6 个等规模实现对应 6 种设计核（例如不同窗函数/不同相位类型配对），单一入口 `clDSPOp::FIRDesign()` 按参数选择。

#### 最小相位设计 `clDSPOp::FIRDesignMinimumPhase`

**证据**：xref → `ev_22bbdb16ccfdefc3033327aad03de832f444dd691b1111f835fe934766fa8bf9`（定位到 `sub_1402C8FC0`，0xCCD）；伪代码 → `ev_ecfb403facd3947f32bcba1583efe0a004eb050bf131453965a9f32dc51c2469`

反编译还原 [观察]：

1. **FFT 长度**：`v20 = 32`，随后在 `a1[30] >= 2` 时循环 `v20 *= 2; v21 >>= 1` —— 即取 **≥ 抽头数的 2 的幂**。
2. **缓冲区**：`8*v20` (double)、`8*(v20|1)`、`16*(v20/2 + 1)`（复数交错）；经 `clAlignedAlloc`（64 字节对齐）与 `clDSPAlloc`。
3. **正变换**：通过 vtable 偏移 880 / 1136 / 4248 调用实↔复变换（自定义 FFT 接口）。
4. **对数幅度 + 门限**：
   `mag = sqrt(re² + im²)`（`vsqrtpd`）→ 与常量 `cs:qword_140A4BC18` 比较（**小量门限**，置零保护）→ `log()`（`refs` 中确有 `log`/`exp`/`cos`/`sin`）。
5. **实倒谱构造**：把前半的 log 幅度 **×2**（`vaddpd ymm1, ymm1, ymm1`），后半**清零**（`vmovupd ... ymm0(xmm0=0)`）。
6. **最小相位谱重建**：对复数项做 `exp(x)*cos(θ)`、`exp(x)*sin(θ)` —— 由倒谱经 **Hilbert 关系**得到最小相位谱的实/虚部。
7. **逆变换**（vtable 4280 → 4144 → 376 → 3152）。
8. **峰值/中心搜索**：先线性扫描求最大值位置（`vucomisd` + `vmaxsd` 链，8 路展开），失败则抛 `center not found`；再向两侧找下降沿，失败抛 `begin not found` / `end not found`。
9. **门限表**：`_RDX = &unk_140A53710`，索引 `v229 < 1025` 取阈值，`vmovddup` 复制，`vandpd` 取绝对值后 `vucomisd` 比较 —— 即**按抽头数（≤1024 / >1024）选择不同的边沿判定阈值** [推断]。
10. **环绕裁剪**：以中心 `v185` 起、按 `(i+1) % v20` 环绕拷贝到输出缓冲（长度 `v211`），随后释放临时缓冲（`VirtualUnlock`/`VirtualFree`/`_aligned_free`）。

**[推断]** 这是标准的**实倒谱法最小相位 FIR 设计**（log-magnitude → 对称化 → 指数化 + Hilbert 相位 → IFFT → 定位主瓣并裁剪），与 UI 选项 "minimum phase"、"min phase poly sinc"、"MinPhaseFIR" 直接对应。

### 5.4 卷积：重叠保留法 FFT 卷积

| 观察 | 证据 |
|---|---|
| 字符串 **`Convolution engine: overlap-save`** @ `0x140aebf77` | REA `search_strings` 证据 `ev_350e97ccafefdb6273e0f62b18551d3132cb35726b2692f4dfe9076c2d6c6fb7` |
| FFT 域逐点运算内核（CUDA）：`CplxMulDouble/CplxMulFloat/ScaleDouble/ScaleFloat/AddDouble/AddFloat` | fatbin 修饰名 `.nv..._13_FilterCuda_cu_...` |
| 卷积参数对话框 `clDialogConvolution`（`accepted`/`realize`/`checkWaveFile`）、`clHQPlayerEngine::ReInitConvolution()` | 断言/槽名 |
| 卷积脉冲响应可从 **WAV/TXT** 载入 | UI 过滤串 `Filter files (*.wav *.txt);;Wave files (*.wav);;Text files (*.txt)` |
| 参数 EQ 可转为卷积 EQ（最小相位 ↔ 线性相位） | 提示串：`Convert parametric EQ to convolution EQ.` / `Greyed: keep minimum phase` / `Checked: convert to linear phase` |

**[推断]** 卷积引擎 = FFT 分块 + overlap-save，逐点复数乘/加/缩放；当 CUDA 卸载启用时这些逐点运算在 GPU 上执行（见 §5.8），cuFFT（`cufft64_12.dll`）提供变换。

### 5.5 闭环插值器（closed form）

- 类：`clClosedInterpolator`（CPU）、`clClosedInterpolatorCuda`（GPU）。
- 断言：`clClosedInterpolator::Initialize(): internal state error`；GPU 侧另有 `clClosedInterpolatorCuda::Initialize(): CUDA init error` 与 `: float not supported` —— **[观察]** 该 GPU 实现**只支持 double**（float 明确不支持）。
- GPU 内核符号：`ClosedInterpolatorCuda.cu` 中的 `AddMul(double*, double const*, double, long)` 与 `VecMul(double*, double const*, long)` —— **[推断]** 内核只做"向量乘 + 乘加"，插值系数在主机侧预算。
- UI 对应选项：`Filter: closed form (fast)` / `(normal)` / `(1M taps)`。

### 5.6 SDM / DSD 调制器（clDeltaSigmaModulator::Initialize）

**证据**：xref → `ev_46692a01bee4fa46392f8796141a0c19d084f291860a9b45af57ea785e976585`（定位 `sub_140336610`，0xE6E）；伪代码 → `ev_604fb82c29ac0a03c76a8559bde420a4e5f481c219482b1df67f33fced3a048d`

签名推断为 `(this, 输出采样率 a2, 调制器类型 a3, 种子 a4)`。还原要点 [观察]：

**(a) 速率倍率**
```
v13 = 1;
if ((unsigned)(a2 + 2822399) >= 0x5621FF) v13 = a2 / 2822400;
```
`2822400 = 44100 × 64` = **DSD64** 的比特率。**[推断]** `v13` 即"DSD64 的倍数"（DSD64→1、DSD128→2、DSD256→4…）。

**(b) 阶数/规模**
```
*(this+28)  = 28 * v13 ;   随后可能 >>= 2 (a3==8||26) 或 >>= 3 (a3==25||27)
*(this+59)  = 4  * v13
*(this+60)  = 24 * v13
```
**[推断]** 以 28 为基数的结构体尺寸随 DSD 倍率缩放，并按调制器族做 1/4、1/8 缩减。

**(c) 双精度常数（IEEE-754 位模式精确）**

| a3 条件 | `*(this+58)` | 常数位模式 | 数值 |
|---|---|---|---|
| `a3 == 26 \|\| a3 == 8` | 4 | `0x3FD0000000000000` | **0.25** |
| `(a3 & 0xFFFFFFFD) == 0x19`（即 25 或 27） | 8 | `0x3FC0000000000000` | **0.125** |
| 其它 | 1 | `0x3FF0000000000000` | **1.0** |

**[推断]** 该字段与"4B/8B"命名（`AHM5EC4B`/`AHM5EC8B`/`AHM7EC4B`/`AHM7EC8B`）对应：4 档用 1/4、8 档用 1/8 的缩放/沉降常数，其余为 1。这是**关联推断，未逐一对齐 a3 编号到 UI 名称**。

**(d) 输出位模式表与直流平衡**
用 `0xA00000000000000 >> k` 与 `0xAA00000000000000 >> k` 逐字节展开填充一张表，同时累加：
```
*(this+294) += byte_140A63BB0[新字节] - byte_140A63BB0[旧字节];
```
**[推断]** `byte_140A63BB0` 是 256 项的**按位计数表**；该累计量用于跟踪输出比特流的净电平以做**直流/位平衡**（`0xA0`/`0xAA` 是 4B/8B 编码的填充模板）。

**(e) 核函数分派（大 switch on a3）**
案例 0–7 与 8–35 分组，把**不同的处理核函数指针**写入 `this+284/285/286/287/288/289`。出现的核函数（部分）：
`sub_140337C30`、`sub_140338140`、`sub_140338340`、`sub_140338570`、`sub_140338750`、`sub_140338950`、`sub_140339E40`、`sub_14033B680`、`sub_14033C130`、`sub_14033BE50`、`sub_14033A580`、`sub_14033A7D0`、`sub_14033AA70`、`sub_14033AE50`、`sub_14033B070`、`sub_14033B2E0`、`sub_14033A0D0`、`sub_14033A300`、`sub_140338F80`、`sub_140339160`、`sub_140339390`、`sub_140339700`、`sub_1403398D0`、`sub_140339AE0`、`sub_14033CBB0`、`sub_14033C980`、`sub_14033D060`、`sub_14033CDE0`、`sub_140337E00`、`sub_140337F80`、`sub_140338B70`、`sub_140338D50`、`sub_14033B8F0`、`sub_14033BB80`、`sub_14033C6F0`、`sub_14033C410`。
**[观察]** 共 **20+ 个独立调制核**，与功能面的调制器清单规模一致。

**(f) 系数表按采样率分档**
多处出现 `if (a2 < 10240000) 用表A else 用表B`：
`unk_140A63A20` ↔ `unk_140A63D90`、`unk_140A63B20` ↔ `unk_140A63B40`、`unk_140A633C0`、`unk_140A633D0`、`unk_140A63390`/`98`/`A0`/`A8`/`B0`。
**[推断]** 阈值 `10240000`（≈10.24 MHz）把 DSD 输出率分为两档，分别使用不同的噪声整形/调制系数表（对应 UI 中的 "512+fs" 后缀一族）。

**(g) 缓冲区尺寸**
`*(this+51) = 某值 / *(this+58) + 1`（当标志位 `this[168]==1`），随后按该尺寸 `operator new(8*n)` 分配 —— **[推断]** 与 (c) 的 4/8/1 因子配合完成多相/多级的缓冲划分。

**(h) 噪声发生器（关键）**
初始化末尾构造 **两个 256 字节状态**（`sub_140466980(&this[1672], buf256, 256)` 与 `sub_140466980(&this[1960], buf256, 256)`），每个状态的 64 个 DWORD 由三种经典 PRNG 混合生成：
- `69069 * x + 12345` → **Marsaglia LCG**
- `x ^ (x << 13) ^ (x >> 17) ^ (32 * …)` → **xorshift**
- `698769069 * x + c % 0x29A65EAD` → **Marsaglia 乘进位（MWC）**，其中 `0x29A65EAD = 698769069` 恰等于乘数 [观察]

种子来源：入参 `a4` 异或上若干常量后，再用 `time64(NULL)` 混入时间。**[推断]** 这是 SDM 的**抖动/噪声源**，双状态对应双通道或双级调制。

### 5.7 抖动与噪声整形（clDither / clLimiter）

| 观察 | 证据 |
|---|---|
| 噪声整形阶数选项：**1、4、5、9、15 阶**，含 **"15th order linear noise shaping"** | UI 串 @ `0x140aea512`/`aea52a`/`aea542`/`aea55a`/`aea572` |
| `clDither::GenNoise(): BUG!` @ `0x140b0ac3e` | 断言串 |
| 选项键：`active_shaper` / `GetShapers` / `ShapersItem` / `invalid shaper` | UI/配置串 |
| 电平控制三件套：`clLimiter`、`clLimiterRamp`、`clRamp<T>`（RTTI `.?AV?$clRamp@N@@`） | 断言 `SetSize(): lNewSize <= 0`、`Process(): lCount < 0` |
| 音量相关配置：`volume_min`/`volume_max`/`volume_limit`/`volume_hw`/`volume_scaler`/`volume_step` | 配置串 |
| 音量提示：**`Enabling DirectSDM disables volume control!`** | 提示串 |

**[推断]** 抖动噪声由 `clDither::GenNoise()` 产生（其 PRNG 与 §5.6(h) 同一族构造），噪声整形器按阶（1/4/5/9/15）实现；输出侧串 `clLimiter` → `clLimiterRamp` → `clRamp` 构成"限幅 + 斜坡平滑"，用于音量变化时的无爆音处理。

### 5.8 GPU 卸载（CUDA）

**编译期证据**：主程序内嵌 4 个 CUDA 模块，fatbin 元数据把源文件名、哈希与 C++ 修饰名全部保留 [观察]：

| 源文件 | 内核（修饰名） | 语义 |
|---|---|---|
| `PolyphaseCuda.cu` | `clPolyphase::MulAccDouble(double***, clPolyphase::_item const*, long, long)`<br>`clPolyphase::MulAccFloat(float***, ...)` | 多相滤波乘累加 |
| `FIRCuda.cu` | `MulAccDoubleFIR(double*, double const*, double const*, long, long)`<br>`MulAccFloatFIR(...)` | FIR 乘累加 |
| `FilterCuda.cu` | `CplxMulDouble(double2*, double2 const*, double, long)`<br>`CplxMulFloat(...)`、`ScaleDouble/Float`、`AddDouble/Float` | FFT 域复数逐点运算 |
| `ClosedInterpolatorCuda.cu` | `AddMul(double*, double const*, double, long)`<br>`VecMul(double*, double const*, long)` | 闭环插值向量运算 |

**运行期证据**：`clFilterCuda::Put(): unsupported convolution type`、`clFilterCuda::Init(): cudaMalloc` / `CUDA init error 2`、`clPolyphaseCuda::CheckBufSizes(): cudaMalloc`、`clFIRCuda::CheckBufSizes(): init and proc size mismatch`（xref → `sub_1409B3230`，`ev_5fb17fccd0147feb508a985976ed20c24e10fec37978bcfdb4c3f22e135e1c05`）。
**内存管理**：`clCudaAlloc` 与 `clWeakCudaAlloc` 两种分配器（**[推断]** 强/弱引用以复用 GPU 缓冲）。
**UI 语义**（提示串，逐字）：`Offload part of the processing to nVidia GPU.` / `Greyed: convolution only` / `Checked: all`；另有 `CUDA offload: convolution`。
**[观察+推断]** 卸载粒度两档：**仅卷积** 或 **全部**；后者覆盖面包括多相重采样、FIR 与闭环插值。

### 5.9 精度与线程模型

| 观察 | 证据 |
|---|---|
| 内部计算 double，输出 float | §5.2 步骤 5（`vcvtsd2ss` + `4*idx` 写出） |
| 大量 AVX2 FMA 双精度内核 | `vfmadd231pd` / `vfmadd231sd` / `vmaxsd` / `vsqrtpd`（多轮反编译） |
| 四倍精度库 | 导入 `double128Proj.dll`；RTTI `clTransformST<double128@cgiDouble128NS>` —— **[观察]** 变换类被**实例化为四倍精度** |
| 自定义线程池 | `clThreadPool::ThreadPoolCreate()`，上限校验 `lThreads <= 0 \|\| lThreads > 4096`，`CreateThread()`/`CloseHandle()` |
| 同时使用 OpenMP | 导入 `libomp.dll`；字符串含 `OMP_NUM_THREADS`、`OMP_PLACES`、`OMP_WAIT_POLICY`、`OMP_MAX_ACTIVE_LEVELS` |
| 专业音频线程优先级 | `clHQPlayerDeltaSigma::ThreadPoolInitThread(): AvSetMmThreadCharacteristics()`、`clDSPOp::ThreadPoolInitThread()` |
| 变换类同样有线程池初始化 | `clTransformS::ThreadPoolInitThread()` |

**[推断]** 双线程体系：DSP 内部自建 `clThreadPool`（可至 4096 线程）承担分块并行，`libomp` 供链接进来的第三方/OpenMP 代码使用；SDM 与 DSP 的工作线程通过 `AvSetMmThreadCharacteristics` 提升为 MMCSS 专业音频优先级，以降低抖动。

---

## 6. 功能面（用户可见）

### 6.1 滤波器目录（完整，来自字符串表）

`poly sinc`（short/medium/long/im phase long/short extreme/min phase/extreme/extended poly sinc 2 各档）、`Gaussian poly sinc`、`halfband poly sinc`、`Gaussian halfband`、`short/long/medium halfband poly sinc`、`apodizing (Gaussian / extended poly sinc 2 / extra long)`、`min phase minimum ringing FIR`、`minimum ringing FIR`、`MinPhaseFIR`、`AsymFIR`、`FIR`、`IIR`、`IIR2`、`ASRC`、`closed form (fast/normal/1M taps)`、`polynomial 1/2`、`long sinc (high/low)`、`FFT (...)`、`min phase poly sinc for MQA/HiRes content`、以及带相位前缀的完整长名（如 `linear phase apodizing Gaussian poly sinc for HiRes`、`intermediate phase apodizing extended poly sinc 2 for HiRes`）。
另有独立选择项 `Filter 1x` / `Filter Nx`（**[推断]** 1 倍速与 N 倍速过采样使用不同滤波器设置）。

### 6.2 SDM / DSD 调制器目录（完整，来自字符串表）

`ASDM5`、`ASDM7`、`ASDM5EC`、`ASDM7EC`、`ASDM5ECv2`、`ASDM7ECv2`、`ASDM5ECv3`、`ASDM7ECv3`、以及带后缀的族：
`-fast` / `-fast 512+fs`、`-light` / `-light 512+fs`、`-super` / `-super 512+fs`、`-ul` / `-ul 512+fs`；
`AHM5EC4B`、`AHM5EC8B`、`AHM7EC4B`、`AHM7EC8B`；
`DSD5EC`、`DSD5v2`、`DSD5v2 256+fs`、`DSD7 256+fs`；
`DirectSDM`（直通模式，启用后**禁用音量控制**）、`DSD 6 dB gain`、`DSD sources`、`SDM (DSD)` 模式。

### 6.3 输出后端与网络音频

- **ASIO**（Steinberg）：`clASIOEngine`、`clXASIOEngine`、`AsioDrivers::loadDriver()`、ASIO 控制面板与通道映射动作、`ASIOEngine_buffer_switch()`、`ASIO input cannot be enabled with ASIO output`、`clASIOEngine::ConvertBits()/ConvertSamples()`（格式转换）、`ASIO_SDMDIV`/`pdm_div`（DSD 分频）、`dual wire not supported for ASIO`。
- **WASAPI**：`clWinEngine::StartAudioClient()`（`IAudioRenderClient`/`IAudioCaptureClient`）、`IMMDeviceEnumerator::EnumAudioEndpoints()`、`using device default WASAPI period size`、`ms for WASAPI period size.`、`clWinMiniEngine`（轻量引擎）、导入 `AVRT.dll`。
- **NAA（Network Audio Adapter）**：`Network Audio Adapters`、`discovered network audio: name='…'`、`network Audio Adapter keepalive:`、IPv6 开关、`clNetEngine::SendStreamSDM()/RecvStreamSDM()/PushSDM()/PullSDM()`、导入 `qwave.dll`（QoS）。
- **UPnP**：`clUPnPRenderer`/`Control`/`EventSubscriber`/`NotifyThread`/`SearchResponder`/`HTTPClient`/`Worker`。
- **控制服务**：`clWebServer`、`clControlServerThread`、`clMeterServerThread`（电平表推送）、`libmicrohttpd`，TLS 由 `clSocketTLS`（Botan 校验链 + BoringSSL）。
- CLI 开关：`--asio`、`--wasapi`。

### 6.4 文件格式与容器

- **DSD**：`clDSDIFF`（`Form`/`Prop`/`Vers`/`Data` chunk、`GetCompression()`、`SeekSample(): position must match frame boundary`）、`clDSF`（`RearrangeDataIn(): size must be blocksize * channels`、`Read_5_1(): unknown channel layout`、`Write_5_1()`）、`clReadDSD`（Seek/Read/SetTrack 均校验 transport）。
- **PCM**：WAV（`clWaveIO` 及 chunk 类）、FLAC（`clReadFLAC`/`clWriteFLAC`，导入 `FLAC.dll`）、MP3（`clReadMP3`/`clWriteMP3`，`mpg123.dll` + `libmp3lame.dll`）、WavPack（`clReadWV`/`clWriteWV`，`wavpackdll.dll`；`IsSDM()`/`IsFloat()`/`GetBlockSize()` 按 track 索引校验）。
- **RAW**：`clReadRAW`。
- **CD**：`clReadCD`（`ReadCD.dll`）。
- **元数据**：`clID3tag`/`clID3base`/`clID3frame`/`clID3frame2`/`clID3frame3`。
- **网络流**：`clStreamReaderFile` / `clStreamReaderHTTP`。

### 6.5 界面

`clMainWindow` + 10 个对话框（About / Settings / **Channel balance** / ComboEdit / **Convolution** / Log / **Matrix** / Paths / Progress）。`Qt6Charts.dll` 在场 → **[推断]** 用于频响/电平图表。`hid.dll` → **[推断]** 支持 HID 硬件音量/遥控。

---

## 7. 保护与许可

- **`SGLW64.dll`（SG-Lock，SG Intec Ltd & Co. KG）**：硬件狗/软授权库 [观察]。主程序导入它，说明授权校验在启动/运行期。
- `HQPlayer-EULA.rtf`、`other-licenses.txt`、`LGPL-v21.txt` 随包分发。
- `Qt6*` 与 `libmp3lame`/`mpg123`/`wavpack` 等 LGPL/BSD 组件按 LGPL 要求以动态库形式分发 [推断，与 LGPL 文本一致]。

---

## 8. 未决问题与局限

1. **未执行目标**：所有结论是静态的。运行期实际行为（例如 CUDA 是否真被调用、实际线程数、实际滤波器选择）**未观察**。
2. **无符号表/无 PDB**：函数名多为 `sub_XXXX`。本报告的类名归属依赖 RTTI + 断言字符串 xref，**个别归属仍属推断**。
3. **调制器编号 → UI 名称映射未逐一确证**：§5.6(c) 的 4B/8B 关联是强提示但非证明；需要把 `a3` 常量与配置枚举表对起来才能确认。
4. **系数表未求值**：`unk_140A63A20`/`unk_140A63D20` 等只确认了"存在且按采样率分档"，**具体系数与滤波器阶数未读取**（属数据段，需要进一步 dump 与数值分析）。
5. **CUDA 内核未反汇编**：只拿到内核名与源文件名；SASS/PTX 级实现未分析。
6. **`double128Proj.dll` 的实际使用点未定位**：RTTI 证明 `clTransformST<double128>` 被实例化，但未确认哪些路径真正走四倍精度。
7. **IDA adapter 的能力缺口**（见 §1）：无 CFG、无类型化引用、无完整函数体范围；`procedure_callers` 不可用，因此**调用图只做了单向下钻，未做全量调用关系重建**。
8. **`hqplayer6desktop-manual.pdf` 未纳入**：本报告刻意只以二进制证据为准。

---

## 9. 证据台账

| # | Evidence ID | 操作 | 支撑的结论 |
|---|---|---|---|
| 1 | `ev_350e97ccafefdb6273e0f62b18551d3132cb35726b2692f4dfe9076c2d6c6fb7` | `search_strings("clDSPOp::")` | §5.3 设计函数断言、§5.1/5.4/5.6/5.7/5.8 全部字符串级观察、§6 功能面清单 |
| 2 | `ev_f41acf212081bea364286144cf61b41e1c8e41ab30685e3beb9b5e4880c3185e` | `xrefs(0x140b01e91)` | FIRDesign 6 个实现函数地址 |
| 3 | `ev_22bbdb16ccfdefc3033327aad03de832f444dd691b1111f835fe934766fa8bf9` | `xrefs(0x140af083a)` | `FIRDesignMinimumPhase` → `sub_1402C8FC0` |
| 4 | `ev_ecfb403facd3947f32bcba1583efe0a004eb050bf131453965a9f32dc51c2469` | `procedure_pseudo_code(0x1402C8FC0)` | §5.3 全流程、FFT 尺寸、倒谱/Hilbert、门限表 |
| 5 | `ev_46692a01bee4fa46392f8796141a0c19d084f291860a9b45af57ea785e976585` | `xrefs(0x140add50a)` | `clDeltaSigmaModulator::Initialize` → `sub_140336610` |
| 6 | `ev_604fb82c29ac0a03c76a8559bde420a4e5f481c219482b1df67f33fced3a048d` | `procedure_pseudo_code(0x140336610)` | §5.6 全部（倍率、阶数、4B/8B、位计数、核分派、系数分档、PRNG） |
| 7 | `ev_a700ca97c89f1c7c3fc966ca8f7320ad1636d6d35e57488d7ad97a78f0fb297d` | `xrefs(0x140ae5da0)` | `clPolyphase::Interpolate/Decimate` → `sub_1403B2A20`/`sub_1403B2F40` |
| 8 | `ev_731a1f657ac5bac63c02987a45db65ec9e7362abf57ed99bc371224ac680621e` | `procedure_pseudo_code(0x1403B2A20)` | §5.2 多相核心全部细节 |
| 9 | `ev_5fb17fccd0147feb508a985976ed20c24e10fec37978bcfdb4c3f22e135e1c05` | `xrefs(0x140b11c98)` | `clFIRCuda::CheckBufSizes` → `sub_1409B3230` |

**同一目标的其他 Evidence**：`open_binary`（目标身份 SHA-256）、`binary_session`（provider 绑定与可用性，`analysis_run.run_id = 2b5ecee8-950e-4bdb-8306-8fd2e9d21192`）。

**非 REA 证据（已明确标注为普通工具观察）**：文件清单/大小/版本信息、`strings` 级批量提取（用于**选靶**，其结论均已由上表 REA Evidence 复核）。凡报告中标注 [观察] 的关键结论均可在上表 Evidence 中找到出处；仅由普通工具得出且未经 REA 复核的，只有 §2 的目录统计与 §3 的第三方 DLL 版本信息。

---

## 10. 复现方法

前提：REA 6.4.0 + `REA_IDA_MCP_CONFIG` 指向无头 idalib 注册（见配置说明）。

```powershell
# 1) 打开目标（provider = ida）
#    open_binary { "path": "D:\\...\\HQPlayer6Desktop.exe", "provider_id": "ida" }

# 2) 定位算法（字符串 → xref → 反编译）
#    search_strings { "pattern": "clDSPOp::" }
#    xrefs           { "address": "0x140af083a" }
#    procedure_pseudo_code { "procedure": "0x1402C8FC0" }

# 3) 会话诊断
#    binary_session {}
```

**注意**：14 MB 目标的首次 IDA 自动分析约需数分钟（IDB `.id1` 增长到 ~58 MB 后才就绪）；分析完成前的前几个请求会超时，属正常现象而非故障。
