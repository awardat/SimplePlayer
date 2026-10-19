// HRPlayer —— 实时安全的线程池（块并行）
//
// 设计要点（面向音频回调）：
//   · worker 线程在**构造时**创建；音频路径上不再创建/销毁线程
//   · 热路径上**无分配、无互斥量、无条件变量**：worker 自旋等待"代"计数器，
//     调用者自己也参与干活，然后自旋等待其余 worker 完成
//   · 并行项必须彼此独立（例如逐通道处理），因此**结果与线程数逐位无关**
//
// 与 §11 的关系：
//   · 并行度与亲和性由 `CpuTopology` 的 P/E 核分类推导（`plan_pool`）
//   · 实时播放默认**只用 P 核**：E 核频率低、L2 共享，混用会拖破截止时间
//   · 离线/批处理（库分析、滤波器设计）可用全核
//
// 与 §13.5 的关系：并行轴是**时间块内的通道**（各自独立状态），
//   系数仍然跨通道复用（不是"每通道一线程各读一遍系数"的原始形态——
//   这里每线程处理的通道数 >1 时复用依然发生，且我们的分块内核已是计算受限）。
#pragma once

#include "hrp/cpu_capabilities.hpp"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <thread>
#include <type_traits>
#include <vector>

namespace hrp {

enum class CoreSet {
    PerformanceOnly,           // 实时播放默认
    PerformanceAndEfficiency,  // 离线批处理
};

const char* to_string(CoreSet set);

struct ThreadPoolConfig {
    // 总并行度上限（含调用者线程）；0 = 自动
    unsigned max_threads = 0;
    // 默认使用**全部核心**。实测（225H，见 docs/HRPlayer-实机标定记录-225H-20261013.md（已搬入））：
    // 限制到 P 核既不改善最坏块时间（反而更差：中位 3.19ms vs 2.75ms，且出现 8.8ms 尖峰），
    // 又把吞吐砍到 71 G（全核 8 线程 131 G）。原因是"把线程钉在 4 个核上"同时
    // 剥夺了调度器躲避争用的自由 —— 亲和性只有在你能独占那些核时才有益。
    // 因此 P 核限制降级为**诊断/排障选项**，不再是实时默认。
    CoreSet core_set = CoreSet::PerformanceAndEfficiency;
    // 是否把 worker 绑到具体逻辑处理器（topology 不可信时自动关闭）
    bool pin_workers = true;
};

struct PoolPlan {
    unsigned threads = 1;         // 含调用者线程的总并行度
    std::uint64_t affinity_mask = 0;
    bool affinity_available = false;
    std::string note;
};

// 从拓扑推导并行度与亲和掩码（不创建线程）
PoolPlan plan_pool(const CpuTopology& topology, CoreSet core_set, unsigned max_threads);

class ThreadPool {
public:
    // 用拓扑推导配置
    ThreadPool(const CpuTopology& topology, const ThreadPoolConfig& config);
    // 不依赖拓扑（回退到 std::thread::hardware_concurrency）
    explicit ThreadPool(unsigned threads);
    ~ThreadPool();

    ThreadPool(const ThreadPool&) = delete;
    ThreadPool& operator=(const ThreadPool&) = delete;

    // 含调用者线程的总并行度
    [[nodiscard]] unsigned size() const noexcept { return plan_.threads; }
    [[nodiscard]] unsigned worker_count() const noexcept {
        return static_cast<unsigned>(workers_.size());
    }
    [[nodiscard]] const PoolPlan& plan() const noexcept { return plan_; }

    // 实时安全（构造完成后）：把 [0,count) 切成约 4×线程数 的块动态分派。
    //   fn(begin, end) 必须**独立、可任意顺序执行**（否则结果会随线程数变化）。
    //   count < 2*min_grain 时直接串行执行。
    template <class F>
    void parallel_for(std::size_t count, std::size_t min_grain, F&& fn) {
        if (count == 0) {
            return;
        }
        if (min_grain == 0) {
            min_grain = 1;
        }
        if (plan_.threads <= 1 || count < min_grain * 2) {
            fn(std::size_t{0}, count);
            return;
        }
        run_job(count, min_grain, static_cast<void*>(std::addressof(fn)),
                [](void* ctx, std::size_t begin, std::size_t end) {
                    (*static_cast<std::remove_reference_t<F>*>(ctx))(begin, end);
                });
    }

private:
    using JobFn = void (*)(void*, std::size_t, std::size_t);

    // 空闲时自旋的轮数；超过即挂起。**绝不能无限自旋**（会持续吃功耗预算），
    // 但也不能太短：太短会让"背靠背的连续作业"每次都要付一次唤醒开销，
    // 实测 8 线程 + 细分段时损失 10–16%。取一个能覆盖连续调用间隔、
    // 又远小于真实音频回调周期（48 kHz/512 帧 ≈ 10.7 ms）的值：
    // 于是**标定/连续调用落到自旋窗口内**（性能与纯自旋一致），
    // 而**真实播放中每个回调之后自动挂起**（空闲时不再烧 CPU）。
    static constexpr unsigned kSpinRounds = 20000;

    void start_workers(unsigned worker_threads);
    void run_job(std::size_t count, std::size_t min_grain, void* ctx, JobFn fn);
    void run_chunks();
    void worker_loop(unsigned worker_index);

    PoolPlan plan_;
    std::vector<std::thread> workers_;

    // 作业描述：由调用者在发布前写入，通过 generation_ 的 release/acquire 传递
    void* job_ctx_ = nullptr;
    JobFn job_fn_ = nullptr;
    std::size_t job_count_ = 0;
    std::size_t job_chunk_size_ = 0;
    std::size_t job_chunks_ = 0;
    std::atomic<std::size_t> job_next_{0};
    std::atomic<unsigned> pending_{0};

    std::atomic<std::uint64_t> generation_{0};
    std::atomic<bool> shutdown_{false};

    // 空闲等待：短自旋后阻塞在此（只在**没有活可干**时进入）
    std::mutex idle_mutex_;
    std::condition_variable idle_cv_;
};

}  // namespace hrp
