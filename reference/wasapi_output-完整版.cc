#include <hrp/wasapi_output.hpp>

#include <hrp/true_peak.hpp>
#include <hrp/pcm_format.hpp>
#include <hrp/peak_hold.hpp>  // 峰值保持窗口（"保持 N 秒"）

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <audioclient.h>
#include <mmdeviceapi.h>
#include <objbase.h>
#include <propidl.h>
#endif

namespace hrp::io {
namespace {

#ifdef _WIN32

// 显式写出 GUID/CLSID，避免依赖 MinGW 的 __uuidof 支持（各版本行为不一致）
const CLSID kClsidEnumerator = {
    0xBCDE0395, 0xE52F, 0x467C, {0x8E, 0x3D, 0xC4, 0x57, 0x92, 0x91, 0x69, 0x2E}};
const IID kIidEnumerator = {
    0xA95664D2, 0x9614, 0x4F35, {0xA7, 0x46, 0xDE, 0x8D, 0xB6, 0x36, 0x17, 0xE6}};
const IID kIidAudioClient = {
    0x1CB9AD4C, 0xDBFA, 0x4C32, {0xB1, 0x78, 0xC2, 0xF5, 0x68, 0xA7, 0x03, 0xB2}};
const IID kIidRenderClient = {
    0xF294ACFC, 0x3146, 0x4483, {0xA7, 0xBF, 0xAD, 0xDC, 0xA7, 0xC2, 0x60, 0xE2}};
// PKEY_Device_FriendlyName = {a45c254e-df1c-4efd-8020-67d146a850e0}, 14
const PROPERTYKEY kPkeyFriendlyName = {
    {0xA45C254E, 0xDF1C, 0x4EFD, {0x80, 0x20, 0x67, 0xD1, 0x46, 0xA8, 0x50, 0xE0}}, 14};
const GUID kSubPcm = {0x00000001, 0x0000, 0x0010, {0x80, 0x00, 0x00, 0xAA, 0x00, 0x38, 0x9B, 0x71}};
const GUID kSubFloat = {0x00000003, 0x0000, 0x0010, {0x80, 0x00, 0x00, 0xAA, 0x00, 0x38, 0x9B, 0x71}};

[[nodiscard]] std::string to_utf8(const wchar_t* w) {
    if (w == nullptr) {
        return {};
    }
    const int need = ::WideCharToMultiByte(CP_UTF8, 0, w, -1, nullptr, 0, nullptr, nullptr);
    if (need <= 1) {
        return {};
    }
    std::string out(static_cast<std::size_t>(need - 1), '\0');
    ::WideCharToMultiByte(CP_UTF8, 0, w, -1, out.data(), need, nullptr, nullptr);
    return out;
}

[[nodiscard]] std::string hex(HRESULT hr) {
    char buf[16];
    std::snprintf(buf, sizeof(buf), "0x%08lX", static_cast<unsigned long>(hr));
    return buf;
}

// COM 生命周期守卫。已经是别的模式时不报错、也不负责反初始化。
struct ComGuard {
    bool owned = false;
    HRESULT hr = S_OK;
    ComGuard() : hr(::CoInitializeEx(nullptr, COINIT_MULTITHREADED)) {
        owned = SUCCEEDED(hr);
    }
    ~ComGuard() {
        if (owned) {
            ::CoUninitialize();
        }
    }
    ComGuard(const ComGuard&) = delete;
    ComGuard& operator=(const ComGuard&) = delete;
    [[nodiscard]] bool usable() const { return SUCCEEDED(hr) || hr == RPC_E_CHANGED_MODE; }
};

// valid_bits = 0 表示与容器位宽相同。
[[nodiscard]] WAVEFORMATEXTENSIBLE make_wfx(unsigned channels, unsigned rate, unsigned bits,
                                           unsigned valid_bits, bool is_float) {
    WAVEFORMATEXTENSIBLE w{};
    w.Format.wFormatTag = WAVE_FORMAT_EXTENSIBLE;
    w.Format.nChannels = static_cast<WORD>(channels);
    w.Format.nSamplesPerSec = rate;
    w.Format.wBitsPerSample = static_cast<WORD>(bits);
    w.Format.nBlockAlign = static_cast<WORD>(channels * (bits / 8u));
    w.Format.nAvgBytesPerSec = rate * w.Format.nBlockAlign;
    w.Format.cbSize = static_cast<WORD>(sizeof(WAVEFORMATEXTENSIBLE) - sizeof(WAVEFORMATEX));
    // 有效位宽：独立于容器位宽。容器 32 + 有效 24 = "32 位容器装 24 位有效"，
    // 这正是 DoP 参照实现（foo_input_sacd）在 32 位设备上使用的格式。
    w.Samples.wValidBitsPerSample = static_cast<WORD>(valid_bits != 0 ? valid_bits : bits);
    w.dwChannelMask = (channels == 2) ? 0x3u : 0u;  // FRONT_LEFT | FRONT_RIGHT
    w.SubFormat = is_float ? kSubFloat : kSubPcm;
    return w;
}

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
        is_float = ::IsEqualGUID(ext->SubFormat, kSubFloat);
        // 注意：**不**用 wValidBitsPerSample 覆盖 bits。
        // bits 表示**容器**位宽（决定每样本几个字节、字节怎么排），有效位宽是另一个属性；
        // 混为一谈会让调用方按错误宽度写数据 —— 例如把"32 位容器 + 24 位有效"
        // 误当成 24 位（3 字节/样本），DoP 那样就整体错位了。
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
        // 端点 ID 是宽字符，转一下
        const int need = ::MultiByteToWideChar(CP_UTF8, 0, id.c_str(), -1, nullptr, 0);
        std::wstring wid(static_cast<std::size_t>(need), L'\0');
        ::MultiByteToWideChar(CP_UTF8, 0, id.c_str(), -1, wid.data(), need);
        hr = en->GetDevice(wid.c_str(), &dev);
        if (FAILED(hr) && error != nullptr) {
            *error = "按 ID 找端点失败：" + hex(hr);
        }
    }
    return dev;
}

