# 研究报告：ASIO 零回调的根因 —— `kAsioSupportsTimeInfo` 门控

> 对象：MOTU Audio ASIO（`MFWAASIO.DRV`，驱动 4.0.9.2178）
> 结论：**零回调是宿主把 `asioMessage(kAsioSupportsTimeInfo)` 答成了 0 造成的**，
> 不是驱动缺陷、不是设备故障、不是缓冲/采样率问题。
> 本文与 [`研究报告-ASIO-init失败与零回调.md`](研究报告-ASIO-init失败与零回调.md) 对应，
> 是对其中"现象 B（init 成功但零回调）"的**定论**。

---

## 0. 证据等级

| 标记 | 含义 |
|---|---|
| **【观测】** | 直接读到（反汇编 / 运行输出 / 宿主实测），附复现方式 |
| **【推断】** | 由观测推导，可能另有解释 |
| **【未解】** | 缺条件验证 |

---

## 1. 结论

MOTU ASIO 在 `createBuffers` 末尾会向宿主询问
`asioMessage(kAsioSupportsTimeInfo)`（selector = **7**）：

* 宿主答 **非 0** ⇒ 驱动置内部标志 `+0x151 = 1`，**启用流式通路**；
* 宿主答 **0** ⇒ `+0x151` 保持 0，会话回调走**非流式分支**、直接返回 ⇒
  **`bufferSwitch` 永不触发**。

`SimplePlayer` 当前（`src/io/asio_pcm.cc:263-265`）对 selector 7 返回 **0**。

宿主实测对照（同一台宿主机、同一台设备、相隔数秒）：

| 宿主 | selector 7 返回值 | 回调次数 | 采样位置 |
|---|---|---|---|
| SimplePlayer | **0** | **0** | — |
| `asio_probe.exe` | **1** | **85** | 43520 |

---

## 2. 证据链

### 2.1 驱动侧：门控就在 `createBuffers` 尾部【观测，反汇编】

`FUN_1800077D0`（`MFWAASIO.DRV`，VA `0x1800077D0`）尾部：

```c
*(longlong *)(this + 0x28) = callbacks;            // 保存 ASIOCallbacks*
iVar2 = FUN_180006ac0(this, 7, 0, 0, 0);           // → callbacks->asioMessage(7, …)
*(bool *)(this + 0x152) = (iVar2 == 0x4D4F5455);   // 'MOTU' 判据
if (iVar2 != 0) {
    *(char *)(this + 0x151) = 1;                   // ★ 只有非 0 才置位
    FUN_180006ac0(this, 8, 0, 0, 0);               // → asioMessage(8, …)
}
```

`FUN_180006AC0` 展开是：

```c
if (*(longlong *)(param_1 + 0x28) == 0) return;
(**(code **)(*(longlong *)(param_1 + 0x28) + 0x10))(a, b, c, d);
```

`ASIOCallbacks` 的偏移 `0x10` 正是第三個函数指针 `asioMessage`
（`bufferSwitch`=0、`sampleRateDidChange`=8、`asioMessage`=0x10、`bufferSwitchTimeInfo`=0x18）。
所以它确实是在调**宿主**的 `asioMessage`。

### 2.2 驱动侧：`+0x151` 决定会话回调走哪条分支【观测，反汇编】

会话回调 `FUN_0000A510` 中：

```c
if (*(char *)(this + 0x151) == 0) {
    ... FUN_180006b80(this, sampleRate, 1);   // 非流式分支，随后返回
} else {
    ... 时间戳 / 相位 / 通道拷贝 / 通知宿主 ...  // 流式分支（会调 bufferSwitch）
}
```

### 2.3 运行期抓到了这两次回调【观测】

`asio_probe.exe` 在 `createBuffers` 期间打印：

```
[callback] asioMessage(selector=7, value=0)
[callback] asioMessage(selector=8, value=0)
```

且行为符合门控：selector 7 返回 0 时驱动**不会**再问 8；改答 1 之后才会问 8。

### 2.4 宿主代码：就是这里答的 0【观测】

`src/io/asio_pcm.cc:258-269`：

```cpp
long asio_message(long selector, long /*value*/, void* /*message*/, double* /*opt*/) {
    switch (selector) {
        case kAsioSelectorSupported:
        case kAsioEngineVersion:
            return 1;
        case kAsioSupportsTimeInfo:      // ← 7
        case kAsioSupportsTimeCode:      // ← 8
            return 0;                    // ★ 根因
        default:
            return 0;
    }
}
```

DSD 路径同理【观测，`asio_pcm.cc:1029-1033`】：
`dsd_asio_message` 只对 `kAsioSelectorSupported` / `kAsioEngineVersion` 返回非 0。

### 2.5 宿主 A/B 实测【观测】

