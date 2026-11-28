#include "pch.h"
#include "CCGSLModpackConverter.h"

#include "CCGSLCommon.h"
#include "CCGSLConfigManager.h"
#include "CCGSLFabricInstaller.h"
#include "CCGSLFileUtils.h"
#include "CCGSLForgeInstaller.h"
#include "CCGSLHttpDownload.h"
#include "CCGSLJavaDetector.h"
#include "CCGSLJsonSafe.h"
#include "CCGSLLogger.h"
#include "CCGSLZipUtils.h"
#if !defined(_WIN32)
#include "core/CCGSLSyncHttp.h"   // [macOS] 同步 HTTP(libcurl 实现)
#endif

#include "nlohmann/json.hpp"

extern "C" {
#include "minizip/unzip.h"
}

#include <algorithm>
#include <cctype>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <map>
#include <mutex>
#include <sstream>
#include <thread>
#include <vector>

namespace ccgsl {

using json = nlohmann::json;

#include "ModpackConvertManifest.h"
#include "ModpackConvertDownloads.h"
#include "ModpackConvertFabric.h"
#include "ModpackConvertFilter.h"

void CCGSLModpackConverter::runPipeline(const std::string& zipPath, const std::string& mode)
{
    (void)mode;
    std::string sourceZip, stagingZip, manifestText, kind, tmpMrpack;
    if (!phaseValidate(zipPath, sourceZip, stagingZip)) return;
    if (!phaseManifest(sourceZip, manifestText, kind, tmpMrpack)) return;
    ModpackMeta meta;
    json cfFiles = json::array();
    json mrFiles = json::array();
    if (!phaseParse(kind, manifestText, sourceZip, meta, cfFiles, mrFiles)) return;
    const std::string workDir = "CCGSL/ConvertTemp/" + sanitizeDirName(meta.packName);
    phaseWorkDir(workDir);
    if (!phaseOverrides(sourceZip, workDir, meta.overridesDir)) return;
    if (!phaseDownloadMods(meta, cfFiles, mrFiles, workDir)) return;
    if (!phaseFilterMods(workDir)) return;
    if (!phaseCoreAndLoader(meta, workDir)) return;

    setStatus(97, "生成启动脚本…");
    if (!tmpMrpack.empty()) {
        std::error_code ec;
        std::filesystem::remove(std::filesystem::path(utf8ToWide(tmpMrpack)), ec);
    }
    if (!stagingZip.empty()) {
        std::error_code ec;
        std::filesystem::remove(std::filesystem::path(utf8ToWide(stagingZip)), ec);
    }
    {
        std::lock_guard<std::mutex> lk(m_mutex);
        m_installPath = workDir;
    }
    log("转换完成,输出目录: " + workDir);
    finish(true, "");
}

bool CCGSLModpackConverter::phaseValidate(const std::string& zipPath, std::string& sourceZip,
                                          std::string& stagingZip)
{
    setStatus(0, "校验整合包…");
    if (!fileExists(zipPath)) {
        finish(false, "整合包文件不存在: " + zipPath);
        return false;
    }
    const std::string lowPath = toLowerCopy(zipPath);
    if (!endsWith(lowPath, ".zip") && !endsWith(lowPath, ".mrpack")) {
        finish(false, "不支持的文件类型(仅支持 .zip / .mrpack)");
        return false;
    }
    sourceZip = zipPath;
    if (isAsciiPath(zipPath)) {
        return true;
    }
    stagingZip = "CCGSL/ConvertTemp/__pack__" + std::to_string(GetTickCount64())
                 + (endsWith(lowPath, ".mrpack") ? ".mrpack" : ".zip");
    std::error_code ec;
    std::filesystem::create_directories(
        std::filesystem::path(utf8ToWide("CCGSL/ConvertTemp")), ec);
    if (!std::filesystem::copy_file(std::filesystem::path(utf8ToWide(zipPath)),
                                    std::filesystem::path(utf8ToWide(stagingZip)), ec)) {
        finish(false, "整合包路径含非 ASCII 字符,复制到临时路径失败: "
                          + (ec ? ec.message() : "未知错误"));
        return false;
    }
    sourceZip = stagingZip;
    log("整合包路径含非 ASCII 字符,已复制到临时路径处理。");
    return true;
}

bool CCGSLModpackConverter::phaseManifest(std::string& sourceZip, std::string& manifestText,
                                          std::string& kind, std::string& tmpMrpack)
{
    setStatus(2, "读取整合包清单…");
    const std::string cf = readZipEntry(sourceZip, "manifest.json");
    const std::string mr = readZipEntry(sourceZip, "modrinth.index.json");
    if (!cf.empty()) {
        kind = "curseforge";
        manifestText = cf;
        return true;
    }
    if (!mr.empty()) {
        kind = "modrinth";
        manifestText = mr;
        return true;
    }
    const std::string bytes = readZipEntry(sourceZip, "modpack.mrpack");
    if (bytes.empty()) {
        finish(false, "不是受支持的整合包(缺少 manifest.json / modrinth.index.json / modpack.mrpack)");
        return false;
    }
    tmpMrpack = "CCGSL/ConvertTemp/_wrapper.mrpack";
    std::error_code ec;
    std::filesystem::create_directories(
        std::filesystem::path(utf8ToWide("CCGSL/ConvertTemp")), ec);
    if (!writeBytesFile(tmpMrpack, bytes)) {
        finish(false, "无法写入临时文件(modpack.mrpack)");
        return false;
    }
    manifestText = readZipEntry(tmpMrpack, "modrinth.index.json");
    if (manifestText.empty()) {
        finish(false, "modpack.mrpack 内缺少 modrinth.index.json");
        return false;
    }
    kind = "modrinth";
    sourceZip = tmpMrpack;
    return true;
}

bool CCGSLModpackConverter::phaseParse(const std::string& kind, const std::string& manifestText,
                                       const std::string& sourceZip, ModpackMeta& meta,
                                       json& cfFiles, json& mrFiles)
{
    setStatus(4, "解析整合包清单…");
    std::string err;
    if (!parseManifest(kind, manifestText, sourceZip, meta, cfFiles, mrFiles, err)) {
        finish(false, err);
        return false;
    }
    {
        std::lock_guard<std::mutex> lk(m_mutex);
        m_modpackName = meta.packName;
        m_mcVersion = meta.mcVersion;
        m_loader = meta.loaderType;
    }
    log("整合包: " + meta.packName + " | MC " + meta.mcVersion + " | 加载器 "
        + meta.loaderType + "-" + meta.loaderVersion);
    return true;
}

void CCGSLModpackConverter::phaseWorkDir(const std::string& workDir)
{
    setStatus(6, "准备工作目录…");
    removePath(workDir);
    std::error_code ec;
    std::filesystem::create_directories(std::filesystem::path(utf8ToWide(workDir + "/mods")), ec);
    std::filesystem::create_directories(
        std::filesystem::path(utf8ToWide(workDir + "/client-mods")), ec);
}

bool CCGSLModpackConverter::phaseOverrides(const std::string& sourceZip, const std::string& workDir,
                                           const std::string& overridesDir)
{
    setStatus(8, "解压整合包内容…");
    std::string exErr;
    int extracted = 0;
    if (!extractOverrides(sourceZip, workDir, overridesDir, m_cancel, exErr, extracted)) {
        finish(false, "解压失败: " + exErr);
        return false;
    }
    log("已解压 " + std::to_string(extracted) + " 个 overrides 条目");
    setStatus(15, "解压完成");
    return true;
}

bool CCGSLModpackConverter::phaseDownloadMods(const ModpackMeta& meta, const json& cfFiles,
                                              const json& mrFiles, const std::string& workDir)
{
    setStatus(15, "解析模组下载列表…");
    std::vector<DownloadItem> downloads;
    std::string err;
    if (!buildDownloads({ meta.kind, meta, cfFiles, mrFiles, workDir, m_cancel,
                          [this](const std::string& s) { log(s); }, downloads, err })) {
        finish(false, err);
        return false;
    }
    if (m_cancel) {
        finish(false, "用户取消");
        return false;
    }
    if (downloads.empty()) {
        log("整合包没有需要下载的模组");
    } else {
        log("开始下载模组,共 " + std::to_string(downloads.size()) + " 个");
        if (!downloadConcurrent(downloads, 4, m_cancel,
                                [this](int done, int total) {
                                    setStatus(15.0 + 45.0 * static_cast<double>(done)
                                                       / static_cast<double>(total),
                                              "下载模组 (" + std::to_string(done) + "/"
                                                  + std::to_string(total) + ")…");
                                },
                                err)) {
            finish(false, "下载失败: " + err);
            return false;
        }
    }
    setStatus(60, "模组下载完成");
    return true;
}

bool CCGSLModpackConverter::phaseFilterMods(const std::string& workDir)
{
    setStatus(60, "过滤客户端模组…");
    int moved = 0, kept = 0;
    const auto t0 = std::chrono::steady_clock::now();
    filterClientMods(workDir, m_cancel, [this](const std::string& s) { log(s); }, moved, kept);
    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                        std::chrono::steady_clock::now() - t0)
                        .count();
    log("模组过滤完成: 移出 " + std::to_string(moved) + " 个客户端模组,保留 "
        + std::to_string(kept) + " 个,耗时 " + std::to_string(ms) + " ms");
    setStatus(80, "模组过滤完成");
    return true;
}

