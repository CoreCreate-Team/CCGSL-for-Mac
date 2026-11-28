/*
 * CCGSL - CoreCreateGameServerLauncher
 * Forge/NeoForge 服务端自动安装器。
 */
#pragma once

#include <atomic>
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

#include "nlohmann/json.hpp"

namespace ccgsl {

using json = nlohmann::json;

// 创云镜像 Forge 预装服务端包检测结果(zip 根目录含 server.jar 且
// libraries/ 下存在 win_args.txt 时为预装包,无需运行安装器)。
struct ForgeZipInfo {
    bool isForgePreinstalled = false;
    bool isNeoForge = false;
    std::string serverJarEntry; // 根目录服务端 jar 条目名(通常 server.jar)
    std::string winArgsEntry;   // libraries/.../win_args.txt(相对条目名)
};

ForgeZipInfo inspectForgePreinstalledZip(const std::string& zipPath);

class CCGSLForgeInstaller
{
public:
    static CCGSLForgeInstaller &instance();

    // 识别安装器: {isForge,isNeoForge,mcVersion,forgeVersion,supported,reason}
    json inspectInstaller(const std::string &path) const;

    void install(const std::string &installerPath, const std::string &targetDir,
                 const std::string &javaPath);
    void cancel();
    bool isRunning() const;

    // 回调(camelCase 信号名 + Callback;后台线程触发)
    void setLogOutputCallback(std::function<void(const std::string &)> cb) { m_logOutputCb = std::move(cb); }
    void setDownloadInfoCallback(std::function<void(const std::string &, int64_t, int64_t)> cb) { m_downloadInfoCb = std::move(cb); }
    void setFinishedCallback(std::function<void(bool, const std::string &, const json &)> cb) { m_finishedCb = std::move(cb); }

private:
    CCGSLForgeInstaller() = default;

    void runWorker();
    // runWorker 的失败上报回调(log + finish(false, msg))。
    using FailFn = std::function<void(const std::string &)>;
    // runWorker 阶段拆分(每阶段失败经 fail 上报并返回)。
    bool readProfile(json &profile, const FailFn &fail);
    bool identifyFlavor(const json &profile, bool &isNeoForge, std::string &mcVersion,
                        std::string &forgeVersion, const FailFn &fail);
    void runPlanAClassic(const json &profile, const std::string &mcVersion,
                         const std::string &forgeVersion, const FailFn &fail);
    bool extractMainJar(const json &profile, std::string &mainArtFile, const FailFn &fail);
    bool prepareServerJar(const json &profile, const std::string &mcVersion, const FailFn &fail);
    bool downloadLibraries(const json &profile, const FailFn &fail);
    // 单个依赖库的抓取说明(下载前由调用方解析好)。
    struct LibFetch {
        std::string path;
        std::string url;
        std::string sha1;
        std::string target;
    };
    bool downloadOneLibrary(const LibFetch &fetch, std::string &err);
    void finishPlanB(bool isNeoForge, const std::string &mcVersion, const std::string &forgeVersion,
                     const std::string &mainArtFile, const FailFn &fail);
    void finish(bool ok, const std::string &message, const json &result = json::object());
    void log(const std::string &msg);
    bool httpGetString(const std::string &url, std::string *out, std::string *err, int retries = 3);
    bool httpGetFile(const std::string &url, const std::string &target, const std::string &sha1,
                     const std::string &displayName, std::string *err, int retries = 3);
    bool downloadLibrary(const std::string &url, const std::string &target, const std::string &sha1,
                         std::string *err);
    bool downloadVanilla(const std::string &mcVersion, const std::string &target, std::string *err);
    int runJava(const std::vector<std::string> &args, bool streamLog);
    std::string mirrorUrl(const std::string &url) const;

    void emitLog(const std::string &line) { if (m_logOutputCb) m_logOutputCb(line); }
    void emitDownloadInfo(const std::string &fileName, int64_t received, int64_t total) { if (m_downloadInfoCb) m_downloadInfoCb(fileName, received, total); }
    void emitFinished(bool ok, const std::string &message, const json &result) { if (m_finishedCb) m_finishedCb(ok, message, result); }

    std::function<void(const std::string &)> m_logOutputCb;
    std::function<void(const std::string &, int64_t, int64_t)> m_downloadInfoCb;
    std::function<void(bool, const std::string &, const json &)> m_finishedCb;

    std::atomic<bool> m_running{false};
    std::atomic<bool> m_cancelled{false};

    // 工作线程状态(install() 内在线程启动前设置,仅工作线程读取)
    std::string m_installer;
    std::string m_target;
    std::string m_java;
    bool m_useBmclapi = true;
    bool m_bmclapiForForge = true;
    bool m_bmclapiForNeoForge = true;
};

} // namespace ccgsl
