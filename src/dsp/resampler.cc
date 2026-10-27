#include <hrp/fir_kernel.hpp>
#include <hrp/resampler.hpp>
#include <string>
#include <cstdio>
#include <cstdint>
#include <numeric>

#include <algorithm>
#include <cmath>
#include <cstring>

#include <hrp/filter_design.hpp>
#include <hrp/thread_pool.hpp>

namespace hrp::dsp {

namespace {
// 把 in/out 化成最简有理比 M/L（要求两者都近似整数）。失败返回 false。
// 为什么要它：多相插值的相位只取 `{m/L}` 这 L 个值 ⇒ `phases = L` 即**精确多相**。
bool rational_ratio(double in_rate, double out_rate, std::uint64_t* m, std::uint64_t* l) {
    if (!(in_rate > 0.0) || !(out_rate > 0.0)) { return false; }
    const double ri = std::round(in_rate);
    const double ro = std::round(out_rate);
    if (std::abs(ri - in_rate) > 1e-6 * in_rate || std::abs(ro - out_rate) > 1e-6 * out_rate) {
        return false;
    }
    const auto a = static_cast<std::uint64_t>(ri);
    const auto b = static_cast<std::uint64_t>(ro);
    if (a == 0 || b == 0) { return false; }
    const std::uint64_t g = std::gcd(a, b);
    // r = in/out = a/b = M/L（约分后）：L = b/g、M = a/g
    *m = a / g;
    *l = b / g;
    return true;
}
}  // namespace

bool ResamplerConfig::validate(std::string* error) const {
    auto fail = [error](const char* msg) {
        if (error != nullptr) {
            *error = msg;
        }
        return false;
    };
    if (!(in_rate > 0.0) || !(out_rate > 0.0)) {
        return fail("采样率必须为正");
    }
    if (phases != 0 && phases < 2) {
        return fail("phases 必须为 0（自动）或 >= 2");
    }
    if (phases_cap < 2) {
        return fail("phases_cap 必须 >= 2");
    }
    if (taps_per_phase < 4 || taps_per_phase % 2 != 0) {
        return fail("taps_per_phase 必须是 >=4 的偶数");
    }
    if (!(attenuation_db > 0.0)) {
        return fail("attenuation_db 必须为正");
    }
    if (!(passband_scale > 0.0) || passband_scale > 1.0) {
        return fail("passband_scale 必须落在 (0,1] 内");
    }
    if (min_passband_ratio < 0.0 || min_passband_ratio > 1.0) {
        return fail("min_passband_ratio 必须落在 [0,1] 内（0 = 关闭通带门槛）");
    }
    return true;
}

Resampler::Resampler(ResamplerConfig config) : config_(config) {
    if (!config_.validate()) {
        // 非法配置：留成"空"对象，prepare 会明确失败，而不是带着坏系数跑
        return;
    }
    // ---- S2：解析相位数（0 = 自动，按最简有理比取 L）----
    {
        std::uint64_t rm = 0, rl = 0;
        if (rational_ratio(config_.in_rate, config_.out_rate, &rm, &rl)) {
            ratio_m_ = static_cast<std::size_t>(rm);
            ratio_l_ = static_cast<std::size_t>(rl);
        }
        if (config_.phases == 0) {
            // 自动：L 能装下就用 L（精确多相）；装不下退回 cap + 插值
            phases_ = (ratio_l_ != 0 && ratio_l_ <= config_.phases_cap)
                          ? static_cast<unsigned>(ratio_l_)
                          : config_.phases_cap;
        } else {
            phases_ = config_.phases;
        }
        // 精确多相 ⟺ 相位栅格能覆盖全部输出位置 ⟺ L | phases
        exact_phases_ = (ratio_l_ != 0) && (phases_ % ratio_l_ == 0);
    }
    taps_ = config_.taps_per_phase;
    half_ = taps_ / 2;
    // 起算点必须是**整数** `taps_/2`：只有整数起算点才能让 φ 落在 {m/L} 栅格上 ⇒ 精确多相。
    // （试过用 (taps − 1/P)/2 去精确补偿原型中心：冲激峰值确实精确落在理想位置，
    //  但起算点变成非整数 ⇒ φ 不再落在栅格上 ⇒ **精确多相被破坏**、退化到插值路径。
    //  两者的冲突与取舍见头文件的 latency 说明；残余的分数延迟改为**如实自报**。）

    // 原型低通的截止要按**较窄的那一侧**取：
    //   · 升采样：输入奈奎斯特（0.5，输入域）
    //   · 降采样：输出奈奎斯特（0.5·out/in，输入域）—— 否则会混叠
    const double r = config_.in_rate / config_.out_rate;
    const double cutoff_in = 0.5 * std::min(1.0, 1.0 / r);
    // 折算到"上采样 phases_ 倍"的域：除以 phases_
    const double cutoff_proto =
        cutoff_in / static_cast<double>(phases_) * config_.passband_scale;
    prototype_ = design_lowpass(phases_ * taps_, cutoff_proto, config_.attenuation_db);
    // **插值滤波器的直流增益必须是 phases_（即 L）**：
    // 零插值只在每 L 个位置留一个样本，信号平均能量降为 1/L；滤波器必须补回 L 倍，
    // 否则常量输入会输出 1/L。design_lowpass 归一到 Σh=1，故这里乘 L，
    // 使"每一相的系数之和 = 1"。
    for (double& h : prototype_) {
        h *= static_cast<double>(phases_);
    }

    // 相位系数反转一次：热路径退化为正向连续点积（推导见头文件）
    rev_.assign(prototype_.size(), 0.0);
    for (std::size_t p = 0; p < phases_; ++p) {
        for (std::size_t t = 0; t < taps_; ++t) {
            rev_[p * taps_ + t] = prototype_[(taps_ - 1 - t) * phases_ + p];
        }
    }

    // ---- S1：算出设计指标（自报与自洽判定都用它）----
    // ★ 为什么在"标准原型 L=8"上度量，而不是直接量 prototype_ ★（2026-10-19 实测）
    //   ① **成本**：prototype_ 长 `phases × taps`（默认 1024×160 = 163,840 个系数），
    //      而 evaluate_design 是约 2000 点**直接 DFT** ⇒ O(2000·N)。
    //      实测：L=8（1280 抽头）评估 **30 ms**；L=1024（163,840 抽头）**4500 ms** ⇒ 构造函数里不可接受。
    //   ② **口径无关性**：Kaiser 过渡带 Δ = (A−8)/(2.285·2π·N) 里 N 同时含 L ⇒ 折算到**输入域**后
    //      **L 精确抵消**。实测对照（本机 2026-10-19）：L=8 与 L=1024 的输入域
    //      通带边缘都是 **20,093 Hz**、过渡带都是 **1516 Hz**（完全一致）。
    //      相位只决定时间精度，不改善频率指标（设计记录 §7.2）。
    //   ③ **为什么取 L=8**：过渡带要落在带内才量得到（输入域截止 0.49 的等效滤波器，其过渡带
    //      延伸到 0.5 之外 ⇒ 量不到 —— 这是我先踩的一个坑）；而 L=8 与文献的
    //      `sp-design --ratio 8/1 --taps-per-phase N` 是同一口径。
    //   ④ **保守性**：更大的 L 会让原型阻带**更深**（实测 L=8 −160.86 dB、L=1024 −172.53 dB），
    //      所以自报的阻带值是**保守**的（不会把一个实际更好的配置说成达标）。
    //      这一条由 tests/test_resampler.cpp 的 `metrics_are_independent_of_phase_count` 钉住。
    {
        constexpr unsigned kMetricPhases = 8;
        const double cutoff_canonical =
            0.5 * config_.passband_scale / static_cast<double>(kMetricPhases);
        const std::vector<double> h_canonical =
            design_lowpass(static_cast<std::size_t>(kMetricPhases) * taps_, cutoff_canonical,
                           config_.attenuation_db);
        const DesignReport rep =
            evaluate_design(h_canonical, cutoff_canonical, config_.attenuation_db, 0.1);
        const double to_input = static_cast<double>(kMetricPhases);   // 原型域 → 输入域归一化
        metrics_.phases = phases_;
        metrics_.taps_per_phase = taps_;
        metrics_.table_length = prototype_.size();
        metrics_.attenuation_db = config_.attenuation_db;
        metrics_.achieved_stop_db = rep.worst_stop_db;
        metrics_.transition_width = rep.transition_width * to_input;   // 输入域归一化
        metrics_.pass_edge = rep.pass_edge * to_input;                 // 输入域归一化
        metrics_.passband_ripple_db = rep.passband_ripple_db;
        metrics_.transition_hz = metrics_.transition_width * config_.in_rate;
        metrics_.pass_edge_hz = metrics_.pass_edge * config_.in_rate;  // ★ 人看的那个数
        metrics_.group_delay_input = static_cast<double>(half_);
        metrics_.mac_per_output = static_cast<double>(taps_);
        // ★ 残余分数延迟（如实自报）★
        // 原型的线性相位中心在 (P·taps − 1)/2，折算到相位 q 域是 (taps − 1/P)/2 − p/P；
        // 而"零延迟"要求读位置补偿它，起算点却必须是整数 ⇒ 只能取最近的整数 `taps/2`，
        // 于是留下 **1/(2P) 输入样本**的分数延迟（P=8 时 = 0.0625 样本 = 1.4 µs @44.1k）。
        // 它是**常数延迟**（不是失真），但按不变量 3 必须报出来。
        metrics_.latency_fraction_input = 0.5 / static_cast<double>(phases_);
        metrics_.latency_fraction_us =
            metrics_.latency_fraction_input / config_.in_rate * 1e6;
        metrics_.exact_phases = exact_phases_;
        metrics_.ratio_l = ratio_l_;
        metrics_.ratio_m = ratio_m_;
    }
}

bool Resampler::prepare(unsigned max_channels, std::size_t max_in_frames, std::string* error) {
    auto fail = [error](const char* msg) {
        if (error != nullptr) {
            *error = msg;
        }
        return false;
    };
    if (phases_ == 0 || prototype_.empty()) {
        return fail("配置非法（构造函数已拒绝）");
    }
    if (max_channels == 0) {
        return fail("max_channels 必须为正");
    }
    if (max_in_frames == 0) {
        return fail("max_in_frames 必须为正");
    }

    // ---- ★ S1：参数自洽（不自洽 ⇒ 明确失败，并把实测数字报出来）★ ----
    // "taps_per_phase 配 attenuation_db 达不到"这件事必须**当场失败**，不能沉默着跑出
    // 一个"高频被砍掉一半"的升频结果。两条门槛：
    //   ① 实测阻带最差点必须达到请求的衰减；
    //   ② 通带边缘必须达到 min_passband_ratio × 输入奈奎斯特。
    // 两项都由 taps_per_phase 决定（相位只影响时间精度，不影响频率指标 —— 计划 §7.2）。
    {
        const double want_pass = config_.min_passband_ratio * 0.5;   // 输入域归一化
        const double got_pass = metrics_.pass_edge;   // 已是输入域归一化
        std::string why;
        char buf[320] = {};
        if (metrics_.achieved_stop_db > -config_.attenuation_db) {
            std::snprintf(buf, sizeof(buf), "阻带实测 %.2f dB，未达到请求的 %.1f dB",
                          metrics_.achieved_stop_db, -config_.attenuation_db);
            why = buf;
        }
        if (got_pass < want_pass) {
            std::snprintf(buf, sizeof(buf),
                          "%s通带边缘只有 %.0f Hz（%.2f kHz），低于要求的 %.0f Hz"
                          "（输入奈奎斯特的 %.0f%%）",
                          why.empty() ? "" : "；", metrics_.pass_edge_hz,
                          metrics_.pass_edge_hz / 1000.0, want_pass * config_.in_rate,
                          config_.min_passband_ratio * 100.0);
            why += buf;
        }
        if (!why.empty()) {
            std::snprintf(buf, sizeof(buf),
                          "SRC 参数不自洽：%s。当前 taps_per_phase = %zu（表长 %zu 个系数）—— "
                          "请增大 taps_per_phase 或降低 attenuation_db；"
                          "taps_per_phase 是通带宽度/过渡带/MAC 的**唯一**旋钮。",
                          why.c_str(), taps_, prototype_.size());
            if (error != nullptr) { *error = buf; }
            return false;
        }
    }
    channels_ = max_channels;
    max_in_frames_ = max_in_frames;
    // 历史长度取 taps_：正好覆盖"窗口坐标下 i 最小为 -half"所需的全部样本
    states_.assign(max_channels, ChannelState{});
    for (ChannelState& st : states_) {
        // 历史长度必须是 taps_ + half_（= 1.5T）：
        // 输出位置最小为 i = -half_，而相位点积要回看 taps_-1 个样本，
        // 故最早需要 x[-half_ - taps_ + 1]，即 1.5T 个历史样本。
        // 之前配成 taps_ → 每次都会读到窗口之前（未定义行为，且会让结果依赖块长/线程数）。
        st.configure(taps_ + half_, max_in_frames);
    }
    // 初始位置放在 half_：让第 0 个输出代表输入时间 0（读前瞻补偿群延迟）
    pos_ = static_cast<double>(half_);
    out_index_ = 0;
    in_total_ = 0;
    capacity_limited_ = false;
    return true;
}

std::size_t Resampler::required_out_capacity(std::size_t in_frames) const noexcept {
    if (phases_ == 0 || !(config_.out_rate > 0.0)) {
        return 0;
    }
    const double n = static_cast<double>(in_frames) * config_.out_rate / config_.in_rate + 2.0;
    return static_cast<std::size_t>(n) + 1;
}

double Resampler::dot_phase(std::size_t phase, const double* base) const noexcept {
    // ★ 交给 FIR 内核（2026-10-27 清理）★
    //   以前这里自己写了一遍点积循环，于是 `fir_kernel*` 整个文件**没有任何生产调用者**
    //   （只有测试在测它）—— 文档却写着"热路径直接交给 SIMD"，属于说一套做一套。
    //   现在真的走内核：`fir_dot` 在标量后端下就是同一个循环（顺序也相同 ⇒ 结果逐位一致）；
    //   将来若要向量化，改这一处（或给 `fir_dot` 加后端）即可，不用再动重采样逻辑。
    return fir_dot(rev_.data() + phase * taps_, base, taps_);
}

std::size_t Resampler::process(const ChannelBuffer& in, std::size_t in_frames, ChannelBuffer& out,
                               std::size_t out_capacity) {
    capacity_limited_ = false;
    if (phases_ == 0 || channels_ == 0 || in_frames == 0 || out_capacity == 0) {
        out.set_frames(0);
        return 0;
    }
    if (in_frames > max_in_frames_) {
        in_frames = max_in_frames_;
    }
    const unsigned ch_count = std::min(channels_, in.channels());
    if (ch_count == 0 || out.channels() < ch_count) {
        out.set_frames(0);
        return 0;
    }

    // 1) 本块输入拷进各通道窗口的块区（窗口布局：[taps_ 个历史 | 本块]）
    for (unsigned ch = 0; ch < ch_count; ++ch) {
        std::memcpy(states_[ch].window() + taps_ + half_, in.channel(ch), in_frames * sizeof(double));
    }

    // 2) 决定产出数量。输出位置一律写成 `pos_ + n*ratio`（**不做累加**）：
    //    这样"计数"与"逐样本计算"用的是同一套算术，结果也就不依赖块长与线程数。
    const double r = ratio();
    const double half = static_cast<double>(half_);
    const double in_f = static_cast<double>(in_frames);

    // 运行期防线：窗口坐标下界。base = w + half_ + floor(p) + 1，最小读索引 = half_ + floor(pos_) + 1。
    // 若 pos_ 已经退到窗口之前（上游长期违反容量契约的历史后果），宁可明确失败也不越界读。
    if (pos_ < -half - 1.0) {
        out.set_frames(0);
        capacity_limited_ = true;
        return 0;
    }

    // 先按"容量无限"算本块**应该**产出多少。上界取 out_capacity + 1 就够判定"是否超容量"，
    // 同时避免 ratio 极小时的超长循环或整数溢出。
    std::size_t produced = 0;
    const std::size_t upper = out_capacity + 1;
    while (produced < upper && (pos_ + static_cast<double>(produced) * r + half) <= in_f) {
        ++produced;
    }

    // ★ 容量契约（D2）★
    // 以前：产出到容量为止 + 丢弃剩余输入 + 推进状态 ⇒ `pos_ = half_ + out_index_·r − in_total_`
    // 越来越负 ⇒ 读到窗口之前（越界读），而且结果随调用次数/块长漂移。
    // 现在：**明确失败且不改变任何状态**；调用方下次给足容量，结果与"一次给足"逐位相同。
    if (produced > out_capacity) {
        out.set_frames(0);
        capacity_limited_ = true;
        return 0;
    }
    capacity_limited_ = false;

    // 3) 逐通道产出。各通道状态完全独立 → 与线程数无关（测试覆盖）
    auto body = [&](std::size_t begin, std::size_t end) {
        for (std::size_t ch = begin; ch < end; ++ch) {
            const double* w = states_[ch].window();
            double* dst = out.channel(static_cast<unsigned>(ch));
            for (std::size_t n = 0; n < produced; ++n) {
                const double p = pos_ + static_cast<double>(n) * r;
                const double ip = std::floor(p);
                double q = (p - ip) * static_cast<double>(phases_);
                std::size_t k = static_cast<std::size_t>(q);
                if (k >= phases_) {  // 浮点抖动保护：φ 理论上 <1，但要对边界设防
                    k = phases_ - 1;
                    q = static_cast<double>(k);
                }
                const double a = q - static_cast<double>(k);
                const auto i = static_cast<std::ptrdiff_t>(ip);
                // 窗口坐标 = 历史(taps_+half_) + 输入索引；反转系数布局下基址再加 1
                // 反转系数布局：cr[t] = c[T-1-t] 与 x[i-(T-1-t)] 配对，
                // 故基址 = w + hist + i - taps_ + 1。hist = taps_ + half_ 时化简为
                // w + half_ + i + 1。（曾经漏掉 -taps_，导致点积整体偏移 T 个样本。）
                const double* base = w + static_cast<std::ptrdiff_t>(half_) + i + 1;
                const double d0 = dot_phase(k, base);
                if (a == 0.0) {
                    // 精确整数比（2 的幂）走到这里：无插值误差
                    dst[n] = d0;
                    continue;
                }
                // φ·L 越过最后一个相位时，等价于相位 0 且输入位置前移一个样本
                const double d1 =
                    (k + 1 >= phases_) ? dot_phase(0, base + 1) : dot_phase(k + 1, base);
                dst[n] = d0 + a * (d1 - d0);
            }
        }
    };
    if (pool_ != nullptr && pool_->size() > 1 && ch_count >= 2) {
        pool_->parallel_for(ch_count, 1, body);
    } else {
        body(0, ch_count);
    }

    // 4) 提交历史并推进位置
    for (unsigned ch = 0; ch < ch_count; ++ch) {
        states_[ch].commit(in_frames);
    }
    // 关键：**不要**写成 pos_ = pos_ + produced*r - in_f。
        // 那是跨调用累加，浮点误差会随调用次数累积 —— 块长越小调用越多，
        // 结果就越偏（实测 144 帧步进与 4096 帧步进相位不一致）。
        // 改成由整数帧号精确重算，结果与块长严格无关。
        out_index_ += produced;
        in_total_ += static_cast<std::uint64_t>(in_f);
        pos_ = static_cast<double>(half_) + static_cast<double>(out_index_) * r -
               static_cast<double>(in_total_);
    out.set_frames(produced);
    return produced;
}

void Resampler::reset() noexcept {
    for (ChannelState& st : states_) {
        st.clear();
    }
    pos_ = static_cast<double>(half_);
    out_index_ = 0;
    in_total_ = 0;
    capacity_limited_ = false;
}

}  // namespace hrp::dsp
