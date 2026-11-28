#include "pch.h"
#include "CCGSLFileUtils.h"
#include "CCGSLCommon.h"
#include "CCGSLLogger.h"
#include "CCGSLServerManagerUtils.h"

#include "nlohmann/json.hpp"

#include <algorithm>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <sstream>

#include <windows.h>
#include <appmodel.h>
#include <commdlg.h>
#include <shellapi.h>
#include <shlobj.h>
#include <knownfolders.h>

namespace ccgsl {

bool pickOpenFile(void* hwnd, std::string& outPath)
{
    return pickOpenFileFiltered(
        hwnd,
        L"服务器核心 (*.jar)\0*.jar\0整合包 (*.zip)\0*.zip\0所有文件 (*.*)\0*.*\0",
        L"选择服务器核心", outPath);
}

bool pickOpenFileFiltered(void* hwnd, const wchar_t* filter, const wchar_t* title,
                          std::string& outPath)
{
    // Classic common dialog: thread-agnostic, no COM, reliable in
    // unpackaged WinUI 3 apps (the WinRT picker fail-fasts and IFileOpenDialog
    // renders an invisible window on the ASTA UI thread here).
    wchar_t fileBuf[32768] = {};
    OPENFILENAMEW ofn{};
    ofn.lStructSize = sizeof(ofn);
    ofn.hwndOwner = static_cast<HWND>(hwnd);
    ofn.lpstrFile = fileBuf;
    ofn.nMaxFile = 32768;
    ofn.lpstrFilter = filter;
    ofn.lpstrTitle = title;
    ofn.Flags = OFN_PATHMUSTEXIST | OFN_FILEMUSTEXIST | OFN_EXPLORER | OFN_DONTADDTORECENT;
    CCGSL_LOG_INFO("picker: GetOpenFileName hwnd=" + std::to_string(reinterpret_cast<uint64_t>(hwnd)));
    if (GetOpenFileNameW(&ofn)) {
        outPath = wideToUtf8(fileBuf);
        CCGSL_LOG_INFO("picker: picked " + outPath);
        return true;
    }
    CCGSL_LOG_INFO("picker: cancelled");
    return false;
}

bool pickSaveFile(void* hwnd, const std::string& defaultName, std::string& outPath)
{
    wchar_t fileBuf[32768] = {};
    if (!defaultName.empty()) {
        const std::wstring wide = utf8ToWide(defaultName);
        const size_t n = wide.size() < 32767 ? wide.size() : 32767;
        for (size_t i = 0; i < n; ++i) {
            fileBuf[i] = wide[i];
        }
        fileBuf[n] = L'\0';
    }
    std::wstring defExt = L"zip";
    if (defaultName.size() >= 4
        && defaultName.compare(defaultName.size() - 4, 4, ".ps1") == 0) {
        defExt = L"ps1";
    }
    OPENFILENAMEW ofn{};
    ofn.lStructSize = sizeof(ofn);
    ofn.hwndOwner = static_cast<HWND>(hwnd);
    ofn.lpstrFile = fileBuf;
    ofn.nMaxFile = 32768;
    ofn.lpstrFilter = L"Zip 压缩包 (*.zip)\0*.zip\0PowerShell 脚本 (*.ps1)\0*.ps1\0所有文件 (*.*)\0*.*\0";
    ofn.lpstrDefExt = defExt.c_str();
    ofn.lpstrTitle = L"选择保存位置";
    ofn.Flags = OFN_PATHMUSTEXIST | OFN_EXPLORER | OFN_OVERWRITEPROMPT | OFN_DONTADDTORECENT;
    CCGSL_LOG_INFO("picker: GetSaveFileName hwnd=" + std::to_string(reinterpret_cast<uint64_t>(hwnd)));
    if (GetSaveFileNameW(&ofn)) {
        outPath = wideToUtf8(fileBuf);
        CCGSL_LOG_INFO("picker: save picked " + outPath);
        return true;
    }
    CCGSL_LOG_INFO("picker: save cancelled");
    return false;
}

bool pickFolder(void* hwnd, std::string& outPath)
{
    // 经典文件夹浏览对话框(SHBrowseForFolder):非打包 WinUI 3 应用可靠。
    wchar_t display[MAX_PATH] = {};
    BROWSEINFOW bi{};
    bi.hwndOwner = static_cast<HWND>(hwnd);
    bi.lpszTitle = L"选择服务器开服目录";
    bi.ulFlags = BIF_RETURNONLYFSDIRS | BIF_NEWDIALOGSTYLE | BIF_EDITBOX;
    const PIDLIST_ABSOLUTE pidl = SHBrowseForFolderW(&bi);
    if (!pidl) {
        CCGSL_LOG_INFO("picker: folder cancelled");
        return false;
    }
    const bool ok = SHGetPathFromIDListW(pidl, display) != FALSE;
    CoTaskMemFree(pidl);
    if (!ok) {
        return false;
    }
    outPath = wideToUtf8(display);
    CCGSL_LOG_INFO("picker: folder picked " + outPath);
    return true;
}

void openWebUrl(const std::string& url)
{
    ShellExecuteW(nullptr, L"open", utf8ToWide(url).c_str(), nullptr, nullptr, SW_SHOWNORMAL);
}

void openLocalFile(const std::string& path)
{
    // ShellExecute needs an absolute, backslash-separated path; relative
    // forward-slash paths silently fail for folders.
    std::error_code ec;
    const auto absPath = std::filesystem::absolute(
        std::filesystem::path(utf8ToWide(path)), ec);
    std::wstring target = absPath.wstring();
    for (auto& ch : target) {
        if (ch == L'/') {
            ch = L'\\';
        }
    }
    ShellExecuteW(nullptr, L"open", target.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
}

std::string appRootDir()
{
    // 数据根覆盖:CCGSL_DATA_ROOT=/some/dir 时,所有用户数据(服务器列表、配置、
    // 下载、Servers/…)都落在该目录下。
    // 为什么需要它:自动化测试会在真实数据根里建服/删服 —— 实测出现过测试期间
    // 用户服务器从列表消失的情况(原因未查明),必须能把测试彻底隔离到临时目录。
    // 顺带也方便用户把数据放到别的盘。
    if (const char *overrideRoot = std::getenv("CCGSL_DATA_ROOT");
        overrideRoot != nullptr && *overrideRoot != '\0') {
        return std::string(overrideRoot);
    }
    wchar_t buf[32768] = {};
    const DWORD n = GetModuleFileNameW(nullptr, buf, 32768);
    if (n > 0 && n < 32768) {
#if defined(__APPLE__)
        // [macOS] 应用资源按 macOS 约定放在 .app/Contents/Resources:
        //   .app/Contents/MacOS/CCGSL 是**可执行文件本身**,若把资源目录也放在
        //   MacOS/ 下,目录名 CCGSL 会和可执行文件同名 —— 拷贝直接报
        //   "Not a directory"(实测)。bundle 内返回 Contents/Resources;
        //   不在 bundle 内(命令行直跑二进制)仍返回可执行文件所在目录。
        std::string dir = wideToUtf8(buf);
        const auto slash = dir.find_last_of('/');
        if (slash != std::string::npos) {
            dir = dir.substr(0, slash);
        }
        static const std::string kMacOS = "/MacOS";
        if (dir.size() > kMacOS.size()
            && dir.compare(dir.size() - kMacOS.size(), kMacOS.size(), kMacOS) == 0) {
            const std::string res = dir.substr(0, dir.size() - kMacOS.size()) + "/Resources";
            std::error_code ec;
            if (std::filesystem::exists(res, ec)) {
                return res;
            }
        }
        return dir;
#else
        std::error_code ec;
        return wideToUtf8(std::filesystem::path(buf).parent_path().wstring());
#endif
    }
    return std::string();
}

std::string appDataRootDir()
{
    // 数据根覆盖(见 appRootDir 里的说明):测试必须能完全隔离,绝不在用户真实
    // 数据目录里建服/删服 —— 实测出现过"测试期间用户服务器从列表消失"的情况。
    if (const char *overrideRoot = std::getenv("CCGSL_DATA_ROOT");
        overrideRoot != nullptr && *overrideRoot != '\0') {
        return std::string(overrideRoot);
    }
    // 打包(MSIX)进程有包身份;解压版没有(APPMODEL_ERROR_NO_PACKAGE)。
    UINT32 len = 0;
    const LONG r = GetCurrentPackageFullName(&len, nullptr);
    if (r == APPMODEL_ERROR_NO_PACKAGE) {
        return appRootDir();
    }
    PWSTR local = nullptr;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_LocalAppData, KF_FLAG_CREATE, nullptr, &local))) {
#if defined(__APPLE__)
        // [macOS] POSIX 上反斜杠不是路径分隔符:这里必须用 '/'。
        // Windows 端保持原样,避免改变 Windows 行为(三端文件隔离,各自演进)。
        const std::string dir = wideToUtf8(local) + "/CCGSL";
#else
        const std::string dir = wideToUtf8(local) + "\\CCGSL";
#endif
        CoTaskMemFree(local);
        return dir;
    }
    return appRootDir();
}

