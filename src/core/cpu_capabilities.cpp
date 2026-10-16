#include "hrp/cpu_capabilities.hpp"

#include <algorithm>
#include <cstring>
#include <sstream>

#if defined(_MSC_VER)
#  include <intrin.h>
#else
#  include <cpuid.h>
#endif

#ifdef _WIN32
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  ifndef NOMINMAX
#    define NOMINMAX
#  endif
#  include <windows.h>
#endif

namespace hrp {

const char* to_string(IsaTier tier) {
    switch (tier) {
        case IsaTier::T0_Sse2:   return "T0 (SSE2 保底)";
        case IsaTier::T1_Sse42:  return "T1 (SSE4.2)";
        case IsaTier::T2_Avx2Fma: return "T2 (AVX2 + FMA)";
        case IsaTier::T3_Avx512: return "T3 (AVX-512 F+CD+DQ+VL)";
    }
    return "未知";
}

const char* to_string(CoreRole role) {
    switch (role) {
        case CoreRole::Uniform:             return "Uniform";
        case CoreRole::Performance:         return "P-core";
        case CoreRole::Efficiency:          return "E-core";
        case CoreRole::LowPowerEfficiency:  return "LP E-core";
    }
    return "未知";
}

unsigned popcount64(std::uint64_t value) {
#if defined(_MSC_VER)
    return static_cast<unsigned>(__popcnt64(value));
#else
    return static_cast<unsigned>(__builtin_popcountll(value));
#endif
}

// ---------------------------------------------------------------------
namespace {

struct CpuidResult {
    unsigned eax = 0;
    unsigned ebx = 0;
    unsigned ecx = 0;
    unsigned edx = 0;
};

CpuidResult cpu_id(unsigned leaf, unsigned subleaf) {
    CpuidResult r;
#if defined(_MSC_VER)
    int regs[4] = {0, 0, 0, 0};
    __cpuidex(regs, static_cast<int>(leaf), static_cast<int>(subleaf));
    r.eax = static_cast<unsigned>(regs[0]);
    r.ebx = static_cast<unsigned>(regs[1]);
    r.ecx = static_cast<unsigned>(regs[2]);
    r.edx = static_cast<unsigned>(regs[3]);
#else
    unsigned a = 0;
    unsigned b = 0;
    unsigned c = 0;
    unsigned d = 0;
    __get_cpuid_count(leaf, subleaf, &a, &b, &c, &d);
    r.eax = a;
    r.ebx = b;
    r.ecx = c;
    r.edx = d;
#endif
    return r;
}

// 仅在确认 OSXSAVE 后调用；否则 xgetbv 会触发非法指令
std::uint64_t xgetbv0() {
#if defined(_MSC_VER)
    return static_cast<std::uint64_t>(_xgetbv(0));
#else
    unsigned lo = 0;
    unsigned hi = 0;
    __asm__ __volatile__("xgetbv" : "=a"(lo), "=d"(hi) : "c"(0));
    return (static_cast<std::uint64_t>(hi) << 32) | static_cast<std::uint64_t>(lo);
#endif
}

std::string trim(std::string s) {
    const auto first = s.find_first_not_of(" \t\r\n");
    if (first == std::string::npos) {
        return {};
    }
    const auto last = s.find_last_not_of(" \t\r\n");
    return s.substr(first, last - first + 1);
}

std::string cpu_vendor() {
    const CpuidResult r = cpu_id(0, 0);
    char v[13] = {};
    std::memcpy(v + 0, &r.ebx, 4);
    std::memcpy(v + 4, &r.edx, 4);
    std::memcpy(v + 8, &r.ecx, 4);
    return std::string(v);
}

std::string cpu_brand() {
    const CpuidResult ext = cpu_id(0x80000000u, 0);
    if (ext.eax < 0x80000004u) {
        return {};
    }
    char buf[49] = {};
    for (unsigned i = 0; i < 3; ++i) {
        const CpuidResult r = cpu_id(0x80000002u + i, 0);
        std::memcpy(buf + i * 16 + 0, &r.eax, 4);
        std::memcpy(buf + i * 16 + 4, &r.ebx, 4);
        std::memcpy(buf + i * 16 + 8, &r.ecx, 4);
        std::memcpy(buf + i * 16 + 12, &r.edx, 4);
    }
    return trim(std::string(buf));
}

IsaFeatures detect_isa() {
    IsaFeatures f;

    const CpuidResult l1 = cpu_id(1, 0);
    f.sse2 = (l1.edx & (1u << 26)) != 0;
    f.sse42 = (l1.ecx & (1u << 20)) != 0;
    f.fma = (l1.ecx & (1u << 12)) != 0;
    f.avx = (l1.ecx & (1u << 28)) != 0;

    const bool osxsave = (l1.ecx & (1u << 27)) != 0;
    if (osxsave) {
        const std::uint64_t xcr0 = xgetbv0();
        f.os_avx_state = (xcr0 & 0x6u) == 0x6u;        // XMM + YMM
        f.os_avx512_state = (xcr0 & 0xE6u) == 0xE6u;   // + opmask/ZMM_Hi256/Hi16_ZMM
    }

    if (f.os_avx_state) {
        const CpuidResult l7 = cpu_id(7, 0);
        f.avx2 = (l7.ebx & (1u << 5)) != 0;
        f.avx512f = (l7.ebx & (1u << 16)) != 0;
        f.avx512dq = (l7.ebx & (1u << 17)) != 0;
        f.avx512cd = (l7.ebx & (1u << 28)) != 0;
        f.avx512bw = (l7.ebx & (1u << 30)) != 0;
        f.avx512vl = (l7.ebx & (1u << 31)) != 0;
        f.avxvnni = (l7.eax & (1u << 4)) != 0;
    }
    return f;
}

#ifdef _WIN32

bool query_relationship(LOGICAL_PROCESSOR_RELATIONSHIP relationship,
                        std::vector<unsigned char>& buffer) {
    DWORD length = 0;
    ::SetLastError(ERROR_SUCCESS);
    ::GetLogicalProcessorInformationEx(relationship, nullptr, &length);
    if (length == 0) {
        return false;
    }
    buffer.resize(length);
    auto* ptr = reinterpret_cast<PSYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX>(buffer.data());
    if (!::GetLogicalProcessorInformationEx(relationship, ptr, &length)) {
        buffer.clear();
        return false;
    }
    buffer.resize(length);
    return true;
}

void collect_topology(CpuTopology& topo, bool& unavailable) {
    const DWORD total = ::GetActiveProcessorCount(ALL_PROCESSOR_GROUPS);
    topo.logical_processor_count = static_cast<unsigned>(total);

    // 处理器组：逐组计数，用来区分"多组"与"热添加导致的陈旧拓扑"
    topo.processor_group_count = ::GetActiveProcessorGroupCount();
    {
        std::string gc;
        char buf[64];
        for (WORD g = 0; g < topo.processor_group_count && g < 64; ++g) {
            const DWORD n = ::GetActiveProcessorCount(g);
            std::snprintf(buf, sizeof(buf), "%s组%u=%lu", gc.empty() ? "" : " ", g,
                          static_cast<unsigned long>(n));
            gc += buf;
        }
        topo.group_counts = gc;
    }

    std::vector<unsigned char> buffer;

    if (!query_relationship(RelationProcessorCore, buffer)) {
        unavailable = true;
        return;
    }

    std::size_t offset = 0;
    // 记录长度是**可变**的（每条按 info->Size 步进），因此"还能读下一条"的判据
    // 只能用固定头部（Relationship + Size = 8 字节），**绝不能用
    // sizeof(SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX)** —— 后者是 union 的最大成员尺寸
    // （实测 80 字节），大于一条 RelationProcessorCore 记录（48 字节），
    // 结果是**每次调用都会吞掉最后一条记录**：
    //   实机 14 个处理器 → 只解析出 13 条；VM 4 个处理器 → 只解析出 3 条，
    //   表现为"拓扑记录数 ≠ 系统报告数"的**假不一致**（曾被误判为 LPE 核或 CPU 热添加）。
    constexpr std::size_t kRecordHeaderSize = sizeof(DWORD) * 2;
    while (offset + kRecordHeaderSize <= buffer.size()) {
        const auto* info = reinterpret_cast<const SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX*>(
            buffer.data() + offset);
        if (info->Relationship == RelationProcessorCore) {
            const PROCESSOR_RELATIONSHIP& p = info->Processor;
            // 变长数组：GroupMask 实际有 GroupCount 项
            const auto* masks = reinterpret_cast<const GROUP_AFFINITY*>(&p.GroupMask[0]);
            for (WORD g = 0; g < p.GroupCount; ++g) {
                CoreRecord rec;
                rec.efficiency_class = p.EfficiencyClass;
                rec.group = masks[g].Group;
                rec.logical_mask = static_cast<std::uint64_t>(masks[g].Mask);
                topo.cores.push_back(rec);
            }
        }
        if (info->Size == 0) {
            break;
        }
        offset += info->Size;
    }

    if (query_relationship(RelationCache, buffer)) {
        std::size_t cache_offset = 0;
        while (cache_offset + kRecordHeaderSize <= buffer.size()) {
            const auto* info = reinterpret_cast<const SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX*>(
                buffer.data() + cache_offset);
            if (info->Relationship == RelationCache) {
                const CACHE_RELATIONSHIP& c = info->Cache;
                CacheRecord rec;
                rec.level = c.Level;
                rec.type = static_cast<unsigned>(c.Type);
                rec.line_size = c.LineSize;
                rec.size_bytes = c.CacheSize;
                topo.caches.push_back(rec);
            }
            if (info->Size == 0) {
                break;
            }
            cache_offset += info->Size;
        }
    }
}

#endif  // _WIN32

void classify_topology(CpuTopology& topo, bool topology_unavailable) {
    topo.physical_core_count = static_cast<unsigned>(topo.cores.size());

    // 原始记录摘要：每条记录的 组 / 掩码 / 效率类，用于诊断"记录数 != 系统计数"
    {
        char buf[128];
        std::snprintf(buf, sizeof(buf), "RelationProcessorCore 记录数=%zu:", topo.cores.size());
        std::string raw = buf;
        for (std::size_t i = 0; i < topo.cores.size(); ++i) {
            const CoreRecord& c = topo.cores[i];
            std::snprintf(buf, sizeof(buf), " [%zu]组=%u 掩码=0x%llX 效率类=%u", i, c.group,
                          static_cast<unsigned long long>(c.logical_mask), c.efficiency_class);
            raw += buf;
        }
        topo.raw_records = raw;
    }

    std::vector<unsigned> classes;
    for (const CoreRecord& c : topo.cores) {
        if (std::find(classes.begin(), classes.end(), c.efficiency_class) == classes.end()) {
            classes.push_back(c.efficiency_class);
        }
    }
    std::sort(classes.begin(), classes.end());
    topo.efficiency_classes = classes;
    topo.hybrid = classes.size() >= 2;

    for (unsigned cls : classes) {
        CoreClassGroup group;
        group.efficiency_class = cls;
        group.role = CoreRole::Uniform;
        for (const CoreRecord& c : topo.cores) {
            if (c.efficiency_class == cls) {
                group.mask |= c.logical_mask;
                group.core_count += 1;
            }
        }
        topo.groups.push_back(group);
    }

    if (!topo.hybrid) {
        // 同质：全部逻辑处理器都当作"性能核"
        for (const CoreClassGroup& g : topo.groups) {
            topo.performance_mask |= g.mask;
        }
    } else if (topo.groups.size() == 2) {
        auto& lo = topo.groups[0];
        auto& hi = topo.groups[1];
        if (topo.efficiency_class_higher_is_faster) {
            lo.role = CoreRole::Efficiency;
            hi.role = CoreRole::Performance;
            topo.efficiency_mask = lo.mask;
            topo.performance_mask = hi.mask;
        } else {
            lo.role = CoreRole::Performance;
            hi.role = CoreRole::Efficiency;
            topo.performance_mask = lo.mask;
            topo.efficiency_mask = hi.mask;
        }
    } else {
        auto& lp = topo.groups.front();
        auto& mid = topo.groups[topo.groups.size() / 2];
        auto& high = topo.groups.back();
        lp.role = CoreRole::LowPowerEfficiency;
        mid.role = CoreRole::Efficiency;
        high.role = CoreRole::Performance;
        topo.low_power_efficiency_mask = lp.mask;
        topo.efficiency_mask = mid.mask;
        topo.performance_mask = high.mask;
    }

    for (const CacheRecord& c : topo.caches) {
        if (c.level == 3) {
            topo.l3_bytes = std::max(topo.l3_bytes, c.size_bytes);
        }
    }

    if (topology_unavailable) {
        topo.consistent = false;
        topo.consistency_note = "拓扑 API 不可用";
        return;
    }

    unsigned counted = 0;
    for (const CoreRecord& c : topo.cores) {
        counted += popcount64(c.logical_mask);
    }
    topo.consistent = (counted == topo.logical_processor_count);

    if (!topo.consistent) {
        std::ostringstream os;
        os << "拓扑记录的逻辑处理器数(" << counted << ")与系统报告("
           << topo.logical_processor_count << ")不一致";
        if (topo.groups.size() >= 2 &&
            topo.groups.back().core_count > topo.groups.front().core_count) {
            os << "；且高效率类的核数多于低效率类，EfficiencyClass 方向假设需真机实测确认";
        }
        topo.consistency_note = os.str();
    }
}

}  // namespace

IsaTier derive_tier(const IsaFeatures& isa) {
    // T3 不要求 CPUID 的 FMA3 位：AVX-512F 自带 FMA 语义（EVEX 编码的 vfmadd*），
    // 且现实中具备 AVX-512F 的 CPU 必然也有 FMA3。
    if (isa.usable_avx512()) {
        return IsaTier::T3_Avx512;
    }
    // T2 则**必须**有 FMA：我们的 AVX2 内核依赖 vfmadd* 才能达到预期吞吐，
    // 缺 FMA 时应在 T1 上跑另一条实现，而不是用 AVX2 硬扛。
    if (isa.usable_avx2()) {
        return IsaTier::T2_Avx2Fma;
    }
    if (isa.sse42) {
        return IsaTier::T1_Sse42;
    }
    return IsaTier::T0_Sse2;
}

CpuCapabilities detect_cpu_capabilities() {
    CpuCapabilities caps;
    caps.vendor = cpu_vendor();
    caps.brand = cpu_brand();

    const CpuidResult l1 = cpu_id(1, 0);
    caps.hypervisor_present = (l1.ecx & (1u << 31)) != 0;

    caps.isa = detect_isa();
    caps.tier = derive_tier(caps.isa);

#ifdef _WIN32
    collect_topology(caps.topology, caps.topology_unavailable);
#else
    caps.topology_unavailable = true;
#endif
    classify_topology(caps.topology, caps.topology_unavailable);

    return caps;
}

std::string CpuCapabilities::summary() const {
    const auto yesno = [](bool v) { return v ? "支持" : "不支持"; };

    std::ostringstream os;
    os << "CPU             : " << (brand.empty() ? "(未知)" : brand) << "\n";
    os << "厂商            : " << (vendor.empty() ? "(未知)" : vendor) << "\n";
    os << "虚拟化          : " << (hypervisor_present ? "是（CPUID hypervisor 位置位）" : "否") << "\n";
    os << "ISA 档位        : " << to_string(tier) << "\n";
    os << "  SSE2 / SSE4.2 : " << yesno(isa.sse2) << " / " << yesno(isa.sse42) << "\n";
    os << "  AVX / AVX2/FMA: " << yesno(isa.avx) << " / " << yesno(isa.avx2) << " + " << yesno(isa.fma) << "\n";
    os << "  AVX-512 F/CD/BW/DQ/VL : " << yesno(isa.avx512f) << " / " << yesno(isa.avx512cd)
       << " / " << yesno(isa.avx512bw) << " / " << yesno(isa.avx512dq)
       << " / " << yesno(isa.avx512vl) << "\n";
    os << "  AVX-VNNI      : " << yesno(isa.avxvnni) << "\n";
    os << "  OS 状态(XCR0) : AVX=" << (isa.os_avx_state ? "开" : "关")
       << "  AVX-512=" << (isa.os_avx512_state ? "开" : "关") << "\n";

    if (topology_unavailable) {
        os << "拓扑            : 不可用\n";
    } else {
        os << "拓扑            : " << topology.logical_processor_count << " 逻辑处理器，"
           << topology.physical_core_count << " 物理核记录，混合="
           << (topology.hybrid ? "是" : "否") << "，一致="
           << (topology.consistent ? "是" : "否") << "\n";
        for (const CoreClassGroup& g : topology.groups) {
            os << "  效率类 " << g.efficiency_class << " : " << g.core_count
               << " 核  " << to_string(g.role) << "  掩码=0x" << std::hex << g.mask
               << std::dec << "\n";
        }
        if (!topology.consistent && !topology.consistency_note.empty()) {
            os << "  注意            : " << topology.consistency_note << "\n";
        }
        if (!topology.raw_records.empty()) {
            os << "  原始拓扑        : " << topology.raw_records << "\n";
        }
        if (!topology.group_counts.empty()) {
            os << "  处理器组        : " << topology.processor_group_count << " 个（"
               << topology.group_counts << "）\n";
        }
        os << "缓存            : L3 最大 " << topology.l3_bytes << " 字节\n";
    }
    return os.str();
}

}  // namespace hrp
