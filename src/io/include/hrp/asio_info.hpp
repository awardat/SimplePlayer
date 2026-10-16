#pragma once

#include <string>
#include <vector>

namespace hrp::io::asio {

struct DriverReport {
    std::string registry_name;
    std::string clsid;
    std::string dll_path;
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
