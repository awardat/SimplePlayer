// WASAPI 独占输出（M1）—— 见 include/hrp/wasapi_pcm.hpp 的说明
//
// 与旧仓库（reference/wasapi_output-完整版.cc）的三处**有意差异**：
//   1. **只做独占**：不提供共享模式回退（共享下格式由系统混音器决定，等于替用户改信号）；
//   2. **协商只降位深，不改采样率/通道数**：改采样率意味着改音高，那必须由我们显式重采样，
//      不属于"格式协商"（不变量 2：要么等于源格式，要么明确失败）；
//   3. **转储改名 SP_DUMP_PCM 并走宽字符**（旧代码 `GetEnvironmentVariableA`/`CreateFileA`
//      在非 ASCII 路径下会失败）。
//
// 从旧仓库**必须保留**的经验（都是踩出来的）：
//   · 独占模式下 `GetCurrentPadding` 的语义不是"未播放帧数"（Initialize 后就返回整个缓冲）
//     ⇒ 可用空间恒为 0 ⇒ 永不写数据 ⇒ 看起来像"设备没有时钟"。独占时直接整块可写。
//   · 起播前先填满静音，否则首帧事件迟到 → 起播欠载。
//   · `Start()` 的返回值必须检查：失败时设备永不消费缓冲，症状像"设备不消费"。
//   · `Initialize` 失败可能是周期不是整数帧（AUDCLNT_E_BUFFER_SIZE_NOT_ALIGNED），
//     按实际缓冲帧数反算 duration 重试一次；再不行退回设备默认周期。
//   · `AUDCLNT_E_DEVICE_IN_USE`（0x8889000A）极易误判成"格式不支持"。

#include <hrp/wasapi_pcm.hpp>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <string>
#include <thread>
#include <vector>

#include <hrp/pcm_format.hpp>
#include <hrp/utf8_path.hpp>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
// ★ INITGUID 必须在第一次包含这些头之前定义 ★
// MinGW / Windows SDK 的头用 `DEFINE_GUID` **声明** `CLSID_MMDeviceEnumerator`、
// `IID_IMMDeviceEnumerator`、`IID_IAudioClient`、`IID_IAudioRenderClient` 等常量；
// 不加 INITGUID 时它们只是 extern 声明，链接期找不到定义
// （实测：`undefined reference to 'IID_IAudioClient'`）。加了它，这些常量在本 TU 里被**定义**，
// 也就不需要 uuid 库。只在本 TU 里这么做 —— 两个 TU 同时定义会撞符号。
#define INITGUID
#include <windows.h>

#include <audioclient.h>
#include <endpointvolume.h>   // 端点音量（只读诊断）
#include <mmdeviceapi.h>
#include <propidl.h>
#endif

