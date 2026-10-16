# libsamplerate 0.2.2 —— 数学方法与参数分析

> **目的**：按"**全部重写实现、不直接复用别人的代码和库**"的原则，这里只提取**数学方法与参数口径**，作为我们自己实现的依据与对照。
> **材料**：`res/libsamplerate-master`（README 自述版本 **0.2.2**，2-clause BSD）；所有结论给出来源文件与行号，**观察 / 推断 / 未确证分开标注**。
> **不做什么**：不复制它的代码、不照抄它的参数；本文档不是移植指南，是"别人怎么选、为什么这么选、我们该不该跟着选"的对照表。

---

## 0. 一句话结论

它是**"带限 sinc 插值 + 固定系数表 + 表内线性插值 + 12 位定点索引"**：三档质量的差别**全部来自系数表**（同一套算法、不同的表与 `increment`）。
数学血统是 **Julius O. Smith 的"先模拟、再重采样"模型**（`docs/api_misc.md:44-49` 自己写明"based on the techniques of Julius O. Smith although this code was developed independently"）。
它的精度上限由 **float32 系数**决定 —— 这一点比"滤波器设计得多好"更关键（见 §3.5）。

---

## 1. 五种转换器与三个质量档

（`include/samplerate.h` / `docs/api_misc.md:29-35`）

| 枚举 | 值 | 算法 | 代码自述质量（`src/src_sinc.c:186-204`） |
|---|---|---|---|
| `SRC_SINC_BEST_QUALITY` | 0 | 带限 sinc 插值（表长 69 cycles、incr 2381） | 144 dB SNR / 96% BW |
| `SRC_SINC_MEDIUM_QUALITY` | 1 | 同上（21 cycles、incr 491） | 121 dB SNR / 90% BW |
| `SRC_SINC_FASTEST` | 2 | 同上（8 cycles、incr 128） | 97 dB SNR / 80% BW |
| `SRC_ZERO_ORDER_HOLD` | 3 | 零阶保持 | "poor"，且**不带限**（抗混叠由调用方负责） |
| `SRC_LINEAR` | 4 | 线性插值 | 同上 |

---

## 2. 算法（数学）

### 2.1 带限插值与"对系数表也做线性插值"

核心在 `calc_output_single`（`src/src_sinc.c:370-428`，另有 stereo/quad/hex/multi 的通道特化版本）：

```c
max_filter_index = int_to_fp (filter->coeff_half_len) ;
/* 左半：从中心往左走 */
filter_index = start_filter_index ;
coeff_count  = (max_filter_index - filter_index) / increment ;
filter_index = filter_index + coeff_count * increment ;
data_index   = filter->b_current - coeff_count ;
while (filter_index >= 0) {
    fraction = fp_to_double (filter_index) ;                    /* 低 12 位 → 小数 */
    indx     = fp_to_int   (filter_index) ;                     /* 高位 → 表下标 */
    icoeff   = coeffs[indx] + fraction * (coeffs[indx+1] - coeffs[indx]) ;  /* ★ 表内线性插值 */
    left    += icoeff * buffer[data_index] ;
    filter_index -= increment ; data_index += 1 ;
}
/* 右半：filter_index = increment - start_filter_index，data_index 递减，对称 */
return left + right ;
```

**两个要点**：
1. **它不仅有"信号的多相插值"，还有"系数表的相位插值"** —— 相位不是查表命中，而是在相邻两个表项之间线性插值。这就是它的相位量化误差来源，也是它不需要超大表的代价所在。
2. **左右两半分开累加**（先左后右），而不是一次滑动点积；stereo 版把同一个 `icoeff` 同时用于两个通道（`src_sinc.c:550-554`）—— **一次读系数、多通道复用**，与"FIR 是访存受限"（我们 `依据-旧仓库结论.md` §3）是同一类优化。

### 2.2 定点索引与增量

```c
#define SHIFT_BITS 12
typedef int32_t increment_t ;   /* 索引累加器 */
typedef float   coeff_t ;       /* 系数是 float32 */
#define FP_ONE ((double)(1 << SHIFT_BITS))
```

主循环（`src/src_sinc.c:495-501`）：

```c
float_increment     = index_inc * (src_ratio < 1.0 ? src_ratio : 1.0) ;
increment           = double_to_fp (float_increment) ;
start_filter_index  = double_to_fp (input_index * float_increment) ;
out = (float)((float_increment / index_inc) * calc_output_single (filter, increment, start_filter_index)) ;
input_index += 1.0 / src_ratio ;
```

