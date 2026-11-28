// [macOS] 平台实现 —— CCGSLAssetRepo 的资源仓库(eggs + SteamIcons)。
//
// 原来这里是**空实现**(ready() 恒 false、清单恒空),后果是 core 的 CCGSLSteamEgg::games() 永远拿不到 egg、
// 每次都回退到内置的 14 款 —— 页面上"就只有 14 款游戏"的真正原因在这里(实测:CLI 自检读到 14 款,
// 而资源仓库里其实有 189 个 egg)。
//
// 现在按 Windows 那份的语义接上网络(libcurl,与 CCGSLDownloadTask_mac 同一套):目录清单走
// Gitee 公开 API,单个文件走 raw 地址;**落盘缓存**在 <数据根>/CCGSL/eggcache/(第二次启动直接读本地,
// 缓存超 7 天后台刷新);首次无缓存时 ensureLoaded() 立即返回,拉完调 ready 回调,
// 想同步等结果的自检入口用 assetRepoWaitReady(ms)(见 bridge)。
#include "core/CCGSLAssetRepo.h"

#include "core/CCGSLCommon.h"
#include "core/CCGSLFileUtils.h"
#include "core/CCGSLJsonSafe.h"
#include "core/CCGSLLogger.h"

#include <curl/curl.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <ctime>
#include <filesystem>
#include <mutex>
#include <set>
#include <thread>
#include <utility>
#include <vector>

namespace ccgsl {

namespace {

constexpr const char* kRepo = "shanghai-xinchuang-and-network/ccgsl-egg";
constexpr int kCacheTtlSeconds = 7 * 24 * 3600;
/// 并发拉单个文件的线程数。189 个文件串行要一两分钟,6 路并发约 10-20 秒。
constexpr int kFetchThreads = 6;
/// 「进页面就抓一次」的去抖窗口:同一窗口内重复进页面只发一次请求
/// (避免反复切页把仓库打出一串并发请求)。窗口外的进页面一定会重新抓。
constexpr long long kRefreshDebounceMs = 30 * 1000;

// ============================================================================
// 仓库结构(实测 gitee.com/shanghai-xinchuang-and-network/ccgsl-egg @ master,
// 用 Gitee 目录 API 递归列出;改代码前先照它核对):
//
//   /                                  仓库根
//   ├── SteamIcons-list.json           {"icons":[文件名,…]},93 条
//   ├── SteamIcons/                    93 张,命名固定 egg-<key>.jpg
//   ├── eggs/
//   │   ├── PLATFORM-MANIFEST.csv      114 行逐 egg 平台判定,含全部 file_name
//   │   │                             实测:windows=yes 109 / linux=yes 89 / macos=yes 26
//   │   ├── eggs-full-bundle.json      **旧扁平结构**:全部 114 个保留 egg 的合并包
//   │   │                             (桌面端 Windows 读的就是这一份)
//   │   ├── macos/  linux/  windows/   26 / 89 / 109 个 egg + 各自一份 bundle.json
//   └── archive/                       **已迁出,绝不能被算进来**(74 个迁出的 egg 等)
//
// 两条铁律(上一轮踩过 190→191 的"假游戏"):
//   ① 平台目录里那份 eggs-full-bundle.json **不是 egg**(isNonEggFile 名称 + 内容双重判据挡住);
//   ② 平台列表与旧扁平列表**按文件名去重合并**,同一份 egg 只留一条(混着加会把 114 变成 114+26)。
// ============================================================================

/// 平台目录名(本端固定 macos)。自检可用 CCGSL_EGG_PLATFORM 覆盖,
/// 用来验证"平台列表读不到时退回旧扁平结构"这条兼容路径。
std::string platformDir()
{
    const char* env = std::getenv("CCGSL_EGG_PLATFORM");
    const std::string v = env == nullptr ? std::string() : std::string(env);
    return v.empty() ? std::string("macos") : v;
}

/// 平台列表(权威:哪些 egg 适用于本平台)。
std::string platformBundlePath()
{
    return "eggs/" + platformDir() + "/eggs-full-bundle.json";
}

/// 旧扁平结构(全平台并集)。上游保留它,桌面端读的也是它 —— 我们在平台列表之外也读它,
/// 只为拿到"不适用于 macOS 的那些款"(Steam 页的「全部平台」视图用;默认视图不显示它们)。
constexpr const char* kBundlePathInEggs = "eggs/eggs-full-bundle.json";
/// 仓库根的同名整包:仅作为兜底(历史上存在过)。
constexpr const char* kBundlePathRoot = "eggs-full-bundle.json";

/// eggs/ 目录里混着一个**不是 egg 的文件**:eggs-full-bundle.json 自己。桌面端整包读取时它不在 files 里,
/// 但目录清单会列到它 —— 直接当 egg 用就会多出一款叫 "eggs-full-bundle" 的假游戏;macOS 侧还多一条
/// **持久化**风险:拉下来的文件会落进缓存,下次 loadFromCache() 把它当 egg 读回来(实测卡片数 190 → 191)。
/// 所以这里显式排除(名称 + 内容双重判据)。
bool isNonEggFile(const std::string& name, const std::string& content = std::string())
{
    if (toLower(name) == "eggs-full-bundle.json") {
        return true;
    }
    // 内容判据:整包是 {"files":{...}},egg 一定有 variables/scripts 之类;
    // 只看前 4KB 足够(整包第一条就是 "files")。
    const std::string head = content.substr(0, 4096);
    return head.find("\"files\"") != std::string::npos
        && head.find("\"variables\"") == std::string::npos
        && head.find("\"scripts\"") == std::string::npos
        && head.find("\"startup\"") == std::string::npos;
}

std::once_flag g_curlOnce;

struct HttpResult {
    bool ok = false;
    long code = 0;
    std::string body;
};

size_t writeToString(char* data, size_t size, size_t nmemb, void* ud)
{
    static_cast<std::string*>(ud)->append(data, size * nmemb);
    return size * nmemb;
}

HttpResult httpGet(const std::string& url, long timeoutSec = 30)
{
    std::call_once(g_curlOnce, [] { curl_global_init(CURL_GLOBAL_DEFAULT); });
    HttpResult r;
    CURL* curl = curl_easy_init();
    if (curl == nullptr) {
        return r;
    }
    curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
    curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(curl, CURLOPT_MAXREDIRS, 10L);
    curl_easy_setopt(curl, CURLOPT_USERAGENT, "Mozilla/5.0 CCGSL/1.0");
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, +writeToString);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &r.body);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 20L);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, timeoutSec);
    curl_easy_setopt(curl, CURLOPT_SSL_VERIFYPEER, 1L);
    curl_easy_setopt(curl, CURLOPT_SSL_VERIFYHOST, 2L);
    const CURLcode rc = curl_easy_perform(curl);
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &r.code);
    curl_easy_cleanup(curl);
    r.ok = (rc == CURLE_OK && r.code >= 200 && r.code < 300);
    return r;
}

std::string cacheDir()
{
    return dataPath("CCGSL/eggcache");
}

