#include "pch.h"
#include "CCGSLMcpServer.h"

#include <winsock2.h>
#include <ws2tcpip.h>
#pragma comment(lib, "ws2_32.lib")

#include "CCGSLCommon.h"
#include "CCGSLConfigManager.h"
#include "CCGSLDownloadEntries.h"
#include "CCGSLFileUtils.h"
#include "CCGSLForgeInstaller.h"
#include "CCGSLHttpDownload.h"
#include "CCGSLJavaDetector.h"
#include "CCGSLJsonSafe.h"
#include "CCGSLLocalAgent.h"
#include "CCGSLLogger.h"
#include "CCGSLMcpTools.h"
#include "CCGSLServerErrorHandler.h"
#include "CCGSLServerManager.h"
#include "CCGSLServerProcess.h"
#include "CCGSLScheduler.h"
#include "CCGSLSteamService.h"
#include "CCGSLZipUtils.h"
#include "CCGSLBedrock.h"
#include "CCGSLUpdateService.h"
#include "CCGSLMcSearch.h"
#include "CCGSLSkills.h"

#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Web.Http.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <io.h>
#include <mutex>
#include <regex>
#include <set>
#include <sstream>
#include <thread>

namespace ccgsl {

namespace {

constexpr auto kCoreyunBase = L"https://www.coremirrors.com/api/v1";
constexpr auto kModrinthApi = L"https://api.modrinth.com/v2";

// 工具策略常数(命名集中管理,调整策略只改这里):
constexpr int kPlayerCountForChunky = 30;      // 玩家数达到此值时建议预生成
constexpr size_t kMaxVersionsListed = 12;      // 每项目最多列出的版本数
constexpr int kJdkMajorMin = 8;                // 支持安装的 JDK 大版本下限
constexpr int kJdkMajorMax = 30;               // 支持安装的 JDK 大版本上限
constexpr int kMaxAddonDependencyDepth = 3;    // 附加包递归依赖最大深度
constexpr size_t kMcLogTailChars = 4000;       // MC 日志尾部截断(字符)
constexpr size_t kSteamLogReadBytes = 512 * 1024;   // Steam 日志读取上限(字节)
constexpr size_t kLogReadBytes = 256 * 1024;   // 常规日志读取上限(字节)
constexpr size_t kLogTailCharsLong = 6000;     // 报错摘要日志尾部(字符)
constexpr size_t kCrashLogTailChars = 3000;    // 崩溃日志尾部(字符)

// 递归清洗 JSON 字符串里的非法 UTF-8 字节(个别上游页面混有 GBK 字节,
// nlohmann dump 会抛 type_error.316 导致整个工具响应失败)。
// 清洗实现统一走 ccgsl::sanitizeUtf8(CCGSLCommon,与 Agent 边界共用)。
json sanitizeJsonUtf8(const json& in)
{
    if (in.is_string()) {
        return json(sanitizeUtf8(in.get<std::string>()));
    }
    if (in.is_array()) {
        json out = json::array();
        for (const auto& v : in) {
            out.push_back(sanitizeJsonUtf8(v));
        }
        return out;
    }
    if (in.is_object()) {
        json out = json::object();
        for (auto it = in.begin(); it != in.end(); ++it) {
            out[it.key()] = sanitizeJsonUtf8(it.value());
        }
        return out;
    }
    return in;
}

// 同步 HTTP GET(JSON 响应)。MCP 服务线程调用。
json syncGetJson(const std::wstring& url, int timeoutSec = 30)
{
    try {
        winrt::Windows::Web::Http::HttpClient client;
        client.DefaultRequestHeaders().UserAgent().TryParseAdd(L"Mozilla/5.0 CCGSL-MCP/1.0");
        auto async = client.GetAsync(winrt::Windows::Foundation::Uri(url));
        if (async.wait_for(std::chrono::seconds(timeoutSec))
            != winrt::Windows::Foundation::AsyncStatus::Completed) {
            async.Cancel();
            return json{{"__error", "请求超时"}};
        }
        const auto resp = async.GetResults();
        if (!resp.IsSuccessStatusCode()) {
            return json{{"__error",
                         "HTTP " + std::to_string(static_cast<int>(resp.StatusCode()))}};
        }
        const auto body = resp.Content().ReadAsStringAsync().get();
        try {
            return json::parse(winrt::to_string(body));
        } catch (...) {
            return json{{"__error", "响应解析失败"}};
        }
    } catch (const std::exception& e) {
        return json{{"__error", e.what()}};
    }
}

json coreyunTypes()
{
    return syncGetJson(std::wstring(kCoreyunBase) + L"/types");
}

// 同步 POST JSON(WinRT HttpClient)。MCP 服务线程调用。
json syncPostJson(const std::wstring& url, const json& body, int timeoutSec = 30)
{
    try {
        winrt::Windows::Web::Http::HttpClient client;
        client.DefaultRequestHeaders().UserAgent().TryParseAdd(L"Mozilla/5.0 CCGSL-MCP/1.0");
        winrt::Windows::Web::Http::HttpStringContent content(
            winrt::hstring(utf8ToWide(body.dump())),
            winrt::Windows::Storage::Streams::UnicodeEncoding::Utf8,
            L"application/json");
        auto async = client.PostAsync(winrt::Windows::Foundation::Uri(url), content);
        if (async.wait_for(std::chrono::seconds(timeoutSec))
            != winrt::Windows::Foundation::AsyncStatus::Completed) {
            async.Cancel();
            return json{{"__error", "请求超时"}};
        }
        const auto resp = async.GetResults();
        if (!resp.IsSuccessStatusCode()) {
            return json{{"__error",
                         "HTTP " + std::to_string(static_cast<int>(resp.StatusCode()))}};
        }
        const auto respBody = resp.Content().ReadAsStringAsync().get();
        try {
            return json::parse(winrt::to_string(respBody));
        } catch (...) {
            return json{{"__error", "响应不是 JSON"}};
        }
    } catch (const std::exception& e) {
        return json{{"__error", e.what()}};
    } catch (...) {
        return json{{"__error", "请求失败"}};
    }
}

// 芯创云 OpenList JDK 解析(与软件内 Java 页同一数据源):
// /JAVA-JDK → 大版本目录 → windows 平台目录(优先 x64)→ zip → fs/get 签名直链。
// 任一步失败返回空字符串(调用方回退 Adoptium 官方源)。
std::string coreyunJdkZipUrl(int major)
{
    constexpr auto kFsList = L"https://openlist.coreyun.net/api/fs/list";
    constexpr auto kFsGet = L"https://openlist.coreyun.net/api/fs/get";
    const auto listArgs = [](const std::string& path) {
        return json{{"path", path}, {"page", 1}, {"per_page", 200}, {"refresh", false}};
    };
    auto contentOf = [](const json& v) {
        return v.is_object() && !v.contains("__error")
                   ? v.value("data", json::object()).value("content", json::array())
                   : json::array();
    };
    std::string verDir;
    for (const auto& e : contentOf(syncPostJson(kFsList, listArgs("/JAVA-JDK")))) {
        if (!e.is_object() || !e.value("is_dir", false)) {
            continue;
        }
        const std::string name = jsonString(e, "name");
        if (toLower(name).rfind("jdk", 0) != 0) {
            continue;
        }
        const size_t dash = name.find('-');
        const std::string tail = dash == std::string::npos ? name : name.substr(dash + 1);
        std::string num;
        for (const char ch : tail) {
            if (ch >= '0' && ch <= '9') {
                num += ch;
            } else if (!num.empty()) {
                break;
            }
        }
        int ver = 0;
        try {
            ver = std::stoi(num);
        } catch (...) {
        }
        if (ver == major) {
            verDir = "/JAVA-JDK/" + name;
            break;
        }
    }
    if (verDir.empty()) {
        return std::string();
    }
    std::string platDir;
    std::string platFallback;
    for (const auto& e : contentOf(syncPostJson(kFsList, listArgs(verDir)))) {
        if (!e.is_object() || !e.value("is_dir", false)) {
            continue;
        }
        const std::string low = toLower(jsonString(e, "name"));
        if (low.find("windows") == std::string::npos) {
            continue;
        }
        if (low.find("x64") != std::string::npos || low.find("amd64") != std::string::npos
            || low.find("x86_64") != std::string::npos) {
            platDir = jsonString(e, "name");
        } else if ((low.find("64") != std::string::npos || low.find("x86") != std::string::npos)
                   && platFallback.empty()) {
            platFallback = jsonString(e, "name");
        }
    }
    if (platDir.empty()) {
        platDir = platFallback;
    }
    if (platDir.empty()) {
        return std::string();
    }
    std::string pick;
    std::string pickFallback;
    for (const auto& e : contentOf(syncPostJson(kFsList, listArgs(verDir + "/" + platDir)))) {
        if (!e.is_object() || e.value("is_dir", false)) {
            continue;
        }
        const std::string name = jsonString(e, "name");
        if (name.empty()) {
            continue;
        }
        if (endsWith(toLower(name), ".zip")) {
            pick = name;
            break;
        }
        if (pickFallback.empty()) {
            pickFallback = name;
        }
    }
    if (pick.empty()) {
        pick = pickFallback;
    }
    if (pick.empty()) {
        return std::string();
    }
    const json g = syncPostJson(kFsGet,
                                json{{"path", verDir + "/" + platDir + "/" + pick},
                                     {"password", ""}});
    if (g.is_object() && !g.contains("__error")) {
        const std::string raw = jsonString(g.value("data", json::object()), "raw_url");
        if (!raw.empty()) {
            return raw;
        }
    }
    return std::string();
}

json coreyunVersions(const std::string& type)
{
    return syncGetJson(std::wstring(kCoreyunBase) + L"/types/" + utf8ToWide(type) + L"/versions");
}

json coreyunBuilds(const std::string& type, const std::string& mcVersion)
{
    // 分页拉全量:count 为构建总数,单页 25,按 offset 逐页合并
    // (各页顺序即新→旧);首请求失败原样返回错误,后续页失败用已拉到的部分。
    json out = json::object();
    json all = json::array();
    size_t offset = 0;
    size_t total = 0;
    for (;;) {
        json page = syncGetJson(std::wstring(kCoreyunBase) + L"/types/" + utf8ToWide(type)
                                + L"/versions/" + utf8ToWide(mcVersion)
                                + L"?offset=" + std::to_wstring(offset) + L"&limit=25");
        if (!page.is_object()) {
            if (offset == 0) {
                return page;
            }
            break;
        }
        if (total == 0 && page.contains("count") && page["count"].is_number_integer()) {
            total = static_cast<size_t>(page["count"].get<long long>());
        }
        const json builds = page.value("builds", json::array());
        const size_t n = builds.is_array() ? builds.size() : 0;
        if (builds.is_array()) {
            for (const auto& b : builds) {
                all.push_back(b);
            }
        }
        offset += n;
        if (n == 0 || (total > 0 && offset >= total)) {
            break;
        }
    }
    out["builds"] = all;
    return out;
}

// CoreYun 构建列表 → 归一化 [{build, file, size, url}]。
json normalizeBuilds(const json& raw)
{
    json out = json::array();
    if (!raw.is_object() || !raw.contains("builds") || !raw["builds"].is_array()) {
        return out;
    }
    for (const auto& b : raw["builds"]) {
        if (!b.is_object()) {
            continue;
        }
        const json files = b.value("files", json::array());
        if (!files.is_array() || files.empty() || !files[0].is_object()) {
            continue;
        }
        out.push_back(json{
            {"build", jsonString(b, "build").empty() ? jsonString(b, "folder")
                                                     : jsonString(b, "build")},
            {"file", jsonString(files[0], "file")},
            {"size", jget(files[0], "size", static_cast<long long>(0))},
            {"url", jsonString(files[0], "url")},
        });
    }
    return out;
}

// 文本里第一个 X.Y(.Z) 版本号。
std::string firstVersionIn(const std::string& text)
{
    static const std::regex re(R"(\d{1,2}\.\d{1,2}(?:\.\d{1,2})?)");
    std::smatch m;
    return std::regex_search(text, m, re) ? m[0].str() : std::string();
}

// 核心类型 → CoreYun 类型键(缓存的 types 列表内大小写不敏感匹配)。
// 缓存经 std::once_flag 初始化:跨 MCP 分发线程(stdin 与 HTTP 客户端
// 线程)首次并发调用时只拉取一次,无数据竞争。
std::string coreyunTypeKey(const std::string& loader)
{
    static std::once_flag typesOnce;
    static json typesCache = json();
    std::call_once(typesOnce, []() {
        typesCache = coreyunTypes();
    });
    const std::string want = toLower(loader);
    if (typesCache.is_object() && typesCache.contains("types")
        && typesCache["types"].is_array()) {
        for (const auto& t : typesCache["types"]) {
            if (!t.is_object()) {
                continue;
            }
            const std::string name = toLower(jsonString(t, "name"));
            const std::string key = jsonString(t, "type");
            if (name == want || toLower(key) == want
                || (want == "purpur" && name.find("purpur") != std::string::npos)) {
                return key;
            }
        }
    }
    // 常见映射兜底。
    static const std::map<std::string, std::string> kFallback = {
        {"paper", "PAPER"}, {"purpur", "PURPUR"}, {"spigot", "SPIGOT"},
        {"folia", "FOLIA"}, {"forge", "FORGE"}, {"neoforge", "NEOFORGE"},
        {"fabric", "FABRIC"}, {"quilt", "QUILT"}, {"velocity", "VELOCITY"},
        {"waterfall", "WATERFALL"}, {"bungeecord", "BUNGEECORD"},
    };
    const auto it = kFallback.find(want);
    return it == kFallback.end() ? std::string() : it->second;
}

// 推荐加载器:按需求文本 / 显式指定推导。
std::string inferLoader(const std::string& requirements, const std::string& explicitLoader)
{
    if (!explicitLoader.empty()) {
        const std::string canonical = ccgsl::canonicalCoreType(explicitLoader);
        return canonical.empty() ? toLower(trim(explicitLoader)) : canonical;
    }
    const std::string t = toLower(requirements);
    if (t.find("neoforge") != std::string::npos || t.find("neo forge") != std::string::npos) return "neoforge";
    if (t.find("fabric") != std::string::npos) return "fabric";
    if (t.find("forge") != std::string::npos) return "forge";
    if (t.find("folia") != std::string::npos) return "folia";
    if (t.find("purpur") != std::string::npos) return "purpur";
    if (t.find("mod") != std::string::npos || t.find("模组") != std::string::npos
        || t.find("整合包") != std::string::npos) {
        return "forge"; // 提到模组但未指定加载器时默认 Forge(生态最全)
    }
    return "paper"; // 默认插件服
}

// 插件/模组推荐知识库(按核心类型)。
json recommendAddons(const std::string& coreType)
{
    const std::string t = toLower(coreType);
    json list = json::array();
    const auto add = [&list](const std::string& name, const std::string& purpose,
                             const std::string& category, const std::string& source) {
        list.push_back(json{{"name", name}, {"purpose", purpose},
                            {"category", category}, {"source", source}});
    };
    if (t == "folia") {
        add("Chunky", "世界预生成,减轻玩家跑图卡顿(Folia 专用版)", "plugin", "modrinth");
        add("LuckPerms", "权限管理", "plugin", "modrinth");
        add("MiniPlaceholders", "占位符扩展", "plugin", "modrinth");
    } else if (t == "paper" || t == "purpur" || t == "pufferfish" || t == "leaves"
               || t == "spigot") {
        add("EssentialsX", "基础指令/经济/传送等必备插件", "plugin", "modrinth");
        add("LuckPerms", "权限组管理", "plugin", "modrinth");
        add("Vault", "经济 API(多数插件依赖)", "plugin", "modrinth");
        add("CoreProtect", "方块/容器操作记录与回滚", "plugin", "modrinth");
        add("ViaVersion", "允许新版本客户端进入", "plugin", "modrinth");
        add("Chunky", "世界预生成,减轻玩家跑图卡顿", "plugin", "modrinth");
    } else if (t == "forge" || t == "neoforge") {
        add("JEI / EMI", "物品配方查询", "mod", "curseforge");
        add("JourneyMap / Xaero's Map", "小地图与大地图", "mod", "curseforge");
        add("FTB Chunks", "领地与区块认领", "mod", "curseforge");
        add("Chunky", "世界预生成", "mod", "modrinth");
        add("Spark", "性能剖析", "mod", "modrinth");
    } else if (t == "fabric" || t == "quilt") {
        add("Fabric API", "Fabric 模组基础依赖", "mod", "modrinth");
        add("Lithium", "服务端性能优化", "mod", "modrinth");
        add("FerriteCore", "内存占用优化", "mod", "modrinth");
        add("Chunky", "世界预生成", "mod", "modrinth");
        add("Spark", "性能剖析", "mod", "modrinth");
    } else if (t == "velocity" || t == "waterfall" || t == "bungeecord") {
        add("ViaVersion", "跨版本转发(各后端需装)", "plugin", "modrinth");
        add("Geyser", "基岩版玩家接入 Java 版", "plugin", "modrinth");
        add("LuckPerms", "群组级权限(需后端配合)", "plugin", "modrinth");
    }
    return list;
}

// 推荐理由(与加载器/玩家数相关的中文说明)。
std::vector<std::string> recommendReasons(const std::string& loader, int playerCount)
{
    std::vector<std::string> r;
    const std::string t = toLower(loader);
    if (t == "paper" || t == "purpur" || t == "spigot" || t == "folia") {
        r.push_back("插件服生态成熟,管理功能齐全,适合大多数生存/小游戏服务器");
        if (t == "purpur") {
            r.push_back("Purpur 在 Paper 基础上提供更多可配置项与性能优化");
        }
        if (t == "folia") {
            r.push_back("Folia 多线程分区化,适合大型服务器");
        }
        if (playerCount >= kPlayerCountForChunky) {
            r.push_back("玩家较多,建议配合 Chunky 预生成世界");
        }
    } else if (t == "forge" || t == "neoforge") {
        r.push_back("Forge 模组生态最丰富,适合重度模组玩法");
    } else if (t == "fabric" || t == "quilt") {
        r.push_back("Fabric 轻量高效,模组更新快");
    }
    if (playerCount <= 0) {
        r.push_back("玩家数未指定,按 10 人以内配置内存");
    }
    return r;
}

// 下载核心构建(多个工具共用):返回 {ok, file, path, existed} 或 {ok:false, error}。
json downloadCoreImpl(const std::string& type, const std::string& mc, const std::string& build)
{
    if (type.empty() || mc.empty() || build.empty()) {
        return json{{"ok", false}, {"error", "缺少 type/mc_version/build"}};
    }
    const json builds = normalizeBuilds(coreyunBuilds(type, mc));
    std::string file;
    std::string url;
    for (const auto& b : builds) {
        if (jsonString(b, "build") == build) {
            file = jsonString(b, "file");
            url = jsonString(b, "url");
            break;
        }
    }
    if (url.empty()) {
        return json{{"ok", false}, {"error", "未找到该构建"}};
    }
    const std::string dest = dataPath("CCGSL/Downloads/" + file);
    std::error_code ec;
    // dataPath 返回值可能含非 ASCII(应用装在中文目录)→ 必须转宽 path。
    std::filesystem::create_directories(fsPath(dataPath("CCGSL/Downloads")), ec);
    if (fileExists(dest) && fileSize(dest) > 0) {
        CCGSLDownloadEntries::instance().addCoreEntry(
            file, json{{"size", fileSize(dest)},
                       {"time", std::chrono::system_clock::now().time_since_epoch().count()},
                       {"core_type", type},
                       {"mc_version", mc},
                       {"build", build}});
        return json{{"ok", true}, {"file", file}, {"path", dest}, {"existed", true}};
    }
    HttpFileSpec spec;
    spec.url = url;
    spec.target = dest;
    spec.displayName = file;
    std::string err;
    if (!httpDownloadFile(spec, &err)) {
        return json{{"ok", false}, {"error", err}};
    }
    CCGSLDownloadEntries::instance().addCoreEntry(
        file, json{{"size", fileSize(dest)},
                   {"time", std::chrono::system_clock::now().time_since_epoch().count()},
                   {"core_type", type},
                   {"mc_version", mc},
                   {"build", build}});
    return json{{"ok", true}, {"file", file}, {"path", dest}};
}

// Modrinth slug → 可下载文件(url/file_name),按 MC 版本与加载器严格筛选:
// ① 版本含目标 MC 版本 + 加载器匹配 + release 优先;
// ② 其次版本含目标 MC 版本 + 加载器匹配(任意 version_type);
// ③ 匹配不到时**报错并附可用版本信息**,绝不回退到不兼容的最新版本
// loader 为空/插件类时按插件加载器集合宽松匹配;mod 类必须精确匹配加载器。
// Modrinth 解析结果(resolveModrinthFile 输出参数组封装)。
struct ResolveModrinthResult
{
    bool ok = false;
    std::string url;
    std::string file;
    std::string info;
    json deps;
    std::string error;
};


ResolveModrinthResult resolveModrinthFile(const std::string& slug, const std::string& mc,
                                         const std::string& loader, const std::string& category)
{
    ResolveModrinthResult r;
    const std::wstring url = std::wstring(kModrinthApi) + L"/project/" + utf8ToWide(urlEncode(slug))
                             + L"/version";
    const json raw = syncGetJson(url);
    if (raw.is_object() && raw.contains("__error")) {
        r.error = jsonString(raw, "__error");
        return r;
    }
    if (!raw.is_array()) {
        r.error = "Modrinth 响应格式异常";
        return r;
    }
    const bool wantMod = (category == "mods");
    // 数组元素取值:jsonString 只支持 {对象,key},标量数组元素必须直接取,
    // 否则永远返回空(旧实现因此从未真正匹配过 MC 版本/加载器,导致乱装版本)。
    const auto strElm = [](const json& v) -> std::string {
        return v.is_string() ? v.get<std::string>() : std::string();
    };
    // 目标加载器集合:mod 精确;插件按纸面家族宽松(paper/spigot/bukkit/purpur 互相兼容)。
    const auto loaderMatches = [wantMod, &loader, &strElm](const json& loaders) {
        if (!loaders.is_array()) {
            return false;
        }
        for (const auto& l : loaders) {
            const std::string ls = toLower(strElm(l));
            if (wantMod) {
                if (!loader.empty() && ls == loader) {
                    return true;
                }
                // 未推断出加载器时:文件只要面向任一 mod 加载器即算匹配(带 mc 兜底)。
                if (loader.empty()
                    && (ls == "forge" || ls == "neoforge" || ls == "fabric" || ls == "quilt")) {
                    return true;
                }
            } else {
                if (ls == "paper" || ls == "spigot" || ls == "bukkit" || ls == "purpur"
                    || ls == "folia" || ls == "velocity" || ls == "waterfall"
                    || ls == "bungeecord") {
                    return true;
                }
            }
        }
        return false;
    };
    const auto pickFile = [](const json& files) -> const json* {
        const json* chosen = nullptr;
        for (const auto& f : files) {
            if (!f.is_object() || jsonString(f, "url").empty()) {
                continue;
            }
            if (!chosen || f.value("primary", false)) {
                chosen = &f;
            }
        }
        return chosen;
    };
    const auto summary = [&strElm](const json& v) {
        std::string s = "v" + jsonString(v, "version_number") + "("
                        + jsonString(v, "version_type") + ",适配MC ";
        const json g = v.value("game_versions", json::array());
        if (g.is_array() && !g.empty()) {
            for (size_t i = 0; i < g.size() && i < 4; ++i) {
                if (i) {
                    s += "/";
                }
                s += strElm(g[i]);
            }
            if (g.size() > 4) {
                s += "…共" + std::to_string(g.size()) + "个";
            }
        } else {
            s += "未知";
        }
        return s + ")";
    };
    // 遍历版本(Modrinth 按发布时间倒序):收集 精确/次选 与 可用版本摘要。
    const json* firstGameFile = nullptr;      // mc+loader 任意 version_type 的首个文件对象
    const json* fallbackVersion = nullptr;   // 对应版本对象(提取依赖用)
    std::string avail;                        // 可用版本摘要(报错时附上,供 AI 决策)
    size_t availCount = 0;
    r.deps = json::array();
    for (const auto& v : raw) {
        if (!v.is_object() || !v.contains("files") || !v["files"].is_array()) {
            continue;
        }
        const json* file = pickFile(v["files"]);
        if (!file) {
            continue;
        }
        if (availCount < 6) {
            if (!avail.empty()) {
                avail += ", ";
            }
            avail += summary(v);
            ++availCount;
        }
        bool gameOk = mc.empty();
        if (!mc.empty()) {
            const json games = v.value("game_versions", json::array());
            if (games.is_array()) {
                for (const auto& g : games) {
                    if (strElm(g) == mc) {
                        gameOk = true;
                        break;
                    }
                }
            }
        }
        if (!gameOk || !loaderMatches(v.value("loaders", json::array()))) {
            continue;
        }
        if (toLower(jsonString(v, "version_type")) == "release") {
            r.url = jsonString(*file, "url");
            r.file = jsonString(*file, "filename");
            r.info = summary(v) + " games=" + v.value("game_versions", json::array()).dump()
                      + " loaders=" + v.value("loaders", json::array()).dump();
            // 收集 required 依赖(如 AE2→guideme):按上游锁定的 version_id 递归安装。
            const json deps = v.value("dependencies", json::array());
            if (deps.is_array()) {
                for (const auto& d : deps) {
                    if (d.is_object()
                        && toLower(jsonString(d, "dependency_type")) == "required") {
                        r.deps.push_back(json{
                            {"version_id", jsonString(d, "version_id")},
                            {"project_id", jsonString(d, "project_id")},
                            {"file_name", jsonString(d, "file_name")}});
                    }
                }
            }
            r.ok = true; return r;
        }
        if (!firstGameFile) {
            firstGameFile = file;
            fallbackVersion = &v;
            r.info = summary(v);
        }
    }
    if (firstGameFile) {
        r.url = jsonString(*firstGameFile, "url");
        r.file = jsonString(*firstGameFile, "filename");
        if (fallbackVersion && fallbackVersion->is_object()) {
            const json deps = fallbackVersion->value("dependencies", json::array());
            if (deps.is_array()) {
                for (const auto& d : deps) {
                    if (d.is_object()
                        && toLower(jsonString(d, "dependency_type")) == "required") {
                        r.deps.push_back(json{
                            {"version_id", jsonString(d, "version_id")},
                            {"project_id", jsonString(d, "project_id")},
                            {"file_name", jsonString(d, "file_name")}});
                    }
                }
            }
        }
        r.ok = (!r.url.empty() && !r.file.empty());
        return r;
    }
    // 严格失败:不装不兼容版本,附可用版本供 AI 换版本/换项目。
    r.error = "Modrinth 上没有同时适配 MC " + (mc.empty() ? std::string("(未指定)") : mc)
          + " 与加载器 " + (loader.empty() ? std::string("(未指定)") : loader)
          + " 的 " + (wantMod ? "模组" : "插件") + " 版本(slug=" + slug + ");"
          + (avail.empty() ? std::string() : "该项目可用版本: " + avail)
          + ";请更换项目、MC 版本或改用 url 直下。";
    return r;
}

// 按 version_id 解析依赖文件(上游锁定版本):GET /version/{id} → 主文件。
bool resolveModrinthVersionFile(const std::string& versionId, std::string& outUrl,
                                std::string& outFile, std::string& err)
{
    const std::wstring url = std::wstring(kModrinthApi) + L"/version/" + utf8ToWide(urlEncode(versionId));
    const json v = syncGetJson(url);
    if (!v.is_object() || v.contains("__error")) {
        err = "依赖版本解析失败: " + versionId;
        return false;
    }
    const json files = v.value("files", json::array());
    for (const auto& f : files) {
        if (f.is_object() && f.value("primary", false) && !jsonString(f, "url").empty()) {
            outUrl = jsonString(f, "url");
            outFile = jsonString(f, "filename");
            return true;
        }
    }
    for (const auto& f : files) {
        if (f.is_object() && !jsonString(f, "url").empty()) {
            outUrl = jsonString(f, "url");
            outFile = jsonString(f, "filename");
            return true;
        }
    }
    err = "依赖版本无文件: " + versionId;
    return false;
}

// project_id → slug(依赖回退匹配用)。
std::string projectSlugById(const std::string& id)
{
    const std::wstring url = std::wstring(kModrinthApi) + L"/project/" + utf8ToWide(urlEncode(id));
    const json raw = syncGetJson(url);
    return raw.is_object() ? jsonString(raw, "slug") : std::string();
}

// CurseForge 项目查询(经 cfwidget 无 key 代理;官网 API 有 Cloudflare 防护不可直连)。
// slug 或 projectId 二选一(slug 索引不全时可用数字项目 id)。
// 返回适配 mc/loader 的版本列表(含 mediafilez 直链),release 优先。
json curseforgeLookup(const std::string& slug, const std::string& projectId,
                      const std::string& mc, const std::string& loader)
{
    std::wstring url;
    if (!slug.empty()) {
        url = L"https://api.cfwidget.com/minecraft/mc-mods/" + utf8ToWide(urlEncode(slug));
    } else {
        url = L"https://api.cfwidget.com/" + utf8ToWide(projectId);
    }
    const json raw = syncGetJson(url, 30);
    if (raw.is_object() && raw.contains("__error")) {
        // 数据源 404(如 slug 在该源不存在)给可操作提示。
        const std::string inner = jsonString(raw, "__error");
        std::string hint;
        if (inner.find("404") != std::string::npos && !slug.empty()) {
            hint = "该 slug 在当前数据源不存在,可改用 cf_project_id 查询"
                   "(项目页 URL 里 /mc-mods/ 后的数字)";
        }
        return json{{"ok", false},
                    {"error", "CurseForge 查询失败: " + inner
                                   + (hint.empty() ? "" : "。" + hint)}};
    }
    if (!raw.is_object() || !raw.contains("files")) {
        return json{{"ok", false}, {"error", "未找到 CurseForge 项目: " + slug}};
    }
    const auto isLoaderWord = [](const std::string& s) {
        const std::string l = toLower(s);
        return l == "forge" || l == "neoforge" || l == "fabric" || l == "quilt";
    };
    const std::string wantLoader = toLower(loader);
    json vers = json::array();
    const json files = raw.value("files", json::array());
    for (const auto& f : files) {
        if (!f.is_object()) {
            continue;
        }
        const json fv = f.value("versions", json::array());
        std::vector<std::string> vs;
        if (fv.is_array()) {
            for (const auto& v : fv) {
                const std::string s = v.is_string() ? v.get<std::string>() : std::string();
                if (!s.empty() && s != "Client" && s != "Server") {
                    vs.push_back(s);
                }
            }
        }
        bool gameOk = mc.empty();
        for (const auto& s : vs) {
            if (s == mc) {
                gameOk = true;
            }
        }
        if (!gameOk) {
            continue;
        }
        bool loaderOk = wantLoader.empty();
        for (const auto& s : vs) {
            if (isLoaderWord(s)) {
                if (wantLoader.empty() || toLower(s) == wantLoader) {
                    loaderOk = true;
                }
            }
        }
        if (!loaderOk) {
            continue;
        }
        const int64_t fid = f.value("id", static_cast<int64_t>(0));
        vers.push_back(json{
            {"file_id", fid},
            {"name", jsonString(f, "name")},
            {"version", jsonString(f, "version")},
            {"type", jsonString(f, "type")},
            {"versions", fv},
            {"size", f.value("filesize", static_cast<int64_t>(0))},
            {"url", "https://mediafilez.forgecdn.net/files/" + std::to_string(fid / 1000)
                        + "/" + std::to_string(fid % 1000) + "/" + jsonString(f, "name")}});
        if (vers.size() >= kMaxVersionsListed) {
            break;
        }
    }
    if (vers.empty()) {
        return json{{"ok", false},
                    {"error", "CurseForge 项目 " + slug + " 没有适配 MC "
                                  + (mc.empty() ? std::string("(未指定)") : mc)
                                  + (loader.empty() ? std::string() : " + " + loader)
                                  + " 的版本;请用 web_search 确认正确的项目 slug"}};
    }
    // release 优先排序。
    std::stable_sort(vers.begin(), vers.end(), [](const json& a, const json& b) {
        const bool ar = jsonString(a, "type") == "release";
        const bool br = jsonString(b, "type") == "release";
        return ar && !br;
    });
    const json dl = raw.value("downloads", json::object());
    return json{{"ok", true}, {"slug", slug}, {"title", jsonString(raw, "title")},
                {"downloads_total", dl.is_object() ? dl.value("total", 0) : 0},
                {"versions", vers}};
}

// 推断服务器的 MC 版本与加载器(安装插件/模组时自动匹配适配版本):
// 显式参数优先;否则 extra_data → version.json(id) → core_file_name 提取。
struct ServerTarget {
    std::string mc;
    std::string loader; // paper/purpur/spigot/folia/forge/neoforge/fabric/quilt/mohist/arclight/...
};

ServerTarget inferServerTarget(const std::string& serverName)
{
    ServerTarget t;
    const json cfg = CCGSLServerManager::instance().readServerConfig(serverName);
    const json extra = jsonObject(cfg, "extra_data");
    t.mc = jsonString(extra, "mc_version");
    std::string loader = jsonString(extra, "loader");
    const std::string coreFile = jsonString(cfg, "core_file_name");
    const std::string dir = CCGSLServerManager::instance().serverDir(serverName);
    static const std::regex kVer(R"((\d+\.\d+(?:\.\d+)?))");
    // version.json:{ "id": "1.21.1" / "forge-47.2.0" / "fabric-loader-0.15.11-1.21.1" }。
    if (t.mc.empty()) {
        const std::string vj = readFile(dir + "/version.json");
        if (!vj.empty()) {
            try {
                const json vdoc = json::parse(vj);
                const std::string id = jsonString(vdoc, "id");
                std::smatch m;
                if (!id.empty() && std::regex_search(id, m, kVer)) {
                    t.mc = m[1].str();
                }
                if (loader.empty()) {
                    const std::string low = toLower(id);
                    if (low.rfind("forge", 0) == 0) {
                        loader = "forge";
                    } else if (low.rfind("neoforge", 0) == 0) {
                        loader = "neoforge";
                    } else if (low.rfind("fabric", 0) == 0) {
                        loader = "fabric";
                    } else if (low.rfind("quilt", 0) == 0) {
                        loader = "quilt";
                    }
                }
            } catch (...) {
            }
        }
    }
    // core_file_name 兜底:版本号 + 核心类型。
    std::smatch m;
    if (t.mc.empty() && !coreFile.empty() && std::regex_search(coreFile, m, kVer)) {
        t.mc = m[1].str();
    }
    if (loader.empty() && !coreFile.empty()) {
        loader = detectCoreTypeByName(coreFile);
    }
    if (loader.empty()) {
        const std::string st = toLower(jsonString(cfg, "server_type"));
        if (st == "forge" || st == "neoforge" || st == "fabric" || st == "quilt") {
            loader = st;
        }
    }
    if (loader.empty()) {
        // 目录特征兜底:plugins → 插件服(paper 家族);mods → mod 服。
        if (fileExists(dir + "/plugins")) {
            loader = "spigot";
        } else if (fileExists(dir + "/mods")) {
            loader = "forge";
        }
    }
    t.loader = loader;
    return t;
}

// loader → Modrinth 搜索 facets 分类(派生自 ccgsl::modrinthLoaderFor 单一
// 实现;未识别时按纸面家族默认)。
std::string modrinthFacetCategory(const std::string& loader)
{
    const std::string c = ccgsl::modrinthLoaderFor(ccgsl::canonicalCoreType(loader));
    return c.empty() ? "paper" : c;
}

// 文本配置文件路径白名单:相对路径、无 .. 穿越、扩展名受限。
bool isSafeTextPath(const std::string& rel)
{
    const std::string low = toLower(rel);
    if (low.empty() || low[0] == '/' || low[0] == '\\') {
        return false;
    }
    if (low.find("..") != std::string::npos) {
        return false;
    }
    static const std::vector<std::string> kExts = {
        ".properties", ".yml", ".yaml", ".json", ".toml", ".txt",
        ".conf", ".cfg", ".ini", ".log", ".md", ".lang",
    };
    for (const auto& e : kExts) {
        if (endsWith(low, e)) {
            return true;
        }
    }
    return false;
}

// 服务器目录(带存在性检查)。
std::string serverDirChecked(const std::string& name, std::string* err)
{
    if (!CCGSLServerManager::instance().serverExists(name)) {
        if (err) {
            *err = "服务器不存在: " + name;
        }
        return std::string();
    }
    return CCGSLServerManager::instance().serverDir(name);
}

// 读取文件尾部(字节上限 + 行数上限)。
std::string readFileTail(const std::string& path, int maxLines, int maxBytes)
{
    std::string data = readBytesFile(path);
    if (data.empty()) {
        return std::string();
    }
    if (static_cast<int>(data.size()) > maxBytes) {
        data = data.substr(data.size() - maxBytes);
    }
    std::vector<std::string> lines;
    size_t pos = 0;
    for (;;) {
        const size_t nl = data.find('\n', pos);
        lines.push_back(data.substr(pos, nl == std::string::npos ? std::string::npos : nl - pos));
        if (nl == std::string::npos) {
            break;
        }
        pos = nl + 1;
    }
    if (lines.empty()) {
        return std::string();
    }
    const size_t start = lines.size() > static_cast<size_t>(maxLines)
                             ? lines.size() - maxLines : 0;
    std::string out;
    for (size_t i = start; i < lines.size(); ++i) {
        out += lines[i];
        if (i + 1 < lines.size()) {
            out += "\n";
        }
    }
    return out;
}

// server.properties 类 key=value 解析(# 注释忽略)。
json parseProperties(const std::string& content)
{
    json props = json::object();
    for (const auto& kv : ccgsl::parseKeyValueLines(content)) {
        props[kv.first] = kv.second;
    }
    return props;
}

// 服务器日志文件候选(按优先级)。
std::string findServerLog(const std::string& dir)
{
    static const std::vector<const char*> kCandidates = {
        "logs/latest.log", "logs/console.log", "latest.log",
        "console.log", "logs/server.log", "server.log",
    };
    for (const char* c : kCandidates) {
        const std::string p = dir + "/" + c;
        if (fileExists(p)) {
            return p;
        }
    }
    return std::string();
}

// 文本里找 1~65535 端口号。
int portFromText(const std::string& text)
{
    static const std::regex re(R"(\b([1-9]\d{2,4})\b)");
    std::smatch m;
    if (std::regex_search(text, m, re)) {
        const int p = std::atoi(m[1].str().c_str());
        if (p > 0 && p <= 65535) {
            return p;
        }
    }
    return 0;
}

// 读取服务器端口:server.properties → velocity.toml → Steam extra_data.ports。
json detectServerPort(const std::string& dir, const std::string& name)
{
    const std::string propsPath = dir + "/server.properties";
    if (fileExists(propsPath)) {
        const json props = parseProperties(readFile(propsPath));
        const std::string sp = jsonString(props, "server-port");
        if (!sp.empty()) {
            const int p = std::atoi(sp.c_str());
            if (p > 0 && p <= 65535) {
                return json{{"port", p}, {"source", "server.properties"}};
            }
        }
    }
    const std::string velPath = dir + "/velocity.toml";
    if (fileExists(velPath)) {
        const int p = portFromText(readFile(velPath));
        if (p > 0) {
            return json{{"port", p}, {"source", "velocity.toml"}};
        }
    }
    // Steam 服务端:extra_data.ports[0]。
    const json cfg = CCGSLServerManager::instance().readServerConfig(name);
    const json extra = jsonObject(cfg, "extra_data");
    const json ports = jsonArray(extra, "ports");
    if (!ports.empty()) {
        const int p = ports[0].is_number_integer() ? ports[0].get<int>() : 0;
        if (p > 0) {
            return json{{"port", p}, {"source", "steam extra_data.ports"}};
        }
    }
    return json{{"port", 0}, {"source", ""}};
}

// ccgsl.install_addon 工具实现(从注册 lambda 拆出的独立函数,便于阅读
// 与测试):基岩附加包分流 / Modrinth slug 解析+递归依赖 / CurseForge 回退。
json installAddonImpl(const json& args)
{
    const std::string name = jsonString(args, "server_name");
    if (name.empty()) {
        return json{{"ok", false}, {"error", "缺少 server_name"}};
    }
    if (!CCGSLServerManager::instance().serverExists(name)) {
        return json{{"ok", false}, {"error", "服务器不存在: " + name}};
    }
    // ---- 基岩版行为包/资源包(.mcpack/.mcaddon):下载后按 manifest 分流安装 ----
    if (toLower(jsonString(args, "category")) == "bedrock_addon") {
        std::string url = jsonString(args, "url");
        std::string fileName = jsonString(args, "file_name");
        if (url.empty() && fileName.empty()) {
            return json{{"ok", false},
                        {"error", "缺少 url 或 file_name(基岩版附加包直链)"}};
        }
        if (fileName.empty()) {
            const size_t slash = url.find_last_of('/');
            fileName = slash == std::string::npos ? "addon.mcpack" : url.substr(slash + 1);
        }
        if (!endsWith(toLower(fileName), ".mcpack")
            && !endsWith(toLower(fileName), ".mcaddon")
            && !endsWith(toLower(fileName), ".zip")) {
            return json{{"ok", false},
                        {"error", "基岩版附加包仅支持 .mcpack/.mcaddon/.zip"}};
        }
        const std::string dest = dataPath("CCGSL/Downloads/" + fileName);
        if (!fileExists(dest) || fileSize(dest) == 0) {
            HttpFileSpec spec;
            spec.url = url;
            spec.target = dest;
            spec.displayName = fileName;
            std::string dlErr;
            if (!httpDownloadFile(spec, &dlErr)) {
                return json{{"ok", false}, {"error", "附加包下载失败: " + dlErr}};
            }
        }
        bool ok = false;
        json res = ccgsl::bedrockInstallPack(name, dest, jsonString(args, "world"), ok);
        if (!ok) {
            return res;
        }
        return res;
    }
    const bool isMod = toLower(jsonString(args, "category")) == "mod";
    const std::string category = isMod ? "mods" : "plugins";
    std::string url = jsonString(args, "url");
    std::string file = jsonString(args, "file_name");
    std::string chosenInfo;
    json installed = json::array(); // 依赖自动安装记录(depth>0 或 version_id 项)
    if (url.empty() || file.empty()) {
        // 目标 MC 版本/加载器:显式参数优先,否则从服务器配置/version.json 推断,
        // 保证装到适配版本(不再回退到不兼容的最新构建)。
        std::string mc = jsonString(args, "mc_version");
        std::string loader = jsonString(args, "loader");
        if (mc.empty() || loader.empty()) {
            const ServerTarget t = inferServerTarget(name);
            if (mc.empty()) {
                mc = t.mc;
            }
            if (loader.empty()) {
                loader = t.loader;
            }
        }
        // mod 服:加载器必须是 mod 加载器;hybrid(mohist/arclight/catserver)按 forge 兼容。
        if (isMod && !loader.empty() && loader != "forge" && loader != "neoforge"
            && loader != "fabric" && loader != "quilt") {
            if (loader == "mohist" || loader == "arclight" || loader == "catserver") {
                loader = "forge";
            } else {
                loader.clear();
            }
        }
        // 未直接给下载地址:优先 slug,否则 query 搜索 Modrinth(带版本 facet)解析。
        std::string slug = jsonString(args, "slug");
        const std::string cfSlug = jsonString(args, "cf_slug");
        const std::string cfPid = jsonString(args, "cf_project_id");
        if (slug.empty() && cfSlug.empty() && cfPid.empty()) {
            const std::string query = jsonString(args, "query");
            if (query.empty()) {
                return json{{"ok", false}, {"error", "缺少 url/file_name 或 slug/query/cf_slug/cf_project_id"}};
            }
            std::wstring sUrl = std::wstring(kModrinthApi) + L"/search?query="
                                + utf8ToWide(urlEncode(query)) + L"&limit=5";
            if (!mc.empty() || !loader.empty()) {
                std::string facets = "[";
                if (!mc.empty()) {
                    facets += "[\"versions:" + mc + "\"]";
                }
                if (!loader.empty()) {
                    if (!mc.empty()) {
                        facets += ",";
                    }
                    facets += "[\"categories:" + modrinthFacetCategory(loader) + "\"]";
                }
                facets += "]";
                sUrl += L"&facets=" + utf8ToWide(urlEncode(facets));
            }
            const json raw = syncGetJson(sUrl);
            if (!raw.is_object() || raw.contains("__error") || !raw.contains("hits")
                || !raw["hits"].is_array()) {
                return json{{"ok", false}, {"error", "搜索失败: " + query}};
            }
            for (const auto& h : raw["hits"]) {
                if (!h.is_object()) {
                    continue;
                }
                const std::string pt = toLower(jsonString(h, "project_type"));
                if ((isMod && pt == "mod") || (!isMod && pt == "plugin")) {
                    slug = jsonString(h, "slug");
                    break;
                }
            }
            if (slug.empty() && !raw["hits"].empty()) {
                slug = jsonString(raw["hits"][0], "slug");
            }
        }
        if (slug.empty() && cfSlug.empty() && cfPid.empty()) {
            return json{{"ok", false}, {"error", "未找到匹配项目(可先用 web_search 查 CurseForge 项目 slug/id,再以 cf_slug/cf_project_id 安装)"}};
        }
        std::string err;
        std::set<std::string> visited;
        const std::string serverDir = CCGSLServerManager::instance().serverDir(name);
        // 递归解析:主 slug + required 依赖(按上游锁定的 version_id 下载,
        // 如 AE2→guideme;深度 ≤3、去重,避免循环依赖)。
        std::function<bool(const std::string&, int)> installOne;
        installOne = [&](const std::string& slugIn, int depth) -> bool {
            if (depth > kMaxAddonDependencyDepth || visited.count(slugIn)) {
                return true;
            }
            visited.insert(slugIn);
            const ResolveModrinthResult rr =
                resolveModrinthFile(slugIn, mc, loader, category);
            if (!rr.ok) {
                err = rr.error;
                return false;
            }
            const std::string& u = rr.url;
            const std::string& f = rr.file;
            const std::string& info = rr.info;
            const json& d = rr.deps;
            if (depth == 0) {
                url = u;
                file = f;
                chosenInfo = info;
            } else {
                const std::string ddest = serverDir + "/" + category + "/" + f;
                if (!(fileExists(ddest) && fileSize(ddest) > 0)) {
                    HttpFileSpec s2;
                    s2.url = u;
                    s2.target = ddest;
                    s2.displayName = f;
                    if (!httpDownloadFile(s2, &err)) {
                        err = "依赖下载失败(" + f + "): " + err;
                        return false;
                    }
                    installed.push_back(json{{"slug", slugIn}, {"file", f},
                                             {"version", info}, {"dependency", true}});
                }
            }
            for (const auto& dep : d) {
                if (!dep.is_object()) {
                    continue;
                }
                const std::string vid = jsonString(dep, "version_id");
                if (!vid.empty()) {
                    std::string du, df;
                    if (!resolveModrinthVersionFile(vid, du, df, err)) {
                        return false;
                    }
                    const std::string ddep = serverDir + "/" + category + "/" + df;
                    if (!(fileExists(ddep) && fileSize(ddep) > 0)) {
                        HttpFileSpec s3;
                        s3.url = du;
                        s3.target = ddep;
                        s3.displayName = df;
                        if (!httpDownloadFile(s3, &err)) {
                            err = "依赖下载失败(" + df + "): " + err;
                            return false;
                        }
                        installed.push_back(json{{"file", df},
                                                 {"version_id", vid}, {"dependency", true}});
                    }
                    continue;
                }
                const std::string depSlug = projectSlugById(jsonString(dep, "project_id"));
                if (!depSlug.empty() && !installOne(depSlug, depth + 1)) {
                    return false;
                }
            }
            return true;
        };
        if (!slug.empty()) {
            if (!installOne(slug, 0)) {
                return json{{"ok", false}, {"error", err}};
            }
        } else {
            // CurseForge(cfwidget 无 key 代理):按服务器版本/加载器选 release 文件。
            const json lu = curseforgeLookup(cfSlug, cfPid, mc, loader);
            if (!lu.value("ok", false)) {
                return json{{"ok", false}, {"error", jsonString(lu, "error")}};
            }
            const json vers = lu.value("versions", json::array());
            if (!vers.is_array() || vers.empty()) {
                return json{{"ok", false}, {"error", "CurseForge 无可用版本"}};
            }
            const json v = vers[0];
            url = jsonString(v, "url");
            file = jsonString(v, "name");
            chosenInfo = "CF " + jsonString(v, "name") + "(" + jsonString(v, "type")
                         + ",MC " + jsonString(v, "version") + ",file_id "
                         + std::to_string(v.value("file_id", static_cast<int64_t>(0))) + ")";
            if (url.empty() || file.empty()) {
                return json{{"ok", false}, {"error", "CurseForge 版本缺少下载信息"}};
            }
        }
    }
    const std::string dest =
        CCGSLServerManager::instance().serverDir(name) + "/" + category + "/" + file;
    HttpFileSpec spec;
    spec.url = url;
    spec.target = dest;
    spec.displayName = file;
    std::string err;
    if (!httpDownloadFile(spec, &err)) {
        return json{{"ok", false}, {"error", err}};
    }
    return json{{"ok", true}, {"path", dest}, {"file", file}, {"chosen", chosenInfo},
                {"installed", installed}};
}

} // namespace

CCGSLMcpServer& CCGSLMcpServer::instance()
{
    static CCGSLMcpServer server;
    return server;
}

// 服务器目录内相对路径安全校验(防穿越/绝对路径)。
bool isSafeServerRelPath(const std::string& rel)
{
    const std::string low = toLower(rel);
    return !low.empty() && low[0] != '/' && low[0] != '\\'
           && low.find("..") == std::string::npos;
}

// 递归列出服务器目录文件(限深 8 层、上限 1000 项)。
json listServerFilesImpl(const std::string& dir, const std::string& rel, int depth, int& count)
{
    json out = json::array();
    if (depth > 8 || count >= 1000) {
        return out;
    }
    std::error_code ec;
    for (const auto& e : std::filesystem::directory_iterator(
             std::filesystem::path(utf8ToWide(dir + "/" + rel)), ec)) {
        if (ec) {
            break;
        }
        const std::string name = wideToUtf8(e.path().filename().wstring());
        const std::string child = rel.empty() ? name : rel + "/" + name;
        if (e.is_directory(ec)) {
            out.push_back(json{{"path", child}, {"is_dir", true}, {"size", 0}});
            ++count;
            for (const auto& s : listServerFilesImpl(dir, child, depth + 1, count)) {
                out.push_back(s);
                if (count >= 1000) {
                    break;
                }
            }
        } else if (e.is_regular_file(ec)) {
            out.push_back(json{{"path", child}, {"is_dir", false},
                               {"size", static_cast<int64_t>(e.file_size(ec))}});
            ++count;
        }
        if (count >= 1000) {
            break;
        }
    }
    return out;
}

json CCGSLMcpServer::toolList()
{
    return json::array({
        json{{"name", ccgsl::mcptools::kListCores},
             {"description", "列出可用的服务端核心类型(创云镜像)"},
             {"inputSchema", json{{"type", "object"}, {"properties", json::object()}}}},
        json{{"name", ccgsl::mcptools::kListCoreVersions},
             {"description", "列出某核心类型支持的 Minecraft 游戏版本"},
             {"inputSchema", json{{"type", "object"},
                 {"properties", {{"type", json{{"type", "string"}}}}},
                 {"required", json::array({"type"})}}}},
        json{{"name", ccgsl::mcptools::kListCoreBuilds},
             {"description", "列出某核心类型在某游戏版本下的构建版本"},
             {"inputSchema", json{{"type", "object"},
                 {"properties", {{"type", json{{"type", "string"}}},
                                 {"mc_version", json{{"type", "string"}}}}},
                 {"required", json::array({"type", "mc_version"})}}}},
        json{{"name", ccgsl::mcptools::kDownloadCore},
             {"description", "下载指定核心构建到下载目录并登记"},
             {"inputSchema", json{{"type", "object"},
                 {"properties", {{"type", json{{"type", "string"}}},
                                 {"mc_version", json{{"type", "string"}}},
                                 {"build", json{{"type", "string"}}}}},
                 {"required", json::array({"type", "mc_version", "build"})}}}},
        json{{"name", ccgsl::mcptools::kCheckJava},
             {"description", "检测 Java 环境:返回 MC 版本所需大版本与已安装情况"},
             {"inputSchema", json{{"type", "object"},
                 {"properties", {{"mc_version", json{{"type", "string"}}}}},
                 {"required", json::array({"mc_version"})}}}},
        json{{"name", ccgsl::mcptools::kInstallJava},
             {"description", "自动下载安装指定大版本的 Temurin JDK 并注册(优先芯创云镜像,缺失自动回退 Adoptium 官方源)"},
             {"inputSchema", json{{"type", "object"},
                 {"properties", {{"major", json{{"type", "integer"}}}}},
                 {"required", json::array({"major"})}}}},
        json{{"name", ccgsl::mcptools::kListServers},
             {"description", "列出已创建的服务器"},
             {"inputSchema", json{{"type", "object"}, {"properties", json::object()}}}},
        json{{"name", ccgsl::mcptools::kListBedrockVersions},
             {"description", "列出可用的 Minecraft 基岩版(BDS)服务端版本,latest 为最新版;只读"},
             {"inputSchema", json{{"type", "object"}, {"properties", json::object()}}}},
        json{{"name", ccgsl::mcptools::kCheckUpdate},
             {"description", "检查启动器自身更新(从 Gitee 发行版);只读,返回 has_update/latest/"
                             "current;需要更新时引导用户到「设置 → 关于 → 检查更新」自行点击升级"},
             {"inputSchema", json{{"type", "object"}, {"properties", json::object()}}}},
        json{{"name", ccgsl::mcptools::kCreateServer},
             {"description", "创建服务器。Java 版:核心文件须已下载,或用 type/mc_version/build "
                            "现场下载(paper/purpur/spigot/folia/forge/neoforge/fabric 等)。"
                            "基岩版:type=\"bedrock\"(无需 Java/核心,自动下载 Mojang BDS "
                            "zip 解压,可选 bedrock_version 指定版本、bedrock_download_source "
                            "指定镜像源 coreyun(创云,默认)/official(官方),默认最新);写操作,"
                            "须先征得用户同意"},
             {"inputSchema", json{{"type", "object"},
                 {"properties", {{"name", json{{"type", "string"}}},
                                 {"core_file", json{{"type", "string"}}},
                                 {"type", json{{"type", "string"}}},
                                 {"mc_version", json{{"type", "string"}}},
                                 {"build", json{{"type", "string"}}},
                                 {"bedrock_version", json{{"type", "string"}}},
                                 {"bedrock_download_source", json{{"type", "string"}}},
                                 {"min_memory_mb", json{{"type", "integer"}}},
                                 {"max_memory_mb", json{{"type", "integer"}}},
                                 {"accept_eula", json{{"type", "boolean"}}}}},
                 {"required", json::array({"name"})}}}},
        json{{"name", ccgsl::mcptools::kStartServer},
             {"description", "启动服务器"},
             {"inputSchema", json{{"type", "object"},
                 {"properties", {{"name", json{{"type", "string"}}}}},
                 {"required", json::array({"name"})}}}},
        json{{"name", ccgsl::mcptools::kStopServer},
             {"description", "停止服务器"},
             {"inputSchema", json{{"type", "object"},
                 {"properties", {{"name", json{{"type", "string"}}}}},
                 {"required", json::array({"name"})}}}},
        json{{"name", ccgsl::mcptools::kRecommendCore},
             {"description", "按用户需求推荐核心(加载器/版本/构建)并给出 Java 要求"},
             {"inputSchema", json{{"type", "object"},
                 {"properties", {{"requirements", json{{"type", "string"}}},
                                 {"mc_version", json{{"type", "string"}}},
                                 {"mod_loader", json{{"type", "string"}}},
                                 {"player_count", json{{"type", "integer"}}}}},
                 {"required", json::array({"requirements"})}}}},
        json{{"name", ccgsl::mcptools::kRecommendAddons},
             {"description", "按核心类型推荐常用插件/模组"},
             {"inputSchema", json{{"type", "object"},
                 {"properties", {{"core_type", json{{"type", "string"}}}}},
                 {"required", json::array({"core_type"})}}}},
        json{{"name", ccgsl::mcptools::kSearchAddons},
             {"description", "在 Modrinth 搜索插件/模组;建议带 game_version 与 loader(服务器 MC 版本与加载器,如 1.21.1/paper、1.20.1/forge),结果只含适配项目"},
             {"inputSchema", json{{"type", "object"},
                 {"properties", {{"query", json{{"type", "string"}}},
                                 {"game_version", json{{"type", "string"}}},
                                 {"loader", json{{"type", "string"}}}}},
                 {"required", json::array({"query"})}}}},
        json{{"name", ccgsl::mcptools::kCurseforgeLookup},
             {"description", "查询 CurseForge 项目(cfwidget 无 key 代理)的可用文件:按 MC 版本与加载器过滤、release 优先,返回 file_id 与 mediafilez 直链;slug 索引不全时用 cf_project_id(数字项目 id,可经 web_search 查得);用于 Modrinth 没有的 CurseForge 独占模组(如 FTB Chunks)"},
             {"inputSchema", json{{"type", "object"},
                 {"properties", {{"slug", json{{"type", "string"}}},
                                 {"cf_project_id", json{{"type", "string"}}},
                                 {"mc_version", json{{"type", "string"}}},
                                 {"loader", json{{"type", "string"}}}}},
                 {"required", json::array()}}}},
        json{{"name", ccgsl::mcptools::kInstallAddon},
             {"description", "下载插件/模组文件到指定服务器的 plugins 或 mods 目录(url/file_name 直下,或按 slug/query 在 Modrinth 自动解析);自动解析时严格匹配服务器 MC 版本与加载器(release 优先),并自动安装 required 依赖(如 AE2→guideme),不装不兼容版本;缺省 mc_version/loader 时从服务器配置自动推断。基岩版:category=\"bedrock_addon\" + url/file_name(.mcpack/.mcaddon/.zip),自动按 manifest 分流到 behavior_packs/resource_packs 并写入世界启用清单;写操作,须先征得用户同意"},
             {"inputSchema", json{{"type", "object"},
                 {"properties", {{"server_name", json{{"type", "string"}}},
                                 {"url", json{{"type", "string"}}},
                                 {"file_name", json{{"type", "string"}}},
                                 {"slug", json{{"type", "string"}}},
                                 {"query", json{{"type", "string"}}},
                                 {"cf_slug", json{{"type", "string"}}},
                                 {"cf_project_id", json{{"type", "string"}}},
                                 {"mc_version", json{{"type", "string"}}},
                                 {"loader", json{{"type", "string"}}},
                                 {"category", json{{"type", "string"}}}}},
                 {"required", json::array({"server_name"})}}}},
        json{{"name", ccgsl::mcptools::kGetServerStatus},
             {"description", "查询服务器运行状态:是否运行、PID、在线玩家、控制台输出尾部"},
             {"inputSchema", json{{"type", "object"},
                 {"properties", {{"server_name", json{{"type", "string"}}}}},
                 {"required", json::array({"server_name"})}}}},
        json{{"name", ccgsl::mcptools::kReadServerLog},
             {"description", "读取服务器日志尾部(logs/latest.log;运行中回退控制台缓冲)"},
             {"inputSchema", json{{"type", "object"},
                 {"properties", {{"server_name", json{{"type", "string"}}},
                                 {"lines", json{{"type", "integer"}}}}},
                 {"required", json::array({"server_name"})}}}},
        json{{"name", ccgsl::mcptools::kAnalyzeServerLog},
             {"description", "分析服务器日志中的错误(本地规则库),返回发现的问题与日志尾部"},
             {"inputSchema", json{{"type", "object"},
                 {"properties", {{"server_name", json{{"type", "string"}}}}},
                 {"required", json::array({"server_name"})}}}},
        json{{"name", ccgsl::mcptools::kReadServerProperties},
             {"description", "读取并解析服务器的 server.properties 配置(键值对)"},
             {"inputSchema", json{{"type", "object"},
                 {"properties", {{"server_name", json{{"type", "string"}}}}},
                 {"required", json::array({"server_name"})}}}},
        json{{"name", ccgsl::mcptools::kGetServerPort},
             {"description", "读取服务器端口(server.properties/velocity.toml/Steam 配置)"},
             {"inputSchema", json{{"type", "object"},
                 {"properties", {{"server_name", json{{"type", "string"}}}}},
                 {"required", json::array({"server_name"})}}}},
        json{{"name", ccgsl::mcptools::kReadServerFile},
             {"description", "读取服务器目录内的文本配置文件(任意文件(无路径穿越),无 .. 穿越)"},
             {"inputSchema", json{{"type", "object"},
                 {"properties", {{"server_name", json{{"type", "string"}}},
                                 {"path", json{{"type", "string"}}},
                                 {"lines", json{{"type", "integer"}}}}},
                 {"required", json::array({"server_name", "path"})}}}},
        json{{"name", ccgsl::mcptools::kWriteServerFile},
             {"description", "写入服务器目录内的文本配置文件(任意文件(无路径穿越),≤256KB;写操作)"},
             {"inputSchema", json{{"type", "object"},
                 {"properties", {{"server_name", json{{"type", "string"}}},
                                 {"path", json{{"type", "string"}}},
                                 {"content", json{{"type", "string"}}}}},
                 {"required", json::array({"server_name", "path", "content"})}}}},
        json{{"name", ccgsl::mcptools::kSendServerCommand},
             {"description", "向运行中的服务器发送控制台命令(写操作)"},
             {"inputSchema", json{{"type", "object"},
                 {"properties", {{"server_name", json{{"type", "string"}}},
                                 {"command", json{{"type", "string"}}}}},
                 {"required", json::array({"server_name", "command"})}}}},
        json{{"name", ccgsl::mcptools::kDeleteServer},
             {"description", "删除服务器(连带其目录文件,运行中拒绝;危险写操作,执行前必须征得用户同意)"},
             {"inputSchema", json{{"type", "object"},
                 {"properties", {{"name", json{{"type", "string"}}}}},
                 {"required", json::array({"name"})}}}},
        json{{"name", ccgsl::mcptools::kListInstalledAddons},
             {"description", "列出服务器已安装的插件(plugins)与模组(mods),含文件名与大小"},
             {"inputSchema", json{{"type", "object"},
                 {"properties", {{"server_name", json{{"type", "string"}}}}},
                 {"required", json::array({"server_name"})}}}},
        json{{"name", ccgsl::mcptools::kUpdateServerSettings},
             {"description", "批量更新服务器配置(server.properties 键值对;可选自动重启生效;写操作)"},
             {"inputSchema", json{{"type", "object"},
                 {"properties", {{"server_name", json{{"type", "string"}}},
                                 {"settings", json{{"type", "object"}}},
                                 {"restart", json{{"type", "boolean"}}}}},
                 {"required", json::array({"server_name", "settings"})}}}},
        json{{"name", ccgsl::mcptools::kListScheduledTasks},
             {"description", "列出定时任务(cron/输出匹配);不填 server_name 列出全部服务器的任务"},
             {"inputSchema", json{{"type", "object"},
                 {"properties", {{"server_name", json{{"type", "string"}}}}},
                 {"required", json::array()}}}},
        json{{"name", ccgsl::mcptools::kGetLauncherSettings},
             {"description", "读取启动器全部设置(下载/控制台/MCP/AI 服务商/Steam/主题/模组包转换等所有配置组)"},
             {"inputSchema", json{{"type", "object"}, {"properties", json::object()}}}},
        json{{"name", ccgsl::mcptools::kUpdateLauncherSettings},
             {"description", "修改启动器设置(settings 为 {配置组: {键: 值}} 嵌套对象;写操作,须先征得用户同意)"},
             {"inputSchema", json{{"type", "object"},
                 {"properties", {{"settings", json{{"type", "object"}}}}},
                 {"required", json::array({"settings"})}}}},
        json{{"name", ccgsl::mcptools::kListServerFiles},
             {"description", "递归列出服务器目录内全部文件与文件夹(相对路径/大小,限 1000 项)"},
             {"inputSchema", json{{"type", "object"},
                 {"properties", {{"server_name", json{{"type", "string"}}},
                                 {"path", json{{"type", "string"}}}}},
                 {"required", json::array({"server_name"})}}}},
        json{{"name", ccgsl::mcptools::kDeleteServerFile},
             {"description", "删除服务器目录内的文件或空文件夹(相对路径;写操作,须先征得用户同意)"},
             {"inputSchema", json{{"type", "object"},
                 {"properties", {{"server_name", json{{"type", "string"}}},
                                 {"path", json{{"type", "string"}}}}},
                 {"required", json::array({"server_name", "path"})}}}},
        json{{"name", ccgsl::mcptools::kMoveServerFile},
             {"description", "移动/重命名服务器目录内的文件或文件夹(相对路径;写操作,须先征得用户同意)"},
             {"inputSchema", json{{"type", "object"},
                 {"properties", {{"server_name", json{{"type", "string"}}},
                                 {"from", json{{"type", "string"}}},
                                 {"to", json{{"type", "string"}}}}},
                 {"required", json::array({"server_name", "from", "to"})}}}},
        json{{"name", ccgsl::mcptools::kBackupServer},
             {"description", "把整个服务器打包为 zip(dest 为目标绝对路径;写操作,须先征得用户同意)"},
             {"inputSchema", json{{"type", "object"},
                 {"properties", {{"server_name", json{{"type", "string"}}},
                                 {"dest", json{{"type", "string"}}}}},
                 {"required", json::array({"server_name", "dest"})}}}},
        json{{"name", ccgsl::mcptools::kBackupServerSaves},
             {"description", "把服务器存档(主世界/地狱/末地)打包为 zip;写操作,须先征得用户同意"},
             {"inputSchema", json{{"type", "object"},
                 {"properties", {{"server_name", json{{"type", "string"}}},
                                 {"dest", json{{"type", "string"}}}}},
                 {"required", json::array({"server_name", "dest"})}}}},
        json{{"name", ccgsl::mcptools::kUpdateServer},
             {"description", "编辑服务器:改名/调整内存/更换 Java 路径(写操作,须先征得用户同意)"},
             {"inputSchema", json{{"type", "object"},
                 {"properties", {{"name", json{{"type", "string"}}},
                                 {"new_name", json{{"type", "string"}}},
                                 {"min_memory_mb", json{{"type", "integer"}}},
                                 {"max_memory_mb", json{{"type", "integer"}}},
                                 {"java_path", json{{"type", "string"}}}}},
                 {"required", json::array({"name"})}}}},
        json{{"name", ccgsl::mcptools::kUpdateScheduledTasks},
             {"description", "覆盖保存服务器的定时任务列表(tasks 数组;写操作,须先征得用户同意)"},
             {"inputSchema", json{{"type", "object"},
                 {"properties", {{"server_name", json{{"type", "string"}}},
                                 {"tasks", json{{"type", "array"}}}}},
                 {"required", json::array({"server_name", "tasks"})}}}},
        json{{"name", ccgsl::mcptools::kListSteamGames},
             {"description", "列出可部署的 Steam 游戏服务器类型(egg 注册表:AppID/名称/端口等)"},
             {"inputSchema", json{{"type", "object"}, {"properties", json::object()}}}},
        json{{"name", ccgsl::mcptools::kCreateSteamServer},
             {"description", "创建并部署 Steam 游戏服务器(需已安装 SteamCMD;部署后台进行;写操作)"},
             {"inputSchema", json{{"type", "object"},
                 {"properties", {{"appid", json{{"type", "string"}}},
                                 {"name", json{{"type", "string"}}}}},
                 {"required", json::array({"appid", "name"})}}}},
        json{{"name", ccgsl::mcptools::kGetSteamDeployStatus},
             {"description", "查询 Steam 服务器部署进度(部署中/百分比/状态/日志尾部)与 SteamCMD 安装状态"},
             {"inputSchema", json{{"type", "object"}, {"properties", json::object()}}}},
        json{{"name", ccgsl::mcptools::kMcSearch},
             {"description", "Minecraft 内容聚合搜索:MC百科+Modrinth+minecraft.wiki(EN/ZH)融合结果;"
                            "问「有没有XX模组/整合包/光影/材质」或原版机制/物品/生物时用此工具,"
                            "不要用通用 web 搜索;只读。"},
             {"inputSchema", json{{"type", "object"},
                 {"properties", {{"query", json{{"type", "string"}}},
                                 {"content_type", json{{"type", "string"}}},
                                 {"max_per_source", json{{"type", "integer"}}}}},
                 {"required", json::array({"query"})}}}},
        json{{"name", ccgsl::mcptools::kListSkills},
             {"description", "列出内置 Minecraft 技能库(插件开发/模组开发/数据包/命令/资源包/服务器运维/"
                            "WorldEdit/Essentials/世界生成/测试/CI 等);只读。"},
             {"inputSchema", json{{"type", "object"}, {"properties", json::object()}}}},
        json{{"name", ccgsl::mcptools::kReadSkill},
             {"description", "读取指定技能的完整说明(file 默认 SKILL.md,可指定 references/xxx.md);"
                            "涉及插件/模组/数据包开发、命令脚本、资源包、服务器运维、WorldEdit 等"
                            "领域时先读对应技能;只读。"},
             {"inputSchema", json{{"type", "object"},
                 {"properties", {{"name", json{{"type", "string"}}},
                                 {"file", json{{"type", "string"}}}}},
                 {"required", json::array({"name"})}}}},
    });
}

void CCGSLMcpServer::registerTools()
{
    m_tools.clear();
    registerCoreTools();
    registerServerLifecycleTools();
    registerAiHelperTools();
    registerAddonTools();
    registerServerInfoTools();
    registerLauncherTools();
    registerSteamTools();
}

void CCGSLMcpServer::registerCoreTools()
{
    m_tools.emplace_back(ccgsl::mcptools::kListCores, [](const json&) -> json {
        const json raw = coreyunTypes();
        if (raw.is_object() && raw.contains("__error")) {
            return raw;
        }
        json cores = json::array();
        if (raw.is_object() && raw.contains("types") && raw["types"].is_array()) {
            for (const auto& t : raw["types"]) {
                if (!t.is_object()) {
                    continue;
                }
                cores.push_back(json{
                    {"type", jsonString(t, "type")},
                    {"name", jsonString(t, "name")},
                    {"category", jsonString(t, "category")},
                    {"description", jsonString(t, "description")},
                });
            }
        }
        return json{{"cores", cores}};
    });

    m_tools.emplace_back(ccgsl::mcptools::kListCoreVersions, [](const json& args) -> json {
        const std::string type = jsonString(args, "type");
        if (type.empty()) {
            return json{{"error", "缺少 type"}};
        }
        const json raw = coreyunVersions(type);
        if (raw.is_object() && raw.contains("__error")) {
            return raw;
        }
        json versions = json::array();
        if (raw.is_object() && raw.contains("game_versions") && raw["game_versions"].is_array()) {
            versions = raw["game_versions"];
        }
        return json{{"type", type}, {"game_versions", versions}};
    });

    m_tools.emplace_back(ccgsl::mcptools::kListCoreBuilds, [](const json& args) -> json {
        const std::string type = jsonString(args, "type");
        const std::string mc = jsonString(args, "mc_version");
        if (type.empty() || mc.empty()) {
            return json{{"error", "缺少 type 或 mc_version"}};
        }
        const json raw = coreyunBuilds(type, mc);
        if (raw.is_object() && raw.contains("__error")) {
            return raw;
        }
        return json{{"type", type}, {"mc_version", mc}, {"builds", normalizeBuilds(raw)}};
    });

    m_tools.emplace_back(ccgsl::mcptools::kDownloadCore, [](const json& args) -> json {
        return downloadCoreImpl(jsonString(args, "type"), jsonString(args, "mc_version"),
                                jsonString(args, "build"));
    });

    m_tools.emplace_back(ccgsl::mcptools::kCheckJava, [](const json& args) -> json {
        const std::string mc = jsonString(args, "mc_version");
        const int need = CCGSLJavaDetector::minJavaMajorForMcVersion(mc);
        json available = json::array();
        int maxMajor = 0;
        std::string best;
        for (const auto& j : CCGSLJavaDetector::detect()) {
            if (!j.is_object()) {
                continue;
            }
            const std::string path = jsonString(j, "path");
            const std::string version = jsonString(j, "version");
            if (path.empty() || !fileExists(path)) {
                continue;
            }
            const int major = CCGSLJavaDetector::majorOfVersion(version);
            if (major > maxMajor) {
                maxMajor = major;
                best = path;
            }
            available.push_back(json{{"path", path}, {"version", version}, {"major", major}});
        }
        int outMaxMajor = 0;
        const std::string picked = CCGSLJavaDetector::pickJavaExeForMajor(need, "", outMaxMajor);
        return json{
            {"mc_version", mc},
            {"required_major", need},
            {"satisfied", !picked.empty()},
            {"best_java", picked.empty() ? "" : picked},
            {"max_major", maxMajor},
            {"available", available},
        };
    });

    m_tools.emplace_back(ccgsl::mcptools::kInstallJava, [](const json& args) -> json {
        const int major = args.value("major", 0);
        if (major < kJdkMajorMin || major > kJdkMajorMax) {
            return json{{"ok", false}, {"error", "major 无效(8~30)"}};
        }
        // 已安装则直接复用。
        {
            int outMaxMajor = 0;
            const std::string have = CCGSLJavaDetector::pickJavaExeForMajor(major, "", outMaxMajor);
            if (!have.empty()) {
                return json{{"ok", true}, {"java_path", have}, {"existed", true}};
            }
        }
        const std::string zipPath = dataPath("CCGSL/Downloads/_jdk" + std::to_string(major) + ".zip");
        // 优先芯创云 OpenList(与软件内 Java 页同一数据源),解析失败/下载失败
        // 自动回退 Adoptium 官方源。
        const std::string adoptiumUrl = "https://api.adoptium.net/v3/binary/latest/" + std::to_string(major)
                                      + "/ga/windows/x64/jdk/hotspot/normal/eclipse";
        const std::string coreyunUrl = coreyunJdkZipUrl(major);
        std::string source = coreyunUrl.empty() ? "adoptium" : "coreyun";
        CCGSL_LOG_INFO("install_java major=" + std::to_string(major) + " source=" + source);
        {
            HttpFileSpec spec;
            spec.url = coreyunUrl.empty() ? adoptiumUrl : coreyunUrl;
            spec.target = zipPath;
            spec.displayName = "Temurin JDK " + std::to_string(major)
                             + (source == "coreyun" ? "(芯创云 OpenList)" : "(Adoptium)");
            spec.retries = source == "coreyun" ? 0 : 2;
            // 大文件下载放宽超时:openlist 直链起响应可能较慢,响应头
            // 超时给 5 分钟、单块读取 15 分钟(与 Java 页手动下载一致,
            // 手动页无响应头超时所以从不报「请求超时」)。
            spec.readTimeout = std::chrono::minutes(15);
            spec.requestTimeout = std::chrono::minutes(5);
            std::string err;
            if (!httpDownloadFile(spec, &err)) {
                if (source == "coreyun") {
                    std::error_code ec;
                    std::filesystem::remove(std::filesystem::path(utf8ToWide(zipPath)), ec);
                    HttpFileSpec spec2;
                    spec2.url = adoptiumUrl;
                    spec2.target = zipPath;
                    spec2.displayName = "Temurin JDK " + std::to_string(major) + "(Adoptium)";
                    spec2.retries = 2;
                    spec2.readTimeout = std::chrono::minutes(15);
                    spec2.requestTimeout = std::chrono::minutes(5);
                    if (!httpDownloadFile(spec2, &err)) {
                        return json{{"ok", false},
                                    {"error", "JDK 下载失败(芯创云/Adoptium 均失败): " + err}};
                    }
                    source = "adoptium";
                } else {
                    return json{{"ok", false}, {"error", "JDK 下载失败(Adoptium): " + err}};
                }
            }
        }
        const std::string jdkDir = dataPath("CCGSL/JDK/jdk-" + std::to_string(major));
        std::error_code ec;
        std::filesystem::remove_all(std::filesystem::path(utf8ToWide(jdkDir)), ec);
        const ZipExtractResult zr = extractZip(zipPath, jdkDir);
        std::filesystem::remove(std::filesystem::path(utf8ToWide(zipPath)), ec);
        if (!zr.ok) {
            return json{{"ok", false}, {"error", "JDK 解压失败: " + zr.error}};
        }
        const std::string javaExe = jdkDir + "/bin/java.exe";
        if (!fileExists(javaExe)) {
            return json{{"ok", false}, {"error", "解压后未找到 java.exe"}};
        }
        const std::string version = CCGSLJavaDetector::probeVersion(javaExe);
        CCGSLJavaDetector::registerJava(javaExe, version);
        return json{{"ok", true}, {"java_path", javaExe}, {"version", version}, {"source", source}};
    });

}

void CCGSLMcpServer::registerServerLifecycleTools()
{
    m_tools.emplace_back(ccgsl::mcptools::kListServers, [](const json&) -> json {
        return json{{"servers", CCGSLServerManager::instance().serverList()}};
    });

    m_tools.emplace_back(ccgsl::mcptools::kListBedrockVersions, [](const json&) -> json {
        return ccgsl::bedrockVersionList();
    });

    m_tools.emplace_back(ccgsl::mcptools::kCheckUpdate, [](const json&) -> json {
        return ccgsl::CCGSLUpdateService::instance().checkSync();
    });

    m_tools.emplace_back(ccgsl::mcptools::kCreateServer, [](const json& args) -> json {
        const std::string name = jsonString(args, "name");
        if (name.empty()) {
            return json{{"ok", false}, {"error", "缺少 name"}};
        }
        if (CCGSLServerManager::instance().serverExists(name)) {
            return json{{"ok", false}, {"error", "已存在同名服务器"}};
        }
        // ---- 基岩版(BDS):下载 Mojang 官方服务端 zip 解压即用,无需 Java/核心 ----
        if (toLower(jsonString(args, "type")) == "bedrock") {
            std::string ver = jsonString(args, "bedrock_version");
            if (ver.empty()) {
                const json vl = ccgsl::bedrockVersionList();
                ver = jsonString(vl, "latest");
            }
            if (ver.empty()) {
                return json{{"ok", false}, {"error", "无法确定基岩版版本,请指定 bedrock_version"}};
            }
            const std::string src = jsonString(args, "bedrock_download_source");
            const json dl = ccgsl::bedrockDownload(ver, src);
            if (!dl.value("ok", false)) {
                return json{{"ok", false},
                            {"error", jsonString(dl, "error").empty()
                                          ? "基岩版服务端下载失败" : jsonString(dl, "error")}};
            }
            const std::string dir = serverRootDir() + "/" + name;
            std::error_code ec;
            std::filesystem::create_directories(std::filesystem::path(utf8ToWide(dir)), ec);
            const ZipExtractResult zr = extractZip(jsonString(dl, "path"), dir);
            if (!zr.ok) {
                return json{{"ok", false}, {"error", "解压失败: " + zr.error}};
            }
            writeFile(dir + "/server.properties", ccgsl::bedrockDefaultProperties());
            json input{
                {"name", name},
                {"java_path", ""},
                {"min_memory", 0},
                {"max_memory", 0},
                {"memory_unit", "M"},
                {"jvm_arg", json::array()},
                {"output_decoding", "utf-8"},
                {"input_encoding", "follow"},
                {"icon", "Bedrock_Edition_icon_2.png"},
                {"server_type", "bedrock"},
                {"extra_data", json{{"bedrock_version", ver},
                                    {"stop_commands", json::array({"stop"})},
                                    {"stop_method", "stdin"}}},
                {"core_file_name", "bedrock_server.exe"},
            };
            const std::string err = CCGSLServerManager::instance().createServer(input, "", false);
            if (!err.empty()) {
                return json{{"ok", false}, {"error", err}};
            }
            return json{{"ok", true}, {"name", name}, {"server_type", "bedrock"},
                        {"bedrock_version", ver},
                        {"download_source", jsonString(dl, "source_used")}};
        }
        // 核心文件解析:直接指定下载记录里的文件名,或用 type/mc_version/build 现场下载。
        std::string coreFile = jsonString(args, "core_file");
        std::string mc = jsonString(args, "mc_version");
        if (coreFile.empty()) {
            std::string build = jsonString(args, "build");
            if (build.empty()) {
                // 未指定构建:自动取该类型该版本的最新构建。
                const json builds = normalizeBuilds(coreyunBuilds(jsonString(args, "type"), mc));
                if (builds.is_array() && !builds.empty()) {
                    build = jsonString(builds[0], "build");
                }
            }
            const json dl = downloadCoreImpl(jsonString(args, "type"), mc, build);
            if (!dl.value("ok", false)) {
                return json{{"ok", false},
                            {"error", jsonString(dl, "error").empty()
                                          ? "核心下载失败" : jsonString(dl, "error")}};
            }
            coreFile = jsonString(dl, "file");
        }
        const std::string corePath = dataPath("CCGSL/Downloads/" + coreFile);
        if (!fileExists(corePath)) {
            return json{{"ok", false}, {"error", "核心文件不存在: " + corePath}};
        }
        // Java 解析:按 MC 版本要求挑选;未给 mc 版本时按 Java 21 要求。
        int outMaxMajor = 0;
        std::string javaPath = CCGSLJavaDetector::pickJavaExeForMajor(
            CCGSLJavaDetector::minJavaMajorForMcVersion(mc), "", outMaxMajor);
        if (javaPath.empty()) {
            javaPath = CCGSLJavaDetector::pickJavaExeForMajor(21, "", outMaxMajor);
        }
        if (javaPath.empty()) {
            return json{{"ok", false},
                        {"error", "未找到可用 Java,请先通过 ccgsl.install_java 安装"}};
        }

        const int minMb = args.value("min_memory_mb", 2048);
        const int maxMb = args.value("max_memory_mb", 4096);
        const bool acceptEula = args.value("accept_eula", true);

        json input{
            {"name", name},
            {"java_path", javaPath},
            {"min_memory", minMb},
            {"max_memory", maxMb},
            {"memory_unit", "M"},
            {"jvm_arg", json::array()},
            {"output_decoding", "utf-8"},
            {"input_encoding", "follow"},
            {"icon", "Grass.png"},
            {"server_type", ""},
            {"extra_data", json::object()},
            {"core_file_name", coreFile},
        };

        std::string effectiveCorePath = corePath;
        // 创云镜像 Forge 预装包(zip):解压 + forge 启动配置。
        if (endsWith(toLower(coreFile), ".zip")) {
            const ForgeZipInfo fz = inspectForgePreinstalledZip(corePath);
            if (fz.isForgePreinstalled) {
                const std::string extractDir =
                    dataPath("CCGSL/Downloads/_mcp_forge_" + std::to_string(GetTickCount64()));
                const ZipExtractResult zr = extractZip(corePath, extractDir);
                if (!zr.ok) {
                    return json{{"ok", false}, {"error", "解压失败: " + zr.error}};
                }
                input["_from_zip_dir"] = extractDir;
                input["core_file_name"] = "server.jar";
                input["server_type"] = fz.isNeoForge ? "neoforge" : "forge";
                input["icon"] = "Anvil.png";
                json jvm = json::array({std::string("@") + fz.winArgsEntry});
                input["jvm_arg"] = jvm;
                effectiveCorePath = extractDir + "/server.jar";
            } else {
                return json{{"ok", false}, {"error", "该 zip 不是 Forge 预装包,请使用整合包导入"}};
            }
        } else {
            const std::string detected = detectCoreType(effectiveCorePath);
            if (!detected.empty()) {
                input["server_type"] = detected;
            }
        }
        const std::string err = CCGSLServerManager::instance().createServer(
            input, effectiveCorePath, acceptEula);
        if (!err.empty()) {
            return json{{"ok", false}, {"error", err}};
        }
        return json{{"ok", true}, {"name", name}, {"server_type", jsonString(input, "server_type")}};
    });

    m_tools.emplace_back(ccgsl::mcptools::kStartServer, [](const json& args) -> json {
        const std::string name = jsonString(args, "name");
        if (name.empty()) {
            return json{{"ok", false}, {"error", "缺少 name"}};
        }
        const std::string err = CCGSLServerProcess::instance().startServer(name);
        return err.empty() ? json{{"ok", true}, {"name", name}}
                           : json{{"ok", false}, {"error", err}};
    });

    m_tools.emplace_back(ccgsl::mcptools::kStopServer, [](const json& args) -> json {
        const std::string name = jsonString(args, "name");
        if (name.empty()) {
            return json{{"ok", false}, {"error", "缺少 name"}};
        }
        CCGSLServerProcess::instance().stopServer(name);
        return json{{"ok", true}, {"name", name}};
    });

}

void CCGSLMcpServer::registerAiHelperTools()
{
    m_tools.emplace_back(ccgsl::mcptools::kRecommendCore, [](const json& args) -> json {
        const std::string requirements = jsonString(args, "requirements");
        const std::string loader = inferLoader(requirements, jsonString(args, "mod_loader"));
        const std::string mc = jsonString(args, "mc_version").empty()
            ? firstVersionIn(requirements) : jsonString(args, "mc_version");
        const int playerCount = args.value("player_count", 0);
        const std::string typeKey = coreyunTypeKey(loader);
        if (typeKey.empty()) {
            return json{{"error", "无法识别的加载器: " + loader}};
        }
        json result{
            {"loader", loader},
            {"type_key", typeKey},
            {"player_count", playerCount},
            {"reasons", recommendReasons(loader, playerCount)},
            {"recommended_addons", recommendAddons(loader)},
        };
        // 版本选择:有明确 mc 版本时取匹配(否则最新)。
        json versions = coreyunVersions(typeKey);
        std::string chosenMc = mc;
        if (versions.is_object() && versions.contains("game_versions")
            && versions["game_versions"].is_array()) {
            json list = versions["game_versions"];
            if (chosenMc.empty() && !list.empty()) {
                chosenMc = jsonValueToString(list[0]);
            } else {
                bool found = false;
                for (const auto& v : list) {
                    if (jsonValueToString(v) == chosenMc) {
                        found = true;
                        break;
                    }
                }
                if (!found && !list.empty()) {
                    chosenMc = jsonValueToString(list[0]);
                }
            }
        }
        result["mc_version"] = chosenMc;
        if (!chosenMc.empty()) {
            const json builds = normalizeBuilds(coreyunBuilds(typeKey, chosenMc));
            if (!builds.empty()) {
                result["build"] = jsonString(builds[0], "build");
                result["file"] = jsonString(builds[0], "file");
                result["url"] = jsonString(builds[0], "url");
                result["size"] = jget(builds[0], "size", static_cast<long long>(0));
                result["build_count"] = builds.size();
            }
        }
        result["java_required_major"] =
            CCGSLJavaDetector::minJavaMajorForMcVersion(chosenMc);
        return result;
    });

    m_tools.emplace_back(ccgsl::mcptools::kRecommendAddons, [](const json& args) -> json {
        const std::string coreType = jsonString(args, "core_type");
        if (coreType.empty()) {
            return json{{"error", "缺少 core_type"}};
        }
        return json{{"core_type", coreType}, {"addons", recommendAddons(coreType)}};
    });

    // ---- 内置技能(mc-search 聚合搜索 + minecraft-agent-skills 知识库)----
    // 均为只读工具,无需用户同意;写操作仍走操作卡门禁。

    m_tools.emplace_back(ccgsl::mcptools::kMcSearch, [](const json& args) -> json {
        return ccgsl::mcSearch(args);
    });

    m_tools.emplace_back(ccgsl::mcptools::kListSkills, [](const json&) -> json {
        return json{{"skills", ccgsl::skillIndex()}};
    });

    m_tools.emplace_back(ccgsl::mcptools::kReadSkill, [](const json& args) -> json {
        const std::string name = jsonString(args, "name");
        const std::string file = jsonString(args, "file");
        std::string err;
        const std::string content = ccgsl::skillRead(name, file, &err);
        if (!err.empty()) {
            return json{{"error", err}};
        }
        return json{{"name", name}, {"file", file.empty() ? "SKILL.md" : file},
                    {"content", content}};
    });

}

void CCGSLMcpServer::registerAddonTools()
{
    m_tools.emplace_back(ccgsl::mcptools::kSearchAddons, [](const json& args) -> json {
        const std::string query = jsonString(args, "query");
        if (query.empty()) {
            return json{{"error", "缺少 query"}};
        }
        const std::string gv = jsonString(args, "game_version");
        const std::string loader = jsonString(args, "loader");
        std::wstring url = std::wstring(kModrinthApi) + L"/search?query="
                           + utf8ToWide(urlEncode(query)) + L"&limit=8";
        // facets 过滤:只返回支持目标 MC 版本/加载器的项目(搜到即适配,避免装错)。
        if (!gv.empty() || !loader.empty()) {
            std::string facets = "[";
            if (!gv.empty()) {
                facets += "[\"versions:" + gv + "\"]";
            }
            if (!loader.empty()) {
                if (!gv.empty()) {
                    facets += ",";
                }
                facets += "[\"categories:" + modrinthFacetCategory(loader) + "\"]";
            }
            facets += "]";
            url += L"&facets=" + utf8ToWide(urlEncode(facets));
        }
        const json raw = syncGetJson(url);
        if (raw.is_object() && raw.contains("__error")) {
            return raw;
        }
        json hits = json::array();
        if (raw.is_object() && raw.contains("hits") && raw["hits"].is_array()) {
            for (const auto& h : raw["hits"]) {
                if (!h.is_object()) {
                    continue;
                }
                hits.push_back(json{
                    {"slug", jsonString(h, "slug")},
                    {"title", jsonString(h, "title")},
                    {"project_type", jsonString(h, "project_type")},
                    {"description", jsonString(h, "description")},
                    {"downloads", h.value("downloads", 0)},
                });
            }
        }
        return json{{"query", query}, {"game_version", gv}, {"loader", loader},
                    {"hits", hits}};
    });

    m_tools.emplace_back(ccgsl::mcptools::kCurseforgeLookup, [](const json& args) -> json {
        const std::string slug = jsonString(args, "slug");
        const std::string pid = jsonString(args, "cf_project_id");
        if (slug.empty() && pid.empty()) {
            return json{{"error", "缺少 slug 或 cf_project_id(CurseForge 项目标识,如 slug=ftb-chunks 或 cf_project_id=419699)"}};
        }
        return curseforgeLookup(slug, pid, jsonString(args, "mc_version"),
                                jsonString(args, "loader"));
    });

    m_tools.emplace_back(ccgsl::mcptools::kInstallAddon, [](const json& args) -> json {
        return installAddonImpl(args);
    });

}

void CCGSLMcpServer::registerServerInfoTools()
{
    m_tools.emplace_back(ccgsl::mcptools::kGetServerStatus, [](const json& args) -> json {
        const std::string name = jsonString(args, "server_name");
        std::string err;
        const std::string dir = serverDirChecked(name, &err);
        if (dir.empty()) {
            return json{{"error", err}};
        }
        const bool running = CCGSLServerProcess::instance().isRunning(name);
        json out{{"server_name", name}, {"running", running}};
        if (running) {
            out["pid"] = CCGSLServerProcess::instance().serverPid(name);
            json players = json::array();
            for (const auto& p : CCGSLServerProcess::instance().onlinePlayers(name)) {
                players.push_back(wideToUtf8(p));
            }
            out["online_players"] = players;
            std::string tail = wideToUtf8(CCGSLServerProcess::instance().serverLogBuffer(name));
            if (tail.size() > kMcLogTailChars) {
                tail = tail.substr(tail.size() - kMcLogTailChars);
            }
            out["console_tail"] = tail;
        }
        return out;
    });

    m_tools.emplace_back(ccgsl::mcptools::kReadServerLog, [](const json& args) -> json {
        const std::string name = jsonString(args, "server_name");
        std::string err;
        const std::string dir = serverDirChecked(name, &err);
        if (dir.empty()) {
            return json{{"error", err}};
        }
        int lines = args.value("lines", 100);
        lines = std::clamp(lines, 1, 500);
        const std::string path = findServerLog(dir);
        std::string text;
        if (!path.empty()) {
            text = readFileTail(path, lines, kSteamLogReadBytes);
        }
        if (text.empty() && CCGSLServerProcess::instance().isRunning(name)) {
            text = wideToUtf8(CCGSLServerProcess::instance().serverLogBuffer(name));
        }
        if (text.empty()) {
            return json{{"error", "未找到服务器日志文件"}};
        }
        return json{{"server_name", name}, {"log_file", path}, {"lines", text}};
    });

    m_tools.emplace_back(ccgsl::mcptools::kAnalyzeServerLog, [](const json& args) -> json {
        const std::string name = jsonString(args, "server_name");
        std::string err;
        const std::string dir = serverDirChecked(name, &err);
        if (dir.empty()) {
            return json{{"error", err}};
        }
        std::string text;
        const std::string path = findServerLog(dir);
        if (!path.empty()) {
            text = readFileTail(path, 400, kLogReadBytes);
        }
        if (text.empty() && CCGSLServerProcess::instance().isRunning(name)) {
            text = wideToUtf8(CCGSLServerProcess::instance().serverLogBuffer(name));
        }
        if (text.empty()) {
            return json{{"error", "未找到服务器日志"}};
        }
        // 本地错误规则逐行分析。
        CCGSLServerErrorHandler handler;
        json findings = json::array();
        std::istringstream ss(text);
        std::string line;
        while (std::getline(ss, line)) {
            const std::string hit = handler.detect(line);
            if (!hit.empty()) {
                findings.push_back(hit);
                if (findings.size() >= 20) {
                    break;
                }
            }
        }
        std::string tail = text;
        if (tail.size() > kLogTailCharsLong) {
            tail = "(日志过长,仅显示尾部)\n" + tail.substr(tail.size() - kLogTailCharsLong);
        }
        return json{{"server_name", name},
                    {"log_file", path},
                    {"findings", findings},
                    {"log_tail", tail}};
    });

    m_tools.emplace_back(ccgsl::mcptools::kReadServerProperties, [](const json& args) -> json {
        const std::string name = jsonString(args, "server_name");
        std::string err;
        const std::string dir = serverDirChecked(name, &err);
        if (dir.empty()) {
            return json{{"error", err}};
        }
        const std::string path = dir + "/server.properties";
        if (!fileExists(path)) {
            return json{{"error", "server.properties 不存在"}};
        }
        return parseProperties(readFile(path));
    });

    m_tools.emplace_back(ccgsl::mcptools::kGetServerPort, [](const json& args) -> json {
        const std::string name = jsonString(args, "server_name");
        std::string err;
        const std::string dir = serverDirChecked(name, &err);
        if (dir.empty()) {
            return json{{"error", err}};
        }
        json out = detectServerPort(dir, name);
        // 基岩版端口是 UDP(BDS 默认 19132),与 Java 的 TCP 不同。
        const json cfg = CCGSLServerManager::instance().readServerConfig(name);
        if (jsonString(cfg, "server_type") == "bedrock") {
            out["protocol"] = "udp";
        }
        out["server_name"] = name;
        return out;
    });

    m_tools.emplace_back(ccgsl::mcptools::kReadServerFile, [](const json& args) -> json {
        const std::string name = jsonString(args, "server_name");
        const std::string rel = jsonString(args, "path");
        std::string err;
        const std::string dir = serverDirChecked(name, &err);
        if (dir.empty()) {
            return json{{"error", err}};
        }
        if (!isSafeServerRelPath(rel)) {
            return json{{"error", "路径不允许(仅限文本配置文件,无 .. 穿越)"}};
        }
        const std::string full = dir + "/" + rel;
        if (!fileExists(full)) {
            return json{{"error", "文件不存在: " + rel}};
        }
        const int lines = std::clamp(args.value("lines", 0), 0, 2000);
        const std::string content = lines > 0 ? readFileTail(full, lines, kLogReadBytes)
                                              : readBytesFile(full);
        if (content.size() > kLogReadBytes) {
            return json{{"error", "文件过大"}};
        }
        return json{{"server_name", name}, {"path", rel}, {"content", content}};
    });

    m_tools.emplace_back(ccgsl::mcptools::kWriteServerFile, [](const json& args) -> json {
        const std::string name = jsonString(args, "server_name");
        const std::string rel = jsonString(args, "path");
        const std::string content = jsonString(args, "content");
        std::string err;
        const std::string dir = serverDirChecked(name, &err);
        if (dir.empty()) {
            return json{{"ok", false}, {"error", err}};
        }
        if (!isSafeServerRelPath(rel)) {
            return json{{"ok", false}, {"error", "路径不允许(仅限文本配置文件,无 .. 穿越)"}};
        }
        if (content.empty() || content.size() > kLogReadBytes) {
            return json{{"ok", false}, {"error", "内容为空或超过 256KB"}};
        }
        const std::string full = dir + "/" + rel;
        if (!writeFile(full, content)) {
            return json{{"ok", false}, {"error", "写入失败: " + rel}};
        }
        return json{{"ok", true}, {"path", rel}};
    });

    m_tools.emplace_back(ccgsl::mcptools::kSendServerCommand, [](const json& args) -> json {
        const std::string name = jsonString(args, "server_name");
        const std::string command = jsonString(args, "command");
        if (name.empty() || command.empty()) {
            return json{{"ok", false}, {"error", "缺少 server_name/command"}};
        }
        if (!CCGSLServerManager::instance().serverExists(name)) {
            return json{{"ok", false}, {"error", "服务器不存在: " + name}};
        }
        if (!CCGSLServerProcess::instance().isRunning(name)) {
            return json{{"ok", false}, {"error", "服务器未运行"}};
        }
        CCGSLServerProcess::instance().sendCommand(name, command);
        return json{{"ok", true}, {"server_name", name}, {"command", command}};
    });

    m_tools.emplace_back(ccgsl::mcptools::kDeleteServer, [](const json& args) -> json {
        const std::string name = jsonString(args, "name");
        if (name.empty()) {
            return json{{"ok", false}, {"error", "缺少 name"}};
        }
        if (!CCGSLServerManager::instance().serverExists(name)) {
            return json{{"ok", false}, {"error", "服务器不存在: " + name}};
        }
        if (CCGSLServerProcess::instance().isRunning(name)) {
            return json{{"ok", false},
                        {"error", "服务器正在运行或关闭中,请先通过 ccgsl.stop_server "
                                  "停止并稍候几秒再删除"}};
        }
        const std::string err = CCGSLServerManager::instance().deleteServer(name);
        if (!err.empty()) {
            return json{{"ok", false}, {"error", err}};
        }
        return json{{"ok", true}, {"name", name}, {"files_removed", true}};
    });

    m_tools.emplace_back(ccgsl::mcptools::kListInstalledAddons, [](const json& args) -> json {
        const std::string name = jsonString(args, "server_name");
        std::string err;
        const std::string dir = serverDirChecked(name, &err);
        if (dir.empty()) {
            return json{{"error", err}};
        }
        json out{{"server_name", name}};
        const std::pair<const char*, const char*> dirs[] = {
            {"plugins", "plugins"}, {"mods", "mods"}, {"datapacks", "world/datapacks"}};
        for (const auto& [label, sub] : dirs) {
            json items = json::array();
            std::error_code ec;
            const std::string p = dir + "/" + sub;
            // p 是 UTF-8:必须转宽 path(传 std::string 会按 CP_ACP 解释,
            // 中文服务器目录下列不出插件/模组);文件名回填同理必须 UTF-8。
            if (std::filesystem::is_directory(fsPath(p), ec)) {
                for (const auto& e : std::filesystem::directory_iterator(fsPath(p), ec)) {
                    if (ec) {
                        break;
                    }
                    if (!e.is_regular_file(ec)) {
                        continue;
                    }
                    const std::string fn = fsFileNameUtf8(e.path());
                    if (endsWith(toLower(fn), ".jar") || endsWith(toLower(fn), ".zip")) {
                        items.push_back(json{{"file", fn},
                                              {"size", static_cast<int64_t>(e.file_size(ec))}});
                    }
                }
            }
            out[label] = items;
        }
        return out;
    });

    m_tools.emplace_back(ccgsl::mcptools::kUpdateServerSettings, [](const json& args) -> json {
        const std::string name = jsonString(args, "server_name");
        std::string err;
        const std::string dir = serverDirChecked(name, &err);
        if (dir.empty()) {
            return json{{"ok", false}, {"error", err}};
        }
        const json settings = args.value("settings", json::object());
        if (!settings.is_object() || settings.empty()) {
            return json{{"ok", false}, {"error", "settings 必须是非空对象"}};
        }
        const std::string propsPath = dir + "/server.properties";
        if (!fileExists(propsPath)) {
            return json{{"ok", false}, {"error", "server.properties 不存在"}};
        }
        json props = parseProperties(readFile(propsPath));
        json applied = json::array();
        for (auto it = settings.begin(); it != settings.end(); ++it) {
            const std::string key = it.key();
            if (key.empty() || key.find_first_of("=\r\n") != std::string::npos) {
                continue;
            }
            std::string val;
            if (it.value().is_string()) {
                val = it.value().get<std::string>();
            } else if (it.value().is_boolean()) {
                val = it.value().get<bool>() ? "true" : "false";
            } else if (it.value().is_number()) {
                val = it.value().dump();
            } else {
                continue;
            }
            if (val.find_first_of("\r\n") != std::string::npos) {
                continue;
            }
            props[key] = val;
            applied.push_back(key);
        }
        if (applied.empty()) {
            return json{{"ok", false}, {"error", "没有可应用的设置项"}};
        }
        // 写回:保留原有行与注释,已存在键原位替换,新键追加到末尾。
        json written = json::object();
        std::string out;
        {
            const std::string original = readFile(propsPath);
            std::istringstream ss(original);
            std::string line;
            while (std::getline(ss, line)) {
                const std::string t = trim(line);
                if (!t.empty() && t[0] != '#') {
                    const size_t eq = t.find('=');
                    if (eq != std::string::npos) {
                        const std::string key = trim(t.substr(0, eq));
                        if (props.contains(key) && props[key].is_string()) {
                            out += key + "=" + jsonString(props, key) + "\r\n";
                            written[key] = true;
                            continue;
                        }
                    }
                }
                out += line + "\r\n";
            }
        }
        for (auto it = props.begin(); it != props.end(); ++it) {
            if (!written.contains(it.key())) {
                out += it.key() + "=" + jsonString(props, it.key()) + "\r\n";
            }
        }
        if (!writeFile(propsPath, out)) {
            return json{{"ok", false}, {"error", "写入 server.properties 失败"}};
        }
        const bool restart = args.value("restart", false);
        json res{{"ok", true}, {"path", "server.properties"}, {"applied", applied}};
        if (restart && CCGSLServerProcess::instance().isRunning(name)) {
            CCGSLServerProcess::instance().stopServer(name);
            std::this_thread::sleep_for(std::chrono::seconds(3));
            const std::string serr = CCGSLServerProcess::instance().startServer(name);
            res["restarted"] = serr.empty();
            if (!serr.empty()) {
                res["restart_error"] = serr;
            }
        }
        return res;
    });

}

void CCGSLMcpServer::registerLauncherTools()
{
    m_tools.emplace_back(ccgsl::mcptools::kListScheduledTasks, [](const json& args) -> json {
        const std::string name = jsonString(args, "server_name");
        if (!name.empty()) {
            return json{{"server_name", name},
                        {"tasks", CCGSLScheduler::instance().tasks(name)}};
        }
        json byServer = json::array();
        for (const auto& s : CCGSLServerManager::instance().serverList()) {
            const std::string sn = jsonString(s, "name");
            if (sn.empty()) {
                continue;
            }
            const json tasks = CCGSLScheduler::instance().tasks(sn);
            if (tasks.is_array() && !tasks.empty()) {
                byServer.push_back(json{{"server_name", sn}, {"tasks", tasks}});
            }
        }
        return json{{"tasks_by_server", byServer}};
    });

    m_tools.emplace_back(ccgsl::mcptools::kGetLauncherSettings, [](const json&) -> json {
        json cfg = json::object();
        try {
            cfg = json::parse(readFile(dataPath("CCGSL/CCGSL_Config.json")));
        } catch (...) {
            cfg = json::object();
        }
        return cfg;
    });

    m_tools.emplace_back(ccgsl::mcptools::kUpdateLauncherSettings, [](const json& args) -> json {
        const json settings = args.value("settings", json::object());
        if (!settings.is_object() || settings.empty()) {
            return json{{"ok", false}, {"error", "settings 必须是非空对象 {配置组: {键: 值}}"}};
        }
        auto& cfg = CCGSLConfigManager::instance();
        json applied = json::array();
        for (auto it = settings.begin(); it != settings.end(); ++it) {
            const std::string group = it.key();
            if (group.empty() || !it.value().is_object()) {
                continue;
            }
            for (auto kv = it.value().begin(); kv != it.value().end(); ++kv) {
                const std::string key = kv.key();
                if (key.empty()) {
                    continue;
                }
                cfg.setValue(group, key, kv.value());
                applied.push_back(group + "." + key);
            }
        }
        if (applied.empty()) {
            return json{{"ok", false}, {"error", "没有可应用的设置项"}};
        }
        return json{{"ok", true}, {"applied", applied}};
    });

    m_tools.emplace_back(ccgsl::mcptools::kListServerFiles, [](const json& args) -> json {
        const std::string name = jsonString(args, "server_name");
        std::string err;
        const std::string dir = serverDirChecked(name, &err);
        if (dir.empty()) {
            return json{{"error", err}};
        }
        const std::string rel = jsonString(args, "path");
        if (!rel.empty() && !isSafeServerRelPath(rel)) {
            return json{{"error", "path 不允许(无 .. 穿越/绝对路径)"}};
        }
        std::error_code ec;
        if (!rel.empty() && !std::filesystem::is_directory(
                                std::filesystem::path(utf8ToWide(dir + "/" + rel)), ec)) {
            return json{{"error", "目录不存在: " + rel}};
        }
        int count = 0;
        return json{{"server_name", name},
                    {"path", rel},
                    {"entries", listServerFilesImpl(dir, rel, 0, count)},
                    {"truncated", count >= 1000}};
    });

    m_tools.emplace_back(ccgsl::mcptools::kDeleteServerFile, [](const json& args) -> json {
        const std::string name = jsonString(args, "server_name");
        const std::string rel = jsonString(args, "path");
        std::string err;
        const std::string dir = serverDirChecked(name, &err);
        if (dir.empty()) {
            return json{{"ok", false}, {"error", err}};
        }
        if (!isSafeServerRelPath(rel)) {
            return json{{"ok", false}, {"error", "path 不允许(无 .. 穿越/绝对路径)"}};
        }
        const std::string full = dir + "/" + rel;
        std::error_code ec;
        if (!std::filesystem::exists(std::filesystem::path(utf8ToWide(full)), ec)) {
            return json{{"ok", false}, {"error", "路径不存在: " + rel}};
        }
        if (std::filesystem::is_directory(std::filesystem::path(utf8ToWide(full)), ec)) {
            // 只允许删除空文件夹,防止误删整个目录树。
            if (!std::filesystem::is_empty(std::filesystem::path(utf8ToWide(full)), ec)) {
                return json{{"ok", false}, {"error", "文件夹非空,拒绝递归删除: " + rel}};
            }
            std::filesystem::remove(std::filesystem::path(utf8ToWide(full)), ec);
        } else {
            std::filesystem::remove(std::filesystem::path(utf8ToWide(full)), ec);
        }
        if (ec) {
            return json{{"ok", false}, {"error", "删除失败: " + ec.message()}};
        }
        return json{{"ok", true}, {"path", rel}};
    });

    m_tools.emplace_back(ccgsl::mcptools::kMoveServerFile, [](const json& args) -> json {
        const std::string name = jsonString(args, "server_name");
        const std::string from = jsonString(args, "from");
        const std::string to = jsonString(args, "to");
        std::string err;
        const std::string dir = serverDirChecked(name, &err);
        if (dir.empty()) {
            return json{{"ok", false}, {"error", err}};
        }
        if (!isSafeServerRelPath(from) || !isSafeServerRelPath(to)) {
            return json{{"ok", false}, {"error", "路径不允许(无 .. 穿越/绝对路径)"}};
        }
        std::error_code ec;
        const std::filesystem::path fromW(utf8ToWide(dir + "/" + from));
        const std::filesystem::path toW(utf8ToWide(dir + "/" + to));
        if (!std::filesystem::exists(fromW, ec)) {
            return json{{"ok", false}, {"error", "源路径不存在: " + from}};
        }
        if (std::filesystem::exists(toW, ec)) {
            return json{{"ok", false}, {"error", "目标路径已存在: " + to}};
        }
        std::filesystem::create_directories(toW.parent_path(), ec);
        std::filesystem::rename(fromW, toW, ec);
        if (ec) {
            return json{{"ok", false}, {"error", "移动失败: " + ec.message()}};
        }
        return json{{"ok", true}, {"from", from}, {"to", to}};
    });

    m_tools.emplace_back(ccgsl::mcptools::kBackupServer, [](const json& args) -> json {
        const std::string name = jsonString(args, "server_name");
        const std::string dest = jsonString(args, "dest");
        std::string err;
        const std::string dir = serverDirChecked(name, &err);
        if (dir.empty()) {
            return json{{"ok", false}, {"error", err}};
        }
        if (dest.empty()) {
            return json{{"ok", false}, {"error", "缺少 dest 目标路径"}};
        }
        {
            std::error_code ec;
            std::filesystem::create_directories(
                std::filesystem::path(utf8ToWide(dest)).parent_path(), ec);
        }
        const bool ok = zipDirectory(dir, dest);
        return ok ? json{{"ok", true}, {"dest", dest}}
                  : json{{"ok", false}, {"error", "打包失败(检查目标目录可写)"}};
    });

    m_tools.emplace_back(ccgsl::mcptools::kBackupServerSaves, [](const json& args) -> json {
        const std::string name = jsonString(args, "server_name");
        const std::string dest = jsonString(args, "dest");
        std::string err;
        const std::string dir = serverDirChecked(name, &err);
        if (dir.empty()) {
            return json{{"ok", false}, {"error", err}};
        }
        if (dest.empty()) {
            return json{{"ok", false}, {"error", "缺少 dest 目标路径"}};
        }
        // 单一实现:ccgsl::backupWorldSaves(与概览页共用)。
        const ccgsl::WorldBackupResult r = ccgsl::backupWorldSaves(dir, name, dest);
        return r.ok ? json{{"ok", true}, {"dest", dest}, {"worlds", json::array({r.level})}}
                    : json{{"ok", false}, {"error", r.error}};
    });

}

void CCGSLMcpServer::registerSteamTools()
{
    m_tools.emplace_back(ccgsl::mcptools::kUpdateServer, [](const json& args) -> json {
        const std::string name = jsonString(args, "name");
        if (name.empty()) {
            return json{{"ok", false}, {"error", "缺少 name"}};
        }
        if (!CCGSLServerManager::instance().serverExists(name)) {
            return json{{"ok", false}, {"error", "服务器不存在: " + name}};
        }
        json cfg = CCGSLServerManager::instance().readServerConfig(name);
        if (!cfg.is_object() || cfg.empty()) {
            return json{{"ok", false}, {"error", "读取服务器配置失败"}};
        }
        bool changed = false;
        if (args.contains("new_name") && !jsonString(args, "new_name").empty()) {
            cfg["name"] = jsonString(args, "new_name");
            changed = true;
        }
        if (args.contains("min_memory_mb")) {
            cfg["min_memory"] = args.value("min_memory_mb", 0);
            changed = true;
        }
        if (args.contains("max_memory_mb")) {
            cfg["max_memory"] = args.value("max_memory_mb", 0);
            changed = true;
        }
        if (args.contains("java_path") && !jsonString(args, "java_path").empty()) {
            cfg["java_path"] = jsonString(args, "java_path");
            changed = true;
        }
        if (!changed) {
            return json{{"ok", false}, {"error", "没有需要修改的字段"}};
        }
        if (CCGSLServerProcess::instance().isRunning(name)) {
            return json{{"ok", false}, {"error", "服务器正在运行,请先停止再修改"}};
        }
        const std::string err = CCGSLServerManager::instance().updateServer(
            name, cfg, "", false);
        if (!err.empty()) {
            return json{{"ok", false}, {"error", err}};
        }
        return json{{"ok", true}, {"name", cfg.value("name", name)}};
    });

    m_tools.emplace_back(ccgsl::mcptools::kUpdateScheduledTasks, [](const json& args) -> json {
        const std::string name = jsonString(args, "server_name");
        const json tasks = args.value("tasks", json::array());
        if (name.empty()) {
            return json{{"ok", false}, {"error", "缺少 server_name"}};
        }
        if (!tasks.is_array()) {
            return json{{"ok", false}, {"error", "tasks 必须是数组"}};
        }
        if (!CCGSLServerManager::instance().serverExists(name)) {
            return json{{"ok", false}, {"error", "服务器不存在: " + name}};
        }
        const std::string err = CCGSLScheduler::instance().saveTasks(name, tasks);
        if (!err.empty()) {
            return json{{"ok", false}, {"error", err}};
        }
        return json{{"ok", true}, {"server_name", name}, {"count", tasks.size()}};
    });

    m_tools.emplace_back(ccgsl::mcptools::kListSteamGames, [](const json&) -> json {
        return CCGSLSteamService::instance().games();
    });

    m_tools.emplace_back(ccgsl::mcptools::kCreateSteamServer, [](const json& args) -> json {
        const std::string appid = jsonString(args, "appid");
        const std::string name = jsonString(args, "name");
        if (appid.empty() || name.empty()) {
            return json{{"ok", false}, {"error", "缺少 appid/name"}};
        }
        auto& svc = CCGSLSteamService::instance();
        const json cfg = svc.buildSteamServerFromAppid(appid, name);
        if (!cfg.is_object() || cfg.is_null()) {
            return json{{"ok", false}, {"error", "无法解析 AppID " + appid
                                                    + "(eg 注册表中不存在)"}};
        }
        const json extra = cfg.value("extra_data", json::object());
        const bool direct = extra.value("direct_download", json::object())
                                .value("url", std::string()) != "";
        if (!svc.isInstalled() && !direct) {
            return json{{"ok", false},
                        {"error", "尚未安装 SteamCMD:请在软件「Steam」页先安装"}};
        }
        if (svc.deploying()) {
            return json{{"ok", false}, {"error", "已有部署任务进行中,请稍后再试"}};
        }
        const bool anonymous = extra.value("anonymous", true);
        const std::string branch = extra.value("branch", "");
        const bool windowsInstall = extra.value("windows_install", false);
        const json directDownload = extra.value("direct_download", json::object());
        try {
            svc.registerSteamServer(cfg);
        } catch (...) {
        }
        svc.deploy(appid, serverRootDir() + "/" + name, anonymous, branch,
                   windowsInstall, directDownload);
        return json{{"ok", true}, {"name", name}, {"appid", appid},
                    {"status", "deploying"}};
    });

    m_tools.emplace_back(ccgsl::mcptools::kGetSteamDeployStatus, [](const json&) -> json {
        auto& svc = CCGSLSteamService::instance();
        std::string logTail = svc.deployLogBuffer();
        if (logTail.size() > kCrashLogTailChars) {
            logTail = "(日志过长,仅显示尾部)\n" + logTail.substr(logTail.size() - kCrashLogTailChars);
        }
        return json{{"steamcmd_installed", svc.isInstalled()},
                    {"deploying", svc.deploying()},
                    {"percent", svc.deployPercent()},
                    {"status", svc.deployStatusText()},
                    {"log_tail", logTail}};
    });
}


json CCGSLMcpServer::dispatchTool(const std::string& name, const json& args)
{
    // 工具名归一:DeepSeek 官方 API 工具名不允许点号,展示给模型时
    // ccgsl.xxx → ccgsl_xxx;模型回传(含操作卡 [CCGSL_OP] 里写的名字)可能是
    // 下划线形式,统一在此还原为点号形式再查表,避免各调用方各自遗漏映射。
    std::string lookup = name;
    if (lookup.size() > 6 && lookup.rfind("ccgsl_", 0) == 0 && lookup[5] == '_') {
        lookup[5] = '.';
    }
    // 工具实现会使用 WinRT HttpClient(syncGetJson/httpDownloadFile):
    // 调用线程可能是 HTTP 客户端线程、stdio 线程或 AI 页工作线程,
    // 统一在此确保 WinRT 公寓已初始化(重复调用无副作用)。
    winrt::init_apartment(winrt::apartment_type::multi_threaded);
    for (const auto& [toolName, fn] : m_tools) {
        if (toolName == lookup) {
            return fn(args);
        }
    }
    return json{{"error", "未知工具: " + name}};
}

json CCGSLMcpServer::callTool(const std::string& name, const json& args)
{
    if (m_tools.empty()) {
        registerTools();
    }
    return dispatchTool(name, args);
}

std::string CCGSLMcpServer::handleRequest(const std::string& body)
{
    json req;
    try {
        req = json::parse(body);
    } catch (...) {
        return json{{"jsonrpc", "2.0"}, {"id", nullptr},
                    {"error", {{"code", -32700}, {"message", "Parse error"}}}}
            .dump();
    }
    if (!req.is_object()) {
        return json{{"jsonrpc", "2.0"}, {"id", nullptr},
                    {"error", {{"code", -32600}, {"message", "Invalid Request"}}}}
            .dump();
    }
    const std::string method = jsonString(req, "method");
    const bool hasId = req.contains("id") && !req["id"].is_null();
    const json id = req.contains("id") ? req["id"] : json(nullptr);

    const auto respond = [hasId, id](const json& result) {
        if (!hasId) {
            return std::string();
        }
        return json{{"jsonrpc", "2.0"}, {"id", id}, {"result", result}}.dump();
    };
    const auto fail = [hasId, id](int code, const std::string& message) {
        if (!hasId) {
            return std::string();
        }
        return json{{"jsonrpc", "2.0"}, {"id", id},
                    {"error", {{"code", code}, {"message", message}}}}
            .dump();
    };

    if (method == "initialize") {
        return respond(json{
            {"protocolVersion", "2024-11-05"},
            {"capabilities", {{"tools", {{"listChanged", false}}}}},
            {"serverInfo", {{"name", "CCGSL"}, {"version", "1.0.0"}}},
        });
    }
    if (method == "notifications/initialized" || method == "notifications/cancelled") {
        return std::string();
    }
    if (method == "ping") {
        return respond(json::object());
    }
    if (method == "tools/list") {
        return respond(json{{"tools", toolList()}});
    }
    if (method == "tools/call") {
        const json params = req.value("params", json::object());
        const std::string name = jsonString(params, "name");
        if (name.empty()) {
            return fail(-32602, "Missing tool name");
        }
        const json args = params.value("arguments", json::object());
        try {
            // callTool 首次调用会自动注册内置工具。
            // 边界清洗:上游数据混入非法 UTF-8 时不允许炸掉整个响应。
            const json result = sanitizeJsonUtf8(callTool(name, args));
            json text;
            if (result.is_object() && result.contains("__error")) {
                text = jsonString(result, "__error");
            } else {
                text = result.dump(2);
            }
            return respond(json{
                {"content", json::array({json{{"type", "text"}, {"text", text}}})},
                {"structuredContent", result},
            });
        } catch (const std::exception& e) {
            return respond(json{
                {"content",
                 json::array({json{{"type", "text"},
                                   {"text", std::string("工具执行失败: ") + e.what()}}})},
                {"isError", true},
            });
        }
    }
    return fail(-32601, "Method not found: " + method);
}

void CCGSLMcpServer::startFromConfig()
{
    const bool enabled = CCGSLConfigManager::instance().boolValue("MCP", "enabled", true);
    if (!enabled || m_running.load()) {
        return;
    }
    registerTools();
    const int port = CCGSLConfigManager::instance().intValue("MCP", "port", 8700);
    m_port = port;
    m_running = true;
    m_thread = std::thread([this, port]() { httpLoop(port); });
}

void CCGSLMcpServer::stop()
{
    m_running = false;
    if (m_thread.joinable()) {
        m_thread.join();
    }
}

int CCGSLMcpServer::runStdio()
{
    winrt::init_apartment(winrt::apartment_type::multi_threaded);
    registerTools();
    CCGSL_LOG_INFO("MCP stdio 模式启动");
    std::string pending;
    char buf[65536];
    for (;;) {
        const int n = static_cast<int>(_read(0, buf, sizeof(buf)));
        if (n <= 0) {
            break;
        }
        pending.append(buf, n);
        size_t pos = 0;
        while ((pos = pending.find('\n')) != std::string::npos) {
            std::string line = pending.substr(0, pos);
            pending.erase(0, pos + 1);
            if (!line.empty() && line.back() == '\r') {
                line.pop_back();
            }
            if (line.empty()) {
                continue;
            }
            const std::string resp = handleRequest(line);
            if (!resp.empty()) {
                _write(1, resp.data(), static_cast<unsigned>(resp.size()));
                _write(1, "\n", 1);
            }
        }
    }
    return 0;
}

void CCGSLMcpServer::httpLoop(int port)
{
    winrt::init_apartment(winrt::apartment_type::multi_threaded);
    WSADATA wsa;
    WSAStartup(MAKEWORD(2, 2), &wsa);
    SOCKET srv = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (srv == INVALID_SOCKET) {
        CCGSL_LOG_ERROR("MCP HTTP socket 创建失败");
        m_running = false;
        WSACleanup();
        return;
    }
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);
    addr.sin_port = htons(static_cast<u_short>(port));
    if (bind(srv, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0
        || listen(srv, 8) != 0) {
        CCGSL_LOG_ERROR("MCP HTTP 监听失败(端口 " + std::to_string(port) + " 可能被占用)");
        closesocket(srv);
        m_running = false;
        WSACleanup();
        return;
    }
    m_listen = static_cast<uintptr_t>(srv);
    CCGSL_LOG_INFO("MCP HTTP 服务已启动: http://127.0.0.1:" + std::to_string(port) + "/mcp");
    while (m_running.load()) {
        fd_set fds;
        FD_ZERO(&fds);
        FD_SET(srv, &fds);
        timeval tv{1, 0};
        if (select(0, &fds, nullptr, nullptr, &tv) > 0 && FD_ISSET(srv, &fds)) {
            SOCKET client = accept(srv, nullptr, nullptr);
            if (client != INVALID_SOCKET) {
                std::thread([this, client]() { handleHttpClient(client); }).detach();
            }
        }
    }
    closesocket(srv);
    m_listen = 0;
    WSACleanup();
}

void CCGSLMcpServer::handleHttpClient(uintptr_t c)
{
    SOCKET client = static_cast<SOCKET>(c);
    std::string req;
    char buf[8192];
    size_t contentLen = 0;
    for (;;) {
        const int n = recv(client, buf, sizeof(buf), 0);
        if (n <= 0) {
            break;
        }
        req.append(buf, n);
        const size_t hdrEnd = req.find("\r\n\r\n");
        if (hdrEnd != std::string::npos) {
            const std::string headers = req.substr(0, hdrEnd);
            const size_t clPos = headers.find("content-length:");
            if (clPos == std::string::npos) {
                const size_t clPos2 = headers.find("Content-Length:");
                if (clPos2 != std::string::npos) {
                    contentLen = static_cast<size_t>(
                        strtoul(headers.c_str() + clPos2 + 15, nullptr, 10));
                }
            } else {
                contentLen = static_cast<size_t>(
                    strtoul(headers.c_str() + clPos + 15, nullptr, 10));
            }
            if (req.size() >= hdrEnd + 4 + contentLen) {
                break;
            }
        }
    }
    const size_t hdrEnd = req.find("\r\n\r\n");
    const bool isOptions = req.rfind("OPTIONS ", 0) == 0;
    const bool isHealth = req.rfind("GET /health", 0) == 0;
    std::string body = hdrEnd == std::string::npos
        ? std::string() : req.substr(hdrEnd + 4, contentLen);
    std::string respBody;
    if (isOptions) {
        respBody.clear();
    } else if (isHealth) {
        respBody = "{\"ok\":true,\"service\":\"ccgsl-mcp\"}";
    } else if (body.empty()) {
        respBody = "{\"error\":\"empty body\"}";
    } else {
        respBody = handleRequest(body);
    }
    std::string resp =
        "HTTP/1.1 200 OK\r\n"
        "Content-Type: application/json; charset=utf-8\r\n"
        "Access-Control-Allow-Origin: *\r\n"
        "Access-Control-Allow-Headers: Content-Type, Mcp-Session-Id\r\n"
        "Access-Control-Allow-Methods: POST, GET, OPTIONS\r\n"
        "Content-Length: " + std::to_string(respBody.size())
        + "\r\nConnection: close\r\n\r\n" + respBody;
    send(client, resp.data(), static_cast<int>(resp.size()), 0);
    closesocket(client);
}

} // namespace ccgsl
