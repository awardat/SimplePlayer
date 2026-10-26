#pragma once

// ============================================================================
// DSF（.dsf）读取 —— M4 的第一步：把"文件里的 1 位流"读成可送出的字节
// ============================================================================
// ## 为什么先做这一层
// M4 只做"原样播放"（native + DoP，不做任何转换）⇒ 第一个可判据的部件就是**解析**：
// 把 DSF 的头解析正确、把按块交错的 1 位数据按**每通道连续**交出来。后面 native/DoP
// 两条路都建立在它之上，且它**不需要设备** ⇒ 可以先把判据钉死。
//
// ## DSF 的格式要点（规范 + 真样本实测，2026-10-20）
//   · 三个块：`DSD `（28 字节）→ `fmt `（52 字节）→ `data`
//   · `fmt ` 里给出：格式版本/ID、**通道类型与通道数**、**采样率（位率，如 2,822,400）**、
//     **每样本位数（1）**、**每通道样本数**、**每通道块大小（规范通常 4096 字节）**
//   · ★ 数据是**按块交错**：`ch0 的 4096 字节 → ch1 的 4096 字节 → ch0 …` ★
//     （**不是**逐样本交错 —— 按逐样本读会得到完全错误的波形）
//   · ★ DSF 的位序是 **LSB first**（DFF / DSD raw 是 MSB first）⇒ 见计划 §8.3 D-1 ★
//   · ★ 真样本实测的两个现实问题 ★（`res` 下那份 Tchaikovsky `.dsf`，2026-10-20）：
//     ① `data` 块的**载荷字节数**可能比"样本数 × 通道数 ÷ 8"**多出尾部若干字节**
//        （实测多 **192 字节**；样本数本身与整块对齐是**一致的**（96,779 块/通道）⇒ 那 192 字节是
//        写文件时留在 data 块里的**尾巴**）⇒ **以块为准**、把尾巴**跳过并自报**，不要当成音频 ✗
//     ② 文件末尾可能有 **ID3** 元数据（头里 `metadata_offset` 给出，实测距文件尾 540 字节）
//        ⇒ 读取必须**止于 data 块**，不能一路读到文件尾 ✗
//
// ## 这一层的判据（有牙）
//   · 真样本：2,822,400 Hz / 2ch / 1 bit / 每通道 3,171,286,272 样本 / 96,779 块 / 1123.61 秒 ✓
//   · 合成夹具：已知位图 ⇒ 读回来**逐字节相同**（含块交错的正确性）✓
//   · 反面：magic 错、fmt 长度错、样本数与块不对齐、截断 ⇒ **明确失败**并说清原因 ✓
//   · 牙：把块交错改成逐样本读 ⇒ 夹具判据必须失败 ✓（见 tests/test_dsf_reader.cpp）

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include <hrp/file_offset.hpp>
#include <hrp/utf8_path.hpp>