/// 图片缓存目录:与 eggcache 同一套策略(抓 egg 时一并抓图)。仓库约定(实测):
/// 仓库根 → eggs/<egg 文件>.json、eggs-full-bundle.json、SteamIcons/<图标>(93 张,**命名固定 egg-<key>.jpg**)、
/// SteamIcons-list.json({"icons":[文件名,…]})。图标的 key:egg 款 = egg 文件名去扩展名,内置款 = 内置 key,
/// 对应文件都要补 "egg-" 前缀 —— 与 Windows 端 CCGSLAssetRepo.cpp 的 guessIconUrl() 规则一致。
std::string imageDir()
{
    return cacheDir() + "/images";
}

std::string safeFileName(const std::string& name)
{
    std::string out;
    for (const char c : name) {
        if (std::isalnum(static_cast<unsigned char>(c)) || c == '-' || c == '_' || c == '.') {
            out += c;
        }
    }
    return out;
}

/// 文件是不是**一张真的图片**:看 magic bytes,不看体积 —— 创云镜像的 Bedrock 图标只有 **859 字节**(实测),
/// 用体积阈值会把它当成"没下下来":每次启动重下一遍,界面上还永远没有图。
bool fileLooksLikeImage(const std::string& path)
{
    FILE* f = nullptr;
    if (_wfopen_s(&f, utf8ToWide(path).c_str(), L"rb") != 0 || f == nullptr) {
        return false;
    }
    unsigned char head[12] = {};
    const size_t n = fread(head, 1, sizeof(head), f);
    fclose(f);
    if (n < 12) {
        return false;
    }
    if (head[0] == 0x89 && head[1] == 'P' && head[2] == 'N' && head[3] == 'G') {
        return true;                                                    // PNG
    }
    if (head[0] == 0xFF && head[1] == 0xD8 && head[2] == 0xFF) {
        return true;                                                    // JPEG
    }
    if (head[0] == 'G' && head[1] == 'I' && head[2] == 'F') {
        return true;                                                    // GIF
    }
    if (head[0] == 'R' && head[1] == 'I' && head[2] == 'F' && head[3] == 'F'
        && head[8] == 'W' && head[9] == 'E' && head[10] == 'B' && head[11] == 'P') {
        return true;                                                    // WEBP
    }
    return false;
}

/// 响应体是不是一张图(PNG/JPEG/GIF/WEBP 的 magic bytes)。**线程安全**(纯函数,
/// 多路并发抓图时会被同时调用)。
bool bodyLooksLikeImage(const std::string& body)
{
    if (body.size() < 12) {
        return false;
    }
    const unsigned char* p = reinterpret_cast<const unsigned char*>(body.data());
    if (p[0] == 0x89 && p[1] == 'P' && p[2] == 'N' && p[3] == 'G') return true;
    if (p[0] == 0xFF && p[1] == 0xD8 && p[2] == 0xFF) return true;
    if (p[0] == 'G' && p[1] == 'I' && p[2] == 'F') return true;
    if (p[0] == 'R' && p[1] == 'I' && p[2] == 'F' && p[3] == 'F'
        && p[8] == 'W' && p[9] == 'E' && p[10] == 'B' && p[11] == 'P') return true;
    return false;
}

/// 目录里的文件名(只要 .json,且排除 eggs-full-bundle.json —— 见 isNonEggFile)。桌面端 listDir 只按
/// type=="file" 过滤,这里的额外排除是 macOS 侧的**收紧**:保证 macOS 的 egg 集合 = 桌面端整包的 files 键集。
std::vector<std::string> listFromApiJson(const std::string& body)
{
    std::vector<std::string> out;
    try {
        const nlohmann::json arr = nlohmann::json::parse(body);
        if (!arr.is_array()) {
            return out;
        }
        for (const auto& e : arr) {
            const std::string name = jsonString(e, "name");
            if (!name.empty() && name.size() > 5
                && name.compare(name.size() - 5, 5, ".json") == 0
                && !isNonEggFile(name)) {
                out.push_back(name);
            }
        }
    } catch (...) {
    }
    std::sort(out.begin(), out.end());
    return out;
}

/// 把缓存目录收敛到"权威 egg 集合":整包/清单里没有的旧 .json 一律删掉,非 egg 文件也删掉,返回删掉的个数。
/// 桌面端没有磁盘缓存,显示的就是上游当下的集合;macOS 侧为了启动速度留了缓存,不收敛的话上游删过的 egg
/// 会一直留在页面上(两端数量长期不一致)。
size_t pruneCacheTo(const std::map<std::string, std::string>& keep)
{
    namespace fs = std::filesystem;
    std::error_code ec;
    size_t removed = 0;
    const std::string dir = cacheDir();
    if (!fs::exists(fs::path(utf8ToWide(dir)), ec)) {
        return 0;
    }
    for (const auto& e : fs::directory_iterator(fs::path(utf8ToWide(dir)), ec)) {
        if (ec || !e.is_regular_file(ec)) {
            continue;
        }
        const std::string name = wideToUtf8(e.path().filename().wstring());
        if (name.size() < 6 || name.compare(name.size() - 5, 5, ".json") != 0) {
            continue;
        }
        if (keep.count(name) != 0) {
            continue;
        }
        std::error_code ec2;
        fs::remove(e.path(), ec2);
        if (!ec2) {
            ++removed;
            CCGSL_LOG_INFO("AssetRepo: 清掉缓存里的过期条目 " + name
                           + (isNonEggFile(name) ? "(非 egg 文件)" : "(上游已删除)"));
        }
    }
    return removed;
}

/// **6 路并发**把 (缓存文件名, 图片 URL) 列表抓进 images/(本地已有一张**真图**的跳过),
/// 返回本地已有的张数。串行抓 93 张会把首次启动拖到好几分钟(实测),所以必须并发。
int fetchImagesConcurrently(const std::vector<std::pair<std::string, std::string>>& items)
{
    std::atomic<int> got{ 0 };
    std::atomic<size_t> next{ 0 };
    std::vector<std::thread> workers;
    const int workers_n = std::min<int>(kFetchThreads, static_cast<int>(items.size()));
    for (int t = 0; t < workers_n; ++t) {
        workers.emplace_back([&] {
            for (;;) {
                const size_t i = next.fetch_add(1);
                if (i >= items.size()) {
                    return;
                }
                const std::string path = imageDir() + "/" + safeFileName(items[i].first);
                if (fileLooksLikeImage(path)) {
                    ++got;
                    continue;
                }
                const HttpResult img = httpGet(items[i].second, 60);
                if (img.ok && bodyLooksLikeImage(img.body)) {
                    writeFile(path, img.body);
                    ++got;
                }
            }
        });
    }
    for (auto& w : workers) {
        w.join();
    }
    return got.load();
}

/// 创云镜像的类型图标(非 Steam 款里那批 MC 服务端核心的图)。仓库 SteamIcons/ 只有 Steam 款的 93 张头图,
/// 剩下 98 款非 Steam egg 仓库里确实没有图;其中约 17 款是 MC 服务端核心(Paper/Forge/Fabric/Vanilla 等),
/// 创云镜像 /api/v1/types 每个类型都带 icon 字段。命名固定 core-<TYPE>.<ext>,与 egg-*.jpg 分开存放。
constexpr const char* kCoreYunTypesUrl = "https://www.coremirrors.com/api/v1/types";