其中 `src_ratio = out_rate / in_rate`（每输出一个样本，输入位置前进 `1/src_ratio`，见 `:505`）。

**推断（代码级，未实测）**：`min(src_ratio, 1)` 是**抗混叠开关** ——
- 升采样（`src_ratio > 1`）：`increment = index_inc`，滤波器在**输入域**的长度固定 = `coeff_half_len / index_inc`；
- 降采样（`src_ratio < 1`）：`increment` 按比例变小 ⇒ 滤波器在输入域**变长**（÷`src_ratio`），等效截止随之下降 ⇒ 抑制混叠；
- 输出乘 `float_increment / index_inc` 是**归一化补偿**（与我们的"每相系数和 = L"是同一件事的两种表述）。

### 2.3 缓冲与尾部处理（`prepare_data`，`src/src_sinc.c:1158-1231`）

环形缓冲三种情形：① 初始状态（在缓冲开头留 `half_filter_chan_len` 个零并把 `b_current/b_end` 设到那里）；② 末尾还有空间就地加载；③ 否则 `memmove` 把"history + 当前数据"搬回开头。
结束条件：输入用尽且剩余样本不足 `2*half_filter_chan_len` 且 `end_of_input` ⇒ 记 `b_real_end`，**再补 `half_filter_chan_len + 5` 个零**（滤波器拖尾），此后 `prepare_data` 直接返回。
所有长度都有显式错误码兜底（`SRC_ERR_SINC_PREPARE_DATA_BAD_LEN`，`:1195-1196`）。

### 2.4 工作缓冲大小

`src/src_sinc.c:243-246`：

```c
b_len = 3 * lrint ((coeff_half_len + 2.0) / index_inc * SRC_MAX_RATIO + 1) ;  /* SRC_MAX_RATIO = 256 */
b_len = MAX (b_len, 4096) * channels + 1 ;
```

即"**按最大转换比预留三倍滤波器长度**"—— 这是一个把"任意比 + 变率"都覆盖住的保守估计。

---

## 3. 参数（全部可追到源）

### 3.1 三档系数表的生成参数（表头注释 + Octave 脚本）

| 档 | 生成调用（表头注释原文） | 实测阻带 | 相位分辨率 | 备注 |
|---|---|---|---|---|
| fastest | `f = make_filter (8, 128, 100.3)` | 100.71 dB | `increment = 128` | `half length = 2464`、系数 4922 个 |
| medium | `f = make_src_filter (cycles = 21, incr = 491, atten = 122.0)` | 120.61 dB | 491 | `mid_qual_coeffs.h`（607 KB） |
| best | `f = make_src_filter (cycles = 69, incr = 2381, atten = 160.0)` | 154.67 dB | 2381 | `high_qual_coeffs.h`（9.2 MB） |

三张表都以 `0.0` 结尾并注释 `/* Need a final zero coefficient */`（供 `coeffs[indx+1]` 读越界一格用）—— **这是 2.1 那个线性插值公式的边界条件**。

### 3.2 窗函数与长度（`Octave/generate_filter.m`，全文 20 行）

```matlab
N = fix (4 * cycles * fudge_factor * increment) ;      % 系数总数（取偶）
m = -((N-1)/2) : ((N-1)/2) ;
f = sinc (m / fudge_factor / increment) ;              % 理想 sinc，尺度 = fudge·increment
w = kaiser (N, (atten + 0.5) / 10) ;                   % ★ Kaiser 窗，β = (A + 0.5) / 10
f = f .* w ;
f = f / sum (f) ;                                      % 归一化 Σf = 1（直流增益 1）
```

- **窗参数**：Kaiser β = `(A + 0.5) / 10`，A = 目标阻带衰减（dB）。这是对 Kaiser 经典经验式 `β = 0.1102(A − 8.7)`（A > 50 dB）的一个**线性近似**（两者在 A≈100 dB 时给出 β≈10.1 与 10.05，接近但不相同）→ 用于对照时要知道它是"简化式"，不是原始公式。
- **长度**：`N = 4·cycles·fudge·increment` —— 用"零交叉周期数 `cycles`"而不是直接给抽头数，使长度与相位分辨率解耦。

