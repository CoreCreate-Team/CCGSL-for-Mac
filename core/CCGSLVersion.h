/*
 * CCGSL - CoreCreateGameServerLauncher
 * 版本号比较的唯一实现。
 * 规则:快照(24w14a)、rc/beta/pre 后缀、v 前缀、_/- 分隔都归一为
 * 「主.次.补丁.附加」四元组,非数字段为 0。
 */
#pragma once

#include <algorithm>
#include <array>
#include <cctype>
#include <map>
#include <regex>
#include <string>
#include <vector>

namespace ccgsl {

namespace version_detail {

inline int safeToInt(const std::string& s)
{
    long long v = 0;
    for (const char c : s) {
        if (c < '0' || c > '9') {
            return 0; // 非数字段
        }
        v = v * 10 + (c - '0');
        if (v > 1000000000) {
            return 1000000000; // 钳制异常大值
        }
    }
    return static_cast<int>(v);
}

inline std::string trimCopy(std::string s)
{
    const auto notSpace = [](unsigned char ch) { return !std::isspace(ch); };
    s.erase(s.begin(), std::find_if(s.begin(), s.end(), notSpace));
    s.erase(std::find_if(s.rbegin(), s.rend(), notSpace).base(), s.end());
    return s;
}

} // namespace version_detail

inline std::array<int, 4> versionKey(const std::string& raw)
{
    const std::string v = version_detail::trimCopy(raw);
    static const std::map<std::string, std::array<int, 4>> kSpecials = {
        {"horn", {1, 19, 2, 0}},       {"greathorn", {1, 19, 3, 0}},
        {"executions", {1, 19, 4, 0}}, {"trials", {1, 20, 1, 0}},
        {"net", {1, 20, 2, 0}},        {"whisper", {1, 20, 4, 0}},
    };
    if (v.empty()) {
        return {0, 0, 0, 0};
    }
    std::string low = v;
    std::transform(low.begin(), low.end(), low.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    if (low.find('.') == std::string::npos && low.find('-') == std::string::npos
        && low.find('_') == std::string::npos) {
        const auto it = kSpecials.find(low);
        return it != kSpecials.end() ? it->second : std::array<int, 4>{0, 0, 0, 0};
    }
    // 快照 24w31a → (24, 31, 1, 0)
    static const std::regex kSnapshot("^(\\d+)w(\\d+)([a-z])$", std::regex::icase);
    std::smatch sm;
    if (std::regex_match(v, sm, kSnapshot)) {
        const char suffix = sm[3].str().empty() ? 'a' : sm[3].str()[0];
        return {version_detail::safeToInt(sm[1].str()), version_detail::safeToInt(sm[2].str()),
                static_cast<int>(std::tolower(static_cast<unsigned char>(suffix)) - 'a' + 1), 0};
    }
    std::string v2 = low;
    // v 前缀(semver 标签)与 r 字母(rc 简写)不影响数值。
    if (!v2.empty() && v2[0] == 'v') {
        v2.erase(v2.begin());
    }
    v2 = std::regex_replace(v2, std::regex("[-_]"), ".");
    // rc 简写为 c 段(负数映射);pre/beta 保留为独立段(不能删 'r',
    // 否则 pre 会被破坏成 pe)。
    v2 = std::regex_replace(v2, std::regex("rc", std::regex::icase), "c");
    v2 = std::regex_replace(v2, std::regex("\\s*pre[- ]?release\\s*", std::regex::icase), ".pre");
    v2 = std::regex_replace(v2, std::regex("\\spre[- ]?release\\s*", std::regex::icase), ".pre");
    // 保留 pre/beta 段标记(不再删除):预发布段映射为负数,保证正式版
    // 排在 rc/pre/beta 之前(如 26.2 > 26.2-rc-2 > 26.2-pre-x > 26.1)。
    v2 = std::regex_replace(v2, std::regex("snapshot"), "0");
    v2 = std::regex_replace(v2, std::regex("\\.beta"), ".beta");
    std::vector<std::string> parts;
    {
        size_t start = 0;
        for (;;) {
            const size_t pos = v2.find('.', start);
            parts.push_back(v2.substr(start, pos == std::string::npos ? std::string::npos
                                                                      : pos - start));
            if (pos == std::string::npos) {
                break;
            }
            start = pos + 1;
        }
    }
    std::array<int, 4> nums{0, 0, 0, 0};
    for (size_t i = 0, seg = 0; seg < 4 && i < parts.size(); ++i, ++seg) {
        const std::string p = parts[i];
        // rc 候选段(去 r 后为 c 或 cN):-1000 + 数字,排在正式版之后。
        if (p == "c" || (p.size() > 1 && p[0] == 'c')) {
            const int n = (i + 1 < parts.size()) ? version_detail::safeToInt(parts[i + 1]) : 0;
            nums[seg] = -1000 + (n > 0 ? n : version_detail::safeToInt(p.substr(1)));
            if (n > 0) {
                ++i; // 跳过独立数字段
            }
            continue;
        }
        // pre/beta 预发布段:-2000 + 数字,排在 rc 之前。
        if (p.rfind("pre", 0) == 0 || p.rfind("beta", 0) == 0) {
            const int n = (i + 1 < parts.size()) ? version_detail::safeToInt(parts[i + 1]) : 0;
            const std::string tail = p.substr(p.rfind("pre", 0) == 0 ? 3 : 4);
            nums[seg] = -2000 + (n > 0 ? n : version_detail::safeToInt(tail));
            if (n > 0) {
                ++i; // 跳过独立数字段
            }
            continue;
        }
        nums[seg] = version_detail::safeToInt(p);
    }
    return nums;
}

// a > b
inline bool versionGreater(const std::string& a, const std::string& b)
{
    return versionKey(a) > versionKey(b);
}

// a > b ? 1 : (a < b ? -1 : 0)
inline int compareVersion(const std::string& a, const std::string& b)
{
    const std::array<int, 4> ta = versionKey(a);
    const std::array<int, 4> tb = versionKey(b);
    if (ta == tb) {
        return 0;
    }
    return ta > tb ? 1 : -1;
}

} // namespace ccgsl
