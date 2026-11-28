#include "pch.h"
#include "CCGSLAssetRepo.h"

#include "CCGSLCommon.h"
#include "CCGSLLogger.h"

#include "nlohmann/json.hpp"

#include <algorithm>
#include <chrono>
#include <functional>
#include <thread>

namespace ccgsl {

using json = nlohmann::json;

namespace {
constexpr auto kRawBase = "https://gitee.com/shanghai-xinchuang-and-network/ccgsl-egg/raw/master/";
constexpr auto kApiContents = "https://gitee.com/api/v5/repos/shanghai-xinchuang-and-network/ccgsl-egg/contents/";
constexpr int64_t kRetryMs = 60000;

using GetTextFn = std::function<std::string(const std::string&)>;
using ListDirFn = std::function<std::vector<std::string>(const std::string&)>;

// 拉取 egg 内容:优先整包 eggs-full-bundle.json(一个请求含全部 egg JSON);
// 整包被平台内容审查(451)拦截时回退目录清单逐个拉取,缺失游戏由
// builtinGames 按 AppID 兜底。
std::map<std::string, std::string> loadEggs(const GetTextFn& getText, const ListDirFn& listDir)
{
    std::map<std::string, std::string> eggMap;
    static const std::vector<std::string> kBundleParts = {
        "eggs-full-bundle.json",
    };
    for (const auto& part : kBundleParts) {
        try {
            const std::string utf8 = getText(CCGSLAssetRepo::rawUrl("eggs/" + part));
            const json root = json::parse(utf8);
            if (root.is_object() && root.contains("files") && root["files"].is_object()) {
                for (auto it = root["files"].begin(); it != root["files"].end(); ++it) {
                    eggMap[it.key()] = it.value().dump();
                }
            }
        } catch (...) {
        }
    }
    if (eggMap.size() < 100) {
        for (const auto& n : listDir("eggs")) {
            if (eggMap.count(n)) {
                continue;
            }
            try {
                const std::string utf8 = getText(CCGSLAssetRepo::rawUrl("eggs/" + n));
                if (!utf8.empty()) {
                    eggMap[n] = utf8;
                }
            } catch (...) {
            }
        }
    }
    return eggMap;
}

// 拉取图标清单:优先 raw 清单文件(API 目录接口会被限流/403);
// 失败回退 API 目录清单。两者都失败时 iconUrl 调用方走
// guessIconUrl 命名规则猜测。
std::map<std::string, std::string> loadIcons(const GetTextFn& getText, const ListDirFn& listDir)
{
    std::map<std::string, std::string> iconMap;
    try {
        std::string utf8 = getText(CCGSLAssetRepo::rawUrl("SteamIcons-list.json"));
        // 容错:去掉可能的 UTF-8 BOM(nlohmann 不识别 BOM)。
        if (utf8.size() >= 3 && static_cast<unsigned char>(utf8[0]) == 0xEF
            && static_cast<unsigned char>(utf8[1]) == 0xBB
            && static_cast<unsigned char>(utf8[2]) == 0xBF) {
            utf8.erase(0, 3);
        }
        const json root = json::parse(utf8);
        if (root.is_object() && root.contains("icons") && root["icons"].is_array()) {
            for (const auto& e : root["icons"]) {
                if (e.is_string()) {
                    const std::string n = e.get<std::string>();
                    if (!n.empty()) {
                        iconMap[n] = CCGSLAssetRepo::rawUrl("SteamIcons/" + n);
                    }
                }
            }
        }
    } catch (...) {
    }
    if (iconMap.empty()) {
        for (const auto& n : listDir("SteamIcons")) {
            iconMap[n] = CCGSLAssetRepo::rawUrl("SteamIcons/" + n);
        }
    }
    return iconMap;
}

} // namespace

std::string CCGSLAssetRepo::rawBase()
{
    return kRawBase;
}

std::string CCGSLAssetRepo::rawUrl(const std::string& path)
{
    return std::string(kRawBase) + path;
}

std::string CCGSLAssetRepo::apiContentsUrl(const std::string& dir)
{
    return std::string(kApiContents) + dir;
}

CCGSLAssetRepo& CCGSLAssetRepo::instance()
{
    static CCGSLAssetRepo repo;
    return repo;
}

void CCGSLAssetRepo::ensureLoaded()
{
    if (m_loaded.load() || m_loading.load()) {
        return;
    }
    // 失败重试节流:60 秒内不重复发起。
    const long long nowMs = static_cast<long long>(
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count());
    {
        std::lock_guard<std::mutex> lk(m_mutex);
        if (nowMs - m_lastAttemptMs < kRetryMs) {
            return;
        }
        m_lastAttemptMs = nowMs;
    }
    m_loading = true;
    std::thread([this]() {
        load();
        m_loading = false;
    }).detach();
}

bool CCGSLAssetRepo::ready() const
{
    return m_loaded.load();
}

void CCGSLAssetRepo::reload()
{
    if (m_loading.load()) {
        return;
    }
    m_loaded = false;
    {
        std::lock_guard<std::mutex> lk(m_mutex);
        m_lastAttemptMs = 0; // 解除失败重试节流
    }
    ensureLoaded();
}

std::string CCGSLAssetRepo::eggText(const std::string& fileName) const
{
    std::lock_guard<std::mutex> lk(m_mutex);
    const auto it = m_eggs.find(fileName);
    return it == m_eggs.end() ? std::string() : it->second;
}

std::vector<std::string> CCGSLAssetRepo::eggNames() const
{
    std::lock_guard<std::mutex> lk(m_mutex);
    std::vector<std::string> names;
    names.reserve(m_eggs.size());
    for (const auto& entry : m_eggs) {
        names.push_back(entry.first);
    }
    std::sort(names.begin(), names.end());
    return names;
}

std::string CCGSLAssetRepo::iconUrl(const std::vector<std::string>& candidates) const
{
    std::lock_guard<std::mutex> lk(m_mutex);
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
    std::lock_guard<std::mutex> lk(m_mutex);
    // 清单可用时按清单精确匹配(不存在的图标不猜,保持首字母占位);
    // 清单为空(API 被限流/清单拉取失败)才按命名规则猜。
    if (!m_icons.empty()) {
        return std::string();
    }
    // SteamIcons 命名规则固定为 egg-<stem>.jpg,key 即 egg 文件名 stem。
    return rawUrl("SteamIcons/" + key + ".jpg");
}

void CCGSLAssetRepo::setReadyCallback(ReadyCallback cb)
{
    std::lock_guard<std::mutex> lk(m_mutex);
    m_readyCb = std::move(cb);
}

void CCGSLAssetRepo::setFailedCallback(ReadyCallback cb)
{
    std::lock_guard<std::mutex> lk(m_mutex);
    m_failedCb = std::move(cb);
}

void CCGSLAssetRepo::load()
{
    const auto t0 = std::chrono::steady_clock::now();
    try {
        winrt::init_apartment(winrt::apartment_type::multi_threaded);
        winrt::Windows::Web::Http::HttpClient client;
        client.DefaultRequestHeaders().UserAgent().TryParseAdd(L"Mozilla/5.0 CCGSL/1.0");

        const auto getText = [&](const std::string& url) -> std::string {
            const auto text = client.GetStringAsync(
                winrt::Windows::Foundation::Uri(utf8ToWide(url))).get();
            return winrt::to_string(text);
        };
        const auto listDir = [&](const std::string& dir) {
            std::vector<std::string> names;
            try {
                const std::string utf8 = getText(apiContentsUrl(dir));
                const json arr = json::parse(utf8);
                if (arr.is_array()) {
                    for (const auto& e : arr) {
                        if (!e.is_object()) {
                            continue;
                        }
                        const std::string name = e.value("name", "");
                        const std::string type = e.value("type", "");
                        if (!name.empty() && type == "file") {
                            names.push_back(name);
                        }
                    }
                }
            } catch (...) {
            }
            return names;
        };

        std::map<std::string, std::string> eggMap = loadEggs(getText, listDir);
        std::map<std::string, std::string> iconMap = loadIcons(getText, listDir);

        {
            std::lock_guard<std::mutex> lk(m_mutex);
            m_eggs = std::move(eggMap);
            m_icons = std::move(iconMap);
        }
        m_loaded = true;
        const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - t0).count();
        CCGSL_LOG_INFO("assetrepo: loaded " + std::to_string(m_eggs.size()) + " eggs, "
                       + std::to_string(m_icons.size()) + " icons in "
                       + std::to_string(ms) + " ms");

        ReadyCallback cb;
        {
            std::lock_guard<std::mutex> lk(m_mutex);
            cb = m_readyCb;
        }
        if (cb) {
            try {
                cb();
            } catch (...) {
            }
        }
    } catch (...) {
        CCGSL_LOG_WARNING("assetrepo: load failed");
        ReadyCallback cb;
        {
            std::lock_guard<std::mutex> lk(m_mutex);
            cb = m_failedCb;
        }
        if (cb) {
            try {
                cb();
            } catch (...) {
            }
        }
    }
}

} // namespace ccgsl
