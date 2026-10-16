# DurioGUI.exe 逆向分析（第三方工具，随 `res/` 收进来）

> 分析对象：`res/DurioGUI.exe`
> SHA-256：`6ca1d98718d8bf0856a0b9c70ef521bcb3d1700ca6ea3cd223bbf0f10cbb4d0c`
> 大小 114,688 字节；链接时间 2022-08-22 15:34:40 UTC
> 工具：REA + Ghidra 12.1.4（headless，源不可变导入）；本报告区分**观察**、**推断**与**未确证**。
> 起因：用户要求"详细分析 DurioGUI.exe"。

---

## 1. 结论摘要

**它是一个很小的 Win32 音频播放器 GUI（x64 原生，仅 112 KB）**，定位像"设备/格式验证用的参考播放器"：

- **输出**：WASAPI，**独占模式 + 事件驱动**（不是共享模式）；缓冲区按**"至少 90 ms"**自行放大；
- **解码**：**Media Foundation**（`MFSourceReader`）+ 一条**自建的 WAV 加载器**（走 `NtCreateFile`/`NtReadFile`）；
- **UI**：纯 Win32（`CreateWindowExW` + Common-Controls v6），控件是"文件名 / 浏览 / 设备 / 重采样 / 播放 / 停止 / 清空 / 日志列表框 / 时间显示"；
- **最特别的一点**：导入表里**几乎没有系统 API**（KERNEL32 只导入 `GetModuleHandleW`），它自己实现了一层**基于 ntdll 原生 API 的运行时**（内存分配、线程、文件、以及**手工解析 MMDevAPI/combase 的导出**），所有 WASAPI/COM 调用都是运行时解析出来的；
- **只读**：没有导入任何写文件/注册表 API（无 `NtWriteFile`/`WriteFile`/`RegSetValue`）⇒ 不改盘、不写注册表、没有配置持久化。

---

## 2. 身份与出处

| 项 | 值 | 来源 |
|---|---|---|
| 格式 | PE32+ / x64 / **Windows GUI** 子系统 | PE 头（本机解析） |
| SHA-256 | `6ca1d987…cbb4d0c` | `open_binary` |
| 链接时间戳 | 0x6303A210 = **2022-08-22 15:34:40 UTC** | PE 头 |
| 调试记录 | `RSDS` GUID `73E8288369E51441BF4C6FF72037E0FC` age 3 | .rdata `0x19968` |
| **PDB 路径** | **`D:\VSProjects\Durio\x64\Release\DurioGUI.pdb`** | 同上 |
| Rich 头 | 工具构建号 **27412 / 31332 / 31629**（混合）| 0xE8 处，密钥 `0xA7FCD2CF` |
| 节名 | `.text` / `.rdata` / `.data` / `.pdata` / `.rsrc`；另有 `.text$mn`、`.rdata$voltmd`、`.data$zzz` 等 MSVC 惯例名 | 字符串表 + 节表 |
| 清单 | **Common-Controls v6** + `asInvoker`（不请求提权） | 资源 `0x14001f060` |
| 字符串 | Ghidra 定义字符串 130 条；过程 158 个 | `binary_overview` |

**推断**：Visual Studio（MSVC）C++ 项目，`D:\VSProjects\Durio`，x64 Release；Rich 头同时出现 27412（VS2017 15.9 时代）与 31332/31629（VS2022 17.2/17.4 时代）⇒ 链接时混入了不同工具集编译的库（**推断**，产品 ID 映射为启发式）。

**没有**版本信息资源（`.rsrc` 仅 1024 字节，内容是清单，无 `VS_VERSION_INFO`）⇒ 无公司名/产品名可查。

---

## 3. 技术栈：一张"几乎没有导入"的导入表

实际导入表（本机解析，全量）：

