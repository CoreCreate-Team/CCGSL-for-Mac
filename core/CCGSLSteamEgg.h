/*
 * CCGSL - CoreCreateGameServerLauncher
 * Pterodactyl egg JSON 解析器。
 */
#pragma once

#include <string>
#include <utility>
#include <vector>

#include "nlohmann/json.hpp"

namespace ccgsl {

using json = nlohmann::json;

class CCGSLSteamEgg
{
public:
    // (program, args)
    using Command = std::pair<std::string, std::vector<std::string>>;

    // 内置游戏列表(翼龙 egg 缺失时的回退)
    static json builtinGames();

    // 扫描 CCGSL/eggs/*.json → 游戏定义列表;为空时回退内置列表
    static json games();

    static json parseEgg(const json &raw, const std::string &filename = std::string());

    static json findGameByAppid(const json &games, const std::string &appid);

    // 按 AppID 取游戏定义的 RCON 信息(兼容旧版已部署服务器回填);无则空对象。
    static json rconFallback(const std::string &appid);

    // #3 Unity 引擎游戏(独立服务器自带图形栈,Server Core 上可能弹独立窗口):
    // 默认附加 -nographics -batchmode 抑制窗口。目前覆盖 7 日杀(294420)。
    static bool isUnityGame(const std::string &appid);

    // 部署前需要用户编辑的变量(user_viewable=true)
    static json editableVariables(const json &game);

    // 按变量值重新解析启动命令 → (program, args)
    static Command resolveCommand(const json &game, const json &varValues);

private:
    static std::string extractAppid(const json &raw);
    static bool isWindowsInstall(const json &variables, const std::string &startup);
    static json parseStartupDone(const std::string &cfgStartup);
    static Command normalizeStop(const std::string &stop);
    static std::string substituteVariables(const std::string &startup, const json &variables,
                                           const json &values);
    static std::string stripShellSyntax(const std::string &startup);
    static std::vector<std::string> tokenize(const std::string &startup);
    static std::string linuxToWindowsPath(const std::string &program);
    static Command findExecutableAndArgs(const std::string &startup, const json &variables,
                                         const json &values, const std::string &appid);
    static std::string variableMapValue(const json &variables, const std::string &env);
};

} // namespace ccgsl
