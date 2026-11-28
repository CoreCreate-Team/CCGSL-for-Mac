// [macOS] 平台实现 —— 替代 core/CCGSLSystemInfo.cpp(那份用 RTL_OSVERSIONINFOW + ntdll.dll 取 Windows
// 版本号、读注册表拿 CPU 与内存;在 macOS 上硬造一套假 Windows API 只会让数据全是假的)。
// 函数签名与 core/CCGSLSystemInfo.h 完全一致,core 其它文件一行都不用改(链接时用这份实现)。
#include "core/CCGSLSystemInfo.h"

#include "core/CCGSLVersionGenerated.h"

#include <mach/mach.h>
#include <sys/sysctl.h>
#include <sys/types.h>

#include <cstdio>
#include <cstring>
#include <string>

namespace {

std::string sysctlString(const char* name)
{
    size_t len = 0;
    if (::sysctlbyname(name, nullptr, &len, nullptr, 0) != 0 || len == 0) {
        return std::string();
    }
    std::string value(len, '\0');
    if (::sysctlbyname(name, value.data(), &len, nullptr, 0) != 0) {
        return std::string();
    }
    while (!value.empty() && value.back() == '\0') {
        value.pop_back();
    }
    return value;
}

long long sysctlInt(const char* name)
{
    long long value = 0;
    size_t len = sizeof(value);
    if (::sysctlbyname(name, &value, &len, nullptr, 0) != 0) {
        return 0;
    }
    return value;
}

}  // namespace

namespace ccgsl {

// 版本号唯一来源仍是 core/CCGSLVersionGenerated.h(构建脚本自动递增的那份),
// 这里只做转发 —— 不新增第二处版本字面量。
std::string appVersion()
{
    return CCGSL_VERSION_TEXT;
}

// 例:"macOS 26.6.2 (25G86)"
std::string osDisplayName()
{
    const std::string product = sysctlString("kern.osproductversion");
    const std::string build = sysctlString("kern.osversion");
    std::string out = "macOS";
    if (!product.empty()) {
        out += " " + product;
    }
    if (!build.empty()) {
        out += " (" + build + ")";
    }
    return out;
}

// Apple Silicon 上 machdep.cpu.brand_string 往往是空的,退回 hw.model(如 Mac15,3)。
std::string cpuName()
{
    std::string brand = sysctlString("machdep.cpu.brand_string");
    if (!brand.empty()) {
        return brand;
    }
    const std::string model = sysctlString("hw.model");
    const char* arch =
#if defined(__arm64__) || defined(__aarch64__)
        "Apple Silicon";
#else
        "Intel";
#endif
    return model.empty() ? std::string(arch) : (std::string(arch) + " (" + model + ")");
}

std::string systemArchitecture()
{
#if defined(__arm64__) || defined(__aarch64__)
    return "arm64";
#elif defined(__x86_64__)
    return "x86_64";
#else
    return "unknown";
#endif
}

// 常驻内存(MiB)。对应 Windows 的"工作集"。
uint64_t processMemoryMB()
{
    mach_task_basic_info_data_t info{};
    mach_msg_type_number_t count = MACH_TASK_BASIC_INFO_COUNT;
    if (::task_info(mach_task_self(), MACH_TASK_BASIC_INFO,
                    reinterpret_cast<task_info_t>(&info), &count)
        != KERN_SUCCESS) {
        return 0;
    }
    return static_cast<uint64_t>(info.resident_size / (1024ULL * 1024ULL));
}

std::string systemReport()
{
    std::string report;
    report += "CCGSL 版本: " + appVersion() + "\n";
    report += "操作系统: " + osDisplayName() + "\n";
    report += "架构: " + systemArchitecture() + "\n";
    report += "处理器: " + cpuName() + "\n";
    char buf[64] = {};
    std::snprintf(buf, sizeof(buf), "%llu MiB", static_cast<unsigned long long>(processMemoryMB()));
    report += "本进程内存: " + std::string(buf) + "\n";
    const long long cores = sysctlInt("hw.ncpu");
    if (cores > 0) {
        report += "CPU 核心: " + std::to_string(cores) + "\n";
    }
    const long long memBytes = sysctlInt("hw.memsize");
    if (memBytes > 0) {
        std::snprintf(buf, sizeof(buf), "%.1f GiB",
                      static_cast<double>(memBytes) / (1024.0 * 1024.0 * 1024.0));
        report += "物理内存: " + std::string(buf) + "\n";
    }
    return report;
}

}  // namespace ccgsl