| DLL | 函数 |
|---|---|
| KERNEL32.dll | `GetModuleHandleW`（**仅此一个**） |
| USER32.dll | `CreateWindowExW` `RegisterClassExW` `GetMessageW` `DispatchMessageW` `TranslateMessage` `IsDialogMessageW` `SendMessageW` `PostMessageW` `PostQuitMessage` `SetWindowTextW` `GetWindowTextW` `GetWindowTextLengthW` `GetWindowLongPtrW` `MoveWindow` `ShowWindow` `UpdateWindow` `EnableWindow` `EnumChildWindows` `GetFocus` `LoadCursorW` `ChangeWindowMessageFilterEx` |
| GDI32.dll | `CreateFontW` |
| COMDLG32.dll | `GetOpenFileNameW` |
| SHELL32.dll | `DragAcceptFiles` `DragQueryFileW` `DragFinish` |
| ntdll.dll | `LdrLoadDll` `LdrGetProcedureAddress` `LdrUnloadDll` `LdrDisableThreadCalloutsForDll` `RtlInitUnicodeString` `RtlInitAnsiString` `RtlFreeUnicodeString` `RtlDosPathNameToNtPathName_U` `RtlCreateUserThread` `RtlExitUserThread` `RtlLockCurrentThread` `RtlUnlockCurrentThread` `NtCreateFile` `NtReadFile` `NtQueryInformationFile` `NtClose` `NtCreateEvent` `NtWaitForSingleObject` `NtAllocateVirtualMemory` `NtFreeVirtualMemory` `NtSetInformationVirtualMemory` `NtTerminateProcess` `NtdllDefWindowProc_W` `swprintf_s` |

**观察**：`Combase.dll`、`MMDevAPI.dll`、`MFPlat.dll`、`MFReadWrite.dll`、`PROPSYS.dll` 以 **UTF-16 字符串**出现（`0x140018290` 起），并由 `LdrLoadDll` + `LdrGetProcedureAddress` 在运行时解析 ⇒ **这是刻意的"零导入"设计**（不依赖导入表即可完成全部系统调用）。

`FUN_140005450`（`0x140005450`）完整展示了这套做法：

1. `LdrLoadDll(L"MMDevAPI.dll")` + `LdrDisableThreadCalloutsForDll`；
2. 取 `DllGetClassObject` 并**直接调用**（绕过 `CoCreateInstance` 的注册表路径），IID 是
   `A95664D2-9614-4F35-A746-DE8DB63617E6` = **IMMDeviceEnumerator**；
3. `IClassFactory::CreateInstance` → IMMDeviceEnumerator；
4. 再取 `combase.dll` 的 `CoInitializeEx(0, 0xC)`（= **MTA** + `DISABLE_OLE1DDE` + `SPEED_OVER_MEMORY`）、
   `PropVariantClear`、`CoTaskMemFree`。

**推断**：这样写的目的通常是"最小依赖 + 规避基于导入表的静态识别"（**动机不可从二进制观察**，这里只记录事实）。

---

## 4. UI 结构（窗口过程 `FUN_140016e40`，`0x140016e40`）

- 窗口类 `DurioMainWindowClass`，标题 **`Durio GUI`**；`WM_GETMINMAXINFO` 最小 600×400（`0x258`×`0x190`）。
- 控件（`CreateWindowExW`，类名字符串为 `Static`/`Edit`/`Button`/`ComboBox`/`ListBox`，字体 `Segoe UI`）：
  `File Name:` + 编辑框、`Browse` 按钮、`Device:` 组合框、`Resample:` 组合框、`Play`/`Stop` 按钮、`Clear` 按钮、
  **一个 ListBox 当日志窗**、以及 `00:00:00 / 00:00:00` 的时间显示。
- 拖放：`WM_DROPFILES(0x233)` 取路径 → 校验 → 合法则填进编辑框，非法则往日志写
  **`ERROR: Unsupported File.`**；播放期间 `DragAcceptFiles(hwnd, 0)` 关掉拖放。
- 文件对话框：`GetOpenFileNameW`，过滤器 `"Audio File"`，flags `0x81800`（EXPLORER|FILEMUSTEXIST|PATHMUSTEXIST）。
- **命令 ID**：`0x66`=Browse，`0x67`=Play，`0x68`=Stop，`0x6A`=Clear。
- Play 的取值方式（关键）：
  `Device` 组合框 → `CB_GETCURSEL`；`Resample` 组合框 → 索引 0 = **"No Change"**（=0），否则查表取速率；
  位深组合框 → `idx*8 + 8` ⇒ **16 / 24 / 32 Bit**（与字符串 `16Bit`/`24Bit`/`32Bit` 一致）；
  然后 `RtlCreateUserThread(...)` **启动播放线程**。
