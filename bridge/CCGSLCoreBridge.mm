#import "CCGSLCoreBridge.h"

#include "bridge/CCGSLInstanceLock.h"
#include "compat/win_compat.h"
#include "core/CCGSLAssetRepo.h"
#include "core/CCGSLCommon.h"
#include "core/CCGSLConfigManager.h"
#include "core/CCGSLFileUtils.h"
#include "core/CCGSLLogger.h"
#include "core/CCGSLServerManager.h"
#include "core/CCGSLServerManagerUtils.h"   // serverconfig/ 等路径常量(只读预检复用同一份)
#include "core/CCGSLDownloadApi.h"
#include "core/CCGSLDownloadTask.h"
#include "core/CCGSLDownloadEntries.h"
#include "core/CCGSLJavaDetector.h"
#include "core/CCGSLSyncHttp.h"
#include "core/CCGSLI18n.h"
#include "core/CCGSLCloudInit.h"
#include "core/CCGSLJsonSafe.h"  // jsonString(平台过滤读取 egg_file)
#include "core/CCGSLForgeInstaller.h"
#include "core/CCGSLQuiltDistribution.h"
#include "core/CCGSLModpackConverter.h"
#include "core/CCGSLFolderImport.h"
#include "core/CCGSLMcSearch.h"
#include "core/CCGSLSkills.h"
#include "core/CCGSLZipUtils.h"   // 同步 GET(Adoptium 资产查询)
#include "core/CCGSLResourceMonitor.h"
#include "core/CCGSLScheduler.h"
#include "core/CCGSLServerErrorHandler.h"
#include "core/CCGSLServerProcess.h"
#include "core/CCGSLSteamEgg.h"
#include "core/CCGSLSystemInfo.h"
#include "core/CCGSLVersion.h"
#include "core/CCGSLVersionGenerated.h"

#include <execinfo.h>
#include <filesystem>
#include <cstdio>
#include <cstdlib>
#include <cctype>
#include <new>
#include <algorithm>
#include <chrono>
#include <map>
#include <mutex>
#include <thread>
#include <curl/curl.h>
#include <atomic>
#include <exception>
#include <spawn.h>
#include <fcntl.h>
#include <unistd.h>
#include <string>

// 核心源码目录来自构建宏 -DCCGSL_CORE_SOURCE_ROOT(不是环境变量),用于确认没跑分叉副本。
#ifndef CCGSL_CORE_SOURCE_ROOT
#define CCGSL_CORE_SOURCE_ROOT "(未注入:请通过 -DCCGSL_CORE_SOURCE_ROOT 传入)"
#endif

namespace {
std::string g_sourceRoot;
std::string g_dataRoot;
std::string g_lastError;
std::string g_status = "未初始化";
std::string g_serversJson;
bool g_initialized = false;

std::string g_serverError;
std::string g_serverOutput;
std::string g_lastCrashServer;
std::string g_lastCrashDetail;
std::mutex g_outputMutex;
std::map<std::string, std::string> g_outputBuffers;
std::map<std::string, std::string> g_takenBuffers;   // 返回给调用方的那份(桥持有)
bool g_listenerInstalled = false;

void installOutputListenerOnce();
void installStatsListenerOnce();
std::string takeOutput(const std::string& server);
}

extern "C" const char* ccgsl_core_version(void)
{
    return CCGSL_VERSION_TEXT;
}

extern "C" int ccgsl_core_compare_versions(const char* a, const char* b)
{
    if (a == nullptr || b == nullptr) {
        return 0;
    }
    return ccgsl::compareVersion(std::string(a), std::string(b));
}

extern "C" const char* ccgsl_core_source_root(void)
{
    if (g_sourceRoot.empty()) {
        g_sourceRoot = CCGSL_CORE_SOURCE_ROOT;
    }
    return g_sourceRoot.c_str();
}

extern "C" long long ccgsl_core_uptime_ms(void)
{
    return static_cast<long long>(GetTickCount64());
}

extern "C" int ccgsl_core_utf_roundtrip_selftest(const char* utf8)
{
    if (utf8 == nullptr) {
        return -1;
    }
    const std::u16string w = ccgsl_compat::utf8ToUtf16(utf8);
    const std::string back = ccgsl_compat::utf16ToUtf8(w.data(), static_cast<int>(w.size()));
    return back == utf8 ? 0 : 1;
}

// --- 第 12 轮 F2(a):数据根护栏的**只读预检** ------------------------------------------------
// 背景(独立审计 §3/§9.2):`--dump-servers` / `--errcheck` / `--space-check-test` /
// `--forge-progress-race-test` 自己确实不写盘,但它们都调 `ccgsl_core_init(nil)`,而 core init 会
// **建整棵数据根 + 补默认配置 + 补服务器列表**;配置不可解析时更是把用户配置整份换成默认值。
// 上一轮把它们当"只读"放进白名单,于是这四条在空根 / 半残根 / 坏配置的机器上真的写数据根。
//
// 这个函数**只读**地回答:"如果现在跑 core init,会不会写任何东西?"
//   0 = 一个字节都不会写;1 = 会写(或说不清)⇒ 护栏按"会写"拒绝。
// 判定逐条对齐 `ccgsl_core_init` → `initializeCCGSL()` → `CCGSLConfigManager::initialize()`
// 与 `CCGSLLogger::init()`:
//   ① 数据根与六个运行目录(Servers / SteamServers / serverconfig / CCGSL / CCGSL/Downloads /
//      CCGSL/Logs)必须都已存在 —— 否则 core 会 create_directories;
//   ② 不能存在遗留迁移源(ServersConfig/、CCGSL/ServersMeta/、Servers/<名>/CCGSLServerConfig.json)
//      —— 否则 core 会搬迁 / 删除文件;
//   ③ CCGSL/CCGSL_ServerList.json 必须存在、可解析、结构正确,且 serverconfig/ 里没有"列表里还没有"
//      的服务器(否则 core 会把列表写回);
//   ④ CCGSL/CCGSL_Config.json 必须存在、可解析、是对象、默认键齐全 —— 复用 core 自己的判定
//      (`CCGSLConfigManager::initializeWouldWriteAt()`,与真实写盘共用同一张默认键表);
//   ⑤ `Software.devMode` 必须为假 —— 开发模式会写日志文件头。
//      **第 13 轮 H1**:这一条原来用 `CCGSLConfigManager::instance().boolValue(...)` 读,而
//      `boolValue` 读的是 `m_root`,它只在 `load()`(= `initialize()` 里)之后才有内容 ——
//      护栏却在 `ccgsl_core_init` **之前**调本函数,于是这一条是**死代码**、恒 false。
//      审计实测:seeded decoy + `Software.devMode = true` ⇒ 本函数答"不会写"、护栏放行、
//      随后 core init 真的写出 `CCGSL/Logs/CCGSL_<日期>.log`。现在改成 `devModeAt(cfgPath,...)`
//      —— **从盘上那份配置只读地判定**,口径与 `boolValue` 逐字一致(只有 JSON 布尔 true 才算开)。
//   ⑥ **第 13 轮 H2**:`CCGSLLogger::init()` 的留存删除发生在 `if (!m_enabled) return;` **之前**,
//      所以 `devMode` 关着也会删:目录里有任何"名字以 `CCGSL_` 开头、含 `.log`、mtime 超过 14 天"
//      的文件 ⇒ core init 会删文件 = 写数据根。判据取自 logger 自己
//      (`CCGSLLogger::hasStaleLogToPrune()` + `logEntryIsPrunable()` + `kRetentionDays`),
//      与真实清理共用同一份名字/阈值,不会走偏。
// **fail-closed**:上面每一条只要**判定不出来**就返回 1(读不到配置 / 目录读不全 / 列表读不到…),
// 由护栏按"会写"拒绝 —— 拿不准就不放行。
// 本函数只做 is_directory / fileExists / readFile / json::parse / directory_iterator /
// last_write_time / is_regular_file:**一个字节都不写**
// (判据 T14l/T14n/T14o 用 decoy 树的逐文件 manifest 前后对比把这一点钉住)。
extern "C" int ccgsl_core_init_would_write(void)
{
    std::error_code ec;
    std::string root;
    if (const char* overrideRoot = getenv("CCGSL_DATA_ROOT");
        overrideRoot != nullptr && *overrideRoot != '\0') {
        root = std::string(overrideRoot);
    } else {
        const char* home = getenv("HOME");
        root = std::string(home != nullptr ? home : ".") + "/Library/Application Support/CCGSL";
    }
    const std::filesystem::path rootPath(ccgsl::utf8ToWide(root));
    if (!std::filesystem::is_directory(rootPath, ec)) {
        return 1;                                    // ① 根还不存在 ⇒ core 会建
    }
    const auto rel = [&](const std::string& sub) {
        return rootPath / std::filesystem::path(ccgsl::utf8ToWide(sub));
    };
    const char* kRuntimeDirs[] = {"Servers", "SteamServers",
                                  ccgsl::serverManagerDetail::kServersConfigDir,
                                  "CCGSL", "CCGSL/Downloads", "CCGSL/Logs"};
    for (const char* sub : kRuntimeDirs) {
        if (!std::filesystem::is_directory(rel(sub), ec)) {
            return 1;                                // ① 目录不全 ⇒ core 会建
        }
    }
    // ② 遗留迁移源:core 会搬迁并（成功后）删除它们。
    for (const char* legacy : {ccgsl::serverManagerDetail::kLegacyServersConfigDir,
                               ccgsl::serverManagerDetail::kLegacyServersMetaDir}) {
        if (std::filesystem::exists(rel(legacy), ec)) {
            return 1;
        }
    }
    for (const char* serverRoot : {"Servers", "SteamServers"}) {
        const auto dir = rel(serverRoot);
        if (!std::filesystem::is_directory(dir, ec)) {
            continue;
        }
        std::filesystem::directory_iterator it(dir, ec);
        if (ec) {
            return 1;                                // 看不全 ⇒ 说不清,按会写处理
        }
        for (const auto& entry : it) {
            if (!entry.is_directory(ec)) {
                continue;
            }
            const auto legacyCfg = entry.path()
                / std::filesystem::path(ccgsl::utf8ToWide(
                      ccgsl::serverManagerDetail::kPerServerConfigName));
            if (std::filesystem::exists(legacyCfg, ec)) {
                return 1;                            // 旧位置单服配置会被搬走 + 删掉
            }
        }
    }
    // ④ 配置路径(⑤ / ⑥ / ③ 都从它出发;与 core 的 `dataPath("CCGSL/CCGSL_Config.json")` 同一条)。
    const std::string cfgPath = root + "/CCGSL/CCGSL_Config.json";
    // ⑤ 开发模式(第 13 轮 H1):**从盘上那份配置读**,不经过还没 `load()` 过的单例。
    //    判定不出来(配置读不到 / 不可解析 / 不是对象)⇒ 按"会写"处理(fail-closed)。
    bool devMode = false;
    if (!ccgsl::CCGSLConfigManager::devModeAt(cfgPath, devMode)) {
        return 1;
    }
    if (devMode) {
        return 1;                                    // 开发模式 ⇒ core init 会写日志文件头
    }
    // ⑥ 日志留存(第 13 轮 H2):`CCGSLLogger::init()` 在 `if (!m_enabled) return;` **之前**就删掉
    //    超过 14 天的 `CCGSL_*.log` ⇒ 与 devMode 无关,一个过期日志就够让 core init 写数据根。
    //    判据是 logger 自己的那一份(名字 + 阈值同源)。目录读不到 ⇒ 它返回 true ⇒ 这里拒绝。
    if (ccgsl::CCGSLLogger::hasStaleLogToPrune(root + "/CCGSL/Logs")) {
        return 1;
    }
    // ③ 配置本体:缺失 / 不可解析 / 默认键缺失 ⇒ initialize() 会 save()。
    if (ccgsl::CCGSLConfigManager::initializeWouldWriteAt(cfgPath)) {
        return 1;
    }
    // ③ 服务器列表:缺失 / 不可解析 / 结构不对 ⇒ core 会写一份;列表里没有的服务器 ⇒ 会写回。
    const std::string listPath = root + "/CCGSL/CCGSL_ServerList.json";
    const std::string listText = ccgsl::readFile(listPath);
    if (listText.empty()) {
        return 1;
    }
    ccgsl::json listRoot;
    try {
        listRoot = ccgsl::json::parse(listText);
    } catch (...) {
        return 1;
    }
    if (!listRoot.is_object() || !listRoot.contains("CCGSLServerList")
        || !listRoot["CCGSLServerList"].is_array()) {
        return 1;
    }
    const auto& list = listRoot["CCGSLServerList"];
    const auto cfgDir = rel(ccgsl::serverManagerDetail::kServersConfigDir);
    if (std::filesystem::is_directory(cfgDir, ec)) {
        std::filesystem::directory_iterator it(cfgDir, ec);
        if (ec) {
            return 1;
        }
        for (const auto& entry : it) {
            if (!entry.is_directory(ec)) {
                continue;
            }
            const std::string content = ccgsl::readFile(
                ccgsl::wideToUtf8(entry.path().wstring()) + "/"
                + ccgsl::serverManagerDetail::kPerServerConfigName);
            if (content.empty()) {
                continue;
            }
            ccgsl::json cfg;
            try {
                cfg = ccgsl::json::parse(content);
            } catch (...) {
                continue;                            // 与 initializeCCGSL 的 merge 逐条对齐:解析不了就跳过
            }
            if (!cfg.is_object() || !cfg.contains("name") || !cfg["name"].is_string()) {
                continue;
            }
            const std::string name = cfg["name"].get<std::string>();
            const std::string core = cfg.value("core_file_name", "");
            const bool exists = std::any_of(list.begin(), list.end(), [&](const auto& e) {
                return e.is_object() && e.value("name", "") == name
                    && e.value("core_file_name", "") == core;
            });
            if (!exists) {
                return 1;                            // merge 会把它加进列表并写回
            }
        }
    }
    return 0;
}

/// 第 12 轮 F2(b):最近一次"配置不可解析、已在覆盖前备份原字节"的备份文件路径(空 = 没发生)。
/// 前端启动时读一次并如实报给用户(`bootstrap()` 里进 ccgslLogLine)。
extern "C" const char* ccgsl_config_corrupt_backup_path(void)
{
    static std::string cached;
    cached = ccgsl::CCGSLConfigManager::lastCorruptBackupPath();
    return cached.c_str();
}

