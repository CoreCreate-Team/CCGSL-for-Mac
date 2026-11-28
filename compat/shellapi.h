/* CCGSL for macOS —— <shellapi.h> 的替身:ShellExecuteW(win_compat.h 里实现为 `open`)
 * 与 SHFILEOPSTRUCTW(资源管理器操作,见下)。 */
#pragma once

#include "win_compat.h"

// 资源管理器操作(复制/移动/删除到回收站);macOS 对应物是 NSFileManager.trashItem,属平台层 ——
// 这里只保证可编译,被调用时明确返回失败,不静默成功。
constexpr unsigned int FO_DELETE = 0x0003;
constexpr unsigned int FO_COPY = 0x0002;
constexpr unsigned int FO_MOVE = 0x0001;
constexpr unsigned short FOF_ALLOWUNDO = 0x0040;
constexpr unsigned short FOF_NOCONFIRMATION = 0x0010;
constexpr unsigned short FOF_SILENT = 0x0004;
constexpr unsigned short FOF_NOERRORUI = 0x0400;

struct SHFILEOPSTRUCTW {
    void* hwnd = nullptr;
    unsigned int wFunc = 0;
    const wchar_t* pFrom = nullptr;
    const wchar_t* pTo = nullptr;
    unsigned short fFlags = 0;
    BOOL fAnyOperationsAborted = FALSE;
    void* hNameMappings = nullptr;
    const wchar_t* lpszProgressTitle = nullptr;
};

inline int SHFileOperationW(SHFILEOPSTRUCTW* /*op*/)
{
    std::fprintf(stderr,
                 "[ccgsl-mac] SHFileOperationW 未实现:macOS 侧用 NSFileManager(桥)代替\n");
    return 1;  // 非 0 = 失败
}
