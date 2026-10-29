// ASIO 驱动枚举与静态能力（STAGE：M2 的 ASIO 路径第 1 层）
//
// 接口声明来自 Steinberg ASIO SDK 头（third_party/asio_sdk，SYSTEM 包含）。
// 本文件是**唯一**接触 vendor 头的地方：其余代码只用 hrp::io::asio 的接口与结构体。
//
// ## 两个必须记住的 ASIO 约定（都是踩出来的）
//
// 1. **驱动的 CLSID 同时就是请求的 IID**：
//    `CoCreateInstance(clsid, nullptr, CLSCTX_INPROC_SERVER, **clsid**, ...)`。
//    不能先请求 `IID_IUnknown` 再 `reinterpret_cast<IASIO*>` —— 那拿到的是只有 3 个槽的
//    IUnknown vtable，调用 `getDriverName` 时**直接访问违规**（旧仓库实测 0xC0000005）。
//
// 2. **探测会改设备状态**：`init()` + `getSampleRate()` 之后，设备当前采样率会被驱动改成
//    它自己的值（旧仓库实测：探测后设备从 176400 Hz 变成 48000 Hz）。
//    所以**播放路径必须用 `probe_capabilities = false`**（只读注册表、不 CoCreateInstance）；
//    只有"列出驱动能力"这种显式操作才探。
//
// DSD 相关：本项目不做 DSD/DoP，所以这里**不探测** `future(kAsioCanDoIoFormat)`。

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <objbase.h>

#include <iasiodrv.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include <hrp/asio_info.hpp>
#include <hrp/asio_pcm.hpp>

