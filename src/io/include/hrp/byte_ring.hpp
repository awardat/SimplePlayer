#pragma once

// ============================================================================
// 无锁 SPSC（单生产者 / 单消费者）字节环形缓冲 —— native DSD 送流的搬运件
// ============================================================================
// ## 为什么需要它
// native DSD 的 ASIO 回调（`bufferSwitch`）必须**只做内存拷贝**（M1-f 纪律）⇒ 文件解码不能进回调。
// 所以需要一个"生产者线程填、回调线程取"的字节队列；而 DoP 那条路用的是 `ChannelBuffer`（double），
// **不能复用** ✗ ⇒ 单独一个**字节**环形缓冲。
//
// ## 设计取舍
//   · **SPSC**（只有一个生产者、一个消费者）⇒ 用两个 `atomic<size_t>` 游标就够，**不需要锁** ✓
//   · 容量固定（构造时给），**不分配内存**；生产者满则少写、消费者空则少读（由调用方按节奏重试）
//   · `read`/`write` 都是"能搬多少搬多少"，返回实际字节数；**支持环绕**
//
// ## 判据（tests/test_byte_ring.cpp）
//   · 基本读写、空/满、部分读写
//   · **环绕**（写-读-写跨越缓冲区末尾）
//   · 单线程压力：随机长度来回搬 N 轮，数据必须**逐字节不乱**
//   · **双线程**：生产者/消费者各一个线程，累积比对（用 SPSC 的正确性语义）

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <vector>

namespace hrp::io {

class ByteRing {
  public:
    explicit ByteRing(std::size_t capacity)
        : buf_((capacity == 0) ? 1 : capacity), cap_((capacity == 0) ? 1 : capacity) {}

    [[nodiscard]] std::size_t capacity() const noexcept { return cap_; }
    [[nodiscard]] std::size_t available() const noexcept {
        const std::size_t w = write_pos_.load(std::memory_order_acquire);
        const std::size_t r = read_pos_.load(std::memory_order_acquire);
        return (w >= r) ? (w - r) : (cap_ - r + w);
    }
    [[nodiscard]] std::size_t space() const noexcept { return cap_ - 1 - available(); }

    // 生产者调用：写入至多 n 字节，返回实际写入
    std::size_t write(const std::uint8_t* src, std::size_t n) {
        if (src == nullptr || n == 0) { return 0; }
        const std::size_t w = write_pos_.load(std::memory_order_relaxed);
        const std::size_t r = read_pos_.load(std::memory_order_acquire);
        const std::size_t free_bytes = cap_ - 1 - ((w >= r) ? (w - r) : (cap_ - r + w));
        const std::size_t take = (n < free_bytes) ? n : free_bytes;
        if (take == 0) { return 0; }
        const std::size_t first = (cap_ - w < take) ? (cap_ - w) : take;
        std::memcpy(buf_.data() + w, src, first);
        if (take > first) {
            std::memcpy(buf_.data(), src + first, take - first);
        }
        write_pos_.store((w + take) % cap_, std::memory_order_release);
        return take;
    }

    // 消费者调用：读出至多 n 字节，返回实际读出
    std::size_t read(std::uint8_t* dst, std::size_t n) {
        if (dst == nullptr || n == 0) { return 0; }
        const std::size_t r = read_pos_.load(std::memory_order_relaxed);
        const std::size_t w = write_pos_.load(std::memory_order_acquire);
        const std::size_t have = (w >= r) ? (w - r) : (cap_ - r + w);
        const std::size_t take = (n < have) ? n : have;
        if (take == 0) { return 0; }
        const std::size_t first = (cap_ - r < take) ? (cap_ - r) : take;
        std::memcpy(dst, buf_.data() + r, first);
        if (take > first) {
            std::memcpy(dst + first, buf_.data(), take - first);
        }
        read_pos_.store((r + take) % cap_, std::memory_order_release);
        return take;
    }

    void reset() noexcept {
        write_pos_.store(0, std::memory_order_release);
        read_pos_.store(0, std::memory_order_release);
    }

  private:
    std::vector<std::uint8_t> buf_;
    std::size_t cap_ = 1;
    std::atomic<std::size_t> write_pos_{0};
    std::atomic<std::size_t> read_pos_{0};
};

}  // namespace hrp::io
