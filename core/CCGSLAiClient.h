/*
 * CCGSL - CoreCreateGameServerLauncher
 * OpenAI-compatible chat completions client (WinRT HttpClient).
 * Used by the "AI 服务器助手" settings card ("测试连接" ping test).
 */
#pragma once

#include <functional>
#include <string>

namespace ccgsl {

class CCGSLAiClient
{
public:
    static CCGSLAiClient &instance();

    // OpenAI 兼容协议: POST {base_url}/chat/completions
    void test(const std::string &baseUrl, const std::string &apiKey,
              const std::string &model);

    // 回调(camelCase 信号名 + Callback;后台线程触发)
    void setTestFinishedCallback(std::function<void(bool, const std::string &)> cb) { m_testFinishedCb = std::move(cb); }

private:
    CCGSLAiClient() = default;

    void post(const std::string &baseUrl, const std::string &apiKey, const std::string &model,
              const std::string &prompt, const std::string &userContent, int maxTokens);

    void emitTestFinished(bool ok, const std::string &error) { if (m_testFinishedCb) m_testFinishedCb(ok, error); }

    std::function<void(bool, const std::string &)> m_testFinishedCb;
};

} // namespace ccgsl