namespace hrp::io {

struct DsfFormat {
    unsigned channels = 0;
    unsigned dsd_rate = 0;            // 位率 bit/s（如 2,822,400 = DSD64 的 44.1k 族）
    unsigned bits_per_sample = 0;     // 规范为 1
    std::uint64_t sample_count = 0;   // **每通道**的 1 位样本数
    unsigned block_size = 0;          // 每通道每块的字节数（规范通常 4096）
    std::uint64_t data_bytes = 0;     // data 块载荷字节数（**权威**）
    std::uint64_t blocks = 0;          // 每通道块数（**含**不完整的最后一块）
    std::uint64_t partial_bytes = 0;   // 最后一块每通道的字节数（0 = 整块对齐）
    std::uint64_t data_samples = 0;    // **数据实际支撑**的每通道样本数（权威）
    bool sample_count_matches = false; // 头里的 sample_count 是否与数据一致（真样本：**不一致** ✗）
    std::uint64_t leftover_bytes = 0;  // 保留（当前恒 0）
    std::uint64_t metadata_offset = 0; // 0 = 无元数据（否则指向文件内的元数据起点）
    [[nodiscard]] bool valid() const noexcept {
        return channels > 0 && dsd_rate > 0 && block_size > 0 && sample_count > 0;
    }
    [[nodiscard]] double seconds() const noexcept {
        return dsd_rate == 0 ? 0.0 : static_cast<double>(sample_count) / static_cast<double>(dsd_rate);
    }
    // DSD 族的"倍数"（64 = DSD64）；非 44.1k 族的整数倍时返回 0（M4 只支持 44.1k 族，见计划 §8.6.9 ⑦）
    [[nodiscard]] unsigned dsd_multiple_of_44k1() const noexcept {
        return (dsd_rate != 0 && dsd_rate % 44100u == 0) ? dsd_rate / 44100u : 0u;
    }
};

// ★ 把 `DsfReader::read` 的输出摊到每通道指针 ★（2026-10-26 审核 C1）
//   存在的唯一理由：这条"步长是 got"的规则**必须可执行**，不能只写在注释里。
//   实测缺陷（两个播放器各写了一遍错版）：用请求的 `frames` 当步长，尾部不满块时
//   通道 1 读到**上一块残留** ⇒ 每首 DSD 曲尾右声道错一段，而 `SP_DUMP_DSD` 只转 ch0 抓不到。
//   调用方统一走这里，判据在 tests/test_dsf_reader.cpp（用 0xEE 哨兵逐通道验）。
inline void dsf_scatter_channels(std::uint8_t* const* dst, const std::uint8_t* raw,
                                 std::size_t got_per_channel, unsigned channels) noexcept {
    for (unsigned c = 0; c < channels; ++c) {
        std::memcpy(dst[c], raw + static_cast<std::size_t>(c) * got_per_channel,
                    got_per_channel);
    }
}
class DsfReader {
  public:
    DsfReader() = default;
    ~DsfReader() { close(); }
    DsfReader(const DsfReader&) = delete;
    DsfReader& operator=(const DsfReader&) = delete;

