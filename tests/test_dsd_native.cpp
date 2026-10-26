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

// ★ 一次 pull 之后的映射（2026-10-26 审核 C2）★
// 这是"播放器里写死类型 33"那个缺陷的**直接判据**：
//   32（LSB-first，与 DSF 相同）⇒ 原样，**不许反转**；
//   33（MSB-first）⇒ 逐字节反转；
//   40（NER8）/ 其它 ⇒ 返回 false，并且**一个字节都不许改**。
// 以前两个播放器都无条件反转，所以类型 32 的设备会收到镜像位序的 DSD：
// 驱动不报错、欠载为 0，听感却是噪声 —— 只有这条判据能提前发现。
HRP_TEST(dsd_native_ready_maps_by_driver_type) {
    const std::vector<std::uint8_t> src = {0x01, 0x02, 0x80, 0x69, 0xFF};
    auto rev_byte = [](std::uint8_t v) {
        std::uint8_t r = 0;
        for (int b = 0; b < 8; ++b) { r = static_cast<std::uint8_t>(r | (((v >> b) & 1u) << (7 - b))); }
        return r;
    };

    // ① 类型 32：原样，两个通道都不许动
    std::vector<std::uint8_t> c0 = src, c1 = src;
    std::uint8_t* d32[2] = {c0.data(), c1.data()};
    HRP_CHECK_EQ(hrp::io::dsd_native_ready(32, d32, 2, src.size()), true);
    HRP_CHECK(c0 == src);
    HRP_CHECK(c1 == src);

    // ② 类型 33：逐字节反转，两个通道都反转
    c0 = src;
    c1 = src;
    std::uint8_t* d33[2] = {c0.data(), c1.data()};
    HRP_CHECK_EQ(hrp::io::dsd_native_ready(33, d33, 2, src.size()), true);
    for (std::size_t i = 0; i < src.size(); ++i) {
        HRP_CHECK_EQ(static_cast<unsigned>(c0[i]), static_cast<unsigned>(rev_byte(src[i])));
        HRP_CHECK_EQ(static_cast<unsigned>(c1[i]), static_cast<unsigned>(rev_byte(src[i])));
    }

    // ③ 类型 40：明确拒绝，字节原样
    std::vector<std::uint8_t> keep = src;
    std::uint8_t* d40[1] = {keep.data()};
    HRP_CHECK_EQ(hrp::io::dsd_native_ready(40, d40, 1, src.size()), false);
    HRP_CHECK(keep == src);

    // ④ 空指针 / 0 通道：拒绝（不许静默通过）
    HRP_CHECK_EQ(hrp::io::dsd_native_ready(33, nullptr, 2, src.size()), false);
    HRP_CHECK_EQ(hrp::io::dsd_native_ready(33, d33, 0, src.size()), false);
}