namespace hrp::io {

bool bits_mode_to_format(unsigned bits_mode, unsigned& container_bits, unsigned& valid_bits) {
    switch (bits_mode) {
        case 16: container_bits = 16; valid_bits = 0; return true;
        case 24: container_bits = 24; valid_bits = 0; return true;
        case 32: container_bits = 32; valid_bits = 0; return true;
        // "24 in 32"：容器 32、有效位 24（数据左对齐补零）
        case kBitsMode24In32: container_bits = 32; valid_bits = 24; return true;
        default: return false;   // 0 = 旁通、1 = auto，都不是"显式档"
    }
}

namespace {

#ifdef _WIN32

std::string hex(HRESULT hr) {
    char b[24];
    std::snprintf(b, sizeof(b), "0x%08lX", static_cast<unsigned long>(hr));
    return b;
}

void note(std::string& s, const char* msg) {
    if (!s.empty()) {
        s += "；";
    }
    s += msg;
}

// 子格式 GUID（标准值，不依赖 ksmedia.h）：
//   KSDATAFORMAT_SUBTYPE_PCM       = 00000001-0000-0010-8000-00AA00389B71
//   KSDATAFORMAT_SUBTYPE_IEEE_FLOAT= 00000003-0000-0010-8000-00AA00389B71
const GUID kSubPcm = {0x00000001, 0x0000, 0x0010,
                      {0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71}};
const GUID kSubFloat = {0x00000003, 0x0000, 0x0010,
                        {0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71}};

// PKEY_Device_FriendlyName = {a45c254e-df1c-4efd-8020-67d146a850e0}, 14
const PROPERTYKEY kPkeyFriendlyName = {
    {0xa45c254e, 0xdf1c, 0x4efd, {0x80, 0x20, 0x67, 0xd1, 0x46, 0xa8, 0x50, 0xe0}}, 14};

// 默认独占缓冲：40 ms（100ns 单位）。播放不需要低延迟，更大的缓冲能吸收调度抖动与磁盘尖峰。
constexpr std::int64_t kDefaultBufferHns = 400000;

struct ComGuard {
    HRESULT hr = E_FAIL;
    bool owned = false;
    ComGuard() {
        hr = ::CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        owned = SUCCEEDED(hr);
        if (hr == RPC_E_CHANGED_MODE) {
            // 已经以别的模式初始化过：可以用，只是不由我们负责反初始化
            hr = S_OK;
            owned = false;
        }
    }
    ~ComGuard() {
        if (owned) {
            ::CoUninitialize();
        }
    }
    [[nodiscard]] bool usable() const { return SUCCEEDED(hr); }
};

[[nodiscard]] WAVEFORMATEXTENSIBLE make_wfx(unsigned channels, unsigned rate, unsigned bits,
                                            unsigned valid_bits, bool is_float) {
    WAVEFORMATEXTENSIBLE w{};
    w.Format.wFormatTag = WAVE_FORMAT_EXTENSIBLE;
    w.Format.nChannels = static_cast<WORD>(channels);
    w.Format.nSamplesPerSec = rate;
    w.Format.wBitsPerSample = static_cast<WORD>(bits);
    w.Format.nBlockAlign = static_cast<WORD>(channels * (bits / 8u));
    w.Format.nAvgBytesPerSec = rate * w.Format.nBlockAlign;
    w.Format.cbSize = sizeof(WAVEFORMATEXTENSIBLE) - sizeof(WAVEFORMATEX);
    w.Samples.wValidBitsPerSample =
        static_cast<WORD>((valid_bits == 0 || valid_bits > bits) ? bits : valid_bits);
    w.dwChannelMask = (channels == 1) ? SPEAKER_FRONT_CENTER : SPEAKER_FRONT_LEFT | SPEAKER_FRONT_RIGHT;
    w.SubFormat = is_float ? kSubFloat : kSubPcm;
    return w;
}

// 解析 WAVEFORMATEX/EXTENSIBLE。
// ★ 注意：**不**用 wValidBitsPerSample 覆盖 bits ★ —— bits 是**容器**位宽（决定每样本几字节、
// 字节怎么排），有效位宽是另一个属性。混为一谈会让调用方按错误宽度写数据
// （把"32 位容器 + 24 位有效"当成 24 位 = 3 字节/样本 ⇒ 整体错位）。
void describe(const WAVEFORMATEX* f, unsigned& channels, unsigned& rate, unsigned& bits,
              bool& is_float) {
    channels = 0;
    rate = 0;
    bits = 0;
    is_float = false;
    if (f == nullptr) {
        return;
    }
    channels = f->nChannels;
    rate = f->nSamplesPerSec;
    bits = f->wBitsPerSample;
    if (f->wFormatTag == WAVE_FORMAT_EXTENSIBLE) {
        const auto* ext = reinterpret_cast<const WAVEFORMATEXTENSIBLE*>(f);
        is_float = (::IsEqualGUID(ext->SubFormat, kSubFloat) != 0);
    } else if (f->wFormatTag == WAVE_FORMAT_IEEE_FLOAT) {
        is_float = true;
    }
}

[[nodiscard]] IMMDevice* find_device(IMMDeviceEnumerator* en, const std::string& id,
                                     std::string* error) {
    IMMDevice* dev = nullptr;
    HRESULT hr = S_OK;
    if (id.empty()) {
        hr = en->GetDefaultAudioEndpoint(eRender, eConsole, &dev);
        if (FAILED(hr) && error != nullptr) {
            *error = "取默认渲染端点失败：" + hex(hr) + "（本机可能没有任何音频设备）";
        }
    } else {
        const std::wstring wid = hrp::core::utf8_to_wide(id);
        hr = en->GetDevice(wid.c_str(), &dev);
        if (FAILED(hr) && error != nullptr) {
            *error = "按 ID 找端点失败：" + hex(hr);
        }
    }
    return dev;
}

[[nodiscard]] std::string device_friendly_name(IMMDevice* dev) {
    IPropertyStore* store = nullptr;
    if (FAILED(dev->OpenPropertyStore(STGM_READ, &store)) || store == nullptr) {
        return {};
    }
    PROPVARIANT v;
    ::PropVariantInit(&v);
    std::string name;
    if (SUCCEEDED(store->GetValue(kPkeyFriendlyName, &v)) && v.vt == VT_LPWSTR &&
        v.pwszVal != nullptr) {
        name = hrp::core::wide_to_utf8(v.pwszVal);
    }
    ::PropVariantClear(&v);
    store->Release();
    return name;
}

[[nodiscard]] double clamped(double x) { return std::max(-1.0, std::min(1.0, x)); }

// double（平面）→ 交错设备缓冲。量化规则在 <hrp/pcm_format.hpp>（有单测钉住"有效位左对齐"）。
// 本函数**没有增益参数**：本项目默认路径零处理（不变量 1）。
// ★ 入口白名单（2026-10-26 审核 C3）★
//   为什么要这道守卫：`bps = bits/8` 与各分支实际写入的字节数必须一致。
//   原来只有 float/16/24/24有效 四个分支，其余**一律写 4 字节**：
//   `bits == 8` 时 bps 只有 1 ⇒ 每个样本覆盖后面 3 个样本的位置，**堆越界**；
//   `bits == 64` 时 bps = 8 但只写 4 ⇒ 后 4 字节保留旧内容。
//   现在的口径（用户 2026-10-26）：PCM 只接受 16/24/32 容器；其余**明确失败**，绝不静默转换。

[[nodiscard]] bool write_interleaved(const hrp::dsp::ChannelBuffer& buf, std::size_t frames,
                                     unsigned channels, unsigned bits, bool is_float,
                                     unsigned valid_bits, std::uint8_t* dst) {
    if (!hrp::io::interleave_format_supported(bits, is_float, valid_bits)) {
        return false;   // 调用方必须把它变成"明确失败"，不许把半截字节交给设备
    }
    const std::size_t bps = bits / 8u;
    for (std::size_t i = 0; i < frames; ++i) {
        for (unsigned ch = 0; ch < channels; ++ch) {
            const double x = (ch < buf.channels()) ? buf.channel(ch)[i] : 0.0;
            std::uint8_t* p = dst + (i * channels + ch) * bps;
            if (is_float) {
                const float f = static_cast<float>(clamped(x));
                std::memcpy(p, &f, 4);
            } else if (bits == 16) {
                const auto s = static_cast<std::int16_t>(hrp::io::quantize_sample(x, 16));
                std::memcpy(p, &s, 2);
            } else if (bits == 24) {
                const auto s = static_cast<std::int32_t>(hrp::io::quantize_sample(x, 24));
                p[0] = static_cast<std::uint8_t>(s & 0xFF);
                p[1] = static_cast<std::uint8_t>((s >> 8) & 0xFF);
                p[2] = static_cast<std::uint8_t>((s >> 16) & 0xFF);
            } else if (valid_bits == 24) {
                // ★ 24 位有效 / 32 位容器：左对齐、低 8 位为 0 ★（PCM 的约定）
                // 写满 32 位不符合 wValidBitsPerSample 的约定；驱动严格解释时那些位就是噪声
                // —— 听感像失真，而流层指标（时长/欠载/无削波）全都正常，抓不到。
                // DoP 也走这条：24 位字里的**最高字节是标记**（规范），左对齐后正好落在
                // 32 位样本的最高字节 —— 正是解码器扫描的位置（2026-10-21 真机实测：
                // 面板从 "176k PCM" 变成 "176k DoP"）。
                const auto s = static_cast<std::int32_t>(hrp::io::quantize_sample(x, 32, 24));
                std::memcpy(p, &s, 4);
            } else {
                const auto s = static_cast<std::int32_t>(hrp::io::quantize_sample(x, 32));
                std::memcpy(p, &s, 4);
            }
        }
    }
    return true;
}

#endif  // _WIN32

}  // namespace

// ---------------------------------------------------------------------------
// 端点枚举与独占格式查询
// ---------------------------------------------------------------------------

// ★ 渲染/采集共用的枚举实现（2026-10-27 抽出来给 sp-list 用）★
//   两者只有 EDataFlow 不同（默认端点、枚举方向），其余完全一致；
//   写两份的话，将来的字段迟早只加在一边。
template <typename InfoT>
std::vector<InfoT> enumerate_by_flow(EDataFlow flow, std::string* error) {
    std::vector<InfoT> out;
#ifdef _WIN32
    ComGuard com;
    if (!com.usable()) {
        if (error != nullptr) {
            *error = "COM 初始化失败：" + hex(com.hr);
        }
        return out;
    }
    IMMDeviceEnumerator* en = nullptr;
    HRESULT hr = ::CoCreateInstance(CLSID_MMDeviceEnumerator, nullptr, CLSCTX_ALL,
                                    IID_IMMDeviceEnumerator, reinterpret_cast<void**>(&en));
    if (FAILED(hr) || en == nullptr) {
        if (error != nullptr) {
            *error = "创建 MMDeviceEnumerator 失败：" + hex(hr);
        }
        return out;
    }
    std::string default_id;
    {
        IMMDevice* def = nullptr;
        if (SUCCEEDED(en->GetDefaultAudioEndpoint(flow, eConsole, &def)) && def != nullptr) {
            LPWSTR id = nullptr;
            if (SUCCEEDED(def->GetId(&id)) && id != nullptr) {
                default_id = hrp::core::wide_to_utf8(id);
                ::CoTaskMemFree(id);
            }
            def->Release();
        }
    }
    IMMDeviceCollection* coll = nullptr;
    hr = en->EnumAudioEndpoints(flow, DEVICE_STATE_ACTIVE, &coll);
    if (FAILED(hr) || coll == nullptr) {
        if (error != nullptr) {
            *error = "枚举端点失败：" + hex(hr);
        }
        en->Release();
        return out;
    }
    UINT count = 0;
    coll->GetCount(&count);
    for (UINT i = 0; i < count; ++i) {
        IMMDevice* dev = nullptr;
        if (FAILED(coll->Item(i, &dev)) || dev == nullptr) {
            continue;
        }
        InfoT info;
        LPWSTR id = nullptr;
        if (SUCCEEDED(dev->GetId(&id)) && id != nullptr) {
            info.id = hrp::core::wide_to_utf8(id);
            ::CoTaskMemFree(id);
        }
        info.is_default = (!default_id.empty() && info.id == default_id);
        info.friendly_name = device_friendly_name(dev);
        // 混音格式（共享模式的格式）——仅作参考信息显示；本仓库不做共享模式
        IAudioClient* ac = nullptr;
        if (SUCCEEDED(dev->Activate(IID_IAudioClient, CLSCTX_ALL, nullptr,
                                    reinterpret_cast<void**>(&ac))) &&
            ac != nullptr) {
            WAVEFORMATEX* mix = nullptr;
            if (SUCCEEDED(ac->GetMixFormat(&mix)) && mix != nullptr) {
                unsigned ch = 0;
                unsigned rate = 0;
                unsigned bits = 0;
                bool isf = false;
                describe(mix, ch, rate, bits, isf);
                info.mix_channels = ch;
                info.mix_rate = rate;
                info.mix_bits = bits;
                info.mix_is_float = isf;
                ::CoTaskMemFree(mix);
            }
            ac->Release();
        }
        out.push_back(std::move(info));
        dev->Release();
    }
    coll->Release();
    en->Release();
#else
    if (error != nullptr) {
        *error = "本平台不支持 WASAPI";
    }
    (void)flow;
#endif
    return out;
}

std::vector<AudioEndpointInfo> enumerate_endpoints(std::string* error) {
    return enumerate_by_flow<AudioEndpointInfo>(eRender, error);
}

std::vector<AudioInputEndpointInfo> enumerate_input_endpoints(std::string* error) {
    return enumerate_by_flow<AudioInputEndpointInfo>(eCapture, error);
}

bool exclusive_format_supported(const std::string& device_id, unsigned rate, unsigned channels,
                                unsigned bits, bool is_float, unsigned valid_bits) {
#ifdef _WIN32
    if (rate == 0 || channels == 0 || bits == 0) {
        return false;
    }
    ComGuard com;
    if (!com.usable()) {
        return false;
    }
    IMMDeviceEnumerator* en = nullptr;
    if (FAILED(::CoCreateInstance(CLSID_MMDeviceEnumerator, nullptr, CLSCTX_ALL,
                                  IID_IMMDeviceEnumerator, reinterpret_cast<void**>(&en))) ||
        en == nullptr) {
        return false;
    }
    IMMDevice* dev = find_device(en, device_id, nullptr);
    if (dev == nullptr) {
        en->Release();
        return false;
    }
    bool ok = false;
    IAudioClient* ac = nullptr;
    if (SUCCEEDED(dev->Activate(IID_IAudioClient, CLSCTX_ALL, nullptr,
                                reinterpret_cast<void**>(&ac))) &&
        ac != nullptr) {
        const WAVEFORMATEXTENSIBLE wfx = make_wfx(channels, rate, bits, valid_bits, is_float);
        WAVEFORMATEX* closest = nullptr;
        const HRESULT hr = ac->IsFormatSupported(
            AUDCLNT_SHAREMODE_EXCLUSIVE, reinterpret_cast<const WAVEFORMATEX*>(&wfx), &closest);
        ok = (hr == S_OK);
        if (closest != nullptr) {
            ::CoTaskMemFree(closest);
        }
        ac->Release();
    }
    dev->Release();
    en->Release();
    return ok;
#else
    (void)device_id;
    (void)rate;
    (void)channels;
    (void)bits;
    (void)is_float;
    (void)valid_bits;
    return false;
#endif
}

// ★ 渲染/采集共用（2026-10-27）★ 两个方向的 IsFormatSupported 语义一致；写两份会让
//   候选表与判断口径分叉（旧仓库踩过：同一端点两个工具报的项数不同）。
static EndpointCapabilities probe_capabilities_by_flow(const std::string& device_id, EDataFlow flow) {
    EndpointCapabilities out;
    out.device_id = device_id;
#ifdef _WIN32
    ComGuard com;
    if (!com.usable()) {
        out.error = "COM 初始化失败：" + hex(com.hr);
        return out;
    }
    IMMDeviceEnumerator* en = nullptr;
    if (FAILED(::CoCreateInstance(CLSID_MMDeviceEnumerator, nullptr, CLSCTX_ALL,
                                  IID_IMMDeviceEnumerator, reinterpret_cast<void**>(&en))) ||
        en == nullptr) {
        out.error = "创建 MMDeviceEnumerator 失败";
        return out;
    }
    std::string err;
    IMMDevice* dev = find_device(en, device_id, &err);
    if (dev == nullptr) {
        out.error = err.empty() ? "找不到该端点" : err;
        en->Release();
        return out;
    }
    IAudioClient* client = nullptr;
    if (FAILED(dev->Activate(IID_IAudioClient, CLSCTX_ALL, nullptr,
                             reinterpret_cast<void**>(&client))) ||
        client == nullptr) {
        out.error = "IAudioClient 激活失败";
        dev->Release();
        en->Release();
        return out;
    }
    // 同一个 client 上把所有候选问一遍（比每个格式重建一次 COM 链快得多）
    auto accepts = [&client](unsigned rate, unsigned bits, unsigned valid_bits) {
        const WAVEFORMATEXTENSIBLE w = make_wfx(2, rate, bits, valid_bits, false);
        WAVEFORMATEX* closest = nullptr;
        const bool ok = client->IsFormatSupported(
                            AUDCLNT_SHAREMODE_EXCLUSIVE,
                            reinterpret_cast<const WAVEFORMATEX*>(&w), &closest) == S_OK;
        if (closest != nullptr) {
            ::CoTaskMemFree(closest);
        }
        return ok;
    };
    for (const ExclusiveFormat& f : candidate_pcm_formats()) {
        if (accepts(f.rate, f.bits, f.valid_bits)) {
            out.exclusive_supported.push_back(f);
        }
    }
    client->Release();
    dev->Release();
    en->Release();
    out.probed = true;
    (void)flow;
    return out;
#else
    out.error = "非 Windows 平台：WASAPI 能力探测不可用";
    return out;
#endif
}

EndpointCapabilities probe_endpoint_capabilities(const std::string& device_id) {
    return probe_capabilities_by_flow(device_id, eRender);
}

EndpointCapabilities probe_input_capabilities(const std::string& device_id) {
    return probe_capabilities_by_flow(device_id, eCapture);
}

// ★ 端点音量（只读）★ 见头文件里的说明：我们从不设置音量，但要能**量出来**，
//   否则"驱动是不是把 DSD 静音了"只能靠猜。
EndpointVolumeInfo query_endpoint_volume(const std::string& device_id) {
    EndpointVolumeInfo out;
#ifdef _WIN32
    ComGuard com;
    if (!com.usable()) {
        out.error = "COM 初始化失败：" + hex(com.hr);
        return out;
    }
    IMMDeviceEnumerator* en = nullptr;
    if (FAILED(::CoCreateInstance(CLSID_MMDeviceEnumerator, nullptr, CLSCTX_ALL,
                                  IID_IMMDeviceEnumerator, reinterpret_cast<void**>(&en))) ||
        en == nullptr) {
        out.error = "创建 MMDeviceEnumerator 失败";
        return out;
    }
    std::string err;
    IMMDevice* dev = find_device(en, device_id, &err);
    if (dev == nullptr) {
        out.error = err.empty() ? "找不到该端点" : err;
        en->Release();
        return out;
    }
    IAudioEndpointVolume* vol = nullptr;
    if (FAILED(dev->Activate(__uuidof(IAudioEndpointVolume), CLSCTX_ALL, nullptr,
                             reinterpret_cast<void**>(&vol))) ||
        vol == nullptr) {
        out.error = "IAudioEndpointVolume 激活失败（该端点没有音量控制）";
        dev->Release();
        en->Release();
        return out;
    }
    BOOL mute = FALSE;
    float scalar = 0.0F;
    const HRESULT hm = vol->GetMute(&mute);
    const HRESULT hs = vol->GetMasterVolumeLevelScalar(&scalar);
    if (SUCCEEDED(hm)) { out.muted = (mute != FALSE); }
    if (SUCCEEDED(hs)) { out.scalar = static_cast<double>(scalar); }
    out.ok = SUCCEEDED(hm) || SUCCEEDED(hs);
    if (!out.ok) { out.error = "读端点音量失败：" + hex(hs); }
    vol->Release();
    dev->Release();
    en->Release();
    return out;
#else
    out.error = "非 Windows 平台：端点音量不可用";
    return out;
#endif
}
std::vector<ExclusiveFormat> candidate_pcm_formats() {
    std::vector<ExclusiveFormat> v;
    // ★ 候选率表就是"能力探测"的天花板 ★ 2026-10-25 用户口径：auto 要"能力范围内最高"，
    //   所以这张表必须覆盖常见的 PCM 上限。以前只到 384k ⇒ 支持 705.6k/768k 的 DAC
    //   永远不会被枚举出来，auto 也就选不到（不是 choose_src_target 的问题，是这里先截断了）。
    const unsigned rates[] = {44100,  48000,  88200,  96000,  176400,
                              192000, 352800, 384000, 705600, 768000};
    const unsigned bits[] = {16, 24, 32};
    for (const unsigned r : rates) {
        for (const unsigned b : bits) {
            v.push_back(ExclusiveFormat{r, 2, b, false, 0});
        }
        // "32 位容器 + 24 位有效"：一条**独立**的格式属性，必须单独试
        v.push_back(ExclusiveFormat{r, 2, 32, false, 24});
    }
    return v;
}

DsdCarrierSupport evaluate_dsd_carriers(const EndpointCapabilities& caps) {
    DsdCarrierSupport out;
    auto usable_24 = [](const ExclusiveFormat& f) {
        const unsigned valid = (f.valid_bits == 0) ? f.bits : f.valid_bits;
        return f.channels >= 2 && !f.is_float && f.bits >= 24 && valid >= 24;
    };
    for (const ExclusiveFormat& f : caps.exclusive_supported) {
        if (!usable_24(f)) { continue; }
        if (f.rate == 176400) { out.dop64 = true; }
        if (f.rate == 352800) { out.dop128 = true; }
    }
    out.native = false;   // WASAPI 无标准 DSD 容器（D-4①，未实测）⇒ 不猜"支持"
    if (!caps.probed) {
        out.note = "端点能力探测失败，DSD 载体未知";
    } else if (out.dop64) {
        // ★ 措辞更正（2026-10-23，用户实测）★
        //   以前这里写"DoP64 **可用**" —— 那是把**必要条件**说成了结论：
        //   端点支持 176.4k/24 容器，只说明"DoP 的**载体**存在"，**不代表这台设备会解码 DoP**。
        //   实测反例：FiiO Q series 在 `--list` 里被报成"DoP64/DoP128 可用"，而该卡**没有 DSD 能力**。
        //   从 WASAPI 端点能力**无法**判断设备是否认 DoP（那是 DAC 固件的事）⇒ 只能如实说"载体可用（必要不充分）"。
        out.note = std::string("DoP64 **载体**可用（端点有 176.4k/24 容器；必要不充分 —— "
                               "本播放器无法从端点能力判断该设备是否解码 DoP，以 DAC 面板/实测为准）") +
                   (out.dop128 ? "；DoP128 载体同上（352.8k/24）" : "；DoP128 载体缺失（无 352.8k/24）") +
                   "；native DSD 在 WASAPI 上无标准容器 ⇒ 只能走 ASIO";
    } else {
        out.note = "DoP 载体不可用（缺 176.4k/24 容器 ⇒ 连载体都没有，肯定不能走 DoP）；"
                   "native DSD 在 WASAPI 上无标准容器 ⇒ 只能走 ASIO";
    }
    return out;
}

std::string format_exclusive_caps(const std::vector<ExclusiveFormat>& v) {
    std::string s;
    char buf[64];
    for (const ExclusiveFormat& f : v) {
        std::snprintf(buf, sizeof(buf), "%u/%u/%u%s%s", f.rate, f.channels, f.bits,
                      f.is_float ? "f" : "", f.valid_bits != 0 ? "(v24)" : "");
        if (!s.empty()) {
            s += " ";
        }
        s += buf;
    }
    return s;
}

ChosenOutput choose_output_format(const OutputConfig& preferred) {
    ChosenOutput r;
    r.config = preferred;
    if (preferred.sample_rate == 0 || preferred.channels == 0 || preferred.bits == 0) {
        r.ok = false;
        r.error = "请求的格式不合法：采样率 / 通道数 / 位深必须为正";
        return r;
    }
    // ★ 只在**同为独占**的前提下逐级降位深 ★
    // 不改采样率、不改通道数：改采样率就是改音高，那必须由我们显式重采样（不属于格式协商）；
    // 也不退回共享模式（那会让系统混音器改我们的信号）。
    struct Cand {
        unsigned bits;
        unsigned valid_bits;
    };
    // ★ 归一化"有效位"的拼写（2026-10-19 实测发现）★
    // 本项目与探测都用 `valid_bits = 0` 表示"与容器相同"；调用方却可能写 `valid_bits = bits`
    // （**语义相同、拼写不同**）。不归一化就会被判"不支持"，然后**悄悄降到 24 位有效** ——
    // 实测后果：24 位有效的量化底 ≈ −144 dB，会把 160 dB 的 SRC 结果卡在 24 位上。
    const unsigned want_valid =
        (preferred.valid_bits == preferred.bits) ? 0u : preferred.valid_bits;
    const Cand ladder[] = {
        {preferred.bits, want_valid},
        {32, 24},  // 32 位容器 + 24 位有效
        {32, 0},
        {24, 0},
        {16, 0},
    };
    for (const Cand& c : ladder) {
        if (c.bits == 0) {
            continue;
        }
        if (c.valid_bits != 0 && c.valid_bits > c.bits) {
            continue;
        }
        if (!exclusive_format_supported(preferred.device_id, preferred.sample_rate,
                                        preferred.channels, c.bits, false, c.valid_bits)) {
            continue;
        }
        if (c.bits != preferred.bits || c.valid_bits != want_valid) {
            char buf[256];
            if (c.valid_bits != 0) {
                std::snprintf(buf, sizeof(buf),
                              "请求 %u Hz / %u 位容器 %u 位有效被设备拒绝，已改用 %u 位容器 "
                              "%u 位有效（采样率与通道数不变）",
                              preferred.sample_rate, preferred.bits, preferred.valid_bits, c.bits,
                              c.valid_bits);
            } else {
                std::snprintf(buf, sizeof(buf),
                              "请求 %u Hz / %u 位被设备拒绝，已改用 %u 位（采样率与通道数不变）",
                              preferred.sample_rate, preferred.bits, c.bits);
            }
            r.note = buf;
        }
        r.config.bits = c.bits;
        r.config.valid_bits = c.valid_bits;
        r.config.is_float = false;
        r.ok = true;
        return r;
    }
    r.ok = false;
    r.error = "该端点在独占模式下不接受任何候选位深（" + std::to_string(preferred.sample_rate) +
              " Hz / " + std::to_string(preferred.channels) + " 声道 / 16·24·32 位都试过）。" +
              "可能原因：端点被别的程序独占、采样率不被支持，或设备未连接。";
    return r;
}

// ---------------------------------------------------------------------------
// WasapiOutput
// ---------------------------------------------------------------------------

struct WasapiOutput::Impl {
#ifdef _WIN32
    ComGuard* com = nullptr;
    IMMDeviceEnumerator* enumerator = nullptr;
    IMMDevice* device = nullptr;
    IAudioClient* client = nullptr;
    IAudioRenderClient* render = nullptr;
    HANDLE event = nullptr;
    bool started = false;
    bool first_submit = true;
    HANDLE dump_file = INVALID_HANDLE_VALUE;
    bool dump_tried = false;
#endif
};

WasapiOutput::WasapiOutput() : impl_(new Impl()) {}

WasapiOutput::~WasapiOutput() {
    close();
    delete impl_;
}

bool WasapiOutput::is_open() const noexcept {
#ifdef _WIN32
    return impl_ != nullptr && impl_->client != nullptr;
#else
    return false;
#endif
}

void WasapiOutput::close() {
#ifdef _WIN32
    if (impl_ == nullptr) {
        return;
    }
    if (impl_->dump_file != INVALID_HANDLE_VALUE) {
        ::CloseHandle(impl_->dump_file);
        impl_->dump_file = INVALID_HANDLE_VALUE;
    }
    if (impl_->client != nullptr) {
        if (impl_->started) {
            impl_->client->Stop();
            impl_->started = false;
        }
    }
    if (impl_->event != nullptr) {
        ::CloseHandle(impl_->event);
        impl_->event = nullptr;
    }
    if (impl_->render != nullptr) {
        impl_->render->Release();
        impl_->render = nullptr;
    }
    if (impl_->client != nullptr) {
        impl_->client->Release();
        impl_->client = nullptr;
    }
    if (impl_->device != nullptr) {
        impl_->device->Release();
        impl_->device = nullptr;
    }
    if (impl_->enumerator != nullptr) {
        impl_->enumerator->Release();
        impl_->enumerator = nullptr;
    }
    // COM 对象全部释放之后再销毁 COM
    delete impl_->com;
    impl_->com = nullptr;
#endif
}

double WasapiOutput::buffer_ms() const noexcept {
    if (negotiated_.sample_rate == 0) {
        return 0.0;
    }
    return 1000.0 * static_cast<double>(buffer_frames_) /
           static_cast<double>(negotiated_.sample_rate);
}

bool WasapiOutput::open(const OutputConfig& config, std::string* error) {
    auto fail = [&](const std::string& m) {
        if (error != nullptr) {
            *error = m;
        }
        close();
        return false;
    };
    close();
    negotiated_ = config;
    diagnostics_.clear();
    stats_ = Stats{};
#ifdef _WIN32
    impl_->com = new ComGuard();
    if (!impl_->com->usable()) {
        return fail("COM 初始化失败：" + hex(impl_->com->hr));
    }
    HRESULT hr = ::CoCreateInstance(CLSID_MMDeviceEnumerator, nullptr, CLSCTX_ALL,
                                    IID_IMMDeviceEnumerator,
                                    reinterpret_cast<void**>(&impl_->enumerator));
    if (FAILED(hr) || impl_->enumerator == nullptr) {
        return fail("创建 MMDeviceEnumerator 失败：" + hex(hr));
    }
    impl_->device = find_device(impl_->enumerator, config.device_id, error);
    if (impl_->device == nullptr) {
        return false;
    }
    hr = impl_->device->Activate(IID_IAudioClient, CLSCTX_ALL, nullptr,
                                 reinterpret_cast<void**>(&impl_->client));
    if (FAILED(hr) || impl_->client == nullptr) {
        return fail("激活 IAudioClient 失败：" + hex(hr));
    }
    REFERENCE_TIME def_period = 0;
    REFERENCE_TIME min_period = 0;
    impl_->client->GetDevicePeriod(&def_period, &min_period);
    device_period_ms_ = static_cast<double>(def_period) / 10000.0;

    const WAVEFORMATEXTENSIBLE wfx = make_wfx(config.channels, config.sample_rate, config.bits,
                                              config.valid_bits, config.is_float);
    // ★ 独占开流：允许"跳过探测，直接 Initialize"（2026-11-04 按 doc/方案-WASAPI独占24in32.md）★
    //   文档 §1 的已确认事实：`IsFormatSupported(独占, 24-in-32)` 返回 0x88890008（说不支持），
    //   但 `Initialize(独占, 24-in-32)` **能成功**（18 组矩阵全过、时钟推进正常）。
    //   ⇒ 对"容器 ≠ 有效位"这类格式，探测会误报，必须**别问、直接开**。
    //   红线（同文档 §5）：绝不靠 Initialize 去改速率（那是蓝屏路径），速率必须事先已是目标值。
    bool skipped_probe = false;
    if (!config.skip_probe) {
        WAVEFORMATEX* closest = nullptr;
        const HRESULT sup = impl_->client->IsFormatSupported(
            AUDCLNT_SHAREMODE_EXCLUSIVE, reinterpret_cast<const WAVEFORMATEX*>(&wfx), &closest);
        if (sup != S_OK) {
            std::string extra;
            if (closest != nullptr) {
                unsigned ch = 0;
                unsigned rate = 0;
                unsigned bits = 0;
                bool isf = false;
                describe(closest, ch, rate, bits, isf);
                char buf[160];
                std::snprintf(buf, sizeof(buf), "（最接近的可用格式：%u ch / %u Hz / %u 位 %s）", ch,
                              rate, bits, isf ? "float" : "int");
                extra = buf;
                ::CoTaskMemFree(closest);
            }
            return fail("设备拒绝该独占格式：" + std::to_string(config.sample_rate) + " Hz / " +
                        std::to_string(config.channels) + " ch / " + std::to_string(config.bits) +
                        (config.is_float ? " 位 float" : " 位 int") + "，" + hex(sup) + extra +
                        "。用 --list 查看该端点支持的格式。");
        }
    } else {
        skipped_probe = true;
        note(diagnostics_, "按 24-in-32 规则跳过 IsFormatSupported，直接 Initialize");
    }

    // ★ 失败退避（文档 §3.2 / §5 红线）★
    //   只有 DEVICE_IN_USE(0x8889000A) 与 UNSUPPORTED_FORMAT(0x88890008) 值得等；
    //   其余（独占被禁等）立刻放弃。每次重试都要**重新 Activate**：IAudioClient 是一次性的。
    static const int kRetryDelays[3] = {1000, 2000, 4000};
    (void)skipped_probe;
    HRESULT hr_init = E_FAIL;
    for (int attempt = 0; attempt < 4; ++attempt) {
        if (attempt > 0) {
            // 重新拿一个 client（文档：不能在同一个对象上重试）
            impl_->client->Release();
            impl_->client = nullptr;
            const HRESULT hr_act = impl_->device->Activate(
                IID_IAudioClient, CLSCTX_ALL, nullptr,
                reinterpret_cast<void**>(&impl_->client));
            if (FAILED(hr_act) || impl_->client == nullptr) {
                return fail("重试时重新激活 IAudioClient 失败：" + hex(hr_act));
            }
        }
        const REFERENCE_TIME duration =
            (config.buffer_ms == 0) ? kDefaultBufferHns
                                    : static_cast<REFERENCE_TIME>(config.buffer_ms) * 10000;
        const DWORD flags = AUDCLNT_STREAMFLAGS_EVENTCALLBACK;
        hr_init = impl_->client->Initialize(AUDCLNT_SHAREMODE_EXCLUSIVE, flags, duration, duration,
                                           reinterpret_cast<const WAVEFORMATEX*>(&wfx), nullptr);
        if (SUCCEEDED(hr_init)) { break; }
        const bool transient = (hr_init == static_cast<HRESULT>(0x8889000Au) ||
                                hr_init == static_cast<HRESULT>(0x88890008u));
        if (!transient || attempt >= 3) { break; }
        const int delay = kRetryDelays[attempt];
        const std::string retry_note = std::string("Initialize 失败（") + hex(hr_init) +
                                       "，临时性）⇒ " + std::to_string(delay) +
                                       " ms 后退避重试第 " + std::to_string(attempt + 1) + " 次";
        note(diagnostics_, retry_note.c_str());
        std::this_thread::sleep_for(std::chrono::milliseconds(delay));
    }
    hr = hr_init;
    if (FAILED(hr)) {
        // ① 缓冲大小没对齐：取实际缓冲帧数反算 duration 再试
        UINT32 probe_frames = 0;
        if (SUCCEEDED(impl_->client->GetBufferSize(&probe_frames)) && probe_frames != 0 &&
            config.sample_rate != 0) {
            const double hns = 10000.0 * 1000.0 / static_cast<double>(config.sample_rate) *
                               static_cast<double>(probe_frames);
            const auto aligned = static_cast<REFERENCE_TIME>(hns + 0.5);
            hr = impl_->client->Initialize(AUDCLNT_SHAREMODE_EXCLUSIVE, AUDCLNT_STREAMFLAGS_EVENTCALLBACK,
                                           aligned, aligned,
                                           reinterpret_cast<const WAVEFORMATEX*>(&wfx), nullptr);
            if (SUCCEEDED(hr)) {
                note(diagnostics_, "已按对齐后的缓冲帧数重试成功（原始周期不是整数帧）");
            }
        }
    }
    if (FAILED(hr)) {
        // ② 退回设备默认周期再试一次
        hr = impl_->client->Initialize(AUDCLNT_SHAREMODE_EXCLUSIVE, AUDCLNT_STREAMFLAGS_EVENTCALLBACK,
                                       0, 0, reinterpret_cast<const WAVEFORMATEX*>(&wfx), nullptr);
        if (SUCCEEDED(hr)) {
            note(diagnostics_, "设备拒绝自定义缓冲时长，已退回设备默认周期");
        }
    }
    if (FAILED(hr)) {
        std::string msg = "IAudioClient::Initialize 失败：" + hex(hr);
        if (hr == static_cast<HRESULT>(0x8889000Au)) {
            msg += "（AUDCLNT_E_DEVICE_IN_USE：端点被别的程序占用。请先关闭其它播放器，"
                   "或用 --device 换一个端点）";
        } else if (hr == static_cast<HRESULT>(0x88890008u)) {
            msg += "（AUDCLNT_E_UNSUPPORTED_FORMAT：该端点不接受这个格式）";
        }
        return fail(msg);
    }

    impl_->event = ::CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (impl_->event == nullptr) {
        return fail("CreateEvent 失败");
    }
    hr = impl_->client->SetEventHandle(impl_->event);
    if (FAILED(hr)) {
        return fail("SetEventHandle 失败：" + hex(hr));
    }
    UINT32 frames = 0;
    hr = impl_->client->GetBufferSize(&frames);
    if (FAILED(hr)) {
        return fail("GetBufferSize 失败：" + hex(hr));
    }
    buffer_frames_ = frames;
    hr = impl_->client->GetService(IID_IAudioRenderClient,
                                   reinterpret_cast<void**>(&impl_->render));
    if (FAILED(hr) || impl_->render == nullptr) {
        return fail("取 IAudioRenderClient 失败：" + hex(hr));
    }
    impl_->first_submit = true;
    // ★ 端点音量：只读自报（2026-10-25）★
    //   我们从不设置音量；但 Topping + WASAPI 独占 + DoP 实测过"系统音量 <100% 就没声音、
    //   拉到 100% 才有声"的现象 ⇒ 至少要让报告里能看见端点音量，别让人靠猜。
    {
        const EndpointVolumeInfo vi = query_endpoint_volume(config.device_id);
        if (vi.ok) {
            char buf[256] = {};
            std::snprintf(buf, sizeof(buf), "端点音量 %.1f%%%s", vi.scalar * 100.0,
                          vi.muted ? "（**已静音**）" : "");
            note(diagnostics_, buf);
            if (vi.muted || vi.scalar < 0.999) {
                note(diagnostics_, "★ 端点音量不是 100%：某些驱动在 DSD/DoP 下会压住输出（实测 Topping + "
                                   "WASAPI 独占）。若 DSD 无声，先把系统音量拉到 100% 再试 ★");
            }
        } else if (!vi.error.empty()) {
            note(diagnostics_, ("端点音量读不到：" + vi.error).c_str());
        }
    }
    return true;
#else
    (void)fail;
    if (error != nullptr) {
        *error = "本平台不支持 WASAPI";
    }
    return false;
#endif
}

bool WasapiOutput::prefill(std::string* error) {
    stats_.prefill_called = true;   // 审核 C10：区分"没调用"和"空操作"
#ifdef _WIN32
    if (!is_open()) {
        if (error != nullptr) {
            *error = "设备未打开";
        }
        return false;
    }
    // 先填满静音：否则起播后第一帧事件可能迟到，直接欠载
    for (int attempt = 0; attempt < 2; ++attempt) {
        UINT32 padding = 0;
        if (FAILED(impl_->client->GetCurrentPadding(&padding))) {
            break;
        }
        if (attempt == 0) { stats_.prefill_padding = padding; }   // 审核 C10：自报
        const UINT32 space = static_cast<UINT32>(buffer_frames_) - padding;
        if (space == 0) {
            break;
        }
        BYTE* data = nullptr;
        const HRESULT hg = impl_->render->GetBuffer(space, &data);
        if (FAILED(hg) || data == nullptr) {
            stats_.prefill_hr = static_cast<unsigned long>(hg);   // 审核 C10：失败原因要能看见
            break;
        }
        // ★ 空闲帧走 fill_idle_bytes：PCM 仍是裸 0；DoP 用调用方给的合法 DoP 静音 ★
        //   （原来这里**无条件 memset 0** ⇒ DoP 的预填帧没有标记，DAC 掉出 DoP 锁 ⇒ 噪声）
        (void)fill_idle_bytes(data, static_cast<std::size_t>(space));
        stats_.prefill_frames += static_cast<std::uint64_t>(space);   // 审核 C10：自报
        impl_->render->ReleaseBuffer(space, 0);
    }
    return true;
#else
    (void)error;
    return false;
#endif
}

bool WasapiOutput::start() {
#ifdef _WIN32
    if (!is_open()) {
        return false;
    }
    if (impl_->started) {
        return true;
    }
    const HRESULT hr = impl_->client->Start();
    if (FAILED(hr)) {
        // 必须检查：Start 失败时设备永远不会消费缓冲，症状像"设备不消费"，极易误判
        note(diagnostics_, ("IAudioClient::Start 失败：" + hex(hr)).c_str());
        return false;
    }
    impl_->started = true;
    return true;
#else
    return false;
#endif
}

void WasapiOutput::stop() {
#ifdef _WIN32
    if (is_open() && impl_->started) {
        impl_->client->Stop();
        impl_->started = false;
    }
#endif
}

std::size_t WasapiOutput::writable_frames() {
#ifdef _WIN32
    if (!is_open()) {
        return 0;
    }
    // ★ 独占模式：缓冲正好是一个设备周期，事件到来即**整块可写** ★
    // 独占下 GetCurrentPadding 的语义不是"未播放帧数"：实测它在 Initialize 之后
    // （尚未写入任何数据）就返回整个缓冲大小，于是 `可用 = 缓冲 − padding` 恒为 0 ——
    // 我们永远不写、设备永远不消费，看起来像"设备没有时钟"，其实是自己把路堵死了。
    return buffer_frames_;
#else
    return 0;
#endif
}

const char* WasapiOutput::stage_name() const noexcept {
    switch (stage_.load(std::memory_order_relaxed)) {
        case 1: return "wait";
        case 2: return "getbuffer";
        case 3: return "release";
        default: return "idle";
    }
}

unsigned long long WasapiOutput::stage_ms() const noexcept {
    return stage_ms_.load(std::memory_order_relaxed);
}
std::size_t WasapiOutput::wait_for_space_or_cancel(unsigned timeout_ms,
                                                   const std::atomic<bool>* cancel) {
#ifdef _WIN32
    if (!is_open()) {
        return 0;
    }
    const ULONGLONG deadline = ::GetTickCount64() + timeout_ms;
    cancel_requested_ = false;
    set_stage(1);   // 诊断：正在等设备空间
    for (;;) {
        if (cancel != nullptr && cancel->load(std::memory_order_relaxed)) {
            cancel_requested_ = true;
            ++stats_.cancelled;
            return 0;
        }
        const ULONGLONG now = ::GetTickCount64();
        if (now >= deadline) {
            ++stats_.timeouts;
            last_wait_result_ = WAIT_TIMEOUT;
            return 0;
        }
        // 每次最多等 20 ms：够省 CPU，又能让"取消"在 ~20 ms 内生效
        const ULONGLONG remaining = deadline - now;
        const DWORD slice = static_cast<DWORD>(remaining < 20 ? remaining : 20);
        const DWORD w = ::WaitForSingleObject(impl_->event, slice);
        last_wait_result_ = w;
        if (w == WAIT_OBJECT_0) {
            ++stats_.wakes;
            const std::size_t space = writable_frames();
            if (space == 0) {
                ++stats_.no_space;
            }
            return space;
        }
        // WAIT_TIMEOUT 的切片：继续循环（顺便再检查一次取消）
    }
#else
    (void)timeout_ms;
    (void)cancel;
    return 0;
#endif
}

std::size_t WasapiOutput::wait_for_space(unsigned timeout_ms) {
#ifdef _WIN32
    if (!is_open()) {
        return 0;
    }
    const DWORD w = ::WaitForSingleObject(impl_->event, timeout_ms);
    last_wait_result_ = w;
    if (w != WAIT_OBJECT_0) {
        ++stats_.timeouts;
        return 0;
    }
    ++stats_.wakes;
    const std::size_t space = writable_frames();
    if (space == 0) {
        ++stats_.no_space;  // 被唤醒却没空间 = 设备不消费
    }
    return space;
#else
    (void)timeout_ms;
    return 0;
#endif
}

// ★ 空闲帧（预填 / 收尾排空）★
//   不设 idle_ ⇒ 裸 0（PCM 的静音，行为与以前一致）。
//   设了 ⇒ 由调用方生成合法空闲帧；DoP 用它对，因为裸 0 里没有 0x05/0xFA 标记。
//   返回实际写入的帧数（不足部分仍补 0 —— 但 DoP 的生成器总是给满，不会用到这一支）。
std::size_t WasapiOutput::fill_idle_bytes(std::uint8_t* data, std::size_t frames) {
    const unsigned ch = negotiated_.channels;
    const unsigned bits = negotiated_.bits;
    const bool is_float = negotiated_.is_float;
    const unsigned valid = negotiated_.valid_bits;
    const std::size_t stride = static_cast<std::size_t>(ch) * (bits / 8u);
    if (!idle_) {
        std::memset(data, 0, frames * stride);
        return frames;
    }
    hrp::dsp::ChannelBuffer buf(ch, frames);
    const std::size_t got = idle_(buf, frames);
    const std::size_t n = (got < frames) ? got : frames;
    if (!write_interleaved(buf, n, ch, bits, is_float, valid, data)) { return false; }
    if (n < frames) {
        std::memset(data + n * stride, 0, (frames - n) * stride);
    }
    return n;
}

bool WasapiOutput::submit_silence(std::size_t frames) {
#ifdef _WIN32
    if (!is_open() || frames == 0) {
        return false;
    }
    const UINT32 want = static_cast<UINT32>(std::min<std::size_t>(frames, buffer_frames_));
    if (want == 0) {
        return false;
    }
    BYTE* data = nullptr;
    set_stage(2);   // 诊断：正在 GetBuffer（独占模式下这里可能阻塞）
    const HRESULT hr = impl_->render->GetBuffer(want, &data);
    clear_stage();
    if (FAILED(hr) || data == nullptr) {
        ++stats_.submit_failures;
        stats_.last_submit_hr = static_cast<unsigned long>(hr);
        return false;
    }
    (void)fill_idle_bytes(data, want);
    impl_->render->ReleaseBuffer(want, 0);
    ++stats_.buffers;
    ++stats_.silence_submits;
    stats_.frames += want;
    return true;
#else
    (void)frames;
    return false;
#endif
}

void WasapiOutput::set_idle(IdleFn fn) { idle_ = std::move(fn); }

bool WasapiOutput::submit(const hrp::dsp::ChannelBuffer& buf, std::size_t frames) {
#ifdef _WIN32
    if (!is_open() || frames == 0) {
        return false;
    }
    const std::size_t limit = std::min<std::size_t>(frames, buffer_frames_);
    const UINT32 want = static_cast<UINT32>(limit);
    if (want == 0) {
        return false;
    }
    BYTE* data = nullptr;
    set_stage(2);   // 诊断：正在 GetBuffer（独占模式下这里可能阻塞）
    const HRESULT hr = impl_->render->GetBuffer(want, &data);
    clear_stage();
    if (FAILED(hr) || data == nullptr) {
        // ★ 绝不能静默 ★ GetBuffer 失败 = 这块数据**没送出去**。
        // 以前这里直接 `return`（什么都不记），于是"送到设备的字节"会悄悄少一截：
        // 实测症状是转储比源少 3528 帧、且在块边界处内容错位。
        ++stats_.submit_failures;
        stats_.last_submit_hr = static_cast<unsigned long>(hr);
        return false;
    }
    if (!write_interleaved(buf, want, negotiated_.channels, negotiated_.bits,
                           negotiated_.is_float, negotiated_.valid_bits, data)) {
        // 走到这里说明协商出了一个我们**不支持量化**的格式 ⇒ 明确失败，不把半截字节交给设备
        ++stats_.submit_failures;
        stats_.submit_error = "协商结果 " + std::to_string(negotiated_.bits) + " 位" +
                              (negotiated_.is_float ? " float" : "") + "（有效位 " +
                              std::to_string(negotiated_.valid_bits) +
                              "）不在支持的白名单内（只接受 16/24/32 整数容器）";
        return false;
    }

    // ★ 内容转储（SP_DUMP_PCM）★ 把**真正送给设备的字节**存下来。
    // 为什么需要：流层指标（时长/欠载/无削波）全绿也可能**内容是错的**。
    // 为什么必须自报：以前它完全静默，"设了变量但没生成文件"和"没转储"在用户眼里一模一样。
    if (!impl_->dump_tried) {
        impl_->dump_tried = true;
        wchar_t wpath[32768] = {};
        const DWORD got = ::GetEnvironmentVariableW(L"SP_DUMP_PCM", wpath, 32768);
        if (got == 0) {
            // 没要求转储
        } else if (got >= 32768) {
            stats_.dump_error = "SP_DUMP_PCM 的路径太长";
        } else {
            const std::string utf8 = hrp::core::wide_to_utf8(wpath);
            const HANDLE h = ::CreateFileW(wpath, GENERIC_WRITE, FILE_SHARE_READ, nullptr,
                                           CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
            if (h == INVALID_HANDLE_VALUE) {
                stats_.dump_error = "无法创建转储文件（错误码 " +
                                    std::to_string(::GetLastError()) + "）：" + utf8;
            } else {
                impl_->dump_file = h;
                stats_.dump_path = utf8;
            }
        }
    }
    if (impl_->dump_file != INVALID_HANDLE_VALUE) {
        const std::size_t bytes =
            static_cast<std::size_t>(want) * negotiated_.channels * (negotiated_.bits / 8u);
        DWORD written = 0;
        if (::WriteFile(impl_->dump_file, data, static_cast<DWORD>(bytes), &written, nullptr) != 0) {
            stats_.dump_bytes += written;
        } else if (stats_.dump_error.empty()) {
            stats_.dump_error = "写入转储文件失败（错误码 " +
                                std::to_string(::GetLastError()) + "）";
        }
    }

    impl_->render->ReleaseBuffer(want, 0);
    impl_->first_submit = false;
    ++stats_.buffers;
    ++stats_.audio_submits;
    stats_.frames += want;
    return true;
#else
    (void)buf;
    (void)frames;
    return false;
#endif
}

// ---------------------------------------------------------------------------
// AudioRenderer
// ---------------------------------------------------------------------------

bool AudioRenderer::run(WasapiOutput& out, const FillFn& fill, std::size_t max_frames,
                        unsigned timeout_ms, std::string* error, const TickFn& tick,
                        const std::function<bool()>& should_stop, unsigned stall_ms,
                        bool* stalled) {
    if (stalled != nullptr) {
        *stalled = false;
    }
    if (!out.is_open()) {
        if (error != nullptr) {
            *error = "输出设备未打开";
        }
        return false;
    }
    if (!out.prefill(error)) {
        return false;
    }
    const unsigned channels = out.negotiated().channels;
    if (channels == 0 || out.buffer_frames() == 0) {
        if (error != nullptr) {
            *error = "设备缓冲或通道数无效";
        }
        return false;
    }
    hrp::dsp::ChannelBuffer block(channels, out.buffer_frames());
    if (!out.start()) {
        if (error != nullptr) {
            *error = "启动音频流失败：" + out.diagnostics();
        }
        return false;
    }

    std::size_t total = 0;
    unsigned consecutive_failures = 0;
    unsigned submit_failures = 0;
    bool ok = true;
    // ★ 看门狗 ★：设备不回事件、也不消费缓冲时，循环会一直等下去
    // （表现是"卡住不动、也不报错"）。用"进展"（提交帧数或成功唤醒次数）判定。
    auto last_progress = std::chrono::steady_clock::now();
    std::size_t last_total = 0;
    std::uint64_t last_wakes = 0;
    for (;;) {
        if (should_stop && should_stop()) {
            break;  // 优雅收尾：把设备缓冲排空后正常返回（调用方自报"被中断"）
        }
        const std::size_t space = out.wait_for_space(timeout_ms);
        if (space == 0) {
            if (++consecutive_failures < 10) {
                continue;
            }
            if (error != nullptr) {
                const WasapiOutput::Stats& st = out.stats();
                char buf[400];
                if (st.no_space > 0) {
                    // 被唤醒却没有空间 —— 设备从不消费缓冲。这是**环境**问题，必须说清楚
                    std::snprintf(buf, sizeof(buf),
                                  "设备一直不消费缓冲：被唤醒 %llu 次，其中 %llu 次没有任何可用空间；"
                                  "缓冲 %zu 帧（%.2f ms），设备周期 %.2f ms。"
                                  "典型原因是该端点没有真实时钟（虚拟机或未连接的虚拟声卡），"
                                  "而不是播放代码的问题。",
                                  static_cast<unsigned long long>(st.wakes),
                                  static_cast<unsigned long long>(st.no_space), out.buffer_frames(),
                                  out.buffer_ms(), out.device_period_ms());
                } else {
                    std::snprintf(buf, sizeof(buf),
                                  "连续 %u 次等待失败：WaitForSingleObject 返回 0x%lX%s；"
                                  "缓冲 %zu 帧，设备周期 %.2f ms，超时设置 %u ms",
                                  consecutive_failures,
                                  static_cast<unsigned long>(out.last_wait_result()),
                                  out.last_wait_result() == 0x102u ? "（WAIT_TIMEOUT）" : "",
                                  out.buffer_frames(), out.device_period_ms(), timeout_ms);
                }
                *error = buf;
            }
            ok = false;
            break;
        }
        consecutive_failures = 0;
        std::size_t want = space;
        if (max_frames != 0) {
            if (total >= max_frames) {
                break;
            }
            want = std::min(want, max_frames - total);
        }
        const std::size_t got = fill(block, want);
        if (got == 0) {
            break;  // 源结束
        }
        if (!out.submit(block, got)) {
            // 数据**没有**送出去：不能算作已提交，也不能按原样推进 total
            if (++submit_failures >= 10) {
                if (error != nullptr) {
                    char buf2[288];
                    std::snprintf(buf2, sizeof(buf2),
                                  "连续 %u 次提交失败：IAudioRenderClient::GetBuffer 返回 0x%lX。"
                                  "最常见的原因是请求的帧数不是设备缓冲的整数倍"
                                  "（独占模式按整块提交；本播放器会补齐到整块，见 --buffer-ms）。",
                                  submit_failures, out.stats().last_submit_hr);
                    *error = buf2;
                }
                ok = false;
                break;
            }
            continue;  // 等下一次事件再试（不推进 total）
        }
        submit_failures = 0;
        total += got;
        if (tick) {
            tick();  // 数据已交给设备，此刻做 I/O 不再威胁缓冲
        }
        // ---- 看门狗：有进展就刷新计时，长时间无进展即失败 ----
        if (stall_ms != 0) {
            const WasapiOutput::Stats& st = out.stats();
            if (total != last_total || st.wakes != last_wakes) {
                last_total = total;
                last_wakes = st.wakes;
                last_progress = std::chrono::steady_clock::now();
            } else {
                const auto idle = std::chrono::duration_cast<std::chrono::milliseconds>(
                                      std::chrono::steady_clock::now() - last_progress).count();
                if (idle >= static_cast<long long>(stall_ms)) {
                    if (stalled != nullptr) {
                        *stalled = true;
                    }
                    if (error != nullptr) {
                        char buf3[320];
                        std::snprintf(buf3, sizeof(buf3),
                                      "看门狗：%u ms 内没有任何进展（提交帧数停在 %zu，成功唤醒 %llu 次，"
                                      "无空间 %llu 次）。缓冲 %zu 帧（%.2f ms），设备周期 %.2f ms。"
                                      "典型原因：该端点没有真实时钟（虚拟机/未连接的虚拟声卡），"
                                      "或设备被其它程序以独占方式占用。",
                                      stall_ms, total,
                                      static_cast<unsigned long long>(st.wakes),
                                      static_cast<unsigned long long>(st.no_space),
                                      out.buffer_frames(), out.buffer_ms(), out.device_period_ms());
                        *error = buf3;
                    }
                    ok = false;
                    break;
                }
            }
        }
    }
    out.set_render_seconds(out.stats().render_seconds);
    // 收尾排空：再喂两轮静音把设备缓冲里的残余音频推出去。
    // 不这么做时，某些虚拟设备会把最后一段缓冲**反复回放**（听感是"几秒钟的音乐在循环"）。
    if (ok) {
        for (int i = 0; i < 2; ++i) {
            const std::size_t space = out.wait_for_space(200);
            if (space == 0) {
                break;
            }
            if (!out.submit_silence(space)) {
                break;  // 排空失败：不静默，计数已在 stats 里
            }
        }
    }
    out.stop();
    return ok;
}

}  // namespace hrp::io


