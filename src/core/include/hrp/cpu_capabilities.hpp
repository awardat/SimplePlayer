// HRPlayer —— CPU 能力探测（§11 CPU 优化与多档降级）
//
// 两件事，互相正交：
//   · ISA 档位（指令维度）：CPUID 特性位 + XGETBV/XCR0 的 OS 状态 → T0/T1/T2/T3
//   · 核分类（调度维度）：GetLogicalProcessorInformationEx 的 EfficiencyClass → P/E/LP-E
//
// 重要：**绝不按 CPU 型号推断 AVX-512**（消费级 Alder Lake 起熔断、部分服务器降频、
//       AMD Zen4 为双泵 256-bit），一律以运行时探测为准。
#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace hrp {

// ---------------------------------------------------------------------
// ISA 档位
// ---------------------------------------------------------------------
enum class IsaTier { T0_Sse2, T1_Sse42, T2_Avx2Fma, T3_Avx512 };

const char* to_string(IsaTier tier);

struct IsaFeatures {
    bool sse2 = false;
    bool sse42 = false;
    bool avx = false;
    bool avx2 = false;
    bool fma = false;
    bool avx512f = false;
    bool avx512cd = false;
    bool avx512bw = false;
    bool avx512dq = false;
    bool avx512vl = false;
    bool avxvnni = false;

    // OS 是否启用了对应寄存器状态保存（缺这个就用 = 非法指令）
    bool os_avx_state = false;     // XCR0[2:1] == 11
    bool os_avx512_state = false;  // XCR0[7:5] == 111

    // AVX-512 可用 = 硬件有 + OS 已启用
    [[nodiscard]] bool usable_avx512() const {
        return os_avx512_state && avx512f && avx512bw && avx512dq && avx512vl;
    }
    [[nodiscard]] bool usable_avx2() const { return os_avx_state && avx2 && fma; }
};

IsaTier derive_tier(const IsaFeatures& isa);

// ---------------------------------------------------------------------
// 拓扑
// ---------------------------------------------------------------------
struct CoreRecord {
    unsigned efficiency_class = 0;
    unsigned group = 0;
    std::uint64_t logical_mask = 0;  // 该 group 内的逻辑处理器掩码
};

struct CacheRecord {
    unsigned level = 0;
    unsigned type = 0;
    std::uint32_t line_size = 0;
    std::uint32_t size_bytes = 0;
};

enum class CoreRole { Uniform, Performance, Efficiency, LowPowerEfficiency };

const char* to_string(CoreRole role);

struct CoreClassGroup {
    unsigned efficiency_class = 0;
    CoreRole role = CoreRole::Uniform;
    std::uint64_t mask = 0;
    unsigned core_count = 0;
};

struct CpuTopology {
    std::vector<CoreRecord> cores;
    std::vector<CacheRecord> caches;
    std::vector<unsigned> efficiency_classes;  // 升序去重
    std::vector<CoreClassGroup> groups;        // 与 efficiency_classes 一一对应

    unsigned logical_processor_count = 0;  // 系统报告的逻辑处理器数
    unsigned physical_core_count = 0;      // 拓扑记录的物理核数

    // 角色掩码（混合架构时才有意义）
    std::uint64_t performance_mask = 0;
    std::uint64_t efficiency_mask = 0;
    std::uint64_t low_power_efficiency_mask = 0;

    std::uint32_t l3_bytes = 0;  // 取 L3 记录的最大值（共享 L3 不应相加）

    bool hybrid = false;
    bool consistent = false;  // 与系统计数交叉校验
    std::string consistency_note;

    // 原始拓扑记录摘要（诊断用）：当"记录覆盖的处理器数 != 系统计数"时，
    // 只有看原始记录才能判断是虚拟化/CPU 热添加导致的陈旧数据，还是解析问题。
    std::string raw_records;

    // 处理器组信息（>64 逻辑处理器会拆组；热添加也可能新增组）
    unsigned processor_group_count = 0;
    std::string group_counts;  // 形如 "组0=3 组1=1"

    // EfficiencyClass 数值方向：Windows 文档为"越高越快"。
    // 该假设在真机上需实测确认，故显式暴露以便上层覆盖。
    bool efficiency_class_higher_is_faster = true;
};

// ---------------------------------------------------------------------
// 综合结论
// ---------------------------------------------------------------------
struct CpuCapabilities {
    std::string vendor;
    std::string brand;
    IsaFeatures isa;
    IsaTier tier = IsaTier::T0_Sse2;
    CpuTopology topology;
    bool hypervisor_present = false;  // CPUID leaf1 ECX[31]
    bool topology_unavailable = false;

    [[nodiscard]] std::string summary() const;
};

CpuCapabilities detect_cpu_capabilities();

unsigned popcount64(std::uint64_t value);

}  // namespace hrp