/// 名称关键词 → 创云类型。**顺序即优先级**(neoforge 在 forge 前、nanolimbo 在 limbo 前、bedrock 在 vanilla 前)。
/// 类型写成空串 = **显式排除**:名字像但确实不是那个核心的不给图,免得把 Forge/原版的图标安到不相干的款上。
struct CoreIconRule {
    const char* needle;
    const char* type;
};
const std::vector<CoreIconRule>& coreIconRules()
{
    static const std::vector<CoreIconRule> kRules = {
        // ① 显式排除(名字像但不是)
        { "vanillacord", "" },      // BungeeCord 分支,不是原版
        { "curseforge", "" },       // 通用整合包安装器,不是 Forge 服务端
        // ② 精确规则(长的 / 细分的在前)
        { "nanolimbo", "NANOLIMBO" },
        { "bedrock", "BEDROCK" },
        { "neoforge", "NEOFORGE" },
        { "bungeecord", "BUNGEECORD" },
        { "waterfall", "WATERFALL" },
        { "velocity", "VELOCITY" },
        { "mohist", "MOHIST" },
        { "purpur", "PURPUR" },
        { "fabric", "FABRIC" },
        { "quilt", "QUILT" },
        { "folia", "FOLIA" },
        { "magma", "MAGMA" },
        { "paper", "PAPER" },
        { "forge", "FORGE" },
        { "limbo", "LOOHP_LIMBO" },
        { "vanilla", "VANILLA" },
    };
    return kRules;
}

/// 显示名 → 创云类型(空 = 没有可用的图,走占位色块)
std::string coreYunTypeForName(const std::string& name)
{
    const std::string low = toLower(name);
    for (const auto& r : coreIconRules()) {
        if (low.find(r.needle) != std::string::npos) {
            return r.type;   // 命中的规则返回它(空串 = 显式排除)
        }
    }
    return std::string();
}

/// 扩展名 → 能不能当图片给 NSImage 读(SVG 不行,WebP 可以)
bool isRenderableImageExt(const std::string& ext)
{
    const std::string e = toLower(ext);
    return e == ".png" || e == ".jpg" || e == ".jpeg" || e == ".webp" || e == ".gif";
}

/// 平台标记的落盘文件名。**故意不用 .json 后缀** —— 缓存目录里所有 .json 都会被 loadFromCache() 当 egg 读回来,
/// 用它就会在页面上多出一款假游戏(上一轮 190→191 就是这么来的)。
constexpr const char* kPlatformMarksFile = "_platform-macos.txt";

/// 当前时间(ISO8601,本地时区),给界面显示"上次抓取时间"用。
std::string nowIso8601()
{
    const std::time_t t = std::time(nullptr);
    std::tm tm{};
#if defined(_WIN32)
    localtime_s(&tm, &t);
#else
    localtime_r(&t, &tm);
#endif
    char buf[32] = {};
    std::strftime(buf, sizeof(buf), "%Y-%m-%d %H:%M:%S", &tm);
    return std::string(buf);
}

long long steadyNowMs()
{
    return static_cast<long long>(std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count());
}

/// 上一次抓取失败的原因(给用户看的一句人话 + 原始 HTTP 码)。
std::string httpReason(const char* what, const HttpResult& r)
{
    std::string s = what;
    s += "(HTTP ";
    s += std::to_string(r.code);
    s += ")";
    return s;
}

/// base64 解码(Gitee 目录/文件 API 的 content 字段是 base64)。
/// 只做标准字母表 + 容忍换行;遇到非法字符就停下(返回已解出的部分)。
std::string base64Decode(const std::string& in)
{
    auto val = [](const unsigned char c) -> int {
        if (c >= 'A' && c <= 'Z') return c - 'A';
        if (c >= 'a' && c <= 'z') return c - 'a' + 26;
        if (c >= '0' && c <= '9') return c - '0' + 52;
        if (c == '+') return 62;
        if (c == '/') return 63;
        return -1;
    };
    std::string out;
    int buf = 0;
    int bits = 0;
    for (const unsigned char c : in) {
        if (c == '\n' || c == '\r' || c == ' ' || c == '\t') {
            continue;
        }
        if (c == '=') {
            break;
        }
        const int v = val(c);
        if (v < 0) {
            break;
        }
        buf = (buf << 6) | v;
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            out += static_cast<char>((buf >> bits) & 0xFF);
        }
    }
    return out;
}

/// 整包(eggs-*-bundle.json)的取法,**raw 失败就换 Gitee 文件 API**。
/// 为什么必须两级(实测 2026-09-17):仓库 raw 对部分内容直接回 **HTTP 451**(平台内容审查)——
/// `eggs/eggs-full-bundle.json`、`eggs/linux/…`、`eggs/windows/…` 都是 451,而 `eggs/macos/…` 是 200;
/// 同一份文件走**文件 API**(contents,base64)是 200,所以 raw 被拦时用 API 解,而不是判定"仓库不可达"。
bool fetchBundleBody(const std::string& path, std::string* bodyOut, std::string* errorOut)
{
    const HttpResult raw = httpGet(CCGSLAssetRepo::rawUrl(path), 90);
    if (raw.ok && raw.body.size() > 10000) {
        *bodyOut = raw.body;
        return true;
    }
    // raw 不通(451/403/超时)→ 文件 API
    const HttpResult api = httpGet(CCGSLAssetRepo::apiContentsUrl(path), 90);
    if (api.ok && api.body.size() > 1000) {
        try {
            const nlohmann::json doc = nlohmann::json::parse(api.body);
            const std::string enc = jsonString(doc, "encoding");
            const std::string content = jsonString(doc, "content");
            if (enc == "base64" && !content.empty()) {
                std::string decoded = base64Decode(content);
                if (decoded.size() > 10000) {
                    *bodyOut = std::move(decoded);
                    CCGSL_LOG_INFO("AssetRepo: " + path + " raw 被拦(HTTP "
                                   + std::to_string(raw.code) + "),已用 Gitee 文件 API 取到 "
                                   + std::to_string(bodyOut->size()) + " 字节");
                    return true;
                }
            }
        } catch (const std::exception& e) {
            if (errorOut != nullptr) {
                *errorOut = path + " 文件 API 解析失败: " + e.what();
            }
            return false;
        }
    }
    if (errorOut != nullptr) {
        *errorOut = path + " 不可用" + httpReason("raw ", raw)
            + httpReason(" · API ", api);
    }
    return false;
}

}  // namespace

/// [组合函数] 6 路并发从各平台目录把 (want - have) 里缺的 egg 逐个 raw 拉下来。同一份 egg 在多个平台目录里
/// 是逐字节相同的副本(仓库 README 明说),所以按 linux → windows → macos 顺序试,第一个 200 就用。
std::map<std::string, std::string> fetchFilesFromPlatformDirs(
    const std::vector<std::string>& want, const std::map<std::string, std::string>& have)
{
    std::vector<std::string> todo;
    todo.reserve(want.size());
    for (const auto& n : want) {
        if (have.count(n) == 0) {
            todo.push_back(n);
        }
    }
    std::map<std::string, std::string> got = have;
    std::mutex m;
    std::atomic<size_t> next{ 0 };
    std::atomic<int> fetched{ 0 };
    std::vector<std::thread> workers;
    const int workers_n = std::min<int>(kFetchThreads, static_cast<int>(todo.size()));
    for (int t = 0; t < workers_n; ++t) {
        workers.emplace_back([&] {
            for (;;) {
                const size_t i = next.fetch_add(1);
                if (i >= todo.size()) {
                    return;
                }
                const std::string& name = todo[i];
                for (const char* dir : { "eggs/linux/", "eggs/windows/", "eggs/macos/" }) {
                    const HttpResult r = httpGet(CCGSLAssetRepo::rawUrl(std::string(dir) + name), 30);
                    if (!r.ok || r.body.size() < 16) {
                        continue;
                    }
                    {
                        std::lock_guard<std::mutex> lock(m);
                        got[name] = r.body;
                    }
                    ++fetched;
                    break;
                }
            }
        });
    }
    for (auto& w : workers) {
        w.join();
    }
    CCGSL_LOG_INFO("AssetRepo: 逐平台目录补齐 " + std::to_string(fetched.load()) + "/"
                   + std::to_string(todo.size()) + " 个 egg");
    return got;
}

