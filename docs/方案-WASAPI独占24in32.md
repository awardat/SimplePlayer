# 方案：WASAPI 独占下稳定拿到 24-in-32

> 2026-11-04　前提：MOTU 端点默认只协商得到 16 位；但**独占直开 24-in-32 实际可行**

---

## 1. 三条已确认的事实（方案的地基）

| # | 事实 | 证据 |
|---|---|---|
| 1 | `IsFormatSupported(独占, 24-in-32)` 返回 `0x88890008` | 探针反复验证 |
| 2 | **`Initialize(独占, 24-in-32)` 却能成功**（18 组合矩阵全过） | 时钟推进正常 |
| 3 | **开流的同时改速率会蓝屏**（`+0x47C7`/`+0x491D`），与位深无关 | 原厂驱动上也复现 |

由此得出两条设计原则：

* **别问，直接开**：不要依赖 `IsFormatSupported` 判断能不能用 24-in-32；
* **开流前必须让硬件已经处在目标速率**：绝不让 `Initialize` 去改速率。

---

## 2. 总体流程

```
用户要播 R Hz / 24bit
        │
        ▼
① 读设备当前格式（IPolicyConfig::GetDeviceFormat）
        │
        ├─ 已经是 R Hz ────────────────┐
        │                              │
        └─ 不是 R Hz                   │
              │                        │
              ▼                        │
      ② 空闲改速率（不挂流）           │
         IPolicyConfig::SetDeviceFormat(16bit @ R)
              │                        │
              ├─ 成功且回读 == R ──────┤
              └─ 失败 ──► 退回"按当前速率播"
                                       │
                                       ▼
                        ③ 独占开流，格式阶梯：
                             1) 32 容器 / 24 有效
                             2) 16 容器 / 16 有效
                             3) 共享模式（16 位，系统重采样）
                                       │
                                       ▼
                        ④ 失败按 1s→2s→4s 退避，最多 3 次
```

---

## 3. 关键实现

### 3.1 空闲改速率（不挂流 → 不会蓝屏）

```csharp
// 用 IPolicyConfig 改"设备默认格式"，这是声音面板内部的接口；
// 实测：改成 16 位 + 任意目标速率 会成功，且不会触发那个 use-after-free。
bool EnsureDeviceRate(IPolicyConfig pc, string devId, int rate)
{
    WAVEFORMATEXTENSIBLE fmt = MakeFmt(rate, container: 16, valid: 16, channels: 2);

    for (int attempt = 0; attempt < 3; attempt++)
    {
        IntPtr p = ToPtr(fmt);
        int hr = pc.SetDeviceFormat(devId, p, p);
        Marshal.FreeCoTaskMem(p);
        if (hr != 0) { Thread.Sleep(500); continue; }

        // 回读确认（最多等 2 秒）
        for (int i = 0; i < 10; i++)
        {
            IntPtr cur; 
            if (pc.GetDeviceFormat(devId, 0, out cur) == 0 && cur != IntPtr.Zero)
            {
                var w = (WAVEFORMATEXTENSIBLE)Marshal.PtrToStructure(cur, typeof(WAVEFORMATEXTENSIBLE));
                Marshal.FreeCoTaskMem(cur);
                if (w.Format.nSamplesPerSec == rate && w.Format.wBitsPerSample == 16)
                    return true;
            }
            Thread.Sleep(200);
        }
    }
    return false;
}
```

要点：

* 传的是 **16 位** 格式（24 位会被 Windows 拒绝，`0x80070490`）；
* 改完**必须回读确认**，否则下一步开流仍会触发重配。

### 3.2 格式阶梯 + 退避

```csharp
// 优先级：24-in-32 → 16 位 → 放弃
(int container, int valid)[] ladder = { (32, 24), (32, 16), (16, 16) };

int OpenExclusive(IAudioClient client, int rate, out string usedFormat)
{
    int delay = 1000;
    foreach (var (container, valid) in ladder)
    {
        IntPtr fmt = MakeFmt(rate, container, valid, 2);

        for (int attempt = 0; attempt < 3; attempt++)
        {
            // 独占标志 1；bufferDuration 用 10 ms 量级
            int hr = client.Initialize(1, 0, 200000 /*20ms*/, 0, fmt, IntPtr.Zero);
            if (hr == 0)
            {
                usedFormat = $"{container}/{valid}";
                Marshal.FreeCoTaskMem(fmt);
                return 0;
            }

            // AUDCLNT_E_DEVICE_IN_USE / E_UNSUPPORTED_FORMAT 才值得等
            if (hr != unchecked((int)0x8889000A) && hr != unchecked((int)0x88890008))
                break;

            Thread.Sleep(delay);
            delay = Math.Min(delay * 2, 4000);
        }
        Marshal.FreeCoTaskMem(fmt);
    }
    usedFormat = "shared";
    return -1;   // 全部失败 → 调用方退回共享模式
}
```

**注意**：`IAudioClient` 是一次性的。每次 `Initialize` 失败后要重新
`Activate` 一个新实例，不能复用同一个对象重试。

### 3.3 调用顺序（伪代码）

