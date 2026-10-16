// dr_flac 的实现单元。
//
// 为什么单独成一个文件：dr_flac 有 1.2 万行，用我们自己的
// -Wall -Wextra -Wpedantic -Wconversion -Wsign-conversion -Wshadow 编译必然产生警告，
// 而"零警告"是本项目维持的标准。把实现隔离在这一个 TU 里，只对它加 -w
//（见 CMakeLists 的 set_source_files_properties），其余代码不受影响。
//
// 头文件侧通过 target_include_directories(... SYSTEM ...) 包含，
// 因此包含 dr_flac.h 的其他 TU 也不会收到它的警告。
#define DR_FLAC_IMPLEMENTATION
#include "dr_flac.h"