namespace hrp::io::asio {
namespace {

constexpr wchar_t kAsioKey[] = L"SOFTWARE\\ASIO";
constexpr wchar_t kWowAsioKey[] = L"SOFTWARE\\WOW6432Node\\ASIO";

[[nodiscard]] std::string utf8(const std::wstring& value) {
    if (value.empty()) {
        return {};
    }
    const int bytes = ::WideCharToMultiByte(CP_UTF8, 0, value.data(),
                                             static_cast<int>(value.size()), nullptr, 0,
                                             nullptr, nullptr);
    if (bytes <= 0) {
        return {};
    }
    std::string out(static_cast<std::size_t>(bytes), '\0');
    ::WideCharToMultiByte(CP_UTF8, 0, value.data(), static_cast<int>(value.size()), out.data(),
                          bytes, nullptr, nullptr);
    return out;
}

[[nodiscard]] bool read_reg_string(HKEY key, const wchar_t* name, std::wstring& out) {
    DWORD type = 0;
    DWORD bytes = 0;
    if (::RegQueryValueExW(key, name, nullptr, &type, nullptr, &bytes) != ERROR_SUCCESS ||
        (type != REG_SZ && type != REG_EXPAND_SZ) || bytes < sizeof(wchar_t)) {
        return false;
    }
    std::vector<wchar_t> data(bytes / sizeof(wchar_t) + 1u, L'\0');
    if (::RegQueryValueExW(key, name, nullptr, &type, reinterpret_cast<BYTE*>(data.data()),
                           &bytes) != ERROR_SUCCESS) {
        return false;
    }
    out.assign(data.data());
    return true;
}

[[nodiscard]] std::string hresult_text(HRESULT hr) {
    char buf[64];
    std::snprintf(buf, sizeof(buf), "HRESULT 0x%08lX", static_cast<unsigned long>(hr));
    return buf;
}

struct ComGuard {
    HRESULT hr = ::CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
    ~ComGuard() {
        if (SUCCEEDED(hr)) {
            ::CoUninitialize();
        }
    }
};

struct AsioGuard {
    IASIO* value = nullptr;
    ~AsioGuard() {
        if (value != nullptr) {
            value->Release();
        }
    }
};

[[nodiscard]] bool seen_clsid(const std::vector<DriverReport>& reports, const std::string& clsid) {
    return std::any_of(reports.begin(), reports.end(), [&](const DriverReport& report) {
        return report.clsid == clsid;
    });
}

void query_one(HKEY root, const wchar_t* root_name, const std::wstring& subkey,
               std::vector<DriverReport>& reports, bool probe_capabilities) {
    HKEY key = nullptr;
    const std::wstring full_key = std::wstring(root_name) + L"\\" + subkey;
    if (::RegOpenKeyExW(root, full_key.c_str(), 0, KEY_READ, &key) != ERROR_SUCCESS) {
        return;
    }
    std::wstring clsid_text;
    const bool have_clsid = read_reg_string(key, L"CLSID", clsid_text);
    DriverReport report;
    report.registry_name = utf8(subkey);
    if (!have_clsid) {
        report.error = "ASIO 注册项缺少 CLSID";
        reports.push_back(std::move(report));
        ::RegCloseKey(key);
        return;
    }
    report.clsid = utf8(clsid_text);
    if (seen_clsid(reports, report.clsid)) {
        ::RegCloseKey(key);
        return;
    }
    CLSID clsid{};
    if (FAILED(::CLSIDFromString(clsid_text.c_str(), &clsid))) {
        report.error = "CLSID 无法解析：" + report.clsid;
        reports.push_back(std::move(report));
        ::RegCloseKey(key);
        return;
    }
    // ---- 实现模块路径：**三种注册形态都要认**（2026-10-29 用户实测 MOTU）----
    //   ① ASIO 键下的 `dll` 值      —— 有的驱动直接写在这里
    //   ② ASIO 键下的 `drv` 值      —— 用户实测存在的形态；以前只读 InprocServer32，这类驱动会显示成"没有模块"
    //   ③ InprocServer32 的默认值   —— 本机 MOTU 就是这样，而且它指向 **MFWAASIO.DRV**（不是 .dll）
    //   ⇒ 字段名沿用 dll_path（不动既有调用方），语义是"实现模块"；来源记在 module_source 里。
    std::wstring dll_path;
    if (read_reg_string(key, L"dll", dll_path)) {
        report.module_source = "asio-key:dll";
    } else if (read_reg_string(key, L"drv", dll_path)) {
        report.module_source = "asio-key:drv";
    } else {
        dll_path.clear();
        HKEY server = nullptr;
        const std::wstring server_path =
            L"SOFTWARE\\Classes\\CLSID\\" + clsid_text + L"\\InprocServer32";
        if (::RegOpenKeyExW(root, server_path.c_str(), 0, KEY_READ, &server) == ERROR_SUCCESS) {
            (void)read_reg_string(server, nullptr, dll_path);
            ::RegCloseKey(server);
        }
        if (dll_path.empty()) {
            HKEY classes = nullptr;
            if (::RegOpenKeyExW(HKEY_LOCAL_MACHINE,
                                (std::wstring(L"SOFTWARE\\Classes\\CLSID\\") + clsid_text +
                                 L"\\InprocServer32")
                                    .c_str(),
                                0, KEY_READ, &classes) == ERROR_SUCCESS) {
                (void)read_reg_string(classes, nullptr, dll_path);
                ::RegCloseKey(classes);
            }
        }
        if (!dll_path.empty()) {
            report.module_source = "inprocserver32";
        }
    }
    report.dll_path = utf8(dll_path);

    if (!probe_capabilities) {
        // 只读注册表：不激活 COM 对象（播放路径用这一种，避免探测顺手改掉设备采样率）
        reports.push_back(std::move(report));
        ::RegCloseKey(key);
        return;
    }

    // 逐个驱动计时（2026-10-29）：有的驱动 init 要好几秒，得能指出来是哪个
    const auto probe_t0 = std::chrono::steady_clock::now();
    AsioGuard asio_guard;
    const HRESULT create_hr = ::CoCreateInstance(clsid, nullptr, CLSCTX_INPROC_SERVER, clsid,
                                                 reinterpret_cast<void**>(&asio_guard.value));
    if (FAILED(create_hr) || asio_guard.value == nullptr) {
        report.error = "CoCreateInstance 失败：" + hresult_text(create_hr);
        report.probe_ms = static_cast<long>(
            std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now() - probe_t0)
                .count());
        reports.push_back(std::move(report));
        ::RegCloseKey(key);
        return;
    }

    IASIO* asio = asio_guard.value;
    char name[32] = {};
    (void)asio->getDriverName(name);
    report.driver_name = name;

    const ASIOBool initialized = asio->init(nullptr);
    if (initialized == ASIOFalse) {
        char message[124] = {};
        asio->getErrorMessage(message);
        report.error = std::string("ASIO init 失败") +
                       (message[0] != '\0' ? ": " + std::string(message) : "");
        report.probe_ms = static_cast<long>(
            std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now() - probe_t0)
                .count());
        reports.push_back(std::move(report));
        ::RegCloseKey(key);
        return;
    }