extern "C" int ccgsl_core_init(const char* dataRoot)
{    if (g_initialized) {
        return 0;  // 幂等:core 的相对路径约定决定了全进程只能切一次工作目录
    }
    try {
        std::string root = dataRoot != nullptr ? std::string(dataRoot) : std::string();
        if (root.empty()) {
// 优先认 CCGSL_DATA_ROOT(与 core 的 appDataRootDir 一致)。只认 $HOME 自己算根会让同一进程出现**两个数据根**
// (core 的列表读隔离根,而桥接的 g_dataRoot/工作目录是真实根),隔离测试于是把 JDK 装进用户真实目录
// (实测,已造成一次数据损坏)。
            if (const char* overrideRoot = getenv("CCGSL_DATA_ROOT");
                overrideRoot != nullptr && *overrideRoot != '\0') {
                root = std::string(overrideRoot);
            } else {
                const char* home = getenv("HOME");
                root = std::string(home != nullptr ? home : ".") + "/Library/Application Support/CCGSL";
            }
        }
        std::error_code ec;
        std::filesystem::create_directories(root, ec);
        std::filesystem::current_path(root, ec);
        if (ec) {
            g_lastError = "切换工作目录失败: " + ec.message();
            return 1;
        }
        g_dataRoot = root;
        // 多实例登记文件落在 <数据根>/CCGSL/ 下:core 的相对路径约定决定工作目录就是数据根,这里显式传根,不依赖调用顺序。
        ccgsl_instance_lock_set_root(g_dataRoot.c_str());

        ccgsl::initializeCCGSL();
        ccgsl::CCGSLConfigManager::instance().initialize();
        ccgsl::CCGSLLogger::instance().setEnabled(
            ccgsl::CCGSLConfigManager::instance().boolValue("Software", "devMode", false));
        ccgsl::CCGSLLogger::instance().init("CCGSL/Logs");

        installOutputListenerOnce();
        installStatsListenerOnce();
        ccgsl::CCGSLServerProcess::instance().setCrashCallback(
            [](const std::string& name, const std::string& detail) {
                g_lastCrashServer = name;
                g_lastCrashDetail = detail;
                g_serverError = "服务器异常退出: " + detail;
                // 崩溃自动重启开启时保留运行登记(该实例会自己重启服务端);没开就撤掉,免得别的实例被过时登记挡住。
                try {
                    if (ccgsl::CCGSLConfigManager::instance().boolValue(
                            "Server", "restartServerWhenCrashed", false)) {
                        ccgsl_run_gate_mark(name.c_str(), "restarting");
                    } else {
                        ccgsl_run_gate_clear(name.c_str());
                    }
                } catch (...) {
                }
            });
        g_status = "核心已就绪 · " + ccgsl::osDisplayName() + " " + ccgsl::systemArchitecture();
        ccgsl::CCGSLLogger::instance().info("macOS 前端已初始化: " + g_status);
        g_initialized = true;
        return 0;
    } catch (const std::exception& e) {
        g_lastError = std::string("初始化异常: ") + e.what();
        return 2;
    } catch (...) {
        g_lastError = "初始化异常(未知)";
        return 2;
    }
}

// Steam 定义列表取自 core 的内置/eggs 目录;macOS 上大多游戏无服务端,故只取列表与显示。
namespace ccgsl {
bool assetRepoWaitReady(int timeoutMs);
bool assetRepoWaitIcons(int timeoutMs);
bool assetRepoWaitFetch(int timeoutMs);
}

extern "C" int ccgsl_asset_repo_ready(void)
{
    return ccgsl::CCGSLAssetRepo::instance().ready() ? 1 : 0;
}

extern "C" int ccgsl_asset_repo_wait(int timeoutMs)
{
    return ccgsl::assetRepoWaitReady(timeoutMs) ? 1 : 0;
}

extern "C" int ccgsl_asset_repo_wait_icons(int timeoutMs)
{
    return ccgsl::assetRepoWaitIcons(timeoutMs) ? 1 : 0;
}

// 等"这一次网络抓取"跑完:ready 在磁盘缓存装好那一刻就为真,不代表网络抓完。
extern "C" int ccgsl_asset_repo_wait_fetch(int timeoutMs)
{
    return ccgsl::assetRepoWaitFetch(timeoutMs) ? 1 : 0;
}

extern "C" void ccgsl_asset_repo_reload(void)
{
    ccgsl::CCGSLAssetRepo::instance().reload();
}

// 进 Steam 页异步抓一次(不阻塞界面):返回 1=真的发起了抓取;0=被去抖/合并挡掉(已有一次在飞,或距上次成功不足 30 秒)。
extern "C" int ccgsl_asset_repo_refresh(void)
{
    return ccgsl::CCGSLAssetRepo::instance().refreshAsync() ? 1 : 0;
}

extern "C" const char* ccgsl_asset_repo_status_json(void)
{
    static thread_local std::string out;
    const auto s = ccgsl::CCGSLAssetRepo::instance().status();
    const auto q = [](const std::string& v) {
        std::string r = "\"";
        for (const char c : v) {
            if (c == '"' || c == '\\') {
                r += '\\';
                r += c;
            } else if (c == '\n' || c == '\r' || c == '\t') {
                r += ' ';
            } else {
                r += c;
            }
        }
        r += '"';
        return r;
    };
    out = std::string("{")
        + "\"ready\":" + (s.ready ? "true" : "false")
        + ",\"fetching\":" + (s.fetching ? "true" : "false")
        + ",\"from_cache\":" + (s.fromCache ? "true" : "false")
        + ",\"last_ok\":" + std::to_string(s.lastFetchOk)
        + ",\"last_error\":" + q(s.lastError)
        + ",\"last_fetch_at\":" + q(s.lastFetchAt)
        + ",\"cache_age_sec\":" + std::to_string(s.cacheAgeSeconds)
        + ",\"ms_since_fetch\":" + std::to_string(s.msSinceFetch)
        + ",\"egg_count\":" + std::to_string(s.eggCount)
        + ",\"mac_egg_count\":" + std::to_string(s.macEggCount)
        + ",\"platform\":" + q(s.platform)
        + ",\"source\":" + q(s.source)
        + ",\"platform_list_found\":" + (s.platformListFound ? "true" : "false")
        + ",\"debounce_ms\":" + std::to_string(ccgsl::CCGSLAssetRepo::refreshDebounceMs())
        + "}";
    return out.c_str();
}

extern "C" const char* ccgsl_steam_icon_url(const char* key)
{
    static thread_local std::string out;
    out = ccgsl::CCGSLAssetRepo::instance().guessIconUrl(key == nullptr ? "" : key);
    return out.c_str();
}

extern "C" const char* ccgsl_steam_icon_local(const char* key)
{
    static thread_local std::string out;
    const std::string k = key == nullptr ? "" : key;
    if (k.empty()) {
        out.clear();
        return out.c_str();
    }
    // 图标文件规则:SteamIcons/egg-<key>.jpg,本地缓存按同名存放。
    const std::string stem = k.rfind("egg-", 0) == 0 ? k : ("egg-" + k);
    const auto& repo = ccgsl::CCGSLAssetRepo::instance();
    for (const std::string& ext : { std::string(".jpg"), std::string(".png") }) {
        if (const std::string local = repo.iconLocalPath(stem + ext); !local.empty()) {
            out = local;
            return out.c_str();
        }
    }
    // 非 Steam 款仓库里没有头图,图标来自创云镜像的核心图标 core-<TYPE>.png(按 egg 显示名映射)。
    if (const std::string core = repo.coreIconLocalPath(stem); !core.empty()) {
        out = core;
        return out.c_str();
    }
    out.clear();
    return out.c_str();
}

extern "C" const char* ccgsl_steam_games_json(void)
{
    static thread_local std::string value;
    try {
        value = ccgsl::CCGSLSteamEgg::games().dump();
    } catch (...) {
        value = "[]";
    }
    return value.c_str();
}

extern "C" const char* ccgsl_steam_egg_variables_json(const char* appid)
{
    static thread_local std::string value;
    value.clear();
    const std::string want = appid == nullptr ? "" : appid;
    if (want.empty()) {
        return value.c_str();
    }
    try {
        for (const auto& g : ccgsl::CCGSLSteamEgg::games()) {
            if (!g.is_object() || ccgsl::jsonString(g, "appid") != want) {
                continue;
            }
            const nlohmann::json vars = g.contains("variables") && g["variables"].is_array()
                                            ? g["variables"] : nlohmann::json::array();
            value = vars.dump();
            break;
        }
    } catch (...) {
        value.clear();
    }
    return value.c_str();
}

// 平台过滤的 Steam 列表:platformOnly=1 时依据仓库平台列表(eggs/macos/)只留本平台款,每条补 platform_ok 字段。
extern "C" const char* ccgsl_steam_games_json_platform(int platformOnly)
{
    static thread_local std::string value;
    try {
        const auto& repo = ccgsl::CCGSLAssetRepo::instance();
        const auto rs = repo.status();
        nlohmann::json games = ccgsl::CCGSLSteamEgg::games();
        nlohmann::json out = nlohmann::json::array();
        size_t macCount = 0;
        for (auto& g : games) {
            if (!g.is_object()) {
                continue;
            }
            const std::string eggFile = ccgsl::jsonString(g, "egg_file");
            // 空文件名=内置兜底款(14 款),不在平台列表里;平台列表可用时须判不适用 macOS,否则默认视图虚涨。
            const bool ok = !eggFile.empty()
                ? repo.isPlatformApplicable(eggFile)
                : !rs.platformListFound;
            g["platform_ok"] = ok;
            if (ok) {
                ++macCount;
            }
            if (platformOnly == 1 && !ok) {
                continue;
            }
            out.push_back(g);
        }
        // 返回体顶层包一层:数组 + 统计(界面与自检都不用自己再数一遍)。
        nlohmann::json doc;
        doc["games"] = out;
        doc["total"] = games.size();
        doc["platform_ok"] = macCount;
        doc["platform"] = ccgsl::CCGSLAssetRepo::platformName();
        doc["repo"] = repo.status().source;
        value = doc.dump();
    } catch (...) {
        value = "{\"games\":[],\"total\":0,\"platform_ok\":0,\"platform\":\"macos\",\"repo\":\"\"}";
    }
    return value.c_str();
}

static std::mutex g_forgeMutex;
static std::mutex g_forgeControlMutex;
static std::string g_forgeTarget;
static std::string g_forgeLog;
static std::string g_forgeDlFile;
static long long g_forgeDlReceived = 0;
static long long g_forgeDlTotal = 0;
static std::string g_forgeMessage;    // 结束时的消息(空 + finished=1 表示成功)
static std::atomic<bool> g_forgeFinished{true};
static std::string g_forgeResult;     // 结束时的结果 JSON

// 下载进度回调的类型。抽出来是为了让并发探针能**直接驱动生产路径的那段写入**
// (见 ccgsl_forge_progress_callback_probe):探针若自己另写一份写入逻辑,
// 就测不到「安装器回调里到底有没有持锁」。
using ForgeDlCallback = std::function<void(const std::string&, long long, long long)>;

// 进度三字段与日志/消息/结果同属一份 g_forgeMutex 保护的状态:写方是 installer 工作线程,读方是 UI 线程的
// ccgsl_forge_progress()。`g_forgeDlFile` 是 std::string,无锁赋值会先改指针/长度再拷字符,读方可能拿到
// 「新长度 + 旧指针」→ 越界读/堆损坏。生产回调与探针走**同一个函数**,不是两份手抄实现。
static void forgeSetDownloadInfo(const std::string& fileName, long long received, long long total)
{
    std::lock_guard<std::mutex> lock(g_forgeMutex);
    g_forgeDlFile = fileName;
    g_forgeDlReceived = received;
    g_forgeDlTotal = total;
}

// 只由并发探针驱动,产品路径不读。
static ForgeDlCallback g_forgeProbeDlCb;

// 把探针回调指向与生产回调**同一个** forgeSetDownloadInfo:探针若不装这个,
// ccgsl_forge_progress_callback_probe 就无事可做(单独跑 --forge-progress-race-test 时
// ccgsl_forge_install 还没被调用过)。幂等,可从安装路径与探针两处调用。
static void forgeInstallProbeCallback()
{
    if (!g_forgeProbeDlCb) {
        g_forgeProbeDlCb = ForgeDlCallback([](const std::string& fileName, long long received,
                                              long long total) {
            forgeSetDownloadInfo(fileName, received, total);
        });
    }
}

extern "C" const char* ccgsl_forge_inspect(const char* installerPath)
{
    static thread_local std::string value;
    try {
        value = ccgsl::CCGSLForgeInstaller::instance()
                    .inspectInstaller(installerPath != nullptr ? installerPath : "")
                    .dump();
    } catch (...) {
        value = "{}";
    }
    return value.c_str();
}

extern "C" const char* ccgsl_detect_server_folder(const char* dir)
{
    static thread_local std::string value;
    try {
        value = ccgsl::detectServerFolder(dir != nullptr ? dir : "").dump();
    } catch (const std::exception& e) {
        value = std::string("{\"ok\":false,\"error\":\"") + e.what() + "\"}";
    } catch (...) {
        value = "{\"ok\":false,\"error\":\"检测失败\"}";
    }
    return value.c_str();
}

extern "C" const char* ccgsl_server_validate(const char* inputJson)
{
    static thread_local std::string value;
    value.clear();
    try {
        value = ccgsl::CCGSLServerManager::instance().validate(
            nlohmann::json::parse(inputJson != nullptr ? inputJson : "{}"));
    } catch (const std::exception& e) {
        value = e.what();
    } catch (...) {
        value = "校验失败(未知异常)";
    }
    return value.c_str();
}

extern "C" const char* ccgsl_detect_core_type(const char* corePath)
{
    static thread_local std::string value;
    try {
        value = ccgsl::detectCoreType(corePath != nullptr ? corePath : "");
    } catch (...) {
        value.clear();
    }
    return value.c_str();
}

extern "C" const char* ccgsl_extract_zip(const char* zipPath, const char* destDir)
{
    static thread_local std::string value;
    value.clear();
    try {
        const auto r = ccgsl::extractZip(zipPath != nullptr ? zipPath : "",
                                        destDir != nullptr ? destDir : "");
        value = r.ok ? std::string() : (r.error.empty() ? "解压失败" : r.error);
    } catch (const std::exception& e) {
        value = e.what();
    }
    return value.c_str();
}

// 导入服务端文件夹(外部目录模式):core 会写配置 extra_data.external_dir 与 _external_dir,不复制文件。
extern "C" const char* ccgsl_import_server_folder(const char* srcDir, const char* name,
                                                  const char* inputJson)
{
    static thread_local std::string value;
    value.clear();
    try {
        value = ccgsl::importServerFolder(srcDir != nullptr ? srcDir : "",
                                          name != nullptr ? name : "",
                                          nlohmann::json::parse(inputJson != nullptr ? inputJson : "{}"));
    } catch (const std::exception& e) {
        value = e.what();
    } catch (...) {
        value = "导入失败(未知异常)";
    }
    return value.c_str();
}

