#include "hrp/thread_pool.hpp"
// 短时让出执行资源：x86 用 pause 指令（比 yield 便宜得多，也不惊动调度器）
#if defined(_MSC_VER) && (defined(_M_X64) || defined(_M_IX86))
#include <intrin.h>
#define HRP_CPU_RELAX() _mm_pause()
#elif defined(__GNUC__) && (defined(__x86_64__) || defined(__i386__))
#define HRP_CPU_RELAX() __builtin_ia32_pause()
#else
#define HRP_CPU_RELAX() std::this_thread::yield()
#endif
#include <algorithm>
#include <cstdio>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

namespace hrp {

const char* to_string(CoreSet set) {
    switch (set) {
        case CoreSet::PerformanceOnly:
            return "仅 P 核";
        case CoreSet::PerformanceAndEfficiency:
            return "P 核 + E 核";
    }
    return "未知";
}

PoolPlan plan_pool(const CpuTopology& topology, CoreSet core_set, unsigned max_threads) {
    PoolPlan plan;
    const unsigned available = std::max(1u, topology.logical_processor_count);
    const unsigned cap = (max_threads == 0) ? available : std::min(max_threads, available);

    auto mask_for = [&]() -> std::uint64_t {
        if (!topology.hybrid) {
            return 0;  // 非混合架构：不区分角色
        }
        if (core_set == CoreSet::PerformanceOnly) {
            return topology.performance_mask;
        }
        return topology.performance_mask | topology.efficiency_mask |
               topology.low_power_efficiency_mask;
    };

    const std::uint64_t mask = mask_for();
    const unsigned mask_threads = static_cast<unsigned>(popcount64(mask));

    if (mask != 0 && mask_threads > 0) {
        plan.threads = std::min(mask_threads, cap);
        plan.affinity_mask = mask;
        // 亲和性依赖"单 group + 掩码可信"；多 group（>64 逻辑处理器）时掩码不完整
        plan.affinity_available = topology.consistent && topology.logical_processor_count <= 64;
        char buf[192];
        std::snprintf(buf, sizeof(buf), "混合架构(%s)：按角色掩码得 %u 个逻辑处理器，取 %u",
                      to_string(core_set), mask_threads, plan.threads);
        plan.note = buf;
        if (!topology.consistent) {
            plan.note += "；拓扑自校验不一致 → 不设置亲和性";
        }
    } else {
        plan.threads = cap;
        plan.affinity_mask = 0;
        plan.affinity_available = false;
        plan.note = topology.hybrid
                        ? "混合架构但角色掩码为空（拓扑探测不全）→ 按逻辑处理器数并行，不设亲和性"
                        : "非混合架构 → 按逻辑处理器数并行，不设亲和性";
    }
    if (topology.logical_processor_count > 64) {
        plan.affinity_available = false;
        plan.note += "；逻辑处理器 >64（多处理器组）→ 掩码不完整，禁用亲和性";
    }
    plan.threads = std::max(1u, plan.threads);
    return plan;
}

namespace {

// 把掩码里第 index 个置位的位置找出来（index 会按 popcount 取模）
unsigned nth_set_bit(std::uint64_t mask, unsigned index) {
    const unsigned bits = popcount64(mask);
    if (bits == 0) {
        return 0;
    }
    index %= bits;
    unsigned seen = 0;
    for (unsigned bit = 0; bit < 64; ++bit) {
        if ((mask >> bit) & 1ull) {
            if (seen == index) {
                return bit;
            }
            ++seen;
        }
    }
    return 0;
}

}  // namespace

ThreadPool::ThreadPool(const CpuTopology& topology, const ThreadPoolConfig& config) {
    plan_ = plan_pool(topology, config.core_set, config.max_threads);
    if (!config.pin_workers) {
        plan_.affinity_available = false;
    }
    start_workers(plan_.threads > 0 ? plan_.threads - 1 : 0);
}

ThreadPool::ThreadPool(unsigned threads) {
    plan_.threads = std::max(1u, threads);
    plan_.note = "未使用拓扑信息：按给定线程数并行";
    start_workers(plan_.threads - 1);
}

void ThreadPool::start_workers(unsigned worker_threads) {
    workers_.reserve(worker_threads);
    for (unsigned i = 0; i < worker_threads; ++i) {
        workers_.emplace_back([this, i] { worker_loop(i); });
    }
}

ThreadPool::~ThreadPool() {
    shutdown_.store(true, std::memory_order_release);
        {
        std::lock_guard<std::mutex> lock(idle_mutex_);
        generation_.fetch_add(1, std::memory_order_release);  // 唤醒以便退出
    }
    idle_cv_.notify_all();
    for (std::thread& t : workers_) {
        if (t.joinable()) {
            t.join();
        }
    }
}

void ThreadPool::run_chunks() {
    for (;;) {
        const std::size_t index = job_next_.fetch_add(1, std::memory_order_relaxed);
        if (index >= job_chunks_) {
            return;
        }
        const std::size_t begin = index * job_chunk_size_;
        const std::size_t end = std::min(begin + job_chunk_size_, job_count_);
        if (begin < end) {
            job_fn_(job_ctx_, begin, end);
        }
    }
}

void ThreadPool::worker_loop(unsigned worker_index) {
#ifdef _WIN32
    if (plan_.affinity_available && plan_.affinity_mask != 0) {
        const unsigned bit = nth_set_bit(plan_.affinity_mask, worker_index);
        ::SetThreadAffinityMask(::GetCurrentThread(), static_cast<DWORD_PTR>(1ull << bit));
    }
#else
    (void)worker_index;
#endif

    std::uint64_t seen = 0;
    unsigned spins = 0;
    for (;;) {
        const std::uint64_t current = generation_.load(std::memory_order_acquire);
        if (current == seen) {
            if (shutdown_.load(std::memory_order_relaxed)) {
                return;
            }
            // **先短自旋、再挂起。绝不能无限自旋**：空闲 worker 满载会持续吃掉
            // 功耗预算，在低功耗机器（如 35W 的 T 系列）上直接污染结果 ——
            // 实测表现为「离散度随线程数上升」「加线程反而更慢」（标定记录 §3c）。
            // 自旋几轮是为了省掉紧随其后的下一次回调的唤醒开销；带谓词与超时的
            // 等待顺带消除了漏唤醒风险（即使 notify 早于 wait 也不会睡死）。
            if (++spins <= kSpinRounds) {
                HRP_CPU_RELAX();  // 比 yield 便宜，且不惊动调度器
            } else {
                                // **持锁复查后才睡**：发布者也持同一把锁推进 generation，
                // 因此「发布」与「入睡」不可能交错 —— 不会漏唤醒。
                //
                // 漏唤醒不会死锁（有谓词兜底），但会让该 worker 每次都要**等超时**，
                // 而调用者在等 pending_ 归零 → 每个作业白等一个超时。我们的作业是
                // **亚毫秒级**（2ch / 4096 抽头 / 4096 帧 ≈ 0.44 ms），一个 200 µs
                // 超时就是约 45% 开销 —— 实测把 8 线程打到**低于单线程**（76.8→11.6 G）。
                std::unique_lock<std::mutex> lock(idle_mutex_);
                if (generation_.load(std::memory_order_acquire) == seen &&
                    !shutdown_.load(std::memory_order_relaxed)) {
                    idle_cv_.wait(lock, [this, seen] {
                        return generation_.load(std::memory_order_acquire) != seen ||
                               shutdown_.load(std::memory_order_relaxed);
                    });
                }
                spins = 0;
            }
            continue;
        }
        spins = 0;
        seen = current;
        if (shutdown_.load(std::memory_order_relaxed)) {
            return;
        }
        run_chunks();
        pending_.fetch_sub(1, std::memory_order_acq_rel);
    }
}

void ThreadPool::run_job(std::size_t count, std::size_t min_grain, void* ctx, JobFn fn) {
    // 分块数：约 4×线程数（动态分派，块数多利于负载均衡，但每块不小于 min_grain）
    std::size_t chunks = std::min(count / min_grain, static_cast<std::size_t>(plan_.threads) * 4);
    if (chunks < 2) {
        fn(ctx, 0, count);
        return;
    }
    const std::size_t chunk_size = (count + chunks - 1) / chunks;
    chunks = (count + chunk_size - 1) / chunk_size;

    job_ctx_ = ctx;
    job_fn_ = fn;
    job_count_ = count;
    job_chunk_size_ = chunk_size;
    job_chunks_ = chunks;
    job_next_.store(0, std::memory_order_relaxed);
    pending_.store(static_cast<unsigned>(workers_.size()), std::memory_order_relaxed);

    // 发布作业：release 保证上面的字段对 worker 可见
        {
        std::lock_guard<std::mutex> lock(idle_mutex_);  // 与 worker 入睡互斥，杜绝漏唤醒
        generation_.fetch_add(1, std::memory_order_release);
    }
    idle_cv_.notify_all();  // 唤醒挂起的 worker

    // 调用者自己也干活
    run_chunks();

    // 自旋等待其余 worker（无互斥量、无条件变量）
    while (pending_.load(std::memory_order_acquire) != 0) {
        std::this_thread::yield();
    }
}

}  // namespace hrp