void note(std::string& s, const char* msg) {
    if (!s.empty()) {
        s += "；";
    }
    s += msg;
}

// 默认独占缓冲：40 ms。播放不需要低延迟，而更大的缓冲能吸收调度抖动与磁盘 I/O 尖峰
//（虚拟机里尤其明显：实测 10 ms 缓冲下出现过欠载 -> DoP 掉锁）。
// 40 ms = 4 个 10 ms 设备周期，仍是设备周期的整数倍。
constexpr std::int64_t kDefaultBufferHns = 400000;  // 100ns 单位

[[nodiscard]] double clamped(double x) { return std::max(-1.0, std::min(1.0, x)); }

// double -> 交错设备缓冲。缩放与解码端一致（round(x * 2^(n-1)) + 钳位），保持可逆。
// 量化规则抽到 <hrp/pcm_format.hpp> 的 quantize_sample()：那条"有效位左对齐"的约定
// 曾经因为够不着而被实机听感才发现，抽出来之后单测就能钉住它。
void write_interleaved(const hrp::dsp::ChannelBuffer& buf, std::size_t frames, unsigned channels,
                       unsigned bits, bool is_float, unsigned valid_bits, double gain, std::uint8_t* dst) {
    const std::size_t bps = bits / 8u;
    for (std::size_t i = 0; i < frames; ++i) {
        for (unsigned ch = 0; ch < channels; ++ch) {
            const double x = (ch < buf.channels()) ? buf.channel(ch)[i] * gain : 0.0;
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
                // ★ 24 位有效 / 32 位容器：必须按标准**左对齐**，低 8 位为 0 ★
                // 直接写满 32 位（低 8 位非 0）不符合 wValidBitsPerSample 的约定；
                // 驱动若严格按有效位解释，那些位就成了噪声 —— 听感像失真，
                // 而且流层指标（时长/欠载/单位/无削波）全都正常，抓不到。
                const auto s = static_cast<std::int32_t>(hrp::io::quantize_sample(x, 32, 24));
                std::memcpy(p, &s, 4);
            } else {  // 32 位整数（有效位 = 32）
                const auto s = static_cast<std::int32_t>(hrp::io::quantize_sample(x, 32));
                std::memcpy(p, &s, 4);
            }
        }
    }
}

#endif  // _WIN32

}  // namespace

// ---------------------------------------------------------------------------

struct WasapiOutput::Impl {
#ifdef _WIN32
    IMMDeviceEnumerator* enumerator = nullptr;
    IMMDevice* device = nullptr;
    IAudioClient* client = nullptr;
    IAudioRenderClient* render = nullptr;
    HANDLE event = nullptr;
    ComGuard* com = nullptr;  // 生命周期跟随设备
    bool exclusive = false;
    bool started = false;
    bool first_submit = true;
    // 峰值保持窗口（"保持 N 秒"，默认 5 s；见 hrp/peak_hold.hpp）
    hrp::io::PeakHoldWindow hold_{5.0};

    void release() {
        if (client != nullptr && started) {
            client->Stop();
            started = false;
        }
        if (render != nullptr) {
            render->Release();
            render = nullptr;
        }
        if (client != nullptr) {
            client->Release();
            client = nullptr;
        }
        if (device != nullptr) {
            device->Release();
            device = nullptr;
        }
        if (enumerator != nullptr) {
            enumerator->Release();
            enumerator = nullptr;
        }
        if (event != nullptr) {
            ::CloseHandle(event);
            event = nullptr;
        }
        // COM 对象全部释放之后再反初始化
        delete com;
        com = nullptr;
    }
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
    if (impl_ != nullptr) {
        impl_->release();
    }
#endif
    buffer_frames_ = 0;
    device_period_ms_ = 0.0;
    diagnostics_.clear();
}

double WasapiOutput::buffer_ms() const noexcept {
    if (negotiated_.sample_rate == 0) {
        return 0.0;
    }
    return static_cast<double>(buffer_frames_) * 1000.0 /
           static_cast<double>(negotiated_.sample_rate);
}

