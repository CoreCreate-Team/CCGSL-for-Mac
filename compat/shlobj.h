/*
 * CCGSL for macOS —— <shlobj.h> 的替身(shell 对象 / 已知文件夹 / 文件夹选择器)。
 *
 * 与 commdlg.h 同:**不实现对话框** —— SHBrowseForFolderW 返回失败,macOS 侧走
 * NSOpenPanel(canChooseDirectories);SHGetKnownFolderPath(→ ~/Library/Application
 * Support)在 win_compat.h。
 */
#pragma once

#include "win_compat.h"

#include <cstdio>

constexpr unsigned int BIF_RETURNONLYFSDIRS = 0x00000001;
constexpr unsigned int BIF_DONTGOBELOWDOMAIN = 0x00000002;
constexpr unsigned int BIF_NEWDIALOGSTYLE = 0x00000040;
constexpr unsigned int BIF_EDITBOX = 0x00000010;
constexpr unsigned int BIF_USENEWUI = BIF_NEWDIALOGSTYLE | BIF_EDITBOX;

using PIDLIST_ABSOLUTE = int*;
using PCIDLIST_ABSOLUTE = const int*;

struct BROWSEINFOW {
    HWND hwndOwner = nullptr;
    PCIDLIST_ABSOLUTE pidlRoot = nullptr;
    wchar_t* pszDisplayName = nullptr;
    const wchar_t* lpszTitle = nullptr;
    unsigned int ulFlags = 0;
    void* lpfn = nullptr;
    int* lParam = nullptr;
    int iImage = 0;
};

inline PIDLIST_ABSOLUTE SHBrowseForFolderW(BROWSEINFOW* /*bi*/)
{
    std::fprintf(stderr,
                 "[ccgsl-mac] SHBrowseForFolderW 未实现:macOS 目录选择走 NSOpenPanel(桥)\n");
    return nullptr;
}

inline BOOL SHGetPathFromIDListW(PCIDLIST_ABSOLUTE /*pidl*/, wchar_t* /*path*/)
{
    return FALSE;
}

inline void ILFree(PIDLIST_ABSOLUTE /*pidl*/) {}
