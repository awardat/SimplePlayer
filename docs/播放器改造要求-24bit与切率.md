# 播放器改造要求（MOTU UltraLite-mk3 Hybrid）

日期：2026-10-29
对象：SimplePlayer 维护者
依据：宿主机实测，见 `docs/宿主机实测-2026-10-29.md`（§3、§5、附录 A/C）

---

## 1. 结论先行

| 需求 | 走哪条路 | 说明 |
|---|---|---|
| 24bit / 24-in-32 播放 | **ASIO** | WASAPI 独占在 AudioSrv 这一层就拒绝 24bit，改播放器也没用 |
| 88.2k / 96k / 176.4k / 192k | **先把设备切到目标倍频组** | 见 §3，跨组协商是蓝屏触发点 |
| 16bit 播放 | WASAPI / ASIO 都行 | WASAPI 独占下 16bit 是唯一稳定可用的位深 |

---

## 2. 位深：WASAPI 只认 16bit

补丁后的实测（MOTU 全部 7 个渲染端点一致，纯格式枚举、不开流）：

| 位深 | 44100 | 48000 | 88200 | 96000 | 176400 | 192000 |
|---|---|---|---|---|---|---|
| 16 | OK | OK | - | - | - | OK（补丁前没有） |
| 24（24 位容器） | - | - | - | - | - | - |
| 24-in-32 | - | - | - | - | - | - |
| 32 | - | - | - | - | - | - |

关键的对照实验：

* **KS 层**用 `KsCreatePin` 按 24-in-32 建流是**成功**的（说明驱动接受）；
* **WASAPI** 用 `IAudioClient::IsFormatSupported` 问同样格式，**一律拒绝**
  （`AUDCLNT_E_UNSUPPORTED_FORMAT`）。

也就是说：24bit 的坎在 **AudioSrv / WASAPI**，不在驱动。
**"播放器强制用 24-in-32"救不了 WASAPI 这条路**，不用在那边花时间。

### 2.1 ASIO 为什么可以

MOTU 的 ASIO 驱动报的采样类型固定是 `ASIOSTInt32LSB`，容器就是 32 位。
驱动内部把 16bit 源样本 `<< 16` 抬进 32bit（反编译 `FUN_000147a4`，实测崩溃点也在
那个函数里）。所以：

* 32 位容器是**唯一**的对外形态，不需要协商；
* 24bit 源 → 在缓冲里 `sample << 8` 写进 int32，就是"24-in-32"，驱动接受；
* 16bit 源 → `sample << 16`。

**结论：24/96 文件用 ASIO 播，按 32 位容器写入即可，不需要改驱动。**

---

## 3. 采样率：开流前必须把设备切到目标倍频组

### 3.1 实测的接受规律（补丁后，16bit）

| 设备当前组 | 44100 | 48000 | 88200 | 96000 | 176400 | 192000 |
|---|---|---|---|---|---|---|
| 44.1/48k | OK | OK | - | - | - | OK |
| 88.2/96k | OK | - | OK | OK | - | OK |

即：**WASAPI 只放行"当前倍频组的那一对速率"，外加 44100 与 192000 两个端点值。**

补丁的作用是把上限从 48000 打开到 192000 —— 补丁前 192000 在任何组都开不了，
现在能开。但它**不会**让驱动因为 WASAPI 的请求去换倍频组。

### 3.2 跨组协商是蓝屏触发点

复现配方（用户实测，可重复）：

* 面板设 **176**，播 **44.1k** 文件 → 驱动把设备协商到 44 → **蓝屏 0xD1**；
* 面板设 **44**，播放时 `--src 4x`（协商到 176）→ 也会崩，但不是每次。

两份转储都停在同一个位置：`MFWAWAVE64 + 0x47C7`（16→32 位转换循环里的
页换池读取）。所以：

> **不要在开流时让驱动做跨倍频组协商。**

### 3.3 建议的做法

1. 开流前用 ASIO `setSampleRate(目标速率)` 把设备切过去，等 ≥3 秒锁时钟；
2. WASAPI 独占没有这个能力，只能在 UI 上提示用户先在 MOTU 面板设好；
3. 切率之后**第一次开流失败就退避**，不要循环重试。

---

## 4. 切率滞后的坑（已实测）

MOTU 驱动对 `setSampleRate` 的反应滞后**一次 init**：本进程里
`setSampleRate(X)` 返回 `ASE_OK`、`getSampleRate` 也回读 X，但通道表与硬件时钟
仍停在上一档，于是本次会话 `bufferSwitch` 一次都不来（`callbacks=0`、
`stalled=1`）。**下一个进程（下一次 ASIOInit）才真正按 X 跑**，首回调 0–16 ms 就到。

证据：同一进程连跑两趟同一速率，第一趟通道表是上一档的、0 回调；第二趟
通道表正确、187 回调。

**建议**：`setSampleRate` 返回后如果拿不到回调，**重建一次流**
（`stop` → `disposeBuffers` → `createBuffers` → `start`），而不是报失败。
注意重建也要遵守 §3.2：跨组的情况下先退避、提示用户。

---

## 5. 不要做的事