extern "C" const char* ccgsl_zip_root_jars(const char* zipPath)
{
    static thread_local std::string value;
    try {
        nlohmann::json out = nlohmann::json::array();
        for (const auto& e : ccgsl::listZipEntries(zipPath != nullptr ? zipPath : "")) {
            if (e.find('/') != std::string::npos) {
                continue;
            }
            std::string low = e;
            std::transform(low.begin(), low.end(), low.begin(),
                           [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
            if (low.size() > 4 && low.compare(low.size() - 4, 4, ".jar") == 0) {
                out.push_back(e);
            }
        }
        value = out.dump();
    } catch (...) {
        value = "[]";
    }
    return value.c_str();
}

// .app 内 appRootDir() 指向 Contents/Resources,随包图与核心 Logo 同在 CoreLogos/ 下。
extern "C" const char* ccgsl_app_logo_path(void)
{
    static thread_local std::string value;
    value.clear();
    try {
        const std::string path = ccgsl::appRootDir() + "/CCGSL/CoreLogos/CCGSL.png";
        std::error_code ec;
        if (std::filesystem::exists(path, ec) && !ec) {
            value = path;
        }
    } catch (...) {
        value.clear();
    }
    return value.c_str();
}

extern "C" const char* ccgsl_zip_entries(const char* zipPath)
{
    static thread_local std::string value;
    try {
        value = nlohmann::json(ccgsl::listZipEntries(zipPath != nullptr ? zipPath : "")).dump();
    } catch (...) {
        value = "[]";
    }
    return value.c_str();
}

extern "C" const char* ccgsl_zip_read_text(const char* zipPath, const char* entryName)
{
    static thread_local std::string value;
    try {
        value = ccgsl::readZipEntry(zipPath != nullptr ? zipPath : "",
                                    entryName != nullptr ? entryName : "");
    } catch (...) {
        value.clear();
    }
    return value.c_str();
}

extern "C" const char* ccgsl_addon_manifest(const char* jarPath, const char* entryName)
{
    static thread_local std::string value;
    try {
        value = ccgsl::readZipEntryBounded(jarPath ? jarPath : "", entryName ? entryName : "", 1024 * 1024);
    } catch (...) {
        value.clear();
    }
    return value.c_str();
}

extern "C" int ccgsl_is_mc_server(const char* detJson)
{
    try {
        return ccgsl::isMcServerDetect(nlohmann::json::parse(detJson != nullptr ? detJson : "{}"))
                   ? 1 : 0;
    } catch (...) {
        return 0;
    }
}

extern "C" const char* ccgsl_folder_import_gate(const char* detJson, const char* scriptFile)
{
    static thread_local std::string value;
    try {
        value = ccgsl::folderImportGate(nlohmann::json::parse(detJson != nullptr ? detJson : "{}"),
                                       scriptFile != nullptr ? scriptFile : "");
    } catch (...) {
        value = "no-folder";
    }
    return value.c_str();
}

extern "C" const char* ccgsl_mc_search(const char* argsJson)
{
    static thread_local std::string value;
    try {
        const auto args = nlohmann::json::parse(argsJson != nullptr ? argsJson : "{}");
        value = ccgsl::mcSearch(args).dump();
    } catch (const std::exception& e) {
        value = std::string("{\"error\":\"") + e.what() + "\"}";
    } catch (...) {
        value = "{\"error\":\"搜索失败\"}";
    }
    return value.c_str();
}

extern "C" const char* ccgsl_skills_json(void)
{
    static thread_local std::string value;
    try {
        value = ccgsl::skillIndex().dump();
    } catch (...) {
        value = "[]";
    }
    return value.c_str();
}

// 读技能文件:只允许 SKILL.md 与 references/*.md(白名单由 core 校验)。
extern "C" const char* ccgsl_skill_read(const char* name, const char* file)
{
    static thread_local std::string value;
    try {
        std::string err;
        value = ccgsl::skillRead(name != nullptr ? name : "",
                                 file != nullptr ? file : "", &err);
        if (value.empty() && !err.empty()) {
            value = "读取失败:" + err;
        }
    } catch (...) {
        value.clear();
    }
    return value.c_str();
}

// 把随包技能播种到数据目录(首次运行;已存在则不覆盖用户改过的内容)。
// core 的 readSkill 从 dataPath("skills/...") 读,所以必须落在数据目录里。
extern "C" int ccgsl_seed_skills(const char* bundleSkillsDir)
{
    try {
        const std::string src = bundleSkillsDir != nullptr ? bundleSkillsDir : "";
        if (src.empty()) {
            return 0;
        }
        std::error_code ec;
        if (!std::filesystem::exists(src, ec)) {
            return 0;
        }
        const std::string dest = ccgsl::dataPath("skills");
        std::filesystem::create_directories(dest, ec);
        int copied = 0;
        for (const auto& entry : std::filesystem::recursive_directory_iterator(src, ec)) {
            if (ec || !entry.is_regular_file(ec)) {
                continue;
            }
            const auto rel = std::filesystem::relative(entry.path(), src, ec);
            if (ec) {
                continue;
            }
            const auto target = std::filesystem::path(dest) / rel;
            if (std::filesystem::exists(target, ec)) {
                continue;
            }
            std::filesystem::create_directories(target.parent_path(), ec);
            std::filesystem::copy_file(entry.path(), target, ec);
            if (!ec) {
                ++copied;
            }
        }
        return copied;
    } catch (...) {
        return 0;
    }
}

extern "C" const char* ccgsl_modpack_start(const char* zipPath, const char* desiredName)
{
    static thread_local std::string value;
    value.clear();
    try {
        auto& svc = ccgsl::CCGSLModpackConverter::instance();
        if (svc.active()) {
            value = "已有整合包导入任务在进行中";
            return value.c_str();
        }
        svc.startConversion(zipPath != nullptr ? zipPath : "", "server",
                            desiredName != nullptr ? desiredName : "");
    } catch (const std::exception& e) {
        value = e.what();
    } catch (...) {
        value = "启动导入失败(未知异常)";
    }
    return value.c_str();
}

extern "C" void ccgsl_modpack_cancel(void)
{
    ccgsl::CCGSLModpackConverter::instance().cancel();
}

extern "C" int ccgsl_modpack_active(void)
{
    return ccgsl::CCGSLModpackConverter::instance().active() ? 1 : 0;
}

extern "C" int ccgsl_modpack_succeeded(void)
{
    return ccgsl::CCGSLModpackConverter::instance().succeeded() ? 1 : 0;
}

extern "C" double ccgsl_modpack_percent(void)
{
    return ccgsl::CCGSLModpackConverter::instance().percent();
}

extern "C" const char* ccgsl_modpack_status(void)
{
    static thread_local std::string value;
    value = ccgsl::CCGSLModpackConverter::instance().statusText();
    return value.c_str();
}

extern "C" const char* ccgsl_modpack_log(void)
{
    static thread_local std::string value;
    value = ccgsl::CCGSLModpackConverter::instance().logBuffer();
    return value.c_str();
}

extern "C" const char* ccgsl_modpack_error(void)
{
    static thread_local std::string value;
    value = ccgsl::CCGSLModpackConverter::instance().errorText();
    return value.c_str();
}

extern "C" const char* ccgsl_modpack_install_path(void)
{
    static thread_local std::string value;
    value = ccgsl::CCGSLModpackConverter::instance().installPath();
    return value.c_str();
}

extern "C" const char* ccgsl_modpack_name(void)
{
    static thread_local std::string value;
    value = ccgsl::CCGSLModpackConverter::instance().modpackName();
    return value.c_str();
}

extern "C" const char* ccgsl_modpack_loader(void)
{
    static thread_local std::string value;
    value = ccgsl::CCGSLModpackConverter::instance().loaderType();
    return value.c_str();
}

extern "C" const char* ccgsl_quilt_inspect_pack(const char* zipPath)
{
    static thread_local std::string value;
    try {
        const auto info = ccgsl::inspectQuiltDistribution(zipPath != nullptr ? zipPath : "");
        value = nlohmann::json{
            {"candidate", info.candidate}, {"recognized", info.recognized},
            {"minecraftVersion", info.minecraftVersion}, {"loaderVersion", info.loaderVersion}
        }.dump();
        return value.c_str();
    } catch (...) {
        return "{}";
    }
}

extern "C" const char* ccgsl_quilt_prepare_pack(const char* zipPath, const char* downloadsDirectory,
                                               int (*cancelled)(void*), void* context)
{
    static thread_local std::string value;
    try {
        const auto pack = ccgsl::prepareQuiltDistribution(zipPath != nullptr ? zipPath : "",
            downloadsDirectory != nullptr ? downloadsDirectory : "",
            [=] { return cancelled != nullptr && cancelled(context) != 0; });
        value = nlohmann::json{
            {"error", pack.error}, {"directory", pack.directory}, {"stagingRoot", pack.stagingRoot},
            {"minecraftVersion", pack.identity.minecraftVersion}, {"loaderVersion", pack.identity.loaderVersion},
            {"requiredJavaMajor", pack.requiredJavaMajor}, {"extraData", pack.serverExtraData}
        }.dump();
        return value.c_str();
    } catch (...) {
        return R"({"error":"Quilt 安装文件准备失败。"})";
    }
}

// 预装包检查:除 core 的 ForgeZipInfo 外,macOS 还要求包里有 unix_args 条目。
extern "C" const char* ccgsl_forge_inspect_pack(const char* zipPath)
{
    static thread_local std::string value;
    try {
        const std::string zip = zipPath != nullptr ? zipPath : "";
        const auto info = ccgsl::inspectForgePreinstalledZip(zip);
        nlohmann::json out{
            {"preinstalled", info.isForgePreinstalled},
            {"neoforge", info.isNeoForge},
            {"server_jar", info.serverJarEntry},
            {"win_args", info.winArgsEntry},
        };
        // unix_args 与 win_args 同目录同名,只差 unix/win 前缀;预装包里两个条目都在。
        std::string unixArgs;
        if (!info.winArgsEntry.empty()) {
            const std::string suffix = "/win_args.txt";
            if (info.winArgsEntry.size() > suffix.size()
                && info.winArgsEntry.compare(info.winArgsEntry.size() - suffix.size(),
                                             suffix.size(), suffix) == 0) {
                unixArgs = info.winArgsEntry.substr(0, info.winArgsEntry.size() - suffix.size())
                           + "/unix_args.txt";
            }
        }
        out["unix_args"] = unixArgs;
        const auto entries = ccgsl::listZipEntries(zip);
        auto has = [&entries](const std::string& e) {
            return !e.empty() && std::find(entries.begin(), entries.end(), e) != entries.end();
        };
        out["has_unix_args"] = has(unixArgs);
        out["has_win_args"] = has(info.winArgsEntry);
        out["has_server_jar"] = has(info.serverJarEntry);
        value = out.dump();
    } catch (...) {
        value = "{}";
    }
    return value.c_str();
}

extern "C" const char* ccgsl_forge_extract_pack(const char* zipPath, const char* destDir)
{
    static thread_local std::string value;
    value.clear();
    try {
        const auto r = ccgsl::extractZip(zipPath != nullptr ? zipPath : "",
                                         destDir != nullptr ? destDir : "");
        value = r.ok ? std::string() : (r.error.empty() ? "解包失败" : r.error);
    } catch (const std::exception& e) {
        value = e.what();
    }
    return value.c_str();
}

extern "C" int ccgsl_forge_running(void)
{
    return ccgsl::CCGSLForgeInstaller::instance().isRunning() ? 1 : 0;
}

extern "C" void ccgsl_forge_cancel(void)
{
    std::lock_guard<std::mutex> lock(g_forgeControlMutex);
    ccgsl::CCGSLForgeInstaller::instance().cancel();
}

// 启动安装:立刻返回,结果靠 ccgsl_forge_finished / ccgsl_forge_result 轮询取得。
extern "C" const char* ccgsl_forge_install(const char* installer, const char* targetDir,
                                           const char* javaPath)
{
    static thread_local std::string value;
    value.clear();
    try {
        std::lock_guard<std::mutex> control(g_forgeControlMutex);
        auto& inst = ccgsl::CCGSLForgeInstaller::instance();
        if (inst.isRunning()) {
            value = "已有安装进行中";
            return value.c_str();
        }
        {
            std::lock_guard<std::mutex> lock(g_forgeMutex);
            g_forgeLog.clear();
            g_forgeMessage.clear();
            g_forgeResult.clear();
            g_forgeFinished.store(false);
        }
        g_forgeTarget = targetDir != nullptr ? targetDir : "";
        inst.setDownloadInfoCallback([](const std::string& fileName, long long received, long long total) {
            forgeSetDownloadInfo(fileName, received, total);
        });
        forgeInstallProbeCallback();
        inst.setLogOutputCallback([](const std::string& line) {
            std::lock_guard<std::mutex> lock(g_forgeMutex);
            g_forgeLog += line;
            g_forgeLog += "\n";
        });
        inst.setFinishedCallback([](bool ok, const std::string& msg, const nlohmann::json& result) {
            std::lock_guard<std::mutex> lock(g_forgeMutex);
            g_forgeMessage = ok ? std::string() : msg;
            g_forgeResult = result.dump();
            g_forgeFinished.store(true);
        });
        inst.install(installer != nullptr ? installer : "",
                     targetDir != nullptr ? targetDir : "",
                     javaPath != nullptr ? javaPath : "");
    } catch (const std::exception& e) {
        value = e.what();
    } catch (...) {
        value = "启动安装失败(未知异常)";
    }
    return value.c_str();
}

extern "C" const char* ccgsl_forge_take_log(void)
{
    static thread_local std::string value;
    std::lock_guard<std::mutex> lock(g_forgeMutex);
    value = g_forgeLog;
    g_forgeLog.clear();
    return value.c_str();
}

extern "C" const char* ccgsl_forge_progress(void)
{
    static thread_local std::string value;
    // 与写入方(installer 回调)同一把 g_forgeMutex:快照必须在锁内**拷贝**完,
    // 否则 g_forgeDlFile 可能被读到撕裂的中间状态。锁内只做拷贝,
    // JSON 序列化放到锁外 —— 临界区里不留可能抛异常的构造。
    std::string file;
    long long received = 0;
    long long total = 0;
    {
        std::lock_guard<std::mutex> lock(g_forgeMutex);
        file = g_forgeDlFile;
        received = g_forgeDlReceived;
        total = g_forgeDlTotal;
    }
    value = std::string("{\"file\":") + nlohmann::json(file).dump()
        + ",\"received\":" + std::to_string(received)
        + ",\"total\":" + std::to_string(total) + "}";
    return value.c_str();
}

extern "C" int ccgsl_forge_finished(void)
{
    return g_forgeFinished.load() ? 1 : 0;
}

// 并发探针接缝(仅自检调用,产品路径不碰):
// ① callback_probe 驱动「安装器进度回调那段生产写入」,② set_dl_file 读回字段本身。
// 两者都在 g_forgeMutex 下,配合自检里的「一写一读」线程即可验证无锁时读到的字符串会撕裂。
extern "C" int ccgsl_forge_progress_callback_probe(const char* fileName, long long received,
                                                   long long total)
{
    if (fileName == nullptr) {
        return 0;
    }
    // 第一次调用时把回调装好:这个函数同时当「回调是否可用」的握手用(传空串探测)。
    // 装载只允许发生在并发探针起线程之前(自检里的握手就是这一步);起线程后这里只读。
    forgeInstallProbeCallback();
    if (!g_forgeProbeDlCb) {
        return 0;
    }
    // callback 里写的就是进度三字段;这里只负责把参数传进去(参数按值拷进 std::string,
    // 回调用的是 const 引用,不会因为调用方在锁外的字符串出问题)。
    g_forgeProbeDlCb(std::string(fileName), received, total);
    return 1;
}

extern "C" const char* ccgsl_forge_progress_file_probe(void)
{
    static thread_local std::string value;
    std::lock_guard<std::mutex> lock(g_forgeMutex);
    value = g_forgeDlFile;
    return value.c_str();
}

extern "C" const char* ccgsl_forge_message(void)
{
    static thread_local std::string value;
    std::lock_guard<std::mutex> lock(g_forgeMutex);
    value = g_forgeMessage;
    return value.c_str();
}

extern "C" const char* ccgsl_forge_result(void)
{
    static thread_local std::string value;
    std::lock_guard<std::mutex> lock(g_forgeMutex);
    value = g_forgeResult;
    return value.c_str();
}

extern "C" const char* ccgsl_forge_status_for_target(const char* targetDir, int requestCancel)
{
    static thread_local std::string value;
    std::lock_guard<std::mutex> control(g_forgeControlMutex);
    if (targetDir == nullptr || *targetDir == '\0' || g_forgeTarget != targetDir) {
        return R"({"current":false})";
    }
    std::lock_guard<std::mutex> lock(g_forgeMutex);
    const bool finished = g_forgeFinished.load();
    if (requestCancel && !finished) {
        ccgsl::CCGSLForgeInstaller::instance().cancel();
    }
    value = nlohmann::json{{"current", true}, {"finished", finished},
                           {"error", g_forgeMessage}, {"result", g_forgeResult}}.dump();
    return value.c_str();
}

// 核心图标键:命中返回 paper/purpur/steam 等,否则空串;只匹配不判文件是否存在,实现见 core。
extern "C" const char* ccgsl_core_logo_key(const char* coreName, const char* serverType)
{
    static thread_local std::string value;
    value.clear();
    try {
        value = ccgsl::matchCoreLogoKey(
            coreName != nullptr ? std::string(coreName) : std::string(),
            serverType != nullptr ? std::string(serverType) : std::string());
    } catch (...) {
        value.clear();
    }
    return value.c_str();
}

// 图标路径:<appRootDir>/CCGSL/CoreLogos/<key>.png;命中内置 Logo 返回绝对路径,否则空串;用哪张图由 core 的 matchCoreLogoKey 定。
extern "C" const char* ccgsl_core_logo_path(const char* coreName, const char* serverType)
{
    static thread_local std::string value;
    value.clear();
    try {
        const std::string key = ccgsl_core_logo_key(coreName, serverType);
        if (key.empty()) {
            return value.c_str();
        }
        const std::string path = ccgsl::appRootDir() + "/CCGSL/CoreLogos/" + key + ".png";
        std::error_code ec;
        if (std::filesystem::exists(ccgsl_compat_normalizePath(path), ec)) {
            value = path;
        }
    } catch (...) {
        value.clear();
    }
    return value.c_str();
}

extern "C" const char* ccgsl_server_config_json(const char* name)
{
    static thread_local std::string value;
    try {
        value = ccgsl::CCGSLServerManager::instance()
                    .readServerConfig(name != nullptr ? std::string(name) : std::string())
                    .dump();
    } catch (...) {
        value = "{}";
    }
    return value.c_str();
}

extern "C" const char* ccgsl_server_write_config(const char* name, const char* cfgJson)
{
    static thread_local std::string value;
    value.clear();
    try {
        const auto cfg = nlohmann::json::parse(cfgJson != nullptr ? cfgJson : "{}");
        if (!ccgsl::CCGSLServerManager::instance().writeServerConfig(
                name != nullptr ? std::string(name) : std::string(), cfg)) {
            value = "写入配置失败";
        }
    } catch (const std::exception& e) {
        value = e.what();
    }
    return value.c_str();
}

extern "C" const char* ccgsl_server_update(const char* oldName, const char* cfgJson,
                                           const char* newCorePath, int deleteOldCore)
{
    static thread_local std::string value;
    value.clear();
    try {
        const auto cfg = nlohmann::json::parse(cfgJson != nullptr ? cfgJson : "{}");
        value = ccgsl::CCGSLServerManager::instance().updateServer(
            oldName != nullptr ? std::string(oldName) : std::string(), cfg,
            newCorePath != nullptr ? std::string(newCorePath) : std::string(),
            deleteOldCore != 0);
    } catch (const std::exception& e) {
        value = e.what();
    }
    return value.c_str();
}

// 强制关闭服务器:不等优雅退出,直接结束整个进程组。
extern "C" const char* ccgsl_server_force_kill(const char* name)
{
    static thread_local std::string value;
    value.clear();
    const std::string server = name != nullptr ? std::string(name) : std::string();
    try {
        ccgsl::CCGSLServerProcess::instance().killServer(server);
        ccgsl_run_gate_mark(server.c_str(), "stopping");
    } catch (const std::exception& e) {
        value = e.what();
    } catch (...) {
        value = "强制关闭失败(未知异常)";
    }
    return value.c_str();
}

extern "C" const char* ccgsl_server_delete(const char* name)
{
    static thread_local std::string value;
    value.clear();
    const std::string server = name != nullptr ? std::string(name) : std::string();
    try {
        value = ccgsl::CCGSLServerManager::instance().deleteServer(server);
        if (value.empty()) ccgsl_run_gate_clear(server.c_str());
    } catch (const std::exception& e) {
        value = e.what();
    } catch (...) {
        value = "删除失败(未知异常)";
    }
    return value.c_str();
}

// 服务器目录 = Servers/<name>(相对数据根);目录规则由 core 决定,不在 Swift 侧猜。
extern "C" const char* ccgsl_server_dir(const char* name)
{
    static thread_local std::string value;
    try {
        const std::string n = name != nullptr ? name : "";
        if (n.empty()) {
            value.clear();
        } else {
// 必须走 core 的 serverDir():它会处理"外部目录模式"(导入/自定义脚本的服务器目录是用户原文件夹)。
// 自己拼 serverRootDir()/<name> 会把导入的服务器指到根本不存在的 Servers/<name>,
// 文件页与 AI 的文件工具都会操作错地方(实测导入服务器时踩到)。
            value = ccgsl::CCGSLServerManager::instance().serverDir(n);
        }
    } catch (...) {
        value.clear();
    }
    return value.c_str();
}

extern "C" const char* ccgsl_core_data_root(void)
{
    return g_dataRoot.c_str();
}

extern "C" const char* ccgsl_core_servers_json(void)
{
    if (!g_initialized) {
        g_lastError = "尚未调用 ccgsl_core_init";
        return "{\"error\":\"not-initialized\"}";
    }
    try {
        const auto list = ccgsl::CCGSLServerManager::instance().serverList();
        g_serversJson = list.dump();
        return g_serversJson.c_str();
    } catch (const std::exception& e) {
        g_lastError = std::string("读取服务器列表异常: ") + e.what();
        return "{\"error\":\"exception\"}";
    } catch (...) {
        g_lastError = "读取服务器列表异常(未知)";
        return "{\"error\":\"exception\"}";
    }
}

// 服务器进程控制:复用 core 的 CCGSLServerProcess;macOS 只是底层终端换成 forkpty。
namespace {
std::string startServerWithRunGate(const std::string& server, int64_t* trackedPid = nullptr)
{
    if (!g_initialized) return "核心未初始化";
    // 跨实例闸门:同数据根下已有实例启动(或正在启动)则不重复启动;放行写"正在启动"认领,启动后必须收尾。
    const std::string gate = ccgsl_run_gate_try(server.c_str());
    if (!gate.empty()) return gate;
    try {
        auto& process = ccgsl::CCGSLServerProcess::instance();
        const auto error = trackedPid ? process.startTrackedServer(server, *trackedPid)
                                      : process.startServer(server);
        if (error.empty()) {
            ccgsl_run_gate_commit(server.c_str(),
                                  trackedPid ? *trackedPid : process.serverPid(server));
        } else {
            ccgsl_run_gate_abort(server.c_str());   // 启动失败:撤销认领,别占着坑
        }
        return error;
    } catch (const std::exception& e) {
        ccgsl_run_gate_abort(server.c_str());
        return std::string("启动异常: ") + e.what();
    } catch (...) {
        ccgsl_run_gate_abort(server.c_str());
        return "启动异常(未知)";
    }
}
} // namespace

extern "C" const char* ccgsl_server_start(const char* name)
{
    g_serverError = startServerWithRunGate(name != nullptr ? name : "");
    return g_serverError.c_str();
}

extern "C" const char* ccgsl_server_start_tracked(const char* name, long long* pid)
{
    thread_local std::string error;
    int64_t child = 0;
    error = startServerWithRunGate(name != nullptr ? name : "", &child);
    if (pid) *pid = child;
    return error.c_str();
}

extern "C" const char* ccgsl_server_stop_tracked(const char* name, long long pid)
{
    thread_local std::string error;
    const std::string server = name != nullptr ? name : "";
    if (pid <= 0) {
        error = "无法确认本次启动的进程身份";
        return error.c_str();
    }
    try {
        error = ccgsl::CCGSLServerProcess::instance().stopServer(server, pid);
        if (error.empty()) ccgsl_run_gate_mark(server.c_str(), "stopping");
    } catch (const std::exception& e) {
        error = std::string("停止异常: ") + e.what();
    }
    return error.c_str();
}

extern "C" int ccgsl_server_tracked_exit(const char* name, long long pid, unsigned int* code,
                                          int* stop_requested, int* force_attempted)
{
    ccgsl::ServerExitStatus status{};
    const int result = ccgsl::CCGSLServerProcess::instance().trackedExitStatus(
        name != nullptr ? name : "", pid, status);
    if (result == 1) {
        if (code) *code = status.code;
        if (stop_requested) *stop_requested = status.stopRequested;
        if (force_attempted) *force_attempted = status.forceAttempted;
    }
    return result;
}

extern "C" void ccgsl_scheduler_start(void)
{
    if (!g_initialized) return;
    try {
        ccgsl::CCGSLScheduler::instance().start([](const std::string& server) {
            return startServerWithRunGate(server);
        });
    } catch (const std::exception& e) {
        ccgsl::CCGSLLogger::instance().error(std::string("计划任务启动失败: ") + e.what());
    }
}

extern "C" const char* ccgsl_server_stop(const char* name)
{
    const std::string server = name != nullptr ? std::string(name) : std::string();
    try {
        ccgsl::CCGSLServerProcess::instance().stopServer(server);
        g_serverError.clear();
        // 标记"正在停":进程没退干净之前,另一个实例不能认为它已经空了
        // (真机实测:请它停之后 2 秒进程还在)。等 pid 真的没了,下一次判定
        // 就会当成陈旧而放行 —— 不用谁去清,也不会留下挡住用户的死登记。
        ccgsl_run_gate_mark(server.c_str(), "stopping");
    } catch (const std::exception& e) {
        g_serverError = std::string("停止异常: ") + e.what();
    } catch (...) {
        g_serverError = "停止异常(未知)";
    }
    return g_serverError.c_str();
}

extern "C" int ccgsl_server_running(const char* name)
{
    return ccgsl::CCGSLServerProcess::instance().isRunning(
               name != nullptr ? std::string(name) : std::string())
               ? 1
               : 0;
}

extern "C" long long ccgsl_server_pid(const char* name)
{
    return static_cast<long long>(ccgsl::CCGSLServerProcess::instance().serverPid(
        name != nullptr ? std::string(name) : std::string()));
}

// 退出码只有 core 的崩溃回调会给,这里自行记录最近一次异常退出供 UI 显示。
extern "C" int ccgsl_server_exit_code(const char* name)
{
    const std::string server = name != nullptr ? std::string(name) : std::string();
    return (!g_lastCrashServer.empty() && g_lastCrashServer == server) ? 1 : -1;
}

extern "C" const char* ccgsl_server_take_output(const char* name)
{
    const std::string server = name != nullptr ? std::string(name) : std::string();
    // 注意:takeOutput 内部自己会锁 g_outputMutex,这里**不能**再持锁调用它
    // —— std::mutex 不可重入,那样会死锁(实测:界面每 0.7 秒取一次输出,
    // 直接挂死整个应用)。先取再锁,分两步。
    std::string chunk = takeOutput(server);
    std::lock_guard<std::mutex> lock(g_outputMutex);
    g_takenBuffers[server] = std::move(chunk);
    return g_takenBuffers[server].c_str();
}

extern "C" const char* ccgsl_server_send(const char* name, const char* line)
{
    return ccgsl_server_send_mode(name, line, 0);
}

// mode: 0=自动 1=RCON 2=传统(终端输入),原样透传给 core 的 sendCommand。
extern "C" const char* ccgsl_server_send_mode(const char* name, const char* line, int mode)
{
    // core 的 sendCommand 是 void 且未运行时静默;这里先查运行状态,让调用方能拿到"服务器未运行"这类明确原因。
    const std::string server = name != nullptr ? std::string(name) : std::string();
    if (!ccgsl::CCGSLServerProcess::instance().isRunning(server)) {
        g_serverError = "服务器未运行";
        return g_serverError.c_str();
    }
    try {
        ccgsl::CCGSLServerProcess::instance().sendCommand(
            server, line != nullptr ? std::string(line) : std::string(), mode);
        g_serverError.clear();
    } catch (const std::exception& e) {
        g_serverError = std::string("发送异常: ") + e.what();
    } catch (...) {
        g_serverError = "发送异常(未知)";
    }
    return g_serverError.c_str();
}

extern "C" const char* ccgsl_server_set_java(const char* name, const char* javaPath)
{
    try {
        auto& mgr = ccgsl::CCGSLServerManager::instance();
        const std::string server = name != nullptr ? std::string(name) : std::string();
        auto cfg = mgr.readServerConfig(server);
        if (!cfg.is_object() || cfg.empty()) {
            g_serverError = "服务器配置不存在";
            return g_serverError.c_str();
        }
        cfg["java_path"] = javaPath != nullptr ? std::string(javaPath) : std::string();
        mgr.writeServerConfig(server, cfg);
        g_serverError.clear();
    } catch (const std::exception& e) {
        g_serverError = std::string("写配置异常: ") + e.what();
    } catch (...) {
        g_serverError = "写配置异常(未知)";
    }
    return g_serverError.c_str();
}

extern "C" int ccgsl_java_path_usable(const char* path)
{
    if (path == nullptr || *path == '\0') {
        return 0;
    }
    const std::string p(path);
    // Windows 路径在 macOS 上永远不可用(反斜杠 + 盘符)—— 直接判否,
    // 免得"文件恰好叫这个名字"的巧合把问题掩盖过去。
    if (p.find('\\') != std::string::npos || (p.size() > 1 && p[1] == ':')) {
        return 0;
    }
    return ::access(p.c_str(), X_OK) == 0 ? 1 : 0;
}

// 镜像清单 API:core 是回调式,这里把回调转成 C 函数指针给 Swift,JSON 放桥持有的静态缓冲。
namespace {
std::string g_apiJson;
void (*g_apiCb)(const char*) = nullptr;

void deliverJson(const ccgsl::json& v)
{
    g_apiJson = v.dump();
    if (g_apiCb != nullptr) {
        g_apiCb(g_apiJson.c_str());
    }
}
}  // namespace

extern "C" void ccgsl_install_terminate_diagnostic(void)
{
    std::set_terminate([] {
        std::fprintf(stderr, "\n[ccgsl] std::terminate 被调用,调用栈:\n");
        void* frames[64];
        const int n = ::backtrace(frames, 64);
        ::backtrace_symbols_fd(frames, n, 2);   // 直接写 stderr(fd=2)
        std::fflush(stderr);
        ::_exit(134);
    });
}

namespace {
// 下载状态:worker 线程写、主线程读,必须原子/加锁 —— 直接共享裸 bool/std::string
// 是数据竞争(Swift 侧每秒轮询,读到撕裂的 std::string 会崩)。
std::atomic<long long> g_dlReceived{0};
std::atomic<long long> g_dlTotal{-1};
std::atomic<bool> g_dlFinished{false};
std::mutex g_dlMsgMutex;
std::string g_dlMessage;
std::atomic<bool> g_dlStarted{false};

void setDlMessage(const std::string& msg)
{
    std::lock_guard<std::mutex> lock(g_dlMsgMutex);
    g_dlMessage = msg;
}

std::string copyDlMessage()
{
    std::lock_guard<std::mutex> lock(g_dlMsgMutex);
    return g_dlMessage;
}
}  // namespace

extern "C" int ccgsl_download_start(const char* url, const char* destPath, int segments,
                                    const char* fallbackUrl)
{
    g_dlReceived.store(0);
    g_dlTotal.store(-1);
    g_dlFinished.store(false);
    setDlMessage(std::string());
    auto& task = ccgsl::CCGSLDownloadTask::instance();
    task.setProgressCallback([](int64_t received, int64_t total) {
        g_dlReceived.store(received);
        g_dlTotal.store(total);
    });
    task.setFinishedCallback([](bool ok, const std::string& message) {
        setDlMessage(ok ? std::string() : message);
        g_dlFinished.store(true);
    });
    const bool ok = task.start(url != nullptr ? std::string(url) : std::string(),
                               destPath != nullptr ? std::string(destPath) : std::string(),
                               segments,
                               fallbackUrl != nullptr ? std::string(fallbackUrl) : std::string());
    if (!ok) {
        setDlMessage("派发失败");
        g_dlFinished.store(true);
    }
    g_dlStarted.store(ok);
    return ok ? 1 : 0;
}

extern "C" long long ccgsl_download_received(void) { return g_dlReceived.load(); }
extern "C" long long ccgsl_download_total(void) { return g_dlTotal.load(); }
extern "C" int ccgsl_download_finished(void) { return g_dlFinished.load() ? 1 : 0; }
extern "C" int ccgsl_download_started(void) { return g_dlStarted.load() ? 1 : 0; }

// 返回副本:调用方拿到的指针在下次调用前有效,不会被 worker 线程改写。
extern "C" const char* ccgsl_download_message(void)
{
    static std::mutex s_mutex;
    static thread_local std::string s_copy;
    std::lock_guard<std::mutex> lock(s_mutex);
    s_copy = copyDlMessage();
    return s_copy.c_str();
}

// 暂停/继续/取消都作用于单例下载任务(与 Windows 端一致),不是每个任务一份状态。
extern "C" void ccgsl_download_pause(void)
{
    ccgsl::CCGSLDownloadTask::instance().pause();
}

extern "C" void ccgsl_download_resume(void)
{
    ccgsl::CCGSLDownloadTask::instance().resume();
}

extern "C" void ccgsl_download_cancel(void)
{
    ccgsl::CCGSLDownloadTask::instance().cancel();
}

extern "C" int ccgsl_download_active(void)
{
    return ccgsl::CCGSLDownloadTask::instance().isDownloading() ? 1 : 0;
}

extern "C" int ccgsl_download_paused(void)
{
    return ccgsl::CCGSLDownloadTask::instance().isPaused() ? 1 : 0;
}

// 下载记录:与 Windows 一致写入 CCGSL/Downloads/download_entries.json(含 MD5)。
extern "C" int ccgsl_download_register_entry(const char* fileName, const char* coreType,
                                             const char* mcVersion, const char* buildLabel)
{
    try {
        nlohmann::json extra = nlohmann::json::object();
        extra["core_type"] = coreType != nullptr ? coreType : "";
        extra["mc_version"] = mcVersion != nullptr ? mcVersion : "";
        extra["build_label"] = buildLabel != nullptr ? buildLabel : "";
        ccgsl::CCGSLDownloadEntries::instance().addCoreEntry(
            fileName != nullptr ? fileName : "", extra);
        return 1;
    } catch (...) {
        return 0;
    }
}

extern "C" const char* ccgsl_download_entries_json(void)
{
    static thread_local std::string value;
    try {
        value = ccgsl::CCGSLDownloadEntries::instance().entriesList().dump();
    } catch (...) {
        value = "[]";
    }
    return value.c_str();
}

// 读配置项:界面按 Download/saveSameFileException 决定同名文件处理方式。
extern "C" const char* ccgsl_config_value(const char* group, const char* key, const char* fallback)
{
    static thread_local std::string value;
    try {
        value = ccgsl::CCGSLConfigManager::instance().value(
            group != nullptr ? group : "", key != nullptr ? key : "",
            fallback != nullptr ? fallback : "");
    } catch (...) {
        value = fallback != nullptr ? fallback : "";
    }
    return value.c_str();
}

extern "C" const char* ccgsl_server_get_java(const char* name)
{
    static thread_local std::string value;
    try {
        const auto cfg = ccgsl::CCGSLServerManager::instance().readServerConfig(
            name != nullptr ? std::string(name) : std::string());
        value = cfg.is_object() ? cfg.value("java_path", std::string()) : std::string();
    } catch (...) {
        value.clear();
    }
    return value.c_str();
}

extern "C" const char* ccgsl_server_create(const char* cfgJson, const char* corePath,
                                           int acceptEula)
{
    try {
        ccgsl::json cfg = ccgsl::json::parse(cfgJson != nullptr ? cfgJson : "{}");
        g_serverError = ccgsl::CCGSLServerManager::instance().createServer(
            cfg, corePath != nullptr ? std::string(corePath) : std::string(),
            acceptEula != 0);
        return g_serverError.c_str();
    } catch (const std::exception& e) {
        g_serverError = std::string("建服异常: ") + e.what();
        return g_serverError.c_str();
    } catch (...) {
        g_serverError = "建服异常(未知)";
        return g_serverError.c_str();
    }
}

namespace {
thread_local std::string g_schedJson;
thread_local std::string g_schedErr;
}  // namespace

extern "C" const char* ccgsl_scheduler_tasks(const char* server)
{
    try {
        g_schedJson = ccgsl::CCGSLScheduler::instance()
                          .tasks(server != nullptr ? std::string(server) : std::string())
                          .dump();
        return g_schedJson.c_str();
    } catch (const std::exception& e) {
        g_schedErr = std::string("读取任务失败: ") + e.what();
        return "[]";
    } catch (...) {
        g_schedErr = "读取任务失败(未知)";
        return "[]";
    }
}

extern "C" const char* ccgsl_scheduler_save(const char* server, const char* tasksJson)
{
    try {
        const ccgsl::json tasks = ccgsl::json::parse(tasksJson != nullptr ? tasksJson : "[]");
        g_schedErr = ccgsl::CCGSLScheduler::instance().saveTasks(
            server != nullptr ? std::string(server) : std::string(), tasks);
    } catch (const std::exception& e) {
        g_schedErr = std::string("保存任务失败: ") + e.what();
    } catch (...) {
        g_schedErr = "保存任务失败(未知)";
    }
    return g_schedErr.c_str();
}

extern "C" const char* ccgsl_scheduler_save_if_current(const char* server, const char* tasksJson,
                                                       const char* snapshot)
{
    try {
        const auto tasks = ccgsl::json::parse(tasksJson != nullptr ? tasksJson : "[]");
        g_schedErr = ccgsl::CCGSLScheduler::instance().saveTasksIfCurrent(
            server != nullptr ? server : "", tasks, snapshot != nullptr ? snapshot : "");
    } catch (...) {
        g_schedErr = "保存任务失败";
    }
    return g_schedErr.c_str();
}

extern "C" const char* ccgsl_scheduler_validate(const char* taskJson)
{
    try {
        const ccgsl::json task = ccgsl::json::parse(taskJson != nullptr ? taskJson : "{}");
        g_schedErr = ccgsl::CCGSLScheduler::instance().validateTask(task);
    } catch (const std::exception& e) {
        g_schedErr = std::string("任务解析失败: ") + e.what();
    } catch (...) {
        g_schedErr = "任务解析失败(未知)";
    }
    return g_schedErr.c_str();
}

extern "C" const char* ccgsl_scheduler_next_run(const char* taskJson)
{
    static thread_local std::string value;
    try {
        const ccgsl::json task = ccgsl::json::parse(taskJson != nullptr ? taskJson : "{}");
        value = ccgsl::CCGSLScheduler::instance().nextRun(task);
    } catch (...) {
        value.clear();
    }
    return value.c_str();
}

extern "C" const char* ccgsl_scheduler_cron_next(const char* expr)
{
    static thread_local std::string value;
    try {
        value = ccgsl::CCGSLScheduler::instance().cronNextRun(
            expr != nullptr ? std::string(expr) : std::string());
    } catch (...) {
        value.clear();
    }
    return value.c_str();
}

extern "C" const char* ccgsl_error_detect(const char* logText)
{
    static thread_local std::string value;
    try {
        // 逐行喂给 core 的错误识别器(它内部维护跨行上下文:messages 行数等),
        // 返回最后识别到的错误摘要 —— 与 Windows 版「错误分析」同一套规则。
        ccgsl::CCGSLServerErrorHandler handler;
        const std::string text = logText != nullptr ? std::string(logText) : std::string();
        std::string last;
        size_t start = 0;
        while (start <= text.size()) {
            const size_t nl = text.find('\n', start);
            const std::string line = text.substr(start, nl == std::string::npos ? std::string::npos
                                                                              : nl - start);
            const std::string msg = handler.detect(line);
            if (!msg.empty()) {
                last = msg;
            }
            if (nl == std::string::npos) {
                break;
            }
            start = nl + 1;
        }
        value = last;
    } catch (...) {
        value.clear();
    }
    return value.c_str();
}

namespace {
struct LiveStats {
    double cpu = 0;
    double memMb = 0;
    double memPercent = 0;
    double totalMb = 0;
    double netDown = 0;
    double netUp = 0;
    bool valid = false;
    std::chrono::steady_clock::time_point at{};
};
std::mutex g_statsMutex;
std::map<std::string, LiveStats> g_liveStats;
bool g_statsListenerInstalled = false;
}  // namespace


extern "C" void ccgsl_server_stats(const char* name, double* cpu, double* memMb,
                                   double* memPercent, double* netDown, double* netUp)
{
    const std::string server = name != nullptr ? std::string(name) : std::string();
    std::lock_guard<std::mutex> lock(g_statsMutex);
    const auto it = g_liveStats.find(server);
    // 采样超过 5 秒没更新即视为失效(服务器刚停/采样线程未挂载),避免界面显示陈旧数据。
    const bool fresh = it != g_liveStats.end() && it->second.valid
                       && std::chrono::steady_clock::now() - it->second.at
                              < std::chrono::seconds(5);
    if (cpu != nullptr) *cpu = fresh ? it->second.cpu : 0;
    if (memMb != nullptr) *memMb = fresh ? it->second.memMb : 0;
    if (memPercent != nullptr) *memPercent = fresh ? it->second.memPercent : 0;
    if (netDown != nullptr) *netDown = fresh ? it->second.netDown : 0;
    if (netUp != nullptr) *netUp = fresh ? it->second.netUp : 0;
}

extern "C" void ccgsl_coreyun_fetch_cores(void (*cb)(const char*))
{
    g_apiCb = cb;
    ccgsl::CCGSLDownloadApi::instance().setCoreyunCoresCallback(
        [](const ccgsl::json& v) { deliverJson(v); });
    ccgsl::CCGSLDownloadApi::instance().fetchCoreyunCores();
}

extern "C" void ccgsl_coreyun_fetch_versions(const char* coreType, void (*cb)(const char*))
{
    g_apiCb = cb;
    ccgsl::CCGSLDownloadApi::instance().setCoreyunVersionsCallback(
        [](const std::string&, const ccgsl::json& v) { deliverJson(v); });
    ccgsl::CCGSLDownloadApi::instance().fetchCoreyunVersions(
        coreType != nullptr ? std::string(coreType) : std::string());
}

extern "C" void ccgsl_coreyun_fetch_builds(const char* coreType, const char* mcVersion,
                                           void (*cb)(const char*))
{
    g_apiCb = cb;
    ccgsl::CCGSLDownloadApi::instance().setCoreyunBuildsCallback(
        [](const std::string&, const std::string&, const ccgsl::json& v) { deliverJson(v); });
    ccgsl::CCGSLDownloadApi::instance().fetchCoreyunBuilds(
        coreType != nullptr ? std::string(coreType) : std::string(),
        mcVersion != nullptr ? std::string(mcVersion) : std::string());
}

extern "C" const char* ccgsl_http_get_text(const char* url)
{
    static thread_local std::string value;
    try {
        value = ccgsl::syncHttpRequest(L"GET",
                                       ccgsl::utf8ToWide(url != nullptr ? url : ""),
                                       std::string(), L"", 25, L"Mozilla/5.0 CCGSL/1.0");
    } catch (...) {
        value.clear();
    }
    return value.c_str();
}

// 带诊断的同步 GET(原 ccgsl_http_get_text 的「失败返回空串」语义**一个字不动**,别的调用点不受影响)。
// 成功/失败都返回一段 JSON:{"curl":0,"http":200,"curlText":"No error","body":"…","truncated":false}
//   curl != 0   → 传输层失败(DNS 失败 / 连接被拒 / 超时 / 证书问题…)
//   http >= 400 → 传输成功但对方返回了错误状态
// 为什么需要它:更新检查原来只拿到空串,界面只能说「网络不通或格式不对」,分不清哪一步坏了。
// 与 ccgsl_http_get_text 一样用 static thread_local 缓冲:同一线程并发调用会互相踩,
// 调用方要么串行、要么把返回值立刻深拷贝走(仓库里所有调用点都是后者)。
extern "C" const char* ccgsl_http_get_text_status(const char* url, int timeoutSec)
{
    static thread_local std::string value;
    try {
        struct Buf {
            std::string data;
            bool truncated = false;
        } buf;
        // 上限 1 MiB:清单只有几百字节;地址被填成一个大文件时不至于把内存和
        // 之后 dump 出来的 JSON 一起撑爆(超出部分丢掉并置 truncated)。
        constexpr size_t kMaxBody = 1024 * 1024;
        const auto writeCb = [](char* ptr, size_t size, size_t nmemb, void* ud) -> size_t {
            auto* b = static_cast<Buf*>(ud);
            const size_t n = size * nmemb;
            if (b->data.size() < kMaxBody) {
                b->data.append(ptr, std::min(n, kMaxBody - b->data.size()));
            } else {
                b->truncated = true;
            }
            return n; // 必须回报「全收」,否则 curl 会当成写失败
        };
        nlohmann::json out;
        out["curl"] = 0;
        out["http"] = 0;
        out["curlText"] = "";
        out["body"] = "";
        out["truncated"] = false;

        const long total = timeoutSec > 0 ? static_cast<long>(timeoutSec) : 25L;
        const char* u = url != nullptr ? url : "";
        CURLcode rc = CURLE_OK;
        long httpCode = 0;
        std::string curlText;
        CURL* curl = curl_easy_init();
        if (curl == nullptr) {
            rc = CURLE_FAILED_INIT;
            curlText = "curl_easy_init failed";
        } else {
            curl_easy_setopt(curl, CURLOPT_URL, u);
            curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
            curl_easy_setopt(curl, CURLOPT_MAXREDIRS, 10L);
            // 连接阶段单独给上限:DNS 失败 / 连接被拒这类不该让用户等满总超时。
            curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, total < 10 ? total : 10L);
            curl_easy_setopt(curl, CURLOPT_TIMEOUT, total);
            curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, +writeCb);
            curl_easy_setopt(curl, CURLOPT_WRITEDATA, &buf);
            curl_easy_setopt(curl, CURLOPT_USERAGENT, "Mozilla/5.0 CCGSL/1.0");
            curl_easy_setopt(curl, CURLOPT_ACCEPT_ENCODING, ""); // 带 gzip 的清单也能读
            rc = curl_easy_perform(curl);
            curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &httpCode);
            curl_easy_cleanup(curl);
            curlText = curl_easy_strerror(rc);
        }
        out["curl"] = static_cast<int>(rc);
        out["curlText"] = curlText;
        out["http"] = static_cast<int>(httpCode);
        out["body"] = buf.data;
        out["truncated"] = buf.truncated;
        // error_handler_t::replace:对方返回二进制/非 UTF-8 时 dump 不抛异常(否则整条
        // 诊断信息会退化成空串,又回到「什么都看不出来」的老问题)。
        value = out.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace);
    } catch (...) {
        value = "{}";
    }
    return value.c_str();
}

