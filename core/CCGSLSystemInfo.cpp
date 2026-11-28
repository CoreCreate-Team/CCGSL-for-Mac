#include "pch.h"
#include "CCGSLSystemInfo.h"

#include "CCGSLCommon.h"

#include <psapi.h>

#include <cstdio>

namespace ccgsl {

namespace {

constexpr auto kCcgslVersion = "1.0.0.139";
constexpr auto kWinAppSdkVersion = "1.8";

} // namespace

std::string appVersion()
{
    return kCcgslVersion;
}

std::string osDisplayName()
{
    RTL_OSVERSIONINFOW oi{};
    oi.dwOSVersionInfoSize = sizeof(oi);
    const HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
    if (!ntdll) {
        return "Windows";
    }
    using RtlGetVersionFn = LONG(NTAPI*)(PRTL_OSVERSIONINFOW);
    const auto fn = reinterpret_cast<RtlGetVersionFn>(GetProcAddress(ntdll, "RtlGetVersion"));
    if (!fn || fn(&oi) != 0) {
        return "Windows";
    }
    // "Windows 11 <build>" when the build >= 22000, else "Windows 10".
    const char* flavor = oi.dwBuildNumber >= 22000 ? "Windows 11" : "Windows 10";
    return std::string(flavor) + " " + std::to_string(oi.dwBuildNumber);
}

std::string cpuName()
{
    HKEY key = nullptr;
    if (RegOpenKeyExW(HKEY_LOCAL_MACHINE,
                      L"HARDWARE\\DESCRIPTION\\System\\CentralProcessor\\0",
                      0, KEY_READ, &key) != ERROR_SUCCESS) {
        return std::string();
    }
    wchar_t buf[256] = {};
    DWORD size = sizeof(buf);
    const LONG rc = RegQueryValueExW(key, L"ProcessorNameString", nullptr, nullptr,
                                     reinterpret_cast<LPBYTE>(buf), &size);
    RegCloseKey(key);
    if (rc != ERROR_SUCCESS) {
        return std::string();
    }
    std::string name = wideToUtf8(buf);
    // Trim trailing spaces from the registry value.
    while (!name.empty() && (name.back() == ' ' || name.back() == '\t')) {
        name.pop_back();
    }
    return name;
}

std::string systemArchitecture()
{
    SYSTEM_INFO si{};
    GetNativeSystemInfo(&si);
    switch (si.wProcessorArchitecture) {
    case PROCESSOR_ARCHITECTURE_AMD64: return "x64";
    case PROCESSOR_ARCHITECTURE_ARM64: return "ARM64";
    case PROCESSOR_ARCHITECTURE_INTEL: return "x86";
    case PROCESSOR_ARCHITECTURE_ARM:   return "ARM";
    default:                           return "Unknown";
    }
}

uint64_t processMemoryMB()
{
    PROCESS_MEMORY_COUNTERS pmc{};
    if (!GetProcessMemoryInfo(GetCurrentProcess(), &pmc, sizeof(pmc))) {
        return 0;
    }
    return static_cast<uint64_t>(pmc.WorkingSetSize) / (1024 * 1024);
}

std::string systemReport()
{
    std::string report;
    report += "CCGSL 版本: " + std::string(kCcgslVersion) + "\n";
    report += "C++ 版本: C++20 (MSVC)\n";
    report += "Windows App SDK 版本: " + std::string(kWinAppSdkVersion) + "\n";
    report += "操作系统: " + osDisplayName() + "\n";
    const std::string cpu = cpuName();
    report += "CPU: " + (cpu.empty() ? std::string("Unknown") : cpu) + "\n";
    report += "架构: " + systemArchitecture() + "\n";
    report += "内存占用: " + std::to_string(processMemoryMB()) + " MB";
    return report;
}

} // namespace ccgsl
