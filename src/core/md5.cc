// MD5（RFC 1321）—— 见 include/hrp/md5.hpp 的说明
//
// 实现要点（都是标准的一部分，写清楚以免以后"优化"坏）：
//   · 输入按 512 位（64 字节）分块，末尾补 0x80 + 若干 0，最后 8 字节是**原始字节数 × 8**
//     的 **小端** 64 位（注意：不是位数的 big-endian，MD5 全用小端）；
//   · 每块 4 轮 × 16 步，K[i] = floor(|sin(i+1)| · 2^32)（RFC 1321 的表就是这么来的，
//     这里运行期算出来，避免手抄 64 个魔数抄错 —— 正确性由测试向量钉住）；
//   · 每步的循环左移量由 S 表给出。

#include <hrp/md5.hpp>

#include <cmath>
#include <cstring>

namespace hrp::core {
namespace {

// 循环左移量（RFC 1321 §3.4）
constexpr unsigned kShift[64] = {7, 12, 17, 22, 7, 12, 17, 22, 7, 12, 17, 22, 7, 12, 17, 22,
                                 5, 9,  14, 20, 5, 9,  14, 20, 5, 9,  14, 20, 5, 9,  14, 20,
                                 4, 11, 16, 23, 4, 11, 16, 23, 4, 11, 16, 23, 4, 11, 16, 23,
                                 6, 10, 15, 21, 6, 10, 15, 21, 6, 10, 15, 21, 6, 10, 15, 21};

// K[i] = floor(|sin(i+1)| · 2^32)。用运行期计算替代 64 个硬编码常量：
// double 的精度远高于取整所需，而"抄错一个常量"是这种表最典型的错误来源。
[[nodiscard]] std::uint32_t k_table(unsigned i) noexcept {
    const double v = std::fabs(std::sin(static_cast<double>(i) + 1.0)) * 4294967296.0;
    return static_cast<std::uint32_t>(v);
}

[[nodiscard]] constexpr std::uint32_t rotl(std::uint32_t x, unsigned c) noexcept {
    return (x << c) | (x >> (32u - c));
}

}  // namespace

Md5::Md5()
    : a_(0x67452301u), b_(0xefcdab89u), c_(0x98badcfeu), d_(0x10325476u) {}

void Md5::process_block(const unsigned char block[64]) {
    // 小端读入 16 个 32 位字
    std::uint32_t x[16] = {};
    for (unsigned i = 0; i < 16; ++i) {
        x[i] = static_cast<std::uint32_t>(block[i * 4 + 0]) |
               (static_cast<std::uint32_t>(block[i * 4 + 1]) << 8) |
               (static_cast<std::uint32_t>(block[i * 4 + 2]) << 16) |
               (static_cast<std::uint32_t>(block[i * 4 + 3]) << 24);
    }
    std::uint32_t a = a_;
    std::uint32_t b = b_;
    std::uint32_t c = c_;
    std::uint32_t d = d_;
    for (unsigned i = 0; i < 64; ++i) {
        std::uint32_t f = 0;
        unsigned g = 0;
        if (i < 16) {
            f = (b & c) | (~b & d);
            g = i;
        } else if (i < 32) {
            f = (d & b) | (~d & c);
            g = (5u * i + 1u) % 16u;
        } else if (i < 48) {
            f = b ^ c ^ d;
            g = (3u * i + 5u) % 16u;
        } else {
            f = c ^ (b | ~d);
            g = (7u * i) % 16u;
        }
        const std::uint32_t tmp = d;
        d = c;
        c = b;
        b = b + rotl(a + f + k_table(i) + x[g], kShift[i]);
        a = tmp;
    }
    a_ += a;
    b_ += b;
    c_ += c;
    d_ += d;
}

void Md5::update(const void* data, std::size_t size) {
    const auto* p = static_cast<const unsigned char*>(data);
    total_bytes_ += static_cast<std::uint64_t>(size);
    while (size > 0) {
        const std::size_t take = (size < (64u - buffered_)) ? size : (64u - buffered_);
        std::memcpy(buffer_ + buffered_, p, take);
        buffered_ += take;
        p += take;
        size -= take;
        if (buffered_ == 64) {
            process_block(buffer_);
            buffered_ = 0;
        }
    }
}

void Md5::finish(unsigned char out[16]) {
    const std::uint64_t bits = total_bytes_ * 8u;
    const unsigned char pad = 0x80u;
    update(&pad, 1);
    const unsigned char zero = 0;
    while (buffered_ != 56) {
        update(&zero, 1);
    }
    unsigned char len_le[8] = {};
    for (unsigned i = 0; i < 8; ++i) {
        len_le[i] = static_cast<unsigned char>((bits >> (8u * i)) & 0xFFu);
    }
    update(len_le, 8);
    // 此时 buffered_ 已归零（len 补齐到 64 并处理）
    const std::uint32_t words[4] = {a_, b_, c_, d_};
    for (unsigned i = 0; i < 4; ++i) {
        for (unsigned k = 0; k < 4; ++k) {
            out[i * 4 + k] = static_cast<unsigned char>((words[i] >> (8u * k)) & 0xFFu);
        }
    }
    a_ = 0x67452301u;
    b_ = 0xefcdab89u;
    c_ = 0x98badcfeu;
    d_ = 0x10325476u;
    total_bytes_ = 0;
    buffered_ = 0;
}

void Md5::hash(const void* data, std::size_t size, unsigned char out[16]) {
    Md5 m;
    m.update(data, size);
    m.finish(out);
}

std::string Md5::hex(const unsigned char digest[16]) {
    static const char* kDigits = "0123456789abcdef";
    std::string s;
    s.reserve(32);
    for (unsigned i = 0; i < 16; ++i) {
        s.push_back(kDigits[(digest[i] >> 4) & 0x0Fu]);
        s.push_back(kDigits[digest[i] & 0x0Fu]);
    }
    return s;
}

}  // namespace hrp::core
