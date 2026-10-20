// ByteRing 的判据（native DSD 送流的搬运件）
//
// 为什么这条要单独有判据：
//   它是**跨线程**的（生产者线程填、ASIO 回调取）⇒ 一旦"环绕"或"游标"写错，
//   症状是**音频里偶发爆音/噪点**，而不是崩溃或报错 ✗ ⇒ 必须用"逐字节不乱"的判据钉住。

#include "test_framework.hpp"

#include <atomic>
#include <cstdint>
#include <random>
#include <thread>
#include <vector>

#include <hrp/byte_ring.hpp>

HRP_TEST(byte_ring_basic_read_write) {
    hrp::io::ByteRing ring(16);
    const std::uint8_t a[] = {1, 2, 3, 4, 5};
    HRP_CHECK_EQ(ring.write(a, 5), static_cast<std::size_t>(5));
    HRP_CHECK_EQ(ring.available(), static_cast<std::size_t>(5));
    std::uint8_t out[8] = {};
    HRP_CHECK_EQ(ring.read(out, 5), static_cast<std::size_t>(5));
    HRP_CHECK_EQ(out[0], static_cast<std::uint8_t>(1));
    HRP_CHECK_EQ(out[4], static_cast<std::uint8_t>(5));
    HRP_CHECK_EQ(ring.available(), static_cast<std::size_t>(0));
    HRP_CHECK_EQ(ring.read(out, 5), static_cast<std::size_t>(0));   // 空
}

HRP_TEST(byte_ring_capacity_and_full) {
    hrp::io::ByteRing ring(8);   // 容量 8 ⇒ 可用 7（留一格区分空/满）
    std::vector<std::uint8_t> src(20, 0xAB);
    HRP_CHECK_EQ(ring.write(src.data(), 20), static_cast<std::size_t>(7));
    HRP_CHECK_EQ(ring.space(), static_cast<std::size_t>(0));
    HRP_CHECK_EQ(ring.write(src.data(), 20), static_cast<std::size_t>(0));   // 满
}

HRP_TEST(byte_ring_wraps_around) {
    // ★ 环绕：写满→读一半→再写，数据必须按顺序出来 ★
    hrp::io::ByteRing ring(16);
    std::uint8_t seq[32] = {};
    for (int i = 0; i < 32; ++i) { seq[i] = static_cast<std::uint8_t>(i); }
    std::vector<std::uint8_t> out(32, 0);
    HRP_CHECK_EQ(ring.write(seq, 10), static_cast<std::size_t>(10));
    HRP_CHECK_EQ(ring.read(out.data(), 6), static_cast<std::size_t>(6));      // 剩 4
    HRP_CHECK_EQ(ring.write(seq + 10, 12), static_cast<std::size_t>(11));     // 容量 15 ⇒ 还能写 11（环绕）
    const std::size_t got = ring.read(out.data() + 6, 32);
    HRP_CHECK_EQ(got, static_cast<std::size_t>(15));
    // 期望顺序：seq[6..9] 然后 seq[10..20]
    std::vector<std::uint8_t> want;
    for (int i = 6; i < 10; ++i) { want.push_back(seq[i]); }
    for (int i = 10; i < 21; ++i) { want.push_back(seq[i]); }
    bool same = (want.size() == got);
    for (std::size_t i = 0; same && i < want.size(); ++i) {
        if (out[6 + i] != want[i]) { same = false; }
    }
    HRP_CHECK_EQ(same, true);
}

HRP_TEST(byte_ring_single_thread_stress_keeps_order) {
    // 随机长度来回搬 N 轮，逐字节比对
    hrp::io::ByteRing ring(4096);
    std::mt19937 rng(12345);
    std::uniform_int_distribution<int> len(1, 300);
    std::uint8_t next = 0;
    std::vector<std::uint8_t> pending;
    std::vector<std::uint8_t> out(4096, 0);
    bool ok = true;
    for (int round = 0; round < 2000 && ok; ++round) {
        const std::size_t n = static_cast<std::size_t>(len(rng));
        std::vector<std::uint8_t> src(n);
        for (std::size_t i = 0; i < n; ++i) { src[i] = next++; }
        const std::size_t wrote = ring.write(src.data(), n);
        pending.insert(pending.end(), src.begin(), src.begin() + static_cast<std::ptrdiff_t>(wrote));
        const std::size_t want_read = (pending.size() < 200) ? pending.size() : 200;
        const std::size_t got = ring.read(out.data(), want_read);
        for (std::size_t i = 0; i < got; ++i) {
            if (out[i] != pending[i]) { ok = false; }
        }
        pending.erase(pending.begin(), pending.begin() + static_cast<std::ptrdiff_t>(got));
    }
    HRP_CHECK_EQ(ok, true);
}

HRP_TEST(byte_ring_two_threads_spsc) {
    // 生产者线程 + 消费者线程：消费者收到的字节序列必须是 0,1,2,… 严格递增
    constexpr std::size_t kTotal = 1u << 20;   // 1 MiB
    hrp::io::ByteRing ring(8192);
    std::atomic<bool> prod_done{false};
    std::atomic<std::size_t> produced{0};
    std::atomic<std::size_t> consumed{0};
    std::atomic<bool> order_ok{true};

    std::thread prod([&] {
        std::uint8_t chunk[1024];
        std::size_t sent = 0;
        while (sent < kTotal) {
            const std::size_t n = ((kTotal - sent) < sizeof(chunk)) ? (kTotal - sent) : sizeof(chunk);
            for (std::size_t i = 0; i < n; ++i) {
                chunk[i] = static_cast<std::uint8_t>((sent + i) & 0xFFu);
            }
            const std::size_t w = ring.write(chunk, n);
            sent += w;
            if (w == 0) { std::this_thread::yield(); }
        }
        produced.store(sent);
        prod_done.store(true);
    });

    std::thread cons([&] {
        std::uint8_t chunk[777];
        std::size_t got_total = 0;
        std::uint8_t expect = 0;
        while (got_total < kTotal) {
            const std::size_t r = ring.read(chunk, sizeof(chunk));
            if (r == 0) {
                if (prod_done.load() && ring.available() == 0) { break; }
                std::this_thread::yield();
                continue;
            }
            for (std::size_t i = 0; i < r; ++i) {
                if (chunk[i] != expect) { order_ok.store(false); }
                expect = static_cast<std::uint8_t>(expect + 1);
            }
            got_total += r;
        }
        consumed.store(got_total);
    });

    prod.join();
    cons.join();
    HRP_CHECK_EQ(order_ok.load(), true);
    HRP_CHECK_EQ(produced.load(), kTotal);
    HRP_CHECK_EQ(consumed.load(), kTotal);
}
