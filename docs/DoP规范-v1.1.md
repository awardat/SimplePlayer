# DoP 规范 v1.1 —— 要点、原文与我们的实现对照

> **用途**：`--dop` 的唯一依据。**任何**关于"DoP 标记放哪、载荷怎么排"的问题都以本页为准，
> 不要凭记忆、也不要凭我们自己的转储（转储只能证明"和我们的设计一致"，证明不了"符合规范"）。
>
> **本地存档**：`res/DoP_openStandard_1v1.pdf`（**不入库**，`res/` 是本地素材区）
> 35,153 字节，SHA256 `F3DEDC5F123F491BDCE9B7EACC0580F34859BFDBB5033670B4506032974877A1`
> —— 拿到任何"另一个版本的 DoP 规范"时先比这个指纹，别把不同版本混着用。
>
> **在线来源**（2026-10-21 取）：
> <https://web.archive.org/web/20120515083952/http://dsd-guide.com/usb-link-dsd-audio-pcm-frames-andreas-koch>
> 标题：*DoP open Standard — Method for transferring DSD Audio over PCM Frames, Version 1.1*；
> 作者：Andreas Koch、Andy McHarg、Rob Robinson（2012-03-30 发布 v1.1）。

---

## 1. 规范原文（Normative，逐字引用）

### 1.1 位域分配（★ 我们踩过的坑就是这一条 ★）

> "DSD has a sample size of 1 bit and a sample rate of 2.8224MHz. In other words the data rate is
> 2.8224Mbits/sec. This is equivalent to 16 bit PCM at 176.4kHz. In order to clearly identify when
> this PCM stream contains DSD and when it contains PCM we will need additional bits. The PCM format
> with the next higher bit rate is 24 bits at a sample rate of 176.4kHz. This gives us 8 bits for
> this marker of identifier."

> "The **8 most significant bits** are used for the DSD marker and alternate with each sample
> between 0x05 and 0xFA. Each channel within a sample contains the same marker. This has been chosen
> to minimize the click that might be experienced when the receiving hardware misinterpretes the data
> as PCM when it really is DSD. If this should happen it would create a tone around 88kHz and roughly
> -34db, nothing harmful and something that most D/A converters would suppress to some degree before
> it even reaches the loudspeaker."

> "The remaining **16 lower bits** are then used for the DSD data, first or oldest bit in slot t0.
> The USB Audio specification assigns each PCM Frame to a specific channel (left, right etc.) and when
> used for DSD streaming each PCM Frame contains only DSD data corresponding to its assigned channel."

### 1.2 128FS 及以上（两种扩展法）

> "1. The solution described above for 64FS DSD can easily be extended for 128FS by simply raising
> the underlying PCM sample rate from 176.4kHz to 352.8kHz. All the marker bytes and bit ordering
> remain the same.
> 2. For those conduits that do not support 352.8kHz (such as AES/EBU) an alternative method can be
> used without raising the PCM sample rate: A PCM channel pair (for instance L/R) is used to transmit
> 128FS DSD for a single DSD channel. The lower PCM frame number contains the 16 older DSD bits in
> the same order as in the 64FS case. The higher PCM frame number in the pair then contains the newer
> 16 DSD bits. **A different marker byte is used to distinguish this method from the first one.**"

⚠️ 第 2 法要求**另一对标记值**（0x06/0xF9）。我们**只实现第 1 法**（升载体率）；
若将来要支持 AES/EBU 式的双帧打包，必须补第二对标记并自报用的是哪一对。

### 1.3 接收端推荐实现（★ 决定了"为什么必须每帧都合法" ★）

> "In order to switch from PCM to DSD mode the receiver has to detect **32 consecutive DSD marker
> bytes on all channels used**."
> "In order to switch from DSD to PCM mode the receiver has to detect **at least 1 single missing DSD
> marker byte in at least 1 channel**."
> "This introduces an additional latency of around 180usec."

⇒ 两条硬约束（都写成判据了）：
1. **`0x05/0xFA` 必须逐帧交替、整条流连续**（含预填与收尾排空）——否则接收端永远凑不满 32 个连续标记；
2. **任何一帧缺标记 ⇒ 立刻掉回 PCM**。所以"裸 0 的空帧"是致命的（我们修过一次：见计划 §8.7-⑫）。

