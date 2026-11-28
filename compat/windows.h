/*
 * CCGSL for macOS —— <windows.h> 的替身(macOS 上没有 windows.h,
 * 靠 -Icompat 让 core/ 里那句 `#include <windows.h>` 解析到这里,core 源码不改)。
 *
 * 只放**类型与纯工具函数**(见 win_compat.h);进程、管道、注册表、PDH、MiniDump
 * 一律不在这里假装存在 —— 它们由 platform/mac 下的真实实现替代,假装存在只会埋下
 * "编过了但跑不对"的坑。
 */
#pragma once

#include "win_compat.h"