// 带自定义请求头的同步 GET(CurseForge 需要 x-api-key 这类头)。
// headersJson: {"x-api-key":"...","Accept":"application/json"};失败返回带 __transport_error 的 JSON。
extern "C" const char* ccgsl_http_get_headers(const char* url, const char* headersJson)
{
    static thread_local std::string value;
    value.clear();
    CURL* curl = curl_easy_init();
    if (curl == nullptr) {
        return value.c_str();
    }
    struct Buf {
        std::string data;
    } buf;
    const auto writeCb = [](char* ptr, size_t size, size_t nmemb, void* ud) -> size_t {
        auto* b = static_cast<Buf*>(ud);
        b->data.append(ptr, size * nmemb);
        return size * nmemb;
    };
    struct curl_slist* headers = nullptr;
    headers = curl_slist_append(headers, "Accept: application/json");
    try {
        const auto hj = nlohmann::json::parse(headersJson != nullptr ? headersJson : "{}");
        for (auto it = hj.begin(); it != hj.end(); ++it) {
            const std::string line = it.key() + ": " + it.value().get<std::string>();
            headers = curl_slist_append(headers, line.c_str());
        }
    } catch (...) {
    }
    curl_easy_setopt(curl, CURLOPT_URL, url != nullptr ? url : "");
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, +writeCb);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &buf);
    curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(curl, CURLOPT_USERAGENT, "CCGSL/1.0");
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 20L);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, 30L);
    const CURLcode rc = curl_easy_perform(curl);
    long httpCode = 0;
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &httpCode);
    curl_slist_free_all(headers);
    curl_easy_cleanup(curl);
    if (rc != CURLE_OK) {
        value = std::string("{\"__transport_error\":\"") + curl_easy_strerror(rc)
                + "\",\"__http_code\":" + std::to_string(httpCode) + "}";
        return value.c_str();
    }
    value = buf.data;
    if (httpCode >= 400) {
        // 失败也带出 HTTP 状态码,调用方才能区分"没配 Key(403)""查不到(404)"等。
        //
        // ⚠ 这条 try/catch 是**崩溃防线**,成因以审计实测为准(订正一处早先写错的注释,T5):
        //   · `nlohmann::json(std::string)` 是**字符串构造**(不解析)⇒ 纯 ASCII 的 HTML
        //     到这里不抛,旧代码在 ASCII 夹具下**也**是安全的(所以旧判据不判别);
        //   · 真正抛的是 `dump()` 的**严格 UTF-8 错误处理器**:响应体含非 UTF-8 字节
        //     (GBK/GB18030 的 403/502 错误页)时抛 `type_error.316`,
        //     而异常从 extern "C" 里逃出去 = `std::terminate`(整个进程没了)。
        //   ⇒ 兜法:**换 replace 处理器 dump**(把非法字节替换成 U+FFFD),不再抛。
        //   合法 JSON 的形态**逐字节不变**(仍走上面那条无 handler 的 dump 分支)。
        std::string bodyJson;
        try {
            bodyJson = nlohmann::json(buf.data).dump();
        } catch (...) {
            bodyJson = nlohmann::json(buf.data).dump(-1, ' ', false,
                                                     nlohmann::json::error_handler_t::replace);
        }
        value = std::string("{\"__http_code\":") + std::to_string(httpCode)
                + ",\"__body\":" + bodyJson + "}";
    }
    return value.c_str();
}

