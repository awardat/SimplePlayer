// native DSD 字节映射的判据（M4-U3 的纯函数部分）
//
// 三条必须钉住：
//   ① **32（LSB1）= 原样**、**33（MSB1）= 逐字节反转** —— 送错就是"不报错、不欠载、听感噪声"（D-2 同族）
//   ② **40（NER8）必须明确拒绝**，不能"看起来像 DSD 就送"
//   ③ D-2 的独立判据：driver_samples / written_frames ≈ 8 ⇒ 单位搞错（**欠载计数抓不到**）

#include "test_framework.hpp"

#include <cstdint>
#include <vector>

#include <hrp/dsd_native.hpp>

HRP_TEST(native_dsd_order_mapping) {
    using hrp::io::native_dsd_order_for;
    using hrp::io::NativeDsdOrder;
    HRP_CHECK_EQ(native_dsd_order_for(32) == NativeDsdOrder::LsbFirst, true);    // ASIOSTDSDInt8LSB1
    HRP_CHECK_EQ(native_dsd_order_for(33) == NativeDsdOrder::MsbFirst, true);    // ASIOSTDSDInt8MSB1
    HRP_CHECK_EQ(native_dsd_order_for(40) == NativeDsdOrder::Unsupported, true); // NER8 ⇒ 拒绝
    HRP_CHECK_EQ(native_dsd_order_for(16) == NativeDsdOrder::Unsupported, true); // 非 DSD
}

HRP_TEST(native_dsd_lsb1_is_identity) {
    // 32：DSF 的字节原样送（DSF 本身就是 LSB-first ✓）
    std::vector<std::uint8_t> src = {0x01, 0x80, 0xB4, 0xFF, 0x00};
    std::vector<std::uint8_t> dst(src.size(), 0xCC);
    HRP_CHECK_EQ(hrp::io::native_dsd_map(32, src.data(), dst.data(), src.size()), true);
    HRP_CHECK_EQ(dst == src, true);
    // 原地映射也必须安全
    std::vector<std::uint8_t> inplace = src;
    HRP_CHECK_EQ(hrp::io::native_dsd_map(32, inplace.data(), inplace.data(), inplace.size()), true);
    HRP_CHECK_EQ(inplace == src, true);
}

HRP_TEST(native_dsd_msb1_reverses_each_byte) {
    // 33：逐字节反转。金标准：0x01 ↔ 0x80
    std::vector<std::uint8_t> src = {0x01, 0x80, 0xB4, 0x00, 0xFF};
    std::vector<std::uint8_t> dst(src.size(), 0);
    HRP_CHECK_EQ(hrp::io::native_dsd_map(33, src.data(), dst.data(), src.size()), true);
    HRP_CHECK_EQ(dst[0], static_cast<std::uint8_t>(0x80));
    HRP_CHECK_EQ(dst[1], static_cast<std::uint8_t>(0x01));
    HRP_CHECK_EQ(dst[2], static_cast<std::uint8_t>(0x2D));   // 0xB4 = 1011_0100 → 0010_1101
    HRP_CHECK_EQ(dst[3], static_cast<std::uint8_t>(0x00));
    HRP_CHECK_EQ(dst[4], static_cast<std::uint8_t>(0xFF));
    // 环回：再映射一次回到原样
    std::vector<std::uint8_t> back(src.size(), 0);
    HRP_CHECK_EQ(hrp::io::native_dsd_map(33, dst.data(), back.data(), src.size()), true);
    HRP_CHECK_EQ(back == src, true);
}

HRP_TEST(native_dsd_ner8_is_rejected_loudly) {
    // 40（NER8）语义不属于 LSB1/MSB1 ⇒ 必须返回 false 且**不动** dst
    std::vector<std::uint8_t> src = {0x01, 0x02};
    std::vector<std::uint8_t> dst = {0xAA, 0xBB};
    HRP_CHECK_EQ(hrp::io::native_dsd_map(40, src.data(), dst.data(), src.size()), false);
    HRP_CHECK_EQ(dst[0], static_cast<std::uint8_t>(0xAA));
    HRP_CHECK_EQ(dst[1], static_cast<std::uint8_t>(0xBB));
}

HRP_TEST(native_dsd_buffer_unit_judgement) {
    // D-2：driver/written = 1 ⇒ 一致；= 8 ⇒ 单位搞错（**欠载计数抓不到**这类错误）
    HRP_CHECK_EQ(hrp::io::driver_vs_written_ratio(1000, 1000) < 1.01, true);
    HRP_CHECK_EQ(std::string(hrp::io::judge_buffer_unit(1.0)).find("一致") != std::string::npos, true);
    const double ratio8 = hrp::io::driver_vs_written_ratio(8000, 1000);
    HRP_CHECK_EQ(ratio8 > 7.9 && ratio8 < 8.1, true);
    HRP_CHECK_EQ(std::string(hrp::io::judge_buffer_unit(ratio8)).find("差 8 倍") != std::string::npos, true);
    HRP_CHECK_EQ(std::string(hrp::io::judge_buffer_unit(0.0)).find("无法判定") != std::string::npos, true);
    HRP_CHECK_EQ(std::string(hrp::io::judge_buffer_unit(3.0)).find("人工") != std::string::npos, true);
}
