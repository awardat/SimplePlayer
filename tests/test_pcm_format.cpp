// PCM 量化的测试
//
// 这一层被抽出来的**唯一理由**是它曾经咬过人而测试够不着：
// "24 位有效 / 32 位容器必须左对齐，直接写满会让驱动把低 8 位当噪声 ——
//  听感像失真，而流层指标（时长/欠载/单位/无削波）全都正常，抓不到。"
// 所以这里的主力判据就是那条约定，加上"可逆缩放"与"钳位"这两条基本契约。

#include "test_framework.hpp"

#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>

#include <hrp/pcm_format.hpp>
#include <hrp/wasapi_pcm.hpp>   // bits_mode_to_format：位深档位的语义判据

// ★ 量化白名单（2026-10-26 审核 C3）★
// 这条测的是"**允许哪些格式进量化器**"，与 wav_reader 的入口拒绝是两道独立的闸：
// 入口管"能打开什么"，这里管"就算拿到了也绝不写错字节"。
HRP_TEST(pcm_interleave_whitelist_rejects_unsafe_widths) {
    using hrp::io::interleave_format_supported;
    // 支持：16 / 24 / 32 整数；32 容器允许 0 / 24 / 32 有效位
    HRP_CHECK_EQ(interleave_format_supported(16, false, 0), true);
    HRP_CHECK_EQ(interleave_format_supported(24, false, 0), true);
    HRP_CHECK_EQ(interleave_format_supported(32, false, 0), true);
    HRP_CHECK_EQ(interleave_format_supported(32, false, 24), true);   // 24 有效 / 32 容器（DoP 也走这条）
    HRP_CHECK_EQ(interleave_format_supported(32, false, 32), true);
    // 拒绝：8 位（bps=1 却写 4 字节 ⇒ 越界）、64 位（bps=8 只写 4 字节）、一切 float
    HRP_CHECK_EQ(interleave_format_supported(8, false, 0), false);
    HRP_CHECK_EQ(interleave_format_supported(64, false, 0), false);
    HRP_CHECK_EQ(interleave_format_supported(32, true, 0), false);    // float32 ⇒ 不做整数化
    HRP_CHECK_EQ(interleave_format_supported(64, true, 0), false);    // float64
    // 拒绝：32 容器配一个奇怪的有效位（24/32/0 之外）
    HRP_CHECK_EQ(interleave_format_supported(32, false, 16), false);
    // 拒绝：16 容器声称 24 位有效（自相矛盾）
    HRP_CHECK_EQ(interleave_format_supported(16, false, 24), false);
}
HRP_TEST(pcm_quantize_is_reversible_at_exact_values) {
    // 量化规则与解码端一致 -> 对**可精确表示**的值必须逐位可逆。
    // 判据用 x = k / 2^(n-1)（k 取遍一整圈），量化再反量化必须回到原位。
    double worst = 0.0;
    for (const unsigned bits : {16u, 24u, 32u}) {
        const std::int64_t half = static_cast<std::int64_t>(1) << (bits - 1u);
        for (std::int64_t k = -half; k < half; k += (half / 97)) {  // 抽样，避免跑满
            const double x = static_cast<double>(k) / static_cast<double>(half);
            const std::int64_t v = hrp::io::quantize_sample(x, bits);
            const double back = hrp::io::dequantize_sample(v, bits);
            worst = std::max(worst, std::fabs(back - x));
        }
    }
    std::printf("    [info] 可精确表示的值：量化->反量化最大偏差 %.3e\n", worst);
    HRP_CHECK_EQ(worst == 0.0, true);
}

HRP_TEST(pcm_quantize_clamps_and_positive_full_scale_is_not_representable) {
    // 负满刻度**可**表示（−1.0 -> −2^(n−1)），正满刻度**不可**（最大只有 2^(n−1)−1）。
    // 这不是缺陷而是二进制补码的必然结果 —— 也是"0 dBFS 正弦的正峰会少半个 LSB"的原因。
    for (const unsigned bits : {16u, 24u, 32u}) {
        const std::int64_t half = static_cast<std::int64_t>(1) << (bits - 1u);
        HRP_CHECK_EQ(hrp::io::quantize_sample(-1.0, bits) == -half, true);
        HRP_CHECK_EQ(hrp::io::quantize_sample(1.0, bits) == half - 1, true);
        // 超出 [-1,1] 必须钳位（否则会绕回反相 —— 那是最难查的一种失真）
        HRP_CHECK_EQ(hrp::io::quantize_sample(1.5, bits) == half - 1, true);
        HRP_CHECK_EQ(hrp::io::quantize_sample(-1.5, bits) == -half, true);
        HRP_CHECK_EQ(hrp::io::quantize_sample(1e9, bits) == half - 1, true);
    }
    std::printf("    [info] 16/24/32 位：±满刻度与超界钳位均符合二进制补码约定\n");
}

