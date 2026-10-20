// ASIO 采样类型表的判据（M4-U2，Q-1 的纯函数部分）
//
// 为什么这条必须在库层钉住：DSD 的载体类型是**数值约定**（计划 §8.3 D-1）——
//   ASIOSTDSDInt8LSB1 = **32**（1 位 DSD，LSB first）
//   ASIOSTDSDInt8MSB1 = **33**（1 位 DSD，MSB first）
//   ASIOSTDSDInt8NER8 = **40**（8 位 DSD，每字节 8 个 1 位样本）
// 这三个数字直接决定后面"怎么打包/要不要反转位序"。如果表里漏了或搞错，
// 后果是**驱动不报错、欠载为 0、听感却是噪声**（D-2 同族）⇒ 必须由判据钉住，而不是靠记性。
//
// 判据用**数值**而不是 SDK 常量：这样它同时锁住了"数值与含义的绑定"，
// 即使将来 SDK 头改名也不会让这条判据失去意义。

#include "test_framework.hpp"

#include <hrp/asio_pcm.hpp>

namespace {
constexpr long kDsdLsb1 = 32;   // ASIOSTDSDInt8LSB1
constexpr long kDsdMsb1 = 33;   // ASIOSTDSDInt8MSB1
constexpr long kDsdNer8 = 40;   // ASIOSTDSDInt8NER8
}  // namespace

HRP_TEST(asio_sample_type_pcm_is_not_dsd) {
    // 现有 PCM 类型必须一律 is_dsd = false、bit_order = 0
    // （16 = ASIOSTInt16LSB、17 = ASIOSTInt24LSB、18 = ASIOSTInt32LSB、19 = ASIOSTFloat32LSB）
    for (long type : {16L, 17L, 18L, 19L}) {
        const auto info = hrp::io::asio::describe_sample_type(type);
        HRP_CHECK_EQ(info.is_dsd, false);
        HRP_CHECK_EQ(info.bit_order, 0);
        HRP_CHECK_EQ(info.container_bits > 0u, true);
    }
    const auto i16 = hrp::io::asio::describe_sample_type(16);
    HRP_CHECK_EQ(i16.container_bits, 16u);
    HRP_CHECK_EQ(i16.is_float, false);
    const auto f32 = hrp::io::asio::describe_sample_type(19);
    HRP_CHECK_EQ(f32.is_float, true);
}

HRP_TEST(asio_sample_type_dsd_1bit_lsb_and_msb) {
    // 32 / 33：1 位 DSD，**位序相反** —— 这是 D-1 的核心
    const auto lsb = hrp::io::asio::describe_sample_type(kDsdLsb1);
    HRP_CHECK_EQ(lsb.is_dsd, true);
    HRP_CHECK_EQ(lsb.container_bits, 1u);
    HRP_CHECK_EQ(lsb.bit_order, -1);            // LSB first
    HRP_CHECK_EQ(lsb.dsd_bits_per_byte(), 1u);
    HRP_CHECK_EQ(lsb.dsd_is_1bit_per_byte(), true);

    const auto msb = hrp::io::asio::describe_sample_type(kDsdMsb1);
    HRP_CHECK_EQ(msb.is_dsd, true);
    HRP_CHECK_EQ(msb.container_bits, 1u);
    HRP_CHECK_EQ(msb.bit_order, +1);            // MSB first
    HRP_CHECK_EQ(msb.dsd_is_1bit_per_byte(), true);
}

HRP_TEST(asio_sample_type_dsd_8bit_packs_eight_per_byte) {
    // 40：8 位 DSD ⇒ 每字节 8 个 1 位样本（打包方式与 32/33 完全不同）
    const auto eight = hrp::io::asio::describe_sample_type(kDsdNer8);
    HRP_CHECK_EQ(eight.is_dsd, true);
    HRP_CHECK_EQ(eight.container_bits, 8u);
    HRP_CHECK_EQ(eight.dsd_bits_per_byte(), 8u);
    HRP_CHECK_EQ(eight.dsd_is_1bit_per_byte(), false);
}

HRP_TEST(asio_sample_type_unknown_is_rejected_loudly) {
    // 不认识的类型必须明确"不支持"（container_bits = 0），不能悄悄当成 PCM 播
    const auto unknown = hrp::io::asio::describe_sample_type(9999);
    HRP_CHECK_EQ(unknown.container_bits, 0u);
    HRP_CHECK_EQ(unknown.is_dsd, false);
    HRP_CHECK_EQ(unknown.name != nullptr, true);
}