/// ③ 全量并集的**最后一条兜底**:PLATFORM-MANIFEST.csv 给出要哪些文件,逐个 raw 拉(实测 2026-09-17):
/// raw 上的整包全是 451,只有 `eggs/macos/eggs-full-bundle.json` 是 200;Gitee **文件 API** 经常
/// 403 Rate Limit Exceeded,不能当常规路径;而**单个 egg 文件**与 **PLATFORM-MANIFEST.csv** 都是 200。
/// 这也是唯一能拿到"不适用于 macOS 的那些款"的可靠路径(「全部平台」视图要用)。
std::vector<std::string> manifestFileNames(const std::string& csv)
{
    std::vector<std::string> out;
    size_t pos = 0;
    bool firstLine = true;
    std::set<std::string> seen;
    while (pos < csv.size()) {
        size_t nl = csv.find('\n', pos);
        if (nl == std::string::npos) {
            nl = csv.size();
        }
        std::string line = csv.substr(pos, nl - pos);
        if (!line.empty() && line.back() == '\r') {
            line.pop_back();
        }
        pos = nl + 1;
        if (firstLine) {
            firstLine = false;
            continue;
        }
        if (line.empty()) {
            continue;
        }
        // 第一列就是 file_name(可能带引号)
        size_t comma = line.find(',');
        std::string name = comma == std::string::npos ? line : line.substr(0, comma);
        if (!name.empty() && name.front() == '"') {
            name.erase(0, 1);
        }
        if (!name.empty() && name.back() == '"') {
            name.pop_back();
        }
        if (name.size() < 6 || name.compare(name.size() - 5, 5, ".json") != 0
            || isNonEggFile(name) || !seen.insert(name).second) {
            continue;
        }
        out.push_back(name);
    }
    return out;
}

/// 让自检入口能**同步等**资源仓库就绪(界面不会调用它):返回 true = 已就绪,false = 超时。
/// 等图标(清单 + 93 张图片)抓完 —— 界面不等它(先出占位图),自检用它拿准确张数。
bool assetRepoWaitIcons(int timeoutMs)
{
    const auto deadline = std::chrono::steady_clock::now()
                          + std::chrono::milliseconds(timeoutMs);
    auto& repo = CCGSLAssetRepo::instance();
    repo.ensureLoaded();
    while (!repo.m_iconsFetched.load() && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
    }
    return repo.m_iconsFetched.load();
}

bool assetRepoWaitReady(int timeoutMs)
{
    const auto deadline = std::chrono::steady_clock::now()
                          + std::chrono::milliseconds(timeoutMs);
    auto& repo = CCGSLAssetRepo::instance();
    repo.ensureLoaded();
    while (!repo.ready() && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
    }
    return repo.ready();
}

/// 等**这一次网络抓取**跑完(自检用:不能只看 ready —— ready 在磁盘缓存装载完那一刻就为真,那时网络还在飞)。
/// 返回 true = 抓取已结束;false = 超时仍在抓。
bool assetRepoWaitFetch(int timeoutMs)
{
    const auto deadline = std::chrono::steady_clock::now()
                          + std::chrono::milliseconds(timeoutMs);
    auto& repo = CCGSLAssetRepo::instance();
    while (repo.status().fetching && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
    return !repo.status().fetching;
}

CCGSLAssetRepo& CCGSLAssetRepo::instance()
{
// **故意泄漏**(不是 unique_ptr):这个单例里有 std::mutex,而抓到一半的抓取线程是 detach 的 —— 进程退出时
// 若静态对象先析构,后台线程还在 lock/unlock 上就会抛 system_error 并在 ~lock_guard 里 std::terminate
// (实测:`CCGSL --asset-repo-test` 打完结果后崩在 unlock)。单例生命周期 = 进程生命周期。
    static CCGSLAssetRepo* repo = new CCGSLAssetRepo();
    return *repo;
}

std::string CCGSLAssetRepo::rawBase()
{
    // 自检可用 CCGSL_EGG_RAWBASE 指到一个不存在的地址,验证"抓取失败 → 回退缓存
    // 并明确提示"这条路径(不真断网也能测)。
    const char* env = std::getenv("CCGSL_EGG_RAWBASE");
    if (env != nullptr && env[0] != '\0') {
        std::string b(env);
        if (!b.empty() && b.back() != '/') {
            b += '/';
        }
        return b;
    }
    return std::string("https://gitee.com/") + kRepo + "/raw/master/";
}

std::string CCGSLAssetRepo::rawUrl(const std::string& path)
{
    return rawBase() + path;
}

std::string CCGSLAssetRepo::apiContentsUrl(const std::string& dir)
{
    const char* env = std::getenv("CCGSL_EGG_API");
    if (env != nullptr && env[0] != '\0') {
        std::string b(env);
        if (!b.empty() && b.back() != '/') {
            b += '/';
        }
        return b + dir;
    }
    return std::string("https://gitee.com/api/v5/repos/") + kRepo + "/contents/" + dir;
}

std::string CCGSLAssetRepo::platformName()
{
    return platformDir();
}

long long CCGSLAssetRepo::refreshDebounceMs()
{
    return kRefreshDebounceMs;
}

void CCGSLAssetRepo::setReadyCallback(ReadyCallback cb)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    m_readyCb = std::move(cb);
    m_loaded = m_loaded.load();
}

void CCGSLAssetRepo::setFailedCallback(ReadyCallback cb)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    m_failedCb = std::move(cb);
}

/// 本地缓存直接装载(毫秒级)。返回装进来的 egg 数量。
size_t CCGSLAssetRepo::loadFromCache()
{
    namespace fs = std::filesystem;
    std::error_code ec;
    const std::string dir = cacheDir();
    (void)ec;
    if (!fs::exists(fs::path(utf8ToWide(dir)), ec)) {
        return 0;
    }
    std::map<std::string, std::string> eggs;
    for (const auto& e : fs::directory_iterator(fs::path(utf8ToWide(dir)), ec)) {
        if (ec || !e.is_regular_file(ec)) {
            continue;
        }
        const std::string name = wideToUtf8(e.path().filename().wstring());
        if (name.size() < 6 || name.compare(name.size() - 5, 5, ".json") != 0) {
            continue;
        }
        if (isNonEggFile(name)) {
            // 老版本用"目录清单逐文件拉"这条回退路径时,会把整包文件本身也写进缓存;
            // 不排除的话它会被当 egg 读回来,页面上多一款 "eggs-full-bundle"(实测 190→191)。
            continue;
        }
        const std::string text = readFile(wideToUtf8(e.path().wstring()));
        if (!text.empty() && !isNonEggFile(name, text)) {
            eggs[name] = text;
        }
    }
    if (eggs.size() < 20) {   // 缓存不完整 → 当作没有
        return 0;
    }
    // 缓存年龄:用"目录里最新一个文件的 mtime"换算 —— file_time_type 与 system_clock
    // 不是一个时钟,直接相减编译不过(实测踩到);按各自 epoch 差换算才通用。
    long long ageSec = 0;
    {
        std::error_code ec2;
        const auto ft = fs::last_write_time(fs::path(utf8ToWide(dir)), ec2);
        if (!ec2) {
            const auto sys = std::chrono::time_point_cast<std::chrono::system_clock::duration>(
                ft - fs::file_time_type::clock::now() + std::chrono::system_clock::now());
            ageSec = std::max<long long>(0, static_cast<long long>(
                std::chrono::duration_cast<std::chrono::seconds>(
                    std::chrono::system_clock::now() - sys).count()));
        }
    }
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_eggs = std::move(eggs);
        m_fromCache = true;
        m_cacheAgeSeconds = ageSec;
        m_loaded = true;
    }
