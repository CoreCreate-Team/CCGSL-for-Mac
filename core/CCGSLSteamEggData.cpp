#include "pch.h"
#include "CCGSLSteamEgg.h"

#include "CCGSLAssetRepo.h"
#include "CCGSLCommon.h"
#include "CCGSLConfigManager.h"
#include "CCGSLJsonSafe.h"
#include "CCGSLLogger.h"

#include <algorithm>
#include <regex>
#include <set>

namespace ccgsl {

#include "CCGSLSteamEggDetail.h"

json CCGSLSteamEgg::parseEgg(const json &raw, const std::string &filename)
{
    const json variables = jsonArray(raw, "variables");
    std::string name = trim(jsonString(raw, "name"));
    if (name.empty()) {
        name = safeStem(filename);
    }

    const std::string appid = extractAppid(raw);
    const std::string startup = jsonString(raw, "startup");
    const bool windowsInstall = isWindowsInstall(variables, startup);
    const json cfg = jsonObject(raw, "config");
    const std::string stop = jsonString(cfg, "stop");
    Command stopInfo = normalizeStop(stop);
    const json startupDone = parseStartupDone(jsonString(cfg, "startup"));

    // 分支(BETAID)
    std::string branch;
    for (const std::string &kw : {"BETAID", "BETA_ID"}) {
        branch = variableMapValue(variables, kw);
        if (!branch.empty()) {
            break;
        }
    }

    // 端口:只收集游戏连接端口;RCON/通讯端口(RCON_PORT 等)单独记录,
    // 不与连接端口混淆(collectGamePorts,见文件头)。
    json ports = collectGamePorts(variables);

    Command cmd = findExecutableAndArgs(startup, variables, json::object(), appid);

    const json override = pathOverride(appid);
    std::string stopMethod = stopInfo.first;
    std::vector<std::string> stopCommands = stopInfo.second;
    json done = startupDone;
    if (override.contains("stop_method")) {
        stopMethod = jsonString(override, "stop_method");
    }
    if (override.contains("startup_done")) {
        done = override["startup_done"];
    }
    const std::string clientAppid = jsonString(override, "client_appid").empty()
        ? jsonString(raw, "client_appid")
        : jsonString(override, "client_appid");

    // CCGSL 专属兼容块(ccgsl):直链部署(下载 zip 解压)、启动程序覆盖
    // (parseCcglBlock,见文件头)。
    json directDownload = parseCcglBlock(jsonObject(raw, "ccgsl"), cmd);

    // RCON 信息:优先路径特例(含 config_file),否则从 RCON_PORT 变量推导。
    json rconInfo = override.contains("rcon") && override["rcon"].is_object()
                        ? override["rcon"] : json::object();
    if (rconInfo.empty()) {
        rconInfo = rconFromPort(variableMapValue(variables, "RCON_PORT"));
    }

    json variableList = json::array();
    for (const auto &v : variables) {
        if (v.is_object()) {
            variableList.push_back(v);
        }
    }

    const std::string baseName = safeStem(filename);
    json game{
        {"key", baseName.empty() ? std::string("appid-") + appid : baseName},
        {"name_cn", name},
        {"name_en", name},
        {"appid", appid},
        {"client_appid", clientAppid},
        {"anonymous", true},
        {"branch", branch},
        {"ports", ports},
        {"tip", trim(jsonString(raw, "description"))},
        {"author", trim(jsonString(raw, "author"))},
        {"version", trim(jsonString(raw, "version"))},
        {"startup", startup},
        {"program", cmd.first},
        {"args", cmd.second},
        {"stop_commands", stopCommands},
        {"stop_method", stopMethod},
        {"startup_done", done},
        {"rcon", rconInfo},
        {"variables", variableList},
        {"windows_install", windowsInstall},
        {"direct_download", directDownload},
        {"egg_file", filename},
    };
    return game;
}

json CCGSLSteamEgg::builtinGames()
{
    json list = json::array();
    // 内置游戏定义参数包。
    struct GameDef {
        std::string key;
        std::string nameCn;
        std::string nameEn;
        std::string appid;
        std::string clientAppid;
        bool anonymous = true;
        std::vector<int> ports;
        std::string tip;
        std::string program;
        std::vector<std::string> args;
        std::vector<std::string> stopCommands;
        std::string stopMethod;
        std::string startupDone;
        json rcon = json::object();
    };
    const auto add = [&list](const GameDef &g) {
        json game{
            {"key", g.key},
            {"name_cn", g.nameCn},
            {"name_en", g.nameEn},
            {"appid", g.appid},
            {"client_appid", g.clientAppid},
            {"anonymous", g.anonymous},
            {"branch", ""},
            {"ports", g.ports},
            {"tip", g.tip},
            {"startup", ""},
            {"program", g.program},
            {"args", g.args},
            {"stop_commands", g.stopCommands},
            {"stop_method", g.stopMethod.empty() ? "stdin" : g.stopMethod},
            {"startup_done", g.startupDone},
            {"rcon", g.rcon},
            {"variables", json::array()},
            {"windows_install", false},
            {"egg_file", ""},
        };
        list.push_back(game);
    };
    add({"palworld", "幻兽帕鲁", "Palworld",
        "2394010", "1623730", true, {8211},
        "默认端口 UDP 8211，建议至少 4GB 内存。",
        "Pal\\Binaries\\Win64\\PalServer-Win64-Shipping-Cmd.exe",
        {"-port=8211", "-players=32"},
        {"shutdown"}, "", "",
        json{{"protocol", "source"},
             {"host", "127.0.0.1"},
             {"default_port", 25575},
             {"config_file", "Pal/Saved/Config/WindowsServer/PalWorldSettings.ini"}}});
    add({"valheim", "英灵神殿", "Valheim",
        "896660", "892970", true, {2456, 2457, 2458},
        "默认端口 2456-2458，密码请在启动参数中修改。",
        "valheim_server.exe",
        {"-nographics", "-batchmode", "-port", "2456", "-name", "CCSL Server",
         "-world", "Dedicated", "-password", "changeme"},
        {"shutdown"}});
    add({"terraria", "泰拉瑞亚", "Terraria",
        "105600", "105600", false, {7777},
        "需要正版账户登录（SteamCMD 会提示输入），配置文件 serverconfig.txt。",
        "TerrariaServer.exe",
        {"-config", "serverconfig.txt"},
        {"exit"}});
    add({"7_days_to_die", "七日杀", "7 Days to Die",
        "294420", "251570", true, {26900, 26901, 26902, 26903},
        "默认端口 26900-26903，配置文件 serverconfig.xml。",
        "7DaysToDieServer.exe",
        {"-configfile=serverconfig.xml"}, {"shutdown"}});
    add({"ark_survival_evolved", "方舟：生存进化", "ARK: Survival Evolved",
        "376030", "346110", true, {7777, 7778, 27015, 27020},
        "第一次启动需要较长时间生成地图，建议预留大量磁盘空间。",
        "ShooterGame\\Binaries\\Win64\\ShooterGameServer.exe",
        {"TheIsland?listen?SessionName=CCSL?MaxPlayers=10?Port=7777?QueryPort=27015",
         "-server", "-log"},
        {"quit"}});
    add({"rust", "腐蚀", "Rust",
        "258550", "252490", true, {28015, 28016},
        "推荐至少 12GB 内存，第一次启动生成地图可能较慢。",
        "RustDedicated.exe",
        {"-batchmode", "+server.port", "28015", "+server.level", "Procedural Map",
         "+server.seed", "1234", "+server.worldsize", "4000", "+server.maxplayers", "10",
         "+server.hostname", "CCSL Server", "+rcon.port", "28016", "+rcon.password",
         "changeme", "+rcon.web", "1"},
        {"quit"}});
    add({"counter_strike_2", "反恐精英 2", "Counter-Strike 2",
        "730", "730", true, {27015},
        "需要 Game Server Login Token (GSLT)，通过参数 +sv_setsteamaccount 传入。",
        "game\\bin\\win64\\cs2.exe",
        {"-dedicated", "+map", "de_dust2"},
        {"quit"}});
    add({"left_4_dead_2", "求生之路 2", "Left 4 Dead 2",
        "222860", "550", true, {27015},
        "默认端口 27015，需要正版游戏账户（匿名下载后运行需账号校验）。",
        "srcds.exe",
        {"-console", "-game", "left4dead2", "-port", "27015", "+map", "c1m1_hotel"},
        {"quit"}});
    add({"dont_starve_together", "饥荒：联机版", "Don't Starve Together",
        "343050", "322330", true, {10999, 11000},
        "需要先准备 cluster 目录与 token，配置较复杂。",
        "bin\\dontstarve_dedicated_server_nullrenderer.exe",
        {"-console"}, {"c_shutdown()"}});
    add({"project_zomboid", "僵尸毁灭工程", "Project Zomboid",
        "380870", "108600", true, {16261, 16262},
        "Windows 下通过 StartServer64.bat 启动，端口 16261-16262。",
        "StartServer64.bat", {}, {"quit"}});
    add({"satisfactory", "幸福工厂", "Satisfactory",
        "1690800", "526870", true, {7777, 15000, 15777},
        "默认端口 7777 (UDP)，需先创建服务器配置。",
        "Engine\\Binaries\\Win64\\FactoryServer-Win64-Shipping-Cmd.exe",
        {"FactoryGame", "-unattended"},
        {"quit", "exit"}, "ctrl_c",
        "Game Engine Initialized"});
    add({"subnautica", "深海迷航", "Subnautica",
        "264710", "264710", false, {11000},
        "需要 Nitrox 联机模组与 Steam 正版账户登录。",
        "nitrox\\NitroxServer-Subnautica.exe",
        {}, {"stop"}});
    add({"the_front", "前线", "The Front",
        "2334200", "2285150", true, {27015, 27016},
        "默认端口 27015-27016 (UDP)。",
        "TheFrontServer.exe",
        {}, {"quit"}});
    add({"the_isle", "恐龙岛", "The Isle",
        "412680", "376210", true, {7777, 7778, 27015},
        "默认端口 7777/7778 (UDP)。",
        "TheIsleServer.exe",
        {}, {"quit"}});
    return list;
}

json CCGSLSteamEgg::games()
{
    // 资源仓库(Gitee)内存缓存。
    auto& repo = CCGSLAssetRepo::instance();
    repo.ensureLoaded();
    json games = json::array();
    try {
        // 去除重复 egg:同 AppID 只保留"基础版"(变体后缀如 -proton/-staging/
        // -exiled/-arm64/-bepinex/-torch/-java 排在后面,基础版优先)。
        const auto variantPriority = [](const std::string& file) {
            static const std::vector<std::string> kVariant = {
                "-proton", "-staging", "-exiled", "-arm64", "-bepinex", "-torch", "-java",
            };
            const std::string low = toLower(file);
            for (const auto& v : kVariant) {
                if (low.find(v) != std::string::npos) {
                    return 1;
                }
            }
            return 0;
        };
        std::vector<std::string> files = repo.eggNames();
        std::stable_sort(files.begin(), files.end(), [&](const std::string& a, const std::string& b) {
            const int pa = variantPriority(a);
            const int pb = variantPriority(b);
            if (pa != pb) {
                return pa < pb;
            }
            return a < b;
        });
        // 过滤/去重规则:
        // 1) 必须有 AppID(SteamCMD)或 ccgsl.download_url(直链部署),否则
        //    CCGSL 无法部署该 egg,直接跳过;
        // 2) 同一 AppID 允许并存多个版本(变体 egg,如 Palworld / Palworld
        //    Proton / Rust / Rust Staging),仅剔除「同名 + 同 AppID」的完全
        //    重复条目(同 AppID 不同名的 egg 全部展示);
        // 3) 无 AppID 的直链 egg 按名称去重。
        std::set<std::string> seenKeys;
        for (const std::string& file : files) {
            const std::string content = repo.eggText(file);
            if (content.empty()) {
                continue;
            }
            try {
                const json doc = json::parse(content);
                if (!doc.is_object()) {
                    continue;
                }
                json game = parseEgg(doc, file);
                const std::string appid = jsonString(game, "appid");
                const json direct = jsonObject(game, "direct_download");
                const bool hasDirect = direct.is_object()
                    && !jsonString(direct, "url").empty();
                // 无 AppID 且无直链的 egg 一律不收 —— 这段**与桌面端逐字一致**
                // (Windows 仓库 core/CCGSLSteamEggData.cpp,提交 a9255db):
                // 桌面端 Steam 页的列表就是 CCGSLSteamService::games() →
                // CCGSLSteamEgg::games(),界面层不再做 AppID 过滤,所以"哪些款能上蒸汽页"
                // 这件事**只由这条规则决定**。
                // [macOS] 本副本曾把这里改成"保留并标 non_steam"(为了让兼容性列表覆盖
                // 全部 egg),结果是 Steam 页混进了 98 款非 Steam egg(Bungeecord/
                // Paper/Fabric/Forge/Vanilla/Bedrock/PocketMine/直链款…),与桌面端
                // 不一致 —— 现已改回桌面端行为。需要"全部 egg 的视图"时另开数据入口,
                // 不要动这条规则(它决定的是两端数量能否对齐)。
                if (appid.empty() && !hasDirect) {
                    CCGSL_LOG_INFO("egg 跳过: " + file + " 无 AppID 且无直链下载地址");
                    continue;
                }
                const std::string nameCn = jsonString(game, "name_cn");
                const std::string dedupeKey = toLower(appid + "|" + nameCn);
                if (!seenKeys.insert(dedupeKey).second) {
                    CCGSL_LOG_INFO("egg 去重: 跳过 " + file + " (同名同 AppID 重复)");
                    continue;
                }
                games.push_back(game);
            } catch (...) {
                continue;
            }
        }
    } catch (...) {
        games = json::array();
    }
    if (games.empty()) {
        return builtinGames();
    }
    // 仓库个别文件被平台拦截(如 451)导致缺失时,按 AppID 合并内置兜底条目。
    const json builtin = builtinGames();
    if (builtin.is_array()) {
        for (const auto& b : builtin) {
            const std::string bAppid = jsonString(b, "appid");
            bool exists = false;
            for (const auto& g : games) {
                if (jsonString(g, "appid") == bAppid) {
                    exists = true;
                    break;
                }
            }
            if (!exists && !bAppid.empty()) {
                games.push_back(b);
            }
        }
    }
    std::sort(games.begin(), games.end(), [](const json &a, const json &b) {
        return toLower(jsonString(a, "name_cn")) < toLower(jsonString(b, "name_cn"));
    });
    return games;
}

} // namespace ccgsl