bool CCGSLModpackConverter::phaseCoreAndLoader(const ModpackMeta& meta, const std::string& workDir)
{
    setStatus(80, "下载服务端核心…");
    const std::string javaExe = findJavaExe();
    if (javaExe.empty()) {
        finish(false, "未检测到可用的 Java,请先安装并配置 Java 运行环境");
        return false;
    }
    {
        std::string err;
        const auto progress = [this](int64_t got, int64_t total) {
            if (total > 0) {
                setStatus(80.0 + (static_cast<double>(got) / static_cast<double>(total)) * 4.0,
                          "下载服务端核心(" + std::to_string(got / 1048576) + " MB / "
                              + std::to_string(total / 1048576) + " MB)…");
            }
        };
        if (!downloadServerJar(meta.mcVersion, workDir + "/server.jar", m_cancel, err, progress)) {
            finish(false, "服务端核心下载失败: " + err);
            return false;
        }
    }
    if (meta.loaderType == "fabric") {
        return installFabricLoader(meta, workDir, javaExe);
    }
    return installForgeLoader(meta, workDir, javaExe);
}

bool CCGSLModpackConverter::installFabricLoader(const ModpackMeta& meta, const std::string& workDir,
                                                const std::string& javaExe)
{
    setStatus(84, "下载 Fabric 安装器…");
    const std::string installerPath = workDir + "/fabric-installer.jar";
    std::string err;
    if (!downloadFabricInstaller(meta.loaderVersion, installerPath, m_cancel, err)) {
        finish(false, "Fabric 安装器下载失败: " + err);
        return false;
    }
    setStatus(88, "安装 Fabric 服务端(可能需要几分钟)…");
    std::string installErr;
    if (!runFabricInstallRaw(installerPath, workDir, javaExe, meta.mcVersion,
                             meta.loaderVersion, m_cancel,
                             [this](const std::string& line) { log(line); }, installErr)) {
        finish(false, "Fabric 安装失败: " + installErr);
        return false;
    }
    writeLaunchScripts(workDir, "fabric", "", json::object(),
                       [this](const std::string& s) { log(s); });
    return true;
}

