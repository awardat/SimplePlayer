// ASIO 1.2 capability enumeration.
//
// The interface declarations come from the Steinberg ASIO SDK headers kept in
// third_party/asio_sdk. They are isolated here: the rest of HRPlayer never
// includes the vendor headers or depends on their macros.

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <objbase.h>

#include <iasiodrv.h>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include <hrp/asio_info.hpp>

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
    std::wstring dll_path;
    HKEY server = nullptr;
    const std::wstring server_path = L"SOFTWARE\\Classes\\CLSID\\" + clsid_text +
                                     L"\\InprocServer32";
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
    report.dll_path = utf8(dll_path);

    if (!probe_capabilities) {
        // 只读注册表：不激活 COM 对象。播放路径用这一种，避免探测顺手改掉设备采样率。
        reports.push_back(std::move(report));
        ::RegCloseKey(key);
        return;
    }

    AsioGuard asio_guard;
    // 关键的 ASIO SDK 约定：ASIO 驱动把自己的 CLSID 同时作为请求的接口 IID。
    // 参照实现（RtAudio/Steinberg ASIO host）也是 CoCreateInstance(..., clsid, ...)。
    // 不能先请求 IID_IUnknown 再 reinterpret_cast：那会拿到只有 3 个槽的 IUnknown
    // vtable，调用 getDriverName 时直接访问违规（之前 hrp-asioinfo 的 0xC0000005）。
    const HRESULT create_hr = ::CoCreateInstance(clsid, nullptr, CLSCTX_INPROC_SERVER, clsid,
                                                 reinterpret_cast<void**>(&asio_guard.value));
    if (FAILED(create_hr) || asio_guard.value == nullptr) {
        report.error = "CoCreateInstance 失败：" + hresult_text(create_hr);
        reports.push_back(std::move(report));
        ::RegCloseKey(key);
        return;
    }

    IASIO* asio = asio_guard.value;
    char name[32] = {};
    (void)asio->getDriverName(name);
    report.driver_name = name;
    report.driver_version = asio->getDriverVersion();

    const ASIOBool initialized = asio->init(nullptr);
    if (initialized == ASIOFalse) {
        char message[124] = {};
        asio->getErrorMessage(message);
        report.error = std::string("ASIO init 失败") +
                       (message[0] != '\0' ? ": " + std::string(message) : "");
        reports.push_back(std::move(report));
        ::RegCloseKey(key);
        return;
    }

    (void)asio->getChannels(&report.input_channels, &report.output_channels);
    (void)asio->getLatencies(&report.input_latency, &report.output_latency);
    (void)asio->getBufferSize(&report.min_buffer, &report.max_buffer, &report.preferred_buffer,
                              &report.granularity);
    (void)asio->getSampleRate(&report.current_rate);

    const double candidates[] = {44100.0, 48000.0, 88200.0, 96000.0, 176400.0,
                                 192000.0, 352800.0, 384000.0, 705600.0, 2822400.0,
                                 5644800.0, 11289600.0};
    for (double rate : candidates) {
        if (asio->canSampleRate(rate) == ASE_OK) {
            report.supported_rates.push_back(rate);
        }
    }

    for (long channel = 0; channel < report.output_channels && channel < 32; ++channel) {
        ASIOChannelInfo info{};
        info.channel = channel;
        info.isInput = ASIOFalse;
        if (asio->getChannelInfo(&info) == ASE_OK) {
            char type[64];
            std::snprintf(type, sizeof(type), "out%ld: type=%ld name=%s", channel,
                          static_cast<long>(info.type), info.name);
            report.output_channel_types.emplace_back(type);
        }
    }

    ASIOIoFormat format{};
    format.FormatType = kASIODSDFormat;
    const ASIOError dsd_error = asio->future(kAsioCanDoIoFormat, &format);
    report.dsd_format_result = dsd_error;
    report.native_dsd_format = (dsd_error == ASE_OK || dsd_error == ASE_SUCCESS) &&
                               format.FormatType == kASIODSDFormat;

    // IASIO::init has no matching public close method; disposing the COM object
    // ends the driver instance. Do not call start/createBuffers in this probe.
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
        DWORD name_len = static_cast<DWORD>(std::size(name));
        const LONG status = ::RegEnumKeyExW(key, index, name, &name_len, nullptr, nullptr, nullptr,
                                             nullptr);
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
