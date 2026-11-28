/*
 * CCGSL - CoreCreateGameServerLauncher
 * File helpers + app initialization.
 */
#pragma once

#include <cstdio>
#include <string>
#include <vector>

namespace ccgsl {

// 宽路径安全的 FILE* 写/关辅助:规避 std::ofstream 把宽路径按 ANSI 代码页
// 转窄,路径含 emoji 等字符时抛 "No mapping for the Unicode character..."
inline bool file_write(FILE* f, const char* data, size_t n)
{
    return f != nullptr && n > 0 && fwrite(data, 1, n, f) == n;
}

inline void file_close(FILE*& f)
{
    if (f) {
        fflush(f);
        fclose(f);
        f = nullptr;
    }
}

void openWebUrl(const std::string& url);
void openLocalFile(const std::string& path);

bool writeFile(const std::string& file, const std::string& content);
std::string readFile(const std::string& file);
std::string readBytesFile(const std::string& file);
bool writeBytesFile(const std::string& file, const std::string& content);

// 安装根目录(exe 所在目录;MSIX 打包时为只读的 WindowsApps 目录,仅读资源)。
std::string appRootDir();
// 应用数据根目录:MSIX 打包时写到 %LOCALAPPDATA%\CCGSL,解压版直接放
// exe 目录(可移植)。所有相对路径(CCGSL/Servers/serverconfig/SteamServers)
// 以此为基准。
std::string appDataRootDir();
// 把安装根下的资源相对路径转成绝对路径(CoreLogos 图标等打包后不可写
// 但仍可读,读取必须回到安装目录)。
std::string assetPath(const std::string& rel);
// 数据相对路径转绝对(appDataRootDir 为基准:解压版=exe 目录,MSIX=%LOCALAPPDATA%\CCGSL)。
std::string dataPath(const std::string& rel);

// Creates runtime folders + default global server list.
// Folders: Servers, SteamServers, serverconfig, CCGSL, CCGSL/Downloads, CCGSL/Logs
void initializeCCGSL();

// List file names (recursive, relative paths) with the given extensions under a dir.
// Used by the config editor page (extension whitelist).
std::vector<std::string> listFilesRecursive(const std::string& dir, const std::vector<std::string>& extensions, int depthLimit = 6);

// Remove a file or an entire directory tree (recursive).
bool removePath(const std::string& path);
bool copyPath(const std::string& from, const std::string& to);
bool fileExists(const std::string& path);
int64_t fileSize(const std::string& path);

// Win32 common open-file dialog (IFileOpenDialog). Returns true and fills
// outPath when the user picks a file. hwnd is the owner window handle.
// (The WinRT FileOpenPicker fail-fasts in unpackaged WinUI 3 apps.)
bool pickOpenFile(void* hwnd, std::string& outPath);

// Win32 common open-file dialog with a custom filter/title (used by the
// .bat/.cmd startup-script picker, so scripts are visible by default).
bool pickOpenFileFiltered(void* hwnd, const wchar_t* filter, const wchar_t* title,
                          std::string& outPath);

// Win32 common save-file dialog (GetSaveFileNameW). defaultName pre-fills the
// file name box; returns true and fills outPath when the user picks a path.
bool pickSaveFile(void* hwnd, const std::string& defaultName, std::string& outPath);

// Win32 folder browser (SHBrowseForFolder). Returns true and fills outPath
// when the user picks a folder.
bool pickFolder(void* hwnd, std::string& outPath);

} // namespace ccgsl
