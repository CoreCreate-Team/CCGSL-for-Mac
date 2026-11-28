#include "pch.h"
#include "CCGSLServerErrorHandler.h"
#include "CCGSLCommon.h"
#include "CCGSLI18n.h"

#include <functional>
#include <map>
#include <regex>
#include <string>
#include <vector>

namespace ccgsl {

namespace {

std::string cleanColorCodes(const std::string& msg)
{
    // Minecraft 颜色码,两套写法都要**整段**吃掉:
    //   · "&x" :2 字节(& + 颜色字符)
    //   · "§x" :UTF-8 里 § 是 C2 A7,再加颜色字符 = 3 字节
    // 旧实现按"跳过 2 字节"处理 §,颜色字符本身会留在正文里:
    //   "Mod §efancymenu§r requires §6konkrete§r §o1.9.2 or above§r"
    //   → "Mod efancymenur requires 6konkreter o1.9.2 or abover"
    // 模组名/版本号都被粘坏,explainModRequires 的第二条正则
    // (requires (\w+ \d+\.\d+\.\d+))匹配不上,于是"缺少前置模组"永远识别不出来
    // —— 而这正是 Forge 服务端写进日志文件的形式(实测 mohist 1.20.2 + fancymenu
    // 缺 konkrete:72 行日志里 0 条命中)。
    std::string cleaned;
    for (size_t i = 0; i < msg.size(); ++i) {
        const unsigned char c = static_cast<unsigned char>(msg[i]);
        if (c == '&') {
            i += 1; // 连 '&' 后面的颜色字符一起跳过
            continue;
        }
        if (c == 0xC2 && i + 2 < msg.size()
            && static_cast<unsigned char>(msg[i + 1]) == 0xA7) {
            i += 2; // 连 C2 A7 后面的颜色字符一起跳过
            continue;
        }
        cleaned.push_back(msg[i]);
    }
    return cleaned;
}


struct ErrorRule {
    std::vector<std::string> needles; // 全部命中才匹配
    std::function<std::string(const std::string&)> explain;
};

std::string explainClassVersion(const std::string& msg)
{
    std::string out = "Java 版本不正确，请更换 Java。\n";
    const size_t idx = msg.find("(class file version ");
    if (idx == std::string::npos) {
        return out;
    }
    try {
        const int ver = std::stoi(msg.substr(idx + 20, 2));
        static const std::map<int, std::string> mapping = {
            {52, "Java 8"}, {53, "Java 9"}, {54, "Java 10"}, {55, "Java 11"},
            {56, "Java 12"}, {57, "Java 13"}, {58, "Java 14"}, {59, "Java 15"},
            {60, "Java 16"}, {61, "Java 17"}, {62, "Java 18"}, {63, "Java 19"},
            {64, "Java 20"},
        };
        const auto it = mapping.find(ver);
        if (it != mapping.end()) {
            out += "根据错误报告，推荐使用 " + it->second + "。\n";
        }
    } catch (...) {
    }
    return out;
}

std::string explainUnsupportedJava(const std::string& msg)
{
    std::string out = "该服务器正在使用的 Java 与服务器不兼容。\n";
    const size_t idx = msg.find("Only up to ");
    if (idx != std::string::npos) {
        out += "请使用 " + trim(msg.substr(idx + 11, 7)) + "\n";
    }
    return out;
}

std::string explainJavaMismatch(const std::string& msg)
{
    std::string out = "该服务器正在使用的 Java 与服务器不匹配。\n";
    // "Minecraft 26.1 and newer requires running the server with
    //  Java 25 or above" → 提取要求的 Java 大版本。
    const size_t idx = msg.find("requires running the server with Java");
    if (idx != std::string::npos) {
        const std::string rest = msg.substr(idx + 38);
        const size_t s = rest.find_first_of("0123456789");
        if (s != std::string::npos) {
            size_t e = s;
            while (e < rest.size() && rest[e] >= '0' && rest[e] <= '9') {
                ++e;
            }
            out += "请使用 Java " + rest.substr(s, e - s)
                 + " 或更高版本！（可到「Java 下载」页安装后重新启动）\n";
        }
    }
    return out;
}

std::string explainUnrecognizedVmOption(const std::string& msg)
{
    std::string out = "服务器 JVM 参数有误，请前往服务器管理页修改或删除以下参数: \n";
    const size_t s = msg.find('\'');
    const size_t e = msg.rfind(" '");
    if (s != std::string::npos && e > s) {
        out += msg.substr(s + 1, e - s - 1) + "\n";
    }
    return out;
}

std::string explainPluginLoad(const std::string& msg)
{
    std::string out = "无法加载下列插件:\n";
    const size_t s = msg.find("Could not load '");
    if (s != std::string::npos) {
        const size_t e = msg.find("' ", s + 16);
        if (e > s) {
            out += msg.substr(s + 16, e - s - 16) + "\n";
        }
    }
    return out;
}

std::string explainPluginError(const std::string& msg)
{
    std::string out = "无法加载下列插件:\n";
    const size_t s = msg.find(" '");
    if (s != std::string::npos) {
        const size_t e = msg.find("' ", s + 2);
        if (e > s) {
            out += msg.substr(s + 2, e - s - 2) + "\n";
        }
    }
    return out;
}

std::string explainPluginEnabling(const std::string& msg)
{
    const size_t s = msg.find("enabling ");
    const size_t e = msg.find(" (", s);
    if (s != std::string::npos && e > s) {
        return "在启用 " + msg.substr(s + 9, e - s - 9) + " 时发生了错误\n";
    }
    return std::string();
}

std::string explainModRequires(const std::string& msg)
{
    const std::string cleaned = cleanColorCodes(msg);
    static const std::regex modName("Mod (\\w+) requires");
    static const std::regex preMod("requires (\\w+ \\d+\\.\\d+\\.\\d+)");
    std::smatch mn;
    std::smatch pm;
    if (std::regex_search(cleaned, mn, modName) && std::regex_search(cleaned, pm, preMod)) {
        if (cleaned.find("or above") != std::string::npos) {
            return "*" + mn[1].str() + " 模组出现问题！该模组需要前置 " + pm[1].str()
                 + " 或以上版本！\n";
        }
        return "*" + mn[1].str() + " 模组出现问题！该模组需要前置 " + pm[1].str() + "！\n";
    }
    return std::string();
}

// 该文件既有的错误短语只有中文一份,界面的中英词条表(CCGSLI18n)也不覆盖动态
// 句子(句子里带模组名)。新增的这条按 core 的当前语言给中/英两版,默认中文 ——
// 英文用户至少这一条能读懂,既有规则本次不动(避免回归)。
bool preferEnglish()
{
    return ccgsl::currentLanguage() == "en_US";
}

// Maven 版本区间 → 人话:"[1.9.2,)" 是 ≥1.9.2,"[1.0,2.0]" 是 1.0~2.0。
std::string humanVersionRange(const std::string& range, bool en)
{
    if (range.size() >= 3 && range.front() == '[' && range.back() == ')') {
        const std::string inner = range.substr(1, range.size() - 2);
        const size_t comma = inner.find(',');
        if (comma != std::string::npos) {
            const std::string lo = inner.substr(0, comma);
            const std::string hi = inner.substr(comma + 1);
            if (!lo.empty() && hi.empty()) {
                return lo + (en ? " or above" : " 或以上");
            }
            if (lo.empty() && !hi.empty()) {
                return hi + (en ? " or below" : " 以下");
            }
            if (!lo.empty() && !hi.empty()) {
                return lo + " ~ " + hi;
            }
        }
    }
    return range;
}

// Forge 报「缺少前置模组」有两条路径,这条是更早、更准的一条:ModSorter 在
// ModLauncher 启动阶段就打印(早于 ModLoadingException 的 "Mod X requires Y",
// 而且不依赖颜色码,模组名/版本号都是干净的):
//   Missing or unsupported mandatory dependencies:
//   	Mod ID: 'konkrete', Requested by: 'fancymenu', Expected range: '[1.9.2,)', Actual version: '[MISSING]'
// 关键信息全在第二行(第一行只是表头,单行匹配拿不到任何名字),所以规则挂在
// 第二行上 —— 逐行喂入(detect 每次只拿一行)也照样能识别。
std::string explainMissingMandatoryDependency(const std::string& msg)
{
    // 取 "字段: '值'" 里的值(容忍字段顺序/是否带 Expected range 的差异)。
    const auto field = [&msg](const std::string& key) -> std::string {
        const size_t p = msg.find(key);
        if (p == std::string::npos) {
            return std::string();
        }
        const size_t s = msg.find('\'', p + key.size());
        if (s == std::string::npos) {
            return std::string();
        }
        const size_t e = msg.find('\'', s + 1);
        if (e == std::string::npos || e <= s + 1) {
            return std::string();
        }
        return msg.substr(s + 1, e - s - 1);
    };
    const std::string dep = field("Mod ID:");
    const std::string asked = field("Requested by:");
    if (dep.empty() || asked.empty()) {
        return std::string();
    }
    const std::string actual = field("Actual version:");
    const bool missing = actual.empty() || actual == "[MISSING]";
    const bool en = preferEnglish();
    const std::string range = humanVersionRange(field("Expected range:"), en);
    const std::string need = range.empty() ? std::string()
                                           : ((en ? "requires " : "要求 ") + range);

    std::string out = "*" + asked
                    + (en ? " is missing required dependency " : " 缺少前置模组 ") + dep
                    + (en ? " (mandatory, " : "（必需，");
    if (missing) {
        out += en ? "currently missing" : "当前缺失";
    } else if (en) {
        out += "current version " + actual + " does not satisfy the requirement";
    } else {
        out += "当前版本 " + actual + " 不满足要求";
    }
    if (!need.empty()) {
        out += (en ? "; " : "；") + need;
    }
    out += en ? ")\n" : "）\n";
    return out;
}

const auto fixed = [](const std::string& text) {
    return [text](const std::string&) { return text; };
};

std::string explainBindException(const std::string& msg)
{
    constexpr std::string_view exception = "java.net.BindException:";
    const auto cause = toLower(msg.substr(msg.find(exception) + exception.size()));
    if (cause.find("address already in use") != std::string::npos
        || cause.find("eaddrinuse") != std::string::npos) {
        return "服务器监听端口已被占用。请检查占用该端口的进程，或在服务器配置中改用其他端口。\n";
    }
    if (cause.find("cannot assign requested address") != std::string::npos
        || cause.find("eaddrnotavail") != std::string::npos) {
        return "服务器无法绑定配置的监听地址。请检查该 IP 是否属于本机的网络接口。\n";
    }
    if (cause.find("permission denied") != std::string::npos
        || cause.find("eacces") != std::string::npos) {
        return "服务器没有绑定该端口的权限。请检查运行权限，或改用允许的端口。\n";
    }
    return "服务器无法绑定监听地址或端口。请检查监听地址、端口配置和原始错误。\n";
}

// 主错误规则(顺序即优先级,首个命中生效)。
const std::vector<ErrorRule>& mainErrorRules()
{
    static const std::vector<ErrorRule> rules = {
        {{"UnsupportedClassVersionError"}, explainClassVersion},
        {{"Unsupported Java detected"}, explainUnsupportedJava},
        {{"requires running the server with"}, explainJavaMismatch},
        {{"OutOfMemoryError"},
         fixed("服务器内存溢出。请检查服务器内存设置，不要超出可用内存，也不要太小。\n")},
        {{"Invalid maximum heap size"},
         [](const std::string& m) { return "服务器最大内存分配有误：\n" + m + "\n"; }},
        {{"Unrecognized VM option"}, explainUnrecognizedVmOption},
        {{"There is insufficient memory for the Java Runtime Environment to continue"},
         fixed("JVM内存分配不足，请尝试增加系统的虚拟内存。\n")},
        {{"进程无法访问"},
         fixed("文件被占用，您的服务器可能多开，请检查任务管理器等。\n")},
        {{"java.net.BindException:"}, explainBindException},
        {{"FAILED TO BIND TO PORT"},
         fixed("此服务器使用的端口已被占用，请使用第三方分析软件查找占用进程并解决。\n")},
        {{"Unable to access jarfile"},
         fixed("无法访问 Jar 可执行文件，请检查文件是否存在，或更换服务器核心或名称。\n")},
        {{"加载 Java 代理时出错"},
         fixed("无法访问 Jar 可执行文件，请检查文件是否存在，或更换服务器核心或名称。\n")},
        {{"ArraylndexOutOfBoundsException"},
         fixed("服务器发生数组越界错误，请尝试更换服务端。\n")},
        {{"ClassCastException"},
         fixed("服务器发生类转换异常，请检查 Java 版本是否匹配。\n")},
        {{"could not open", "jvm.cfg"},
         fixed("Java 环境异常，请检查 Java 的安装是否完整，若无法确定原因，请尝试重装Java。\n")},
        {{"Failed to download vanilla jar"},
         fixed("服务器下载原版核心文件失败，请检查网络，必要的情况下请使用代理。\n")},
        {{"Exception in thread \"main\""},
         fixed("服务端给出了如下报错：\nException in thread \"main\"\n请尝试更换 Java 版本或服务端。\n")},
    };
    return rules;
}

// 插件错误规则(与主规则并列的第二组匹配)。
const std::vector<ErrorRule>& pluginErrorRules()
{
    static const std::vector<ErrorRule> rules = {
        {{"Could not load", "plugin"}, explainPluginLoad},
        {{"Error loading plugin"}, explainPluginError},
        {{"Error occurred while enabling "}, explainPluginEnabling},
        {{"Encountered an unexpected exception"},
         fixed("服务器出现意外崩溃，可能是由于模组冲突，请检查您的模组列表。\n"
               "如果使用的是整合包，请使用整合包制作方提供的服务器专用包开服。\n")},
        // Forge ModSorter 的依赖明细行(表头 "Missing or unsupported mandatory
        // dependencies:" 的下一行);两个字段同时出现才算命中,避免误伤 Mod List 等输出。
        {{"Mod ID: '", "Requested by: '"}, explainMissingMandatoryDependency},
        {{"Mod", "requires"}, explainModRequires},
    };
    return rules;
}

const auto matchRuleSet = [](const std::vector<ErrorRule>& rules, const std::string& msg) {
    for (const auto& rule : rules) {
        bool hit = true;
        for (const auto& needle : rule.needles) {
            if (msg.find(needle) == std::string::npos) {
                hit = false;
                break;
            }
        }
        if (hit) {
            return rule.explain(msg);
        }
    }
    return std::string();
};

// 累计错误文案的保留上限(只留尾部)。与实时控制台输出缓冲(65536)同一量级。
constexpr size_t kMaxAccumulatedBytes = 64 * 1024;

} // namespace

std::string CCGSLServerErrorHandler::detect(const std::string& errMsg)
{
    // 原来这里有个 m_lineCount <= 50 的上限(超出就**整段跳过**识别)。界面逐行调用
    // 看不出来 —— SwiftUI 侧每次 detect 都新建 handler,只喂一行;但
    // ccgsl.analyze_server_log 是"同一个 handler 喂尾部 400 行",于是第 50 行之后的
    // 报错全部漏判;实时控制台同一条 handler 也会在服务器输出满 50 行后彻底停止识别
    // (实测:关键错误在第 150/380 行的 400 行日志,修复前 0 条命中,修复后命中)。
    // 上限直接去掉:单行匹配是"先做几次子串查找,命中才跑正则",实测喂满 2000 行
    // 也只要几毫秒(见提交说明里的数字),而每个调用方本来就自己限了长度
    // (analyze 只取尾部 400 行、实时控制台一次一行)。
    m_lineCount += 1;
    std::string added;
    added += matchRuleSet(mainErrorRules(), errMsg);
    added += matchRuleSet(pluginErrorRules(), errMsg);
    // 累计文案只保留尾部 64KB:去掉行数上限后,一个狂刷同一条报错的服务端会让
    // m_msg 无限增长(旧代码被 50 行上限"顺带"挡住了)。message() 的用法都是
    // "退出时取最后的解释",留尾部正合适。
    m_msg += added;
    if (m_msg.size() > kMaxAccumulatedBytes) {
        m_msg.erase(0, m_msg.size() - kMaxAccumulatedBytes);
        // 别从半个 UTF-8 字符/半行处截断:丢掉第一个换行之前的内容。
        const size_t nl = m_msg.find('\n');
        if (nl != std::string::npos && nl + 1 < m_msg.size()) {
            m_msg.erase(0, nl + 1);
        }
    }
    return added;
}

} // namespace ccgsl
