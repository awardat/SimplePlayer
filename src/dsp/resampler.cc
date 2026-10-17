#include <hrp/resampler.hpp>

#include <algorithm>
#include <cmath>
#include <cstring>

#include <hrp/filter_design.hpp>
#include <hrp/thread_pool.hpp>

namespace hrp::dsp {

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
    if (phases < 2 || (phases & (phases - 1)) != 0) {
        return fail("phases 必须是 >=2 的 2 的幂");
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
    return true;
}

Resampler::Resampler(ResamplerConfig config) : config_(config) {
    if (!config_.validate()) {
        // 非法配置：留成"空"对象，prepare 会明确失败，而不是带着坏系数跑
        return;
    }
    phases_ = config_.phases;
    taps_ = config_.taps_per_phase;
    half_ = taps_ / 2;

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
    const double* c = rev_.data() + phase * taps_;
    double s = 0.0;
    for (std::size_t t = 0; t < taps_; ++t) {
        s += c[t] * base[t];
    }
    return s;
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
