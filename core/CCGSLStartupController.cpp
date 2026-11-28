#include "pch.h"
#include "CCGSLStartupController.h"
#include "CCGSLCommon.h"

#include <windows.h>

namespace ccgsl {

namespace {
constexpr wchar_t kRunKeyPath[] = L"Software\\Microsoft\\Windows\\CurrentVersion\\Run";
constexpr wchar_t kAppName[] = L"CCGSL";
} // namespace

bool CCGSLStartupController::isStartOnStartupEnabled()
{
    HKEY key = nullptr;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, kRunKeyPath, 0, KEY_READ, &key) != ERROR_SUCCESS) {
        return false;
    }
    wchar_t value[4096] = {};
    DWORD size = sizeof(value);
    DWORD type = 0;
    const LONG rc = RegQueryValueExW(key, kAppName, nullptr, &type,
                                     reinterpret_cast<LPBYTE>(value), &size);
    RegCloseKey(key);
    return rc == ERROR_SUCCESS && value[0] != L'\0';
}

std::string CCGSLStartupController::buildLaunchCommand()
{
    wchar_t buf[4096] = {};
    GetModuleFileNameW(nullptr, buf, 4096);
    return "\"" + wideToUtf8(buf) + "\"";
}

std::string CCGSLStartupController::setStartOnStartup(bool enabled)
{
    HKEY key = nullptr;
    if (RegCreateKeyExW(HKEY_CURRENT_USER, kRunKeyPath, 0, nullptr, 0,
                        KEY_SET_VALUE, nullptr, &key, nullptr) != ERROR_SUCCESS) {
        return "无法打开注册表键";
    }
    LONG rc = ERROR_SUCCESS;
    if (enabled) {
        const std::string cmd = buildLaunchCommand();
        const std::wstring cmdW = utf8ToWide(cmd);
        rc = RegSetValueExW(key, kAppName, 0, REG_SZ,
                            reinterpret_cast<const BYTE*>(cmdW.c_str()),
                            static_cast<DWORD>((cmdW.size() + 1) * sizeof(wchar_t)));
    } else {
        rc = RegDeleteValueW(key, kAppName);
        if (rc == ERROR_FILE_NOT_FOUND) {
            rc = ERROR_SUCCESS;
        }
    }
    RegCloseKey(key);
    return rc == ERROR_SUCCESS ? std::string() : "注册表写入失败 (code " + std::to_string(rc) + ")";
}

} // namespace ccgsl