std::vector<AudioEndpointInfo> enumerate_endpoints(std::string* error) {
    std::vector<AudioEndpointInfo> out;
#ifdef _WIN32
    ComGuard com;
    if (!com.usable()) {
        if (error != nullptr) {
            *error = "COM 初始化失败：" + hex(com.hr);
        }
        return out;
    }
    IMMDeviceEnumerator* en = nullptr;
    HRESULT hr = ::CoCreateInstance(kClsidEnumerator, nullptr, CLSCTX_ALL, kIidEnumerator,
                                   reinterpret_cast<void**>(&en));
    if (FAILED(hr) || en == nullptr) {
        if (error != nullptr) {
            *error = "创建 MMDeviceEnumerator 失败：" + hex(hr);
        }
        return out;
    }
    IMMDeviceCollection* col = nullptr;
    hr = en->EnumAudioEndpoints(eRender, DEVICE_STATE_ACTIVE, &col);
    if (FAILED(hr) || col == nullptr) {
        if (error != nullptr) {
            *error = "枚举渲染端点失败：" + hex(hr);
        }
        en->Release();
        return out;
    }
    UINT count = 0;
    col->GetCount(&count);
    // 默认端点用于标记
    IMMDevice* def = nullptr;
    std::string def_id;
    if (SUCCEEDED(en->GetDefaultAudioEndpoint(eRender, eConsole, &def)) && def != nullptr) {
        LPWSTR id = nullptr;
        if (SUCCEEDED(def->GetId(&id)) && id != nullptr) {
            def_id = to_utf8(id);
            ::CoTaskMemFree(id);
        }
        def->Release();
    }
    for (UINT i = 0; i < count; ++i) {
        IMMDevice* dev = nullptr;
        if (FAILED(col->Item(i, &dev)) || dev == nullptr) {
            continue;
        }
        AudioEndpointInfo info;
        LPWSTR id = nullptr;
        if (SUCCEEDED(dev->GetId(&id)) && id != nullptr) {
            info.id = to_utf8(id);
            ::CoTaskMemFree(id);
        }
        IPropertyStore* store = nullptr;
        if (SUCCEEDED(dev->OpenPropertyStore(STGM_READ, &store)) && store != nullptr) {
            PROPVARIANT pv;
            ::PropVariantInit(&pv);
            if (SUCCEEDED(store->GetValue(kPkeyFriendlyName, &pv)) && pv.vt == VT_LPWSTR) {
                info.friendly_name = to_utf8(pv.pwszVal);
            }
            ::PropVariantClear(&pv);
            store->Release();
        }
        IAudioClient* client = nullptr;
        if (SUCCEEDED(dev->Activate(kIidAudioClient, CLSCTX_ALL, nullptr,
                                    reinterpret_cast<void**>(&client))) &&
            client != nullptr) {
            WAVEFORMATEX* mix = nullptr;
            if (SUCCEEDED(client->GetMixFormat(&mix)) && mix != nullptr) {
                describe(mix, info.mix_channels, info.mix_rate, info.mix_bits, info.mix_is_float);
                ::CoTaskMemFree(mix);
            }
            client->Release();
        }
        info.is_default = (!def_id.empty() && info.id == def_id);
        out.push_back(info);
        dev->Release();
    }
    col->Release();
    en->Release();
#else
    if (error != nullptr) {
        *error = "本平台不支持 WASAPI";
    }
#endif
    return out;
}

// ---- 端点能力探测（唯一一份；hrp-audioinfo 与 hrp-play --list 共用）----

std::vector<ExclusiveFormat> candidate_pcm_formats() {
    // 常见采样率（44.1k 家族与 48k 家族，直到 DSD256 的 DoP 载体 705.6k）× 三种整数位宽。
    // 这张表是**唯一**一份：两个工具都从这里取，避免再次出现"同一端点两个说法"。
    static const unsigned kRates[] = {44100, 48000, 88200, 96000, 176400,
                                      192000, 352800, 384000, 705600};
    static const unsigned kBits[] = {16, 24, 32};
    std::vector<ExclusiveFormat> out;
    out.reserve(sizeof(kRates) / sizeof(kRates[0]) * (sizeof(kBits) / sizeof(kBits[0])));
    for (const unsigned r : kRates) {
        for (const unsigned b : kBits) {
            ExclusiveFormat f;
            f.rate = r;
            f.channels = 2;
            f.bits = b;
            f.is_float = false;
            out.push_back(f);
        }
    }
    return out;
}

std::string format_pcm_caps(const std::vector<ExclusiveFormat>& v) {
    if (v.empty()) {
        return "（没有可用的独占格式）";
    }
    std::string s;
    for (const ExclusiveFormat& f : v) {
        s += (s.empty() ? "" : " ") + std::to_string(f.rate) + "/" + std::to_string(f.bits);
    }
    return s;
}

std::string format_dop_caps(const std::vector<DopCapability>& v) {
    if (v.empty()) {
        return "（未探测）";
    }
    std::string s;
    for (const DopCapability& c : v) {
        if (!s.empty()) {
            s += " ";
        }
        s += c.name + "(" + std::to_string(c.dsd_rate) + ")";
        if (c.carrier_bits != 0) {
            s += " ✓载体" + std::to_string(c.carrier_rate) + "/" + std::to_string(c.carrier_bits);
        } else {
            s += " ✗（" + std::to_string(c.carrier_rate) + " 独占不支持）";
        }
    }
    return s;
}

