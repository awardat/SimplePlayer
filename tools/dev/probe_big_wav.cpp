#include <hrp/wav_reader.hpp>
#include <cstdio>
#include <string>
int main(int argc, char** argv) {
    if (argc < 2) { return 2; }
    hrp::io::WavReader w;
    std::string err;
    const bool ok = w.open(argv[1], &err);
    std::printf("  open       : %s\n", ok ? "成功" : "失败");
    if (!ok) { std::printf("  原因       : %s\n", err.c_str()); return 1; }
    const hrp::io::WavFormat f = w.format();
    std::printf("  格式       : %u Hz / %u ch / %u 位\n", f.sample_rate, f.channels, f.bits_per_sample);
    std::printf("  frame_count: %llu（期望 575000000 = 2300000000/4）\n",
                static_cast<unsigned long long>(f.frame_count));
    const bool s = w.seek_frame(f.frame_count - 10);
    std::printf("  seek 到尾部: %s\n", s ? "成功" : "失败");
    return 0;
}