- Stop 只是把 `DAT_14001dd68 = 1`（一个标志）；真正的停止由播放线程在进度回报时读到该标志后自行退出。
- **工作线程 → UI 的自定义消息**：
  | 消息 | 含义 |
  |---|---|
  | `0x465` | 开始播放（禁用输入控件、启用 Stop、关闭拖放，日志 `Play Start.`） |
  | `0x466` | 播放结束（恢复控件，日志 `Play End.`） |
  | `0x467` | 进度回报（位置/总长；顺带读回"是否停止"） |
  | `0x468` | 错误（送进状态码转译器 `FUN_140016c70`） |
  | `0x469` | 实际播放格式，打印 `Play Format: %d Channels %d Bits %dHz (%s)` |
- 进度刷新做了节流：位置增量 < `0x989681`（= 10,000,001）时不刷 UI。
  **推断**：单位为 100 ns ⇒ 约 **1 秒**刷新一次（未确证）。

**状态码表**（由 `FUN_140016c70` 的 switch 还原，`0x876Fxxxx`/`0x8770xxxx` 是它自己的错误域）：

```
0x876E0001..0006  WASAPI Init Failed      0x876E0007..000E  Device Init Failed
0x876E000F        Device Timeout          0x876E0010        Device Buffer Failed
0x876E0011        User Terminated         0x876F0002/3/6    Invalid Wav Format
0x876F0004        Load Wav File Failed    0x876F0005        Unsupport Wav Format
0x87700001        Decoder Init Failed     0x87700000/2      Decoder File Failed
0x87700004        Unsupport Format        其它              Play Error, Code: %08llX
```

---

## 5. 播放路径：独占 + 事件驱动 + 自动降位深 + 页预取

`FUN_1400058e0`（`0x1400058e0`）是 WASAPI 建立与渲染循环，逐条观察：

1. `IMMDevice::Activate(IID_IAudioClient, CLSCTX_ALL=0x17, …)`（IID 在 `0x1400194A8`）；
2. `IAudioClient::GetDevicePeriod()`（vtable +0x48）；
3. **`IsFormatSupported(shareMode = 1, &wfx, …)`** —— `1` = **AUDCLNT_SHAREMODE_EXCLUSIVE**；
   失败（`0x88890008` = `AUDCLNT_E_UNSUPPORTED_FORMAT`）时**逐次把位深减 8**（直到 16 位）再试；
4. 缓冲区时长从 4096 帧起每步 +4096，**直到 ≥ 90 ms**（`900000` 个 100 ns 单位）才停；
5. **`Initialize(shareMode = 1, flags = 0x40000, hnsBufferDuration, hnsPeriodicity, &wfx, 0)`**
   —— `0x40000` = `AUDCLNT_STREAMFLAGS_EVENTCALLBACK` ⇒ **独占 + 事件驱动**；
6. `NtCreateEvent(..., 1 /*手动重置事件*/)` → `SetEventHandle` → `GetService(IID_IAudioRenderClient)`；
7. 循环：`NtWaitForSingleObject(event, 0, -2×period)` → `GetBuffer(frames)` → 拷贝/清零 → `ReleaseBuffer(frames, 0)`；
   等待失败 ⇒ `Device Timeout`；
8. **循环内两次 `NtSetInformationVirtualMemory(GetCurrentProcess(), 0/1, …)`**：
   类 0 = 预取（prefetch）、类 1 = 页优先级 ⇒ 把刚拿到的音频缓冲范围**预取进内存并提高页优先级**，
   降低播放中的缺页风险（**这是很讲究的实时性细节**）；
9. 结束：`IAudioClient::Stop()`（+0x58）→ 逐个 Release → `NtClose(event)`。

配套字符串：`Play Error, WASAPI Init Failed.`、`Device Init Failed.`、`Device Timeout.`、
`Device Buffer Failed.`、`Play End, User Terminated.`、`Play Format: %d Channels %d Bits %dHz (%s)`
（`%s` 取 `IEEE FLOAT` 或 PCM ⇒ 它会**如实报告最终协商到的格式**，而不是只报用户的选择）。

**推断**：位深降级 + "No Change" 选项的组合含义是"请求独占格式，做不到就退让，并把退让结果打出来"。

---

## 6. 解码路径（完整链路，逐段有证据）

