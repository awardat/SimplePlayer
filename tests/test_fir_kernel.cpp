#include "test_framework.hpp"

#include "hrp/channel_buffer.hpp"
#include "hrp/fir_kernel.hpp"
#include "hrp/fir_stage.hpp"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <memory>
#include <random>
#include <string>
#include <vector>

using namespace hrp;

namespace {

std::vector<double> random_vec(std::size_t n, unsigned seed) {
    std::mt19937_64 rng(seed);
    std::uniform_real_distribution<double> dist(-1.0, 1.0);
    std::vector<double> v(n);
    for (double& x : v) {
        x = dist(rng);
    }
    return v;
}

double rel_error(double got, double ref) {
    return std::abs(got - ref) / std::max(1.0, std::abs(ref));
}

}  // namespace

// ---------------------------------------------------------------------
// 正确性：派发实现必须与标量参考一致（含非向量宽整数倍、边界长度）
// ---------------------------------------------------------------------
HRP_TEST(fir_dot_matches_scalar_across_lengths) {
    const std::size_t lengths[] = {0, 1, 2, 3, 4, 5, 7, 8, 9, 15, 16, 17, 31, 63, 64, 65,
                                   127, 128, 255, 256, 1023, 1024, 4095, 4096};
    double worst = 0.0;
    for (std::size_t n : lengths) {
        const std::vector<double> a = random_vec(n, static_cast<unsigned>(n) + 1u);
        const std::vector<double> b = random_vec(n, static_cast<unsigned>(n) + 999u);
        const double ref = dsp::fir_dot_scalar(a.data(), b.data(), n);
        const double got = dsp::fir_dot(a.data(), b.data(), n);
        worst = std::max(worst, rel_error(got, ref));
    }
    // 归约顺序不同只会差 ulp 级；跨档差异远小于此阈值
    HRP_CHECK(worst < 1e-12);
}

HRP_TEST(fir_dot_zero_length_is_zero) {
    const double dummy = 1.0;
    HRP_CHECK_EQ(dsp::fir_dot(&dummy, &dummy, 0), 0.0);
    HRP_CHECK_EQ(dsp::fir_dot_scalar(&dummy, &dummy, 0), 0.0);
}

HRP_TEST(fir_dot_known_small_values) {
    // 手算可验证：单位冲激与常量序列
    const double coeffs[4] = {1.0, 0.0, 0.0, 0.0};
    const double input[4] = {0.5, -0.25, 2.0, 8.0};
    HRP_CHECK(std::abs(dsp::fir_dot(coeffs, input, 4) - 0.5) < 1e-15);

    const double ones[4] = {1.0, 1.0, 1.0, 1.0};
    HRP_CHECK(std::abs(dsp::fir_dot(ones, ones, 4) - 4.0) < 1e-15);
}

HRP_TEST(fir_block_matches_scalar) {
    const std::size_t taps = 257;   // 刻意非向量宽整数倍
    const std::size_t count = 1000;
    const std::vector<double> coeffs = random_vec(taps, 42);
    const std::vector<double> input = random_vec(count + taps, 43);

    std::vector<double> got(count, 0.0);
    std::vector<double> ref(count, 0.0);
    dsp::fir_block(coeffs.data(), taps, input.data(), count, got.data());
    dsp::fir_block_scalar(coeffs.data(), taps, input.data(), count, ref.data());

    double worst = 0.0;
    for (std::size_t i = 0; i < count; ++i) {
        worst = std::max(worst, rel_error(got[i], ref[i]));
    }
    HRP_CHECK(worst < 1e-12);
}