bool CCGSLModpackConverter::installForgeLoader(const ModpackMeta& meta, const std::string& workDir,
                                               const std::string& javaExe)
{
    setStatus(84, "下载 " + meta.loaderType + " 安装器…");
    const std::string installerPath = workDir + "/" + meta.loaderType + "-installer.jar";
    const bool mirror =
        CCGSLConfigManager::instance().boolValue("ModpackConverter", "MirrorBmclapi", true);
    std::string err = "所有源均失败";
    bool got = false;
    for (const auto& url : forgeInstallerUrls(meta, mirror)) {
        if (m_cancel) {
            return false;
        }
        std::string e;
        if (httpGetFile(url, installerPath, "", m_cancel, e, nullptr, 2)
            && fileSize(installerPath) >= 1024 * 1024) {
            got = true;
            break;
        }
        err = e;
        std::error_code ec;
        std::filesystem::remove(std::filesystem::path(utf8ToWide(installerPath)), ec);
        log("安装器源失败(" + e + "),尝试下一源…");
    }
    if (!got) {
        finish(false, meta.loaderType + " 安装器下载失败: " + err);
        return false;
    }
    setStatus(88, "安装 " + meta.loaderType + " 服务端(可能需要几分钟)…");
    const json forgeResult = runForgeInstall(
        installerPath, workDir, javaExe, m_cancel, [this](const std::string& s) { log(s); },
        err);
    if (forgeResult.empty()) {
        finish(false, meta.loaderType + " 安装失败: " + err);
        return false;
    }
    writeLaunchScripts(workDir, meta.loaderType, "", forgeResult,
                       [this](const std::string& s) { log(s); });
    // 删除不再需要的安装器 jar(安装中间物 .fabric 等可保留)
    std::error_code ec;
    std::filesystem::remove(std::filesystem::path(utf8ToWide(installerPath)), ec);
    return true;
}
} // namespace ccgsl