### 3.3 `fudge_factor` 是**搜出来的**（`Octave/make_filter.m`）

取 `fudge ∈ {1.0, 1.25}` 两端，**二分搜索**直到 `|stop_band_start₁ − stop_band_start₂| ≤ 1e-10`；判据是"实测过渡带起点贴近理论值 `0.5/increment`"（脚本自己打印 `should be 0.5/increment`）。
⇒ **它的通带宽度是一个被主动对齐到理论值的指标**，而不是设计的副产品。这条方法值得学（我们 M3 的"实测指标行"同样需要"目标值 vs 实测值"两列）。

### 3.4 库级常量

| 常量 | 值 | 出处 |
|---|---|---|
| `SRC_MAX_RATIO` | 256 | `src/common.h` |
| `SRC_MIN_RATIO_DIFF` | 1e-20 | 同上 |
| `MAX_CHANNELS` | 128 | `src/src_sinc.c:34`（与 HQPlayer 的 2–128 通道上限一致） |
| `SHIFT_BITS` | 12 | `src/src_sinc.c:28` |
| 采样格式 | `float`（`coeff_t`）/ `float` 输入输出 | `src/src_sinc.c:43`、`src/common.h` 的 `psf_lrint` |

### 3.5 ★ 质量声明：**代码与文档互相矛盾**（可复现）

| 档 | 代码里的描述（`src/src_sinc.c:190-197`） | 文档里的描述（`docs/api_misc.md:44-54`） |
|---|---|---|
| FASTEST | 97 dB SNR / 80% BW | 97 dB / 80% |
| MEDIUM | **121 dB** / 90% BW | **97 dB** / 90% |
| BEST | **144 dB** / 96% BW | **97 dB** / **97%** |

- 代码的 121 / 144 dB 与各自系数表的**阻带实测**（120.61 / 154.67 dB）同量级；文档把三档写成同一个 97 dB，与表明显不符。
- `docs/history.md:24` 记着"Version 0.1.3 (Mar 23 2008) Huge quality improvements to two best SINC based [converters]" ⇒ **2008 年改进过 medium/best，但 api_misc.md 的数字没跟着更新**（表头 copyright 是 2007–2016）。
- **另一个定量对照**：`coeff_t = float`（24 位尾数）⇒ 系数本身的相对量化误差 ≈ 2⁻²⁴ ≈ 6e-8 ≈ **−144 dB**。这与 BEST 声称的 144 dB **正好吻合** ⇒ **它的质量上限是数据类型决定的，而不是滤波器设计决定的**。
- 对我们的意义：我们要 160 dB 级阻带 ⇒ **系数必须用 `double`**（这一点我们已经做对），并且**"档位质量数字"必须由实测产生、随实现更新**（否则就会像它一样漂移 20 年）。

---

## 4. 它的"实测"是怎么做的（含一个已发现的错误）

`Octave/measure_filter.m`（全文 44 行）：

- `spec_len = 400000` 点 FFT（`fft([f zeros(1, spec_len - length(f))])`）；
- 阻带起点：找第一个满足 `spec(k) < -0.8·atten && spec(k−1) > spec(k) && spec(k) < spec(k+1)` 的 k；
- 最差阻带：`stop_atten = max(spec(first_null:end))`；
- 过渡带上与 `stop_atten` 等值的点用**线性插值**求出 → `stop_band_start`；
- `-3dB` 点：`spec(k) > -3 && spec(k+1) < -3` 定位后用插值细化。

★ **但 `-3dB` 那一步的插值公式用错了变量**：

```matlab
minus_3db = minus_3db + (stop_atten - spec(minus_3db)) / (spec(minus_3db+1) - spec(minus_3db)) ;
```

分子应该是 `-3.0 - spec(k)`（要把 -3 dB 点插值出来），实际用的是 `stop_atten`（−120 量级）。
⇒ `fastest_coeffs.h` 表头里那行 `-3dB band Width : 0.490` 是用这个式子算出来的，**数值可疑**；`make_filter.m` 里 `0.5/increment/minus_3db` 的输出同样受影响。（这是脚本级观察，未在本机跑 Octave 复现。）

**对我们的意义**：别人的"实测脚本"不能当基准 —— 要么独立复算，要么自己写（我们 `sp-design` 用自己的 `response_db`，而审核报告 S7 已经指出"工具侧自己量自己"的独立性缺口）。

---

