#include "pch.h"
#include "CCGSLBedrock.h"

#include "CCGSLCommon.h"
#include "CCGSLConfigManager.h"
#include "CCGSLFileUtils.h"
#include "CCGSLHttpDownload.h"
#include "CCGSLJsonSafe.h"
#include "CCGSLLogger.h"
#include "CCGSLServerManager.h"
#include "CCGSLSyncHttp.h"
#include "CCGSLVersion.h"
#include "CCGSLZipUtils.h"

#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Web.Http.h>

#include <algorithm>
#include <filesystem>
#include <regex>
#include <set>
#include <sstream>
#include <vector>

namespace ccgsl {

using json = nlohmann::json;

namespace {

constexpr const char* kWinUrlPrefix =
    "https://www.minecraft.net/bedrockdedicatedserver/bin-win/bedrock-server-";

// 创云镜像直链:版本目录下 Windows版/ 子目录(URL 编码为 Windows%E7%89%88)。
constexpr const char* kCoreYunUrlPrefix = "https://www.coremirrors.com/dl/Bedrock/";
constexpr const char* kCoreYunUrlMiddle = "/Windows%E7%89%88/bedrock-server-";

constexpr const char* kFallbackVersions[] = {
    "1.26.45.1", "1.26.44.3", "1.26.41.3", "1.26.33.1", "1.21.62.1",
};

// 版本号比较统一走 ccgsl::compareVersion(CCGSLVersion.h,支持四段数字
// 与 rc/pre 后缀):基岩版号如 1.26.45.1 与之完全兼容。


// 同步 POST form:统一走 ccgsl::syncHttpRequest(CCGSLSyncHttp.h 单一实现)。
std::string syncPostForm(const std::wstring& url, const std::string& form, int timeoutSec)
{
    return ccgsl::syncHttpRequest(L"POST", url, form,
                                  L"application/x-www-form-urlencoded",
                                  timeoutSec, L"CCGSL/1.0 (Bedrock)");
}

std::string urlEncodeForm(const std::string& s)
{
    std::string out;
    static const char* kHex = "0123456789ABCDEF";
    for (const unsigned char c : s) {
        if (std::isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~') {
            out += static_cast<char>(c);
        } else {
            out += '%';
            out += kHex[c >> 4];
            out += kHex[c & 0xF];
        }
    }
    return out;
}

json readCachedVersions()
{
    try {
        const json j = json::parse(readFile(dataPath("CCGSL/BedrockVersions.json")));
        if (j.is_object() && j.contains("versions") && j["versions"].is_array()) {
            return j;
        }
    } catch (...) {
    }
    return json::object();
}

void writeCachedVersions(const json& v)
{
    writeFile(dataPath("CCGSL/BedrockVersions.json"), v.dump(2));
}

json fetchWikiVersions()
{
    json out{{"source", "wiki"}, {"versions", json::array()}};
    const std::string form = "action=parse&page=" + urlEncodeForm("Bedrock Dedicated Server")
                             + "&prop=wikitext&format=json&formatversion=2";
    const std::string body = syncPostForm(L"https://minecraft.wiki/api.php", form, 25);
    if (body.empty()) {
        return json::object();
    }
    try {
        const json doc = json::parse(body);
        const std::string text = jsonString(doc["parse"], "wikitext");
        if (text.empty()) {
            return json::object();
        }
        const std::regex re(R"(bedrockdedicatedserver/bin-win/bedrock-server-([0-9.]+)\.zip)");
        std::set<std::string, decltype([](const std::string& a, const std::string& b) {
                                          return ccgsl::compareVersion(a, b) > 0;
                                      })> vers;
        for (std::sregex_iterator it(text.begin(), text.end(), re), end; it != end; ++it) {
            vers.insert((*it)[1].str());
        }
        for (const auto& v : vers) {
            out["versions"].push_back(v);
        }
        if (!out["versions"].empty()) {
            out["latest"] = out["versions"][0];
            out["fetched_at"] = static_cast<long long>(
                std::chrono::system_clock::now().time_since_epoch().count());
            writeCachedVersions(out);
            return out;
        }
    } catch (...) {
    }
    return json::object();
}

json fallbackVersions()
{
    json out{{"source", "fallback"}, {"versions", json::array()}};
    for (const auto* v : kFallbackVersions) {
        out["versions"].push_back(v);
    }
    out["latest"] = kFallbackVersions[0];
    return out;
}

} // namespace

nlohmann::json bedrockVersionList()
{
    // 版本列表缓存有效期:24 小时。system_clock 的周期在本实现为 100ns,
    // 故展开为 24*3600*1000*1000*10 个 tick。
    constexpr long long kCacheTtlTicks = 24LL * 3600 * 1000 * 1000 * 10;
    // 缓存优先(24h 内有效),避免每次开软件都抓 wiki。
    const json cached = readCachedVersions();
    if (!cached.empty()) {
        const long long fetched = cached.value("fetched_at", static_cast<long long>(0));
        const auto now = std::chrono::system_clock::now().time_since_epoch().count();
        if (now - fetched < kCacheTtlTicks) {
            return cached;
        }
    }
    const json fresh = fetchWikiVersions();
    if (!fresh.empty()) {
        return fresh;
    }
    if (!cached.empty()) {
        json c = cached;
        c["source"] = std::string("cache(stale)");
        return c;
    }
    return fallbackVersions();
}

nlohmann::json bedrockDownload(const std::string& version, const std::string& source)
{
    if (version.empty()) {
        return json{{"ok", false}, {"error", "缺少 bedrock_version"}};
    }
    const std::string file = "bedrock-server-" + version + ".zip";
    const std::string dest = dataPath("CCGSL/Downloads/" + file);
    if (fileExists(dest) && fileSize(dest) > 1024 * 1024) {
        return json{{"ok", true}, {"file", file}, {"path", dest}, {"existed", true}};
    }
    // 镜像源:coreyun(创云,默认)/official(官方);所选源失败自动回退另一源。
    std::string chosen = source.empty()
                             ? CCGSLConfigManager::instance().value("Bedrock", "downloadSource", "coreyun")
                             : source;
    if (chosen != "official") {
        chosen = "coreyun";
    }
    std::vector<std::string> attempts;
    if (chosen == "coreyun") {
        attempts = {"coreyun", "official"};
    } else {
        attempts = {"official", "coreyun"};
    }
    std::string lastErr;
    for (const auto& src : attempts) {
        const std::string url = src == "coreyun"
            ? std::string(kCoreYunUrlPrefix) + version + kCoreYunUrlMiddle + version + ".zip"
            : std::string(kWinUrlPrefix) + version + ".zip";
        HttpFileSpec spec;
        spec.url = url;
        spec.target = dest;
        spec.displayName = file;
        spec.retries = 3;
        spec.slowStartSeconds = 30;
        spec.slowStartBytes = 64 * 1024;
        std::string err;
        if (!httpDownloadFile(spec, &err)) {
            lastErr = err;
            CCGSL_LOG_WARNING("bedrock download via " + src + " failed: " + err);
            // 清理不完整文件,避免下次被 existed 短路误判。
            removePath(dest);
            continue;
        }
        return json{{"ok", true}, {"file", file}, {"path", dest}, {"existed", false},
                    {"source_used", src}, {"url", url}};
    }
    CCGSL_LOG_ERROR("bedrock download failed (all sources): " + lastErr);
    return json{{"ok", false}, {"error", lastErr}};
}

std::string bedrockDefaultProperties()
{
    return "#Minecraft Bedrock Server Properties (CCGSL)\n"
           "server-name=Dedicated Server\n"
           "gamemode=survival\n"
           "difficulty=easy\n"
           "allow-cheats=false\n"
           "max-players=10\n"
           "online-mode=true\n"
           "allow-list=false\n"
           "server-port=19132\n"
           "server-portv6=19133\n"
           "view-distance=32\n"
           "tick-distance=4\n"
           "player-idle-timeout=30\n"
           "max-threads=8\n"
           "level-name=Bedrock level\n"
           "level-seed=\n"
           "default-player-permission-level=member\n"
           "texturepack-required=false\n"
           "content-log-file-enabled=false\n"
           "compression-threshold=1\n"
           "server-authoritative-movement=server-auth\n"
           "player-movement-score-threshold=20\n"
           "player-movement-action-direction-threshold=0.85\n"
           "player-movement-distance-threshold=0.3\n"
           "player-movement-duration-threshold-in-ms=500\n"
           "correct-player-movement=false\n"
           "server-authoritative-block-breaking=false\n";
}

nlohmann::json bedrockInstallPack(const std::string& serverName, const std::string& packPath,
                                  const std::string& world, bool& okOut)
{
    okOut = false;
    const std::string dir = CCGSLServerManager::instance().serverDir(serverName);
    if (dir.empty() || !fileExists(packPath)) {
        return json{{"ok", false}, {"error", "服务器或安装包不存在"}};
    }
    const std::string tmp = dataPath("CCGSL/_bedrock_pack_" + std::to_string(GetTickCount64()));
    const ZipExtractResult zr = extractZip(packPath, tmp);
    if (!zr.ok) {
        return json{{"ok", false}, {"error", "安装包解压失败: " + zr.error}};
    }
    // 找 manifest.json(.mcaddon 外层是子包文件夹)。
    std::vector<std::string> manifests;
    {
        std::error_code ec;
        for (const auto& e : std::filesystem::recursive_directory_iterator(
                 std::filesystem::path(utf8ToWide(tmp)), ec)) {
            if (!e.is_directory(ec) && toLower(wideToUtf8(e.path().filename().wstring())) == "manifest.json") {
                manifests.push_back(wideToUtf8(e.path().wstring()));
            }
        }
    }
    if (manifests.empty()) {
        std::filesystem::remove_all(std::filesystem::path(utf8ToWide(tmp)));
        return json{{"ok", false}, {"error", "安装包内未找到 manifest.json"}};
    }
    std::string targetWorld = world;
    if (targetWorld.empty()) {
        targetWorld = "Bedrock level";
        // server.properties 是 properties 格式(非 JSON),level-name 走统一解析。
        const auto props =
            ccgsl::parseKeyValueLines(readFile(dir + "/server.properties"));
        const auto it = props.find("level-name");
        if (it != props.end() && !it->second.empty()) {
            targetWorld = it->second;
        }
    }
    json installed = json::array();
    for (const auto& m : manifests) {
        json manifest;
        try {
            manifest = json::parse(readFile(m));
        } catch (...) {
            continue;
        }
        const std::string uuid = jsonString(jsonObject(manifest, "header"), "uuid");
        if (uuid.empty()) {
            continue;
        }
        const auto packDir = std::filesystem::path(utf8ToWide(m)).parent_path();
        // 类型:header.modules[].type 含 behavior/data → 行为包;resources/client_data → 资源包。
        bool hasBehavior = false;
        bool hasResource = false;
        const auto modules = manifest.value("modules", json::array());
        for (const auto& mod : modules) {
            const std::string t = jsonString(mod, "type");
            if (t.find("behavior") != std::string::npos || t.find("data") != std::string::npos) {
                hasBehavior = true;
            }
            if (t.find("resources") != std::string::npos || t.find("client_data") != std::string::npos) {
                hasResource = true;
            }
        }
        std::string kind = hasBehavior ? "behavior" : "resource";
        const std::string destDir = dir + "/" + (kind == "behavior" ? "behavior_packs" : "resource_packs")
                                    + "/" + uuid;
        std::error_code ec;
        std::filesystem::remove_all(std::filesystem::path(utf8ToWide(destDir)), ec);
        std::filesystem::create_directories(std::filesystem::path(utf8ToWide(destDir)), ec);
        copyPath(wideToUtf8(packDir.wstring()), destDir);
        // 世界启用清单。
        const std::string worldCfg = dir + "/worlds/" + targetWorld + "/"
                                     + (kind == "behavior" ? "world_behavior_packs.json"
                                                           : "world_resource_packs.json");
        json wj = json::array();
        try {
            wj = json::parse(readFile(worldCfg));
        } catch (...) {
            wj = json::array();
        }
        if (!wj.is_array()) {
            wj = json::array();
        }
        bool present = false;
        for (const auto& p : wj) {
            if (jsonString(p, "pack_id") == uuid) {
                present = true;
                break;
            }
        }
        if (!present) {
            wj.push_back({{"pack_id", uuid}, {"version", json::array({1, 0, 0})}});
            writeFile(worldCfg, wj.dump(2));
        }
        installed.push_back({{"uuid", uuid}, {"kind", kind},
                             {"world", targetWorld},
                             {"dir", kind == "behavior" ? "behavior_packs/" + uuid
                                                       : "resource_packs/" + uuid}});
    }
    std::filesystem::remove_all(std::filesystem::path(utf8ToWide(tmp)));
    if (installed.empty()) {
        return json{{"ok", false}, {"error", "安装包内没有可识别的包"}};
    }
    okOut = true;
    return json{{"ok", true}, {"server_name", serverName}, {"installed", installed}};
}

} // namespace ccgsl