HRP_TEST(pcm_quantize_left_aligns_when_valid_bits_less_than_container) {
    // ★ 那条咬过人的约定 ★：24 位有效 / 32 位容器必须**左对齐**，低 8 位为 0。
    // 写满 32 位会让驱动把低 8 位当噪声（听感像失真），而流层指标全都正常。
    double worst_low_bits = 0.0;
    double worst_roundtrip = 0.0;
    for (int i = -1000; i <= 1000; ++i) {
        const double x = static_cast<double>(i) / 1000.0;
        const std::int64_t v = hrp::io::quantize_sample(x, 32, 24);
        // 低 8 位必须为 0
        worst_low_bits = std::max(worst_low_bits, std::fabs(static_cast<double>(v & 0xFF)));
        // 反量化必须回到 24 位精度的值（而不是 32 位精度的值）
        const double back = hrp::io::dequantize_sample(v, 32, 24);
        worst_roundtrip =
            std::max(worst_roundtrip, std::fabs(back - hrp::io::dequantize_sample(
                                                 hrp::io::quantize_sample(x, 24), 24)));
    }
    std::printf("    [info] 32 位容器 / 24 位有效：低 8 位最大值 %.1f；与纯 24 位量化的一致性 %.3e\n",
                worst_low_bits, worst_roundtrip);
    HRP_CHECK_EQ(worst_low_bits == 0.0, true);
    HRP_CHECK_EQ(worst_roundtrip == 0.0, true);
    // 而"写满 32 位"（valid_bits = 0）的低 8 位一般**不是** 0 —— 那正是错法的样子
    int non_zero_low = 0;
    for (int i = -1000; i <= 1000; ++i) {
        const double x = static_cast<double>(i) / 1000.0;
        if ((hrp::io::quantize_sample(x, 32) & 0xFF) != 0) {
            ++non_zero_low;
        }
    }
    std::printf("    [info] 对照：写满 32 位时低 8 位非 0 的有 %d / 2001 个\n", non_zero_low);
    HRP_CHECK_EQ(non_zero_low > 1900, true);
}

HRP_TEST(pcm_quantize_error_never_exceeds_half_lsb) {
    // 量化的基本契约：误差 ≤ 半个 LSB（这也是"噪声底 ≈ 6.02n + 1.76 dB"的来源）。
    for (const unsigned bits : {16u, 24u, 32u}) {
        const double lsb = hrp::io::lsb_amplitude(bits);
        double worst = 0.0;
        for (int i = -5000; i <= 5000; ++i) {
            const double x = static_cast<double>(i) / 5000.0 * 0.999;
            const double back = hrp::io::dequantize_sample(hrp::io::quantize_sample(x, bits), bits);
            worst = std::max(worst, std::fabs(back - x));
        }
        const double ratio = worst / lsb;
        std::printf("    [info] %2u 位：最大误差 %.3e = %.4f 个 LSB（上限 0.5）\n", bits, worst,
                    ratio);
        HRP_CHECK_EQ(ratio <= 0.5 + 1e-12, true);
    }
}

HRP_TEST(pcm_quantize_rejects_illegal_widths) {
    // 非法宽度返回 0（静音）而不是让移位未定义 —— 移位宽度 >= 类型位宽是 UB。
    HRP_CHECK_EQ(hrp::io::quantize_sample(0.5, 0), 0);
    HRP_CHECK_EQ(hrp::io::quantize_sample(0.5, 33), 0);
    HRP_CHECK_EQ(hrp::io::dequantize_sample(123, 0) == 0.0, true);
    HRP_CHECK_EQ(hrp::io::dequantize_sample(123, 33) == 0.0, true);
    HRP_CHECK_EQ(hrp::io::lsb_amplitude(0) == 0.0, true);
    // valid_bits >= bits 视为"与容器相同"
    HRP_CHECK_EQ(hrp::io::quantize_sample(0.5, 16, 16) == hrp::io::quantize_sample(0.5, 16), true);
    HRP_CHECK_EQ(hrp::io::quantize_sample(0.5, 16, 32) == hrp::io::quantize_sample(0.5, 16), true);
}

