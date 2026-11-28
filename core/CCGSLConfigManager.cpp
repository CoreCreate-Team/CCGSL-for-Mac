#include "pch.h"
#include "CCGSLConfigManager.h"

#include "CCGSLFileUtils.h"
#include "CCGSLCommon.h"
#include "CCGSLLogger.h"

#include <ctime>        // 备份名里的时间戳(std::time / localtime_s / strftime)

#ifndef _WIN32
#include <sys/stat.h>   // 备份文件的 mode 保真(Windows 没有 POSIX mode,这段只在非 Windows 编译)
#endif

namespace ccgsl {

namespace {

/// 最近一次"配置不可解析、已在覆盖前备份"的备份文件路径(空 = 没发生过)。
/// 由 bridge 暴露给前端(`ccgsl_config_corrupt_backup_path()`),让界面/自检能如实报出来。
std::string g_lastCorruptBackup;

/// 配置里那份"不可解析的原字节"要落的备份名:`<原名>.corrupt-<yyyyMMdd-HHMMSS>`
/// (同一秒里撞名就再加 -1 / -2 …)。Windows / macOS 两边都能用的写法。
std::string corruptBackupPathFor(const std::string& configPath)
{
    const std::time_t t = std::time(nullptr);
    std::tm tm{};
    localtime_s(&tm, &t);
    char stamp[32] = {0};
    std::strftime(stamp, sizeof(stamp), "%Y%m%d-%H%M%S", &tm);
    const std::string base = configPath + ".corrupt-" + stamp;
    if (!fileExists(base)) {
        return base;
    }
    for (int i = 1; i < 100; ++i) {
        const std::string cand = base + "-" + std::to_string(i);
        if (!fileExists(cand)) {
            return cand;
        }
    }
    return base + "-x";
}

} // namespace

CCGSLConfigManager& CCGSLConfigManager::instance()
{
    static CCGSLConfigManager manager;
    return manager;
}

/// 把**默认键表**补进 `root`(原地),并做一次性旧键迁移;返回"是否发生了改动"。
/// 第 12 轮:这段原来整段长在 `initialize()` 里;抽出来之后 `initialize()`(真写盘)与
/// `initializeWouldWriteAt()`(只读预检)用的是**同一份**判定,不会出现"预检说不会写、
/// 真跑却写了"的走偏。行为与原实现逐字一致。
static bool seedDefaultsInto(json& root)
{
    // default key table: group -> {key: default}
    const json defaults = {
        {"Server", {
             {"autoRunLastServer", false},
             {"autoStartServers", "[]"},
             {"acceptAllMojangEula", false},
             {"sendStopInsteadOfKill", true},
             {"restartServerWhenCrashed", false},
             {"dirPromptDone", false}, // 首次开服目录选择弹窗是否已完成
         }},
        {"Steam", {
             {"steamGridDbApiKey", ""},
             {"steamCmdPath", ""},
         }},
        {"ConfigureServer", {
             {"newServerType", "Default"},
             {"onlySaveGlobalServerConfig", false},
             {"clearAllNewServerConfigInProgram", false},
         }},
        {"Download", {
             {"downloadSource", "CoreYun"},
             {"useBMCLAPI", true},
             {"useBMCLAPIForForge", true},
             {"useBMCLAPIForNeoForge", true},
             {"alwaysAskSaveDirectory", false},
             {"saveSameFileException", "ask"},
             {"downloadThreads", 16},
             {"forceParallelDownload", false},
         }},
        {"ModpackConverter", {
             {"CurseForgeApiKey", ""},
             {"MirrorBmclapi", true},
             {"FilterHashModrinth", true},
             {"FilterMixin", true},
             {"FilterMcmod", false},
             {"FilterCommunityDb", false},
             {"CommunityDbUrl", ""},
         }},
        {"Console", {
             {"outputDeEncoding", "ansi"},
             {"inputDeEncoding", "follow"},
             {"quickMenu", true},
             {"clearConsoleWhenStopServer", false},
         }},
        {"QFluentWidgets", {
             {"ThemeMode", 2}, // 0=Light 1=Dark 2=Auto
             {"ThemeColor", "#19e8a2"},
         }},
        {"Software", {
             {"startOnStartup", false},
             {"language", "zh_CN"},
             {"devMode", false},
         }},
        {"Other", {
             {"enableExperimentalFeatures", false},
             {"lastServer", ""},
             {"oldExecuteable", ""},
             {"updateRepo", "shanghai-xinchuang-and-network/ccgsl"},
             {"updateBase", "https://gitee.com"},
         }},
        {"MCP", {
             {"enabled", true},
             {"port", 8700},
         }},
        {"AiDirect", {
             // AI 服务器助手:用户自备 OpenAI 兼容服务的地址/模型/Key。
             {"baseUrl", "https://api.deepseek.com"},
             {"apiKey", ""},
             {"model", "deepseek-chat"},
             {"prompt", ""},
             // 官方 AI 服务器(ccgsl-ai.coreyun.net)服务条款是否已接受。
             {"officialTermsAccepted", false},
         }},
        // 云存档(桌面端 core/CCGSLConfigDefaults.cpp:104-143 的同名组,**键名逐字照抄**
        // ⇒ 跨端配置可互换)。语义要点:
        //   · baseUrl 默认留空,**空不表示"未配置"**而是"用官方默认"(官方域名是编译期
        //     常量,在 App/CloudSave.swift;取值链 = 运行期覆盖 → 官方域常量)。
        //   · appKey **没有兜底**(空 = 无):遵守"源码里不出现任何第三方地址/Key"。
        //   · transferBaseUrl 是**只做字节**的传输域(留空 ⇒ 官方 saves 域)。
        //   · clientId 是三方(站点/服务端/客户端)共用的身份常量,空 ⇒ 回退默认,
        //     **绝不留空**(空值必然 invalid_grant 且会把短信白花掉)。
        {"Cloud", {
             {"baseUrl", ""},
             {"appKey", ""},
             {"transferBaseUrl", ""},
             {"clientId", "ccgsl-desktop"},
             // --- 自动备份日程(配置语义在这一层;调度器本体是 STAGE 2)---
             {"autoBackupEnabled", false},
             {"dailyAt", "04:00"},   // 每日备份时刻(HH:MM,本地时间)
             {"intervalMinutes", 0}, // >0 时按间隔备份;两者都配时**以间隔为准**
             {"keepCount", 7},       // 保留份数(0 = 不清理)
             {"servers", "[]"},      // 参与自动备份的服务器名 JSON 数组(空 = 全部)
             // --- 备份内容勾选(默认 = SPEC 第 6 节的默认包含项)---
             {"includeWorlds", true},
             {"includeMods", true},
             {"includePlugins", true},
             {"includeConfig", true},
             {"includeLibraries", false},
             {"includeVersions", false},
             {"includeCoreJar", false},
             {"includeRunningData", false},
             // 额外包含/排除的相对路径(JSON 数组字符串;与 Server.autoStartServers 同约定)
             {"extraIncludes", "[]"},
             {"extraExcludes", "[]"},
         }},
    };

    bool changed = false;
    for (auto& [group, keys] : defaults.items()) {
        json& groupObj = root[group];
        if (!groupObj.is_object()) {
            groupObj = json::object();
        }
        for (auto& [key, def] : keys.items()) {
            if (!groupObj.contains(key)) {
                groupObj[key] = def;
                changed = true;
            }
        }
    }

    // 一次性迁移:旧版「AI 分析器」(AIAnalyzer 组)并入「AI 服务器助手」(AiDirect 组)。
    // AiDirect 已有值时不动,避免覆盖用户新配置。
    {
        const json old = (root.contains("AIAnalyzer") && root["AIAnalyzer"].is_object())
                             ? root["AIAnalyzer"]
                             : json::object();
        json& direct = root["AiDirect"];
        if (old.is_object() && direct.is_object()) {
            const auto strOf = [](const json& obj, const char* key) {
                return (obj.is_object() && obj.contains(key) && obj[key].is_string())
                           ? obj[key].get<std::string>()
                           : std::string();
            };
            const bool directEmpty = trim(strOf(direct, "baseUrl")).empty()
                                     && trim(strOf(direct, "model")).empty()
                                     && trim(strOf(direct, "apiKey")).empty();
            if (directEmpty) {
                std::string apiKey = strOf(old, "apiKey");
                if (apiKey.empty()) {
                    // 旧版支持按模型存 apiKeys 表,迁移时取对应模型的 Key。
                    try {
                        const json apiKeys = json::parse(strOf(old, "apiKeys"));
                        if (apiKeys.is_object()) {
                            const std::string model = strOf(old, "model");
                            auto it = apiKeys.find(model);
                            if (it != apiKeys.end() && it->is_string()) {
                                apiKey = it->get<std::string>();
                            }
                        }
                    } catch (...) {
                    }
                }
                const std::string baseUrl = strOf(old, "baseUrl");
                const std::string model = strOf(old, "model");
                if (!baseUrl.empty() || !model.empty() || !apiKey.empty()) {
                    direct["baseUrl"] = baseUrl;
                    direct["model"] = model;
                    direct["apiKey"] = apiKey;
                    changed = true;
                }
            }
            if (trim(strOf(direct, "prompt")).empty() && !trim(strOf(old, "prompt")).empty()) {
                direct["prompt"] = strOf(old, "prompt");
                changed = true;
            }
        }
    }

    return changed;
}

void CCGSLConfigManager::load()
{
    const std::string path = dataPath("CCGSL/CCGSL_Config.json");
    const std::string content = readFile(path);
    if (content.empty()) {
        m_root = json::object();
        // 文件**在**、但读出来是空(0 字节配置):它同样会被默认值覆盖 ⇒ 也按"覆盖前先备份"处理。
        if (fileExists(path)) {
            m_corruptBytes.clear();
            m_corruptPending = true;
        }
        return;
    }
    try {
        auto parsed = json::parse(content);
        if (parsed.is_object()) {
            m_root = parsed;
            return;
        }
        // 解析成功但不是对象(数组 / 标量):同样是"异形配置",会被整份换掉 ⇒ 备份原字节。
        m_root = json::object();
    } catch (...) {
        m_root = json::object();
    }
    m_corruptBytes = content;
    m_corruptPending = true;
}

/// 覆盖盘上那份不可解析配置**之前**落备份(只在 `load()` 判定过不可解析时做一次)。
void CCGSLConfigManager::backupCorruptOnce()
{
    if (!m_corruptPending) {
        return;
    }
    m_corruptPending = false;   // 只做一次:同一进程里再 save 不再重复备份
    const std::string path = dataPath("CCGSL/CCGSL_Config.json");
    const std::string backup = corruptBackupPathFor(path);
    const bool ok = writeBytesFile(backup, m_corruptBytes);
#ifndef _WIN32
    // 权限保真:备份沿用原文件的 mode(没有就保持默认)。Windows 没有 POSIX mode,故仅非 Windows 编译。
    if (ok) {
        struct stat st {};
        if (::stat(path.c_str(), &st) == 0) {
            ::chmod(backup.c_str(), st.st_mode & 07777);
        }
    }
#endif
    if (ok) {
        g_lastCorruptBackup = backup;
        CCGSL_LOG_ERROR("配置不可解析:已在覆盖前备份原文件 → " + backup
                        + "(用户自建的组/键保留在备份里;程序随后用默认键重建配置)");
    } else {
        CCGSL_LOG_ERROR("配置不可解析,且备份失败(路径:" + backup + "):仍然继续,但原文件已被默认值覆盖");
    }
}

void CCGSLConfigManager::save()
{
    backupCorruptOnce();
    writeFile(dataPath("CCGSL/CCGSL_Config.json"), m_root.dump(2));
}

std::string CCGSLConfigManager::lastCorruptBackupPath()
{
    return g_lastCorruptBackup;
}

bool CCGSLConfigManager::initializeWouldWriteAt(const std::string& configPath)
{
    const std::string content = readFile(configPath);
    if (content.empty()) {
        return true;                       // 缺失 / 空 / 读不到 ⇒ 会写
    }
    json parsed;
    try {
        parsed = json::parse(content);
    } catch (...) {
        return true;                       // 不可解析 ⇒ 会被整份换成默认值
    }
    if (!parsed.is_object()) {
        return true;                       // 异形(数组 / 标量)⇒ 同上
    }
    return seedDefaultsInto(parsed);       // 缺默认键 / 需要旧键迁移 ⇒ 会写回
}

void CCGSLConfigManager::initialize()
{
    std::lock_guard<std::mutex> lock(m_mutex);
    load();

    if (seedDefaultsInto(m_root)) {
        save();
    }
}


json jsonValueOrDefault(const json& root, const std::string& group, const std::string& key, const json& def)
{
    auto g = root.find(group);
    if (g == root.end() || !g->is_object()) {
        return def;
    }
    auto k = g->find(key);
    if (k == g->end()) {
        return def;
    }
    return *k;
}

std::string CCGSLConfigManager::value(const std::string& group, const std::string& key, const std::string& defaultValue) const
{
    std::lock_guard<std::mutex> lock(m_mutex);
    const json v = jsonValueOrDefault(m_root, group, key, json(defaultValue));
    if (v.is_string()) {
        return v.get<std::string>();
    }
    return v.dump();
}

/// 第 13 轮(H1):只读地从**盘上那份配置**取 `Software.devMode`。返回值 = "判定得出来吗"。
/// 语义与 `boolValue("Software","devMode",false)` 逐字一致(非布尔值 ⇒ 默认 false),
/// 唯一区别是数据来源 —— 这里读文件,不读那个在护栏调用点还没 `load()` 过的单例。
bool CCGSLConfigManager::devModeAt(const std::string& configPath, bool& devMode)
{
    devMode = false;
    const std::string content = readFile(configPath);
    if (content.empty()) {
        return false;                      // 缺失 / 0 字节 / 权限读不到 ⇒ 判定不了
    }
    json parsed;
    try {
        parsed = json::parse(content);
    } catch (...) {
        return false;                      // 不可解析 ⇒ 判定不了
    }
    if (!parsed.is_object()) {
        return false;                      // 异形(数组 / 标量)⇒ 判定不了
    }
    const json v = jsonValueOrDefault(parsed, "Software", "devMode", json(false));
    devMode = v.is_boolean() ? v.get<bool>() : false;   // 与 boolValue 同一条取值口径
    return true;
}

bool CCGSLConfigManager::boolValue(const std::string& group, const std::string& key, bool defaultValue) const
{
    std::lock_guard<std::mutex> lock(m_mutex);
    const json v = jsonValueOrDefault(m_root, group, key, json(defaultValue));
    return v.is_boolean() ? v.get<bool>() : defaultValue;
}

std::string CCGSLConfigManager::typeOf(const std::string& group, const std::string& key) const
{
    std::lock_guard<std::mutex> lock(m_mutex);
    // 键不存在时回空串(用 null 当哨兵:配置里本来也不该有这个键),而不是硬报一个 "null" 类型。
    const json v = jsonValueOrDefault(m_root, group, key, json());
    if (v.is_null()) return "";
    if (v.is_string()) return "string";
    if (v.is_boolean()) return "boolean";
    if (v.is_number()) return "number";
    if (v.is_object()) return "object";
    if (v.is_array()) return "array";
    return "";
}

int CCGSLConfigManager::intValue(const std::string& group, const std::string& key, int defaultValue) const
{
    std::lock_guard<std::mutex> lock(m_mutex);
    const json v = jsonValueOrDefault(m_root, group, key, json(defaultValue));
    return v.is_number_integer() ? v.get<int>() : defaultValue;
}

double CCGSLConfigManager::doubleValue(const std::string& group, const std::string& key, double defaultValue) const
{
    std::lock_guard<std::mutex> lock(m_mutex);
    const json v = jsonValueOrDefault(m_root, group, key, json(defaultValue));
    return v.is_number() ? v.get<double>() : defaultValue;
}

void CCGSLConfigManager::setValue(const std::string& group, const std::string& key, const json& value)
{
    std::function<void(const std::string&, const std::string&, const json&)> cb;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        json& groupObj = m_root[group];
        if (!groupObj.is_object()) {
            groupObj = json::object();
        }
        groupObj[key] = value;
        save();
        cb = m_changeCb;
    }
    if (cb) {
        cb(group, key, value);
    }
}

void CCGSLConfigManager::setString(const std::string& group, const std::string& key, const std::string& value)
{
    setValue(group, key, json(value));
}

void CCGSLConfigManager::setBool(const std::string& group, const std::string& key, bool value)
{
    setValue(group, key, json(value));
}

void CCGSLConfigManager::setInt(const std::string& group, const std::string& key, int value)
{
    setValue(group, key, json(value));
}

void CCGSLConfigManager::sync()
{
    std::lock_guard<std::mutex> lock(m_mutex);
    save();
}

void CCGSLConfigManager::setChangeCallback(std::function<void(const std::string&, const std::string&, const json&)> cb)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    m_changeCb = std::move(cb);
}

} // namespace ccgsl
