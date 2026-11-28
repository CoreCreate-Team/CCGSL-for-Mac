#include "pch.h"
#include "CCGSLDownloadEntries.h"

#include "CCGSLCommon.h"
#include "CCGSLFileUtils.h"
#include "CCGSLLogger.h"
#include "CCGSLProbe.h"

#include <cstdio>
#include <filesystem>
#include <fstream>

#if defined(_WIN32)
#include <wincrypt.h>
#else
// [macOS] MD5 用 CommonCrypto(系统框架,与 Windows 的 wincrypt 结果一致)
#include <CommonCrypto/CommonDigest.h>
#endif

namespace ccgsl {

namespace {

constexpr auto kEntriesPath = "CCGSL/Downloads/download_entries.json";
constexpr auto kDownloadsDir = "CCGSL/Downloads";

} // namespace

CCGSLDownloadEntries& CCGSLDownloadEntries::instance()
{
    static CCGSLDownloadEntries mgr;
    return mgr;
}

nlohmann::json CCGSLDownloadEntries::readLocked() const
{
    const std::string content = readFile(kEntriesPath);
    if (content.empty()) {
        return nlohmann::json::object();
    }
    try {
        const auto parsed = nlohmann::json::parse(content);
        return parsed.is_object() ? parsed : nlohmann::json::object();
    } catch (...) {
        return nlohmann::json::object();
    }
}

void CCGSLDownloadEntries::flushLocked(const nlohmann::json& entries) const
{
    std::error_code ec;
    std::filesystem::create_directories(fsPath(kDownloadsDir), ec);
    writeFile(kEntriesPath, entries.dump(4));
}

std::string CCGSLDownloadEntries::fileMd5Hex(const std::string& path)
{
    // 取证埋点:整文件 MD5(核心包可达数十~上百 MB)。若这里出现 [SLOW] 且
    // ui=yes,就是"UI 线程上的大文件 I/O",属于必须修掉的阻塞点。
    ProbeScope probeMd5("entries fileMd5Hex(整文件 MD5)");
#if !defined(_WIN32)
    // [macOS] 分块 MD5:核心包上百 MB,不能整文件读进内存。
    FILE* in = std::fopen(fsPath(path).c_str(), "rb");
    if (in == nullptr) {
        return std::string();
    }
    CC_MD5_CTX ctx;
    CC_MD5_Init(&ctx);
    std::vector<char> buf(64 * 1024);
    size_t got = 0;
    while ((got = std::fread(buf.data(), 1, buf.size(), in)) > 0) {
        CC_MD5_Update(&ctx, buf.data(), static_cast<CC_LONG>(got));
    }
    std::fclose(in);
    unsigned char digest[CC_MD5_DIGEST_LENGTH] = {};
    CC_MD5_Final(digest, &ctx);
    char hex[33] = {};
    for (int i = 0; i < CC_MD5_DIGEST_LENGTH; ++i) {
        std::snprintf(hex + i * 2, 3, "%02x", digest[i]);
    }
    return std::string(hex);
#else
    HCRYPTPROV prov = 0;
    HCRYPTHASH hash = 0;
    if (!CryptAcquireContextW(&prov, nullptr, nullptr, PROV_RSA_FULL, CRYPT_VERIFYCONTEXT)) {
        return std::string();
    }
    if (!CryptCreateHash(prov, CALG_MD5, 0, 0, &hash)) {
        CryptReleaseContext(prov, 0);
        return std::string();
    }
    // 宽路径直开:std::ifstream 的窄路径按 CP_ACP 转换,下载目录含中文时
    // 打不开文件 → MD5 恒为空 → 「下载记录拒绝空文件」,已下载核心用不了。
    FILE* in = nullptr;
    if (_wfopen_s(&in, fsPath(path).c_str(), L"rb") != 0 || in == nullptr) {
        CryptDestroyHash(hash);
        CryptReleaseContext(prov, 0);
        return std::string();
    }
    char buf[64 * 1024];
    size_t got = 0;
    while ((got = fread(buf, 1, sizeof(buf), in)) > 0) {
        if (!CryptHashData(hash, reinterpret_cast<const BYTE*>(buf),
                           static_cast<DWORD>(got), 0)) {
            fclose(in);
            CryptDestroyHash(hash);
            CryptReleaseContext(prov, 0);
            return std::string();
        }
    }
    fclose(in);
    DWORD len = 16;
    BYTE digest[16] = {};
    if (!CryptGetHashParam(hash, HP_HASHVAL, digest, &len, 0)) {
        CryptDestroyHash(hash);
        CryptReleaseContext(prov, 0);
        return std::string();
    }
    CryptDestroyHash(hash);
    CryptReleaseContext(prov, 0);
    char hex[33] = {};
    for (int i = 0; i < 16; ++i) {
        snprintf(hex + i * 2, 3, "%02x", digest[i]);
    }
    return std::string(hex);
#endif
}

void CCGSLDownloadEntries::addCoreEntry(const std::string& fileName, nlohmann::json extraData)
{
    if (fileName.empty()) {
        return;
    }
    std::lock_guard<std::mutex> lock(m_mutex);
    const std::string path = std::string(kDownloadsDir) + "/" + fileName;
    if (!fileExists(path)) {
        return;
    }
    // Never register an empty/partial file: it would be offered as an
    // importable core and kill the server on launch.
    if (fileSize(path) <= 0) {
        CCGSL_LOG_WARNING("下载记录拒绝空文件: " + fileName);
        return;
    }
    const std::string md5 = fileMd5Hex(path);
    if (md5.empty()) {
        return;
    }
    nlohmann::json entry = extraData.is_object() ? extraData : nlohmann::json::object();
    entry["md5"] = md5;
    auto entries = readLocked();
    entries[fileName] = entry;
    flushLocked(entries);
}

bool CCGSLDownloadEntries::checkCoreEntry(const std::string& fileName,
                                          const std::string& originMd5, bool autoDelete)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    auto entries = readLocked();
    const bool hasEntry = entries.contains(fileName);
    const std::string storedMd5 =
        hasEntry && entries[fileName].is_object() ? entries[fileName].value("md5", "") : "";
    const std::string path = std::string(kDownloadsDir) + "/" + fileName;
    if (!fileExists(path)) {
        if (hasEntry && autoDelete) {
            entries.erase(fileName);
            flushLocked(entries);
        }
        return false;
    }
    const std::string current = fileMd5Hex(path);
    const bool match = !originMd5.empty() ? current == originMd5 : current == storedMd5;
    if (!match && autoDelete && hasEntry) {
        entries.erase(fileName);
        flushLocked(entries);
    }
    return match;
}

nlohmann::json CCGSLDownloadEntries::entriesList() const
{
    // 取证埋点:已下载核心清单读取 —— 含互斥锁等待、download_entries.json
    // 文件读与 JSON 解析。UI 线程进入下载页时会走到这里。
    ProbeScope probeEntriesList("entries entriesList(已下载核心清单:锁等待+文件读)");
    std::lock_guard<std::mutex> lock(m_mutex);
    nlohmann::json list = nlohmann::json::array();
    const auto entries = readLocked();
    for (auto it = entries.begin(); it != entries.end(); ++it) {
        nlohmann::json copy = it.value().is_object() ? it.value() : nlohmann::json::object();
        copy["name"] = it.key();
        list.push_back(copy);
    }
    return list;
}

} // namespace ccgsl