std::string assetPath(const std::string& rel)
{
    return appRootDir() + "/" + rel;
}

std::string dataPath(const std::string& rel)
{
    const std::string root = appDataRootDir();
    if (root.empty()) {
        return rel;
    }
    if (rel.empty()) {
        return root;
    }
    return root + "/" + rel;
}

bool writeFile(const std::string& file, const std::string& content)
{
    // Wide path: UTF-8 input must not be reinterpreted as ANSI (GBK) —
    // Chinese file/dir names otherwise fail to open.
    const std::filesystem::path widePath(utf8ToWide(file));
    std::error_code ec;
    std::filesystem::create_directories(widePath.parent_path(), ec);
    // 宽路径直开:std::ofstream 会把宽路径按 ANSI 代码页转窄,路径含
    // emoji 等字符时抛 "No mapping for the Unicode character..."。
    FILE* f = nullptr;
    if (_wfopen_s(&f, widePath.c_str(), L"wb") != 0 || f == nullptr) {
        return false;
    }
    const bool ok = fwrite(content.data(), 1, content.size(), f) == content.size()
                 && fflush(f) == 0;
    fclose(f);
    return ok;
}

std::string readFile(const std::string& file)
{
    FILE* f = nullptr;
    if (_wfopen_s(&f, utf8ToWide(file).c_str(), L"rb") != 0 || f == nullptr) {
        return std::string();
    }
    std::string data;
    char buf[256 * 1024];
    size_t n = 0;
    while ((n = fread(buf, 1, sizeof(buf), f)) > 0) {
        data.append(buf, n);
    }
    fclose(f);
    return data;
}

