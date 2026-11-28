#include "pch.h"
#include "CCGSLSteamServerRegistry.h"

#include "CCGSLAssetRepo.h"
#include "CCGSLCommon.h"
#include "CCGSLFileUtils.h"
#include "CCGSLJsonSafe.h"
#include "CCGSLLogger.h"
#include "CCGSLServerManager.h"
#include "CCGSLServerManagerUtils.h"
#include "CCGSLSteamEgg.h"

#include <filesystem>
#include <vector>

namespace ccgsl {

namespace {

std::string safeServerName(const std::string &name, const std::string &fallback)
{
    std::string s = trim(name);
    if (s.empty()) {
        s = fallback;
    }
    const std::string illegal = "\\/:*?\"<>|";
    for (const char ch : illegal) {
        std::string from(1, ch);
        size_t pos = 0;
        while ((pos = s.find(from, pos)) != std::string::npos) {
            s.replace(pos, 1, "_");
            pos += 1;
        }
    }
    s = trim(s);
    while (!s.empty() && s[0] == '.') {
        s.erase(0, 1);
    }
    return s.empty() ? fallback : s;
}

json readGlobalRaw()
{
    json data = json::object();
    const std::string content = readFile("CCGSL/CCGSL_ServerList.json");
    if (!content.empty()) {
        try {
            const json parsed = json::parse(content);
            data = parsed.is_object() ? parsed : json::object();
        } catch (...) {
            data = json::object();
        }
    }
    if (!data.contains("CCGSLServerList") || !data["CCGSLServerList"].is_array()) {
        data["CCGSLServerList"] = json::array();
    }
    return data;
}

void writeGlobalRaw(const json &data)
{
    std::error_code ec;
    std::filesystem::create_directories(fsPath("CCGSL"), ec);
    writeFile("CCGSL/CCGSL_ServerList.json", data.dump(2));
}

void writeSteamServerConfig(const json &server)
{
    const std::string name = jsonString(server, "name");
    if (name.empty()) {
        return;
    }
    const std::string dir = ccgsl::serverRootDir() + "/" + name;
    std::error_code ec;
    // dir 是 UTF-8(含服务器名):必须转宽 path,否则中文名 Steam 服务器
    // 目录建到乱码路径,随后部署/启动都找不到。
    std::filesystem::create_directories(fsPath(dir), ec);
    // 配置存于 serverconfig/<name>/,SteamServers 目录保持纯净。
    writeFile(ccgsl::perServerConfigPath(name), server.dump(2));
}

} // namespace

CCGSLSteamServerRegistry &CCGSLSteamServerRegistry::instance()
{
    static CCGSLSteamServerRegistry registry;
    return registry;
}

json CCGSLSteamServerRegistry::steamServers() const
{
    json result = json::array();
    const std::string content = readFile("CCGSL/CCGSL_ServerList.json");
    if (content.empty()) {
        return result;
    }
    json list;
    try {
        const json root = json::parse(content);
        list = (root.is_object() && root.contains("CCGSLServerList")
                && root["CCGSLServerList"].is_array())
                   ? root["CCGSLServerList"] : json::array();
    } catch (...) {
        return result;
    }
    for (size_t i = 0; i < list.size(); ++i) {
        const json obj = list[i];
        if (obj.is_object() && jsonString(obj, "server_type") == "steam") {
            result.push_back(json{
                {"global_index", static_cast<int>(i)},
                {"config", obj},
            });
        }
    }
    return result;
}

void CCGSLSteamServerRegistry::registerSteamServer(const json &server)
{
    writeSteamServerConfig(server);
    json data = readGlobalRaw();
    const json list = data["CCGSLServerList"];
    json filtered = json::array();
    for (const auto &v : list) {
        if (jsonString(v, "name") != jsonString(server, "name")) {
            filtered.push_back(v);
        }
    }
    filtered.push_back(server);
    data["CCGSLServerList"] = filtered;
    writeGlobalRaw(data);
    CCGSLServerManager::instance().notifyChanged();
}

void CCGSLSteamServerRegistry::updateSteamServer(int globalIndex, const json &server)
{
    json data = readGlobalRaw();
    json list = data["CCGSLServerList"];
    if (globalIndex >= 0 && globalIndex < static_cast<int>(list.size())) {
        list[globalIndex] = server;
    }
    data["CCGSLServerList"] = list;
    writeGlobalRaw(data);
    writeSteamServerConfig(server);
    CCGSLServerManager::instance().notifyChanged();
}

void CCGSLSteamServerRegistry::removeSteamServer(int globalIndex)
{
    json data = readGlobalRaw();
    json list = data["CCGSLServerList"];
    json removed = json::object();
    if (globalIndex >= 0 && globalIndex < static_cast<int>(list.size())) {
        removed = list[globalIndex];
        list.erase(static_cast<size_t>(globalIndex));
    }
    data["CCGSLServerList"] = list;
    writeGlobalRaw(data);
    // 删除独立配置(保留游戏文件)
    const std::string name = jsonString(removed, "name");
    if (!name.empty()) {
        std::error_code ec;
        std::filesystem::remove(
            std::filesystem::path(ccgsl::utf8ToWide(ccgsl::perServerConfigPath(name))), ec);
        ec.clear();
        std::filesystem::remove(
            std::filesystem::path(ccgsl::utf8ToWide(ccgsl::serverRootDir() + "/" + name + "/" + serverManagerDetail::kPerServerConfigName)), ec);
    }
    CCGSLServerManager::instance().notifyChanged();
}

json CCGSLSteamServerRegistry::buildSteamServer(const json &game, const std::string &serverName,
                                                const json &varValues) const
{
    // Total: called from the 部署 button click handler — an exception here
    // (broken egg data) would fail-fast the app.
    try {
    const std::string appid = jsonString(game, "appid");
    const std::string clientAppid = jsonString(game, "client_appid").empty()
        ? appid : jsonString(game, "client_appid");
    const std::string name = safeServerName(serverName, "SteamApp" + appid);

    std::vector<std::string> stopCommands;
    const json sc = game.value("stop_commands", json::array());
    if (sc.is_array()) {
        for (const auto &v : sc) {
            if (v.is_string()) {
                stopCommands.push_back(v.get<std::string>());
            }
        }
    }
    std::string stopMethod = jsonString(game, "stop_method");
    if (stopMethod.empty()) {
        stopMethod = "stdin";
    }
    json startupDone = game.value("startup_done", json());

    // 按变量值重新解析启动命令
    const auto cmd = CCGSLSteamEgg::resolveCommand(game, varValues);
    std::string program = cmd.first;
    std::vector<std::string> args = cmd.second;
    if (program.empty()) {
        program = jsonString(game, "program");
        const json a = game.value("args", json::array());
        if (a.is_array()) {
            for (const auto &v : a) {
                if (v.is_string()) {
                    args.push_back(v.get<std::string>());
                }
            }
        }
    }

    json extra{
        {"appid", appid},
        {"client_appid", clientAppid},
        {"game_key", jsonString(game, "key")},
        {"args", args},
        {"var_values", varValues},
        {"ports", game.value("ports", json::array())},
        {"tip", jsonString(game, "tip")},
        {"branch", jsonString(game, "branch")},
        {"anonymous", game.value("anonymous", true) == true},
        {"stop_commands", stopCommands},
        {"stop_method", stopMethod},
        {"startup_done", startupDone},
        {"rcon", game.value("rcon", json::object())},
        {"windows_install", game.value("windows_install", false) == true},
        {"direct_download", game.value("direct_download", json::object())},
        {"egg_file", jsonString(game, "egg_file")},
    };

    return json{
        {"name", name},
        {"core_file_name", program},
        {"java_path", ""},
        {"min_memory", 0},
        {"max_memory", 0},
        {"memory_unit", "M"},
        {"jvm_arg", json::array()},
        {"output_decoding", "utf-8"},
        {"input_encoding", "utf-8"},
        {"icon", "steam_" + clientAppid + ".jpg"},
        {"server_type", "steam"},
        {"extra_data", extra},
    };
    } catch (const std::exception& e) {
        CCGSL_LOG_ERROR("buildSteamServer 异常: " + std::string(e.what()));
        return json::object();
    } catch (...) {
        CCGSL_LOG_ERROR("buildSteamServer 未知异常");
        return json::object();
    }
}

json CCGSLSteamServerRegistry::buildSteamServerFromAppid(const std::string &appid,
                                                         const std::string &name) const
{
    try {
        const json all = CCGSLSteamEgg::games();
        json game = CCGSLSteamEgg::findGameByAppid(all, appid);
        if (game.empty()) {
            game = json{
                {"key", "appid-" + appid},
                {"appid", appid},
            };
        }
        return buildSteamServer(game, name);
    } catch (...) {
        return json::object();
    }
}

std::string CCGSLSteamServerRegistry::localIconPath(const std::string &appid, const std::string &key) const
{
    // 资源仓库(Gitee):候选文件名里第一个存在于仓库的返回 raw URL,不落盘。
    // 仓库 SteamIcons 命名规则为 egg-<key>.jpg;key 来自 egg 文件名去前缀。
    std::vector<std::string> candidates;
    if (!key.empty()) {
        candidates.push_back("egg-" + key + ".png");
        candidates.push_back("egg-" + key + ".jpg");
        candidates.push_back(key + ".png");
        candidates.push_back(key + ".jpg");
    }
    if (!appid.empty()) {
        candidates.push_back("egg-" + appid + ".png");
        candidates.push_back("egg-" + appid + ".jpg");
        candidates.push_back(appid + ".png");
        candidates.push_back(appid + ".jpg");
        candidates.push_back("steam_" + appid + ".jpg");
    }
    CCGSLAssetRepo::instance().ensureLoaded();
    const std::string url = CCGSLAssetRepo::instance().iconUrl(candidates);
    if (!url.empty()) {
        return url;
    }
    // 图标清单不可用(gitee API 目录接口被限流/403)时,按固定命名
    // 规则猜测 raw 地址;文件不存在时由图标缓存 404 容错(骨架占位)。
    return CCGSLAssetRepo::instance().guessIconUrl(key);
}

} // namespace ccgsl
