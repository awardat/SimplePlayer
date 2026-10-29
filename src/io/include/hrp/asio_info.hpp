#pragma once

#include <string>
#include <vector>

namespace hrp::io::asio {

struct DriverReport {
    std::string registry_name;
    std::string clsid;
    // 模块路径：可能是 .dll，也可能是 **.drv**（MOTU 就是 `MFWAASIO.DRV`）。
    // 名字沿用 dll_path 是为了不动既有调用方；语义是"实现模块"。
    std::string dll_path;
    // 这个路径**从哪读到的**（诊断用）：`asio-key:dll` / `asio-key:drv` /
    // `inprocserver32` / 空 = 没找到。有些驱动的注册只写 `drv`，不写 InprocServer32。
    std::string module_source;
    std::string driver_name;
    long asio_version = 0;
    long driver_version = 0;
    long input_channels = 0;
    long output_channels = 0;
    long input_latency = 0;
    long output_latency = 0;
    long min_buffer = 0;
    long max_buffer = 0;
    long preferred_buffer = 0;
    long granularity = 0;
    double current_rate = 0.0;
    std::vector<double> supported_rates;
    std::vector<std::string> output_channel_types;
    bool native_dsd_format = false;
    long dsd_format_result = 0;
    std::string error;
};

// Enumerate registered Windows ASIO drivers and query their static capabilities.
// This does not create buffers or start audio.
//
// probe_capabilities = false 时**只读注册表**：不 CoCreateInstance、不 init。
// 播放路径必须用这一种 —— 探测会对每个驱动调 init()+getSampleRate()，那会改变
// 设备的当前采样率（实测：探测后设备从 176400 Hz 变成 48000 Hz）。
[[nodiscard]] std::vector<DriverReport> enumerate_drivers(std::string* error = nullptr,
                                                          bool probe_capabilities = true);

}  // namespace hrp::io::asio
