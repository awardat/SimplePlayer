// sp-gui 的资源 ID：**唯一一份**，被 sp-gui.rc 与 main.cpp 同时包含。
// 为什么单独一个头：.rc 里写成裸标识符 `IDI_APP_ICON ICON "..."` 时，windres 会把它当成
// **字符串**资源名，代码里就得用 L"IDI_APP_ICON" 去 LoadImage —— 一旦改名，两边不会一起报错。
// 用数值 + 共享头，改错了是编译/链接期就发现的事。
#pragma once

#define IDI_APP_ICON 101
