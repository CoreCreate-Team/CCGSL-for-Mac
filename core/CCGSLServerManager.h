/*
 * CCGSL - CoreCreateGameServerLauncher
 * Server instance manager.
 * Storage layout:
 *   serverconfig/<name>/CCGSLServerConfig.json  (per-server config;安装目录下)
 *   CCGSL/CCGSL_ServerList.json                 (global list, key CCGSLServerList)
 */
#pragma once

#include <functional>
#include <mutex>
#include <string>
#include <vector>

#include "CCGSLZipUtils.h"
#include "nlohmann/json.hpp"

namespace ccgsl {

using json = nlohmann::json;

struct ServerConfig {
    std::string name;
    std::string coreFileName;
    std::string javaPath;
    int minMemory = 0;
    int maxMemory = 0;
    std::string memoryUnit;                 // "M" | "G"
    std::vector<std::string> jvmArgs;
    std::string outputDecoding;             // utf-8 | GB18030 | ansi
    std::string inputEncoding;              // follow | utf-8 | GB18030 | ansi
    std::string icon = "Grass.png";
    std::string serverType;                 // "" | forge | neoforge | bedrock | steam
    long long firstStartTime = 0;           // 首次成功启动的 epoch 秒(概览页已运行时间/日历)
    json extraData = json::object();

    json toJson() const;
    static ServerConfig fromJson(const json& obj);
};

class CCGSLServerManager
{
public:
    static CCGSLServerManager& instance();

    json serverList() const; // array of server config objects

    // Validate; empty string = OK.
    std::string validate(const json& input) const;

    // Create server: mkdir -> global list -> per-server config -> copy core -> (optional) EULA.
    std::string createServer(const json& input, const std::string& corePath, bool acceptEula);

    std::string deleteServer(const std::string& name);
    bool serverExists(const std::string& name) const;
    std::string serverDir(const std::string& name) const;
    // 外部控制器模式:服务器目录指向用户原文件夹(不复制、不写入)。
    bool isExternalServer(const std::string& name) const;
    json readServerConfig(const std::string& name) const;

    // Persist a raw per-server config json (per-server file + global list entry).
    bool writeServerConfig(const std::string& name, const json& cfgJson);

    // Edit server: rename -> core change copy -> global list (prepend) -> per-config write.
    std::string updateServer(const std::string& oldName, const json& input,
                             const std::string& newCorePath, bool deleteOldCore);

    // Copy core (corePath -> Servers/<name>/<coreFileName>); fromZipDir = extracted modpack dir.
    static bool copyCore(const std::string& corePath, const std::string& coreFileName,
                         const std::string& serverName, const std::string& fromZipDir);

    void setChangeCallback(std::function<void()> cb);
    void notifyChanged();

private:
    CCGSLServerManager() = default;

    json readGlobalList() const;
    bool writeGlobalList(const json& list) const;

    // 全局列表读改写串行化:UI/后台线程(基岩版创建、MCP/AI 工具)并发
    // 读写 CCGSL_ServerList.json 会造成丢条目(创建基岩版后 Java 服务器
    // 从列表消失的根因)。所有 read-modify-write 入口统一持此锁。
    mutable std::mutex m_listMutex;

    std::function<void()> m_changeCb;
};

} // namespace ccgsl

namespace ccgsl {

// 存档备份结果(backupWorldSaves 用)。
struct WorldBackupResult
{
    bool ok = false;
    std::string error; // 失败原因;成功为空
    std::string level; // 备份的 level-name(worlds 列表用)
};

// 备份服务器存档(单一实现:MCP backup_server_saves 与概览页共用):
// 读 server.properties 的 level-name,把 level/level_nether/level_the_end
// 复制到临时目录后打包为 destZip(父目录自动创建)。失败返回错误信息。
// progress 为打包进度回调(可为空)。
WorldBackupResult backupWorldSaves(const std::string& serverDir,
                                   const std::string& serverName,
                                   const std::string& destZip,
                                   const ZipProgress& progress = nullptr);

} // namespace ccgsl