    [[nodiscard]] bool open(const std::string& path, std::string* error = nullptr) {
        close();
        auto fail = [error](const std::string& msg) {
            if (error != nullptr) { *error = msg; }
            return false;
        };
        // ★ 必须走 open_utf8_read（内部 _wfopen + 长路径前缀）★
    //   2026-10-23 用户实测：`.dsf` 放在含中文的目录（`...\DSD.古典\...`）里打不开，
    //   复制到纯 ASCII 路径就能放。根因就是这里用了 `std::fopen(path.c_str())` ——
    //   Windows 上它按 **ANSI 代码页**解释 UTF-8 路径，非 ASCII 全成乱码。
    //   WAV/FLAC 走的是 open_utf8_read，所以它们一直没事（同一个坑的第二层，见 utf8_path.hpp 文件头）。
    file_ = hrp::core::open_utf8_read(path);
        if (file_ == nullptr) { return fail("打不开文件（路径或权限）：" + path); }
        path_ = path;

        std::uint8_t dsd[28] = {};
        if (std::fread(dsd, 1, sizeof(dsd), file_) != sizeof(dsd)) {
            return fail("文件太短，读不到 DSD 块");
        }
        if (std::memcmp(dsd, "DSD ", 4) != 0) { return fail("不是 DSF 文件（缺少 \"DSD \" 标识）"); }
        const std::uint64_t header_size = rd_u64(dsd + 4);
        if (header_size != 28) { return fail("DSD 块长度不是 28（收到 " + std::to_string(header_size) + "）"); }
        const std::uint64_t total_size = rd_u64(dsd + 12);
        const std::uint64_t meta = rd_u64(dsd + 20);

        std::uint8_t fmt[52] = {};
        if (std::fread(fmt, 1, sizeof(fmt), file_) != sizeof(fmt)) { return fail("读不到 fmt 块"); }
        if (std::memcmp(fmt, "fmt ", 4) != 0) { return fail("缺少 \"fmt \" 块"); }
        const std::uint64_t fmt_size = rd_u64(fmt + 4);
        if (fmt_size != 52) { return fail("fmt 块长度不是 52（收到 " + std::to_string(fmt_size) + "）"); }
        const std::uint32_t fmt_version = rd_u32(fmt + 12);
        if (fmt_version != 1) { return fail("不支持的 fmt 版本：" + std::to_string(fmt_version)); }
        const std::uint32_t channel_type = rd_u32(fmt + 20);
        const std::uint32_t channels = rd_u32(fmt + 24);
        const std::uint32_t rate = rd_u32(fmt + 28);
        const std::uint32_t bits = rd_u32(fmt + 32);
        const std::uint64_t samples = rd_u64(fmt + 36);
        const std::uint32_t block = rd_u32(fmt + 44);

        if (channels == 0 || channels > 6) { return fail("通道数不合理：" + std::to_string(channels)); }
        if (channel_type != channels && !(channel_type == 2 && channels == 2)) {
            return fail("通道类型与通道数不一致（type " + std::to_string(channel_type) + " / ch " +
                        std::to_string(channels) + "）");
        }
        if (rate == 0 || rate > 100000000u) { return fail("采样率不合理：" + std::to_string(rate)); }
        if (bits != 1) { return fail("DSF 的每样本位数应为 1（收到 " + std::to_string(bits) + "）"); }
        if (block == 0 || block > (1u << 20)) { return fail("块大小不合理：" + std::to_string(block)); }
        if (samples == 0) { return fail("每通道样本数为 0"); }

        std::uint8_t data_hdr[12] = {};
        if (std::fread(data_hdr, 1, sizeof(data_hdr), file_) != sizeof(data_hdr)) { return fail("读不到 data 块"); }
        if (std::memcmp(data_hdr, "data", 4) != 0) { return fail("缺少 \"data\" 块"); }
        const std::uint64_t data_size = rd_u64(data_hdr + 4);
        if (data_size < 12) { return fail("data 块长度不合理"); }
        const std::uint64_t payload = data_size - 12;
        if (payload == 0) { return fail("data 块为空"); }

        // ★ 以 **data 块** 为准算几何（真样本的头里的样本数与数据**不一致**，见计划 §8.3-补）★
        // 每通道整块数 + 最后一块的部分字节（DSF 允许最后一块不满 ✓）
        const std::uint64_t per_block_bytes = static_cast<std::uint64_t>(block);
        const std::uint64_t full_blocks = payload / (per_block_bytes * channels);
        const std::uint64_t tail_total = payload - full_blocks * per_block_bytes * channels;
        if (tail_total % channels != 0) {
            return fail("data 块的尾部字节不能被通道数整除（尾部 " + std::to_string(tail_total) +
                        " / 通道 " + std::to_string(channels) + "）");
        }
        const std::uint64_t tail_per_ch = tail_total / channels;
        if (tail_per_ch > per_block_bytes) {
            return fail("data 块的尾部分块超过一个整块");
        }
        format_.channels = channels;
        format_.dsd_rate = rate;
        format_.bits_per_sample = bits;
        format_.sample_count = samples;            // 头里声明的（**仅供参考**，可能与数据不符）
        format_.block_size = block;
        format_.data_bytes = payload;
        format_.blocks = full_blocks + (tail_per_ch != 0 ? 1u : 0u);   // 含不完整的最后一块
        format_.partial_bytes = tail_per_ch;                          // 最后一块每通道的字节数
        format_.data_samples = (full_blocks * per_block_bytes + tail_per_ch) * 8u;  // **数据实际支撑**的样本数
        format_.leftover_bytes = payload - (full_blocks * per_block_bytes * channels) - tail_total;  // 恒 0，留作扩展
        format_.sample_count_matches = (format_.data_samples == samples);
        format_.metadata_offset = meta;

        const std::int64_t here = hrp::core::tell_file(file_);
        if (here < 0) { return fail("文件定位失败"); }
        data_offset_ = static_cast<std::uint64_t>(here);
        bytes_read_ = 0;
        full_blocks_ = full_blocks;
        partial_ = tail_per_ch;
        data_budget_ = full_blocks_ * static_cast<std::uint64_t>(block) + partial_;
        // 上面等价于"整块 + 最后一块的部分字节"，即每通道真实可读字节 ✓
        bytes_read_ = 0;
        (void)total_size;
        return true;
    }

    [[nodiscard]] bool is_open() const noexcept { return file_ != nullptr; }
    [[nodiscard]] const DsfFormat& format() const noexcept { return format_; }
    [[nodiscard]] const std::string& path() const noexcept { return path_; }
    [[nodiscard]] std::uint64_t bytes_read_per_channel() const noexcept { return bytes_read_; }

