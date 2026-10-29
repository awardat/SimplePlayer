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
    // ★ 结构化通道信息（2026-10-29，用户要求枚举 IO 端口）★
    //   为什么要结构化的：`output_channel_types` 是给人看的字符串，做不了分组/统计；
    //   而这个设备（MOTU）在 ASIO 里是**一个 14 进 14 出**的设备，在 WASAPI 里却被拆成
    //   多个"通道对"端点 ⇒ 必须能按名字把通道聚成端口对，才对得上用户在 WASAPI 看到的东西。
    struct Channel {
        long index = 0;          // 0 基通道号（ASIO 原生编号）
        bool is_input = false;
        long sample_type = 0;    // ASIOST*（32/33/40 为 DSD）
        std::string name;        // 驱动给的通道名（立体声对的两个通道通常同名）
    };
    std::vector<Channel> channels;   // 输入在前、输出在后（各自按 index 升序）
    bool native_dsd_format = false;
    long dsd_format_result = 0;
    // 探测这一步自己花了多少毫秒（0 = 没探测）。用户实测"部分驱动返回时间比较长"，
    // 有这个数就能指出是**哪个**驱动慢，而不是笼统地说"sp-list 慢"。
    long probe_ms = 0;
    std::string error;   // 探测/注册表读取失败的原因（空 = 没问题）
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