整条链是"**播放前把整个文件解码 + 重采样进内存**，播放时只做 memcpy"：

```
文件 → MF Source Reader（解码）         FUN_1400067d0    → float32 缓冲
     → MF Audio Resampler MFT（重采样） FUN_140006e40    → 目标速率缓冲
     → float→int32 / 24→32 左对齐       FUN_1400150d0    → + 重写格式头
     → NtAllocateVirtualMemory 整段缓冲 → memcpy 进 WASAPI 独占缓冲
```

### 6.1 MF 初始化（`FUN_1400061e0`）

手工 `LdrLoadDll` 四个 DLL 并逐个解析函数指针，**缺任何一个就报 `Decoder Init Failed`**（`0x87700001`）：

| DLL | 解析出的函数 |
|---|---|
| `combase.dll` | `CoInitializeEx`（随后调用 `(0, 0xC)` = MTA）、`CoTaskMemFree`、`CoUninitialize`、`CoCreateInstance`、`PropVariantClear` |
| `MFPlat.dll` | `MFTEnumEx`、`MFCreateMediaType`、`MFCreateWaveFormatExFromMFMediaType`、`MFCreateAlignedMemoryBuffer`、`MFCreateSample`、`MFInitMediaTypeFromWaveFormatEx`、`MFShutdown`、`MFStartup` |
| `MFReadWrite.dll` | `MFCreateSourceReaderFromURL` |
| `PROPSYS.dll` | `PropVariantToInt64` |

### 6.2 格式转换（`FUN_1400150d0`）★ 这一段对"听感"最关键 ★

1. 调 `FUN_1400067d0` 用 **Source Reader 把整段音频读进一块 `NtAllocateVirtualMemory` 缓冲**（失败即 `NtFreeVirtualMemory(..., 0xc000)` 回收）；
2. **若解码结果是 IEEE float**（判据：SubFormat 第一个 DWORD == 3，`0x140015182: CMP dword ptr [RSP+0x50], 0x3`）
   ⇒ **就地转成 int32 并把 SubFormat 改写成 PCM**。反汇编逐条
   （★ **这一段的结论以汇编为准：我先按伪代码读出的"NaN / -0.0"是误读，已纠正**）：

   ```
   0x1400151c0: MOVSS XMM0,[RCX]          ; f
   0x1400151c4: COMISS XMM0,XMM1          ; 与 1.0 比较
   0x1400151c7: JC 0x1400151d0
   0x1400151c9: MOV EAX,0x7fffffff        ; f >= +1.0 → +INT32_MAX（正满幅）
   0x1400151d0: COMISS XMM2,XMM0          ; 与 -1.0 比较
   0x1400151d3: JC 0x1400151dc
   0x1400151d5: MOV EAX,0x80000000        ; f <= -1.0 → INT32_MIN（负满幅）
   0x1400151dc: UCOMISS XMM0,XMM3 ; f == 0 → 写 0（避免 -0.0）
   0x1400151e7: MULSS XMM0,XMM4           ; f * 2^31
   0x1400151eb: CVTTSS2SI EAX,XMM0        ; **截断**（不是四舍五入）
   0x1400151ef: MOV dword ptr [RCX],EAX   ; 以 4 字节整数写回原缓冲
   ```
   ⇒ **float32 → int32：截断取整、过载钳到 ±满幅、无抖动、无噪声整形**
   （对比：我们的量化是"可逆缩放 + 左对齐 + 误差 ≤ 0.5 LSB"，并有用例盯住）。
3. **若源是 24 位**（`0x1400151ff: CMP word ptr [RSP+0x46], 0x18`）⇒ 从缓冲尾部往前把 3 字节小端读成整数后 `SHL ECX,8`，
   以 4 字节写回 ⇒ **24 位左对齐进 32 位容器**，输出字节数 `(bytes/3)*4`；
