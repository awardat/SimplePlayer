# 研究报告：ASIO 的 `init()` 失败与"流零回调"

> 对象：本机 **MOTU Audio ASIO**（`MFWAASIO.DRV`，14 进 14 出）与 **MUSILAND**（硬件不在）。
> 数据全部来自 2026-10-29 本机实测；未测的项**明确标注"未测"**，不推断成结论。
> 相关实现：[`源码结构.md`](源码结构.md) §3.3、[`计划.md`](计划.md) §10.70。

---

## 1. 两种"0"，必须先分清

用户说的"init()->0"在实测中对应**两件不同的事**，症状、定位手段、责任方都不同：

| # | 现象 | 判定依据 | 出现场合 |
|---|---|---|---|
| **A** | `IASIO::init()` 返回 **`ASIOFalse`(0)** | 秒回（**2 ms**），`getErrorMessage()` 可能给出原因 | MUSILAND（`Hardware not present`）；MOTU 在**被反复启动/停止之后**也进入这个状态 |
| **B** | `init()` **成功**，`createBuffers`/`start` 都成功，但**驱动一次回调也没有** | `ASIOStart` 返回 `ASE_OK`，随后 `callbacks == 0`、`frames_written == 0`，5 秒看门狗判 FAIL | MOTU（当天上午能 `init` 成功的那段时间） |

**区分方法**：看"从拿到对象到失败"的时间。

- 2～5 ms 就 `init 失败` ⇒ A；
- 看到 `[4/6] 已协商`、`[5/6] createBuffers 成功`、`[6/6] ASIOStart 成功`，然后 5 秒后报"驱动没有回调" ⇒ B。

---

## 2. 涉及的代码路径

### 2.1 探测（只 `init` + 查询，不建缓冲、不启动）

`enumerate_drivers(probe=true)` → `query_one()`：

```
RegOpenKeyEx(SOFTWARE\ASIO\<键>)            // 读 CLSID、dll/drv 值
  → CLSIDFromString
  → CoCreateInstance(CLSID, CLSID)          // ASIO 用 CLSID 同时作 IID
  → getDriverName / getDriverVersion
  → init(nullptr)                           ← ★ A 失败点
  → getChannels / getLatencies / getBufferSize / getSampleRate
  → canSampleRate(10 档候选率)
  → getChannelInfo(每个通道)                 // 通道名 + 采样类型
  → Release（**不 createBuffers、不 start**）
```

`probe_ms` 记录的就是 `CoCreateInstance` 到 `Release` 这一段（2026-10-29 加，用来指出**哪个驱动慢**）。

### 2.2 播放

`play_pcm()`：`init` → `setSampleRate` → `getBufferSize` → `createBuffers` → `ASIOStart`
→ 回调里写数据；看门狗 `stall_ms`（默认 **5000**）内 `callbacks == 0` ⇒ 判 FAIL。

### 2.3 出错时的行为（这部分是**对的**，不要改）

- A：`init` 返回 0 ⇒ 报 `ASIO init 失败` + 驱动给的错误串；探测继续列**其它**驱动，不整表丢弃；
- B：5 秒无回调 ⇒ `看门狗：驱动在 5000 ms 内没有任何回调 ⇒ ASIO 流没有真正跑起来`，
  并自报 `回调 0 次；写入 0 帧；源产出 N 帧`；
- 两者都**明确失败**（不静默降级、不假装在播）。

---

## 3. 实测时间线（2026-10-29，全部本机）

| 时刻 | 动作 | 结果 |
|---|---|---|
| 12:20 前后 | `sp-list --no-input`（探测 MOTU + MUSILAND） | **成功**：`probe_ms = 236`、14 进 14 出、缓冲 `512..512`、当前 44.1 kHz、支持 44.1k…192k、通道类型全 `ASIOSTInt32LSB`；进程总耗时 5.2 s |
| 12:22–12:30 | 多次 `simpleplayer --asio --driver 'MOTU Audio ASIO'`（44.1k/16bit WAV，1–2 秒） | `[4/6] 已协商 44100 Hz / ASIOSTInt32LSB / 512 帧`、`[5/6] createBuffers 成功`、`[6/6] ASIOStart 成功` ⇒ **回调 0 次、写入 0 帧**，5 秒看门狗 FAIL（现象 B） |
| 12:30 | `git stash` 收起"端口选择"全部改动，用**改动前**的代码复跑 | 仍 FAIL；再跑一次变成 `ASIO init 失败`（现象 A） |
| 12:40 | GUI 异步探测（工作线程） | 40 秒**不返回**（日志停在校验点之前） |
| 12:50 | 同样代码改用"自然启动 + 事后截图" | 探测**完整成功**：`registry-only done` → `probe-all done` → `groups=7` → `apply_port_probe` |
| 13:05 | `sp-list --no-input` | MOTU **`init 失败`，2 ms**，无错误串（现象 A）；MUSILAND `Hardware not present`，4 ms |
| 13:06 | 等 30 秒再测 | 仍 `init 失败`，2 ms ⇒ **不会自愈** |
| 13:10 | `asio-probe-loop.ps1 -N 3` | **3/3 全失败**，每次总耗时 0.75–0.78 s |