EndpointCapabilities probe_endpoint_capabilities(const std::string& device_id) {
    EndpointCapabilities out;
    out.device_id = device_id;
#ifdef _WIN32
    ComGuard com;
    if (!com.usable()) {
        out.error = "COM 初始化失败：" + hex(com.hr);
        return out;
    }
    IMMDeviceEnumerator* en = nullptr;
    if (FAILED(::CoCreateInstance(kClsidEnumerator, nullptr, CLSCTX_ALL, kIidEnumerator,
                                  reinterpret_cast<void**>(&en))) ||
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
    if (FAILED(dev->Activate(kIidAudioClient, CLSCTX_ALL, nullptr,
                             reinterpret_cast<void**>(&client))) ||
        client == nullptr) {
        out.error = "IAudioClient 激活失败";
        dev->Release();
        en->Release();
        return out;
    }
    // 同一客户端上把所有候选问一遍（比每个格式重建一次 COM 链快得多）
    auto accepts = [&](unsigned rate, unsigned bits, unsigned valid_bits) {
        const WAVEFORMATEXTENSIBLE w = make_wfx(2, rate, bits, valid_bits, false);
        WAVEFORMATEX* closest = nullptr;
        const bool ok = client->IsFormatSupported(AUDCLNT_SHAREMODE_EXCLUSIVE,
                                                  reinterpret_cast<const WAVEFORMATEX*>(&w),
                                                  &closest) == S_OK;
        if (closest != nullptr) {
            ::CoTaskMemFree(closest);
        }
        return ok;
    };
    for (const ExclusiveFormat& f : candidate_pcm_formats()) {
        if (accepts(f.rate, f.bits, 0)) {
            out.exclusive_supported.push_back(f);
        }
    }
    // DoP 载体：DSD 率 / 16；容器 ≥24 位（先试"32 位容器 + 24 位有效"，这是我们在播放
    // 那条路上真正请求的组合），拿到能用的位宽就停。
    struct Dsd { unsigned rate; const char* name; };
    static const Dsd kDsd[] = {{2822400u, "DSD64"}, {5644800u, "DSD128"}, {11289600u, "DSD256"}};
    for (const Dsd& d : kDsd) {
        DopCapability c;
        c.dsd_rate = d.rate;
        c.name = d.name;
        c.carrier_rate = d.rate / 16u;  // 2822400/16 = 176400 …
        if (accepts(c.carrier_rate, 32, 24)) {
            c.carrier_bits = 32;  // 32 位容器 + 24 位有效
        } else if (accepts(c.carrier_rate, 24, 0)) {
            c.carrier_bits = 24;
        }
        out.dop.push_back(c);
    }
    client->Release();
    dev->Release();
    en->Release();
    out.probed = true;
    return out;
#else
    out.error = "非 Windows 平台：WASAPI 能力探测不可用";
    return out;
#endif
}

bool exclusive_format_supported(const std::string& device_id, unsigned rate, unsigned channels,
                                unsigned bits, bool is_float, unsigned valid_bits) {
#ifdef _WIN32
    ComGuard com;
    if (!com.usable()) {
        return false;
    }
    IMMDeviceEnumerator* en = nullptr;
    if (FAILED(::CoCreateInstance(kClsidEnumerator, nullptr, CLSCTX_ALL, kIidEnumerator,
                                  reinterpret_cast<void**>(&en))) ||
        en == nullptr) {
        return false;
    }
    std::string err;
    IMMDevice* dev = find_device(en, device_id, &err);
    bool ok = false;
    if (dev != nullptr) {
        IAudioClient* client = nullptr;
        if (SUCCEEDED(dev->Activate(kIidAudioClient, CLSCTX_ALL, nullptr,
                                    reinterpret_cast<void**>(&client))) &&
            client != nullptr) {
            const WAVEFORMATEXTENSIBLE w = make_wfx(channels, rate, bits, valid_bits, is_float);
            WAVEFORMATEX* closest = nullptr;
            ok = client->IsFormatSupported(AUDCLNT_SHAREMODE_EXCLUSIVE,
                                           reinterpret_cast<const WAVEFORMATEX*>(&w),
                                           &closest) == S_OK;
            if (closest != nullptr) {
                ::CoTaskMemFree(closest);
            }
            client->Release();
        }
        dev->Release();
    }
    en->Release();
    return ok;
#else
    (void)device_id;
    (void)rate;
    (void)channels;
    (void)bits;
    (void)is_float;
    return false;
#endif
}

ChosenOutput choose_output_format(const OutputConfig& preferred) {
    ChosenOutput r;
    r.config = preferred;

    auto fill_from_mix = [&r, &preferred]() {
        std::string e;
        for (const AudioEndpointInfo& info : enumerate_endpoints(&e)) {
            if (!preferred.device_id.empty() && info.id != preferred.device_id) {
                continue;
            }
            if (preferred.device_id.empty() && !info.is_default) {
                continue;
            }
            if (info.mix_rate != 0) {
                r.config.sample_rate = info.mix_rate;
                r.config.channels = info.mix_channels;
                r.config.bits = info.mix_bits;
                r.config.is_float = info.mix_is_float;
            }
            break;
        }
    };

    if (preferred.mode == ShareMode::Shared) {
        fill_from_mix();
        r.note = "共享模式：格式由系统混音器决定";
        return r;
    }
    // 独占候选阶梯：先按请求，再降位深，最后退到常见率/位深
    struct Cand {
        unsigned rate;
        unsigned bits;
        bool is_float;
        unsigned valid_bits;  // 0 = 与 bits 相同（聚合初始化时未列出的项会补 0）
    };
    const Cand ladder[] = {
        {preferred.sample_rate, preferred.bits, preferred.is_float, preferred.valid_bits},
        // "32 位容器 + 24 位有效"：DoP 参照实现用的 24 位样本，在只支持 16/32 的设备上
        // 对应的正是它。有效位宽是我们过去**从未请求过**的格式属性，所以单列一个候选。
        {preferred.sample_rate, 32, false, 24},
        {preferred.sample_rate, 24, false, 0},
        {preferred.sample_rate, 16, false, 0},
        {preferred.sample_rate, 32, false, 0},
        {96000, 24, false, 0},
        {96000, 16, false, 0},
        {48000, 24, false, 0},
        {48000, 16, false, 0},
        {44100, 16, false, 0},
    };
    for (const Cand& c : ladder) {
        if (c.rate == 0) {
            continue;
        }
        if (!exclusive_format_supported(preferred.device_id, c.rate, preferred.channels, c.bits,
                                        c.is_float, c.valid_bits)) {
            continue;
        }
        if (c.rate != preferred.sample_rate || c.bits != preferred.bits ||
            c.is_float != preferred.is_float || c.valid_bits != preferred.valid_bits) {
            char buf[288];
            if (c.valid_bits != preferred.valid_bits && c.valid_bits != 0) {
                std::snprintf(buf, sizeof(buf),
                              "请求 %u Hz / %u 位容器 %u 位有效%s -> 改用 %u Hz / %u 位容器 "
                              "%u 位有效%s",
                              preferred.sample_rate, preferred.bits, preferred.valid_bits,
                              preferred.is_float ? " float" : " int", c.rate, c.bits, c.valid_bits,
                              c.is_float ? " float" : " int");
            } else {
                std::snprintf(buf, sizeof(buf),
                              "请求 %u Hz / %u 位%s 被设备拒绝，已自动改用 %u Hz / %u 位%s",
                              preferred.sample_rate, preferred.bits,
                              preferred.is_float ? " float" : " int", c.rate, c.bits,
                              c.is_float ? " float" : " int");
            }
            r.note = buf;
        }
        r.config.sample_rate = c.rate;
        r.config.bits = c.bits;
        r.config.is_float = c.is_float;
        r.config.valid_bits = c.valid_bits;
        return r;
    }
    // 独占全不行 -> 退回共享模式（一定能用，但必须按混音格式喂数据）
    r.config.mode = ShareMode::Shared;
    r.config.is_float = true;
    r.config.bits = 32;
    fill_from_mix();
    r.note = "该端点在独占模式下不接受任何常见格式，已退回共享模式（按混音格式重采样）";
    return r;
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

#ifdef _WIN32
    // COM 必须在整个渲染期间保持初始化；随 Impl 一起管理，在释放完 COM 对象后再销毁
    impl_->com = new ComGuard();
    if (!impl_->com->usable()) {
        return fail("COM 初始化失败：" + hex(impl_->com->hr));
    }
    HRESULT hr = ::CoCreateInstance(kClsidEnumerator, nullptr, CLSCTX_ALL, kIidEnumerator,
                                   reinterpret_cast<void**>(&impl_->enumerator));
    if (FAILED(hr) || impl_->enumerator == nullptr) {
        return fail("创建 MMDeviceEnumerator 失败：" + hex(hr));
    }
    impl_->device = find_device(impl_->enumerator, config.device_id, error);
    if (impl_->device == nullptr) {
        return false;
    }
    hr = impl_->device->Activate(kIidAudioClient, CLSCTX_ALL, nullptr,
                                reinterpret_cast<void**>(&impl_->client));
    if (FAILED(hr) || impl_->client == nullptr) {
        return fail("激活 IAudioClient 失败：" + hex(hr));
    }

    // 设备周期
    REFERENCE_TIME def_period = 0;
    REFERENCE_TIME min_period = 0;
    impl_->client->GetDevicePeriod(&def_period, &min_period);
    device_period_ms_ = static_cast<double>(def_period) / 10000.0;

    WAVEFORMATEXTENSIBLE wfx{};
    DWORD flags = AUDCLNT_STREAMFLAGS_EVENTCALLBACK;
    REFERENCE_TIME duration = 0;
    REFERENCE_TIME periodicity = 0;

    if (config.mode == ShareMode::Shared) {
        WAVEFORMATEX* mix = nullptr;
        hr = impl_->client->GetMixFormat(&mix);
        if (FAILED(hr) || mix == nullptr) {
            return fail("取混音格式失败：" + hex(hr));
        }
        unsigned ch = 0;
        unsigned rate = 0;
        unsigned bits = 0;
        bool isf = false;
        describe(mix, ch, rate, bits, isf);
        negotiated_.channels = ch;
        negotiated_.sample_rate = rate;
        negotiated_.bits = bits;
        negotiated_.is_float = isf;
        std::memcpy(&wfx, mix, std::min<std::size_t>(sizeof(wfx), sizeof(WAVEFORMATEX) + mix->cbSize));
        if (mix->wFormatTag != WAVE_FORMAT_EXTENSIBLE) {
            wfx.Format = *mix;
        }
        ::CoTaskMemFree(mix);
        diagnostics_ = "共享模式：格式由系统混音器决定，WASAPI 不做采样率转换，" +
                       std::string("调用方必须自行重采样到混音率");
    } else {
        wfx = make_wfx(config.channels, config.sample_rate, config.bits, config.valid_bits, config.is_float);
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
                        std::to_string(config.channels) + " ch / " +
                        std::to_string(config.bits) + (config.is_float ? " 位 float" : " 位 int") +
                        "，" + hex(sup) + extra +
                        "。用 --list 或 hrp-audioinfo 查看该端点支持的格式。");
        }
        // 独占模式：优先用设备周期（延迟更低），失败则退回设备默认
        if (config.zero_period) {
            duration = 0;
            periodicity = 0;  // 让驱动决定（等价于完全不指定周期）
        } else if (config.period_ms != 0) {
            duration = static_cast<REFERENCE_TIME>(config.period_ms) * 10000;
            periodicity = duration;
        } else if (def_period > 0) {
            // 用**设备默认周期**而不是最小周期：独占模式下缓冲至少要有一个周期，
            // 默认周期（通常 10 ms）兼容性最好。最小周期常被驱动"接受"却喂不动 ——
            // 实测某 USB DAC：最小周期给出 144 帧缓冲（3 ms），Initialize 成功、
            // 但设备从不消费，看起来像"设备没有时钟"，其实是我们请求了不合适的周期。
            // 默认给 40 ms，而不是一个设备周期（通常 10 ms）：
            //   · 播放不需要低延迟，更大的缓冲能吸收调度抖动与磁盘 I/O 尖峰；
            //   · 每次回调喂的数据变多，系统调用频率同比下降，对磁盘更友好。
            // 用 --period-ms 可调（例如 --period-ms 10 换低延迟）。
            duration = kDefaultBufferHns;
            periodicity = kDefaultBufferHns;
        } else if (min_period > 0) {
            duration = min_period;
            periodicity = min_period;
        }
    }

    hr = impl_->client->Initialize(config.mode == ShareMode::Exclusive
                                       ? AUDCLNT_SHAREMODE_EXCLUSIVE
                                       : AUDCLNT_SHAREMODE_SHARED,
                                   flags, duration, periodicity,
                                   reinterpret_cast<const WAVEFORMATEX*>(&wfx), nullptr);