std::string readBytesFile(const std::string& file)
{
    return readFile(file);
}

bool writeBytesFile(const std::string& file, const std::string& content)
{
    return writeFile(file, content);
}

void initializeCCGSL()
{
    // 解压版应用的所有相对路径(Servers/CCGSL/SteamServers/图标)统一以
    // 数据根目录为基准:以管理员运行或快捷方式「起始位置」为空时进程
    // CWD 是 System32 等目录,会导致「写入全局配置失败」、图标不显示。
    // MSIX 打包时数据根 = %LOCALAPPDATA%\CCGSL(安装目录只读;打包进程
    // 写 LOCALAPPDATA 会由系统重定向到包专属数据目录)。
    {
        std::error_code ec;
        const auto dataRoot = std::filesystem::path(utf8ToWide(appDataRootDir()));
        // current_path 要求目标目录已存在,先创建再切换。
        std::filesystem::create_directories(dataRoot, ec);
        std::filesystem::current_path(dataRoot, ec);
    }

    const std::vector<std::string> folders = {
        "Servers",
        "SteamServers",
        serverManagerDetail::kServersConfigDir,
        "CCGSL",
        "CCGSL/Downloads",
        "CCGSL/Logs",
    };
    std::error_code ec;
    for (const auto& folder : folders) {
        std::filesystem::create_directories(std::filesystem::path(utf8ToWide(folder)), ec);
        ec.clear();
    }

    // 配置目录改名迁移:旧 ServersConfig/<name>/ → serverconfig/<name>/
    // (用户要求的结构:软件安装目录下的 serverconfig\\<服务器名>\\)。
    // 只做搬迁,不删用户数据;目标已存在则保留目标。
    {
        const std::filesystem::path legacyDir(utf8ToWide(serverManagerDetail::kLegacyServersConfigDir));
        if (std::filesystem::is_directory(legacyDir, ec)) {
            std::vector<std::string> legacyNames;
            for (const auto& entry : std::filesystem::directory_iterator(legacyDir, ec)) {
                if (ec || !entry.is_directory(ec)) {
                    continue;
                }
                legacyNames.push_back(fsFileNameUtf8(entry.path()));
            }
            ec.clear();
            bool allMoved = true;
            for (const auto& name : legacyNames) {
                const std::string srcDirPath =
                    std::string(serverManagerDetail::kLegacyServersConfigDir) + "/" + name;
                for (const auto& f : std::filesystem::directory_iterator(fsPath(srcDirPath), ec)) {
                    if (ec || !f.is_regular_file(ec)) {
                        continue;
                    }
                    const std::string dst = std::string(serverManagerDetail::kServersConfigDir)
                                            + "/" + name + "/" + fsFileNameUtf8(f.path());
                    if (fileExists(dst)) {
                        continue; // 目标已存在(以 serverconfig/ 为准)
                    }
                    const std::string content = readFile(fsPathUtf8(f.path()));
                    if (!content.empty() && writeFile(dst, content)) {
                        CCGSL_LOG_INFO("服务器配置已迁移到 serverconfig/: " + name);
                    } else {
                        allMoved = false; // 搬迁失败:保留旧目录,绝不丢数据
                    }
                }
                ec.clear();
            }
            // 全部搬迁成功才移除旧目录(serverconfig/ 为唯一权威位置)。
            if (allMoved) {
                std::filesystem::remove_all(legacyDir, ec);
                ec.clear();
            } else {
                CCGSL_LOG_WARNING("ServersConfig/ 迁移未全部成功,已保留旧目录");
            }
        }
    }

    // 服务器目录纯净化迁移:旧版每服务器配置 CCGSLServerConfig.json 从
    // Servers/<name>/ 与 SteamServers/<name>/ 迁移到 serverconfig/<name>/。
    for (const char* root : { "Servers", "SteamServers" }) {
        std::filesystem::path rootPath(utf8ToWide(root));
        if (!std::filesystem::is_directory(rootPath, ec)) {
            ec.clear();
            continue;
        }
        for (const auto& entry : std::filesystem::directory_iterator(rootPath, ec)) {
            if (ec || !entry.is_directory(ec)) {
                continue;
            }
            const std::string legacyCfg =
                wideToUtf8(entry.path().wstring()) + "/" + serverManagerDetail::kPerServerConfigName;
            if (!fileExists(legacyCfg)) {
                continue;
            }
            const std::string name = wideToUtf8(entry.path().filename().wstring());
            const std::string metaPath = perServerConfigPath(name);
            if (!fileExists(metaPath)) {
                const std::string content = readFile(legacyCfg);
                if (!content.empty()) {
                    if (writeFile(metaPath, content)) {
                        CCGSL_LOG_INFO("服务器配置已迁移出服务器目录: " + name);
                    }
                }
            }
            // 旧文件无论迁移成败都从服务器目录移除(纯净要求);
            // 迁移失败时全局列表仍保有配置。
            std::filesystem::remove(
                std::filesystem::path(utf8ToWide(legacyCfg)), ec);
            ec.clear();
        }
    }

    // 布局迁移:旧 CCGSL/ServersMeta/<name>.json → serverconfig/<name>/CCGSLServerConfig.json。
    {
        const std::filesystem::path legacyMetaDir(utf8ToWide(serverManagerDetail::kLegacyServersMetaDir));
        if (std::filesystem::is_directory(legacyMetaDir, ec)) {
            for (const auto& entry : std::filesystem::directory_iterator(legacyMetaDir, ec)) {
                if (ec || !entry.is_regular_file(ec)) {
                    continue;
                }
                const std::string name = wideToUtf8(entry.path().stem().wstring());
                const std::string content = readFile(wideToUtf8(entry.path().wstring()));
                if (!content.empty() && !fileExists(perServerConfigPath(name))) {
                    if (writeFile(perServerConfigPath(name), content)) {
                        CCGSL_LOG_INFO("服务器配置已迁移到 serverconfig: " + name);
                    }
                }
            }
            // 旧布局整目录移除(serverconfig 为唯一权威位置)。
            std::filesystem::remove_all(legacyMetaDir, ec);
            ec.clear();
        }
    }

    const std::string serverListPath = "CCGSL/CCGSL_ServerList.json";
    if (!fileExists(serverListPath)) {
        writeFile(serverListPath, "{\n  \"CCGSLServerList\": [\n\n  ]\n}");
        return;
    }

    // merge serverconfig/<name>/CCGSLServerConfig.json into
    // the global list keyed by (name, core_file_name); warn for auto-added servers.
    try {
        auto root = nlohmann::json::parse(readFile(serverListPath));
        if (!root.is_object() || !root.contains("CCGSLServerList")
            || !root["CCGSLServerList"].is_array()) {
            return;
        }
        auto& list = root["CCGSLServerList"];
        bool needsSave = false;
        // serverconfig/<name>/CCGSLServerConfig.json 目录树。
        const std::filesystem::path cfgDir(utf8ToWide(serverManagerDetail::kServersConfigDir));
        for (const auto& serverEntry : std::filesystem::directory_iterator(cfgDir, ec)) {
            if (ec || !serverEntry.is_directory(ec)) {
                continue;
            }
            const std::string content =
                readFile(wideToUtf8(serverEntry.path().wstring()) + "/"
                         + serverManagerDetail::kPerServerConfigName);
            if (content.empty()) {
                continue;
            }
            nlohmann::json cfg;
            try {
                cfg = nlohmann::json::parse(content);
            } catch (...) {
                continue;
            }
            if (!cfg.is_object() || !cfg.contains("name") || !cfg["name"].is_string()) {
                continue;
            }
            const std::string name = cfg["name"].get<std::string>();
            const std::string core = cfg.value("core_file_name", "");
            const bool exists = std::any_of(list.begin(), list.end(), [&](const auto& e) {
                return e.is_object() && e.value("name", "") == name
                    && e.value("core_file_name", "") == core;
            });
            if (!exists) {
                list.push_back(cfg);
                needsSave = true;
                CCGSL_LOG_WARNING("扫描到不在全局配置中的服务器，已自动添加: " + name);
            }
        }
        if (needsSave) {
            writeFile(serverListPath, root.dump(2));
        }
    } catch (...) {
    }
}