// 带鉴权的 JSON POST(OpenAI 兼容接口):同步执行,调用方负责放到后台线程。
extern "C" const char* ccgsl_http_post_json(const char* url, const char* bearer,
                                            const char* bodyJson, int timeoutSec)
{
    static thread_local std::string value;
    value.clear();
    CURL* curl = curl_easy_init();
    if (curl == nullptr) {
        return value.c_str();
    }
    struct Buf {
        std::string data;
    } buf;
    const auto writeCb = [](char* ptr, size_t size, size_t nmemb, void* ud) -> size_t {
        auto* b = static_cast<Buf*>(ud);
        b->data.append(ptr, size * nmemb);
        return size * nmemb;
    };
    struct curl_slist* headers = nullptr;
    headers = curl_slist_append(headers, "Content-Type: application/json");
    std::string auth;
    if (bearer != nullptr && *bearer != '\0') {
        auth = std::string("Authorization: Bearer ") + bearer;
        headers = curl_slist_append(headers, auth.c_str());
    }
    curl_easy_setopt(curl, CURLOPT_URL, url != nullptr ? url : "");
    curl_easy_setopt(curl, CURLOPT_POST, 1L);
    curl_easy_setopt(curl, CURLOPT_POSTFIELDS, bodyJson != nullptr ? bodyJson : "");
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, +writeCb);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &buf);
    curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 20L);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, static_cast<long>(timeoutSec > 0 ? timeoutSec : 60));
    const CURLcode rc = curl_easy_perform(curl);
    long httpCode = 0;
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &httpCode);
    curl_slist_free_all(headers);
    curl_easy_cleanup(curl);
    if (rc != CURLE_OK) {
        value = std::string("{\"__transport_error\":\"") + curl_easy_strerror(rc)
                + "\",\"__http_code\":" + std::to_string(httpCode) + "}";
        return value.c_str();
    }
    value = buf.data;
    return value.c_str();
}

