/*
 * CCGSL for macOS —— <psapi.h>(进程状态 API)的替身:进程内存占用。
 * macOS 用 task_info(MACH_TASK_BASIC_INFO)取常驻内存(Win32"工作集"的对应物)。
 */
#pragma once

#include "win_compat.h"

#include <mach/mach.h>

struct PROCESS_MEMORY_COUNTERS {
    DWORD cb = sizeof(PROCESS_MEMORY_COUNTERS);
    DWORD PeakWorkingSetSize = 0;
    DWORD WorkingSetSize = 0;
    DWORD PagefileUsage = 0;
};

inline BOOL GetProcessMemoryInfo(void* /*process*/, PROCESS_MEMORY_COUNTERS* out, DWORD size)
{
    if (out == nullptr || size < sizeof(PROCESS_MEMORY_COUNTERS)) {
        return FALSE;
    }
    mach_task_basic_info_data_t info{};
    mach_msg_type_number_t count = MACH_TASK_BASIC_INFO_COUNT;
    if (task_info(mach_task_self(), MACH_TASK_BASIC_INFO, reinterpret_cast<task_info_t>(&info),
                  &count) != KERN_SUCCESS) {
        return FALSE;
    }
    out->WorkingSetSize = static_cast<DWORD>(info.resident_size / 1024);   // KB,与 Windows 同单位
    out->PeakWorkingSetSize = static_cast<DWORD>(info.resident_size_max / 1024);
    out->PagefileUsage = static_cast<DWORD>((info.virtual_size - info.resident_size) / 1024);
    return TRUE;
}
