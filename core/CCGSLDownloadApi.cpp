#include "pch.h"
#include "CCGSLDownloadApi.h"

#include "CCGSLHttpMethod.h"
#include "CCGSLSyncHttp.h"

#include "CCGSLCommon.h"
#include "CCGSLJsonSafe.h"
#include "CCGSLLogger.h"
#include "CCGSLProbe.h"
#include "CCGSLQuiltDistributionPolicy.h"
#include "CCGSLThreading.h"
#include "CCGSLVersion.h"

#include <algorithm>
#include <array>
#include <map>
#include <optional>
#include <regex>
#include <thread>

#if defined(_WIN32)
#if defined(_WIN32)
#if defined(_WIN32)
#if defined(_WIN32)
#include <winrt/Windows.Storage.Streams.h>
#endif
#endif
#endif
#endif

namespace ccgsl {

namespace {

constexpr auto kUserAgent = L"Mozilla/5.0 CCGSL/1.0";

// 分页硬上限(单一常量:创云/FastMirror 两条分页链共用)。镜像返回的
// count 可能缺失、为 null 或与 builds 长度不一致 —— 实测某镜像在
// count=null 时每次返回少量条目且 offset 持续增长,分页永不收敛:
// 无限请求 + offset 无上限增长(整机被网络/内存拖垮)。上限内正常收敛,
// 超限按「已取到的部分」返回。
constexpr size_t kMaxPaginationPages = 200;
constexpr size_t kMaxPaginationItems = 5000;


std::wstring fastMirrorBase() { return L"https://download.fastmirror.net/api/v3"; }
std::wstring mcsSyncBase() { return L"https://sync-api.mcsl.com.cn/core"; }
std::wstring polarsBase() { return L"https://mirror.polars.cc/api/query/minecraft/core"; }
std::wstring coreyunBase()
{
    // 仅无头自测(--dev-coreapi)使用:把镜像 API 指向本地端点,以便在
    // 断网机器上稳定复现「空体/垃圾体/截断体/5xx」等异常响应路径。
    // 生产运行不设置该环境变量,行为与硬编码地址完全一致。
    wchar_t buf[512] = {};
    const DWORD n = GetEnvironmentVariableW(L"CCGSL_TEST_API_BASE", buf, 512);
    if (n > 0 && n < 512) {
        std::wstring base = buf;
        while (!base.empty() && (base.back() == L'/' || base.back() == L' ')) {
            base.pop_back();
        }
        if (!base.empty()) {
            return base;
        }
    }
    return L"https://www.coremirrors.com/api/v1";
}


// 版本比较统一实现见 core/CCGSLVersion.h(支持 v 前缀/_ 分隔语义);所有排序必须用它。

void sortVersionsDesc(json& versions)
{
    if (!versions.is_array()) {
        return;
    }
    std::vector<std::string> vs;
    for (const auto& v : versions) {
        if (v.is_string()) {
            vs.push_back(v.get<std::string>());
        }
    }
    std::stable_sort(vs.begin(), vs.end(), [](const std::string& a, const std::string& b) {
        return ccgsl::versionGreater(a, b);
    });
    versions = json::array();
    for (const auto& s : vs) {
        versions.push_back(s);
    }
}

// 请求异常 → 可展示原因(单一实现):以前统一返回 "unknown",用户在网络
// 故障时只能看到「加载失败: unknown」,无法判断是 DNS/超时/证书还是解析失败。
// 绝不能抛:本函数本身运行在 catch 体内,再抛一次就是「双重故障」——
// 异常逃出后台线程 → 进程被终结(已实测到 0xE06D7363)。
#if !defined(_WIN32)
// [macOS] 非 Windows 平台:按标准异常分类描述(macOS 分支不经过 winrt)
std::string describeRequestExceptionMac()
{
    try {
        throw;
    } catch (const std::exception& e) {
        return std::string("请求异常: ") + sanitizeUtf8(e.what());
    } catch (...) {
        return "请求异常(未知)";
    }
}
#endif

std::string describeRequestException()
{
#if !defined(_WIN32)
    // [macOS] 交给平台实现(见上方 describeRequestExceptionMac)
    return describeRequestExceptionMac();
#else
    try {
        throw;
    } catch (const winrt::hresult_error& e) {
        std::string msg;
        try {
            msg = sanitizeUtf8(wideToUtf8(e.message().c_str()));
        } catch (...) {
            msg.clear();
        }
        char buf[16];
        snprintf(buf, sizeof(buf), "%08X", static_cast<unsigned>(e.code()));
        return std::string("HRESULT 0x") + buf + (msg.empty() ? "" : (": " + msg));
    } catch (const std::exception& e) {
        try {
            return sanitizeUtf8(e.what());
        } catch (...) {
            return "异常(原因不可读)";
        }
    } catch (...) {
        return "未知异常";
    }
#endif  // _WIN32
}

// 字节序列是否为合法 UTF-8(与 nlohmann::detail::is_valid_utf8 同判定)。
bool isUtf8(const std::string& s)
{
    const auto* p = reinterpret_cast<const unsigned char*>(s.data());
    size_t i = 0;
    while (i < s.size()) {
        const unsigned char c = p[i];
        size_t need = 0;
        if (c < 0x80) {
            need = 0;
        } else if ((c & 0xE0) == 0xC0) {
            need = 1;
        } else if ((c & 0xF0) == 0xE0) {
            need = 2;
        } else if ((c & 0xF8) == 0xF0) {
            need = 3;
        } else {
            return false;
        }
        if (i + need >= s.size()) {
            return false;
        }
        for (size_t j = 1; j <= need; ++j) {
            if ((p[i + j] & 0xC0) != 0x80) {
                return false;
            }
        }
        i += need + 1;
    }
    return true;
}

// 读取字节流并转成可用文本(单一实现)。绝不使用 ReadAsStringAsync():它按
// Content-Type 声明把响应体转成 HSTRING,遇到非 UTF-8 字节(第三方镜像返回
// GBK/乱码,或声明 utf-8 却发了 GBK)直接抛 E_INVALID_CHARS(0x80070459),
// 这属于「服务端数据问题」,不该让整次获取失败——实测该路径此前会在报错
// 路径二次抛出,异常逃出后台线程并终结进程(veh-last: 0xE06D7363)。
#if defined(_WIN32)
std::string readResponseText(const winrt::Windows::Web::Http::HttpResponseMessage& response)
{
    using namespace winrt::Windows::Storage::Streams;
    std::string raw;
    try {
        auto stream = response.Content().ReadAsInputStreamAsync().get();
        Buffer buffer(64 * 1024);
        for (;;) {
            const auto read =
                stream.ReadAsync(buffer, buffer.Capacity(), InputStreamOptions::None).get();
            if (read.Length() == 0) {
                break;
            }
            raw.append(reinterpret_cast<const char*>(read.data()), read.Length());
            if (raw.size() > 8u * 1024u * 1024u) {
                break; // 防御:镜像异常大回包不做无上限累积
            }
        }
    } catch (...) {
        raw.clear();
    }
    if (raw.empty()) {
        return std::string();
    }
    if (isUtf8(raw)) {
        return raw; // 常规路径:原样使用(不做任何替换,避免改动正常数据)
    }
    // 非 UTF-8(第三方镜像 GBK 回包):先按系统 ANSI 解码,失败再用消毒后的
    // 字节(替换为 U+FFFD)。永不抛异常——「能拿到多少就是多少」。
    if (const int need = MultiByteToWideChar(CP_ACP, 0, raw.data(),
                                             static_cast<int>(raw.size()), nullptr, 0);
        need > 0) {
        std::wstring wide(static_cast<size_t>(need), L'\0');
        MultiByteToWideChar(CP_ACP, 0, raw.data(), static_cast<int>(raw.size()), wide.data(),
                            need);
        const std::string alt = wideToUtf8(wide);
        if (!alt.empty() && isUtf8(alt)) {
            return alt;
        }
    }
    return sanitizeUtf8(raw);
}
#endif  // _WIN32(readResponseText)

// 单一请求核心(六个公开请求方法共用):构建客户端 → 附加头 →
// 发送(GET 或 JSON POST)→ 状态码校验 → 读响应体 → 解析 JSON。
// 失败返回 {"__error": message},调用方按 __error 区分成功与否;
// User-Agent、application/json 编码与错误处理策略统一在此处。
#if defined(_WIN32)
using CcgslHttpMethod = winrt::Windows::Web::Http::HttpMethod;
#else
// [macOS] 平台中立的方法标记(见 core/CCGSLHttpMethod.h)
using CcgslHttpMethod = ccgsl::HttpMethodKind;
#endif

json requestJson(
    const CcgslHttpMethod& method,
    const std::wstring& url,
    const std::vector<std::pair<std::wstring, std::wstring>>& headers,
    const std::optional<std::wstring>& bodyContent)
{
#if !defined(_WIN32)
    // [macOS] libcurl 实现(经 syncHttpRequest)。语义与 Windows 分支一致:
    // 成功返回解析后的 JSON;任何失败返回 {"__error": 原因},绝不抛异常。
    try {
        const std::string body = bodyContent.has_value() ? wideToUtf8(*bodyContent) : std::string();
        std::string extraHeader;
        for (const auto& h : headers) {
            extraHeader += wideToUtf8(h.first) + ": " + wideToUtf8(h.second) + "\r\n";
        }
        const std::string text = ccgsl::syncHttpRequest(
            method == CCGSL_HTTP_METHOD_POST ? L"POST" : L"GET", url, body,
            bodyContent.has_value() ? L"application/json" : L"", 30, kUserAgent);
        if (text.empty()) {
            return json{{"__error", "请求失败或响应为空(网络/超时/服务端无内容)"}};
        }
        try {
            return json::parse(text);
        } catch (const std::exception& e) {
            return json{{"__error", std::string("响应不是合法 JSON: ") + sanitizeUtf8(e.what())}};
        } catch (...) {
            return json{{"__error", "响应不是合法 JSON(未知解析异常)"}};
        }
    } catch (...) {
        return json{{"__error", "请求异常(未知)"}};
    }
#else
    try {
        winrt::Windows::Web::Http::HttpClient client;
        client.DefaultRequestHeaders().UserAgent().TryParseAdd(kUserAgent);
        for (const auto& h : headers) {
            client.DefaultRequestHeaders().TryAppendWithoutValidation(h.first, h.second);
        }
        winrt::Windows::Foundation::Uri uri(url);
        winrt::Windows::Web::Http::HttpResponseMessage response{ nullptr };
        if (bodyContent.has_value()) {
            winrt::Windows::Web::Http::HttpStringContent content(
                *bodyContent, winrt::Windows::Storage::Streams::UnicodeEncoding::Utf8,
                L"application/json");
            response = client.PostAsync(uri, content).get();
        } else {
            response = client.GetAsync(uri).get();
        }
        if (!response.IsSuccessStatusCode()) {
            return json{{"__error",
                         "HTTP " + std::to_string(static_cast<int>(response.StatusCode()))}};
        }
        // 读体 → 解析:每一层失败都返回 {__error},任何路径都不抛异常
        // (后台线程上的未捕获异常 = 进程终止)。
        const std::string text = readResponseText(response);
        if (text.empty()) {
            // 空响应体 / 编码完全不可用:镜像重启、网关空回包、GBK 乱码的
            // 真实形态,必须明确报错而不是静默当成「0 个构建」。
            return json{{"__error", "响应为空(服务端未返回内容或编码无法转换)"}};
        }
        try {
            return json::parse(text);
        } catch (const std::exception& e) {
            // 解析失败原因里可能带响应片段(第三方 GBK 字节):统一消毒,
            // 避免非法 UTF-8 进入 GUI/日志/JSON 序列化。
            return json{{"__error", std::string("响应不是合法 JSON: ")
                                        + sanitizeUtf8(e.what())}};
        } catch (...) {
            return json{{"__error", "响应不是合法 JSON(未知解析异常)"}};
        }
    } catch (...) {
        return json{{"__error", describeRequestException()}};
    }
#endif
}

} // namespace

CCGSLDownloadApi& CCGSLDownloadApi::instance()
{
    static CCGSLDownloadApi api;
    return api;
}

void CCGSLDownloadApi::runAsync(std::function<void()> fn)
{
    // Total: a throw in a detached thread would std::terminate the app.
    runDetached([this, fn = std::move(fn)]() {
#if defined(_WIN32)
        // [macOS] COM/WinRT 公寓初始化是 Windows 专有概念;
        // macOS 侧走 libcurl,不需要(也不该)初始化任何公寓。
        winrt::init_apartment(winrt::apartment_type::multi_threaded);
#endif
        try {
            fn();
        } catch (const std::exception& e) {
            if (m_errorCb) {
                m_errorCb("api", e.what());
            }
        } catch (...) {
            if (m_errorCb) {
                m_errorCb("api", "unknown");
            }
        }
    });
}

void CCGSLDownloadApi::getJson(const std::wstring& url, const std::string& api,
                               std::function<void(const json&)> onDone)
{
    runAsync([this, url, api, onDone = std::move(onDone)]() {
        // 取证埋点:测单次 HTTP 请求的真实耗时与线程 id。必须放在 runAsync 的
        // lambda 内部——getJson 本身只是派发到工作线程后立刻返回,在外面测等于
        // 什么都没测。高频点只在离开时记一行(超过阈值才打 [SLOW])。
        ProbeScope probeGetJson("downloadapi getJson(单次 HTTP 请求)", true);
        const json r = requestJson(CCGSL_HTTP_METHOD_GET, url, {},
                                   std::nullopt);
        if (r.contains("__error")) {
            const std::string msg = jsonString(r, "__error");
            CCGSL_LOG_WARNING("downloadapi: " + api + " " + msg + " url=" + wideToUtf8(url));
            if (m_errorCb) {
                m_errorCb(api, msg);
            }
            return;
        }
        onDone(r);
    });
}

void CCGSLDownloadApi::postJson(const std::wstring& url, const json& body, const std::string& api,
                                std::function<void(const json&)> onDone)
{
    runAsync([this, url, body, api, onDone = std::move(onDone)]() {
        const json r = requestJson(CCGSL_HTTP_METHOD_POST, url, {},
                                   utf8ToWide(body.dump()));
        if (r.contains("__error")) {
            if (m_errorCb) {
                m_errorCb(api, jsonString(r, "__error"));
            }
            return;
        }
        onDone(r);
    });
}

void CCGSLDownloadApi::fetchFastMirrorCores()
{
    // 取证埋点:另一条镜像源的"核心列表"拉取(同上,真正的网络在 getJson 内)。
    ProbeScope probeFetchFastCores("downloadapi fetchFastMirrorCores(镜像源核心列表)");
    getJson(fastMirrorBase(), "FastMirror", [this](const json& v) {
        json cores = json::array();
        if (v.is_object() && v.value("success", false)) {
            const json& data = v["data"];
            if (data.is_array()) {
                for (const auto& e : data) {
                    if (e.is_object()) {
                        json core = e;
                        if (core.contains("mc_versions") && core["mc_versions"].is_array()) {
                            sortVersionsDesc(core["mc_versions"]);
                        }
                        cores.push_back(core);
                    }
                }
            }
        }
        if (m_fmCoresCb) {
            m_fmCoresCb(cores);
        }
    });
}

void CCGSLDownloadApi::fetchFastMirrorBuilds(const std::string& name, const std::string& mcVersion)
{
    // GET /api/v3/{name}/{version}?offset=0&limit=25
    // → { success, data: { builds: [...], offset, limit, count } }
    // 与创云镜像同一分页契约:按 offset 逐页拉全量(count 缺失以空页收尾)。
    // next 存入 state 自持(首个调用返回后链条不断),完成后置空打破环。
    struct State {
        std::vector<json> builds;
        size_t total = 0;
        size_t offset = 0;
        size_t pages = 0; // 分页硬上限计数(镜像 count 不可信)
        std::shared_ptr<std::function<void()>> next;
    };
    const auto state = std::make_shared<State>();
    const std::wstring base = fastMirrorBase() + L"/" + utf8ToWide(name) + L"/" + utf8ToWide(mcVersion);
    state->next = std::make_shared<std::function<void()>>();
    *state->next = [this, name, mcVersion, state, base]() {
        if (++state->pages > kMaxPaginationPages || state->builds.size() >= kMaxPaginationItems) {
            CCGSL_LOG_WARNING("FastMirror 分页超过上限,按已取到的部分返回: pages="
                              + std::to_string(state->pages) + " items="
                              + std::to_string(state->builds.size()));
            state->next.reset();
            json out = json::array();
            for (const auto& b : state->builds) {
                out.push_back(b);
            }
            if (m_fmBuildsCb) {
                m_fmBuildsCb(name, mcVersion, out);
            }
            return;
        }
        const std::wstring url = base + L"?offset=" + std::to_wstring(state->offset)
                                 + L"&limit=25";
        getJson(url, "FastMirror", [this, name, mcVersion, state, base](const json& v) {
            size_t pageCount = 0;
            if (v.is_object() && v.value("success", false) && v["data"].is_object()) {
                if (v["data"].contains("count") && v["data"]["count"].is_number_integer()) {
                    state->total = static_cast<size_t>(v["data"]["count"].get<long long>());
                }
                if (v["data"].contains("builds") && v["data"]["builds"].is_array()) {
                    for (const auto& b : v["data"]["builds"]) {
                        state->builds.push_back(b);
                    }
                    pageCount = v["data"]["builds"].size();
                }
            }
            state->offset += pageCount;
            if (pageCount > 0 && (state->total == 0 || state->offset < state->total)) {
                (*state->next)(); // 下一页
                return;
            }
            state->next.reset();
            json out = json::array();
            for (const auto& b : state->builds) {
                out.push_back(b);
            }
            if (m_fmBuildsCb) {
                m_fmBuildsCb(name, mcVersion, out);
            }
        });
    };
    (*state->next)();
}

void CCGSLDownloadApi::fetchCoreyunCores()
{
    // 取证埋点:镜像源"核心列表"拉取的发起耗时(真正的网络在工作线程,
    // 见 getJson 内的埋点;这里记的是 UI 侧调用链的耗时与线程)。
    ProbeScope probeFetchCores("downloadapi fetchCoreyunCores(镜像源核心列表)");
    // GET /api/v1/types → { count, types: [ {type, name, description, ...} ] }
    getJson(coreyunBase() + L"/types", "CoreYun", [this](const json& v) {
        json cores = json::array();
        if (v.is_object() && v.contains("types") && v["types"].is_array()) {
            for (const auto& e : v["types"]) {
                if (!e.is_object() || jsonString(e, "name").empty()) {
                    continue;
                }
                json core{
                    {"name", jsonString(e, "name")},
                    {"type", jsonString(e, "type")},
                    {"description", jsonString(e, "description")},
                    {"homepage", jsonString(e, "homepage")},
                    {"icon", jsonString(e, "icon")},
                    // **版本归属判据**(创云 2026-09 更新后新增的字段):
                    // `category` 是中文分类、`category_en` 是同一分类的英文名,
                    // 取值只有 插件/模组/混合/基岩/其他(Plugins/Mods/Hybrid/Bedrock/Other)。
                    // **只有 `基岩`/`Bedrock` 是基岩版**,其余四类都是 Java 版 ——
                    // 下载中心据此只列 Java 核心(判据在 App 侧的 coreEditionOf)。
                    // 别拿 `categories` 数组判:那是上游的插件/模组标签,与版本归属无关
                    // (线上实测 ENDSTONE 是 ["plugins"]、LEVILAMINA 是 ["modded"],
                    //  与 Java 核心逐字相同 —— 用错字段会把两个基岩版核心放进下载中心)。
                    {"category", jsonString(e, "category")},
                    {"category_en", jsonString(e, "category_en")},
                    {"deprecated", e.value("deprecated", false)},
                };
                cores.push_back(core);
            }
        }
        if (m_cyCoresCb) {
            m_cyCoresCb(cores);
        }
    });
}

void CCGSLDownloadApi::fetchCoreyunVersions(const std::string& type)
{
    // GET /api/v1/types/{type}/versions → { game_versions: [...] }
    getJson(coreyunBase() + L"/types/" + utf8ToWide(type) + L"/versions", "CoreYun",
            [this, type](const json& v) {
        json versions = json::array();
        if (v.is_object() && v.contains("game_versions") && v["game_versions"].is_array()) {
            versions = v["game_versions"];
            sortVersionsDesc(versions);
        }
        if (m_cyVersionsCb) {
            m_cyVersionsCb(type, versions);
        }
    });
}

void CCGSLDownloadApi::fetchCoreyunBuilds(const std::string& type, const std::string& mcVersion)
{
    // GET /api/v1/types/{type}/versions/{game}?limit=25&offset=0
    // → { builds: [ {build, folder, files:[{file, size, url}]} ], count, offset, limit }
    // 构建列表分页(单页 25,部分版本 200+ 构建):按 offset 逐页拉全量,
    // 各页顺序即新→旧,合并后保持原顺序。count 缺失时以空页收尾。
    // 注意:next 存入 state 自持(首个调用返回后链条不断),完成后置空打破环。
    struct State {
        std::vector<json> builds;
        size_t total = 0;
        size_t offset = 0;
        size_t pages = 0; // 分页硬上限计数(镜像 count 不可信)
        std::shared_ptr<std::function<void()>> next;
    };
    const auto state = std::make_shared<State>();
    const std::wstring base = coreyunBase() + L"/types/" + utf8ToWide(type)
                              + L"/versions/" + utf8ToWide(mcVersion);
    state->next = std::make_shared<std::function<void()>>();
    *state->next = [this, type, mcVersion, state, base]() {
        if (++state->pages > kMaxPaginationPages || state->builds.size() >= kMaxPaginationItems) {
            CCGSL_LOG_WARNING("coreyun 分页超过上限,按已取到的部分返回: pages="
                              + std::to_string(state->pages) + " items="
                              + std::to_string(state->builds.size()));
            state->next.reset();
            json out = json::array();
            for (const auto& b : state->builds) {
                out.push_back(b);
            }
            if (m_cyBuildsCb) {
                m_cyBuildsCb(type, mcVersion, out);
            }
            return;
        }
        const std::wstring url = base + L"?offset=" + std::to_wstring(state->offset)
                                 + L"&limit=25";
        CCGSL_LOG_INFO("coreyun builds fetch: " + wideToUtf8(url));
        getJson(url, "CoreYun", [this, type, mcVersion, state, base](const json& v) {
            size_t pageCount = 0;
            if (v.is_object()) {
                if (v.contains("count") && v["count"].is_number_integer()) {
                    state->total = static_cast<size_t>(v["count"].get<long long>());
                }
                if (v.contains("builds") && v["builds"].is_array()) {
                    for (const auto& b : v["builds"]) {
                        if (!b.is_object()) {
                            continue;
                        }
                        const json files = b.value("files", json::array());
                        if (!files.is_array() || files.empty() || !files[0].is_object()) {
                            continue;
                        }
                        const std::string label = jsonString(b, "build").empty()
                            ? jsonString(b, "folder") : jsonString(b, "build");
                        if (toLower(type) == "quilt") {
                            if (!quilt::version(mcVersion) || !quilt::version(label)) {
                                continue;
                            }
                            const auto pinned = quilt::selectArtifacts(
                                {true, mcVersion, label}, json::array({b}));
                            if (pinned.ok) {
                                state->builds.push_back(json{
                                    {"core_version", label}, {"name", label},
                                    {"file", pinned.distribution.name}, {"url", pinned.distribution.url},
                                    {"size", pinned.distribution.bytes}});
                            }
                            continue;
                        }
                        json build{
                            {"core_version", label},
                            {"name", jsonString(b, "build")},
                            {"file", jsonString(files[0], "file")},
                            {"url", jsonString(files[0], "url")},
                            {"size", ccgsl::jget(files[0], "size", static_cast<long long>(0))},
                        };
                        if (jsonString(build, "url").empty()) {
                            continue;
                        }
                        state->builds.push_back(build);
                    }
                    pageCount = v["builds"].size();
                }
            }
            state->offset += pageCount;
            if (pageCount > 0 && (state->total == 0 || state->offset < state->total)) {
                (*state->next)(); // 下一页
                return;
            }
            state->next.reset();
            json out = json::array();
            for (const auto& b : state->builds) {
                out.push_back(b);
            }
            CCGSL_LOG_INFO("coreyun builds response: " + std::to_string(out.size()));
            if (m_cyBuildsCb) {
                m_cyBuildsCb(type, mcVersion, out);
            }
        });
    };
    (*state->next)();
}

void CCGSLDownloadApi::fetchMcsSyncCores()
{
    getJson(mcsSyncBase(), "MCSLSync", [this](const json& v) {
        json cores = json::array();
        if (v.is_object() && v.value("code", 0) == 200 && v["data"].is_array()) {
            cores = v["data"];
        }
        if (m_msCoresCb) {
            m_msCoresCb(cores);
        }
    });
}

void CCGSLDownloadApi::fetchMcsSyncVersions(const std::string& coreType)
{
    getJson(mcsSyncBase() + L"/" + utf8ToWide(coreType), "MCSLSync", [this, coreType](const json& v) {
        json versions = json::array();
        if (v.is_object() && v.contains("versions") && v["versions"].is_array()) {
            versions = v["versions"];
            sortVersionsDesc(versions);
        }
        if (m_msVersionsCb) {
            m_msVersionsCb(coreType, versions);
        }
    });
}

void CCGSLDownloadApi::fetchMcsSyncBuilds(const std::string& coreType, const std::string& mcVersion)
{
    getJson(mcsSyncBase() + L"/" + utf8ToWide(coreType) + L"/" + utf8ToWide(mcVersion), "MCSLSync",
            [this, coreType, mcVersion](const json& v) {
        json builds = json::array();
        if (v.is_object() && v.contains("builds") && v["builds"].is_array()) {
            builds = v["builds"];
        }
        if (m_msBuildsCb) {
            m_msBuildsCb(coreType, mcVersion, builds);
        }
    });
}

void CCGSLDownloadApi::fetchMcsSyncBuildDetails(const std::string& coreType, const std::string& mcVersion,
                                                const std::string& build)
{
    getJson(mcsSyncBase() + L"/" + utf8ToWide(coreType) + L"/" + utf8ToWide(mcVersion)
                + L"/" + utf8ToWide(build),
            "MCSLSync", [this, coreType, mcVersion, build](const json& v) {
        std::string downloadUrl;
        if (v.is_object()) {
            if (v.contains("build") && v["build"].is_object()) {
                downloadUrl = v["build"].value("download_url", "");
            }
            if (downloadUrl.empty()) {
                downloadUrl = v.value("download_url", "");
            }
        }
        if (m_msDetailCb) {
            m_msDetailCb(coreType, mcVersion, build, downloadUrl);
        }
    });
}

void CCGSLDownloadApi::fetchPolarsCores()
{
    getJson(polarsBase(), "Polars", [this](const json& v) {
        json cores = json::array();
        if (v.is_array()) {
            for (const auto& e : v) {
                if (e.is_object()) {
                    cores.push_back(e);
                }
            }
        }
        if (m_polarsCoresCb) {
            m_polarsCoresCb(cores);
        }
    });
}

void CCGSLDownloadApi::fetchPolarsVersions(const std::string& coreType)
{
    getJson(polarsBase() + L"/" + utf8ToWide(coreType), "Polars", [this, coreType](const json& v) {
        json versions = json::array();
        if (v.is_array()) {
            for (const auto& e : v) {
                if (e.is_object()) {
                    versions.push_back(e);
                }
            }
        }
        if (m_polarsVersionsCb) {
            m_polarsVersionsCb(coreType, versions);
        }
    });
}

void CCGSLDownloadApi::fetchAlistDir(const std::string& source, const std::string& path)
{
    std::wstring endpoint;
    std::string prefix;
    if (source == "rainyun") {
        endpoint = L"https://mirrors.rainyun.com";
        prefix = "/服务端合集";
    } else if (source == "java") {
        endpoint = L"https://drive.mcsl.com.cn";
        prefix = "/Java-Mirror";
    } else {
        if (m_errorCb) {
            m_errorCb(source, "未知下载源");
        }
        return;
    }

    json body = {
        {"path", prefix + path},
        {"password", ""},
        {"page", 1},
        {"per_page", 0},
        {"refresh", false},
    };
    postJson(endpoint + L"/api/fs/list", body, source, [this, source, path](const json& v) {
        json entries = json::array();
        if (v.is_object() && v.contains("data") && v["data"].is_object()
            && v["data"].contains("content") && v["data"]["content"].is_array()) {
            entries = v["data"]["content"];
        }
        if (m_alistCb) {
            m_alistCb(source, path, entries);
        }
    });
}

void CCGSLDownloadApi::fetchJson(const std::wstring& url, std::function<void(const json&)> onDone)
{
    runAsync([url, onDone = std::move(onDone)]() {
        onDone(requestJson(CCGSL_HTTP_METHOD_GET, url, {}, std::nullopt));
    });
}

void CCGSLDownloadApi::fetchJsonHeaders(
    const std::wstring& url, const std::vector<std::pair<std::wstring, std::wstring>>& headers,
    std::function<void(const json&)> onDone)
{
    runAsync([url, headers, onDone = std::move(onDone)]() {
        onDone(requestJson(CCGSL_HTTP_METHOD_GET, url, headers,
                           std::nullopt));
    });
}

void CCGSLDownloadApi::postJsonEmpty(const std::wstring& url, std::function<void(const json&)> onDone)
{
    runAsync([url, onDone = std::move(onDone)]() {
        onDone(requestJson(CCGSL_HTTP_METHOD_POST, url, {},
                           std::wstring(L"")));
    });
}

void CCGSLDownloadApi::postJsonBody(const std::wstring& url, const json& body,
                                    std::function<void(const json&)> onDone)
{
    runAsync([url, body, onDone = std::move(onDone)]() {
        onDone(requestJson(CCGSL_HTTP_METHOD_POST, url, {},
                           utf8ToWide(body.dump())));
    });
}

} // namespace ccgsl
