#include "pch.h"
#include "CCGSLZipUtils.h"
#include "CCGSLCommon.h"
#include "CCGSLFileUtils.h"

extern "C" {
#include "minizip/unzip.h"
#include "minizip/ioapi.h"
#include "minizip/zip.h"
}

#include <algorithm>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <limits>

namespace ccgsl {

namespace {

// zip 通用位标记 bit 11:声明条目名(与注释)按 UTF-8 编码。写入中文文件名
// 的备份/整合包时必须置位,否则外部工具按 CP_ACP 解析出乱码。
constexpr uLong kZipUtf8NameFlag = 0x800;

// --- minizip 的宽路径 IO 回调 ------------------------------------------------
// minizip 只接受窄字符路径并在内部用 fopen(ANSI):中文/emoji 路径下
// unzOpen64/zipOpen64 直接返回 null(这就是「能下载但解压失败」「备份 zip
// 打不开」的根因)。这里注入一套把入参按 UTF-8 解释、用 _wfopen 直开的
// zlib 文件回调,路径全程不经过 ANSI 代码页。
voidpf ZCALLBACK wideOpen64(voidpf /*opaque*/, const void* filename, int mode)
{
    if (filename == nullptr) {
        return nullptr;
    }
    const std::wstring widePath = utf8ToWide(static_cast<const char*>(filename));
    const bool wantRead = (mode & ZLIB_FILEFUNC_MODE_READ) != 0;
    const bool wantWrite = (mode & ZLIB_FILEFUNC_MODE_WRITE) != 0;
    const wchar_t* modeStr = L"rb";
    if ((mode & ZLIB_FILEFUNC_MODE_CREATE) != 0) {
        modeStr = wantRead ? L"w+b" : L"wb";
    } else if (wantWrite) {
        modeStr = wantRead ? L"r+b" : L"r+b";
    }
    FILE* f = nullptr;
    if (_wfopen_s(&f, widePath.c_str(), modeStr) != 0) {
        return nullptr;
    }
    return f;
}

uLong ZCALLBACK wideRead(voidpf /*opaque*/, voidpf stream, void* buf, uLong size)
{
    return static_cast<uLong>(fread(buf, 1, size, static_cast<FILE*>(stream)));
}

uLong ZCALLBACK wideWrite(voidpf /*opaque*/, voidpf stream, const void* buf, uLong size)
{
    return static_cast<uLong>(fwrite(buf, 1, size, static_cast<FILE*>(stream)));
}

ZPOS64_T ZCALLBACK wideTell64(voidpf /*opaque*/, voidpf stream)
{
    return static_cast<ZPOS64_T>(_ftelli64(static_cast<FILE*>(stream)));
}

long ZCALLBACK wideSeek64(voidpf /*opaque*/, voidpf stream, ZPOS64_T offset, int origin)
{
    return static_cast<long>(_fseeki64(static_cast<FILE*>(stream),
                                       static_cast<__int64>(offset), origin));
}

int ZCALLBACK wideClose(voidpf /*opaque*/, voidpf stream)
{
    return fclose(static_cast<FILE*>(stream));
}

int ZCALLBACK wideError(voidpf /*opaque*/, voidpf stream)
{
    return ferror(static_cast<FILE*>(stream));
}

zlib_filefunc64_def* wideFileFunc()
{
    static zlib_filefunc64_def funcs = [] {
        zlib_filefunc64_def d{};
        d.zopen64_file = wideOpen64;
        d.zread_file = wideRead;
        d.zwrite_file = wideWrite;
        d.ztell64_file = wideTell64;
        d.zseek64_file = wideSeek64;
        d.zclose_file = wideClose;
        d.zerror_file = wideError;
        d.opaque = nullptr;
        return d;
    }();
    return &funcs;
}

// 条目名 → UTF-8:zip 规范用「通用位标记 11(0x800)」声明条目名就是 UTF-8。
// 未声明时(Windows 自带压缩、部分老工具)名字是本地 ANSI(中文系统 = GBK),
// 直接当 UTF-8 用会得到乱码文件名(备份/解压出来的中文目录名全是问号)。
std::string entryNameToUtf8(const char* raw, uLong flag)
{
    if (raw == nullptr) {
        return std::string();
    }
    const std::string name(raw);
    if ((flag & 0x800) != 0 || name.empty()) {
        return name;
    }
    std::wstring wide;
    std::string error;
    if (utf8ToWideChecked(name, wide, error)) {
        return name; // 已是合法 UTF-8
    }
    // 非法 UTF-8 → 走 utf8ToWide 的 CP_ACP 兼容回退,再统一转回 UTF-8。
    return wideToUtf8(utf8ToWide(name));
}

// 用 UTF-8 名字定位条目(unzLocateFile 只按原始字节比较,GBK 名字的 zip 永远
// 定位不到);命中后文件指针停在目标条目上。
bool locateEntryUtf8(unzFile zip, const std::string& normalized)
{
    if (unzGoToFirstFile(zip) != UNZ_OK) {
        return false;
    }
    std::string nameBuf(4096, '\0');
    for (;;) {
        unz_file_info64 info;
        if (unzGetCurrentFileInfo64(zip, &info, nameBuf.data(),
                                    static_cast<uLong>(nameBuf.size()),
                                    nullptr, 0, nullptr, 0) == UNZ_OK
            && entryNameToUtf8(nameBuf.c_str(), info.flag) == normalized) {
            return true;
        }
        if (unzGoToNextFile(zip) != UNZ_OK) {
            return false;
        }
    }
}

bool safeEntryName(const std::string& raw)
{
    // Windows 工具打包的 zip(如部分 .mcaddon/.mcpack)条目名可能用反斜杠:
    // 归一为斜杠后再做穿越检查(仍拒绝 ..、绝对路径),兼容且不降低安全性。
    std::string name = raw;
    std::replace(name.begin(), name.end(), '\\', '/');
    if (name.empty() || name.front() == '/') {
        return false;
    }
    size_t start = 0;
    for (;;) {
        const size_t pos = name.find('/', start);
        const std::string part = name.substr(start, pos == std::string::npos ? std::string::npos : pos - start);
        if (part == "..") {
            return false;
        }
        if (pos == std::string::npos) {
            break;
        }
        start = pos + 1;
    }
    return true;
}

} // namespace

void* openZipReadUtf8(const std::string& utf8ZipPath)
{
    return unzOpen2_64(utf8ZipPath.c_str(), wideFileFunc());
}

void* openZipWriteUtf8(const std::string& utf8ZipPath, int append)
{
    return zipOpen2_64(utf8ZipPath.c_str(), append, nullptr, wideFileFunc());
}

std::string zipEntryNameToUtf8(const char* rawName, unsigned long flag)
{
    return entryNameToUtf8(rawName, static_cast<uLong>(flag));
}

std::vector<std::string> listZipEntries(const std::string& zipPath)
{
    std::vector<std::string> entries;
    unzFile zip = unzOpen2_64(zipPath.c_str(), wideFileFunc());
    if (zip == nullptr) {
        return entries;
    }
    if (unzGoToFirstFile(zip) != UNZ_OK) {
        unzClose(zip);
        return entries;
    }
    std::string entryName(4096, '\0');
    do {
        unz_file_info64 info;
        if (unzGetCurrentFileInfo64(zip, &info, entryName.data(),
                                    static_cast<uLong>(entryName.size()),
                                    nullptr, 0, nullptr, 0) == UNZ_OK) {
            entries.push_back(entryNameToUtf8(entryName.c_str(), info.flag));
        }
    } while (unzGoToNextFile(zip) == UNZ_OK);
    unzClose(zip);
    return entries;
}

std::vector<ZipEntryInfo> listZipEntriesBounded(const std::string& zipPath,
                                              std::size_t maxEntries)
{
    unzFile zip = unzOpen2_64(zipPath.c_str(), wideFileFunc());
    if (zip == nullptr) {
        return {};
    }
    std::vector<ZipEntryInfo> entries;
    int code = unzGoToFirstFile(zip);
    while (code == UNZ_OK) {
        char name[4096] = {};
        unz_file_info64 info{};
        if (entries.size() >= maxEntries
            || unzGetCurrentFileInfo64(zip, &info, name, sizeof(name), nullptr, 0, nullptr, 0) != UNZ_OK
            || info.size_filename == 0 || info.size_filename >= sizeof(name)
            || std::strlen(name) != info.size_filename
            || info.uncompressed_size > std::numeric_limits<std::int64_t>::max()) {
            code = UNZ_BADZIPFILE;
            break;
        }
        const auto fileType = (info.external_fa >> 16) & 0170000;
        const bool directory = name[info.size_filename - 1] == '/';
        if (fileType != 0 && fileType != (directory ? 0040000 : 0100000)) {
            code = UNZ_BADZIPFILE;
            break;
        }
        entries.push_back({entryNameToUtf8(name, info.flag),
                           static_cast<std::int64_t>(info.uncompressed_size), directory});
        code = unzGoToNextFile(zip);
    }
    unzClose(zip);
    return code == UNZ_END_OF_LIST_OF_FILE ? entries : std::vector<ZipEntryInfo>{};
}

ZipExtractResult extractZip(const std::string& zipPath, const std::string& destDir)
{
    ZipExtractResult result;
    std::error_code ec;
    std::filesystem::create_directories(fsPath(destDir), ec);

    unzFile zip = unzOpen2_64(zipPath.c_str(), wideFileFunc());
    if (zip == nullptr) {
        result.error = "压缩包读取失败(文件不存在或路径无法解析): " + zipPath;
        return result;
    }

    if (unzGoToFirstFile(zip) != UNZ_OK) {
        unzClose(zip);
        result.error = "压缩包为空";
        return result;
    }

    std::string entryName(4096, '\0');
    std::string buffer(256 * 1024, '\0');

    do {
        unz_file_info64 info;
        if (unzGetCurrentFileInfo64(zip, &info, entryName.data(),
                                    static_cast<uLong>(entryName.size()),
                                    nullptr, 0, nullptr, 0) != UNZ_OK) {
            unzClose(zip);
            result.error = "读取压缩包条目失败";
            return result;
        }
        const std::string name = entryNameToUtf8(entryName.c_str(), info.flag);
        if (!safeEntryName(name)) {
            unzClose(zip);
            result.error = "压缩包包含不安全路径: " + name;
            return result;
        }

        const std::string targetPath = destDir + "/" + name;
        const bool isDir = !name.empty() && name.back() == '/' || (info.external_fa & 0x10) != 0;

        if (isDir) {
            std::filesystem::create_directories(std::filesystem::path(utf8ToWide(targetPath)), ec);
        } else {
            std::filesystem::create_directories(
                std::filesystem::path(utf8ToWide(targetPath)).parent_path(), ec);
            if (unzOpenCurrentFile(zip) != UNZ_OK) {
                unzClose(zip);
                result.error = "打开压缩包条目失败: " + name;
                return result;
            }
            // 宽路径直开(路径含 emoji 等字符时窄路径会按 ANSI 代码页写错)。
            FILE* out = nullptr;
            if (_wfopen_s(&out, utf8ToWide(targetPath).c_str(), L"wb") != 0 || out == nullptr) {
                unzCloseCurrentFile(zip);
                unzClose(zip);
                result.error = "写入文件失败: " + targetPath;
                return result;
            }
            int n = 0;
            while ((n = unzReadCurrentFile(zip, buffer.data(),
                                           static_cast<unsigned>(buffer.size()))) > 0) {
                file_write(out, buffer.data(), static_cast<size_t>(n));
            }
            file_close(out);
            unzCloseCurrentFile(zip);
        }
    } while (unzGoToNextFile(zip) == UNZ_OK);
    unzClose(zip);

    // if there is exactly one subdirectory and no root files, lift its
    // contents up one level.
    std::vector<std::filesystem::path> subDirs;
    bool hasFile = false;
    for (const auto& e : std::filesystem::directory_iterator(
             std::filesystem::path(utf8ToWide(destDir)), ec)) {
        if (ec) {
            break;
        }
        if (e.is_directory()) {
            subDirs.push_back(e.path());
        } else {
            hasFile = true;
        }
    }
    if (subDirs.size() == 1 && !hasFile) {
        const std::filesystem::path sub = subDirs[0];
        const std::filesystem::path destW(utf8ToWide(destDir));
        for (const auto& e : std::filesystem::directory_iterator(sub, ec)) {
            if (ec) {
                break;
            }
            std::filesystem::rename(e.path(), destW / e.path().filename(), ec);
        }
        std::filesystem::remove(sub, ec);
    }

    // Collect root-level jars.
    for (const auto& e : std::filesystem::directory_iterator(
             std::filesystem::path(utf8ToWide(destDir)), ec)) {
        if (ec) {
            break;
        }
        if (e.is_regular_file()) {
            const std::string fn = fsFileNameUtf8(e.path());
            if (endsWith(toLower(fn), ".jar")) {
                result.jarFiles.push_back(fn);
            }
        }
    }

    result.ok = true;
    return result;
}

std::string readZipEntry(const std::string& zipPath, const std::string& entryName)
{
    unzFile zip = unzOpen2_64(zipPath.c_str(), wideFileFunc());
    if (zip == nullptr) {
        return std::string();
    }
    std::string normalized = entryName;
    while (!normalized.empty() && normalized.front() == '/') {
        normalized.erase(0, 1);
    }
    // 按 UTF-8 名字自建定位(unzLocateFile 只比原始字节,GBK 名字的 zip
    // 永远定位不到;imports 的 mods.toml/manifest 读取因此静默失败)。
    if (!locateEntryUtf8(zip, normalized)
        || unzOpenCurrentFile(zip) != UNZ_OK) {
        unzClose(zip);
        return std::string();
    }
    std::string result;
    std::string buffer(256 * 1024, '\0');
    int n = 0;
    while ((n = unzReadCurrentFile(zip, buffer.data(),
                                   static_cast<unsigned>(buffer.size()))) > 0) {
        result.append(buffer.data(), n);
    }
    unzCloseCurrentFile(zip);
    unzClose(zip);
    return result;
}

std::string readZipEntryBounded(const std::string& zipPath, const std::string& entryName,
                                std::size_t maxBytes)
{
    unzFile zip = unzOpen2_64(zipPath.c_str(), wideFileFunc());
    if (zip == nullptr) {
        return {};
    }
    unz_file_info64 info{};
    if (!locateEntryUtf8(zip, entryName)
        || unzGetCurrentFileInfo64(zip, &info, nullptr, 0, nullptr, 0, nullptr, 0) != UNZ_OK
        || info.uncompressed_size > maxBytes
        || unzOpenCurrentFile(zip) != UNZ_OK) {
        unzClose(zip);
        return {};
    }
    std::string result;
    char buffer[32 * 1024];
    int count = 0;
    while ((count = unzReadCurrentFile(zip, buffer, sizeof(buffer))) > 0) {
        const auto bytes = static_cast<std::size_t>(count);
        if (bytes > maxBytes - result.size()) {
            break;
        }
        result.append(buffer, bytes);
    }
    const int entryStatus = unzCloseCurrentFile(zip);
    unzClose(zip);
    if (count != 0 || entryStatus != UNZ_OK || result.size() != info.uncompressed_size) {
        return {};
    }
    return result;
}

bool zipDirectory(const std::string& srcDir, const std::string& destZip)
{
    return zipDirectoryEx(srcDir, destZip, nullptr);
}

bool zipDirectoryEx(const std::string& srcDir, const std::string& destZip,
                    const ZipProgress& progress)
{
    std::error_code ec;
    if (!std::filesystem::is_directory(fsPath(srcDir), ec)) {
        return false;
    }
    // 目标路径含非 ASCII(中文/emoji)时先写应用数据目录下的临时文件,成功后
    // 经宽字符 copy_file 落位(minizip 侧已注入宽路径回调,这里顺带避免
    // 「目标 zip 位于源目录内」时把正在写入的 zip 也打进包里)。
    bool useTemp = false;
    for (const unsigned char ch : destZip) {
        if (ch >= 0x80) {
            useTemp = true;
            break;
        }
    }
    std::string realDest = destZip;
    std::string tempDest;
    if (useTemp) {
        tempDest = dataPath(".tmp_zip_" + std::to_string(GetTickCount64()) + ".zip");
        realDest = tempDest;
    }

    zipFile zip = zipOpen2_64(realDest.c_str(), APPEND_STATUS_CREATE, nullptr, wideFileFunc());
    if (zip == nullptr) {
        return false;
    }

    const std::filesystem::path root(utf8ToWide(srcDir));
    // 预扫描统计文件数(进度分母;大存档备份需要进度反馈,生产反馈 #9)。
    size_t totalFiles = 0;
    size_t doneFiles = 0;
    if (progress) {
        std::error_code ec2;
        for (const auto& entry : std::filesystem::recursive_directory_iterator(root, ec2)) {
            if (ec2) {
                break;
            }
            if (entry.is_regular_file(ec2)) {
                ++totalFiles;
            }
        }
    }
    std::string buffer(256 * 1024, '\0');
    bool ok = true;

    for (const auto& entry : std::filesystem::recursive_directory_iterator(root, ec)) {
        if (ec) {
            ok = false;
            break;
        }
        const std::string rel = wideToUtf8(
            std::filesystem::relative(entry.path(), root, ec).generic_wstring());
        if (entry.is_directory(ec)) {
            if (rel.empty()) {
                continue; // the root itself
            }
            const std::string dirName = rel + "/";
            if (zipOpenNewFileInZip4_64(zip, dirName.c_str(), nullptr, nullptr, 0, nullptr, 0, nullptr,
                                        Z_DEFLATED, Z_DEFAULT_COMPRESSION, 0, -MAX_WBITS,
                                        DEF_MEM_LEVEL, Z_DEFAULT_STRATEGY, nullptr, 0, 0,
                                        kZipUtf8NameFlag, 1) != ZIP_OK
                || zipCloseFileInZip(zip) != ZIP_OK) {
                ok = false;
                break;
            }
            continue;
        }
        if (entry.is_regular_file(ec)) {
            // 宽路径直开:std::ifstream 会把宽路径按 ANSI 代码页转窄,
            // 文件名含 emoji 等字符时抛 "No mapping for the Unicode character..."。
            FILE* in = nullptr;
            if (_wfopen_s(&in, entry.path().c_str(), L"rb") != 0 || in == nullptr) {
                ok = false;
                break;
            }
            // 用 ...InZip4_64 并置「通用位标记 11」,声明条目名是 UTF-8:
            // 否则中文文件名在 Windows 资源管理器/服务端解压时全变乱码。
            if (zipOpenNewFileInZip4_64(zip, rel.c_str(), nullptr, nullptr, 0, nullptr, 0, nullptr,
                                        Z_DEFLATED, Z_DEFAULT_COMPRESSION, 0, -MAX_WBITS,
                                        DEF_MEM_LEVEL, Z_DEFAULT_STRATEGY, nullptr, 0, 0,
                                        kZipUtf8NameFlag, 1) != ZIP_OK) {
                file_close(in);
                ok = false;
                break;
            }
            size_t n = 0;
            while ((n = fread(buffer.data(), 1, buffer.size(), in)) > 0) {
                if (zipWriteInFileInZip(zip, buffer.data(), static_cast<unsigned>(n)) != ZIP_OK) {
                    ok = false;
                    break;
                }
            }
            file_close(in);
            if (!ok || zipCloseFileInZip(zip) != ZIP_OK) {
                ok = false;
                break;
            }
            ++doneFiles;
            if (progress && totalFiles > 0) {
                try {
                    progress(static_cast<double>(doneFiles) * 100.0 / static_cast<double>(totalFiles), rel);
                } catch (...) {
                }
            }
        }
    }

    if (zipClose(zip, nullptr) != ZIP_OK) {
        ok = false;
    }
    if (ok && useTemp) {
        ec.clear();
        std::filesystem::copy_file(utf8ToWide(tempDest), utf8ToWide(destZip),
                                   std::filesystem::copy_options::overwrite_existing, ec);
        ok = !ec;
    }
    if (useTemp) {
        std::error_code e2;
        std::filesystem::remove(utf8ToWide(tempDest), e2);
    }
    if (progress && ok) {
        try {
            progress(100.0, "");
        } catch (...) {
        }
    }
    return ok;
}

} // namespace ccgsl