---

## 2. 由此得出的字节布局

24 位字（一个 PCM 帧 = 一个 DSD 通道的 16 个 1 位样本）：

```
bit  23 ............ 16 | 15 ......... 8 | 7 .......... 0
     [ 标记 0x05/0xFA ]  [ DSD t0..t7  ]  [ DSD t8..t15 ]
     最高字节            中字节            最低字节
```

- **标记在最高字节**，取值只能是 `0x05` 或 `0xFA`，**逐帧交替**，同一帧的**所有通道用同一个标记**；
- 载荷 16 位：**时间上最早的那个 1 位样本在 bit15**（"first or oldest bit in slot t0"）；
- 小端 3 字节写盘/写设备时：`w[0] = 低 8 位, w[1] = 中字节, w[2] = 标记`。

在 **32 位容器 + 24 位有效**（本项目的默认，两个端点都只接受这个）里，24 位字**左对齐**：
32 位样本 = `[标记 | DSD 16 位 | 0x00]`，标记落在 **32 位样本的最高字节**
（2026-10-21 真机实测：改对之后 DAC 面板从 `176k PCM` 变成 **`176k DoP`**）。

---

## 3. 常见误读（我们真踩过的，按危害排序）

| # | 误读 | 后果 | 判据 |
|---|---|---|---|
| 1 | **标记放最低字节**（把它当成"附加的 8 位"） | DAC 在自己的位置永远看不到标记 ⇒ 停在 PCM ⇒ 噪声 | `--dsf-info --dump-dop` 的"标记自检"+ 每帧第 3 字节必须 ∈ {0x05, 0xFA} |
| 2 | **每次打包都从标记 0x05 起算** | 奇数次打包 ⇒ 连着两个 0x05 ⇒ 接收端掉锁 | `dop_marker_phase_survives_odd_chunk_boundaries` |
| 3 | **预填/收尾排空写裸 0** | 1 帧缺标记 ⇒ 立刻掉回 PCM（规范 §1.3） | 转储里"低位字为 0 的样本"必须为 0 |
| 4 | 以为 32 位容器要"右对齐" | 标记跑到最低字节，又是误读 1 的变体 | 同上；默认只做左对齐 |
| 5 | 把 128FS 的第二法（0x06/0xF9）与第一法混用 | 接收端判成另一种封装 | 我们只实现第一法，且自报载体率 |

---

## 4. 我们的实现与本页的对应关系

| 规范条目 | 实现位置 | 判据 |
|---|---|---|
| 标记在最高 8 位、逐帧交替 | [`src/io/include/hrp/dop.hpp`](../src/io/include/hrp/dop.hpp) `dop_pack_at` / `dop_marker_for` | `tests/test_dop_pack.cpp`（金标准 `[0xCD, 0xAB, marker]`） |
| 16 位载荷时间顺序（最早在 bit15） | 同上（`hi` 写 `w[1]`） | 金标准 + `dop_roundtrip_is_bit_exact` |
| 32 连续标记才锁 DSD ⇒ 空帧也必须合法 | `DsfDopStream::idle`（`marker<<16 | 0x6969`）+ `WasapiOutput::set_idle` | 转储：裸 0 样本数 = 0 |
| 32 位容器左对齐 ⇒ 标记在最高字节 | `write_interleaved`（`quantize_sample(x, 32, 24)`） | 真机面板 `176k DoP`（2026-10-21） |
| 128FS 第一法（升载体率到 352.8k） | `DsfDopStream::carrier_rate()`（DSD 率 / 16） | `--list` 的 DoP128 行；尚未有 DSD128 素材实测 |

**主张的边界**（写清楚，别过度声称）：我们能证明的是"**交给设备的字节符合 DoP v1.1**"（逐字节 + 规范逐条），
以及"**本机 DAC 于 2026-10-21 认出并进入 DoP 模式**"。**证明不了**所有设备都认——
`0x06/0xF9` 那一族、以及某些厂商的私有变体不在此列。
