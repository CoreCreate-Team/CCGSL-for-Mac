/*
 * CCGSL for macOS —— <commdlg.h>(Win32 通用对话框)的替身。
 *
 * 这里**不实现**对话框:macOS 的文件选择器必须走原生 NSOpenPanel/NSSavePanel
 * (Swift 侧经桥调用)。一旦真被调用就返回"用户取消"并打一行警告 ——
 * 绝不静默假装成功,免得界面"点了没反应"却查不出原因。
 */
#pragma once

#include "win_compat.h"

#include <cstdio>

constexpr DWORD OFN_OVERWRITEPROMPT = 0x00000002;
constexpr DWORD OFN_HIDEREADONLY = 0x00000004;
constexpr DWORD OFN_PATHMUSTEXIST = 0x00000800;
constexpr DWORD OFN_FILEMUSTEXIST = 0x00001000;
constexpr DWORD OFN_ALLOWMULTISELECT = 0x00000200;
constexpr DWORD OFN_EXPLORER = 0x00080000;
constexpr DWORD OFN_NOCHANGEDIR = 0x00000008;
constexpr DWORD OFN_DONTADDTORECENT = 0x02000000;
constexpr DWORD OFN_NOTESTFILECREATE = 0x00010000;

struct OPENFILENAMEW {
    DWORD lStructSize = sizeof(OPENFILENAMEW);
    void* hwndOwner = nullptr;
    const wchar_t* lpstrFilter = nullptr;   // 真实 Windows 头里是 LPCWSTR(只读)
    wchar_t* lpstrCustomFilter = nullptr;
    DWORD nMaxCustFilter = 0;
    DWORD nFilterIndex = 1;
    wchar_t* lpstrFile = nullptr;
    DWORD nMaxFile = 0;
    wchar_t* lpstrFileTitle = nullptr;
    DWORD nMaxFileTitle = 0;
    const wchar_t* lpstrInitialDir = nullptr;
    const wchar_t* lpstrTitle = nullptr;
    DWORD Flags = 0;
    WORD nFileOffset = 0;
    WORD nFileExtension = 0;
    const wchar_t* lpstrDefExt = nullptr;
    void* lCustData = nullptr;
    void* lpfnHook = nullptr;
    const wchar_t* lpTemplateName = nullptr;
    void* pvReserved = nullptr;
    DWORD dwReserved = 0;
    DWORD FlagsEx = 0;
};

inline BOOL GetOpenFileNameW(OPENFILENAMEW* /*ofn*/)
{
    std::fprintf(stderr,
                 "[ccgsl-mac] GetOpenFileNameW 未实现:macOS 文件选择器走 NSOpenPanel(桥),"
                 "core 侧应改调平台接口\n");
    return FALSE;
}

inline BOOL GetSaveFileNameW(OPENFILENAMEW* /*ofn*/)
{
    std::fprintf(stderr, "[ccgsl-mac] GetSaveFileNameW 未实现:同上\n");
    return FALSE;
}