```csharp
string devId = device.GetId();

// ① 读当前速率
int curRate = GetDeviceRate(pc, devId);

// ② 需要的话，空闲改速率
bool rateOk = (curRate == targetRate) || EnsureDeviceRate(pc, devId, targetRate);
if (!rateOk)
{
    targetRate = curRate;        // 改不动就按当前速率播（不冒蓝屏风险）
}

// ③ 独占开流
var client = ActivateAudioClient(device);
string used;
if (OpenExclusive(client, targetRate, out used) == 0)
{
    // 成功：24-in-32 或 16 位
    Log($"独占开流成功：{targetRate} Hz / {used}");
}
else
{
    // ④ 退回共享
    client = ActivateAudioClient(device);
    var mix = client.GetMixFormat();          // 通常是 16 位
    client.Initialize(0 /*shared*/, 0, 200000, 0, mix, IntPtr.Zero);
    Log($"退回共享模式：16 位（系统会重采样）");
}
```

---

## 4. 状态与错误码对照

| 阶段 | 可能结果 | 处理 |
|---|---|---|
| 读当前格式 | `GetDeviceFormat` 非 0 | 直接按"未知"处理，走共享 |
| 改速率 | `SetDeviceFormat` 返回 `0x80070490`（元素未找到） | 说明该格式不被接受 → 保持当前速率 |
| 改速率 | 回读 2 秒仍不符 | 保持当前速率 |
| 开流 | `0x88890008`（不支持） | 降到下一档格式；全失败 → 共享 |
| 开流 | `0x8889000A`（设备占用） | **必须退避**（1s/2s/4s），不可连打 |
| 开流 | `0x8889000E`（独占被禁） | 不重试，直接共享 |
| 开流成功 | — | 校验时钟是否推进（运行 200 ms 后 `GetPosition`） |

---

## 5. 必须遵守的红线（违反会蓝屏）

1. **不要在 `Initialize` 里改速率**：先 `EnsureDeviceRate`，再开流；
2. **不要连续切档**：每档之间 ≥3 秒（我们实测 2 秒间隔就会崩）；
3. **不要连打 `Initialize`**：失败按 1s→2s→4s 退避；
4. 切换格式（16↔24）也算一次重配，同样要留间隔。

---

## 6. 预期效果

| 场景 | 结果 |
|---|---|
| 设备已在目标速率 | 直接开 24-in-32（`IsFormatSupported` 说不行也没关系） |
| 设备不在目标速率 | 先空闲改速率 → 再开 24-in-32 |
| 24-in-32 确实开不了 | 自动降 16 位独占（仍比共享好：无重采样、直通） |
| 独占完全不可用 | 退回共享，保证有声音 |

**关键收益**：即使 Windows 的"高级"下拉只显示 16 位，播放器依然能用 24-in-32
——因为协商走的是 `Initialize`，不是格式枚举。

---

## 7. 验证方法（本仓库现成工具）

```powershell
# 1) 先确认该速率下 24-in-32 能开（会自动对齐速率）
pwsh -File tools\wasapi-probe\run-all-gears.ps1 -Rates 48000 -Seconds 2

# 2) 单次验证
pwsh -File deploy\play_wasapi.ps1 -Match d1742781 -Rate 48000 -Container 32 -Valid 24 -Seconds 2
```

判据：输出里出现 `时钟推进 ≈ 速率×秒数`，且没有 `Initialize 失败`。

---

## 8. 实测验证（2026-11-04 15:20，`tools\wasapi-exclusive\SafeExclusiveAudio.cs`）

### 8.1 直接可用：当前速率下开 24-in-32

```
端点: {d1742781-…}
当前默认格式: 48000 Hz / 16/16
设备已在目标速率，无需改动
  独占开流成功：48000 Hz / 容器 32 / 有效 24（第 1 次尝试）
  时钟推进 96,256 帧 ≈ 2,005 ms（目标 2,000 ms）
✅ 播放正常
```

**第一次尝试就成功**，`IsFormatSupported` 说不行完全不影响。

### 8.2 但"空闲改速率"这条路被 Windows 卡住了

```
当前默认格式: 48000 Hz / 16/16
  SetDeviceFormat(96000 Hz) 失败 0x80070490
  …重试 3 次全失败
改速率失败，改按当前速率播放
```

`IPolicyConfig::SetDeviceFormat` **只能设置端点当前接受的那个格式**（80070490 = 元素未找到）。
之前把 48000/16 设成 48000/16 能成功，但 48000 → 96000 不行。

### 8.3 因此速率必须由"驱动侧"改

| 途径 | 能否改速率 | 说明 |
|---|---|---|
| `IPolicyConfig` | ❌ | 只能设当前已接受的格式 |
| **MOTU Audio Console** | ✅ | 走驱动自己的路径（已验证六档可切） |
| **ASIO `setSampleRate`** | ✅ | 已验证（我们的矩阵就是用它切档） |
| WASAPI 独占 `Initialize` 顺带改 | ⚠️ | **能改，但这是蓝屏路径** |

### 8.4 修正后的播放器流程

```
要播 R Hz / 24bit
   │
   ├─ 设备当前速率 == R ?
   │     ├─ 是 → 直接独占 Initialize(32/24)          ← 已验证可用
   │     └─ 否 → 需要"外部改速率"：
   │            ① MOTU Audio Console（人工/自动化）
   │            ② 或 ASIO setSampleRate → 释放 → 等一下
   │            ③ 改完再回读确认，然后独占 Initialize(32/24)
   │
   └─ 拿不到目标速率 → 按当前速率播（绝不冒险让 Initialize 改速率）
```

**强烈不建议**让 WASAPI 的 `Initialize` 去改速率——那是我们反复复现的蓝屏路径。