4. 重写格式头为 `WAVE_FORMAT_EXTENSIBLE`：`cbSize=22`、`wBitsPerSample=32`、`nBlockAlign=channels*4`、
   `dwChannelMask` = `0x3`(2ch)/`0x33`(4ch)/`0x3F`(6ch)。

   ★ **可疑点（未确证）**：24 位分支同时声明 **`wValidBitsPerSample = 32`**
   （`0x14001529e: MOV dword ptr [RSP+0x48], 0x200016` ⇒ 字节 `16 00 20 00` = cbSize 22 / valid 32），
   而数据是"24 位左对齐"。若驱动按 32 位满幅解释，电平会高 48 dB；既然听感正常 ⇒
   **推断**驱动只取高 24 位。这正是我们"**32 位容器 + 24 位有效**"那条判据的镜像
   （我们是反过来做的：容器 32、有效 24、低 8 位恒为 0，有单测盯着）。

### 6.3 重采样（`FUN_140006e40`）★ 确认是**软件**重采样 ★

- `CoCreateInstance(&CLSID_CResamplerMediaObject /* 0x140018248 */, 0, 1, &IID_IMFTransform /* 0x140018238 */, &p)`
  ⇒ **显式创建 Media Foundation 的 Audio Resampler MFT**
  （★ 我先前"没找到重采样器"的判断被推翻：GUID 在文件里，而且**真的被创建并使用**）；
- `MFCreateMediaType` ×2 + `MFInitMediaTypeFromWaveFormatEx(in, wfx_in, 0x28)` / `(out, wfx_out, 0x28)`
  ⇒ 输入/输出都是 **WAVEFORMATEXTENSIBLE（40 字节）**；
- `[IMFTransform+0x78]` = **SetInputType**、`[+0x80]` = **SetOutputType**、
  `[+0xB8]`（0x10000000 / 0x10000003）= **ProcessMessage(FLUSH / START_OF_STREAM)**；
- 输出缓冲按速率比一次性 `NtAllocateVirtualMemory`（`total_in × out_rate/in_rate + 0.5`，向上取整再加 `0x1000`）；
  失败 ⇒ `0x87700003` = **Decoder File Failed**；
- 循环：`Lock`(媒体缓冲) → `thunk_FUN_140002e9f`(拷贝输入) → `Unlock` → `SetCurrentLength` → 设 sample 时间/时长
  → **`[+0xC0]` = ProcessInput** → `FUN_140006cb0`（ProcessOutput 循环，把输出累积进大缓冲）；
- 收尾再发两次 `ProcessMessage` 排空（drain）取最后一段；释放全部 COM 对象并 `LdrUnloadDll` ×4。

**因此 `Resample:` 组合框的真实含义**：要求"**用 MF 的重采样器把整段素材重采样到指定速率**"，
而不是把 SRC 交给驱动。（`MFTEnumEx` 被解析但**未见于调用** —— 未确证。）

**另**：`.wav` 还有一条**自建加载器**的痕迹（`NtCreateFile`/`NtReadFile`/`NtQueryInformationFile`
+ `RtlDosPathNameToNtPathName_U`，以及独立错误码 `Load Wav File Failed`/`Invalid Wav Format`/`Unsupport Wav Format`），
另有 UTF-16 字符串 `flac` ⇒ 非 WAV 走 MF（含系统 FLAC 解码器）。
**推断**：两条路并存，各有独立错误码（**未确证：优先级与各自支持范围**）。


---

## 7. 对 HRPlayer 有参考价值的点

1. **独占 + 事件驱动 + "至少 90 ms 缓冲"** 是一个务实组合：大缓冲牺牲延迟换稳定性，说明作者的目标是"验证音质/格式"而不是交互式低延迟。
2. **`NtSetInformationVirtualMemory` 预取 + 页优先级**：我们的 WASAPI 路径没有这一步。它针对的是"长跑时偶发缺页导致欠载"这一类问题，值得作为可选优化记录（我们已有欠载计数可做对照）。
3. **格式退让要如实报告**：它把自己降级后的**实际**格式打出来（`Play Format:`）。这正是我们已经在做的"自报"——可以互相印证。
4. **`--rate` 之类的"用户意图 vs 设备能力"分离**：它的 UI 用的是"No Change/16/24/32 Bit + 速率"两维，而不是"目标采样率"一维 —— 与我们 `--rate/--bits/--valid-bits` 的语义划分可以对照。
5. **零导入的运行时不建议模仿**：可读性/可维护性代价极高，但"只依赖一个明确的 DLL 加载通道"这一点在**我们自己的排障**里有对应物（我们的 `probe`/`--list` 就是显式探测，而不是隐式依赖）。

---

## 8. 未确证 / 未知