// 平台标记(哪些 egg 来自 eggs/<平台>/)也要从缓存读回来 —— 不读的话重启后"适用于 macOS 的款"会被算成
// 全平台并集,Steam 页默认视图会突然从 26 款变成 114 款。
    loadPlatformMarks();
    return m_eggs.size();
}

/// 平台标记落盘:一行一个 egg 文件名(存的是**文件名字符串**,不是 egg 内容)。
size_t CCGSLAssetRepo::loadPlatformMarks()
{
    const std::string path = cacheDir() + "/" + kPlatformMarksFile;
    size_t n = 0;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_platformEggs.clear();
        m_platformListFound = false;
        m_source = kBundlePathInEggs;
    }
    const std::string text = readFile(path);
    if (text.empty()) {
        return 0;
    }
    // 第一行是来源(证据),其后一行一个文件名
    std::set<std::string> marks;
    std::string source;
    size_t pos = 0;
    bool first = true;
    while (pos <= text.size()) {
        const size_t nl = text.find('\n', pos);
        const std::string line = text.substr(pos, nl == std::string::npos ? std::string::npos : nl - pos);
        if (first) {
            source = line;
            first = false;
        } else if (!line.empty()) {
            marks.insert(line);
        }
        if (nl == std::string::npos) {
            break;
        }
        pos = nl + 1;
    }
    if (marks.empty()) {
        return 0;
    }
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_platformEggs = std::move(marks);
        m_source = source.empty() ? platformBundlePath() : source;
        m_platformListFound = source == platformBundlePath();
        n = m_platformEggs.size();
    }
    CCGSL_LOG_INFO("AssetRepo: 平台标记从缓存读回 " + std::to_string(n) + " 个(来源 "
                   + (source.empty() ? std::string("(未知)") : source) + ")");
    return n;
}

/// 平台标记落盘(见 loadPlatformMarks 的说明)。
void CCGSLAssetRepo::savePlatformMarks() const
{
    std::string source;
    std::set<std::string> marks;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        source = m_source;
        marks = m_platformEggs;
    }
    std::string out = source + "\n";
    for (const auto& m : marks) {
        out += m;
        out += "\n";
    }
    writeFile(cacheDir() + "/" + kPlatformMarksFile, out);
}

/// 从一份整包里抽出 egg 集合。返回抽到几个;失败填 errorOut 并返回 0。
size_t loadBundle(const std::string& path, std::map<std::string, std::string>* out,
                  std::string* errorOut)
{
    std::string body;
    if (!fetchBundleBody(path, &body, errorOut)) {
        return 0;
    }
    try {
        const nlohmann::json doc = nlohmann::json::parse(body);
        const nlohmann::json files = jsonObject(doc, "files");
        for (auto it = files.begin(); it != files.end(); ++it) {
            if (!it.value().is_object()) {
                continue;
            }
            const std::string name = it.key();
            if (name.size() < 6 || name.compare(name.size() - 5, 5, ".json") != 0
                || isNonEggFile(name)) {
                continue;
            }
            (*out)[name] = it.value().dump();
        }
    } catch (const std::exception& e) {
        if (errorOut != nullptr) {
            *errorOut = path + " 解析失败: " + e.what();
        }
        return 0;
    }
    return out->size();
}

/// 真去 Gitee 拉一遍(后台线程里跑)。抓什么:
///   ① eggs/<平台>/eggs-full-bundle.json  ← **平台列表,权威**(哪些 egg 适用于 macOS 只由它决定,实测 26 个);
///   ② eggs/eggs-full-bundle.json         ← 旧扁平结构(全平台并集,实测 114 个;上游保留它当"客户端加载入口",
///                                          桌面端读的也是它),读它只为拿到"不适用于 macOS 的那些款"。
/// 两份按**文件名**去重合并(同名 = 同一份 egg):正常情况合并 = 114(其中 26 个带 macOS 标记);
/// 上游删掉扁平那份时合并 = 26,页面照样能用(只是没有「全部平台」视图);archive/ 与任何 *-bundle.json 都不会进来。
void CCGSLAssetRepo::fetchFromNetwork()
{
    // 调用方(ensureLoaded / reload / refreshAsync)已经用 m_loading.exchange(true)
    // 抢到了所有权;这里只负责在**每个出口**把它和 m_fetching 一起放掉。
    m_fetching = true;
    std::map<std::string, std::string> platformEggs;
    std::map<std::string, std::string> unionEggs;
    std::string errPlatform;
    std::string errUnion;

    // ① 平台列表(权威)
    const std::string pPath = platformBundlePath();
    loadBundle(pPath, &platformEggs, &errPlatform);
    // ② 旧扁平结构(兜底 + 「全部平台」视图的额外款)
    loadBundle(kBundlePathInEggs, &unionEggs, &errUnion);
    // ③ 历史上仓库根还有一份同名整包:只在 ①② 都失败时试一次
    if (platformEggs.empty() && unionEggs.empty()) {
        loadBundle(kBundlePathRoot, &unionEggs, &errUnion);
    }

    if (platformEggs.empty() && unionEggs.empty()) {
        // 两份整包都拉不到。再试**最后一条路**:Gitee 目录 API 列 eggs/<平台>/,
        // 逐个 raw 拉(整包被平台内容审查 451 拦掉时,逐文件往往是通的)。
        for (const std::string dir : { "eggs/" + platformDir(), std::string("eggs") }) {
            const HttpResult listing = httpGet(apiContentsUrl(dir), 40);
            if (!listing.ok) {
                CCGSL_LOG_WARNING("AssetRepo: " + dir + " 目录清单拉取失败"
                                  + httpReason("", listing));
                continue;
            }
            const std::vector<std::string> names = listFromApiJson(listing.body);
            if (names.empty()) {
                continue;
            }
            m_legacyDir = dir;
            CCGSL_LOG_INFO("AssetRepo: 回退逐文件拉取,目录 = " + dir + "("
                           + std::to_string(names.size()) + " 个候选)");
            fetchEggsLegacy(names);
            return;
        }
        // 网络整体不可用(断网 / 仓库迁移 / 被墙):**不动现有数据**,
        // 只记录失败原因 —— 界面据此提示"当前显示缓存内容"。
        std::string reason = !errPlatform.empty() ? errPlatform : errUnion;
        if (reason.empty()) {
            reason = "仓库不可达(整包与目录清单都拉不到)";
        }
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            m_lastFetchOk = 0;
            m_lastError = reason;
            m_lastFetchAt = nowIso8601();
            m_lastFetchMs = steadyNowMs();
        }
        m_loading = false;
        m_fetching = false;
        CCGSL_LOG_WARNING("AssetRepo: 抓取失败(fallback 到缓存/内置列表) —— " + reason);
        ReadyCallback cb;
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            cb = m_failedCb;
        }
        if (cb) {
            std::thread([cb] { cb(); }).detach();
        }
        return;
    }

    // 合并:以**文件名**为唯一键。先放并集,再用平台那份覆盖(内容一致,只是标出平台)。
    // 绝不 append 成两个集合 —— 那就是"190→191 假游戏"的同类错误。
    std::map<std::string, std::string> merged;
    bool unionAuthoritative = false;
    if (!unionEggs.empty()) {
        merged = unionEggs;
        unionAuthoritative = true;
    } else {
        // 扁平并集拿不到(451 + API 403)→ 试最后一条兜底:
        // PLATFORM-MANIFEST.csv(200)拿全部文件名,再逐个平台目录 raw 拉(单文件 200)。
        const HttpResult csv = httpGet(rawUrl("eggs/PLATFORM-MANIFEST.csv"), 60);
        if (csv.ok) {
            const std::vector<std::string> want = manifestFileNames(csv.body);
            CCGSL_LOG_INFO("AssetRepo: 整包不可用 → 用 PLATFORM-MANIFEST.csv 列出 "
                           + std::to_string(want.size()) + " 个 egg,逐个平台目录 raw 拉");
            merged = fetchFilesFromPlatformDirs(want, platformEggs);
            unionAuthoritative = merged.size() > platformEggs.size();
        }
        if (merged.empty()) {
            // CSV 也拿不到:至少保住**手上已有的集合**(磁盘缓存/上次成功抓的),
            // 绝不清空 —— 平台列表稍后会覆盖上"哪些适用于 macOS"这一位。
            std::lock_guard<std::mutex> lock(m_mutex);
            merged = m_eggs;
        }
    }
    for (const auto& kv : platformEggs) {
        merged[kv.first] = kv.second;
    }
    std::set<std::string> platformMarks;
    for (const auto& kv : platformEggs) {
        platformMarks.insert(kv.first);
    }

    // 磁盘缓存(下次启动毫秒级就绪)
    for (const auto& kv : merged) {
        writeFile(cacheDir() + "/" + safeFileName(kv.first), kv.second);
    }
