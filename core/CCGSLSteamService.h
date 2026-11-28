/*
 * CCGSL - CoreCreateGameServerLauncher
 * Steam 服务。
 */
#pragma once

#include <atomic>
#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

#include <windows.h>

#include "nlohmann/json.hpp"

#include "ui/AppBus.h"

namespace ccgsl {

using json = nlohmann::json;

class CCGSLSteamService
{
public:
    static CCGSLSteamService &instance();

    std::string steamcmdDir() const;
    bool isInstalled() const;

    // SteamCMD 下载安装(异步)
    void installSteamCmd();
    void cancelInstallSteamCmd();

    // SteamCMD 部署 appid → install_dir(异步;日志/进度/结果经回调)。
    // directDownload:egg 的 ccgsl.download_url 直链部署块({url,
    // flatten_suffix, expected});非空时走直链下载解压,不走 SteamCMD。
    void deploy(const std::string &appid, const std::string &installDir, bool anonymous,
                const std::string &branch, bool windowsInstall,
                const json &directDownload = json::object());
    void cancelDeploy();
    bool deploying() const;
    // 用户是否主动取消了部署(UI 据此抑制「部署失败」弹窗)。
    bool deployCancelled() const { return m_deployCancelled.load(); }

    // AppID 名称查询(Steam Store API,异步)
    void lookupAppidName(const std::string &appid);

    // 游戏注册表(egg 优先,内置回退)
    json games() const;

    // Steam 服务器注册表(全局列表 server_type=="steam" 条目)
    json steamServers() const;   // [{global_index, config}]
    void registerSteamServer(const json &server);
    void updateSteamServer(int globalIndex, const json &server);
    void removeSteamServer(int globalIndex);
    json buildSteamServer(const json &game, const std::string &serverName,
                          const json &varValues = json::object()) const;
    json buildSteamServerFromAppid(const std::string &appid, const std::string &name) const;
    std::string localIconPath(const std::string &appid, const std::string &key) const;

    // SteamGridDB 图标:需要「设置 → Steam 设置」
    // 中的 API Key;同步阻塞,须在后台线程调用。成功时写入
    // Servers/<serverName>/steam_<appid>.jpg 并返回 true。
    bool downloadSteamGridDbIcon(const std::string &appid, const std::string &serverName);
    bool downloadSteamCdnIcon(const std::string &appid, const std::string &serverName);

    // 回调(camelCase 信号名 + Callback;后台线程触发)
    void setSteamcmdInstallProgressCallback(std::function<void(int64_t, int64_t)> cb) { m_installProgressCb = std::move(cb); }
    void setSteamcmdInstalledCallback(std::function<void(bool, const std::string &)> cb) { m_installedCb = std::move(cb); }
    void setDeployLogCallback(std::function<void(const std::string &)> cb) { m_deployLogCb = std::move(cb); }
    void setDeployProgressCallback(std::function<void(double, const std::string &)> cb) { m_deployProgressCb = std::move(cb); }
    void setDeployFinishedCallback(std::function<void(const std::string &, bool, const std::string &)> cb) { m_deployFinishedCb = std::move(cb); }
    void setAppidNameResolvedCallback(std::function<void(const std::string &, const std::string &)> cb) { m_appidNameCb = std::move(cb); }

    // 部署日志滚动缓冲 + 最近进度(供「部署中」弹窗使用;与页面无关)。
    std::string deployLogBuffer();
    double deployPercent() const { return m_deployLastPercent; }
    std::string deployStatusText();

private:
    CCGSLSteamService() = default;

    void parseProgressLine(const std::string &line);
    int64_t dirSize(const std::string &path) const;
    // 直链部署线程体(下载 zip → 解压 → 摊平 → 校验)。
    void deployDirect(const std::string &appid, const std::string &installAbs, const json &spec);
    // SteamCMD 部署产物校验:安装目录里是否存在真实游戏文件
    // (排除 steamapps/installscript.vdf 等 steamcmd 自产文件)。
    bool installHasGameFiles(const std::string &dir) const;
    // steamcmd 部署两阶段(自更新检查 + 最多 3 次尝试);返回
    // (ok, lastError),结果回调与状态复位由 deploy() 统一收尾。
    std::pair<bool, std::string> runSteamcmdDeployPhases(
        const std::string &appid, const std::string &installAbs,
        const std::vector<std::wstring> &wargs, const std::wstring &cwd,
        const std::wstring &exeW);

