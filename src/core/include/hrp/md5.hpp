#pragma once

// ============================================================================
// MD5（RFC 1321）—— 自实现
// ============================================================================
// 为什么需要它：FLAC 的 STREAMINFO 里带一个 **MD5**，它是"原始 PCM 样本按原位深、
// 小端、交错、有符号"排列后的字节流的摘要（定义已由 `tests/fixtures/README.md` 实测钉死，
// 16/24/EXT-24/32 四种形态 4/4 一致）。要验证"解码出来的样值 == 编码时压进去的样值"，
// 就必须自己算这个 MD5。
//
// 为什么自写（不引第三方）：
//   · 算法是公开标准（RFC 1321），有固定测试向量 ⇒ **可判据**；
//   · `dr_flac` 只暴露 `md5[16]` 字段、**不带 MD5 实现**（实测）；
//   · 约 120 行，比引入一个第三方单头文件更容易审计，也符合"不用黑盒"的原则。
//
// 用途约束：它是**校验**用的，不是安全边界；不要拿它做任何安全决策。

#include <cstddef>
#include <cstdint>
#include <string>

namespace hrp::core {

class Md5 {
public:
    Md5();

    void update(const void* data, std::size_t size);
    // 取摘要并复位（可继续 update 新数据）。out 必须是 16 字节。
    void finish(unsigned char out[16]);

    // 一次性算完
    static void hash(const void* data, std::size_t size, unsigned char out[16]);
    // 十六进制形态（小写，32 字符）—— 报告与判据失败信息里用
    [[nodiscard]] static std::string hex(const unsigned char digest[16]);

private:
    void process_block(const unsigned char block[64]);

    std::uint32_t a_ = 0;
    std::uint32_t b_ = 0;
    std::uint32_t c_ = 0;
    std::uint32_t d_ = 0;
    std::uint64_t total_bytes_ = 0;
    unsigned char buffer_[64] = {};
    std::size_t buffered_ = 0;
};

}  // namespace hrp::core