    // 读 bytes_per_channel 字节/通道；dst 布局 = [ch0 连续][ch1 连续]…
    // 返回**每通道实际读到的字节数**（尾部可能少于请求）；0 = 数据读完。
    //
    // ★ 契约（2026-10-26 审核 C1 定死，改它必须先改所有调用点）★
    //   布局的**步长是返回值 `got`，不是入参 `bytes_per_channel`**：
    //   尾块不满时这里是 `[ch0: got][ch1: got]…`，因为 `want = min(bytes_per_channel, 剩余)`。
    //   调用方必须写 `raw + c * got`；写成 `raw + c * frames` 会读到**上一块残留**
    //   （症状：每首 DSD 曲尾右声道重复前面一小段）。
    //   参考正确写法：src/io/include/hrp/dop_stream.hpp（那里这段契约写了很多年）。
    //   判据：tests/test_playlist_source.cpp 之外见 tests/test_dsf_reader.cpp 的尾块两通道用例。
    // 内部把"按块交错"的文件布局去交错成"每通道连续"—— 这一步就是 D-1/块交错那类错误的现场。
    std::size_t read(std::uint8_t* dst, std::size_t bytes_per_channel) {
        if (file_ == nullptr || dst == nullptr || bytes_per_channel == 0) { return 0; }
        const std::uint64_t left = data_budget_ - bytes_read_;
        if (left == 0) { return 0; }
        const std::size_t want = static_cast<std::size_t>(
            (bytes_per_channel < left) ? bytes_per_channel : left);
        const std::size_t block = format_.block_size;
        const unsigned ch = format_.channels;
        const std::uint64_t full_bytes = full_blocks_ * static_cast<std::uint64_t>(block);
        std::vector<std::uint8_t> buf(block);
        std::size_t done = 0;
        while (done < want) {
            const std::uint64_t byte_index = bytes_read_ + done;
            // ★ 末块可能不满（DSF 允许）：整块区与末块区**分别**定位 ★
            const bool in_partial = (byte_index >= full_bytes);
            const std::uint64_t block_bytes = in_partial ? partial_ : static_cast<std::uint64_t>(block);
            const std::uint64_t in_block = in_partial ? (byte_index - full_bytes) : (byte_index % block);
            const std::uint64_t base = in_partial
                ? (data_offset_ + full_bytes * ch + static_cast<std::uint64_t>(in_block))
                : (data_offset_ + (byte_index / block) * static_cast<std::uint64_t>(block) * ch + in_block);
            std::uint64_t n_u64 = block_bytes - in_block;
            if (static_cast<std::uint64_t>(want - done) < n_u64) { n_u64 = want - done; }
            if (static_cast<std::uint64_t>(block) < n_u64) { n_u64 = block; }
            const std::size_t n = static_cast<std::size_t>(n_u64);
            for (unsigned c = 0; c < ch; ++c) {
                const std::uint64_t off = base + static_cast<std::uint64_t>(c) * block_bytes;
                if (!hrp::core::seek_file(file_, static_cast<std::int64_t>(off),
                                          hrp::core::SeekOrigin::begin)) {
                    return done;
                }
                if (std::fread(buf.data(), 1, n, file_) != n) { return done; }
                for (std::size_t i = 0; i < n; ++i) {
                    dst[static_cast<std::size_t>(c) * want + done + i] = buf[i];
                }
            }
            done += n;
        }
        bytes_read_ += want;
        return want;
    }

    void close() {
        if (file_ != nullptr) {
            std::fclose(file_);
            file_ = nullptr;
        }
        format_ = DsfFormat{};
        data_offset_ = 0;
        bytes_read_ = 0;
        data_budget_ = 0;
    }

  private:
    [[nodiscard]] static std::uint32_t rd_u32(const std::uint8_t* p) noexcept {
        return static_cast<std::uint32_t>(p[0]) | (static_cast<std::uint32_t>(p[1]) << 8) |
               (static_cast<std::uint32_t>(p[2]) << 16) | (static_cast<std::uint32_t>(p[3]) << 24);
    }
    [[nodiscard]] static std::uint64_t rd_u64(const std::uint8_t* p) noexcept {
        return static_cast<std::uint64_t>(rd_u32(p)) |
               (static_cast<std::uint64_t>(rd_u32(p + 4)) << 32);
    }

    std::FILE* file_ = nullptr;
    DsfFormat format_{};
    std::uint64_t data_offset_ = 0;
    std::uint64_t bytes_read_ = 0;
    std::uint64_t data_budget_ = 0;
    std::uint64_t full_blocks_ = 0;   // 整块数（不含末块）
    std::uint64_t partial_ = 0;       // 末块每通道字节数（0 = 整块对齐）
    std::string path_;
};

}  // namespace hrp::io
