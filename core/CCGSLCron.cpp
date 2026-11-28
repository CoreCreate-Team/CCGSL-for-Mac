#include "pch.h"
#include "CCGSLCron.h"
#include "CCGSLCommon.h"

#include <cctype>
#include <ctime>
#include <set>
#include <sstream>
#include <vector>

namespace ccgsl {

namespace {

struct ParsedField {
    bool star = false;
    std::set<int> values;
};

std::vector<std::string> splitWhitespace(const std::string& s)
{
    std::vector<std::string> out;
    std::istringstream iss(s);
    std::string part;
    while (iss >> part) {
        out.push_back(part);
    }
    return out;
}

std::vector<std::string> splitBy(const std::string& s, char sep)
{
    std::vector<std::string> out;
    size_t start = 0;
    for (;;) {
        const size_t pos = s.find(sep, start);
        if (pos == std::string::npos) {
            out.push_back(s.substr(start));
            break;
        }
        out.push_back(s.substr(start, pos - start));
        start = pos + 1;
    }
    return out;
}

bool parseOneField(const std::string& part, int minValue, int maxValue, ParsedField* out,
                   std::string* error)
{
    out->star = false;
    out->values.clear();
    const std::vector<std::string> items = splitBy(part, ',');
    if (items.empty() || (items.size() == 1 && items[0].empty())) {
        if (error) {
            *error = "字段为空";
        }
        return false;
    }
    for (auto item : items) {
        item = trim(item);
        // step: */n, a-b/n, a/n
        int step = 1;
        const size_t slash = item.find('/');
        if (slash != std::string::npos) {
            try {
                step = std::stoi(item.substr(slash + 1));
            } catch (...) {
                if (error) {
                    *error = "步进值无效: " + item;
                }
                return false;
            }
            if (step <= 0) {
                if (error) {
                    *error = "步进值无效: " + item;
                }
                return false;
            }
            item = item.substr(0, slash);
        }
        if (item == "*") {
            out->star = true;
            if (step > 1) {
                for (int v = minValue; v <= maxValue; v += step) {
                    out->values.insert(v);
                }
            }
            continue;
        }
        int lo = 0;
        int hi = 0;
        const size_t dash = item.find('-');
        try {
            if (dash != std::string::npos) {
                lo = std::stoi(item.substr(0, dash));
                hi = std::stoi(item.substr(dash + 1));
            } else {
                lo = std::stoi(item);
                hi = lo;
            }
        } catch (...) {
            if (error) {
                *error = "数值无效: " + item;
            }
            return false;
        }
        if (lo < minValue || hi > maxValue || lo > hi) {
            if (error) {
                *error = "范围无效: " + item;
            }
            return false;
        }
        for (int v = lo; v <= hi; v += step) {
            out->values.insert(v);
        }
    }
    return true;
}

} // namespace

bool CCGSLCron::validate(const std::string& expr, std::string* error)
{
    const auto parts = splitWhitespace(expr);
    if (parts.size() != 5) {
        if (error) {
            *error = "需要 5 个字段(分 时 日 月 周)";
        }
        return false;
    }
    ParsedField f;
    if (!parseOneField(parts[0], 0, 59, &f, error)) return false;
    if (!parseOneField(parts[1], 0, 23, &f, error)) return false;
    if (!parseOneField(parts[2], 1, 31, &f, error)) return false;
    if (!parseOneField(parts[3], 1, 12, &f, error)) return false;
    if (!parseOneField(parts[4], 0, 7, &f, error)) return false;
    return true;
}

bool CCGSLCron::matches(const std::string& expr, const std::tm& time)
{
    const auto parts = splitWhitespace(expr);
    if (parts.size() != 5) {
        return false;
    }
    ParsedField minute, hour, dom, month, dow;
    if (!parseOneField(parts[0], 0, 59, &minute, nullptr)) return false;
    if (!parseOneField(parts[1], 0, 23, &hour, nullptr)) return false;
    if (!parseOneField(parts[2], 1, 31, &dom, nullptr)) return false;
    if (!parseOneField(parts[3], 1, 12, &month, nullptr)) return false;
    if (!parseOneField(parts[4], 0, 7, &dow, nullptr)) return false;

    if (!minute.star && !minute.values.count(time.tm_min)) return false;
    if (!hour.star && !hour.values.count(time.tm_hour)) return false;
    if (!month.star && !month.values.count(time.tm_mon + 1)) return false;

    const bool domRestricted = !dom.star;
    const bool dowRestricted = !dow.star;
    if (domRestricted && dowRestricted) {
        const bool domHit = dom.values.count(time.tm_mday) != 0;
        const bool dowHit = dow.values.count(time.tm_wday) != 0; // tm_wday: Sunday=0
        if (!domHit && !dowHit) return false;
    } else if (domRestricted) {
        if (!dom.values.count(time.tm_mday)) return false;
    } else if (dowRestricted) {
        if (!dow.values.count(time.tm_wday)) return false;
    }
    return true;
}

std::chrono::system_clock::time_point CCGSLCron::nextRun(const std::string& expr,
                                                         const std::chrono::system_clock::time_point& base)
{
    std::string err;
    if (!validate(expr, &err)) {
        return {};
    }
    auto t = base + std::chrono::minutes(1);
    const auto limit = base + std::chrono::hours(24 * 365 * 4);
    while (t <= limit) {
        const std::time_t tt = std::chrono::system_clock::to_time_t(t);
        std::tm tm{};
        localtime_s(&tm, &tt);
        if (matches(expr, tm)) {
            return t;
        }
        t += std::chrono::minutes(1);
    }
    return {};
}

} // namespace ccgsl