- `Resample` 组合框的**完整速率列表**（本次未读出 `.data` 中的表；只确证索引 0 = "No Change"、位深 = 16/24/32）；
- `wValidBitsPerSample = 32` 与"24 位左对齐数据"组合在**具体驱动上的实际解释**（推断只取高 24 位）；
- 进度节流阈值 `10,000,001` 的**单位**（推断为 100 ns = 1 s）；
- 是否支持 DSD/DoP、是否有音量控制（未见 `IAudioEndpointVolume`/`ISimpleAudioVolume` IID ⇒ **推断为没有**）；
- 作者的**动机**（为什么零导入）不可从二进制观察；
- `.wav` 自建加载器与 MF 解码器**两条路的优先级与分工**；
- MF Source Reader 请求的**确切输出类型**（从 float 转换分支可推它拿到的是 IEEE float，但请求细节未展开）。

---

## 9. 证据索引

| 观察 | 证据 / 地址 |
|---|---|
| 导入表全量、节表、时间戳、Rich 头、RSDS/PDB | 本机 PE 解析（`res/DurioGUI.exe`） |
| 概览（段/过程/字符串计数） | `ev_145b123d…`（`binary_overview`） |
| 130 条字符串（含 UI 文案、错误文案、DLL 名、清单） | `ev_47d80788…`（`list_strings`） |
| 错误码→文案转译器 | `ev_c4bbac4b…`（`analyze_function 0x140016c70`） |
| 窗口过程（控件/命令 ID/自定义消息） | `ev_83c6792f…`（`procedure_pseudo_code 0x140016e40`） |
| MMDevAPI/combase 手工加载 | `ev_7c3096ff…`（`procedure_pseudo_code 0x140005450`） |
| WASAPI 独占/事件驱动/降位深/页预取/渲染循环 | `ev_10f16056…`（`procedure_pseudo_code 0x1400058e0`） |
| **解码→转换链**（float→int32 截断、24→32 左对齐、格式头重写） | `ev_e033cc11…`（伪代码）+ `ev_15516019…`（**反汇编，结论以此为准**） |
| MF 初始化（四 DLL + 19 个函数指针） | `ev_9addeb5b…`（`procedure_pseudo_code 0x1400061e0`） |
| **MF 重采样器 MFT 的创建与调用**（SetInput/OutputType、ProcessMessage、ProcessInput） | `ev_8f4442cf…`（`procedure_pseudo_code 0x140006e40`） |
| `CLSID_CResamplerMediaObject` 引用点 | `ev_e6a0c020…`（`xrefs 0x140018248`） |
| 字符串 `MMDevAPI.dll` 交叉引用 | `ev_2601392e…`（`xrefs 0x140018290`） |
| `IAudioRenderClient` IID 交叉引用 | `ev_0115b9b9…`（`xrefs 0x1400194B8`） |
| `MFTEnumEx` 字符串交叉引用 | `ev_77ff77de…`（`xrefs 0x140018370`） |
| MF 初始化的调用者 | `ev_90d83096…`（`procedure_callers 0x1400061e0`） |

---

## 10. 深挖补充（2026-10-16，第二轮）

> 本轮用 REA（Ghidra 12.1.4 headless，同一 SHA-256 `6ca1d987…`）答掉 §8 的若干未确证项，并纠正/补充 §6 的细节。
> 所有 `ev_*` 是本轮的证据 ID；**常量一律在 `C:\tools\mingw64\x86_64-w64-mingw32\include` 的头文件里核对过**（不靠记忆）。

### 10.1 `Resample:` 组合框的完整速率表（回答 §8 第 1 条）

**观察**：UI 初始化函数 `FUN_140015ad0`（`0x140016760` 属于它）里，Resample 组合框（`DAT_14001d710`）被这样填充（`ev_7ad1cb48…`）：

```c
SendMessageW(DAT_14001d710, 0x14b, 0, 0);              // CB_RESETCONTENT
SendMessageW(cb, 0x143, 0, 0x140018500);               // CB_ADDSTRING "No Change"
DAT_14001db10 = 0xac44;    _DAT_14001db14 = 48000;     // 44100, 48000
_DAT_14001db18 = 0x15888;  _DAT_14001db1c = 96000;     // 88200, 96000
_DAT_14001db20 = 0x2b110;  _DAT_14001db24 = 0x2ee00;   // 176400, 192000
do { swprintf_s(local_108, 0x80, L"%dHz");             // ← 逐项格式化
     SendMessageW(cb, 0x143, 0, (LPARAM)local_108);
     uVar3 += 4; } while (uVar3 < 0x18);               // 6 次
SendMessageW(cb, 0x14e, 0, 0);                          // CB_SETCURSEL(0)
```

