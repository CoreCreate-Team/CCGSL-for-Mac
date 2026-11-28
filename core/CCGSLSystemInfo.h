/*
 * CCGSL - CoreCreateGameServerLauncher
 * System information helpers. OS display name, CPU model, architecture and
 * the app's memory footprint, assembled into a plain-text system report.
 */
#pragma once

#include <cstdint>
#include <string>

namespace ccgsl {

// 软件版本号,如 "1.0.0.131"。唯一来源是 CCGSLSystemInfo.cpp 里的
// kCcgslVersion(构建流程自动递增的就是它),这里只做对外暴露,
// 不新增需要同步维护的版本字面量。
std::string appVersion();

// e.g. "Windows 11 26100.xxxx"
std::string osDisplayName();

// Processor name from the registry (ProcessorNameString).
std::string cpuName();

// "x64" / "ARM64" / "x86".
std::string systemArchitecture();

// Working set of the current process in MiB.
uint64_t processMemoryMB();

// Full report, one field per line.
std::string systemReport();

} // namespace ccgsl
