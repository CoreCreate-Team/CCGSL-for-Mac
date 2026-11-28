#include "pch.h"
#include "CCGSLAiSession.h"

#include <algorithm>
#include <cctype>
#include <functional>
#include <regex>

#include "CCGSLCommon.h"
#include "CCGSLConfigManager.h"
#include "CCGSLFileUtils.h"
#include "CCGSLLocalAgent.h"
#include "CCGSLLogger.h"

namespace ccgsl {

namespace {

constexpr auto kChatHistoryFile = "CCGSL/AI/chat_history.json";

bool isBlankText(const std::string& s)
{
    return std::all_of(s.begin(), s.end(),
                       [](unsigned char c) { return std::isspace(c) != 0; });
}

std::string trimCopy(const std::string& s)
{
    const auto notSpace = [](unsigned char c) { return std::isspace(c) == 0; };
    std::string t = s;
    t.erase(t.begin(), std::find_if(t.begin(), t.end(), notSpace));
    t.erase(std::find_if(t.rbegin(), t.rend(), notSpace).base(), t.end());
    return t;
}

// 解析 [CCGSL_TAG] … [/CCGSL_TAG] 块(跨行,多个块取第一个合法块):
// 单一实现供 PLAN 与 OP 两类操作块共用。容错 = 剥 markdown 代码围栏 +
// 修尾逗号;validate 通过则输出块内 JSON 文本,display 返回剥掉该块的
// 正文。
void extractTaggedJsonBlock(const std::string& raw, const std::regex& tagRe,
                            const std::function<bool(const nlohmann::json&)>& validate,
                            std::string& display, std::string& jsonOut)
{
    display = raw;
    jsonOut.clear();
    try {
        std::sregex_iterator it(raw.begin(), raw.end(), tagRe);
        const std::sregex_iterator end;
        for (; it != end; ++it) {
            std::string t = trimCopy((*it)[1].str());
            if (t.size() >= 6 && t.rfind("```", 0) == 0) {
                const size_t nl = t.find('\n');
                if (nl != std::string::npos) {
                    t = t.substr(nl + 1);
                    const size_t fence = t.rfind("```");
                    if (fence != std::string::npos) {
                        t = t.substr(0, fence);
                    }
                    t = trimCopy(t);
                }
            }
            t = std::regex_replace(t, std::regex(R"(,\s*\})"), "}");
            t = std::regex_replace(t, std::regex(R"(,\s*\])"), "]");
            try {
                const auto doc = nlohmann::json::parse(t);
                if (validate(doc)) {
                    jsonOut = t;
                    break;
                }
            } catch (...) {
            }
        }
        display = std::regex_replace(raw, tagRe, "");
    } catch (...) {
    }
}

bool isProcessLine(const std::string& rawLine)
{
    const std::string t = trimCopy(rawLine);
    if (t.empty() || t.size() > 120) {
        return false;
    }
    if (t[0] == '#' || t[0] == '*' || t[0] == '-' || t[0] == '|'
        || t[0] == '>' || t[0] == '`') {
        return false;
    }
    if (t.find("[CCGSL_PLAN]") != std::string::npos) {
        return false;
    }
    static const std::vector<std::regex> kProc = {
        std::regex(R"(^让我(先)?(查|检查|分析|看看|搜索|获取|调用|确认|梳理|思考|读取|核实))"),
        std::regex(R"(^我先(查|检查|分析|调用|确认|思考|看看|搜索|读取|获取|规划|梳理|核实))"),
        std::regex(R"(^我先(来|要|准备)?(查|检查|调用|连接|搜索|读取|分析|获取|核实|规划|思考|看看))"),
        std::regex(R"(^我(需要|准备|正在|尝试|重试|来)(先)?(查|检查|调用|连接|搜索|读取|分析|获取|核实|规划))"),
        std::regex(R"(^(正在|稍等|请稍等|等我一?下|马上))"),
        std::regex(R"(工具.{0,10}(无法连接|不可用|超时|失败|无响应|暂时))"),
        std::regex(R"((检测|检查|查询|调用|连接|下载|安装|搜索|读取|分析|获取|请求).{0,6}(超时|失败|无法|不可用|无响应|中断)(了)?)"),
        std::regex(R"(^我重试|^重试一下|^再试一次)"),
        std::regex(R"((调用|查询|检查|读取|搜索|连接)(了|过)?(ccgsl\.)?[a-z_]+(工具|接口)?)"),
    };
    for (const auto& re : kProc) {
        if (std::regex_search(t, re)) {
            return true;
        }
    }
    return false;
}

} // namespace

CCGSLAiSession& CCGSLAiSession::instance()
{
    static CCGSLAiSession s;
    return s;
}

std::string CCGSLAiSession::sessionId() const
{
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_sessionId;
}

std::vector<AiChatMessage> CCGSLAiSession::history() const
{
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_history;
}

std::string CCGSLAiSession::planJson() const
{
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_planJson;
}

std::string CCGSLAiSession::opJson() const
{
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_opJson;
}

bool CCGSLAiSession::busy() const
{
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_busy;
}

std::string CCGSLAiSession::streamBody() const
{
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_bodyBuffer;
}

std::string CCGSLAiSession::streamFold() const
{
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_foldBuffer;
}

bool CCGSLAiSession::planRetryUsed() const
{
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_planRetry;
}

uint64_t CCGSLAiSession::addListener(ChangeCb cb)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    const uint64_t token = m_token++;
    m_listeners.push_back({token, std::move(cb)});
    return token;
}

