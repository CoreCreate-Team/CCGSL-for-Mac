/*
 * CCGSL - CoreCreateGameServerLauncher
 * ServerManager 内部小工具(常量/目录复制/配置开关)。
 */
#pragma once

#include <filesystem>
#include <string>
#include <vector>

#include "CCGSLCommon.h"
#include "CCGSLConfigManager.h"

namespace ccgsl {
namespace serverManagerDetail {

// `onlySaveGlobalServerConfig`: when enabled the per-server
// CCGSLServerConfig.json is not written; everything lives in the global list.
inline bool onlyGlobalConfig()
{
    return CCGSLConfigManager::instance().boolValue("ConfigureServer", "onlySaveGlobalServerConfig", false);
}

inline bool copyDirRecursive(const std::string& src, const std::string& dst)
{
    std::error_code ec;
    // 全程宽路径 + UTF-8 字符串:path::string() 是 ANSI(CP_ACP)转换,
    // 目录/文件名含 emoji 等非 GBK 字符时会抛
    // ERROR_NO_UNICODE_TRANSLATION(1113),把复制(导入/整合包安装)打断。
    const std::filesystem::path srcW(ccgsl::fsPath(src));
    std::filesystem::create_directories(ccgsl::fsPath(dst), ec);
    for (const auto& entry : std::filesystem::directory_iterator(srcW, ec)) {
        if (ec) {
            return false;
        }
        const std::string dstPath = dst + "/" + ccgsl::fsFileNameUtf8(entry.path());
        if (entry.is_directory()) {
            if (!copyDirRecursive(ccgsl::fsPathUtf8(entry.path()), dstPath)) {
                return false;
            }
        } else {
            std::filesystem::copy_file(entry.path(), ccgsl::fsPath(dstPath),
                                       std::filesystem::copy_options::overwrite_existing, ec);
            if (ec) {
                return false;
            }
        }
    }
    return true;
}

inline constexpr auto kServersDir = "Servers";
inline constexpr auto kGlobalListPath = "CCGSL/CCGSL_ServerList.json";
inline constexpr auto kGlobalListKey = "CCGSLServerList";
inline constexpr auto kPerServerConfigName = "CCGSLServerConfig.json"; // 旧位置(服务器目录内,迁移用)
// serverconfig/:软件安装目录下受保护的每服务器 CCGSL 配置目录。
// 每个服务器一个子目录(以服务器名作二级文件夹),更新器绝不触碰;
// 自定义服务器目录/外部导入的服务器的 CCGSL 记录同样保存在这里
// (与服务器实际位置解耦,用户服务器文件夹保持零 CCGSL 写入)。
inline constexpr auto kServersConfigDir = "serverconfig";
// 旧名(曾是 ServersConfig/):首次启动自动迁移到 serverconfig/,仅作读取回退。
inline constexpr auto kLegacyServersConfigDir = "ServersConfig";
inline constexpr auto kLegacyServersMetaDir = "CCGSL/ServersMeta"; // 旧位置(迁移用)

// 每服务器配置的路径:serverconfig/<name>/CCGSLServerConfig.json。
inline std::string perServerConfigPath(const std::string& name)
{
    return std::string(kServersConfigDir) + "/" + name + "/" + kPerServerConfigName;
}

// 上一版布局的同一文件(serverconfig/ 之前的 ServersConfig/),只读回退用。
inline std::string legacyPerServerConfigPath(const std::string& name)
{
    return std::string(kLegacyServersConfigDir) + "/" + name + "/" + kPerServerConfigName;
}

// extra_data 里每服务器「关闭命令」的键(服务器设置页可改;空 = 默认 stop)。
inline constexpr auto kStopCommandKey = "stop_command";
// 未配置关闭命令时的默认值(Java 类服务器控制台命令)。
inline constexpr auto kDefaultStopCommand = "stop";

// 关闭服务器时的指令决策(单一实现:CCGSLServerProcess::stopServer 与探针共用)。
// 规则:
//   1. stopMethod == "ctrl_c" → 发 Ctrl-C(不具备控制台输入能力的服务器,
//      含自定义命令/外部脚本场景,行为保持不变);
//   2. 配置了「关闭命令」(服务器设置页,存 serverconfig/<name>/)→ 只发该命令;
//   3. egg 声明的 stop_commands → 逐个发送;
//   4. Steam → quit + exit;
//   5. 其余(Java 核心)→ 默认 stop。
struct StopPlan {
    bool ctrlC = false;                 // true 时发送 Ctrl-C(commands 为空)
    std::vector<std::string> commands;  // 依次写入控制台的命令
};

inline StopPlan planStopCommand(const std::string& stopMethod,
                                const std::vector<std::string>& eggStopCommands,
                                bool steam,
                                const std::string& configuredStopCommand)
{
    StopPlan plan;
    if (stopMethod == "ctrl_c") {
        plan.ctrlC = true;
        return plan;
    }
    const std::string configured = trim(configuredStopCommand);
    if (!configured.empty()) {
        plan.commands.push_back(configured);
        return plan;
    }
    if (!eggStopCommands.empty()) {
        plan.commands = eggStopCommands;
        return plan;
    }
    if (steam) {
        plan.commands.push_back("quit");
        plan.commands.push_back("exit");
        return plan;
    }
    plan.commands.push_back(kDefaultStopCommand);
    return plan;
}

inline const std::vector<std::string> kIllegalChars = {
    "\\", "/", ":", "*", "?", "\"", "<", ">", "|",
};
inline const std::vector<std::string> kIllegalNames = {
    "aux", "prn", "con", "lpt1", "lpt2", "nul",
    "com0", "com1", "com2", "com3", "com4", "com5", "com6", "com7", "com8", "com9",
};

} // namespace serverManagerDetail

// ccgsl 级别函数别名(core/UI 层直接调用)。
inline std::string perServerConfigPath(const std::string& name)
{
    return serverManagerDetail::perServerConfigPath(name);
}

inline std::string legacyPerServerConfigPath(const std::string& name)
{
    return serverManagerDetail::legacyPerServerConfigPath(name);
}

} // namespace ccgsl