    enum class DirectPhase { Ok, Failed, Cancelled };
    void runDirectDeployThread(const std::string &appid, const std::string &installAbs,
                               const std::string &url, const std::string &flattenSuffix,
                               const std::string &expected);
    DirectPhase directDownloadPhase(const std::string &url, const std::string &installAbs,
                                    std::string &message);
    bool directExtractAndInstall(const std::string &installAbs, const std::string &flattenSuffix,
                                 std::string &message);
    std::string directFindSourceDir(const std::string &extractDir, const std::string &flattenSuffix,
                                    std::string &message);
    bool directMoveContents(const std::string &srcDir, const std::string &installAbs,
                            std::string &message);
    bool directVerifyResult(const std::string &installAbs, const std::string &expected,
                            std::string &message);

    void emitDeployLog(const std::string &line) {
        if (m_deployLogCb) m_deployLogCb(line);
        std::lock_guard<std::mutex> lock(m_deployLogMutex);
        m_deployLogBuf += line + "\n";
        if (m_deployLogBuf.size() > 65536) {
            m_deployLogBuf.erase(0, m_deployLogBuf.size() - 65536);
        }
    }
    void emitDeployProgress(double percent, const std::string &text) {
        if (m_deployProgressCb) m_deployProgressCb(percent, text);
        m_deployLastPercent = percent;
        std::lock_guard<std::mutex> lock(m_deployStatusMutex);
        m_deployLastStatus = text;
    }
    void emitDeployFinished(const std::string &appid, bool ok, const std::string &message) {
        // 任务收敛在服务侧:页面销毁/切走都不会影响红点与「部署中」状态。
        if (!m_deployTaskId.empty()) {
            AppBus::instance().endTask(m_deployTaskId);
            m_deployTaskId.clear();
        }
        if (m_deployFinishedCb) m_deployFinishedCb(appid, ok, message);
    }
    void emitInstallProgress(int64_t received, int64_t total) { if (m_installProgressCb) m_installProgressCb(received, total); }
    void emitInstalled(bool ok, const std::string &message) { if (m_installedCb) m_installedCb(ok, message); }
    void emitAppidName(const std::string &appid, const std::string &name) { if (m_appidNameCb) m_appidNameCb(appid, name); }

    std::function<void(int64_t, int64_t)> m_installProgressCb;
    std::function<void(bool, const std::string &)> m_installedCb;
    std::function<void(const std::string &)> m_deployLogCb;
    std::function<void(double, const std::string &)> m_deployProgressCb;
    std::function<void(const std::string &, bool, const std::string &)> m_deployFinishedCb;
    std::function<void(const std::string &, const std::string &)> m_appidNameCb;

    std::atomic<bool> m_cancelInstall{false};
    std::atomic<bool> m_deployActive{false};
    std::atomic<bool> m_deployCancelled{false};

    std::mutex m_deployMutex;
    HANDLE m_deployProcHandle = nullptr;
    // 取消部署后的安装目录删除线程(新部署开始前必须等它结束,
    // 否则旧目录删除可能与新部署写盘并发互踩)。
    std::thread m_deployCleanupThread;

    // 部署任务状态(在启动后台线程前设置,仅后台线程读取)
    std::string m_currentAppid;
    std::string m_installDir;
    std::string m_installZipPath;
    bool m_deployErrorReported = false;

    // 部署日志滚动缓冲 + 最近进度(「部署中」弹窗读取)
    std::mutex m_deployLogMutex;
    std::string m_deployLogBuf;
    std::atomic<double> m_deployLastPercent{ -1.0 };
    std::mutex m_deployStatusMutex;
    std::string m_deployLastStatus;
    std::string m_deployTaskId; // 后台任务 id(服务侧收敛红点/状态)
};

} // namespace ccgsl
