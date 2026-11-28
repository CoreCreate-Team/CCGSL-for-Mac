/*
 * CCGSL for macOS —— <appmodel.h>(Windows 打包身份 API)的替身。
 *
 * 这里恒返回"有包身份":core 于是走打包版分支,数据根经 SHGetKnownFolderPath
 * 落到 ~/Library/Application Support(见 win_compat.h),而不是落进 .app 内部。
 * 返回 APPMODEL_ERROR_NO_PACKAGE 会走 appRootDir() → .app/Contents/Resources。
 */
#pragma once

#include "win_compat.h"

using UINT32 = uint32_t;
using LONG = long;
using PWSTR = wchar_t*;
using PCWSTR = const wchar_t*;
using HRESULT = long;

constexpr LONG APPMODEL_ERROR_NO_PACKAGE = 15700L;
constexpr HRESULT S_OK = 0;
constexpr HRESULT E_FAIL = static_cast<HRESULT>(0x80004005L);

#define SUCCEEDED(hr) ((HRESULT)(hr) >= 0)
#define FAILED(hr) ((HRESULT)(hr) < 0)

/// core 只传 nullptr 查状态,这里把长度填对即可。
inline LONG GetCurrentPackageFullName(UINT32* length, PWSTR fullName)
{
    static const wchar_t kSyntheticName[] = L"CoreCreate.CCGSL.mac_1.0.0.0_x64__macos";
    const UINT32 need = static_cast<UINT32>(std::wcslen(kSyntheticName) + 1);
    if (length != nullptr) {
        *length = need;
    }
    if (fullName == nullptr) {
        return S_OK;
    }
    std::wmemcpy(fullName, kSyntheticName, need);
    return S_OK;
}
