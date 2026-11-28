#pragma once

#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <vector>

#include "nlohmann/json.hpp"

namespace ccgsl {

struct AiChatMessage {
    std::string role;
    std::string content;
};

// AI 对话会话(独立于 UI 页面):
// 对话任务在会话层发起与推进,切换页面/页面销毁都不会中断对话;
// 回到页面时从会话快照恢复全部状态(历史/流式/方案卡/busy)。
// 状态内部互斥保护;变更监听在发起线程触发,监听方自行 dispatch 到 UI 线程。
class CCGSLAiSession
{
public:
    static CCGSLAiSession& instance();

    // 快照(线程安全)。
    std::string sessionId() const;
    std::vector<AiChatMessage> history() const;
    std::string planJson() const;
    std::string opJson() const;    // 通用操作卡(写操作确认)
    bool busy() const;
    std::string streamBody() const; // 流式正文(已剥离过程叙述句)
    std::string streamFold() const; // 流式折叠区(思考+过程句)
    std::string toolStatus() const; // 当前工具调用状态(如「查询可用服务端核心」;空=无)
    bool planRetryUsed() const;

    // 变更通知:what 1=历史变化 2=流式增量 3=回复完成 4=busy 变化 5=方案卡/操作卡变化。
    using ChangeCb = std::function<void(int what)>;
    uint64_t addListener(ChangeCb cb);
    void removeListener(uint64_t token);

    // 回复失败通知(请求失败时触发,携带错误信息;监听方自行 dispatch 到 UI 线程)。
    using ReplyFailedCb = std::function<void(const std::string& err)>;
    void setReplyFailedCallback(ReplyFailedCb cb) { m_replyFailedCb = std::move(cb); }

    // 动作(任意线程调用安全;内部网络在后台线程)。
    void send(const std::string& text);  // 追加用户消息并发起对话
    void appendMessage(const std::string& role, const std::string& content); // 后台完成摘要等追加
    void clear();                        // 新会话(清历史并重新开始)
    void setPlanJson(const std::string& j); // 方案被接受后清空 / 被拒绝后清空
    void setOpJson(const std::string& j);   // 操作卡(同意/拒绝后清空)
    void loadPersisted();                // 从 chat_history.json 恢复(构造后调用一次)

    // 文本工具(供 UI 渲染复用;与页面无关)。
    static void parsePlanBlock(const std::string& raw, std::string& display, std::string& planJson);
    static void parseOpBlock(const std::string& raw, std::string& display, std::string& opJson);
    static void splitProcessText(const std::string& text, std::string& body, std::string& process);

private:
    CCGSLAiSession() = default;
    void persist(const std::string& role, const std::string& content);
    void fire(int what);
    void startChat();      // 发起一轮对话(内部)
    void recomputeStream();
    void onReplyInner(bool ok, const std::string& raw, const std::string& err);

    mutable std::mutex m_mutex;
    std::vector<AiChatMessage> m_history;
    std::string m_sessionId = "ccgsl-0";
    std::string m_planJson;
    std::string m_opJson;
    bool m_busy = false;
    bool m_planRetry = false;
    // 流式缓冲。
    std::string m_rawBuffer;
    std::string m_thinkBuffer;
    std::string m_toolBuffer;
    std::string m_bodyBuffer;
    std::string m_foldBuffer;
    std::string m_toolStatus; // 当前工具调用状态(右下角角标显示,不进聊天流)

    uint64_t m_token = 1;
    struct Listener {
        uint64_t token;
        ChangeCb cb;
    };
    std::vector<Listener> m_listeners;
    ReplyFailedCb m_replyFailedCb;
};

} // namespace ccgsl
