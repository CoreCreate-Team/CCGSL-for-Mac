#include "pch.h"
#include "CCGSLSteamEgg.h"

#include "CCGSLAssetRepo.h"
#include "CCGSLCommon.h"
#include "CCGSLFileUtils.h"
#include "CCGSLJsonSafe.h"
#include "CCGSLLogger.h"

#include <algorithm>
#include <cctype>
#include <filesystem>
#include <regex>
#include <set>

namespace ccgsl {

#include "CCGSLSteamEggDetail.h"

bool CCGSLSteamEgg::isUnityGame(const std::string &appid)
{
    // Unity 引擎独立服务器:默认需要 -nographics -batchmode 抑制图形窗口。
    // 7 Days to Die = 294420(Server Core 上曾弹独立终端窗口的生产反馈)。
    return appid == "294420";
}

std::string CCGSLSteamEgg::variableMapValue(const json &variables, const std::string &env)
{
    if (!variables.is_array()) {
        return std::string();
    }
    for (const auto &v : variables) {
        if (iequals(jsonString(v, "env_variable"), env)) {
            return jsonString(v, "default_value");
        }
    }
    return std::string();
}

std::string CCGSLSteamEgg::extractAppid(const json &raw)
{
    // CCGSL 专属兼容块优先:ccgsl.appid 显式声明(用于无 SteamCMD 变量的
    // egg,例如泰拉瑞亚/tShock 等直链安装的服务器)。
    const std::string ccgslAppid = jsonString(jsonObject(raw, "ccgsl"), "appid");
    if (!ccgslAppid.empty()) {
        return ccgslAppid;
    }
    const json variables = jsonArray(raw, "variables");
    for (const std::string &kw : {"APPID", "APP_ID", "STEAM_ID"}) {
        for (const auto &v : variables) {
            const std::string env = jsonString(v, "env_variable");
            if (containsCI(env, kw)) {
                const std::string val = variableMapValue(variables, env);
                if (!val.empty()) {
                    return val;
                }
            }
        }
    }
    const std::string script =
        jsonString(jsonObject(jsonObject(raw, "scripts"), "installation"), "script");
    static const std::regex re("\\+app_update\\s+(\\d+)");
    std::smatch m;
    if (std::regex_search(script, m, re)) {
        return m[1].str();
    }
    return std::string();
}

bool CCGSLSteamEgg::isWindowsInstall(const json &variables, const std::string &startup)
{
    const std::string winFlag = trim(variableMapValue(variables, "WINDOWS_INSTALL"));
    if (winFlag == "1") {
        return true;
    }
    const std::string low = toLower(startup);
    return low.find(".exe") != std::string::npos || low.find(".bat") != std::string::npos
        || low.find(".cmd") != std::string::npos || low.find("wine") != std::string::npos
        || low.find("proton") != std::string::npos;
}

json CCGSLSteamEgg::parseStartupDone(const std::string &cfgStartup)
{
    if (trim(cfgStartup).empty()) {
        return json("");
    }
    try {
        const json doc = json::parse(cfgStartup);
        if (doc.is_object() && doc.contains("done")) {
            const json done = doc["done"];
            if (done.is_string()) {
                return done.get<std::string>();
            }
            if (done.is_array()) {
                std::vector<std::string> list;
                for (const auto &v : done) {
                    list.push_back(jsonValueToString(v));
                }
                return list;
            }
        }
    } catch (...) {
    }
    // 宽松兜底: "done": ...
    static const std::regex re(
        "\"done\"\\s*:\\s*(\\[.*?\\]|\"(?:[^\"\\\\]|\\\\.)*\"|true|false)");
    std::smatch m;
    if (std::regex_search(cfgStartup, m, re)) {
        const std::string rawVal = m[1].str();
        if (!rawVal.empty() && rawVal[0] == '"') {
            // 字符串(去除引号,反转义)
            std::string s = rawVal.substr(1, rawVal.size() - 2);
            replaceAll(s, "\\\"", "\"");
            replaceAll(s, "\\\\", "\\");
            return s;
        }
        if (!rawVal.empty() && rawVal[0] == '[') {
            try {
                const json d = json::parse(rawVal);
                if (d.is_array()) {
                    std::vector<std::string> list;
                    for (const auto &v : d) {
                        list.push_back(jsonValueToString(v));
                    }
                    return list;
                }
            } catch (...) {
            }
        }
        return rawVal;
    }
    return json("");
}

CCGSLSteamEgg::Command CCGSLSteamEgg::normalizeStop(const std::string &stop)
{
    const std::string s = trim(stop);
    if (s.empty()) {
        return {"stdin", {}};
    }
    std::string cleaned = s;
    cleaned.erase(std::remove(cleaned.begin(), cleaned.end(), '^'), cleaned.end());
    if (cleaned == "C") {
        return {"ctrl_c", {}};
    }
    return {"stdin", {s}};
}

std::string CCGSLSteamEgg::substituteVariables(const std::string &startup, const json &variables,
                                               const json &values)
{
    static const std::regex re("\\{\\{\\s*([A-Za-z0-9_]+)\\s*\\}\\}");
    std::string result;
    size_t last = 0;
    for (std::sregex_iterator it(startup.begin(), startup.end(), re), end; it != end; ++it) {
        result += startup.substr(last, static_cast<size_t>(it->position()) - last);
        const std::string name = (*it)[1].str();
        std::string value;
        if (values.is_object()) {
            auto f = values.find(name);
            if (f != values.end()) {
                if (f->is_string()) {
                    value = f->get<std::string>();
                } else if (!f->is_null()) {
                    value = f->dump();
                }
            }
        }
        if (value.empty()) {
            value = variableMapValue(variables, name);
        }
        result += value;
        last = static_cast<size_t>(it->position()) + static_cast<size_t>(it->length());
    }
    result += startup.substr(last);
    return result;
}

std::string CCGSLSteamEgg::stripShellSyntax(const std::string &startup)
{
    static const std::regex re1("\\$\\(\\([^)]*\\)\\)");
    static const std::regex re2("\\$\\([^)]*\\)");
    static const std::regex re3("\\[\\[[^\\]]*\\]\\]");
    static const std::regex re4("\\$\\{[^}]*\\}");
    static const std::regex re5("\\$\\w+");
    static const std::regex re6("[;|&<>]");

    std::string s = startup;
    s = std::regex_replace(s, re1, " ");
    s = std::regex_replace(s, re2, " ");
    s = std::regex_replace(s, re3, " ");
    s = std::regex_replace(s, re4, " ");
    s = std::regex_replace(s, re5, " ");
    replaceAll(s, "2>&1", " ");
    replaceAll(s, "2>&2", " ");
    replaceAll(s, "&&", " ");
    replaceAll(s, "||", " ");
    s = std::regex_replace(s, re6, " ");
    return s;
}

std::vector<std::string> CCGSLSteamEgg::tokenize(const std::string &startup)
{
    return shlexSplit(stripShellSyntax(startup));
}

std::string CCGSLSteamEgg::linuxToWindowsPath(const std::string &program)
{
    std::string p = std::regex_replace(program, kContainerPrefix, "");
    if (p.find("-Linux-Shipping") != std::string::npos) {
        replaceAll(p, "Binaries/Linux/", "Binaries/Win64/");
        replaceAll(p, "-Linux-Shipping", "-Win64-Shipping.exe");
        replaceAll(p, "/", "\\");
        return p;
    }
    if (p.find("_Linux") != std::string::npos || p.find("/Linux/") != std::string::npos) {
        replaceAll(p, "/Linux/", "/Win64/");
        replaceAll(p, "_Linux", "_Win64");
        if (!endsWithCI(p, ".exe") && !endsWithCI(p, ".bat") && !endsWithCI(p, ".cmd")) {
            p += ".exe";
        }
        replaceAll(p, "/", "\\");
        return p;
    }
    if (endsWith(p, ".x86_64")) {
        std::string base = p.substr(0, p.size() - 7);
        replaceAll(base, "/", "\\");
        return base + ".exe";
    }
    if (p.find("/linux_x64/") != std::string::npos || p.find("/linux64/") != std::string::npos) {
        replaceAll(p, "/linux_x64/", "/win_x64/");
        replaceAll(p, "/linux64/", "/win64/");
        if (!endsWithCI(p, ".exe") && !endsWithCI(p, ".bat") && !endsWithCI(p, ".cmd")) {
            p += ".exe";
        }
        replaceAll(p, "/", "\\");
        return p;
    }
    if (p.find("/linuxsteamrt64/") != std::string::npos) {
        replaceAll(p, "/linuxsteamrt64/", "/win64/");
        if (!endsWithCI(p, ".exe") && !endsWithCI(p, ".bat") && !endsWithCI(p, ".cmd")) {
            p += ".exe";
        }
        replaceAll(p, "/", "\\");
        return p;
    }
    if (endsWith(p, "srcds_run")) {
        return p.substr(0, p.size() - 9) + "srcds.exe";
    }
    const std::string low = toLower(p);
    if (endsWith(low, ".exe") || endsWith(low, ".bat") || endsWith(low, ".cmd")) {
        replaceAll(p, "/", "\\");
        return p;
    }
    if (!p.empty() && p[0] != '-') {
        replaceAll(p, "/", "\\");
        return p + ".exe";
    }
    return std::string();
}

CCGSLSteamEgg::Command CCGSLSteamEgg::findExecutableAndArgs(const std::string &startup,
                                                            const json &variables,
                                                            const json &values,
                                                            const std::string &appid)
{
    const json override = pathOverride(appid);
    if (override.contains("program")) {
        std::vector<std::string> args;
        const json a = override.value("args", json::array());
        if (a.is_array()) {
            for (const auto &x : a) {
                if (x.is_string()) {
                    args.push_back(x.get<std::string>());
                }
            }
        }
        return {jsonString(override, "program"), args};
    }

    const std::string substituted = substituteVariables(startup, variables, values);
    const std::vector<std::string> tokens = tokenize(substituted);

    std::string program;
    std::vector<std::string> args;
    int i = 0;
    const int n = static_cast<int>(tokens.size());
    bool skipNext = false;
    for (; i < n; ++i) {
        const std::string tok = tokens[i];
        if (skipNext) {
            skipNext = false;
            continue;
        }
        const std::string low = toLower(tok);
        if (std::find(kWrapperPrograms.begin(), kWrapperPrograms.end(), low) != kWrapperPrograms.end()) {
            ++i;
            if (low == "proton" && i < n && toLower(tokens[i]) == "run") {
                ++i;
            }
            while (i < n && !tokens[i].empty() && tokens[i][0] == '-') {
                ++i;
            }
            --i;
            continue;
        }
        const size_t eq = tok.find('=');
        if (eq != std::string::npos && eq > 0) {
            const std::string key = tok.substr(0, eq);
            bool ident = !key.empty();
            for (const char c : key) {
                if (!(std::isalnum(static_cast<unsigned char>(c)) || c == '_')) {
                    ident = false;
                    break;
                }
            }
            if (ident) {
                if (tok.size() == eq + 1) {
                    skipNext = true;
                }
                continue;
            }
        }
        program = tok;
        break;
    }
    if (program.empty()) {
        return {std::string(), std::vector<std::string>()};
    }

    const std::string lowProgram = toLower(program);
    if (endsWith(lowProgram, ".exe") || endsWith(lowProgram, ".bat") || endsWith(lowProgram, ".cmd")) {
        std::string p = std::regex_replace(program, kContainerPrefix, "");
        replaceAll(p, "/", "\\");
        program = p;
    } else {
        program = linuxToWindowsPath(program);
    }

    for (int j = i + 1; j < n; ++j) {
        const std::string tok = tokens[j];
        const std::string low = toLower(tok);
        if (std::find(kShellStopwords.begin(), kShellStopwords.end(), low) != kShellStopwords.end()
            || startsWith(low, "--pid=")) {
            break;
        }
        if (startsWith(tok, "./") || startsWith(tok, "/home/container")
            || startsWith(tok, "/mnt/server")) {
            break;
        }
        static const std::regex assign1("^[A-Za-z_][A-Za-z0-9_]*=\\$");
        static const std::regex assign2("^[A-Za-z0-9_.\\-]+=$");
        if (std::regex_search(tok, assign1) || std::regex_search(tok, assign2)) {
            continue;
        }
        args.push_back(tok);
    }
    args.erase(std::remove(args.begin(), args.end(), "2>"), args.end());
    args.erase(std::remove(args.begin(), args.end(), ">"), args.end());
    args.erase(std::remove(args.begin(), args.end(), ">>"), args.end());
    args.erase(std::remove(args.begin(), args.end(), "<"), args.end());
    return {program, args};
}

json CCGSLSteamEgg::findGameByAppid(const json &games, const std::string &appid)
{
    if (games.is_array()) {
        for (const auto &v : games) {
            if (jsonString(v, "appid") == appid) {
                return v;
            }
        }
    }
    return json::object();
}

json CCGSLSteamEgg::rconFallback(const std::string &appid)
{
    if (appid.empty()) {
        return json::object();
    }
    try {
        const json game = findGameByAppid(games(), appid);
        const json rcon = game.is_object() ? game.value("rcon", json::object()) : json::object();
        return rcon.is_object() ? rcon : json::object();
    } catch (...) {
        return json::object();
    }
}

json CCGSLSteamEgg::editableVariables(const json &game)
{
    json result = json::array();
    const json variables = jsonArray(game, "variables");
    for (const auto &v : variables) {
        bool userViewable = false;
        if (v.is_object()) {
            auto it = v.find("user_viewable");
            if (it != v.end() && it->is_boolean()) {
                userViewable = it->get<bool>();
            }
        }
        if (userViewable) {
            result.push_back(v);
        }
    }
    return result;
}

CCGSLSteamEgg::Command CCGSLSteamEgg::resolveCommand(const json &game, const json &varValues)
{
    json variables = json::array();
    const json vars = jsonArray(game, "variables");
    for (const auto &v : vars) {
        if (v.is_object()) {
            variables.push_back(v);
        }
    }
    return findExecutableAndArgs(jsonString(game, "startup"), variables, varValues,
                                 jsonString(game, "appid"));
}

} // namespace ccgsl