// 权威集合:只有**真的拿全了**才收敛缓存(把已不在仓库里的旧 egg 删掉)。没拿全时收敛会把"暂时拉不到的款"
// 误删,下次还得重新抓(实测:API 403 那次把 188 个缓存文件删到只剩 26)。
    if (unionAuthoritative) {
        pruneCacheTo(merged);
    }

    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_eggs = std::move(merged);
        m_platformEggs = std::move(platformMarks);
        m_platformListFound = !platformEggs.empty();
        m_source = m_platformListFound ? pPath : kBundlePathInEggs;
        m_fromCache = false;
        m_cacheAgeSeconds = 0;
        m_loaded = true;
        m_lastFetchOk = 1;
        m_lastError.clear();
        m_lastFetchAt = nowIso8601();
        m_lastFetchMs = steadyNowMs();
    }
    savePlatformMarks();
    CCGSL_LOG_INFO("AssetRepo: 平台目录 " + platformDir() + " → " + std::to_string(platformEggs.size())
                   + " 个 egg;合并去重后共 " + std::to_string(m_eggs.size())
                   + " 个(来源 " + (m_platformListFound ? pPath : std::string(kBundlePathInEggs)) + ")");

    // 图标另起一个后台线程抓:egg 先就绪(界面立刻出卡片,图没到先用占位色块)
    std::thread([this] { fetchIcons(); }).detach();
    m_loading = false;
    m_fetching = false;
    ReadyCallback cb;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        cb = m_readyCb;
    }
    if (cb) {
        std::thread([cb] { cb(); }).detach();
    }
}

/// 图标清单 + 图片抓取(SteamIcons-list.json → 93 张图落到本地缓存)。
void CCGSLAssetRepo::fetchIcons()
{
    // 图标清单:优先仓库根的 SteamIcons-list.json(一次请求拿到全部文件名),
    // 拉不到再退回目录 API。两种都失败也不影响 egg 列表。
    {
        std::vector<std::string> names;
        const HttpResult list = httpGet(rawUrl("SteamIcons-list.json"), 40);
        if (list.ok) {
            try {
                const nlohmann::json doc = nlohmann::json::parse(list.body);
                if (doc.contains("icons") && doc["icons"].is_array()) {
                    for (const auto& n : doc["icons"]) {
                        if (n.is_string() && !n.get<std::string>().empty()) {
                            names.push_back(n.get<std::string>());
                        }
                    }
                }
            } catch (...) {
            }
        }
        if (names.empty()) {
            const HttpResult dir = httpGet(apiContentsUrl("SteamIcons"), 40);
            if (dir.ok) {
                try {
                    const nlohmann::json arr = nlohmann::json::parse(dir.body);
                    if (arr.is_array()) {
                        for (const auto& e : arr) {
                            const std::string n = jsonString(e, "name");
                            if (!n.empty()) {
                                names.push_back(n);
                            }
                        }
                    }
                } catch (...) {
                }
            }
        }
        if (!names.empty()) {
            std::map<std::string, std::string> m;
            std::vector<std::pair<std::string, std::string>> items;
            for (const auto& n : names) {
                const std::string url = rawUrl("SteamIcons/" + n);
                m[n] = url;
                items.emplace_back(n, url);
            }
            {
                std::lock_guard<std::mutex> lock(m_mutex);
                m_icons = m;
            }
            // 图片一并抓到本地缓存(<数据根>/CCGSL/eggcache/images/):
            // 进页面就不用再联网,也不受图床波动影响。6 路并发抓。
            const int got = fetchImagesConcurrently(items);
            CCGSL_LOG_INFO("AssetRepo: SteamIcons 清单 " + std::to_string(m.size())
                           + " 个,本地图片 " + std::to_string(got) + " 张 → " + imageDir());
        }
    }
// ② 创云镜像的类型图标 —— **非 Steam 款的图只能从这里补**:仓库 SteamIcons/ 里 93 张全是 egg-<Steam 款>.jpg,
//    98 款非 Steam egg 一张图都没有。抓下来按 core-<TYPE>.<ext> 存进同一个 images/ 目录,同时按 egg 的
//    **显示名**建 egg 文件 stem → core-<TYPE> 的映射(numeric 文件名如 egg-185 只能靠名字对上)。
//    镜像不可达 / 对不上名字的一律不给图 → 界面继续用首字母色块(不留空白)。
    {
        const HttpResult list = httpGet(kCoreYunTypesUrl, 40);
        if (list.ok) {
            try {
                const nlohmann::json doc = nlohmann::json::parse(list.body);
                const nlohmann::json types = jsonArray(doc, "types");
                std::map<std::string, std::string> iconUrlByType;  // TYPE → icon URL
                std::map<std::string, std::string> fileByType;     // TYPE → core-X.png
                std::vector<std::pair<std::string, std::string>> items;
                for (const auto& t : types) {
                    const std::string type = jsonString(t, "type");
                    const std::string icon = jsonString(t, "icon");
                    if (type.empty() || icon.empty()) {
                        continue;
                    }
                    const auto slash = icon.find_last_of('.');
                    const std::string ext = slash == std::string::npos
                        ? std::string(".png") : icon.substr(slash);
                    if (!isRenderableImageExt(ext)) {
                        // SVG 之类 NSImage 读不了:不抓,免得界面上出现"有文件却渲染不出"的假有图
                        CCGSL_LOG_INFO("AssetRepo: 跳过非位图类型图标 " + type + ext);
                        continue;
                    }
                    const std::string file = "core-" + type + ext;
                    iconUrlByType[type] = icon;
                    fileByType[type] = file;
                    items.emplace_back(file, icon);
                }
                if (!items.empty()) {
                    const int got = fetchImagesConcurrently(items);
                    // egg 显示名 → 类型 → 图标文件
                    std::map<std::string, std::string> byEgg;
                    size_t matched = 0;
                    {
                        std::lock_guard<std::mutex> lock(m_mutex);
                        for (const auto& kv : m_eggs) {
                            try {
                                const nlohmann::json doc = nlohmann::json::parse(kv.second);
                                const std::string name = jsonString(doc, "name");
                                const std::string type = coreYunTypeForName(name);
                                if (type.empty()) {
                                    continue;
                                }
                                const auto fit = fileByType.find(type);
                                if (fit == fileByType.end()) {
                                    continue;
                                }
                                std::string stem = kv.first;
                                const auto dot = stem.find_last_of('.');
                                if (dot != std::string::npos) {
                                    stem = stem.substr(0, dot);
                                }
                                byEgg[stem] = fit->second;
                                ++matched;
                            } catch (...) {
                            }
                        }
                        m_coreIconsByEgg = byEgg;
                    }
                    CCGSL_LOG_INFO("AssetRepo: 创云类型图标 " + std::to_string(items.size())
                                   + " 个(抓到 " + std::to_string(got) + " 张),"
                                   + "对上 " + std::to_string(matched)
                                   + " 款非 Steam egg → " + imageDir());
                }
            } catch (const std::exception& e) {
                CCGSL_LOG_WARNING(std::string("AssetRepo: 创云类型清单解析失败: ") + e.what());
            }
        } else {
            CCGSL_LOG_WARNING("AssetRepo: 创云类型清单不可用(HTTP "
                              + std::to_string(list.code) + "),非 Steam 款继续用占位色块");
        }
    }
    m_iconsFetched = true;
}