// ---------------------------------------------------------------------
// 派发可观测性：必须能看出实际生效的目标档位
// ---------------------------------------------------------------------
HRP_TEST(hwy_target_reporting_is_populated) {
    const dsp::HwTargetInfo chosen = dsp::hwy_chosen_target();
    HRP_CHECK(!chosen.name.empty());
    HRP_CHECK(!chosen.tier.empty());
    HRP_CHECK(!dsp::hwy_supported_targets().empty());
    HRP_CHECK(!dsp::hwy_compiled_targets().empty());
    HRP_CHECK(!dsp::hwy_baseline_target().empty());
    HRP_CHECK(dsp::fir_block_outputs_per_pass() >= 1);

    const std::vector<std::string> supported = dsp::hwy_supported_targets();
    const std::vector<std::string> compiled = dsp::hwy_compiled_targets();

    if (dsp::hwy_available()) {
        HRP_CHECK(chosen.bits != 0);
        // 选中的目标必须是"编译进去的"之一，也必须是本 CPU 支持的之一
        HRP_CHECK(std::find(compiled.begin(), compiled.end(), chosen.name) != compiled.end());
        HRP_CHECK(std::find(supported.begin(), supported.end(), chosen.name) != supported.end());
    } else {
        // 标量后备实现：只有一档，且没有目标位
        HRP_CHECK_EQ(chosen.name, std::string("SCALAR"));
        HRP_CHECK_EQ(chosen.bits, 0LL);
    }
}

// 精度不可因档位而降级：SIMD 与标量都必须是 double（§11.1）
HRP_TEST(fir_dot_precision_is_double) {
    // 构造一个 double 才能分辨的差值：1 + 2^-40
    const std::size_t n = 64;
    std::vector<double> a(n, 0.0);
    std::vector<double> b(n, 0.0);
    a[0] = 1.0;
    b[0] = 1.0;
    a[1] = std::ldexp(1.0, -40);   // 2^-40
    b[1] = 1.0;

    const double got = dsp::fir_dot(a.data(), b.data(), n);
    const double expected = 1.0 + std::ldexp(1.0, -40);
    // 若内部退化为 float，这个差值会被吞掉
    HRP_CHECK(got != 1.0);
    HRP_CHECK(std::abs(got - expected) < 1e-15);
}

// ---------------------------------------------------------------------
// 多输出分块内核（§11.8 指出的主要优化方向）
//   约定：window = [ taps-1 个历史 | count 个当前样本 ]
//         out[n] = Σ_k c[k] · window[(taps-1) + n − k]
// ---------------------------------------------------------------------
HRP_TEST(fir_process_block_matches_scalar_reference) {
    const std::size_t taps_list[] = {0, 1, 2, 3, 4, 5, 8, 17, 64};
    const std::size_t count_list[] = {1, 3, 7, 16, 17, 33, 64, 257};

    double worst = 0.0;
    for (std::size_t taps : taps_list) {
        for (std::size_t count : count_list) {
            const std::size_t history = (taps == 0) ? 0 : (taps - 1);
            const std::vector<double> coeffs = random_vec(taps, static_cast<unsigned>(taps * 31 + count));
            const std::vector<double> window =
                random_vec(history + count, static_cast<unsigned>(taps * 17 + count + 7));

            std::vector<double> got(count, 0.0);
            std::vector<double> ref(count, 0.0);
            dsp::fir_process_block(coeffs.data(), taps, window.data(), count, got.data());
            dsp::fir_process_block_scalar(coeffs.data(), taps, window.data(), count, ref.data());

            for (std::size_t i = 0; i < count; ++i) {
                worst = std::max(worst, rel_error(got[i], ref[i]));
            }
        }
    }
    // 阈值说明：向量路径用 MulAdd（可能融合为 FMA），标量参考用 mul+add，
    // 两者在最后一个 ulp 上可能不同；taps 越大累积差异越明显。
    HRP_CHECK(worst < 1e-13);
}

// 块大小不变性：同一窗口下，短块结果必须是长块结果的**逐位前缀**
// （同一实现、同一累加顺序，因此必须精确相等）
HRP_TEST(fir_process_block_is_block_size_invariant) {
    const std::size_t taps = 9;
    const std::size_t total = 200;
    const std::vector<double> coeffs = random_vec(taps, 5);
    const std::vector<double> window = random_vec((taps - 1) + total, 6);

    std::vector<double> full(total, 0.0);
    dsp::fir_process_block(coeffs.data(), taps, window.data(), total, full.data());

    for (std::size_t count : {1u, 3u, 7u, 8u, 16u, 33u, 64u, 199u}) {
        std::vector<double> part(count, 0.0);
        dsp::fir_process_block(coeffs.data(), taps, window.data(), count, part.data());
        for (std::size_t i = 0; i < count; ++i) {
            if (count >= 8) {
                // count 覆盖所有 x86 目标的向量宽度（AVX-512 double = 8）→ 全走向量路径
                // → 必须**逐位相同**
                HRP_CHECK(part[i] == full[i]);
            } else {
                // count < 向量宽度时内核退化为标量尾部，允许末位差异
                HRP_CHECK(std::abs(part[i] - full[i]) <=
                          1e-15 * std::max(1.0, std::abs(full[i])));
            }
        }
    }
}