执行 `deploy\run_stream_matrix.ps1 -Tag host`（宿主机）：

```
OK    WASAPI  (正常播放)
FAIL  ASIO    callbacks=0 frames_written=0 stalled=1 type=ASIOSTInt32LSB
OK    ASIO-init channels=14/14, callbacks=85, position=0,43520
```

同一台设备、相隔数秒：播放器 0 回调，探针 85 回调。

---

## 3. 修复

### 3.1 最小改动（PCM 路径）

```cpp
        case kAsioSupportsTimeInfo:
            return 1;    // MOTU：createBuffers 用它决定是否启用流式通路
        case kAsioSupportsTimeCode:
            return 0;    // 不声明 timecode，保持 bufferSwitch 路径
```

### 3.2 必须同时确认的一件事

声明支持 timeInfo 之后，驱动**可能改走 `bufferSwitchTimeInfo`**。
PCM 路径已经在 `asio_pcm.cc:765` 提供了非空回调（转发到 `buffer_switch`），满足要求。

### 3.3 DSD 路径：**不要动**

`dsd_callbacks()`（`asio_pcm.cc:1034-1041`）把 `bufferSwitchTimeInfo` 设成了
`nullptr`，与 `dsd_asio_message` 对 timeInfo 返回 0 是**自洽**的。

若将来要让 DSD 也走流式，必须**同时**补齐非空的 time-info 回调，
否则驱动可能调用空指针。**只改返回值不改回调指针是危险的。**

---

## 4. 验证方法

```powershell
pwsh -NoProfile -File deploy\run_stream_matrix.ps1 -Tag host-fixed
```

判据只有一条：`FAIL ASIO … callbacks=0` 变成 `OK ASIO`。

也可单独跑：

```powershell
D:\code\SimplePlayer\build\bin\simpleplayer.exe <曲目> --asio --driver 'MOTU Audio ASIO' `
    --seconds 2 --gain -20 --yes --report .\asio_fix.txt
```

看 `callbacks=` 是否 > 0。

---

## 5. 未验证项（如实标注）

1. **通道数变量未在宿主上隔离**。
   探针注册 28 个通道（14 进 + 14 出），播放器只注册 2 个输出通道。
   本想在宿主上做 `--out-only 2` 的对照，但当时命令跑在虚拟机里、全部 `init()->0`，
   **不构成证据**。结合 §2.1 的反汇编（驱动在该点只看 `asioMessage(7)` 的返回值，
   与通道数无关），该差异**预计**不影响结论，但属【推断】。

2. **修复后的实测尚未进行**。本文给出的是根因与改动，不是"已生效"的结论。

---

## 6. 对既有报告的订正与补充

对 [`研究报告-ASIO-init失败与零回调.md`](研究报告-ASIO-init失败与零回调.md)：

### 6.1 §5 假设 1（"会话收尾不当把驱动留在坏状态"）

**可信度下降**【观测】：一次 0 回调的 ASIO 会话结束后，立刻再 `init()` 仍返回 **1**（成功）。
说明"0 回调 ⇒ 必然 wedge"不成立，至少不是每次。

### 6.2 §5 假设 5 中"`ASIOGetSamplePosition` 不可用"

**该描述不准确**【观测】：探针实测该驱动返回 **`ASE_OK`**，只是数值为 `(0,0)`
（流没跑起来时的正常表现）。建议把"驱动未提供"改成"驱动返回 0（流未运行）"，
否则会误导向"驱动不支持该 API"。

### 6.3 §1 的分类仍然有效

现象 A（`init()` 返 0）与现象 B（零回调）确实是两件事，本文只解决了 B。
现象 A 的成因仍未定论，见 §7。

### 6.4 §7 实验 A/B 可以简化

既然 B 的根因是宿主答错选择器，那么"探测 10 次"与"播放后探测"的对比，
应当在**修复之后**重做才有意义 —— 否则每次播放都会命中已知的 0 回调路径。

---

## 7. 仍未解决

1. **现象 A（`init()` 返回 0）**：在 VMware 虚拟机内可稳定复现，宿主机未见系统复现。
   是否为虚拟化 USB 栈的连带表现【未解】。
2. 修复后的回调时序、欠载表现未测。

---

## 8. 复现命令

```powershell
# 探针（会打印 asioMessage 的每次调用）
D:\code\MotuULmk3\asio_host\asio_probe.exe "C:\Program Files\MOTU\MFWAASIO.DRV" --seconds 2

# 只建缓冲并启动一次
D:\code\MotuULmk3\asio_host\asio_probe.exe "C:\Program Files\MOTU\MFWAASIO.DRV" --seconds 2 --minimal

