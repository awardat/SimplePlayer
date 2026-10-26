# =============================================================================
# SimplePlayer —— 最小构建
# =============================================================================
# 定位：把文件里的样值逐位送进设备；升频由自研 SRC（M3 主线）完成。
# 这一份 CMakeLists 只做三件事：一个核心静态库、两个工具、一套判据。
#
# 与旧仓库（HRPlayer）的关系：文件是从旧仓库**裁剪搬运**来的（见 docs/交接文档.md），
# 命名空间仍沿用 `hrp::dsp` / `hrp::io` / `hrp::core`，方便两边对照。
#
# 刻意不做的事：不引入 Google Highway（旧仓库证明可以关掉；见 SP_USE_HIGHWAY 注释）、
# 依赖边界（2026-10-26 更新）：DSD/DoP **已实现**、电平表**已实现**（只读）；
# 仍然不引入：SDM 调制、EQ、耳机曲线、滤波器菜单 —— 见 AGENTS.md §1 的"已明确丢弃"清单。
# （原 M3 已取消：HQPlayer 系数不可观察 ⇒ 复刻不可验收；理由见 README §2）。

cmake_minimum_required(VERSION 3.20)
project(SimplePlayer LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
    set(CMAKE_BUILD_TYPE RelWithDebInfo CACHE STRING "" FORCE)
endif()
if(NOT CMAKE_RUNTIME_OUTPUT_DIRECTORY)
    set(CMAKE_RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
endif()

# -----------------------------------------------------------------------------
# 静态链接 GCC 运行时（MinGW）
# -----------------------------------------------------------------------------
# 为什么：不加它时 exe 的动态依赖里有 `libstdc++-6.dll` 与 `libgcc_s_seh-1.dll`
# （实测 `objdump -p build/bin/simpleplayer.exe`）—— 拷到别的机器上会直接起不来。
# 发布包要的是"拷过去就能跑"。
# 位置有讲究：`add_link_options` 只作用于**它之后**定义的目标，所以放在所有
# `add_executable` 之前。
if(MINGW)
    add_link_options(-static)
endif()

# -----------------------------------------------------------------------------
# 零警告标准（照搬旧仓库：本项目不容忍自己代码的警告）
# -----------------------------------------------------------------------------
add_library(sp_warnings INTERFACE)
if(MSVC)
    target_compile_options(sp_warnings INTERFACE /W4 /permissive- /utf-8)
    target_compile_definitions(sp_warnings INTERFACE _CRT_SECURE_NO_WARNINGS UNICODE _UNICODE)
else()
    target_compile_options(sp_warnings INTERFACE -Wall -Wextra -Wpedantic -Wshadow -Wconversion
                                                -Wsign-conversion)
endif()

# -----------------------------------------------------------------------------
# 核心库：DSP（滤波器/重采样/FFT）+ 少量 core + 读取器
# -----------------------------------------------------------------------------
add_library(sp_core STATIC
    # core：线程池（并行 FIR）、CPU 能力探测、MD5（FLAC 校验用）
    src/core/thread_pool.cpp
    src/core/cpu_capabilities.cpp
    src/core/md5.cc
    # dsp：链路骨架
    src/dsp/channel_buffer.cc
    src/dsp/dsp_state.cc
    src/dsp/dsp_graph.cc
    # dsp：滤波器与重采样（M3 主线的主体）
    src/dsp/filter_design.cc
    src/dsp/fir_stage.cc
    src/dsp/fir_kernel_fallback.cc   # 标量内核；启用 Highway 时改编译 fir_kernel.cc
    src/dsp/resampler.cc
    src/dsp/src_stream.cc
    src/dsp/resampler_stage.cc
    src/dsp/fft.cc
    # io：读取器（WAV 自建、FLAC 走 dr_flac）+ 输出（WASAPI 独占）
    src/io/wav_reader.cc
    src/io/wasapi_pcm.cc
    src/io/asio_info.cc
    src/io/src_target.cc
    src/io/wav_writer.cc
    src/io/asio_pcm.cc
    src/player/engine.cc
    third_party/dr_flac_impl.cc
)
target_include_directories(sp_core PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/src/player/include
    src/core/include
    src/dsp/include
    src/io/include
)
# third_party 以 SYSTEM 包含：头文件自身的警告被抑制
target_include_directories(sp_core SYSTEM PUBLIC third_party)
target_link_libraries(sp_core PUBLIC sp_warnings)

if(WIN32)
    # asio_sdk 只有头文件；ASIO 输出（M2）会用到
    target_include_directories(sp_core SYSTEM PRIVATE third_party/asio_sdk)
    target_link_libraries(sp_core PRIVATE ole32 uuid winmm)
endif()

# dr_flac 的实现单元单独抑制警告：只有这一个 TU 放宽，自己的代码维持零警告
set_source_files_properties(third_party/dr_flac_impl.cc PROPERTIES COMPILE_OPTIONS "-w")

# -----------------------------------------------------------------------------
# SP_USE_HIGHWAY（默认 OFF，建议先不做）
#   旧仓库的实测结论：关掉 Highway 是**纯构建选项**（调用方无需条件编译，
#   因为 fir_kernel_fallback.cc 提供完整 API）。开启前先量一遍 DSP 余量。
#   启用方式：把上面的 fir_kernel_fallback.cc 换成 fir_kernel.cc，并加：
#     include(FetchContent)
#     FetchContent_Declare(highway GIT_REPOSITORY https://github.com/google/highway.git
#                          GIT_TAG 1.3.0 GIT_SHALLOW TRUE)
#     FetchContent_MakeAvailable(highway)
#     target_sources(sp_core PRIVATE src/dsp/fir_kernel.cc)
#     target_include_directories(sp_core PRIVATE src/dsp)
#     target_link_libraries(sp_core PRIVATE hwy)
#     target_compile_definitions(sp_core PRIVATE
#         HRP_HAVE_HIGHWAY=1 HWY_TARGET_INCLUDE="fir_kernel.cc")
#   注意 fir_kernel.cc **不能有 include guard**（foreach_target 会重复包含它）。
# -----------------------------------------------------------------------------
option(SP_USE_HIGHWAY "启用 Highway SIMD 后端（默认关闭）" OFF)
if(SP_USE_HIGHWAY)
    message(FATAL_ERROR "SP_USE_HIGHWAY 默认关闭：启用前请按上面的注释改源文件清单并量余量")
endif()

# -----------------------------------------------------------------------------
# 工具
# -----------------------------------------------------------------------------
# 校验器：位精确/失真判据（旧仓库的 hrp-null 原样搬来）
add_executable(sp-null tools/null/main.cpp)
target_link_libraries(sp-null PRIVATE sp_core)

# 滤波器设计/测量（旧仓库的 hrp-design 原样搬来）：设计好的滤波器要有实测指标
add_executable(sp-design tools/design/main.cpp)
# 离线重采样器（M3 的判据素材来源；只用库里的读侧 + SRC + 量化，不碰播放路径）
add_executable(sp-resample tools/resample/main.cpp)
target_link_libraries(sp-design PRIVATE sp_core)
target_link_libraries(sp-resample PRIVATE sp_core)

# 播放器（M1）：WAV 读取 → WASAPI 独占协商 → 直推（不做升频）
add_executable(simpleplayer tools/player/main.cpp)
target_link_libraries(simpleplayer PRIVATE sp_core)

# -----------------------------------------------------------------------------
# 判据
# -----------------------------------------------------------------------------
enable_testing()
add_executable(sp-engine-play tools/engine-play/main.cpp)
# Engine 接真设备的诊断工具（控制台）：打印每步结果与统计
target_link_libraries(sp-engine-play PRIVATE sp_core)

add_executable(sp-gui WIN32 tools/gui/main.cpp)
# 图标（Windows 资源）：tools/gui/sp-icon.ico 由 sp-icon.svg 的几何生成
if(WIN32)
    enable_language(RC)
    target_sources(sp-gui PRIVATE tools/gui/sp-gui.rc)
endif()
target_link_libraries(sp-gui PRIVATE sp_core comctl32 gdi32 user32)
# wWinMain 需要 -municode（MinGW）
if(MINGW)
    target_link_options(sp-gui PRIVATE -municode)
endif()
add_executable(sp-tests
    tests/test_main.cpp
    tests/test_filter_design.cpp
    tests/test_fir_kernel.cpp
    tests/test_resampler.cpp
    tests/test_wav_reader.cpp
    tests/test_pcm_format.cpp
    tests/test_true_peak.cpp
    tests/test_analysis.cpp
    tests/test_fft.cpp
    tests/test_console.cpp
    tests/test_file_offset.cpp
    tests/test_dsp_chain.cpp
    tests/test_resampler_contract.cpp
    tests/test_md5.cpp
    tests/test_bounded_call.cpp
    tests/test_src_target.cpp
    tests/test_src_stream.cpp
    tests/test_wav_writer.cpp
    tests/test_dsf_reader.cpp
    tests/test_asio_types.cpp
    tests/test_dsd_carriers.cpp
    tests/test_dop_pack.cpp
    tests/test_dop_stream.cpp
    tests/test_dop_reference.cpp
    tests/test_gain_stage.cpp
    tests/test_pause_gate.cpp
    tests/test_player_source.cpp
    tests/test_report.cpp
    tests/test_playlist_scan.cpp
    tests/test_transport.cpp
    tests/test_engine.cpp
    tests/test_state_store.cpp
    tests/test_level_meter.cpp
    tests/test_playlist_source.cpp
    tests/test_dsd_carrier_report.cpp
    tests/test_media_naming.cpp
    tests/test_tags.cpp
    tests/test_dsd_native.cpp
    tests/test_dsf_dop_reader.cpp
    tests/test_byte_ring.cpp
    tests/test_flac_reader.cpp
    tests/test_asio_info.cpp
)
target_link_libraries(sp-tests PRIVATE sp_core)
# 入库夹具目录：用**编译期绝对路径**（ctest 的工作目录是 build/，手动运行是调用者所在目录）
target_compile_definitions(sp-tests PRIVATE SP_FIXTURE_DIR="${CMAKE_SOURCE_DIR}/tests/fixtures")

# -----------------------------------------------------------------------------
# 用例数下限（S5）：判据被"悄悄删减"时 ctest 必须失败。
#
# 为什么需要：判据的全部价值在于"它还在跑"。以前发生过判据被注释吞掉（`minimum_phase` 那条），
# 于是断言永不执行、而输出依旧"全绿"。把用例数写进 ctest 的通过条件后，**只要判据集合变了**
# 就会失败 —— 那正是应该有人解释一下的时刻。
#
# 加/删用例后请同步这个数字（一次有意的改动，而不是无声的漂移）。
# ★ 版本号只有一个来源（2026-10-26 审核 C12）★
#   以前 `--version` 与横幅里写死 "v0.4"，包已经是 v0.8 —— 二进制自报的版本
#   无法用来确认身份。现在统一从构建系统注入：
#   包名带时间戳（v0.8-20261026-1652），二进制只报 vX.Y（用户口径：两段版本号）。
set(SP_VERSION_MAJOR 0)
set(SP_VERSION_MINOR 8)
target_compile_definitions(simpleplayer PRIVATE
    "SP_VERSION_STR=\"v${SP_VERSION_MAJOR}.${SP_VERSION_MINOR}\"")

set(SP_TEST_CASE_COUNT 231)
add_test(NAME sp-tests COMMAND sp-tests)
set_tests_properties(sp-tests PROPERTIES
    PASS_REGULAR_EXPRESSION "用例 ${SP_TEST_CASE_COUNT} 个，失败 0 个")