// 与 ccgsl_http_post_json 同一套 libcurl 设置,区别只在于把 curl 错误码/HTTP 状态码
// 一起交出来 —— AI 接口那条路径要靠它们把「连不上」「Key 不对」「对方 5xx」「HTML 错误页」
// 分成不同的用户提示(只回响应体时这四种在上层长得一模一样)。
extern "C" const char* ccgsl_http_post_json_status_to(const char* url, const char* bearer,
                                                      const char* bodyJson, int timeoutSec,
                                                      int connectSec)
{
    static thread_local std::string value;
    value.clear();
    CURL* curl = curl_easy_init();
    if (curl == nullptr) {
        value = "{\"curl\":-1,\"curlText\":\"curl_easy_init failed\",\"http\":0,\"body\":\"\"}";
        return value.c_str();
    }
    struct Buf {
        std::string data;
    } buf;
    const auto writeCb = [](char* ptr, size_t size, size_t nmemb, void* ud) -> size_t {
        auto* b = static_cast<Buf*>(ud);
        b->data.append(ptr, size * nmemb);
        return size * nmemb;
    };
    struct curl_slist* headers = nullptr;
    headers = curl_slist_append(headers, "Content-Type: application/json");
    std::string auth;
    if (bearer != nullptr && *bearer != '\0') {
        auth = std::string("Authorization: Bearer ") + bearer;
        headers = curl_slist_append(headers, auth.c_str());
    }
    curl_easy_setopt(curl, CURLOPT_URL, url != nullptr ? url : "");
    curl_easy_setopt(curl, CURLOPT_POST, 1L);
    curl_easy_setopt(curl, CURLOPT_POSTFIELDS, bodyJson != nullptr ? bodyJson : "");
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, +writeCb);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &buf);
    curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT,
                     static_cast<long>(connectSec > 0 ? connectSec : 20));
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, static_cast<long>(timeoutSec > 0 ? timeoutSec : 60));
    const CURLcode rc = curl_easy_perform(curl);
    long httpCode = 0;
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &httpCode);
    curl_slist_free_all(headers);
    curl_easy_cleanup(curl);
    nlohmann::json out;
    out["curl"] = static_cast<int>(rc);
    out["curlText"] = curl_easy_strerror(rc);
    out["http"] = static_cast<int>(httpCode);
    // error_handler_t::replace:对方返回二进制/非 UTF-8(HTML 错误页)时 dump 不抛异常。
    out["body"] = buf.data;
    value = out.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace);
    return value.c_str();
}

// 旧入口:行为**逐字节不变**(连接超时仍是写死的 20s),内部委托上面那个新入口。
extern "C" const char* ccgsl_http_post_json_status(const char* url, const char* bearer,
                                                   const char* bodyJson, int timeoutSec)
{
    return ccgsl_http_post_json_status_to(url, bearer, bodyJson, timeoutSec, 20);
}

// ===========================================================================
// 云存档:带状态码的通用 HTTP(见头文件声明处的说明;纯新增)
// ===========================================================================
namespace {

// 头集合的**唯一**构造处:JSON 对象 → curl_slist。只转发,不猜、不加、不改。
// 值必须是字符串;非字符串(数字/布尔/对象)一律跳过(宁可少一个头,也不要一个形状不明的头)。
struct CloudHeaderList {
    curl_slist* list = nullptr;
    ~CloudHeaderList() { if (list != nullptr) { curl_slist_free_all(list); } }
    void add(const std::string& line) { list = curl_slist_append(list, line.c_str()); }
    void addJson(const char* headersJson)
    {
        if (headersJson == nullptr) { return; }
        try {
            const auto hj = nlohmann::json::parse(headersJson);
            if (!hj.is_object()) { return; }
            for (auto it = hj.begin(); it != hj.end(); ++it) {
                if (it.value().is_string()) {
                    add(it.key() + ": " + it.value().get<std::string>());
                }
            }
        } catch (...) {
        }
    }
};

// 统一的结果 JSON(四个新入口共用;**看字节统一,不看代码统一**)。
std::string cloudHttpResult(CURLcode rc, long httpCode, const std::string& body,
                            long long bytes, bool withBytes,
                            const std::map<std::string, std::string>& hdrs = {})
{
    nlohmann::json out;
    out["curl"] = static_cast<int>(rc);
    out["curlText"] = curl_easy_strerror(rc);
    out["http"] = static_cast<int>(httpCode);
    // error_handler_t::replace:对方返回二进制/非 UTF-8 时 dump 不抛异常。
    out["body"] = body;
    if (withBytes) { out["bytes"] = bytes; }
    // 只回**白名单**里的响应头(调用方要按它们决策:429 的 Retry-After、Range 的 Content-Range、
    // 405 的 Allow)。整份响应头不回 —— 它可能很大,而且没有第二个用途。
    nlohmann::json h = nlohmann::json::object();
    for (const auto& kv : hdrs) { h[kv.first] = kv.second; }
    out["headers"] = h;
    return out.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace);
}

// 响应头白名单捕获(大小写不敏感地取头名,原样存值)。
struct CloudHdrCap {
    std::map<std::string, std::string> keep;
};

size_t cloudHdrCb(char* ptr, size_t size, size_t nmemb, void* ud)
{
    auto* c = static_cast<CloudHdrCap*>(ud);
    const std::string line(ptr, size * nmemb);
    const size_t colon = line.find(':');
    if (colon != std::string::npos && colon > 0) {
        std::string name = line.substr(0, colon);
        for (auto& ch : name) { ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch))); }
        if (name == "retry-after" || name == "content-range" || name == "allow") {
            std::string v = line.substr(colon + 1);
            while (!v.empty() && (v.back() == '\r' || v.back() == '\n' || v.back() == ' ')) { v.pop_back(); }
            size_t b = 0;
            while (b < v.size() && v[b] == ' ') { ++b; }
            c->keep[name] = v.substr(b);
        }
    }
    return size * nmemb;
}

// 响应体上限(诊断用,与 ccgsl_http_get_text_status 同一手口径):
// 云存档的 JSON 响应都很小;对方回 HTML 错误页/大文件时不至于把内存撑爆。
constexpr size_t kCloudHttpMaxBody = 4u * 1024u * 1024u;

struct CloudBodyBuf {
    std::string data;
    bool truncated = false;
};

size_t cloudBodyWrite(char* ptr, size_t size, size_t nmemb, void* ud)
{
    auto* b = static_cast<CloudBodyBuf*>(ud);
    const size_t n = size * nmemb;
    if (b->data.size() < kCloudHttpMaxBody) {
        b->data.append(ptr, std::min(n, kCloudHttpMaxBody - b->data.size()));
    } else {
        b->truncated = true;
    }
    return n; // 必须回报"全收",否则 curl 当成写失败
}

// 上传侧的读回调:从**已经定位好的**文件流里读一段(只读本次声明的长度)。
struct CloudFileSlice {
    FILE* f = nullptr;
    long long remaining = 0;
    long long sent = 0;
};

size_t cloudFileRead(char* ptr, size_t size, size_t nmemb, void* ud)
{
    auto* s = static_cast<CloudFileSlice*>(ud);
    if (s->f == nullptr || s->remaining <= 0) { return 0; }
    size_t want = size * nmemb;
    if (static_cast<long long>(want) > s->remaining) { want = static_cast<size_t>(s->remaining); }
    const size_t got = fread(ptr, 1, want, s->f);
    s->remaining -= static_cast<long long>(got);
    s->sent += static_cast<long long>(got);
    return got;
}

// 落盘侧的状态行捕获(见 ccgsl_http_get_to_file_status 的"200 就截断重写")。
struct CloudToFile {
    std::string path;
    long long resumeFrom = 0;
    long httpCode = 0;
    long long written = 0;
    FILE* f = nullptr;
    bool opened = false;
    bool failed = false;
    // 4xx/5xx 的**错误体**绝不写进目标文件(否则一次 404 就把半个 .partial 覆盖成错误 JSON);
    // 它单独收在这里,调用方靠它显示服务端原话。
    std::string errBody;
    CloudHdrCap* cap = nullptr;

    bool openFor(long status)
    {
        if (opened) { return true; }
        opened = true;
        // 206 + resumeFrom>0 ⇒ 续写;其余一律截断重写(含服务端不支持 Range 的 200)。
        if (status == 206 && resumeFrom > 0) {
            f = fopen(path.c_str(), "r+b");
            if (f == nullptr) { failed = true; return false; }
            if (fseek(f, static_cast<long>(resumeFrom), SEEK_SET) != 0) {
                fclose(f); f = nullptr; failed = true; return false;
            }
            written = resumeFrom;
        } else {
            f = fopen(path.c_str(), "wb");
            if (f == nullptr) { failed = true; return false; }
            written = 0;
        }
        return true;
    }
    ~CloudToFile() { if (f != nullptr) { fclose(f); } }
};

// **一个**头回调做两件事(状态行 + 白名单头)。分两个回调会互相覆盖
// (CURLOPT_HEADERFUNCTION 只有一个槽位)⇒ 状态码永远读不到,这正是要避免的静默失效。
size_t cloudToFileHeader(char* ptr, size_t size, size_t nmemb, void* ud)
{
    auto* t = static_cast<CloudToFile*>(ud);
    const std::string line(ptr, size * nmemb);
    // "HTTP/1.1 206 Partial Content" —— 只认第一段(3 位数字),足够判定续写还是重写。
    if (line.rfind("HTTP/", 0) == 0) {
        const size_t sp = line.find(' ');
        if (sp != std::string::npos && sp + 3 < line.size()) {
            t->httpCode = std::strtol(line.c_str() + sp + 1, nullptr, 10);
        }
        return size * nmemb;
    }
    if (t->cap != nullptr) {
        const size_t colon = line.find(':');
        if (colon != std::string::npos && colon > 0) {
            std::string name = line.substr(0, colon);
            for (auto& ch : name) { ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch))); }
            if (name == "retry-after" || name == "content-range" || name == "allow") {
                std::string v = line.substr(colon + 1);
                while (!v.empty() && (v.back() == '\r' || v.back() == '\n' || v.back() == ' ')) { v.pop_back(); }
                size_t b = 0;
                while (b < v.size() && v[b] == ' ') { ++b; }
                t->cap->keep[name] = v.substr(b);
            }
        }
    }
    return size * nmemb;
}

size_t cloudToFileWrite(char* ptr, size_t size, size_t nmemb, void* ud)
{
    auto* t = static_cast<CloudToFile*>(ud);
    const size_t n = size * nmemb;
    if (t->httpCode >= 400) {
        if (t->errBody.size() < kCloudHttpMaxBody) {
            t->errBody.append(ptr, std::min(n, kCloudHttpMaxBody - t->errBody.size()));
        }
        return n; // 不进文件
    }
    if (!t->openFor(t->httpCode)) { return 0; }
    const size_t w = fwrite(ptr, 1, n, t->f);
    t->written += static_cast<long long>(w);
    return w;
}

} // namespace