**结论（速率表，7 项）**：`No Change` → **44100 → 48000 → 88200 → 96000 → 176400 → 192000** Hz。
- 表是一个 **`int[6]`，基址 `0x14001db10`、步长 4 字节**；这 6 个值是在**运行时**由立即数写入的 —— 该地址在文件镜像里是**全 0**（`read_bytes 0x14001db10` 32 字节全零，`ev_99c7255b…`），所以"表内容"来自代码立即数而不是数据段。
- **消费点在窗口过程内**：`xrefs 0x14001db10` → `0x140016778 / 0x140016782 / 0x1400167d1`（初始化写入）与 **`0x140016f6f / 0x140016f76`**（窗口过程 `0x140016e40` 内）；`0x140016f6f` 的指令是 `LEA RAX,[0x14001db10]`（`ev_00e0bc03…`）⇒ 与 §4 的"Play 时按索引查表取速率"一致。
- **限制**：Ghidra 伪代码把 `swprintf_s` 的可变参数丢了（显示为 `L"%dHz"` 无实参）；"6 个立即数 ↔ 6 次 `CB_ADDSTRING`"是**计数与形态上的一致**，逐条汇编核对未做（标注为未确证项，见 10.6）。

### 10.2 它向 MF 请求的解码输出类型（回答 §8 第 7 条）

**观察**：`FUN_1400067d0`（源读取循环，`ev_154d2fa7…`）里创建媒体类型并要求 PCM：

```c
(*(param_1 + 0x50))(&type);                                  // MFCreateMediaType
(*(*type + 0xc0))(type, &DAT_140018208, &DAT_140018228);     // SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Audio)
(*(*type + 0xc0))(type, &DAT_140018218, &DAT_1400181f8);     // SetGUID(MF_MT_SUBTYPE,   KSDATAFORMAT_SUBTYPE_PCM)
(*(*reader + 0x38))(reader, 0xfffffffd, 0, type);            // SetCurrentMediaType(FIRST_AUDIO_STREAM, …)
(*(*reader + 0x30))(reader, 0xfffffffd, &type);              // GetCurrentMediaType（取回**实际**协商结果）
```

`read_bytes 0x1400181f8`（64 字节，`ev_c11382b4…`）解出 4 个连续 GUID，**全部在本机头文件核对过**：

| 地址 | 字节（小端） | GUID | 本机出处 |
|---|---|---|---|
| `0x1400181f8` | `01000000-0000-1000-8000-00AA00389B71` | `KSDATAFORMAT_SUBTYPE_PCM`（= `MFAudioFormat_PCM`） | `mmreg.h:2128`、`ksmedia.h:622` |
| `0x140018208` | `48eba18e-f8c9-4687-bf11-0a74c9f96a8f` | `MF_MT_MAJOR_TYPE` | `mfapi.h:554` |
| `0x140018218` | `f7e34c9a-42e8-4714-b74b-cb29d72c35e5` | `MF_MT_SUBTYPE` | `mfapi.h:555` |
| `0x140018228` | `73647561-0000-0010-8000-00AA00389B71` | `MFMediaType_Audio`（"auds"） | `mfapi.h:627`、`ksmedia.h:515`、`uuids.h:15` |

**结论**：它**明确请求 PCM 输出**（不是 float）。但这与 §6.2 的"若解码结果是 IEEE float ⇒ 就地转 int32"并不矛盾 —— 那是 `SetCurrentMediaType`（请求）与 `GetCurrentMediaType`（实际）之间的差别：**请求 PCM，但仍为"实际拿到 float"留了处理路径**。这条恰好补上了 §8"未确证：MF Source Reader 请求的确切输出类型"。

### 10.3 解码循环对两个状态位的处理（新发现）

同一函数里，读取循环用 `IMFSourceReader::ReadSample` 的 `actualStreamFlags` 做分支：