// 分块内核与单点内核（fir_dot 方向）在 taps=1 时必须一致，做一次交叉校验
HRP_TEST(fir_process_block_single_tap_is_scale) {
    const std::vector<double> coeffs = {0.375};
    const std::vector<double> window = random_vec(32, 99);
    std::vector<double> out(32, 0.0);
    dsp::fir_process_block(coeffs.data(), 1, window.data(), 32, out.data());
    for (std::size_t i = 0; i < 32; ++i) {
        HRP_CHECK(std::abs(out[i] - 0.375 * window[i]) < 1e-15);
    }
}

// 与主路径一致：用 FirStage 处理一段随机信号，输出必须与标量卷积参考一致
HRP_TEST(fir_stage_output_matches_scalar_convolution) {
    const std::size_t taps = 23;
    const std::size_t frames = 300;
    const std::vector<double> coeffs = random_vec(taps, 123);
    const std::vector<double> signal = random_vec(frames, 456);

    // 参考：y[n] = Σ_k c[k]·x[n−k]（x 视作前面补零）
    std::vector<double> ref(frames, 0.0);
    for (std::size_t n = 0; n < frames; ++n) {
        double sum = 0.0;
        for (std::size_t k = 0; k < taps; ++k) {
            if (n >= k) {
                sum += coeffs[k] * signal[n - k];
            }
        }
        ref[n] = sum;
    }

    hrp::dsp::ChannelBuffer in(1, frames);
    hrp::dsp::ChannelBuffer out(1, frames);
    std::copy(signal.begin(), signal.end(), in.channel(0));

    auto stage = std::make_shared<hrp::dsp::FirStage>(hrp::dsp::FilterPlan::make(coeffs), 1);
    stage->prepare(48000.0, 1, frames);
    stage->process(in, out, frames);

    double worst = 0.0;
    for (std::size_t n = 0; n < frames; ++n) {
        worst = std::max(worst, rel_error(out.channel(0)[n], ref[n]));
    }
    HRP_CHECK(worst < 1e-15);
}

// ---------------------------------------------------------------------
// 运行期降级（§11.3「回退可强制」/ §11.6「每个 ISA 档位各跑一遍」）
// ---------------------------------------------------------------------
namespace {

// 在"当前生效档位"下验证正确性（降级不得改变精度）
double worst_error_now() {
    double worst = 0.0;
    for (std::size_t n : {1u, 7u, 64u, 257u, 4096u}) {
        const std::vector<double> a = random_vec(n, 11);
        const std::vector<double> b = random_vec(n, 12);
        worst = std::max(worst, rel_error(dsp::fir_dot(a.data(), b.data(), n),
                                          dsp::fir_dot_scalar(a.data(), b.data(), n)));
    }
    return worst;
}

}  // namespace

HRP_TEST(hwy_cap_degrades_then_restores) {
    const std::string original = dsp::hwy_chosen_target().name;
    HRP_CHECK(!original.empty());

    if (dsp::hwy_cap_targets("SSE2")) {
        const std::string capped = dsp::hwy_chosen_target().name;
        // 限制到 SSE2 后，派发必须落到 SSE2 或更低的兜底目标
        const bool degraded = (capped == "SSE2" || capped == "EMU128" || capped == "SCALAR");
        HRP_CHECK(degraded);
        HRP_CHECK(capped != original);
        // 关键：降级只影响速度，不影响精度
        HRP_CHECK(worst_error_now() < 1e-12);
    }

    dsp::hwy_clear_target_cap();
    HRP_CHECK_EQ(dsp::hwy_chosen_target().name, original);
    HRP_CHECK(worst_error_now() < 1e-12);
}

HRP_TEST(hwy_cap_rejects_unknown_names) {
    HRP_CHECK(!dsp::hwy_cap_targets("NOT_A_REAL_TARGET"));
    HRP_CHECK(!dsp::hwy_cap_targets(""));
    // 拒绝之后不应影响当前档位
    HRP_CHECK(!dsp::hwy_chosen_target().name.empty());
}