/// 最后一条回退路径:目录清单 + 6 路并发逐个 raw 拉 egg(两份整包都不可用时才走)。**平台优先**:先列
/// eggs/<平台>/(平台列表),列不到再列 eggs/。目录清单里混着的 eggs-full-bundle.json 由 isNonEggFile 挡掉。
void CCGSLAssetRepo::fetchEggsLegacy(const std::vector<std::string>& files)
{
    if (files.empty()) {
        CCGSL_LOG_WARNING("AssetRepo: eggs 目录清单为空");
        std::lock_guard<std::mutex> lock(m_mutex);
        m_loading = false;
        m_fetching = false;
        return;
    }
    std::map<std::string, std::string> eggs;
    std::mutex eggsMutex;
    std::atomic<size_t> next{ 0 };
    std::vector<std::thread> workers;
    const int workers_n = std::min<int>(kFetchThreads, static_cast<int>(files.size()));
    for (int t = 0; t < workers_n; ++t) {
        workers.emplace_back([&] {
            for (;;) {
                const size_t i = next.fetch_add(1);
                if (i >= files.size()) {
                    return;
                }
                const std::string& name = files[i];
                const HttpResult r = httpGet(rawUrl(m_legacyDir + "/" + name), 30);
                if (!r.ok || r.body.size() < 16) {
                    continue;
                }
                {
                    std::lock_guard<std::mutex> lock(eggsMutex);
                    eggs[name] = r.body;
                }
                const std::string path = cacheDir() + "/" + safeFileName(name);
                writeFile(path, r.body);
            }
        });
    }
    for (auto& w : workers) {
        w.join();
    }
    CCGSL_LOG_INFO("AssetRepo: 从 " + m_legacyDir + " 逐文件拉到 " + std::to_string(eggs.size())
                   + "/" + std::to_string(files.size()) + " 个 egg");
    bool startedIcons = false;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (!eggs.empty()) {
            pruneCacheTo(eggs);   // 目录清单是权威集合:清掉缓存里已不在清单里的旧 egg
            m_eggs = std::move(eggs);
            m_platformEggs.clear();
            for (const auto& kv : m_eggs) {
                m_platformEggs.insert(kv.first);
            }
            m_platformListFound = m_legacyDir != "eggs";
            m_source = m_legacyDir + "/ 目录清单";
            m_fromCache = false;
            m_cacheAgeSeconds = 0;
            m_loaded = true;
            m_lastFetchOk = 1;
            m_lastError.clear();
            m_lastFetchAt = nowIso8601();
            m_lastFetchMs = steadyNowMs();
            startedIcons = true;
        }
        m_loading = false;
    }
    m_fetching = false;
    if (!startedIcons) {
        return;
    }
    savePlatformMarks();
    // 图标线程必须**在 m_eggs 装好之后**再起:非 Steam 款的图是按 egg 显示名映射的
    // (见 fetchIcons),早于 m_eggs 启动会拿到空表、一个都补不上。
    std::thread([this] { fetchIcons(); }).detach();
    ReadyCallback cb;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        cb = m_readyCb;
    }
    if (cb) {
        std::thread([cb] { cb(); }).detach();
    }
}

void CCGSLAssetRepo::ensureLoaded()
{
    if (m_loaded.load()) {
        return;
    }
    // 本地缓存优先(有就直接就绪,毫秒级);缓存过期就在后台顺手刷新一遍。
    const size_t cached = loadFromCache();
    if (cached > 0) {
        // 图标清单与图片单独抓一次(已存在且非空的文件会跳过,热缓存下只有一次清单请求)。
        // 不抓的话界面拿不到本地图片路径,而且"图标是否抓完"这个状态永远不成立。
        if (!m_iconsFetched.load()) {
            std::thread([this] { fetchIcons(); }).detach();
        }
        if (m_cacheAgeSeconds > kCacheTtlSeconds) {
            std::lock_guard<std::mutex> lock(m_mutex);
            if (!m_loading.exchange(true)) {
                std::thread([this] { fetchFromNetwork(); }).detach();
            }
        }
        return;
    }
    std::lock_guard<std::mutex> lock(m_mutex);
    if (m_loading.exchange(true)) {
        return;   // 别的线程已经在拉
    }
    std::thread([this] { fetchFromNetwork(); }).detach();
}

bool CCGSLAssetRepo::ready() const
{
    return m_loaded.load();
}

void CCGSLAssetRepo::reload()
{
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_loading.exchange(true)) {
            return;
        }
        m_eggs.clear();
        m_fromCache = false;
    }
    m_loaded = false;
    std::thread([this] { fetchFromNetwork(); }).detach();
}