```c
if ((flags & 0x20) != 0) goto <失败：0x87700003 Decoder File Failed>;
if ((flags & 0x2)  != 0) goto <成功：拷贝剩余数据、返回>;
```

按本机 `mfreadwrite.h:124-130` 核对：
- `0x2` = `MF_SOURCE_READERF_ENDOFSTREAM` ⇒ **流结束 = 正常退出**；
- `0x20` = `MF_SOURCE_READERF_CURRENTMEDIATYPECHANGED` ⇒ **解码途中"当前媒体类型变了"就直接判失败**。

**含义（推断）**：它不做"类型变化后重新协商"，宁可失败。这与它"播放前把整段解码进内存、播放时只做 memcpy"的整体设计一致：解码阶段的任何不确定性都在播放前终止掉，而不是带到播放里。
（`0x100` 才是 `STREAMTICK` —— 我最初把它误读成 tick，头文件核对后纠正。）

### 10.4 整段缓冲的分配公式（补充 §6.1）

`FUN_1400067d0` 用 `MF_PD_DURATION`（100 ns 单位）与 `nSamplesPerSec` 反推帧数并一次性分配：

```c
frames = (duration_100ns / 1e7) * nSamplesPerSec + 0.5;      // 四舍五入
bytes  = frames;                                              // 先按帧数
bytes += (nBlockAlign - bytes % nBlockAlign) % nBlockAlign;    // 补齐到块对齐
if (wBitsPerSample == 0x18) bytes = bytes / 3 * 4;             // 24 位 → 左对齐进 32 位容器
local_58 = (bytes & ~0xFFF) + 0x1000;                          // 页对齐向上取整
NtAllocateVirtualMemory(-1, &p, 0, &local_58, 0x3000 /*COMMIT|RESERVE*/, 4 /*PAGE_READWRITE*/);
```

**含义**：`bytes / 3 * 4` 这一步是 §6.2"24 位左对齐进 32 位容器"的**独立旁证**（在分配阶段就把 3 字节样本折成 4 字节）。量级：1 小时 24bit/96k 立体声 ≈ `3600×96000×2×4 B = 2.76 GB` 常驻 —— 这就是"不做实时处理、只推流"路线的代价，也是我们（流式读取）与它的根本差别。

### 10.5 `wValidBitsPerSample` 那条可疑点的现状

§6.2 的"★ 可疑点（未确证）"本轮**没有**新的直接证据：它发生在重写格式头的那段（`FUN_1400150d0`），本轮未重新分析该函数。该条仍然保持"推断：驱动只取高 24 位"，**未升级为确证**。

### 10.6 本轮之后仍然未确证的（更新 §8）

| 项 | 状态 |
|---|---|
| `swprintf_s` 的逐项实参（速率字符串与表项一一对应） | **未核对汇编**（伪代码丢 vararg；只有计数与形态一致） |
| `.wav` 自建加载器与 MF 解码器两条路的优先级/分工 | 仍未确证（本轮未涉及） |
| 进度节流阈值 `10,000,001` 的单位（推断 100 ns = 1 s） | 仍未确证 |
| `wValidBitsPerSample = 32` + 24 位左对齐在真实驱动上的解释 | 仍未确证（见 10.5） |
| 进度/位置的取回方式、`Stop` 标志的可见性（跨线程） | 未分析 |

### 10.7 对 SimplePlayer 的直接含义（对照，不是要照抄）

1. **速率表本身没有"跟随设备能力"**：它给的是 6 个固定档 + "No Change"。设备不支持时怎么办，要看 §5 的退让逻辑（独占协商失败时降位深，不降采样率）—— 也就是说**采样率不被支持时它不会自动改**，而是让 `IsFormatSupported` 失败。这正是我们"要么等于源格式，要么明确失败"（README 不变量 2）的实例。
2. **"整段解码 + 一次性分配"是路线选择**，不是缺陷：它换来播放期只做 `memcpy`。我们走**流式**（`wav_reader` 分块 + `ChannelState` 历史窗口），代价是要处理边界与状态；收益是内存与"任意长素材"。
3. **它在解码期拒绝任何"类型变化"**（10.3），等价于我们"不允许静默转换"的姿态 —— 可以作为我们 M1 里"协商失败就退出非 0 并说清原因"的同类参照。