> 读数说明：`probe_ms` 是**单个驱动**的探测耗时；`sp-list` 的"总耗时"还包含 14 个端点的独占格式探测
> （14 端点 × 24 候选格式的 `IsFormatSupported`），实测约占 9–10 s 里的绝大部分。

---

## 4. 已排除的原因（每条都有证据）

| 假设 | 怎么排除的 | 结论 |
|---|---|---|
| **是"端口选择"改动弄坏的** | `git stash` 收起全部改动 → 重编译 → 跑改动前的代码：同样 FAIL（第二次直接 `init 失败`） | 排除 |
| **COM 单元（STA/MTA）不匹配** | `tools/dev/com_apartment_probe.cpp`：① 主线程无 COM + 工作线程默认；② 主线程 STA + 工作线程默认；③ 主线程 STA + 工作线程 MTA —— **三种都成功**（4.81–4.84 s，7 个端口组） | 排除 |
| **必须主线程/不能在工作线程探测** | `tools/dev/thread_probe.cpp`：工作线程里探测两轮，都 4.8 s 返回（MOTU `probe = 280 / 231 ms`，14 进 14 出，7 个端口组） | 排除 |
| **注册表形态（`.drv` 不是 `.dll`）导致认不到** | `inprocserver32` 解析出 `MFWAASIO.DRV`，`module_source` 记录来源；`sp-list` 能列出该驱动 | 排除 |
| **缓冲长度不合适** | 驱动自己报 `min 512 / max 512 / preferred 512`（**只有一个值**）；我们用 preferred=512，`createBuffers` 成功 | 排除（但见 §5 假设 4） |
| **采样率不被接受** | 44.1k：`setSampleRate` 后读回 44100，`start` 后回读仍 44100（与请求一致）；48k 未测（设备在测之前就坏了，见下） | 44.1k 排除；48k **未测** |
| **WASAPI 侧设备没了** | 同一时刻 `sp-list --fast`：**7 个渲染端点 + 7 个采集端点**都在 | 排除 |
| **看门狗阈值太短** | `stall_ms` 默认 5000；驱动在 5 秒里 `callbacks == 0`，而 `ASIOStart` 已返回 `ASE_OK` | 阈值不是原因（但不能排除"驱动要更久才启动"） |

---

## 5. 剩余假设（未验证，按可信度排序）

1. **会话收尾不当把驱动留在坏状态**（现象 A 的直接嫌疑）
   我们的收尾顺序是 `stop` → `disposeBuffers` → `Release`。如果 `start` 之后**一次回调都没有**，
   `stop` 是否真的把驱动停下来了，没有独立测量手段。可疑点：0 回调时"停一个从未跑起来的流"，
   驱动的内部状态可能没复位。**这是最有价值的待验项**（实验 B）。

2. **Wave 驱动与 ASIO 驱动争设备**
   同一台 MOTU 同时暴露 7 个 WASAPI 端点与 1 个 ASIO 设备。实测两者**单独**都正常
   （端点枚举正常；ASIO `init` 在干净状态下 217–235 ms 成功），但**同时被我们使用**时
   ASIO 进入不可用状态。MOTU 是"一个设备多客户端"，这类驱动常需要面板里明确允许多客户端。

3. **设备/驱动自身的状态需要外部复位**
   实测 `init 失败` 后**等 30 秒不恢复**，说明不是"短暂忙"。可能需要重启驱动（设备管理器禁用/启用）
   或给设备重新上电。

4. **该驱动要求特定的面板设置**（时钟源/缓冲/采样率）
   它只报 `512..512` 一个缓冲值，且 `canSampleRate` 对 10 档候选里接受 8 档 —— 这些是**驱动怎么说**，
   不是"设备怎么接的"。MOTU 的控制面板（CueMix/时钟源）我们**没有读取手段**，属设备边界。

5. **`ASIOStart` 成功但硬件没真正起转**（B 的典型形态）
   这类情况下驱动通常会在 `timeInfo`/`samplePosition` 上保持不动。我们**能**读
   `getSamplePosition`，但本机实测该驱动返回不可用（`驱动未提供（ASIOGetSamplePosition 不可用）`）。

---

## 6. 对产品的影响（当前行为已可接受）

- 探测：`init` 失败 ⇒ **只影响那一个驱动**，其余驱动照常列出（不整表丢弃）；
  `sp-list` 会打 `探测 : 失败：<原因>` 与 `探测耗时`。
- 播放：0 回调 ⇒ 5 秒看门狗判 FAIL 并给出原因，不会无限挂着，也不会"看起来在播其实没声音"。
- GUI：端口下拉在探测失败时显示"该 ASIO 驱动没有报出输出端口"并禁用，不会给出假端口。
- **WASAPI 完全不受影响**（同一时刻端点、独占播放都正常）。

---

## 7. 下一步（可直接执行）

