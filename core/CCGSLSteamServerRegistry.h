/*
 * CCGSL - CoreCreateGameServerLauncher
 * Steam 服务器注册表:全局列表里 server_type=="steam" 条目的 CRUD 与
 * 服务器条目构建(与 SteamCMD 安装/部署解耦)。
 */
#pragma once

#include <string>

#include "nlohmann/json.hpp"

namespace ccgsl {

using json = nlohmann::json;

class CCGSLSteamServerRegistry
{
public:
    static CCGSLSteamServerRegistry &instance();

    json steamServers() const;   // [{global_index, config}]
    void registerSteamServer(const json &server);
    void updateSteamServer(int globalIndex, const json &server);
    void removeSteamServer(int globalIndex);
    json buildSteamServer(const json &game, const std::string &serverName,
                          const json &varValues = json::object()) const;
    json buildSteamServerFromAppid(const std::string &appid, const std::string &name) const;
    std::string localIconPath(const std::string &appid, const std::string &key) const;

private:
    CCGSLSteamServerRegistry() = default;
};

} // namespace ccgsl