void CCGSLAiSession::removeListener(uint64_t token)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    m_listeners.erase(
        std::remove_if(m_listeners.begin(), m_listeners.end(),
                       [token](const Listener& l) { return l.token == token; }),
        m_listeners.end());
}

void CCGSLAiSession::fire(int what)
{
    std::vector<ChangeCb> cbs;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        for (const auto& l : m_listeners) {
            cbs.push_back(l.cb);
        }
    }
    for (const auto& cb : cbs) {
        try {
            cb(what);
        } catch (...) {
        }
    }
}

void CCGSLAiSession::persist(const std::string& role, const std::string& content)
{
    try {
        const std::string sid = sessionId();
        nlohmann::json msgs = nlohmann::json::array();
        for (const auto& m : history()) {
            msgs.push_back({{"role", m.role}, {"content", m.content}});
        }
        writeFile(dataPath(kChatHistoryFile),
                  nlohmann::json{{"session_id", sid}, {"messages", msgs}}.dump());
    } catch (...) {
    }
}

// 解析 [CCGSL_PLAN] … [/CCGSL_PLAN] 方案块(跨行)。
// 容错:剥 markdown 代码围栏、去尾逗号、多个块取第一个合法块。
void CCGSLAiSession::parsePlanBlock(const std::string& raw, std::string& display,
                                    std::string& planJson)
{
    static const std::regex kPlan(R"(\[CCGSL_PLAN\]([\s\S]*?)\[/CCGSL_PLAN\])");
    extractTaggedJsonBlock(raw, kPlan, [](const nlohmann::json& doc) {
        return doc.is_object() && doc.contains("server_name")
               && doc["server_name"].is_string();
    }, display, planJson);
}

// 过程叙述句启发式折叠(句级切分)。
void CCGSLAiSession::splitProcessText(const std::string& text, std::string& body,
                                      std::string& process)
{
    body.clear();
    process.clear();
    std::vector<std::string> bodyParts, procParts;
    size_t start = 0;
    while (start <= text.size()) {
        const size_t nl = text.find('\n', start);
        const std::string line = (nl == std::string::npos)
                                     ? text.substr(start)
                                     : text.substr(start, nl - start);
        const std::string t = trimCopy(line);
        const bool structural = t.empty() || t[0] == '#' || t[0] == '*'
            || t[0] == '-' || t[0] == '|' || t[0] == '>' || t[0] == '`';
        if (structural || t.find("http") != std::string::npos) {
            bodyParts.push_back(line);
        } else {
            size_t s0 = 0;
            size_t i = 0;
            while (i + 2 < line.size()) {
                const unsigned char c = static_cast<unsigned char>(line[i]);
                const unsigned char c1 = static_cast<unsigned char>(line[i + 1]);
                const unsigned char c2 = static_cast<unsigned char>(line[i + 2]);
                const bool cut = (c == 0xE3 && c1 == 0x80 && c2 == 0x82)
                    || (c == 0xEF && c1 == 0xBC
                        && (c2 == 0x81 || c2 == 0x9B || c2 == 0x9F));
                if (cut) {
                    const std::string sent = trimCopy(line.substr(s0, i + 3 - s0));
                    if (!sent.empty()) {
                        (isProcessLine(sent) ? procParts : bodyParts).push_back(sent);
                    }
                    s0 = i + 3;
                    i += 3;
                    continue;
                }
                ++i;
            }
            if (s0 < line.size()) {
                const std::string sent = trimCopy(line.substr(s0));
                if (!sent.empty()) {
                    (isProcessLine(sent) ? procParts : bodyParts).push_back(sent);
                }
            }
        }
        if (nl == std::string::npos) {
            break;
        }
        start = nl + 1;
    }
    const auto join = [](const std::vector<std::string>& v) {
        std::string s;
        for (size_t i = 0; i < v.size(); ++i) {
            if (i) {
                s += '\n';
            }
            s += v[i];
        }
        return s;
    };
    body = join(bodyParts);
    process = join(procParts);
    if (isBlankText(body) && !process.empty()) {
        body = text;
        process.clear();
    }
}