| 别做 | 原因 |
|---|---|
| 同一进程里连续给多个格式 `Initialize` | 同一个 `IAudioClient` 成功初始化后再调会返回 `0x88890002`（ALREADY_INITIALIZED），会误判"不支持"；每个格式都要重新 `Activate` |
| 快速 `Stop` → `Initialize` 循环 | 触发 §3.2 的 0xD1 |
| 在 WASAPI 上死磕 24bit | 卡在 AudioSrv，实测无解 |
| 跨全部端点批量开流做自检 | 我们在 15:47 和 16:53 各崩了一次 |

---

## 6. 验收清单（改完之后）

1. 面板设 **96**，播 **24/96** 文件 → 出声、面板显示 96；
2. 面板设 **44**，播 **44.1/16** 文件 → 出声、不崩；
3. 面板设 **176**，播 **44.1** 文件（跨组）→ **明确拒绝或先切率再播**，
   而不是直接开流；
4. 连续播放三首不同速率/位深的曲子，中间不做快速重开 → 不崩。

---

## 7. ASIO 填缓冲的正确写法（实测踩过四个坑）

探针 `asio_host\asio_probe.cpp` 现在是一份**可用的最小参考实现**，
它播放 440 Hz 时 MOTU 的 FFT 分析仪上是单峰、+0.0 cents。四个坑依次是：

### 坑 1：把 `buffers[0]` 复制到 `buffers[1]`

```c
fill(buffers[0], bs);
memcpy(buffers[1], buffers[0], bs * size);   // ✗
```

`buffers[0]` 与 `buffers[1]` 是**连续的两段**，不是同一段的副本。复制等于把
`bs` 个样本循环播放，频谱上会多出 `fs/bs` 的循环周期（44.1k/512 = 86 Hz）。

### 坑 2：两半都写

```c
fill(buffers[0]); fill(buffers[1]);          // ✗
```

`bufferSwitch(index)` 的含义是"**该填 index 这一半**"，另一半正在被硬件播放。
两半都写会把正在播的那半覆盖掉 —— 听感是又脏又抖。

正确：**只填 `buffers[index]`**。

### 坑 3：在回调外面填

在主线程等事件、收到事件后再填缓冲，会和驱动抢时序：回调一返回驱动就可能
开始播那一半，而主线程还在写 —— 听感"正弦 + 很大杂音"。

正确：**在 `bufferSwitch` 里同步填完**，然后再 `outputReady()`。

### 坑 4：所有通道共用一个相位变量

```c
static double phase;                          // ✗ 全通道共用
```

逐通道填充时，通道 0 拿走相位 0–511，通道 1 拿走 512–1023……
每个通道的波形相位都不同。MOTU 内部把多个 ASIO 通道混到 Main Out 时，
叠加出来就不再是单频正弦（实测频谱变成等间距谐波、调音器读到 440 的次谐波）。

正确：**每个输出通道各自一份相位**，都从 0 开始。

### 7.1 最小骨架

```cpp
// ---- 初始化 ----
long minS, maxS, prefS, gran;
asio->getBufferSize(&minS, &maxS, &prefS, &gran);

std::vector<ASIOBufferInfo> infos(nIn + nOut);
for (long i = 0; i < nIn;  i++) { infos[i].isInput = ASIOTrue;  infos[i].channelNum = i; }
for (long i = 0; i < nOut; i++) { infos[nIn + i].isInput = ASIOFalse; infos[nIn + i].channelNum = i; }

ASIOCallbacks cb;
cb.bufferSwitch         = &OnBufferSwitch;      // 见下
cb.sampleRateDidChange  = &OnRateChange;
cb.asioMessage          = &OnAsioMessage;       // kAsioSupportsTimeInfo 要回 1
cb.bufferSwitchTimeInfo = &OnBufferSwitchTimeInfo;
asio->createBuffers(infos.data(), nIn + nOut, prefS, &cb);

// 每个输出通道的容器类型必须问驱动（MOTU 报 ASIOSTInt32LSB）
ASIOChannelInfo ci{};
ci.channel = ch; ci.isInput = ASIOFalse;
asio->getChannelInfo(&ci);

// ---- 回调（RT 线程，不许阻塞/分配） ----
void OnBufferSwitch(long index, ASIOBool)
{
    for (auto& o : outputs) {
        void* buf = o.info.buffers[index];          // 只填这一半
        for (int s = 0; s < prefS; s++) {
            double v = o.amp * sin(o.phase);        // 每通道自己的相位
            o.phase += o.inc;
            writeSample(buf, o.type, s, v);         // Int32LSB: v * 2^31
        }
    }
    asio->outputReady();
}
```

### 7.2 "回调正常、端口指定了、就是不出声"怎么查

探针在同样条件下是能出声的，所以播放器不出声基本就是它自己的问题。
按这个顺序查：

1. **`infos[]` 下标**：输出通道在数组里从 `nIn` 开始。如果按 `channelNum`
   去索引 `infos[]`，就会写到**输入**缓冲里 —— 回调照常、完全静音；
2. **有没有真的写 `buffers[index]`**：打印一次首地址和首个样本值即可确认；
3. **数据是不是零**：增益算两遍、或源没解出 PCM；
4. **`outputReady` 有没有在填完后调**；
5. **相位/时钟**：如果听到的是纯音但音高不对，多半是 `inc` 用的采样率
   和驱动实际速率不一致（`getSampleRate` 要在 `--rate` 设置之后再读）。