# 三通路一次跑完
pwsh -NoProfile -File D:\code\MotuULmk3\deploy\run_stream_matrix.ps1 -Tag <标签>
```

探针可选开关：`--no-timeinfo`（对 selector 7 答 0）、`--out-only N`（只注册 N 个输出通道）。
这两个开关就是为隔离本问题加的。

---

## 9. 订正（2026-10-29，SimplePlayer 侧复测）

> 本节由 SimplePlayer 仓库这一侧补充，**不改动上文的反汇编观测**，只订正"充分性"这一步。

### 9.1 selector 7 是**必要**的一步，但**不是充分条件**【观测】

按 §3.1 改了 `asio_message()`（对 7 答 1，对 8 答 0）之后，实测：

```
[步骤] [4/6] 已协商：采样率 44100 Hz、ASIOSTInt32LSB、512 帧缓冲
[步骤] [5/6] ASIOCreateBuffers 成功（14 进 + 14 出 × 512 帧）
[步骤] [6/6] ASIOStart 成功
回调       : 0 次；写入 0 帧
原因       : … [asioMessage 共 2 次：selector 7(timeInfo)=1 8(timeCode)=1]
```

**`asioMessage` 的调用统计证明修复生效**：驱动先问 7（我们答 1），随后按 §2.1 的逻辑问 8 ——
与反汇编完全一致。但流**仍然零回调**。

> 这条统计已经做成产品自报（`PcmPlaybackResult` 的看门狗原因里），
> 以后区分"驱动没问 7"与"问了但流不跑"不需要再靠猜。

### 9.2 成功探针与失败播放器的真正差异：**`outputReady()` 轮询 + 注册输入通道**【观测】

直接读 `D:\code\MotuULmk3\asio_host\asio_probe.cpp` 的主循环（第 309–317 行）：

```cpp
while (GetTickCount() < deadline) {
    if (WaitForSingleObject(g_event, 100) != WAIT_OBJECT_0) {
        // No device buffer yet. Some drivers need the host to poll
        // outputReady() to prime the transport (chicken-and-egg).
        ASIOError pe = asio->outputReady();
        ...
```

**探针在 `start()` 之后会主动轮询 `outputReady()` 把传输"点着"**——它的注释就是这么写的。
SimplePlayer 的 `play_pcm` **从不调用 `outputReady()`**（改前全仓库 0 处）。

另一处差异在注册通道数（§5 未验证项 1 提过）：

| 配置 | 回调 |
|---|---|
| 探针默认：**14 进 + 14 出** + outputReady | 85（报告作者在宿主机实测） |
| 探针 `--out-only 2`：**0 进 + 2 出** + outputReady | **0**（本次实测） |
| 探针 `--out-only 14`：0 进 + 14 出 + outputReady | **0**（本次实测） |
| SimplePlayer 改前：0 进 + 2 出，**无** outputReady | 0 |
| SimplePlayer 改后：14 进 + 2 出 + outputReady | 0（**本机设备当时已坏**，见 9.3） |

`--out-only` 同时去掉"输入注册"，所以它**不能**单独证明输出通道数无关；
但 `--out-only 14` 与默认的差别**只剩输入注册**，仍 0 回调 ⇒ **注册输入是必要条件之一**。

### 9.3 本机当前的设备状态无法用于验证【观测】

同一台机器上，**参考探针（默认全通道 + outputReady）也是 0 回调**，
且 `init()` 在中途一度连续失败（2 ms 返回、等 30 秒不恢复）。
⇒ 这台机器上"MOTU 的 ASIO 数据面"当时是坏的，任何宿主都跑不出回调。
所以 §9.2 的最后一行**不能**算作"改后仍失败"的证据。

### 9.4 SimplePlayer 侧的改动（已进代码）

| 改动 | 依据 | 可关 |
|---|---|---|
| `asio_message(kAsioSupportsTimeInfo)` → 返回 1 | §2.1 反汇编 + 本次 selector 统计 | 环境变量 `SP_ASIO_TIMEINFO_REPLY`（0/1/`0x4D4F5455`）做 A/B |
| `start()` 后**轮询 `outputReady()`**（仅首次回调前，≤20 ms 一次；驱动答不支持即停） | 探针源码第 309–317 行的显式注释 | 无（无害：驱动不支持会立刻停） |
| **注册驱动的输入通道**（只注册不使用） | `--out-only` 三组对照 | `--asio-no-inputs` |
| 注册**整条输出总线**（未选通道写静音） | 探针默认注册 14 出 | `--asio-register-all` |
| 自报 `注册输入 N 个` / `outputReady 成功 X 失败 Y` / `asioMessage 各 selector 次数` | 本节全部结论都要靠它们判定 | — |

### 9.5 请在**设备正常**的机器上做这三步判定

```powershell
# 1) 基线：确认参考探针此刻仍是 85 回调（设备正常）
D:\code\MotuULmk3\asio_host\asio_probe.exe "C:\Program Files\MOTU\MFWAASIO.DRV" --seconds 1

# 2) SimplePlayer（改后默认：14 进 + 2 出 + outputReady）
build\bin\simpleplayer.exe <曲目>.wav --asio --driver 'MOTU Audio ASIO' --seconds 2 --gain -20 --yes

# 3) 若 2) 仍 0 回调，再试"整条输出总线"
build\bin\simpleplayer.exe <曲目>.wav --asio --driver 'MOTU Audio ASIO' --seconds 2 --gain -20 --yes --asio-register-all
```

判读：

- 2) 里 `回调 > 0` ⇒ **修好了**（根因是 timeInfo 应答 + outputReady 轮询）；
- 2) 为 0、而 1) 正常 ⇒ 看 `注册输入` 与 `outputReady` 两行的值：
  - `outputReady 成功 0 次，失败 0 次` ⇒ 一轮都没轮到（可能 `start` 后立刻有回调——那就不是 0 回调，矛盾）；
  - `outputReady 失败 > 0` ⇒ 该驱动不支持这个优化，需另找"点着"手段；
- 3) 才成功 ⇒ 该驱动要求**整条输出总线**交给它（我们已支持，只是默认不开）。
---

## 10. 现场结果（2026-10-29，用户宿主机）：**门控没有发生**，真正生效的是 `init(sysRef)`

### 10.1 实测：`asioMessage` 一次都没被问

在**设备正常**的宿主机上跑对照矩阵（`tools/dev/asio-zero-callback-matrix.ps1`），四种组合**全部 PASS**：

```
基线探针      callbacks=87   （14进/14出）
默认          PASS callbacks=173  注册=14进/2出    outputReady=0  asioMessage=0(7=0)
整条输出总线  PASS callbacks=174  注册=14进/14出   outputReady=0  asioMessage=0(7=0)
不注册输入    PASS callbacks=174  注册=0进/2出     outputReady=0  asioMessage=0(7=0)
不切采样率    PASS callbacks=174  注册=14进/2出    outputReady=0  asioMessage=0(7=0)
```

三点结论：

1. **`asioMessage` 共 0 次** ⇒ 该驱动在我们这条路径上**根本没问** selector 7（也就没有 §2.1 的门控）；
2. **`outputReady` 0 次** ⇒ `start()` 之后回调立刻就到，轮询分支还没轮到执行；
3. **`不注册输入`也 PASS** ⇒ 注册输入通道也不是必要条件。

所以本文 §1 的门控结论，在这台机器/这个驱动版本上**没有发生**。它是否在别的状态（例如通道配置不同、
或是别的调用路径）下发生，目前**没有证据**——§2 的反汇编观测仍然成立，但它的触发条件不止"宿主是谁"。

### 10.2 真正修好的是：`init()` 的 `sysRef` 参数

对照成功探针的**每一处**调用后发现：探针是 `init(GetConsoleWindow())`，而我们是 `init(nullptr)`。
补上之后（`PcmPlaybackOptions::host_window` / `DsdNativeOptions::host_window`；
CLI 传 `GetConsoleWindow()`、GUI 传主窗口 `hwnd`），**四种组合一起变成 PASS**。

数字自洽性校验：驱动报 512 帧、44.1 kHz ⇒ 每秒 **86.13** 次回调；
2 秒理论值 **172**，实测 **173 / 174**（差 1–2 次是首块与收尾）—— **不是"回调空转"，音频真的在流**。

### 10.3 因此保留但标注"未触发"的两处改动

| 改动 | 本驱动实测 | 处置 |
|---|---|---|
| `kAsioSupportsTimeInfo` → 1 | 驱动没问（`asioMessage=0`） | **保留**：符合规范、对会问的驱动必要、无副作用 |
| `start()` 后轮询 `outputReady()` | 未轮到（`outputReady=0`） | **保留**：探针源码明写某些驱动需要它"priming"，我们只在首次回调前调、驱动不支持即停 |
| 注册输入通道 | 不注册也 PASS | **保留但默认值仍需确认**：见 §10.4 |
| `init(sysRef)` | ✅ **生效** | 已默认开启 |

### 10.4 遗留：注册输入到底要不要默认开

`不注册输入` 也 PASS，说明**这台设备**不需要。但 §9.2 里 `--out-only 2` 是 0 回调 —— 两者的差别是
"那次探针注册的是 2 个输出，而这次我们注册 2 个输出但**驱动报 14 通道**"。

⇒ 现有证据不足以判定"注册输入无用"。保守做法：**保留默认开**（成功的组合就是 14 进 + 2 出），
但把 `--asio-no-inputs` 留在文档里，遇到"只支持输出的驱动"时可以关。