// ★ DoP 载体 ≥24 位（2026-10-26 审核 C7）★
// DoP 的字 = 标记(8) + 载荷(16) = 24 位。设备只给 16 位容器时，量化会把标记压坏：
// 设备掉出 DoP 锁（出声但是噪声），而流层指标全绿。这条判据把"≥24"钉死。
HRP_TEST(dop_carrier_requires_24_valid_bits) {
    using hrp::io::dop_carrier_ok;
    HRP_CHECK_EQ(dop_carrier_ok(24, 0, false), true);    // 纯 24 位容器 ✓
    HRP_CHECK_EQ(dop_carrier_ok(32, 24, false), true);   // 32 容器 / 24 有效 ✓（本机就是这个）
    HRP_CHECK_EQ(dop_carrier_ok(32, 0, false), true);    // 32 容器 / 32 有效 ✓
    HRP_CHECK_EQ(dop_carrier_ok(16, 0, false), false);   // ★ 16 位 ⇒ 拒绝（标记会被压坏）
    HRP_CHECK_EQ(dop_carrier_ok(32, 16, false), false);  // 32 容器但只有 16 有效 ⇒ 拒绝
    HRP_CHECK_EQ(dop_carrier_ok(32, 24, true), false);   // float ⇒ 拒绝（不做整数化）
}
// ★ 位深档位 → (容器, 有效位)（2026-10-29）★
//   这一条判据替代了"看截图确认下拉有几项"：档位的**语义**在这里钉死，
//   界面只要把索引映射到这些值就行（映射两端各一处，改动时两边都要跑这条）。
HRP_TEST(bits_mode_maps_to_container_and_valid_bits) {
    unsigned c = 0;
    unsigned v = 0;

    // 显式三档：容器 = 有效 = 该值（valid_bits 记 0 表示"等于容器"）
    HRP_CHECK_EQ(hrp::io::bits_mode_to_format(16, c, v), true);
    HRP_CHECK_EQ(c, 16u);
    HRP_CHECK_EQ(v, 0u);
    HRP_CHECK_EQ(hrp::io::bits_mode_to_format(24, c, v), true);
    HRP_CHECK_EQ(c, 24u);
    HRP_CHECK_EQ(v, 0u);
    HRP_CHECK_EQ(hrp::io::bits_mode_to_format(32, c, v), true);
    HRP_CHECK_EQ(c, 32u);
    HRP_CHECK_EQ(v, 0u);

    // "16 in 32" / "24 in 32"：容器固定 32、有效位 16/24 —— 这是 MOTU 唯一接受的 24 位形态
    HRP_CHECK_EQ(hrp::io::bits_mode_to_format(hrp::io::kBitsMode16In32, c, v), true);
    HRP_CHECK_EQ(c, 32u);
    HRP_CHECK_EQ(v, 16u);
    HRP_CHECK_EQ(hrp::io::bits_mode_to_format(hrp::io::kBitsMode24In32, c, v), true);
    HRP_CHECK_EQ(c, 32u);
    HRP_CHECK_EQ(v, 24u);

    // 旁通（0）与 auto（1）不是显式档：调用方另行处理，这里必须返回 false
    HRP_CHECK_EQ(hrp::io::bits_mode_to_format(0, c, v), false);
    HRP_CHECK_EQ(hrp::io::bits_mode_to_format(1, c, v), false);

    // 两个 in-32 档必须**互不相同**，且都不与显式 16/24/32 撞号
    // （曾经用 1016 编码，与 ID_BTN_OPEN 撞号 —— 值本身不冲突，但读代码的人会误判）
    HRP_CHECK_EQ(hrp::io::kBitsMode16In32 != hrp::io::kBitsMode24In32, true);
    HRP_CHECK_EQ(hrp::io::kBitsMode16In32 != 16u && hrp::io::kBitsMode16In32 != 24u &&
                   hrp::io::kBitsMode16In32 != 32u, true);
    HRP_CHECK_EQ(hrp::io::kBitsMode24In32 != 16u && hrp::io::kBitsMode24In32 != 24u &&
                   hrp::io::kBitsMode24In32 != 32u, true);
}