if (FAILED(hr) && duration != 0) {
        // 独占模式最常见的失败是 AUDCLNT_E_BUFFER_SIZE_NOT_ALIGNED：
        // 请求的周期换算到该采样率下不是整数帧。文档做法是取实际缓冲帧数，
        // 反算出对齐后的 duration 再 Initialize 一次。
        UINT32 probe_frames = 0;
        if (SUCCEEDED(impl_->client->GetBufferSize(&probe_frames)) && probe_frames != 0 &&
            negotiated_.sample_rate != 0) {
            const double hns = 10000.0 * 1000.0 /
                               static_cast<double>(negotiated_.sample_rate) *
                               static_cast<double>(probe_frames);
            const auto aligned = static_cast<REFERENCE_TIME>(hns + 0.5);
            hr = impl_->client->Initialize(
                config.mode == ShareMode::Exclusive ? AUDCLNT_SHAREMODE_EXCLUSIVE
                                                    : AUDCLNT_SHAREMODE_SHARED,
                flags, aligned, aligned,
                reinterpret_cast<const WAVEFORMATEX*>(&wfx), nullptr);
            if (SUCCEEDED(hr)) {
                note(diagnostics_, "；已按对齐后的缓冲帧数重试成功（原始周期不是整数帧）");
            }
        }
    }
    if (FAILED(hr) && duration != 0) {
        // 退回设备默认周期再试一次（不同驱动的周期约束差别很大）
        hr = impl_->client->Initialize(config.mode == ShareMode::Exclusive
                                           ? AUDCLNT_SHAREMODE_EXCLUSIVE
                                           : AUDCLNT_SHAREMODE_SHARED,
                                       flags, 0, 0,
                                       reinterpret_cast<const WAVEFORMATEX*>(&wfx), nullptr);
        if (SUCCEEDED(hr)) {
            note(diagnostics_, "；设备拒绝自定义周期，已退回默认周期");
        }
    }
    if (FAILED(hr)) {
        std::string msg = "IAudioClient::Initialize 失败：" + hex(hr);
        // 0x8889000A = AUDCLNT_E_DEVICE_IN_USE。这一条极容易误判成"格式不支持"，
        // 实际是别的程序正独占着这个端点（例如 foobar2000 或上一次未退出的进程）。
        if (hr == static_cast<HRESULT>(0x8889000Au)) {
            msg += "（AUDCLNT_E_DEVICE_IN_USE：设备被别的程序占用。"
                   "请先关闭 foobar2000 等播放器，或换一个端点）";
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
    hr = impl_->client->GetService(kIidRenderClient,
                                   reinterpret_cast<void**>(&impl_->render));
    if (FAILED(hr) || impl_->render == nullptr) {
        return fail("取 IAudioRenderClient 失败：" + hex(hr));
    }
    impl_->first_submit = true;
    impl_->exclusive = (config.mode == ShareMode::Exclusive);
    stats_ = Stats{};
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
        const UINT32 space = static_cast<UINT32>(buffer_frames_) - padding;
        if (space == 0) {
            break;
        }
        BYTE* data = nullptr;
        if (FAILED(impl_->render->GetBuffer(space, &data)) || data == nullptr) {
            break;
        }
        std::memset(data, 0, static_cast<std::size_t>(space) *
                                 negotiated_.channels * (negotiated_.bits / 8u));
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
        // 这一条**必须**检查：Start 失败时设备永远不会消费缓冲，
        // 表面症状是"等待超时 / 设备不消费"，极易误判成设备或缓冲问题。
        note(diagnostics_, ("IAudioClient::Start 失败：" + hex(hr)).c_str());
        return false;
    }
    impl_->started = true;
    return true;
#else
    return false;
#endif
}