extern "C" const char* ccgsl_http_request_status(const char* method, const char* url,
                                                 const char* headersJson, const char* bodyJson,
                                                 int timeoutSec, int connectSec)
{
    static thread_local std::string value;
    value.clear();
    CURL* curl = curl_easy_init();
    if (curl == nullptr) {
        value = "{\"curl\":-1,\"curlText\":\"curl_easy_init failed\",\"http\":0,\"body\":\"\"}";
        return value.c_str();
    }
    const std::string m = (method != nullptr && *method != '\0') ? std::string(method) : "GET";
    CloudBodyBuf buf;
    CloudHeaderList headers;
    CloudHdrCap cap;
    headers.addJson(headersJson);
    const bool hasBody = (bodyJson != nullptr && *bodyJson != '\0');
    curl_easy_setopt(curl, CURLOPT_URL, url != nullptr ? url : "");
    curl_easy_setopt(curl, CURLOPT_CUSTOMREQUEST, m.c_str());
    if (hasBody) {
        curl_easy_setopt(curl, CURLOPT_POSTFIELDS, bodyJson);
        curl_easy_setopt(curl, CURLOPT_POSTFIELDSIZE_LARGE,
                         static_cast<curl_off_t>(std::strlen(bodyJson)));
    }
    if (headers.list != nullptr) { curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers.list); }
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, +cloudBodyWrite);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &buf);
    curl_easy_setopt(curl, CURLOPT_HEADERFUNCTION, +cloudHdrCb);
    curl_easy_setopt(curl, CURLOPT_HEADERDATA, &cap);
    // 不跟随重定向:云存档的接口都在同一域上,跟随只会把 Authorization 带到别处。
    curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 0L);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT,
                     static_cast<long>(connectSec > 0 ? connectSec : 20));
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, static_cast<long>(timeoutSec > 0 ? timeoutSec : 60));
    const CURLcode rc = curl_easy_perform(curl);
    long httpCode = 0;
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &httpCode);
    curl_easy_cleanup(curl);
    value = cloudHttpResult(rc, httpCode, buf.data, 0, false, cap.keep);
    return value.c_str();
}

extern "C" const char* ccgsl_http_get_headers_status(const char* url, const char* headersJson,
                                                     int timeoutSec, int connectSec)
{
    return ccgsl_http_request_status("GET", url, headersJson, nullptr, timeoutSec, connectSec);
}

extern "C" const char* ccgsl_http_put_file_slice_status(const char* url, const char* headersJson,
                                                        const char* filePath, long long offset,
                                                        long long length, int timeoutSec,
                                                        int connectSec)
{
    static thread_local std::string value;
    value.clear();
    CURL* curl = curl_easy_init();
    if (curl == nullptr) {
        value = "{\"curl\":-1,\"curlText\":\"curl_easy_init failed\",\"http\":0,\"body\":\"\"}";
        return value.c_str();
    }
    CloudBodyBuf buf;
    CloudHeaderList headers;
    CloudHdrCap cap;
    headers.addJson(headersJson);
    // 关掉 `Expect: 100-continue`:它不是我们的契约头(桌面端 WinRT 那条路也不发它),
    // 而大 body 时 curl 会自己加上并等 1 秒 —— 分片上传下这是白等。
    headers.add("Expect:");
    CloudFileSlice slice;
    slice.f = (filePath != nullptr) ? fopen(filePath, "rb") : nullptr;
    if (slice.f == nullptr) {
        curl_easy_cleanup(curl);
        // 打不开文件 = 本地上传侧的可执行错误(curl=-1 与"传输失败"同一个判定口)
        value = "{\"curl\":-1,\"curlText\":\"open local file failed\",\"http\":0,\"body\":\"\"}";
        return value.c_str();
    }
    if (offset > 0) { fseek(slice.f, static_cast<long>(offset), SEEK_SET); }
    slice.remaining = length;
    curl_easy_setopt(curl, CURLOPT_URL, url != nullptr ? url : "");
    curl_easy_setopt(curl, CURLOPT_UPLOAD, 1L);
    curl_easy_setopt(curl, CURLOPT_CUSTOMREQUEST, "PUT");
    curl_easy_setopt(curl, CURLOPT_READFUNCTION, +cloudFileRead);
    curl_easy_setopt(curl, CURLOPT_READDATA, &slice);
    if (length > 0) { curl_easy_setopt(curl, CURLOPT_INFILESIZE_LARGE, static_cast<curl_off_t>(length)); }
    if (headers.list != nullptr) { curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers.list); }
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, +cloudBodyWrite);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &buf);
    curl_easy_setopt(curl, CURLOPT_HEADERFUNCTION, +cloudHdrCb);
    curl_easy_setopt(curl, CURLOPT_HEADERDATA, &cap);
    curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 0L);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT,
                     static_cast<long>(connectSec > 0 ? connectSec : 20));
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, static_cast<long>(timeoutSec > 0 ? timeoutSec : 60));
    const CURLcode rc = curl_easy_perform(curl);
    long httpCode = 0;
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &httpCode);
    fclose(slice.f);
    curl_easy_cleanup(curl);
    value = cloudHttpResult(rc, httpCode, buf.data, slice.sent, true, cap.keep);
    return value.c_str();
}

extern "C" const char* ccgsl_http_get_to_file_status(const char* url, const char* headersJson,
                                                     const char* filePath, long long resumeFrom,
                                                     int timeoutSec, int connectSec)
{
    static thread_local std::string value;
    value.clear();
    if (filePath == nullptr || *filePath == '\0') {
        value = "{\"curl\":-1,\"curlText\":\"empty file path\",\"http\":0,\"body\":\"\",\"bytes\":0}";
        return value.c_str();
    }
    CURL* curl = curl_easy_init();
    if (curl == nullptr) {
        value = "{\"curl\":-1,\"curlText\":\"curl_easy_init failed\",\"http\":0,\"body\":\"\",\"bytes\":0}";
        return value.c_str();
    }
    CloudToFile to;
    to.path = filePath;
    to.resumeFrom = resumeFrom > 0 ? resumeFrom : 0;
    CloudHeaderList headers;
    CloudHdrCap cap;
    headers.addJson(headersJson);
    if (to.resumeFrom > 0) {
        headers.add("Range: bytes=" + std::to_string(to.resumeFrom) + "-");
    }
    curl_easy_setopt(curl, CURLOPT_URL, url != nullptr ? url : "");
    if (headers.list != nullptr) { curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers.list); }
    to.cap = &cap;
    curl_easy_setopt(curl, CURLOPT_HEADERFUNCTION, +cloudToFileHeader);
    curl_easy_setopt(curl, CURLOPT_HEADERDATA, &to);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, +cloudToFileWrite);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &to);
    curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 0L);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT,
                     static_cast<long>(connectSec > 0 ? connectSec : 20));
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, static_cast<long>(timeoutSec > 0 ? timeoutSec : 60));
    const CURLcode rc = curl_easy_perform(curl);
    long httpCode = 0;
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &httpCode);
    curl_easy_cleanup(curl);
    if (to.f != nullptr) { fflush(to.f); fclose(to.f); to.f = nullptr; }
    if (to.failed) {
        value = "{\"curl\":-1,\"curlText\":\"open local file failed\",\"http\":"
            + std::to_string(httpCode) + ",\"body\":\"\",\"bytes\":0}";
        return value.c_str();
    }
    value = cloudHttpResult(rc, httpCode, to.errBody, to.written, true, cap.keep);
    return value.c_str();
}

extern "C" void ccgsl_core_reload_language(void)
{
    try {
        ccgsl::setLanguageFromConfig();
    } catch (...) {
    }
}

// MARK: - 流式 POST(AI 逐字输出)

namespace {

/// 一次流式请求的全部状态。**只被这条请求自己的后台线程触碰**
/// (cancelFlag 例外:它是调用方的内存,任意线程读/原子写)。
struct StreamCtx {
    ccgsl_stream_meta_fn onMeta = nullptr;
    ccgsl_stream_chunk_fn onChunk = nullptr;
    ccgsl_stream_done_fn onDone = nullptr;
    void* userData = nullptr;
    volatile int* cancelFlag = nullptr;
    int httpCode = 0;
    int firstByteSec = 30;
    int totalSec = 600;
    bool sawBody = false;      // 已经收到过至少一个 body 字节(首字节超时的判据)
    bool cancelled = false;
    std::string contentType;
    std::chrono::steady_clock::time_point start;
    std::chrono::steady_clock::time_point lastByte;
};

/// 原子读取消标志(写侧见 ccgsl_http_stream_cancel)。
bool streamCancelled(volatile int* flag)
{
    if (flag == nullptr) {
        return false;
    }
    return __atomic_load_n(flag, __ATOMIC_RELAXED) != 0;
}

}  // namespace

// 响应头:拿到 HTTP 状态码与 Content-Type。要返回整行长度,否则 curl 当成写失败。
static size_t ccgslStreamHeaderCb(char* buffer, size_t size, size_t nitems, void* ud)
{
    auto* ctx = static_cast<StreamCtx*>(ud);
    const size_t len = size * nitems;
    const std::string line(buffer, len);
    // 状态行(HTTP/1.1 200 …)与后续的响应头都在这里过一次;每个响应段重取一次状态行。
    if (line.rfind("HTTP/", 0) == 0) {
        const size_t sp = line.find(' ');
        if (sp != std::string::npos && line.size() > sp + 4) {
            ctx->httpCode = std::atoi(line.c_str() + sp + 1);
        }
        ctx->contentType.clear();
    } else {
        const std::string key = "content-type:";
        if (line.size() > key.size()) {
            std::string lower;
            lower.reserve(key.size());
            for (size_t i = 0; i < key.size(); ++i) {
                lower.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(line[i]))));
            }
            if (lower == key) {
                size_t b = key.size();
                while (b < line.size() && (line[b] == ' ' || line[b] == '\t')) { ++b; }
                size_t e = line.size();
                while (e > b && (line[e - 1] == '\r' || line[e - 1] == '\n' || line[e - 1] == ' ')) { --e; }
                ctx->contentType = line.substr(b, e - b);
            }
        }
    }
    // 头部到齐即通知上层(此时还没读 body):空行 = 头部结束,上层据此知道对方是否真的按 SSE 回。
    if (ctx->onMeta != nullptr && (line == "\r\n" || line == "\n")) {
        ctx->onMeta(ctx->httpCode, ctx->contentType.c_str(), ctx->userData);
    }
    return len;
}

// 传输进度回调:取消 / 首字节超时 / 总超时三条都靠它兜住。
// 为什么不能只靠 CURLOPT_TIMEOUT:总超时是硬上限,对方"连上了但一直不吐字节"要等满它才断,
// 用户会觉得界面卡死。CURLOPT_CONNECTTIMEOUT 只管到 TCP 建连为止。所以首字节单独计时。
static int ccgslStreamProgressCb(void* ud, curl_off_t, curl_off_t, curl_off_t, curl_off_t)
{
    auto* ctx = static_cast<StreamCtx*>(ud);
    if (streamCancelled(ctx->cancelFlag)) {
        ctx->cancelled = true;
        return 1;  // 非 0 → curl 以 CURLE_ABORTED_BY_CALLBACK 收尾
    }
    const auto now = std::chrono::steady_clock::now();
    const double total = std::chrono::duration<double>(now - ctx->start).count();
    if (total > static_cast<double>(ctx->totalSec)) {
        return 1;
    }
    if (!ctx->sawBody) {
        if (total > static_cast<double>(ctx->firstByteSec)) {
            return 1;  // 首字节超时
        }
    } else {
        // 流中间也不能无限等:两个分片之间超过首字节超时同样判死。
        const double idle = std::chrono::duration<double>(now - ctx->lastByte).count();
        if (idle > static_cast<double>(ctx->firstByteSec)) {
            return 1;
        }
    }
    return 0;
}

// 写回调:分片**逐段交付**给上层,不再攒成整串。
static size_t ccgslStreamWriteCb(char* ptr, size_t size, size_t nmemb, void* ud)
{
    auto* ctx = static_cast<StreamCtx*>(ud);
    const size_t len = size * nmemb;
    if (streamCancelled(ctx->cancelFlag)) {
        ctx->cancelled = true;
        return 0;  // 短写 → curl CURLE_WRITE_ERROR,立即停止读取
    }
    ctx->sawBody = true;
    ctx->lastByte = std::chrono::steady_clock::now();
    if (ctx->onChunk != nullptr) {
        // 回调持有的是 curl 的接收缓冲,只在本次调用内有效;返回 0 表示上层要求中止。
        if (ctx->onChunk(ptr, len, ctx->userData) != len) {
            ctx->cancelled = true;
            return 0;
        }
    }
    return len;
}

extern "C" int ccgsl_http_post_stream(const char* url, const char* headersJson,
                                      const char* bodyJson, int firstByteSec, int totalSec,
                                      ccgsl_stream_meta_fn onMeta,
                                      ccgsl_stream_chunk_fn onChunk,
                                      ccgsl_stream_done_fn onDone,
                                      void* userData, volatile int* cancelFlag)
{
    if (url == nullptr || *url == '\0' || onChunk == nullptr || onDone == nullptr) {
        return 0;
    }
    // 上下文必须活得比请求久 → 堆上分配,后台线程结束时自行 delete。
    auto* ctx = new (std::nothrow) StreamCtx();
    if (ctx == nullptr) {
        return 0;
    }
    ctx->onMeta = onMeta;
    ctx->onChunk = onChunk;
    ctx->onDone = onDone;
    ctx->userData = userData;
    ctx->cancelFlag = cancelFlag;
    ctx->firstByteSec = firstByteSec > 0 ? firstByteSec : 30;
    ctx->totalSec = totalSec > 0 ? totalSec : 600;

    const std::string urlCopy = url;
    const std::string bodyCopy = bodyJson != nullptr ? bodyJson : "";
    const std::string headersCopy = headersJson != nullptr ? headersJson : "{}";

    // 线程语义:本函数立刻返回,回调在下面这条**每请求一条**的后台线程上触发。
    // detach 是安全的 —— 线程自己拥有 ctx 并在退出前 delete,不依赖调用方的生命周期。
    std::thread([ctx, urlCopy, bodyCopy, headersCopy]() {
        ctx->start = std::chrono::steady_clock::now();
        ctx->lastByte = ctx->start;
        CURL* curl = curl_easy_init();
        if (curl == nullptr) {
            if (ctx->onDone != nullptr) {
                ctx->onDone(static_cast<int>(CURLE_FAILED_INIT), "curl_easy_init failed",
                            0, 0, ctx->userData);
            }
            delete ctx;
            return;
        }
        struct curl_slist* headers = nullptr;
        headers = curl_slist_append(headers, "Content-Type: application/json");
        // 流式解析是按行做的:绝不能让 curl 自动解压后交给我们(那时内容长度与切分都对不上)。
        headers = curl_slist_append(headers, "Accept: text/event-stream");
        headers = curl_slist_append(headers, "Accept-Encoding: identity");
        try {
            const auto hj = nlohmann::json::parse(headersCopy);
            for (auto it = hj.begin(); it != hj.end(); ++it) {
                const std::string entry = it.key() + ": " + it.value().get<std::string>();
                headers = curl_slist_append(headers, entry.c_str());
            }
        } catch (...) {
        }
        curl_easy_setopt(curl, CURLOPT_URL, urlCopy.c_str());
        curl_easy_setopt(curl, CURLOPT_POST, 1L);
        curl_easy_setopt(curl, CURLOPT_POSTFIELDS, bodyCopy.c_str());
        curl_easy_setopt(curl, CURLOPT_POSTFIELDSIZE, static_cast<long>(bodyCopy.size()));
        curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
        curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
        // 非主线程用 curl:必须关掉信号式超时(否则 SIGALRM 会和宿主进程抢处理器)。
        curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
        curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, +ccgslStreamWriteCb);
        curl_easy_setopt(curl, CURLOPT_WRITEDATA, ctx);
        curl_easy_setopt(curl, CURLOPT_HEADERFUNCTION, +ccgslStreamHeaderCb);
        curl_easy_setopt(curl, CURLOPT_HEADERDATA, ctx);
        curl_easy_setopt(curl, CURLOPT_NOPROGRESS, 0L);
        curl_easy_setopt(curl, CURLOPT_XFERINFOFUNCTION, +ccgslStreamProgressCb);
        curl_easy_setopt(curl, CURLOPT_XFERINFODATA, ctx);
        // 传输层不缓冲:分片到了就回调,这才是"逐字出现"的前提。
        curl_easy_setopt(curl, CURLOPT_BUFFERSIZE, 1024L);
        curl_easy_setopt(curl, CURLOPT_TCP_NODELAY, 1L);
        // 首字节超时给连接阶段;总超时是硬上限(首字节/空闲由进度回调单独计时)。
        curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT,
                         static_cast<long>(ctx->firstByteSec > 0 ? ctx->firstByteSec : 30));
        curl_easy_setopt(curl, CURLOPT_TIMEOUT, static_cast<long>(ctx->totalSec));

        const CURLcode rc = curl_easy_perform(curl);
        long httpCode = 0;
        curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &httpCode);
        curl_slist_free_all(headers);
        curl_easy_cleanup(curl);
        const bool wasCancelled = ctx->cancelled || streamCancelled(ctx->cancelFlag);
        if (ctx->onDone != nullptr) {
            ctx->onDone(static_cast<int>(rc), curl_easy_strerror(rc),
                        static_cast<int>(httpCode), wasCancelled ? 1 : 0, ctx->userData);
        }
        delete ctx;
    }).detach();
    return 1;
}

