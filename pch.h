/*
 * CCGSL for macOS —— 预编译头。
 *
 * 对应 Windows 端的 pch.h:那边有 34 个 include、其中 25 个是 WinRT 头
 * (winrt/Microsoft.UI.*),macOS 上不存在。这里只提供:
 *   1) 标准库(core 里大量使用)
 *   2) compat/win_compat.h —— Win32 最小兼容壳(类型 + 6 个工具函数)
 *
 * 因此:**需要 winrt 类型的 core 文件在 macOS 上编不过,这是预期的** ——
 * 它们属于待移植的 Tier C(ConPTY / 注册表 / PDH / MiniDump 等),移植时改成
 * platform/mac 下的实现,而不是在 pch 里假装 winrt 存在。
 */
#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <sstream>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

#include "compat/win_compat.h"