void WasapiOutput::set_render_seconds(double s) noexcept { stats_.render_seconds = s; }

void WasapiOutput::set_peak_hold_seconds(double s) noexcept {
    // 清空窗口：改时长时旧窗口里的时间戳按新时长解释会给出错误的保持时长
    peak_hold_seconds_ = s;
    impl_->hold_.reset(s);
    stats_.window_peak_db = -1000.0;
    stats_.window_true_peak_db = -1000.0;
    stats_.window_clip_samples = 0;
    stats_.window_held_seconds = 0.0;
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
    if (impl_->exclusive) {
        // 独占模式：缓冲正好是一个设备周期，事件到来即**整块可写**。
        //
        // 注意：独占模式下 GetCurrentPadding 的语义不是"未播放帧数"。
        // 实测它在 Initialize 之后（尚未写入任何数据）就返回整个缓冲大小，
        // 于是 `可用 = 缓冲 - padding` 恒为 0 —— 我们永远不写数据、设备永远不消费，
        // 看起来像"设备没有时钟"，实际是自己把路堵死了。
        return buffer_frames_;
    }
    UINT32 padding = 0;
    if (FAILED(impl_->client->GetCurrentPadding(&padding))) {
        return 0;
    }
    if (padding >= buffer_frames_) {
        return 0;
    }
    return buffer_frames_ - padding;
#else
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

void WasapiOutput::submit(const hrp::dsp::ChannelBuffer& buf, std::size_t frames) {
#ifdef _WIN32
    if (!is_open() || frames == 0) {
        return;
    }
    std::size_t limit = frames;
    if (impl_->exclusive) {
        limit = std::min<std::size_t>(frames, buffer_frames_);
    } else {
        // 欠载检测只对共享模式有意义（独占模式下"可用空间"恒等于整块）
        const std::size_t space = writable_frames();
        if (!impl_->first_submit && space >= buffer_frames_) {
            ++stats_.discontinuities;
        }
        limit = std::min<std::size_t>(frames, space);
    }
    const UINT32 want = static_cast<UINT32>(limit);
    if (want == 0) {
        return;
    }
    BYTE* data = nullptr;
    if (FAILED(impl_->render->GetBuffer(want, &data)) || data == nullptr) {
        return;
    }
    // ★ 电平测量：就测在**送进设备的那一份数据**上 ★
    // 这是被证明过的点：HRP_DUMP_PCM 转储的就是 write_interleaved 收到的字节，
    // 而纯字节比对表明它与源逐字节相同。
    //（先在工具层"包一层 fill"试过 —— 读数与源不符，说明那个缓冲并不是最终提交的数据。
    //  放在这里还自动覆盖所有调用方与所有分支，包括 DoP 载体与增益启用的情况。）
    {
        static std::vector<hrp::dsp::TruePeak> meters;
        const auto nch = static_cast<std::size_t>(negotiated_.channels);
        if (meters.size() < nch) {
            meters.assign(nch, hrp::dsp::TruePeak());
        }
        bool over = false;
        std::size_t clips = 0;
        double sp = -1000.0;
        double tp = -1000.0;
        // ★ 本段的读数（用于"峰值保持 N 秒"的窗口）★
        double block_sp = -1000.0;
        double block_tp = -1000.0;
        std::uint64_t block_clips = 0;
        // ★ 增益必须算进来 ★：增益是在 write_interleaved 内部施加的，
        // 若这里不带上它，读数就与增益无关 —— 实测症状是 --gain-db +6 时
        // 状态行仍显示与 0 dB 完全相同的电平。
        const double meter_gain = std::pow(10.0, negotiated_.gain_db / 20.0);
        for (std::size_t c = 0; c < nch; ++c) {
            if (c < static_cast<std::size_t>(buf.channels())) {
                meters[c].process(buf.channel(static_cast<unsigned>(c)), want, meter_gain);
            }
            const auto r = meters[c].read();
            const auto blk = meters[c].take_block();  // 读后清零；累计量不受影响
            sp = std::max(sp, r.sample_peak_db);
            tp = std::max(tp, r.true_peak_db);
            clips += r.clip_samples;
            over = over || r.true_peak_over;
            block_sp = std::max(block_sp, blk.sample_peak_db);
            block_tp = std::max(block_tp, blk.true_peak_db);
            block_clips += blk.clip_samples;
        }
        stats_.sample_peak_db = sp;
        stats_.true_peak_db = tp;
        stats_.clip_samples = static_cast<std::uint64_t>(clips);
        stats_.true_peak_over = over;
        // ★ 窗口（"峰值保持 N 秒"）★：时间基准是**已提交的音频时间**（帧/采样率）。
        // 用音频时间而不是墙钟：电平是信号的属性，设备卡一下不该让"保持"过期；
        // 而且这样同样的素材 + 同样的时长会得到同样的读数（可复现）。
        const double audio_t =
            (negotiated_.sample_rate > 0)
                ? static_cast<double>(stats_.frames + want) / static_cast<double>(negotiated_.sample_rate)
                : 0.0;
        impl_->hold_.push(audio_t, block_sp, block_tp, block_clips);
        stats_.window_peak_db = impl_->hold_.peak_db();
        stats_.window_true_peak_db = impl_->hold_.true_peak_db();
        stats_.window_clip_samples = impl_->hold_.clip_samples();
        stats_.window_held_seconds = impl_->hold_.held_seconds(audio_t);
        stats_.window_audio_seconds = audio_t;
    }
    write_interleaved(buf, want, negotiated_.channels, negotiated_.bits, negotiated_.is_float,
                       negotiated_.valid_bits, std::pow(10.0, negotiated_.gain_db / 20.0), data);
    // ★ 内容转储（排障设施）★ HRP_DUMP_PCM=<路径> 时把**真正送给设备的字节**存下来。
    // 为什么需要它：流层指标（时长/欠载/单位/源产出比）全绿也可能**内容是错的** ——
    // 这一轮就卡在这里。唯一可靠的办法是把送出去的字节拿出来自己算。
    // 用环境变量而不是命令行选项：它纯粹是排障用的，不该进入正式接口。
    // ★ 转储必须**自报**（写在哪、多少字节、失败原因）★：以前它完全静默，
    // 于是"设了变量但没生成文件"和"没转储"在用户眼里一模一样（实测卡住过一次）。
    {
        static HANDLE dump_file = [this]() -> HANDLE {
            char dump_path[MAX_PATH] = {};
            const DWORD got = ::GetEnvironmentVariableA("HRP_DUMP_PCM", dump_path, MAX_PATH);
            if (got == 0) {
                return INVALID_HANDLE_VALUE;  // 没要求转储
            }
            if (got >= MAX_PATH) {
                stats_.dump_error = "HRP_DUMP_PCM 的路径太长（超过 MAX_PATH）";
                return INVALID_HANDLE_VALUE;
            }
            const HANDLE h = ::CreateFileA(dump_path, GENERIC_WRITE, FILE_SHARE_READ, nullptr,
                                           CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
            if (h == INVALID_HANDLE_VALUE) {
                stats_.dump_error = std::string("无法创建转储文件（错误码 ") +
                                    std::to_string(::GetLastError()) + "）";
                return INVALID_HANDLE_VALUE;
            }
            stats_.dump_path = dump_path;
            return h;
        }();
        if (dump_file != INVALID_HANDLE_VALUE) {
            const std::size_t dump_bytes =
                static_cast<std::size_t>(want) * negotiated_.channels * (negotiated_.bits / 8u);
            DWORD written = 0;
            if (::WriteFile(dump_file, data, static_cast<DWORD>(dump_bytes), &written, nullptr) !=
                0) {
                stats_.dump_bytes += written;
            } else if (stats_.dump_error.empty()) {
                stats_.dump_error = std::string("写入转储文件失败（错误码 ") +
                                    std::to_string(::GetLastError()) + "）";
            }
        }
    }
    impl_->render->ReleaseBuffer(want, 0);
    impl_->first_submit = false;
    ++stats_.buffers;
    stats_.frames += want;
#else
    (void)buf;
    (void)frames;
#endif
}

// ---------------------------------------------------------------------------

bool AudioRenderer::run(WasapiOutput& out, const FillFn& fill, std::size_t max_frames,
                        unsigned timeout_ms, std::string* error, const TickFn& tick,
                        const IdleFn& idle) {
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
    const auto render_t0 = std::chrono::steady_clock::now();
    if (!out.start()) {
        if (error != nullptr) {
            *error = "启动音频流失败：" + out.diagnostics();
        }
        return false;
    }

    std::size_t total = 0;
    unsigned consecutive_failures = 0;
    bool ok = true;
    for (;;) {
        const std::size_t space = out.wait_for_space(timeout_ms);
        if (space == 0) {
            if (++consecutive_failures < 10) {
                continue;
            }
            if (error != nullptr) {
                const WasapiOutput::Stats& st = out.stats();
                char buf[384];
                if (st.no_space > 0) {
                    // 被唤醒却没有空间 —— 设备从不消费缓冲。这是**环境**问题，
                    // 不是播放代码的问题，必须说清楚，否则会让人白查很久。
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
        out.submit(block, got);
        total += got;
        if (tick) {
            tick();  // 数据已经交给设备，此刻做 I/O 不再威胁缓冲
        }
    }
    out.set_render_seconds(
        std::chrono::duration<double>(std::chrono::steady_clock::now() - render_t0).count());
    // 收尾排空：再喂两轮静音把设备缓冲里的残余音频推出去。
    // 不这么做时，某些虚拟设备会把最后一段缓冲**反复回放**
    //（听感就是"几秒钟的音乐在循环"），而代码层面其实已经结束了。
    // ★ 空闲内容必须由调用方决定 ★：DoP 的空闲是"标记 + 静音负载"的成帧数据，
    // 裸 0 在那个语境下不是合法流（标记断了）。实测过：这里曾是 14112 帧全 0。
    if (ok) {
        for (int i = 0; i < 2; ++i) {
            const std::size_t space = out.wait_for_space(200);
            if (space == 0) {
                break;
            }
            if (idle) {
                idle(block, space);
            } else {
                for (unsigned ch = 0; ch < channels; ++ch) {
                    std::memset(block.channel(ch), 0, space * sizeof(double));
                }
            }
            out.submit(block, space);
        }
    }
    out.stop();
    return ok;
}

}  // namespace hrp::io