std::vector<std::string> listFilesRecursive(const std::string& dir, const std::vector<std::string>& extensions, int depthLimit)
{
    std::vector<std::string> out;
    std::error_code ec;
    // dir 是 UTF-8:必须转宽 path 再遍历(直接传 std::string 会按 CP_ACP
    // 解释,中文目录直接列不出内容);回填的路径也必须走 UTF-8
    // (path::string()/generic_string() 是 ANSI 窄化,会抛 1113 或写 '?')。
    const std::filesystem::path dirW = fsPath(dir);
    if (!std::filesystem::is_directory(dirW, ec)) {
        return out;
    }
    for (const auto& entry : std::filesystem::recursive_directory_iterator(dirW, ec)) {
        if (ec) {
            break;
        }
        if (!entry.is_regular_file()) {
            continue;
        }
        const std::string ext = toLower(fsPathUtf8(entry.path().extension()));
        bool matched = extensions.empty();
        for (const auto& want : extensions) {
            if (ext == toLower(want)) {
                matched = true;
                break;
            }
        }
        if (!matched) {
            continue;
        }
        std::string rel = fsPathUtf8(entry.path().lexically_relative(dirW));
        for (auto& ch : rel) {
            if (ch == '\\') {
                ch = '/';
            }
        }
        out.push_back(rel);
    }
    return out;
}

bool removePath(const std::string& path)
{
    std::error_code ec;
    std::filesystem::remove_all(fsPath(path), ec);
    return !ec;
}

bool copyPath(const std::string& from, const std::string& to)
{
    std::error_code ec;
    std::filesystem::copy(fsPath(from), fsPath(to),
                          std::filesystem::copy_options::recursive | std::filesystem::copy_options::overwrite_existing, ec);
    return !ec;
}

bool fileExists(const std::string& path)
{
    std::error_code ec;
    // Wide path: UTF-8 input must not be reinterpreted as ANSI (GBK) —
    // non-ASCII server/launcher paths otherwise fail to resolve.
    return std::filesystem::exists(std::filesystem::path(utf8ToWide(path)), ec);
}

int64_t fileSize(const std::string& path)
{
    std::error_code ec;
    return static_cast<int64_t>(std::filesystem::file_size(std::filesystem::path(utf8ToWide(path)), ec));
}

} // namespace ccgsl