### 实验 A：探测是否本身干净（设备恢复后先跑）

```powershell
pwsh -File tools/dev/asio-probe-loop.ps1 -N 10 -Driver 'MOTU Audio ASIO'
```

- 10/10 成功 ⇒ 探测干净，问题在**播放**的收尾（转实验 B）；
- 有失败 ⇒ 设备/驱动状态问题，先复位驱动再谈。

### 实验 B：**只** `createBuffers`+`start` 一次，看 `init` 是否从此坏掉

这是区分假设 1 与假设 3 的关键：

```
1) asio-probe-loop -N 3          → 记录基线（应全成功）
2) simpleplayer --asio ... 1 秒   → 一次完整会话（已知会 0 回调）
3) asio-probe-loop -N 3          → 若从此失败 ⇒ 我们的收尾有问题（假设 1 成立）
```

若第 3 步失败：需要在 `play_pcm` 的收尾里补**可验证**的复位动作（例如
`stop` 之后再次 `getSampleRate` 确认驱动还能应答；或先 `disposeBuffers` 再 `stop`，两种顺序各测一遍）。

### 实验 C：48 kHz 与"更长看门狗"

- 48k **未测**（设备在测之前坏了）；
- 可临时把 `stall_ms` 调到 15000 再跑一次，排除"驱动启动慢"（我们默认 5 秒，是按 MUSILAND 实测定的）。

### 实验 D：请用户侧配合（设备边界，我们无法自查）

- MOTU 控制面板里：时钟源是否锁在外部/Word Clock、采样率是否锁定、是否允许多客户端；
- 用其它播放器（HQPlayer / foobar+ASIO）在同一台设备上跑 ASIO 是否正常
  —— 如果它们也 0 回调，就是设备侧；如果它们正常，我们的会话建立/收尾就有差异。

---

## 8. 本次新增的排查工具（都在 `tools/dev/`，不进发布包）

| 工具 | 用途 |
|---|---|
| `thread_probe.cpp` | 工作线程里探测 ASIO，回答"是不是必须主线程" |
| `com_apartment_probe.cpp` | 主线程/工作线程 COM 单元三种组合对照 |
| `asio-probe-loop.ps1` | 反复探测 N 次，统计成功率与耗时（实验 A/B 的执行器） |
| `grab-window.ps1` | 截**已运行**窗口（不启动、不 Kill），用于观察"异步探测 5 秒后才生效"这类状态 |

编译两个 `.cpp`（不需要 CMake 目标）：

```powershell
g++ -std=c++20 -O1 -I src/core/include -I src/dsp/include -I src/io/include -I src/player/include `
    tools/dev/thread_probe.cpp build/libsp_core.a -o build/thread_probe.exe `
    -lole32 -loleaut32 -luuid -lwinmm
```

---

> ★ **2026-10-29 后续**：现象 B 已定位到两处宿主侧缺口（`asioMessage(kAsioSupportsTimeInfo)`
> 应答 + `start()` 后轮询 `outputReady()` + 注册输入通道），见
> [`研究报告-ASIO零回调-timeInfo门控.md`](研究报告-ASIO零回调-timeInfo门控.md) 及其 §9 订正。
> 本报告的 §5 假设 1（收尾把驱动留坏）仍未被证实，§7 实验 A/B 仍值得在**设备正常**的机器上跑。

## 9. 结论更新（2026-10-29 用户宿主机实测）：**现象 B 已解决**

根因是 `IASIO::init()` 的**第一个参数 `sysRef`**：Windows 上它是宿主窗口句柄。
我们一直传 `nullptr`，而能跑通的参考探针传的是 `GetConsoleWindow()`。
补上之后四种组合全部 PASS（`callbacks=173/174`，与"512 帧 @ 44.1 kHz ⇒ 172 次/2 秒"完全吻合）。

> 细节见 [`研究报告-ASIO零回调-timeInfo门控.md`](研究报告-ASIO零回调-timeInfo门控.md) §10：
> 那份报告主张的 selector 7 门控在**本次实测中没有发生**（`asioMessage=0`），
> `outputReady` 轮询也没有轮到（`outputReady=0`）—— 两者作为防御性改动保留，但不是本机的根因。

**现象 A（`init()` 返回 0）仍属设备/驱动状态问题**：本机曾出现 `init` 连续失败（2 ms、等 30 秒不恢复），
同一时刻参考探针也 0 回调；换一台正常的宿主机器后不再出现。§5 的假设 1 与 §7 的实验 A/B 因此**不必再做**。

## 9. 一句话结论（原文保留）

**现象 A（`init()` 返回 0）与现象 B（流零回调）都不是我们代码的选择造成的**：
同一份代码在干净状态下能 `init` 成功并读到 14 进 14 出，而"播放（0 回调）→ 再探测"之后就变成
`init` 恒失败、等 30 秒不恢复。**最可疑的是"0 回调之后我们没能把驱动停干净"**，
其次是 MOTU Wave/ASIO 争设备。两者都能用 §7 的实验 B 一次性分辨。