## 5. 质量判据工具（对照我们的 `sp-null`）

- `tests/calc_snr.c`：`snr` 初值 **200.0**（`double snr = 200.0 ;`）—— 与 `rms <= 0` 时直接返回的**封顶哨兵值**，和我们 `analysis.hpp:41-43` 的 `1000.0` **同构**；
- 同一文件 `:67-71` 有一段**坦白**：用加窗 FFT 测 SNR 时"旁瓣看起来像噪声/混叠峰"，所以在相邻峰之间做线性平滑来消除旁瓣；
- `tests/src-evaluate.c`：`measure_snr` 用固定的 SNR 测试表（频率组 + 期望峰数），`worst_snr` 初值 500.0，`exit(1)` 只用于"文件打不开"这类错误。
  **初步观察（未完整阅读）**：它是"测量并打印"，没有看到"低于阈值即失败"的判据与退出码 —— 与我们审核报告 B1（`sp-null` 恒 `return 0`、位精确无法自动判定）是**同类问题**。
  ⇒ 结论不是"别人也这样所以我们也可以"，而是：**判据工具必须有判定与退出码**，否则"全绿/全过"只是打印。

---

## 6. 文献链（它自己声明的血统）

| 来源 | 它说了什么 |
|---|---|
| `docs/api_misc.md:44-49` | 三个 `SRC_SINC_*` "based on the techniques of **Julius O. Smith**… although this code was developed independently" |
| `docs/quality.md:28-46` | libsamplerate、JOS 的 `Resample`、Kabal 的 `ResampAudio` **都基于 JOS 的算法** —— 即"把数字信号模拟成连续信号、再以新采样率采样"的带限插值模型 |
| `docs/faq.md` Q3 | 44.1→96→44.1 **不能**还原：滤波必须在 `0.5·min(fs_in, fs_out)` 以下就开始滚降，高频损失是物理必然（+ 滤波器瞬态） |
| `docs/faq.md` Q6 | 转换器内部有 **transport delay**：2× 升采样时第一次喂 1000 个样本只出 ~1900 个，之后才稳定在 2000；建议"**总是多喂一些输入**" |

**Q3 对我们的直接价值**：它是"**重采样必然改变信号**"的权威旁证 ⇒ 我们的不变量 2（"要么等于源格式，要么明确失败/说明"）不是洁癖，是物理决定的设计约束。
**Q6 对我们的直接价值**：我们在审核报告 D4 里实测出 `lookahead_frames()` **少报一半**（自报 16 帧、实际要 32 帧才出第一个输出）。libsamplerate 的做法是"不提供该查询、只在 FAQ 里说明"—— 两种都不好；正确做法是**自报准确值**并把延迟补偿写进契约（我们的 `Resampler` 已经声明"输出与输入时间对齐、`latency_frames() = 0`"，那就必须让 `lookahead_frames()` 与实现一致）。

---

## 7. 对 SimplePlayer 的意义（在"全部重写、不复用"原则下）

### 7.1 可以借鉴的**方法**（不是代码）

| 方法 | 为什么可以借鉴 | 我们的落点 |
|---|---|---|
| Kaiser 窗设计带限插值器 | 公开数学（Kaiser 1974；Oppenheim & Schafer 的窗函数法章节）；我们已有精确 `bessel_i0` | 已有 `design_lowpass` |
| 用"零交叉周期数"而不是直接给抽头数来描述滤波器长度 | 让长度与相位分辨率解耦，便于按比例缩放 | M3 的滤波器菜单定义 |
| **相位方向也做插值**（表内线性） | 它是"表大小 ↔ 精度"的显式权衡；可作为我们 D7（非 dyadic 比值的阻带底）的对照量级 | 我们选择高分辨率表/精确多相，但**必须实测**非 dyadic 比值下的真实阻带底 |
| 一次性把"目标通带宽度"对齐到理论值（二分搜 `fudge`） | 与我们的"规格等价 + 每档实测指标行"口径一致 | M3 验收表 |
| 尾部补零拖尾 + 显式长度错误码 | 边界处理的正确形态 | 我们 `ChannelState::commit` 已有等价语义（审核报告 §5 已确认正确） |
| 一次读系数、多通道复用 | 直击"FIR 是访存受限"（`依据-旧仓库结论.md` §3） | 我们 `FirStage` 的分段路径已在做，但**默认路径零判据**（审核 D5） |

