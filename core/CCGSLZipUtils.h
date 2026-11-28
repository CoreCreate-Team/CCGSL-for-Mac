/*
 * CCGSL - CoreCreateGameServerLauncher
 * Zip helpers via vendored zlib/minizip. Includes the zip-slip path
 * traversal guard.
 */
#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace ccgsl {

struct ZipExtractResult {
    bool ok = false;
    std::string error;
    std::vector<std::string> jarFiles; // root-level .jar files after extraction
};

ZipExtractResult extractZip(const std::string& zipPath, const std::string& destDir);
std::string readZipEntry(const std::string& zipPath, const std::string& entryName);
std::string readZipEntryBounded(const std::string& zipPath, const std::string& entryName,
                                std::size_t maxBytes);

// 列出压缩包条目名(UTF-8、正斜杠、含目录项),不解压;失败返回空列表。
std::vector<std::string> listZipEntries(const std::string& zipPath);

struct ZipEntryInfo {
    std::string name;
    std::int64_t sizeBytes = 0;
    bool isDirectory = false;
};

// 返回完整目录或空列表。拒绝过多条目、无效文件名和特殊文件。
std::vector<ZipEntryInfo> listZipEntriesBounded(const std::string& zipPath,
                                              std::size_t maxEntries);

// 打包进度回调:percent(0-100,按文件数)、currentFile(当前文件相对路径,
// 完成时为空)。在打包工作线程触发。
using ZipProgress = std::function<void(double percent, const std::string& currentFile)>;

// Recursively pack a directory tree into a zip (minizip zip.c writer).
// Entry names are UTF-8 with forward slashes, deflated (Z_DEFLATED +
// Z_DEFAULT_COMPRESSION). Returns false and fills nothing on failure.
bool zipDirectory(const std::string& srcDir, const std::string& destZip);

// 带进度回调的打包(备份进度条用);progress 可为空。
bool zipDirectoryEx(const std::string& srcDir, const std::string& destZip,
                    const ZipProgress& progress);

// 宽路径 minizip 入口(返回值即 minizip 的 unzFile / zipFile,失败为 nullptr)。
// 路径按 UTF-8 解释。**不要**直接调用 minizip 的 unzOpen64/zipOpen64:
// 它们内部用 fopen(ANSI 代码页),中文/emoji 路径下恒返回 nullptr。
void* openZipReadUtf8(const std::string& utf8ZipPath);
void* openZipWriteUtf8(const std::string& utf8ZipPath, int append);

// zip 条目名 → UTF-8:条目未置「通用位标记 11(UTF-8)」时按本地 ANSI
// (中文系统 = GBK)解码,避免外部工具打的包里中文名变乱码。
std::string zipEntryNameToUtf8(const char* rawName, unsigned long flag);

} // namespace ccgsl