void CCGSLAiSession::loadPersisted()
{
    std::lock_guard<std::mutex> lock(m_mutex);
    m_history.clear();
    m_sessionId = "ccgsl-" + std::to_string(GetTickCount64());
    m_planJson.clear();
    m_planRetry = false;
    m_rawBuffer.clear();
    m_thinkBuffer.clear();
    m_toolBuffer.clear();
    m_bodyBuffer.clear();
    m_foldBuffer.clear();
    try {
        const std::string raw = readFile(dataPath(kChatHistoryFile));
        if (!raw.empty()) {
            const auto doc = nlohmann::json::parse(raw);
            if (doc.is_object()) {
                m_sessionId = doc.value("session_id", m_sessionId);
                const auto msgs = doc.value("messages", nlohmann::json::array());
                if (msgs.is_array()) {
                    for (const auto& m : msgs) {
                        if (m.is_object()) {
                            m_history.push_back(
                                {m.value("role", "user"), m.value("content", "")});
                        }
                    }
                }
            }
        }
    } catch (...) {
    }
}

std::string CCGSLAiSession::toolStatus() const
{
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_toolStatus;
}

void CCGSLAiSession::recomputeStream()
{
    std::string body, proc;
    splitProcessText(m_rawBuffer, body, proc);
    m_bodyBuffer = body;
    std::string fold;
    if (!m_thinkBuffer.empty()) {
        fold += m_thinkBuffer;
    }
    if (!proc.empty()) {
        if (!fold.empty()) {
            fold += '\n';
        }
        fold += proc;
    }
    m_foldBuffer = fold;
}

void CCGSLAiSession::send(const std::string& text)
{
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_busy) {
            return;
        }
        m_busy = true;
        m_planJson.clear();
        m_opJson.clear();
        m_planRetry = false;
        m_rawBuffer.clear();
        m_thinkBuffer.clear();
        m_toolBuffer.clear();
        m_bodyBuffer.clear();
        m_foldBuffer.clear();
        m_toolStatus.clear();
        m_history.push_back({"user", text});
        if (m_history.size() > 40) {
            m_history.erase(m_history.begin(), m_history.begin() + 2);
        }
    }
    persist("user", text);
    fire(1);
    fire(4);
    fire(5);
    startChat();
}

void CCGSLAiSession::appendMessage(const std::string& role, const std::string& content)
{
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_history.push_back({role, content});
        if (m_history.size() > 40) {
            m_history.erase(m_history.begin(), m_history.begin() + 2);
        }
    }
    persist(role, content);
    fire(1);
}

void CCGSLAiSession::clear()
{
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_busy) {
            return; // 对话中不允许清空(避免历史与进行中任务撕裂)。
        }
        m_history.clear();
        m_sessionId = "ccgsl-" + std::to_string(GetTickCount64());
        m_planJson.clear();
        m_opJson.clear();
        m_planRetry = false;
        m_rawBuffer.clear();
        m_thinkBuffer.clear();
        m_toolBuffer.clear();
        m_bodyBuffer.clear();
        m_foldBuffer.clear();
    }
    persist("user", "");
    fire(1);
    fire(4);
    fire(5);
}

void CCGSLAiSession::setPlanJson(const std::string& j)
{
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_planJson = j;
    }
    fire(5);
}

void CCGSLAiSession::setOpJson(const std::string& j)
{
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_opJson = j;
    }
    fire(5);
}

// 解析 [CCGSL_OP] … [/CCGSL_OP] 操作卡(写操作确认):title/summary/tools。
// 容错:大小写不敏感、剥 markdown 代码围栏、修尾逗号。
void CCGSLAiSession::parseOpBlock(const std::string& raw, std::string& display,
                                  std::string& opJson)
{
    static const std::regex kOp(
        R"(\[[Cc][Cc][Gg][Ss][Ll]_[Oo][Pp]\]([\s\S]*?)\[\/[Cc][Cc][Gg][Ss][Ll]_[Oo][Pp]\])");
    extractTaggedJsonBlock(raw, kOp, [](const nlohmann::json& doc) {
        return doc.is_object() && doc.contains("title") && doc["title"].is_string()
               && doc.contains("tools") && doc["tools"].is_array()
               && !doc["tools"].empty();
    }, display, opJson);
}