### 7.2 **不能照抄**的参数与实现

1. **`float` 系数**：24 位尾数 ⇒ 上限 ≈ −144 dB。与我们的目标（160 dB 级阻带）不符 ⇒ 必须 `double`（我们已是）。
2. **12 位定点相位**（`SHIFT_BITS = 12`）：相位分辨率 2⁻¹²。与"高分辨率多相表"是两条路线；照抄会把我们的阻带底钉在它的量级上。
3. **它的三档参数**（8/128/100.3、21/491/122、69/2381/160）：那是**它的**质量/长度/速度折中，且它的"实测"脚本本身有 bug（§4）。我们的参数必须由**我们自己的实测**产生（AGENTS §4：注释里不许有猜的数）。
4. **代码**：2-clause BSD 允许复用，但本项目原则是**不复用** ⇒ 只借鉴方法，实现自己写；连"表内线性插值 + 12 位定点"这种结构性选择也不照搬。

### 7.3 它踩过、我们正在踩或已踩的同类问题（对照）

| libsamplerate | 我们的对应项 | 结论 |
|---|---|---|
| 质量数字在代码与文档之间漂移（97 vs 121/144 dB，§3.5） | 审核报告 L1（`1.02` 是被推翻的外推值却写进注释）、S13（为已撤回的条件辩护的注释） | **数字必须有出处与更新机制** —— 我们已把这条写进 `AGENTS.md` §6 |
| SNR 用封顶哨兵值 200.0（§5） | `analysis.hpp:41-43` 的 1000.0 | 哨兵值可以，但**必须同时输出语义**（我们已打印"（数值上完全抵消）"） |
| 判据工具"只测不判"、无退出码（§5，初步观察） | 审核报告 B1（`sp-null` 恒 `return 0`） | M1 之前必须修 |
| 大量 `assert` 做边界防护（`calc_output_single` 内 4 处） | 审核报告 S10 / D10（发布构建 `-DNDEBUG` 把 assert 编掉） | 边界保护必须是**运行期**的，不能只靠 assert |
| 内部传输延迟只在 FAQ 里说明（Q6） | 审核报告 D4（`lookahead_frames()` 少报一半） | 自报值必须与实现一致 |
| 降采样的抗混叠靠"滤波器按输入域变长" | 我们 `Resampler` 的 `cutoff_in` 取较窄一侧（`resampler.cc:46-54`） | 思路一致；**但我们的实现里 `ratio = 1` 时并不恒等**（审核未列此项，见 §7.4-⑥） |

### 7.4 由本轮分析新产生的、值得记进审核清单的观察

1. **`Resampler` 在 `ratio == 1` 时不是恒等**：`cutoff_in = 0.5·min(1, 1/r)`，`passband_scale = 0.98` ⇒ 通带截止 ≈ `0.49·fs`；调用方若不旁通，输出已被低通（0.49–0.5 段衰减）。⇒ "源率 == 设备率时必须旁通"应写成显式契约/C1 判据（审核报告 D3 的 `rate_changing()` 问题与此同源）。
2. **"相位插值误差"要有实测**：libsamplerate 用表内插值并把误差写进 SNR/BW 指标；我们 `resampler.cc:180-189` 也用相位线性插值，但**从没量过**它把阻带底压到多少（审核 D7 的估算 −128 dB 量级仍未实测）。这是 M3 之前必须补的一条**有牙判据**。
3. **数据类型决定上限**：任何"档位质量数字"都要先问"系数是什么类型"（float ⇒ ≈ −144 dB 天花板）。这条应写进 M3 的实测表表头。

---

## 8. 未读 / 未确证（本文档的边界）

- `src/src_linear.c`、`src/src_zoh.c`、`src/samplerate.c`（simple/callback API）、`src/src_sinc.c` 的 quad/hex/multi 变率路径：未细读；
- `tests/src-evaluate.c` 是否含阈值判定：**未完整阅读**（只做了关键词扫描，结论标注为"初步观察"）；
- `Octave/measure_filter.m` 的 `-3dB` 插值错误：**脚本级阅读发现，未在本机跑 Octave 复现**；
- §2.2 的"`min(src_ratio,1)` = 抗混叠开关"是**代码级推断**，未用实验验证；
- `docs/quality.md` 自称 "not yet complete"，所以本文档里没有它的横向对比数字（它只给了方法论）。
