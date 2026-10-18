// MD5（RFC 1321）判据
//
// 为什么这个算法值得单独测：它要用来校验 FLAC 的 STREAMINFO MD5（判据 a），
// 一旦 MD5 本身写错，那条判据就会**永远失败或永远通过**，而两者都很难看出来。
// 所以先用 RFC 1321 的**标准测试向量**把它钉死，再谈用它去验 FLAC。

#include "test_framework.hpp"

#include <cstddef>
#include <cstring>
#include <string>
#include <vector>

#include <hrp/md5.hpp>

namespace {

std::string md5_hex(const void* data, std::size_t n) {
    unsigned char d[16];
    hrp::core::Md5::hash(data, n, d);
    return hrp::core::Md5::hex(d);
}

}  // namespace

// RFC 1321 §A.5 的标准测试向量（逐字节固定，没有"差不多"）
HRP_TEST(md5_rfc1321_vectors) {
    HRP_CHECK_EQ(md5_hex("", 0), std::string("d41d8cd98f00b204e9800998ecf8427e"));
    HRP_CHECK_EQ(md5_hex("a", 1), std::string("0cc175b9c0f1b6a831c399e269772661"));
    HRP_CHECK_EQ(md5_hex("abc", 3), std::string("900150983cd24fb0d6963f7d28e17f72"));
    HRP_CHECK_EQ(md5_hex("message digest", 14), std::string("f96b697d7cb7938d525a2f31aaf161d0"));
    HRP_CHECK_EQ(md5_hex("abcdefghijklmnopqrstuvwxyz", 26),
                 std::string("c3fcd3d76192e4007dfb496cca67e13b"));
    HRP_CHECK_EQ(md5_hex("12345678901234567890123456789012345678901234567890123456789012345678901234567890",
                         80),
                 std::string("57edf4a22be3c955ac49da2e2107b67a"));
}

// 分块喂入必须与一次性喂入等价（FLAC 校验就是按块喂的）
HRP_TEST(md5_incremental_matches_oneshot) {
    std::vector<unsigned char> data(1000);
    for (std::size_t i = 0; i < data.size(); ++i) {
        data[i] = static_cast<unsigned char>((i * 37u + 11u) & 0xFFu);
    }
    unsigned char one[16];
    hrp::core::Md5::hash(data.data(), data.size(), one);

    const std::size_t splits[] = {0, 1, 55, 56, 63, 64, 65, 500, 999, 1000};
    for (const std::size_t split : splits) {
        hrp::core::Md5 m;
        m.update(data.data(), split);
        m.update(data.data() + split, data.size() - split);
        unsigned char two[16];
        m.finish(two);
        HRP_CHECK_EQ(std::memcmp(one, two, 16) == 0, true);
    }
}

// 补齐分支的边界：55/56/57/63/64/65 字节各自走不同的padding 路径，
// 必须给出**互不相同**的摘要（相同就说明长度没被正确计入）
HRP_TEST(md5_length_boundaries_are_distinct) {
    std::vector<unsigned char> buf(200);
    for (std::size_t i = 0; i < buf.size(); ++i) {
        buf[i] = static_cast<unsigned char>(i & 0xFFu);
    }
    const std::size_t lens[] = {55, 56, 57, 63, 64, 65, 119, 120};
    std::string prev;
    for (const std::size_t n : lens) {
        const std::string h = md5_hex(buf.data(), n);
        HRP_CHECK_EQ(h.size(), static_cast<std::size_t>(32));
        HRP_CHECK_EQ(h != prev, true);  // 与前一个长度不同
        prev = h;
    }
}

// finiish 之后对象必须可复用（FLAC 校验里会反复建/用）
HRP_TEST(md5_can_be_reused_after_finish) {
    unsigned char first[16];
    unsigned char second[16];
    hrp::core::Md5 m;
    m.update("abc", 3);
    m.finish(first);
    m.update("abc", 3);  // 复位后重新用
    m.finish(second);
    HRP_CHECK_EQ(std::memcmp(first, second, 16) == 0, true);
    HRP_CHECK_EQ(hrp::core::Md5::hex(first), std::string("900150983cd24fb0d6963f7d28e17f72"));
}