extern "C" void ccgsl_http_stream_cancel(volatile int* cancelFlag)
{
    if (cancelFlag == nullptr) {
        return;
    }
    // 原子写:调用方(主线程)与请求线程之间没有别的同步手段。
    __atomic_store_n(cancelFlag, 1, __ATOMIC_RELAXED);
}

extern "C" void ccgsl_http_stream_cancel_reset(volatile int* cancelFlag)
{
    if (cancelFlag == nullptr) {
        return;
    }
    __atomic_store_n(cancelFlag, 0, __ATOMIC_RELAXED);
}

// 写配置:界面改 API 地址/模型/Key 都落到同一份 CCGSL_Config.json。
extern "C" int ccgsl_config_set_value(const char* group, const char* key, const char* value)
{
    try {
        ccgsl::CCGSLConfigManager::instance().setValue(
            group != nullptr ? group : "", key != nullptr ? key : "",
            value != nullptr ? value : "");
        return 1;
    } catch (...) {
        return 0;
    }
}

// 布尔/整数键必须按**真实 JSON 类型**落盘(审计项 10)。
// 上面那个文本入口写出来的是 JSON 字符串 "false",而两端共用的核心
// `boolValue()` 是 `v.is_boolean() ? v.get<bool>() : defaultValue` —— 字符串值会被
// 当成"不是布尔",于是同一个键在 mac 端读得对、在 Windows 端读出默认值(静默用错值)。
extern "C" int ccgsl_config_set_bool(const char* group, const char* key, int value)
{
    try {
        ccgsl::CCGSLConfigManager::instance().setBool(
            group != nullptr ? group : "", key != nullptr ? key : "", value != 0);
        return 1;
    } catch (...) {
        return 0;
    }
}

extern "C" int ccgsl_config_set_int(const char* group, const char* key, int value)
{
    try {
        ccgsl::CCGSLConfigManager::instance().setInt(
            group != nullptr ? group : "", key != nullptr ? key : "", value);
        return 1;
    } catch (...) {
        return 0;
    }
}

// 类型化读取 = Windows 端读到的语义(自检据此断言"跨端一致")。
extern "C" int ccgsl_config_bool_value(const char* group, const char* key, int fallback)
{
    try {
        return ccgsl::CCGSLConfigManager::instance().boolValue(
            group != nullptr ? group : "", key != nullptr ? key : "", fallback != 0) ? 1 : 0;
    } catch (...) {
        return fallback != 0 ? 1 : 0;
    }
}

extern "C" int ccgsl_config_int_value(const char* group, const char* key, int fallback)
{
    try {
        return ccgsl::CCGSLConfigManager::instance().intValue(
            group != nullptr ? group : "", key != nullptr ? key : "", fallback);
    } catch (...) {
        return fallback;
    }
}

extern "C" const char* ccgsl_config_value_type(const char* group, const char* key)
{
    static thread_local std::string type;
    try {
        type = ccgsl::CCGSLConfigManager::instance().typeOf(
            group != nullptr ? group : "", key != nullptr ? key : "");
    } catch (...) {
        type.clear();
    }
    return type.c_str();
}

// 「这个路径已经是 java 可执行文件形态」:按**路径末两段**(…/bin/java)判定,
// 不用子串搜索。子串会误判:`/x/bin/java-tools/jdk`(家目录里恰好有 "/bin/java" 字样)
// 会被当成 exe ⇒ 不再拼 "/bin/java" ⇒ 探测拿到空 ⇒ 界面报「登记失败」;
// `/x/bin/javar` 同理。Swift 侧 registerManual 一直是后缀判据,这里补齐成同一套。
static bool isJavaExePath(const std::string& p)
{
    static const std::string kLast = "java";
    static const std::string kPrev = "bin";
    const std::size_t slash = p.rfind('/');
    if (slash == std::string::npos || slash + 1 >= p.size()) {
        return false;                                   // 没有末段 / 以 '/' 结尾
    }
    if (p.compare(slash + 1, std::string::npos, kLast) != 0) {
        return false;                                   // 末段不是 "java"
    }
    if (slash == 0) {
        return false;                                   // "/java":不是 <...>/bin/java
    }
    const std::size_t prev = p.rfind('/', slash - 1);
    const std::size_t begin = prev == std::string::npos ? 0 : prev + 1;
    return p.compare(begin, slash - begin, kPrev) == 0;  // 倒数第二段必须是 "bin"
}

// 探测路径的 Java 版本:既能传 java 可执行文件,也能传 JDK 家目录。
extern "C" const char* ccgsl_java_probe(const char* path)
{
    static thread_local std::string value;
    try {
        std::string p = path != nullptr ? path : "";
        while (p.size() > 1 && p.back() == '/') {
            p.pop_back();
        }
        if (!p.empty() && !isJavaExePath(p)) {
            p += "/bin/java";
        }
        value = ccgsl::CCGSLJavaDetector::probeVersion(p);
    } catch (...) {
        value.clear();
    }
    return value.c_str();
}

extern "C" const char* ccgsl_java_register(const char* javaExePath)
{
    static thread_local std::string value;
    try {
        // 与 ccgsl_java_probe 同一条归一化:界面「探测并登记」允许传家目录或 bin/java,
        // 而**持久化契约是可执行文件全路径**(与 Windows 的 registerJava 一致)——
        // 不归一化就会出现"探测得到版本、登记却没生效"(探测按家目录试,登记按原样校验)。
        std::string p = javaExePath != nullptr ? javaExePath : "";
        while (p.size() > 1 && p.back() == '/') {
            p.pop_back();
        }
        if (!p.empty() && !isJavaExePath(p)) {
            p += "/bin/java";
        }
        value = ccgsl::CCGSLJavaDetector::probeVersion(p);
        if (!value.empty()) {
            ccgsl::CCGSLJavaDetector::registerJava(p, value);
        }
    } catch (...) {
        value.clear();
    }
    return value.c_str();
}

// 按主版本直接问系统(声明在 bridge/CCGSLCoreBridge.h):
// 实现见 platform/mac/CCGSLJavaDetector_mac.cpp(Windows 走注册表,macOS 走 /usr/libexec/java_home -v)。

extern "C" void ccfgsThrowUncaughtForTest(void)
{
    throw std::runtime_error("ccfgs 探针测试:未捕获异常");
}

// 独立进程弹窗(崩溃探针用):用 posix_spawn 起 osascript,进程退出后按钮仍可用。
// 之所以放到桥里:Swift 侧 fork() 不可用,而信号处理函数里又只能调异步信号安全的
// 函数 —— posix_spawn 是 POSIX 明确列为异步信号安全的。
extern "C" void ccfgsSpawnDialog(const char* title, const char* message, const char* url)
{
    std::string script = "display dialog \"";
    script += message != nullptr ? message : "";
    script += "\" with title \"";
    script += title != nullptr ? title : "CCGSL";
    script += "\" buttons {\"打开反馈页面\", \"知道了\"} default button 1 with icon caution\n";
    script += "if button returned of result is \"打开反馈页面\" then open location \"";
    script += url != nullptr ? url : "";
    script += "\"";

    const char* argv[] = { "/usr/bin/osascript", "-e", script.c_str(), nullptr };
    pid_t pid = 0;
    posix_spawn_file_actions_t actions;
    posix_spawn_file_actions_init(&actions);
    posix_spawn_file_actions_addopen(&actions, STDOUT_FILENO, "/dev/null", O_WRONLY, 0);
    posix_spawn_file_actions_addopen(&actions, STDERR_FILENO, "/dev/null", O_WRONLY, 0);
    posix_spawn(&pid, "/usr/bin/osascript", &actions, nullptr,
                const_cast<char* const*>(argv), nullptr);
    posix_spawn_file_actions_destroy(&actions);
}

static void (*g_terminateHook)(const char*) = nullptr;

extern "C" void ccfgsInstallTerminateHook(void (*hook)(const char*))
{
    g_terminateHook = hook;
    std::set_terminate([] {
        std::string detail = "std::terminate";
        try {
            if (auto eptr = std::current_exception()) {
                std::rethrow_exception(eptr);
            }
        } catch (const std::exception& e) {
            detail += std::string(": ") + e.what();
        } catch (...) {
            detail += ": 未知异常";
        }
        if (g_terminateHook != nullptr) {
            g_terminateHook(detail.c_str());
        }
        std::abort();
    });
}

extern "C" int ccgsl_java_min_major(const char* mcVersion)
{
    try {
        return ccgsl::CCGSLJavaDetector::minJavaMajorForMcVersion(
            mcVersion != nullptr ? mcVersion : "");
    } catch (...) {
        return 0;
    }
}

extern "C" int ccgsl_java_min_major_for_core(const char* mcVersion, const char* corePath)
{
    try {
        return ccgsl::CCGSLJavaDetector::minJavaMajorForCoreJar(
            mcVersion != nullptr ? mcVersion : "", corePath != nullptr ? corePath : "");
    } catch (...) {
        return ccgsl_java_min_major(mcVersion);
    }
}

extern "C" const char* ccgsl_java_detect_json(void)
{
    try {
        g_serversJson = ccgsl::CCGSLJavaDetector::detect().dump();
        return g_serversJson.c_str();
    } catch (...) {
        return "[]";
    }
}

extern "C" const char* ccgsl_last_error(void)
{
    return g_lastError.c_str();
}

extern "C" const char* ccgsl_core_status(void)
{
    return g_status.c_str();
}


namespace {

// core 在它自己的轮询线程回调(每 50ms 一次),这里只做"宽字符 → UTF-8"搬运,
// 不做任何界面操作 —— 跨线程碰 UI 是这类程序最容易炸的地方。
void installOutputListenerOnce()
{
    if (g_listenerInstalled) {
        return;
    }
    g_listenerInstalled = true;
    ccgsl::CCGSLServerProcess::instance().addOutputListener(
        [](const std::string& name, const std::wstring& text) {
            std::string utf8;
            utf8.reserve(text.size());
            for (const wchar_t ch : text) {
                const uint32_t cp = static_cast<uint32_t>(ch);
                if (cp < 0x80) {
                    utf8.push_back(static_cast<char>(cp));
                } else if (cp < 0x800) {
                    utf8.push_back(static_cast<char>(0xC0 | (cp >> 6)));
                    utf8.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
                } else if (cp < 0x10000) {
                    utf8.push_back(static_cast<char>(0xE0 | (cp >> 12)));
                    utf8.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
                    utf8.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
                } else {
                    utf8.push_back(static_cast<char>(0xF0 | (cp >> 18)));
                    utf8.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
                    utf8.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
                    utf8.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
                }
            }
            std::lock_guard<std::mutex> lock(g_outputMutex);
            std::string& bucket = g_outputBuffers[name];
            bucket += utf8;
            // 每台服务器输出缓冲上限 512KB:长时间运行输出会无限增长,不设上限就是内存泄漏。
            if (bucket.size() > 512 * 1024) {
                bucket.erase(0, bucket.size() - 512 * 1024);
            }
        });
}

void installStatsListenerOnce()
{
    if (g_statsListenerInstalled) {
        return;
    }
    g_statsListenerInstalled = true;
    ccgsl::CCGSLResourceMonitor::instance().setStatsCallback(
        [](const std::string& name, const ccgsl::ResourceStats& s) {
            std::lock_guard<std::mutex> lock(g_statsMutex);
            LiveStats& ls = g_liveStats[name];
            ls.cpu = s.cpuPercent;
            ls.memMb = s.memMb;
            ls.memPercent = s.memPercent;
            ls.totalMb = s.memTotalMb;
            ls.netDown = s.netDownBps;
            ls.netUp = s.netUpBps;
            ls.valid = true;
            ls.at = std::chrono::steady_clock::now();
        });
}

std::string takeOutput(const std::string& server)
{
    std::lock_guard<std::mutex> lock(g_outputMutex);
    std::string out;
    const auto it = g_outputBuffers.find(server);
    if (it != g_outputBuffers.end()) {
        out.swap(it->second);
    }
    return out;
}

}  // namespace

extern "C" const char* ccgsl_cloud_recipe_validate(const char* bytes, unsigned long length)
{
    static thread_local std::string message;
    message.clear();
    try {
        ccgsl::cloud::CloudInitPlan plan;
        if (!bytes || length > ccgsl::cloud::kCloudInitMaxBytes) {
            message = "初始化清单为空或过大";
        } else {
            ccgsl::cloud::parseCloudInitJson(std::string(bytes, length), plan, message);
        }
    } catch (...) {
        message = "初始化清单读取失败";
    }
    return message.c_str();
}

extern "C" const char* ccgsl_cloud_recipe_capture(const char* configJSON, const char* entriesJSON,
                                                 const char* mode, const char* coreSha256,
                                                 const char* coreMD5, long long coreBytes,
                                                 const char* javaVersion)
{
    static thread_local std::string value;
    value.clear();
    try {
        using namespace ccgsl::cloud;
        const auto config = nlohmann::json::parse(configJSON);
        const auto records = nlohmann::json::parse(entriesJSON);
        const auto record = cloudInitDownloadRecordForDigest(records, coreMD5);
        auto plan = deriveCloudInitPlan(config, record, mode);
        plan.javaMajor = cloudInitJavaMajorOfVersion(javaVersion);
        if (plan.javaMajor > 0) plan.javaVersion = javaVersion;
        plan.coreSha256 = coreSha256;
        plan.coreBytes = coreBytes;
        if (plan.serverType == "minecraft" || plan.serverType == "mojang") plan.serverType = "vanilla";
        const std::set<std::string> standalone{
            "vanilla", "paper", "purpur", "spigot", "pufferfish", "leaves", "leaf",
            "folia", "canvas", "mohist", "arclight", "aspaper"
        };
        // Mac can capture portable standalone jars even where its native restore
        // provider is narrower. Bind non-Vanilla artifacts to their exact build.
        const bool exactBuild = plan.serverType == "vanilla" || !plan.coreBuild.empty()
            || !plan.coreVersion.empty();
        const bool portable = standalone.count(plan.serverType) != 0 && exactBuild
            && !plan.minecraftVersion.empty() && plan.coreArtifactKind == "runtime-jar"
            && plan.coreBytes > 0 && plan.coreSha256.size() == 64 && !plan.coreFileName.empty()
            && plan.javaMajor >= std::max(8, cloudInitJavaMajorForMinecraft(plan.minecraftVersion))
            && plan.javaMajor <= 30 && plan.launch.kind == "jar";
        plan.captureComplete = plan.captureComplete && portable;
        value = buildCloudInitJson(plan);
    } catch (...) {}
    return value.c_str();
}
