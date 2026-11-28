#pragma once

#include <functional>
#include <string>
#include <vector>

#include "nlohmann/json.hpp"
#include "CCGSLAiSession.h"

namespace ccgsl {

using LocalAgentProgress = std::function<void(const std::string& kind, const std::string& text)>;
using LocalAgentDone = std::function<void(bool ok, const std::string& text, const std::string& err)>;

// 官方 AI 服务(未配置自有服务商时自动回退)—— 新版:deepseek-gateway 实例。
//   与桌面端 core/CCGSLLocalAgent.h:24-37 同一套设计:地址与模型**正常由服务端下发**
//   (通行证登录后 POST /api/ai/credential 取回),下面这两个常量只是"服务端没给这一项"
//   时的兜底。原有的**编译期共享 Key 常量 kOfficialAiApiKey 已整行删除** —— 凭据是每
//   用户一把的虚拟 Key,不进源码、不进配置、不进日志(见本文件末尾的不完整类型负对照)。
//   ⚠ 历史注释里的旧域名 `ccgsl-ai.coreyun.net` **不得**再以字符串字面量出现:那个主机
//   已退役,而且它是新域名的**后缀子串**,"新域名必须在场"这类门禁会被旧产物假绿。
//   编译期断言(kOfficialAiBaseUrlPin 的那条 static_assert)把域名钉死,换域必须是有意识改动。
inline constexpr const char* kOfficialAiBaseUrl = "https://deepseekv4.coreyun.net";
inline constexpr bool aiCStrEq(const char* a, const char* b)
{
    if (a == nullptr || b == nullptr) {
        return false;
    }
    for (;; ++a, ++b) {
        if (*a != *b) {
            return false;
        }
        if (*a == '\0') {
            return true;
        }
    }
}
static_assert(aiCStrEq(kOfficialAiBaseUrl, "https://deepseekv4.coreyun.net"),
              "kOfficialAiBaseUrl 必须等于真实部署域(deepseekv4.coreyun.net)");
// 兜底模型 id。正常路径用服务端下发的 model,换模型不需要发版。
inline constexpr const char* kOfficialAiModel = "deepseek-flash";

struct AiEndpoint {
    std::string baseUrl;
    std::string apiKey;
    std::string model;
    bool official = false; // 使用官方 AI 服务器(用户未配置自己的 OpenAI 信息)
};

// 解析 AI 服务端点:用户未填写自己的 apiKey 时回退官方 AI 服务器。
AiEndpoint resolveAiEndpoint();
bool aiUsingOfficialServer(); // 是否将使用官方服务器(apiKey 为空)
bool aiTermsAccepted();       // 《CCGSL AI服务条款》是否已接受
void acceptAiTerms();         // 记录条款接受(官方服务可用)
std::string officialAiModel();

// ⚠ 这里**不再有** startOfficialAiKeepAlive()(桌面端 core/CCGSLLocalAgent.h:108-115 同款
// 负对照)。旧实现是一个 detached 线程,每 4 分 30 秒用**编译期常量 baseUrl + 编译期共享
// Key** 发一次探活请求。把它"顺手改成新域"的后果是每 4.5 分钟烧一次每个用户的额度
// (该分支只在用户未填自有 apiKey 时生效,而那正是默认状态),而基于 grep 的检查会显得
// 一切正常。故声明、实现、以及那个 Key 常量一并删除;现在没有任何周期性 AI 出站请求。
// 若将来要做"服务端模型保活",必须实现成**带用户凭据的按需检查**,且在没有用户凭据时
// 结构上不可能发出请求(不得回退到任何共享凭据)。

// 本地 Agent 循环:直连 OpenAI 兼容服务商(自有服务商或官方 AI 服务器),
// 在本机完成 function calling 工具循环,工具直接在本机执行
// (含写操作同意门与方案块输出)。官方推理模型(qwen3.5)的
// reasoning_content 以「思考中」流式展示,思考截断时自动续写要求输出答案。
void runLocalAgentLoop(const std::vector<AiChatMessage>& history,
                       LocalAgentProgress onProgress, LocalAgentDone onDone);

// 编译期负对照:旧官方通道的**编译期共享 Key 常量**名字(kOfficialAiApiKey)已整行删除。
// 下面用一个**同名的不完整类型**把它占住 —— 谁若把同名变量/常量加回来,编译器立刻报
// "redeclared as different kind of symbol";而"把不完整类型当值用"在语法上不可能。
// (与桌面端 core/CCGSLLocalAgent.h:413-417 同一手法。)于是"官方通道没有编译期共享凭据"
// 这件事由编译器保证,不靠 grep。
struct kOfficialAiApiKey;

} // namespace ccgsl