/// 进入 Steam 页时调用:从仓库抓一次,但**不清空现有数据**。返回 true = 真的发起了抓取;false = 被合并
/// (已有一次在飞)或去抖挡掉。
/// 不能直接用 reload():它会先清空 m_eggs 并置 m_loaded=false —— 抓取期间页面变成空列表,抓失败更是
/// **直接把用户的列表清没了**;去抖则保证反复切页不会把仓库打出一串并发请求。
bool CCGSLAssetRepo::refreshAsync()
{
    const long long now = steadyNowMs();
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        // 已经有一次在飞 → 合并掉本次(不并发发请求)
        if (m_fetching.load() || m_loading.load()) {
            return false;
        }
        // 去抖窗口内且上次是成功的 → 不重复抓(短时间反复进页面只发一次)
        if (m_lastFetchOk == 1 && m_lastFetchMs > 0
            && now - m_lastFetchMs < kRefreshDebounceMs) {
            return false;
        }
        if (m_loading.exchange(true)) {
            return false;   // 别的线程刚抢到 —— 合并掉本次
        }
    }
    std::thread([this] { fetchFromNetwork(); }).detach();
    return true;
}

CCGSLAssetRepo::Status CCGSLAssetRepo::status() const
{
    Status s;
    long long lastMs = 0;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        s.ready = m_loaded.load();
        s.fromCache = m_fromCache;
        s.lastFetchOk = m_lastFetchOk;
        s.lastError = m_lastError;
        s.lastFetchAt = m_lastFetchAt;
        s.cacheAgeSeconds = m_cacheAgeSeconds;
        s.eggCount = m_eggs.size();
        s.macEggCount = m_platformEggs.size();
        s.source = m_source;
        s.platformListFound = m_platformListFound;
        lastMs = m_lastFetchMs;
    }
    s.fetching = m_fetching.load() || m_loading.load();
    s.platform = platformDir();
    s.msSinceFetch = lastMs > 0 ? (steadyNowMs() - lastMs) : -1;
    return s;
}

bool CCGSLAssetRepo::isPlatformApplicable(const std::string& fileName) const
{
    std::lock_guard<std::mutex> lock(m_mutex);
    // 平台列表没读到(上游删了 eggs/<平台>/,退回旧扁平结构 / 逐文件回退到 eggs/):
    // **不做平台过滤**,否则会把整个列表清空。这条与"读到了就严格按平台过滤"配套。
    if (!m_platformListFound) {
        return true;
    }
    return m_platformEggs.count(fileName) != 0;
}

void CCGSLAssetRepo::load()
{
    fetchFromNetwork();
}

std::string CCGSLAssetRepo::eggText(const std::string& fileName) const
{
    std::lock_guard<std::mutex> lock(m_mutex);
    const auto it = m_eggs.find(fileName);
    return it == m_eggs.end() ? std::string() : it->second;
}

std::vector<std::string> CCGSLAssetRepo::eggNames() const
{
    std::lock_guard<std::mutex> lock(m_mutex);
    std::vector<std::string> out;
    out.reserve(m_eggs.size());
    for (const auto& kv : m_eggs) {
        out.push_back(kv.first);
    }
    // 显式排序(与桌面端 core/CCGSLAssetRepo.cpp::eggNames 逐字一致):
    // CCGSLSteamEgg::games() 用 stable_sort 决定"同 key 时谁留下",输入顺序必须两端相同。
    std::sort(out.begin(), out.end());
    return out;
}

/// 非 Steam 款的图:egg 文件 stem → 创云类型图标(见 fetchIcons 的映射),有则返回本地路径,没有返回空串。
/// **不猜**:猜出来的 404 只会让界面白跑一趟。
std::string CCGSLAssetRepo::coreIconLocalPath(const std::string& eggStem) const
{
    if (eggStem.empty()) {
        return std::string();
    }
    std::string file;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        const auto it = m_coreIconsByEgg.find(eggStem);
        if (it == m_coreIconsByEgg.end()) {
            return std::string();
        }
        file = it->second;
    }
    const std::string path = imageDir() + "/" + safeFileName(file);
    return fileLooksLikeImage(path) ? path : std::string();
}

std::string CCGSLAssetRepo::iconUrl(const std::vector<std::string>& candidates) const
{
    std::lock_guard<std::mutex> lock(m_mutex);
    for (const auto& c : candidates) {
        const auto it = m_icons.find(c);
        if (it != m_icons.end()) {
            return it->second;
        }
    }
    return std::string();
}

std::string CCGSLAssetRepo::guessIconUrl(const std::string& key) const
{
    if (key.empty()) {
        return std::string();
    }
// 命名规则(与 Windows 端 CCGSLAssetRepo.cpp 一致):文件 = SteamIcons/egg-<stem>.jpg;
// egg 款的 key 已经是文件名 stem(egg-102)直接用,内置款的 key 是内置 key(valheim)→ 补 egg- 前缀。
    const std::string stem = key.rfind("egg-", 0) == 0 ? key : ("egg-" + key);
    std::lock_guard<std::mutex> lock(m_mutex);
    for (const std::string& ext : { std::string(".jpg"), std::string(".png") }) {
        const auto it = m_icons.find(stem + ext);
        if (it != m_icons.end()) {
            return it->second;
        }
    }
// **与桌面端逐字一致的"不猜"规则**:清单已经拉到、里面就是没有这个 key → 返回空串(界面走首字母色块),
// 而不是编一个必定 404 的地址;清单为空(API 被限流/拉取失败)时才按命名规则猜。
    if (!m_icons.empty()) {
        return std::string();
    }
    return rawUrl("SteamIcons/" + stem + ".jpg");
}

std::string CCGSLAssetRepo::iconLocalPath(const std::string& fileName) const
{
    if (fileName.empty()) {
        return std::string();
    }
    const std::string path = imageDir() + "/" + safeFileName(fileName);
    return fileLooksLikeImage(path) ? path : std::string();
}

std::string CCGSLAssetRepo::iconLocalOrRemote(const std::string& key) const
{
    if (key.empty()) {
        return std::string();
    }
    // 规则:文件 = SteamIcons/egg-<key>.jpg;key 已经以 egg- 开头时不再重复加前缀。
    const std::string stem = key.rfind("egg-", 0) == 0 ? key : ("egg-" + key);
    for (const std::string& ext : { std::string(".jpg"), std::string(".png") }) {
        if (const std::string local = iconLocalPath(stem + ext); !local.empty()) {
            return local;
        }
    }
    // ② 非 Steam 款:仓库里没有它的头图,但创云镜像有对应 MC 服务端核心的图标
    //    (由 fetchIcons 抓进同一个 images 目录并按 egg 显示名建好映射)。
    if (const std::string core = coreIconLocalPath(stem); !core.empty()) {
        return core;
    }
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        for (const std::string& ext : { std::string(".jpg"), std::string(".png") }) {
            const auto it = m_icons.find(stem + ext);
            if (it != m_icons.end()) {
                return it->second;
            }
        }
        if (!m_icons.empty()) {
            return std::string();   // 与 guessIconUrl 同一条"不猜"规则
        }
    }
    return rawUrl("SteamIcons/" + stem + ".jpg");
}

std::vector<std::string> CCGSLAssetRepo::iconNames() const
{
    std::lock_guard<std::mutex> lock(m_mutex);
    std::vector<std::string> out;
    out.reserve(m_icons.size());
    for (const auto& kv : m_icons) {
        out.push_back(kv.first);
    }
    return out;
}

}  // namespace ccgsl