    (void)asio->getChannels(&report.input_channels, &report.output_channels);
    (void)asio->getLatencies(&report.input_latency, &report.output_latency);
    (void)asio->getBufferSize(&report.min_buffer, &report.max_buffer, &report.preferred_buffer,
                              &report.granularity);
    (void)asio->getSampleRate(&report.current_rate);
    // ★ ASIO/驱动版本（2026-10-27 补）★ `getDriverVersion()` 是**打包值**：
    //   高 16 位 = ASIO 版本（如 2 = ASIO 2.3），低 16 位 = 驱动自己的版本号。
    //   以前这两个字段没人填，sp-list 就打成 "ASIO 版本 0"—— 看起来像驱动不报版本。
    const long packed = asio->getDriverVersion();
    report.asio_version = (packed >> 16) & 0xFFFF;
    report.driver_version = packed & 0xFFFF;

    // ★ 候选率表跟着 auto 的口径走 ★ 2026-10-25：去掉 384k 天花板，覆盖 705.6k / 768k，
    //   否则 `--list` 里看不到这些率，auto 也就无从选择。
    const double candidates[] = {44100.0,  48000.0,  88200.0,  96000.0,  176400.0, 192000.0,
                                 352800.0, 384000.0, 705600.0, 768000.0};
    for (const double rate : candidates) {
        if (asio->canSampleRate(rate) == ASE_OK) {
            report.supported_rates.push_back(rate);
        }
    }

    // ★ 输入 + 输出通道信息（2026-10-29）★ 两个方向都要：用户要按端口对核对
    //   "WASAPI 里每对 IO 一个设备 / ASIO 里只有一个设备"这件事，只看输出不够。
    const long total = report.input_channels + report.output_channels;
    for (long channel = 0; channel < total; ++channel) {
        DriverReport::Channel ch;
        ch.index = channel;
        ch.is_input = (channel >= report.output_channels);
        ASIOChannelInfo info{};
        // ASIO 的通道编号是全局的：0..N-1 是输出，N..N+M-1 是输入（SDK 约定）
        info.channel = channel;
        info.isInput = ch.is_input ? ASIOTrue : ASIOFalse;
        if (asio->getChannelInfo(&info) == ASE_OK) {
            ch.sample_type = static_cast<long>(info.type);
            ch.name = info.name;
        }
        report.channels.push_back(std::move(ch));
    }
    for (const DriverReport::Channel& ch : report.channels) {
        if (ch.is_input) { continue; }
        const SampleTypeInfo ti = describe_sample_type(ch.sample_type);
        char type[128];
        std::snprintf(type, sizeof(type), "out%ld: type=%ld(%s) name=%s", ch.index,
                      ch.sample_type, ti.name, ch.name.c_str());
        report.output_channel_types.emplace_back(type);
    }

    // IASIO::init 没有配对的公开 close：释放 COM 对象即结束驱动实例。
    // 这个探测**不**调用 start/createBuffers。
        report.probe_ms = static_cast<long>(
            std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now() - probe_t0)
                .count());
    reports.push_back(std::move(report));
    ::RegCloseKey(key);
}

void enumerate_registry_root(HKEY root, const wchar_t* root_name,
                             std::vector<DriverReport>& reports, bool probe_capabilities) {
    HKEY key = nullptr;
    if (::RegOpenKeyExW(root, root_name, 0, KEY_READ, &key) != ERROR_SUCCESS) {
        return;
    }
    for (DWORD index = 0;; ++index) {
        wchar_t name[256] = {};
        DWORD name_len = static_cast<DWORD>(sizeof(name) / sizeof(name[0]));
        const LONG status =
            ::RegEnumKeyExW(key, index, name, &name_len, nullptr, nullptr, nullptr, nullptr);
        if (status != ERROR_SUCCESS) {
            break;
        }
        query_one(HKEY_LOCAL_MACHINE, root_name, name, reports, probe_capabilities);
    }
    ::RegCloseKey(key);
}

}  // namespace

std::vector<DriverReport> enumerate_drivers(std::string* error, bool probe_capabilities) {
    std::vector<DriverReport> reports;
    ComGuard com;
    if (FAILED(com.hr) && com.hr != RPC_E_CHANGED_MODE) {
        if (error != nullptr) {
            *error = "CoInitializeEx 失败：" + hresult_text(com.hr);
        }
        return reports;
    }
    enumerate_registry_root(HKEY_LOCAL_MACHINE, kAsioKey, reports, probe_capabilities);
    enumerate_registry_root(HKEY_LOCAL_MACHINE, kWowAsioKey, reports, probe_capabilities);
    return reports;
}

}  // namespace hrp::io::asio