void CCGSLAiSession::startChat()
{
    std::vector<AiChatMessage> historyCopy;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        historyCopy = m_history;
    }
    if (ccgsl::aiUsingOfficialServer() && !ccgsl::aiTermsAccepted()) {
        onReplyInner(true,
                     "使用官方 AI 服务需先接受《CCGSL AI服务条款》。"
                     "请在 AI 开服页重新发送并点击「接受并继续」,"
                     "或在设置 → AI 服务器助手中填写自己的 OpenAI 兼容服务信息。",
                     std::string());
        return;
    }
    std::thread local([historyCopy]() {
        try {
            runLocalAgentLoop(
                historyCopy,
                [](const std::string& kind, const std::string& text) {
                    auto& self = instance();
                    {
                        std::lock_guard<std::mutex> lock(self.m_mutex);
                        if (kind == "thinking") {
                            self.m_thinkBuffer += text;
                            self.m_toolStatus.clear();
                        } else if (kind == "tool") {
                            // 工具调用状态只进输入栏角标,不进聊天流。
                            self.m_toolStatus = text;
                        } else if (kind == "progress") {
                            self.m_toolStatus.clear();
                        } else {
                            self.m_rawBuffer += text;
                            self.m_toolStatus.clear();
                        }
                        self.recomputeStream();
                    }
                    self.fire(2);
                },
                [](bool ok, const std::string& textOut, const std::string& err) {
                    instance().onReplyInner(ok, textOut, err);
                });
        } catch (...) {
            try {
                instance().onReplyInner(false, std::string(),
                                        "本地 AI 循环发生异常(请查看日志)");
            } catch (...) {
            }
        }
    });
    local.detach();
}

void CCGSLAiSession::onReplyInner(bool ok, const std::string& raw, const std::string& err)
{
    std::string planJson;
    std::string opJson;
    bool needRetry = false;
    std::string retryHint;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_busy = false;
        m_rawBuffer.clear();
        m_thinkBuffer.clear();
        m_toolStatus.clear();
        m_toolBuffer.clear();
        m_bodyBuffer.clear();
        m_foldBuffer.clear();
        if (!ok) {
            m_history.push_back({"assistant", "请求失败:" + err});
        } else {
            m_history.push_back({"assistant", raw});
        }
        if (m_history.size() > 40) {
            m_history.erase(m_history.begin(), m_history.begin() + 2);
        }
        if (ok) {
            std::string display;
            parsePlanBlock(raw, display, planJson);
            if (!planJson.empty()) {
                m_planJson = planJson;
                m_opJson.clear();
            } else {
                std::string displayOp;
                parseOpBlock(raw, displayOp, opJson);
                if (!opJson.empty()) {
                    m_opJson = opJson;
                    m_planJson.clear();
                } else if (!m_planRetry) {
                    static const std::regex kPlanTag(
                        R"(\[[Cc][Cc][Gg][Ss][Ll]_[Pp][Ll][Aa][Nn]\])");
                    static const std::regex kOpTag(
                        R"(\[[Cc][Cc][Gg][Ss][Ll]_[Oo][Pp]\])");
                    const bool hasPlan = std::regex_search(raw, kPlanTag);
                    const bool hasOp = std::regex_search(raw, kOpTag);
                    if (hasPlan || hasOp) {
                        // 方案块/操作卡格式错误:自动纠错一轮(仅一次)。
                        needRetry = true;
                        m_planRetry = true;
                        retryHint = hasOp ? "操作卡" : "方案块";
                    }
                }
            }
        }
    }
    persist("assistant", ok ? raw : ("请求失败:" + err));
    fire(4);
    fire(1);
    if (!planJson.empty() || !opJson.empty()) {
        fire(5);
    }
    // 请求失败通知(UI 层据此弹官方服务器提示;锁外调用)。
    if (!ok) {
        ReplyFailedCb failedCb;
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            failedCb = m_replyFailedCb;
        }
        if (failedCb) {
            try {
                failedCb(err);
            } catch (...) {
            }
        }
    }
    if (needRetry) {
        const std::string fixText =
            "你刚才输出的" + retryHint + "格式错误,客户端无法解析。请重新输出完整的 "
            "[CCGSL_PLAN]…[/CCGSL_PLAN] 方案块(含 server_name/mc_version/loader)"
            "或 [CCGSL_OP]…[/CCGSL_OP] 操作卡(含 title/summary/tools),JSON 必须合法。";
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            m_busy = true;
            m_history.push_back({"user", fixText});
        }
        persist("user", fixText);
        fire(1);
        fire(4);
        startChat();
    }
}

} // namespace ccgsl
