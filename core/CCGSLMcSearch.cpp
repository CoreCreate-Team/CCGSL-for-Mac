#include "pch.h"
#include "CCGSLMcSearch.h"
#include "CCGSLCommon.h"
#include "CCGSLLogger.h"

#if defined(_WIN32)
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Web.Http.h>
#else
#include "core/CCGSLSyncHttp.h"   // [macOS] 同步 HTTP(libcurl 实现)
#endif

#include <algorithm>
#include <cctype>
#include <cstring>
#include <map>
#include <regex>
#include <set>

namespace ccgsl {

using json = nlohmann::json;

namespace {

// 同步 HTTP GET 返回原始文本(HTML/JSON 通用)。MCP 服务线程调用。
std::string syncGetText(const std::wstring& url, int timeoutSec)
{
#if !defined(_WIN32)
    // [macOS] 与 core 其它网络调用共用同一份同步实现(libcurl)。
    const std::wstring ua = L"Mozilla/5.0 (Macintosh; Intel Mac OS X 10_15_7) "
                            L"AppleWebKit/537.36 (KHTML, like Gecko) Chrome/124.0.0.0 "
                            L"Safari/537.36 CCGSL/1.0";
    return ccgsl::syncHttpRequest(L"GET", url, std::string(), L"", timeoutSec, ua.c_str());
}
#else
{
    try {
        winrt::Windows::Web::Http::HttpClient client;
        client.DefaultRequestHeaders().UserAgent().TryParseAdd(
            L"Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36 "
            L"(KHTML, like Gecko) Chrome/124.0.0.0 Safari/537.36 CCGSL/1.0");
        auto async = client.GetAsync(winrt::Windows::Foundation::Uri(url));
        if (async.wait_for(std::chrono::seconds(timeoutSec))
            != winrt::Windows::Foundation::AsyncStatus::Completed) {
            async.Cancel();
            return std::string();
        }
        const auto resp = async.GetResults();
        if (!resp.IsSuccessStatusCode()) {
            return std::string();
        }
        return winrt::to_string(resp.Content().ReadAsStringAsync().get());
    } catch (...) {
        return std::string();
    }
}

#endif  // _WIN32(syncGetText)


// 基础 HTML 实体解码 + 去标签(够搜索页摘要用)。
std::string cleanHtmlText(std::string s)
{
    static const std::pair<const char*, const char*> kEntities[] = {
        {"&amp;", "&"}, {"&lt;", "<"}, {"&gt;", ">"}, {"&quot;", "\""},
        {"&#39;", "'"}, {"&apos;", "'"}, {"&nbsp;", " "},
    };
    for (const auto& [from, to] : kEntities) {
        size_t pos = 0;
        while ((pos = s.find(from, pos)) != std::string::npos) {
            s.replace(pos, std::strlen(from), to);
            pos += std::strlen(to);
        }
    }
    s = std::regex_replace(s, std::regex(R"(<[^>]*>)"), "");
    s = std::regex_replace(s, std::regex(R"(\s+)"), " ");
    // 修剪首尾空白。
    const auto first = s.find_first_not_of(" \t\r\n");
    if (first == std::string::npos) {
        return std::string();
    }
    const auto last = s.find_last_not_of(" \t\r\n");
    return s.substr(first, last - first + 1);
}

bool isCjk(const std::string& s)
{
    for (const unsigned char c : s) {
        if (c >= 0xE4) { // UTF-8 中文区首字节近似判断(0xE4-0xE9)
            return true;
        }
    }
    return false;
}

// 清洗非法 UTF-8 字节(个别上游页面混有 GBK 字节,会炸 json dump):
// 非法序列整体替换为 '?',合法内容原样保留。
std::string sanitizeUtf8(const std::string& s)
{
    std::string out;
    out.reserve(s.size());
    size_t i = 0;
    while (i < s.size()) {
        const unsigned char c = static_cast<unsigned char>(s[i]);
        size_t need = 0;
        if (c < 0x80) {
            need = 0;
        } else if ((c >> 5) == 0x6) {
            need = 1;
        } else if ((c >> 4) == 0xE) {
            need = 2;
        } else if ((c >> 3) == 0x1E) {
            need = 3;
        } else {
            out += '?';
            ++i;
            continue;
        }
        if (i + need >= s.size()) {
            out += '?';
            ++i;
            continue;
        }
        bool ok = true;
        for (size_t j = 1; j <= need; ++j) {
            if ((static_cast<unsigned char>(s[i + j]) & 0xC0) != 0x80) {
                ok = false;
                break;
            }
        }
        if (!ok) {
            out += '?';
            ++i;
            continue;
        }
        out.append(s, i, need + 1);
        i += need + 1;
    }
    return out;
}

// 按 UTF-8 字符边界截断(字节级 substr 会把多字节汉字切半产生非法序列)。
std::string truncateUtf8(const std::string& s, size_t cap)
{
    if (s.size() <= cap) {
        return s;
    }
    size_t cut = cap;
    while (cut > 0 && (static_cast<unsigned char>(s[cut]) & 0xC0) == 0x80) {
        --cut;
    }
    return s.substr(0, cut) + "…";
}

// filter: mod=0, modpack=2(备选 20/10), item=3
nlohmann::json mcmodSearch(const std::string& kw, const std::string& ct, int max)
{
    nlohmann::json out = nlohmann::json::array();
    std::string filter;
    std::string urlPattern;
    if (ct == "mod") {
        filter = "0";
        urlPattern = R"RE(href="(https://www\.mcmod\.cn/class/\d+\.html)">([^<]+)</a>)RE";
    } else if (ct == "item") {
        filter = "3";
        urlPattern = R"RE(href="(https://www\.mcmod\.cn/item/\d+\.html)">([^<]+)</a>)RE";
    } else {
        filter = "2";
        urlPattern = R"RE(href="(https://www\.mcmod\.cn/modpack/\d+\.html)">([^<]+)</a>)RE";
    }
    const std::wstring url = L"https://search.mcmod.cn/s?key=" + utf8ToWide(urlEncode(kw))
                             + L"&filter=" + utf8ToWide(filter);
    const std::string html = sanitizeUtf8(syncGetText(url, 20));
    if (html.empty() || html.find("search-result-list") == std::string::npos) {
        return out;
    }
    // 截取 search-result-list 到 pagination(去掉翻页区)。
    const size_t begin = html.find("search-result-list");
    const size_t pag = html.find("class=\"pagination\"", begin);
    const std::string section =
        html.substr(begin, pag == std::string::npos ? std::string::npos : pag - begin);
    const std::string clean = std::regex_replace(section, std::regex(R"(<em[^>]*>|</em>)"), "");
    // 名称+链接对。
    const std::regex pairRe(urlPattern);
    std::set<std::string> seen;
    for (std::sregex_iterator it(clean.begin(), clean.end(), pairRe), end;
         it != end && out.size() < static_cast<size_t>(max); ++it) {
        const std::string link = (*it)[1].str();
        std::string name = cleanHtmlText((*it)[2].str());
        if (name.empty() || name.rfind("www.", 0) == 0 || !seen.insert(link).second) {
            continue;
        }
        // 描述:按 result-item 分段取 body。
        std::string desc;
        {
            const std::string escapedLink = std::regex_replace(link, std::regex(R"([.])"), R"(\.)");
            const std::regex linkRe("href=\"" + escapedLink + "\"");
            const std::regex bodyRe(R"(<div class="body">(.*?)</div>)");
            const std::regex itemRe(R"(class="result-item")");
            for (std::sregex_iterator it2(clean.begin(), clean.end(), itemRe), end2;
                 it2 != end2; ++it2) {
                const std::string item = clean.substr(it2->position());
                if (!std::regex_search(item, linkRe)) {
                    continue;
                }
                std::smatch m;
                if (std::regex_search(item, m, bodyRe)) {
                    desc = truncateUtf8(cleanHtmlText(m[1].str()), 220);
                }
                break;
            }
        }
        out.push_back({{"name", name},
                       {"url", link},
                       {"source", "mcmod"},
                       {"type", ct},
                       {"description", desc}});
    }
    return out;
}

nlohmann::json modrinthSearch(const std::string& q, const std::string& ct, int max)
{
    nlohmann::json out = nlohmann::json::array();
    std::string facet;
    if (ct == "mod") {
        facet = "&facets=%5B%5B%22project_type%3Amod%22%5D%5D";
    } else if (ct == "modpack") {
        facet = "&facets=%5B%5B%22project_type%3Amodpack%22%5D%5D";
    } else if (ct == "resourcepack") {
        facet = "&facets=%5B%5B%22project_type%3Aresourcepack%22%5D%5D";
    } else if (ct == "shader") {
        facet = "&facets=%5B%5B%22project_type%3Ashader%22%5D%5D";
    }
    const std::wstring url = L"https://api.modrinth.com/v2/search?query="
                             + utf8ToWide(urlEncode(q)) + L"&limit="
                             + utf8ToWide(std::to_string(max)) + utf8ToWide(facet);
    const std::string body = sanitizeUtf8(syncGetText(url, 15));
    if (body.empty()) {
        return out;
    }
    try {
        const nlohmann::json doc = nlohmann::json::parse(body);
        const auto hits = doc.value("hits", nlohmann::json::array());
        for (const auto& h : hits) {
            if (!h.is_object()) {
                continue;
            }
            out.push_back({
                {"name", h.value("title", h.value("slug", ""))},
                {"slug", h.value("slug", "")},
                {"url", "https://modrinth.com/" + std::string(h.value("project_type", ""))
                            + "/" + h.value("slug", "")},
                {"source", "modrinth"},
                {"type", h.value("project_type", "")},
                {"description", truncateUtf8(h.value("description", ""), 220)},
                {"downloads", h.value("downloads", 0)},
                {"author", h.value("author", "")},
                {"icon_url", h.value("icon_url", "")},
            });
        }
    } catch (...) {
    }
    return out;
}

nlohmann::json wikiSearch(const std::string& q, const std::string& lang, int max)
{
    nlohmann::json out = nlohmann::json::array();
    const std::string base = lang == "zh" ? "https://zh.minecraft.wiki"
                                          : "https://minecraft.wiki";
    const std::string url = base + "/api.php?action=query&generator=search&gsrsearch="
        + urlEncode(q) + "&gsrlimit=" + std::to_string(max)
        + "&prop=extracts&exintro=1&explaintext=1&redirects=1&format=json";
    const std::string body = sanitizeUtf8(syncGetText(utf8ToWide(url), 15));
    if (body.empty()) {
        return out;
    }
    try {
        const nlohmann::json doc = nlohmann::json::parse(body);
        const auto pages = doc.value("query", nlohmann::json::object())
                               .value("pages", nlohmann::json::object());
        std::vector<std::pair<int, nlohmann::json>> sorted;
        for (auto it = pages.begin(); it != pages.end(); ++it) {
            if (it.value().is_object()) {
                sorted.push_back({it.value().value("index", 9999), it.value()});
            }
        }
        std::sort(sorted.begin(), sorted.end(),
                  [](const auto& a, const auto& b) { return a.first < b.first; });
        for (const auto& [idx, page] : sorted) {
            std::string title = page.value("title", "");
            std::string extract = page.value("extract", "");
            if (title.empty()) {
                continue;
            }
            std::string snippet = truncateUtf8(cleanHtmlText(extract), 220);
            std::string pageUrl = base + "/w/" + urlEncode(title);
            out.push_back({{"name", title},
                           {"url", pageUrl},
                           {"source", "minecraft.wiki" + std::string(lang == "zh" ? " zh" : " en")},
                           {"type", "wiki"},
                           {"description", snippet}});
            if (out.size() >= static_cast<size_t>(max)) {
                break;
            }
        }
    } catch (...) {
    }
    return out;
}

void dedupeFuse(nlohmann::json& results)
{
    // 按名称(小写)去重:同名条目合并来源;下载量/描述取更全的字段。
    std::map<std::string, nlohmann::json> byName;
    std::vector<std::string> order;
    for (auto& r : results) {
        std::string key = r.value("name", "");
        std::transform(key.begin(), key.end(), key.begin(),
                       [](unsigned char c) { return std::tolower(c); });
        if (byName.count(key) == 0) {
            byName[key] = r;
            order.push_back(key);
            continue;
        }
        auto& base = byName[key];
        const std::string src = base.value("source", "");
        const std::string src2 = r.value("source", "");
        if (src.find(src2) == std::string::npos && src2.find(src) == std::string::npos) {
            base["source"] = src + "|" + src2;
        }
        if (base.value("downloads", 0) == 0 && r.value("downloads", 0) != 0) {
            base["downloads"] = r["downloads"];
        }
        if (base.value("description", "").empty()) {
            base["description"] = r.value("description", "");
        }
        for (const char* f : {"slug", "author", "icon_url"}) {
            if (base.value(f, "").empty() && !r.value(f, "").empty()) {
                base[f] = r[f];
            }
        }
    }
    results = nlohmann::json::array();
    for (const auto& k : order) {
        results.push_back(byName[k]);
    }
}

} // namespace

nlohmann::json mcSearch(const nlohmann::json& args)
{
    const std::string query = args.value("query", "");
    if (query.empty()) {
        return json{{"error", "缺少 query"}};
    }
    std::string ct = args.value("content_type", "mod");
    int max = args.value("max_per_source", 5);
    max = std::clamp(max, 1, 20);
    nlohmann::json results = nlohmann::json::array();
    nlohmann::json platformErrors = nlohmann::json::object();

    const auto run = [&](const std::string& platform, const std::string& why) {
        nlohmann::json part;
        if (platform == "mcmod") {
            part = mcmodSearch(query, ct, max);
        } else if (platform == "modrinth") {
            part = modrinthSearch(query, ct, max);
        } else if (platform == "wiki-en") {
            part = wikiSearch(query, "en", max);
        } else {
            part = wikiSearch(query, "zh", max);
        }
        if (part.empty()) {
            platformErrors[platform] = why;
        }
        for (const auto& r : part) {
            results.push_back(r);
        }
    };

    // 平台路由(与 mc-search skill 的规则一致)。
    if (ct == "mod" || ct == "modpack") {
        run("mcmod", ct == "modpack" ? "MC百科无匹配整合包" : "MC百科无匹配结果");
        run("modrinth", isCjk(query) ? "中文关键词 Modrinth 无结果(正常,MC百科已覆盖)"
                                     : "Modrinth 无匹配结果");
    } else if (ct == "item") {
        run("mcmod", "MC百科无匹配物品");
        run("modrinth", "Modrinth 无匹配结果");
        run("wiki-en", "英文 wiki 无匹配页面");
    } else if (ct == "shader" || ct == "resourcepack") {
        run("modrinth", "Modrinth 无匹配结果");
    } else if (ct == "vanilla" || ct == "entity" || ct == "biome" || ct == "dimension") {
        run("wiki-en", "英文 wiki 无匹配页面");
        run("wiki-zh", "中文 wiki 无匹配页面");
    } else {
        return json{{"error", "content_type 不支持: " + ct
                    + "(可选 mod/item/modpack/shader/resourcepack/vanilla/entity/biome/dimension)"}};
    }

    dedupeFuse(results);
    if (results.size() > 40) {
        results.erase(results.begin() + 40, results.end());
    }
    return json{{"query", query},
                {"content_type", ct},
                {"results", results},
                {"total", results.size()},
                {"platform_errors", platformErrors}};
}

} // namespace ccgsl
