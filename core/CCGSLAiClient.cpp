#include "pch.h"
#include "CCGSLAiClient.h"

#include "CCGSLCommon.h"
#include "CCGSLConfigManager.h"
#include "CCGSLJsonSafe.h"
#include "CCGSLThreading.h"

#include <cctype>
#include <thread>
#include <vector>

namespace ccgsl {

namespace {

std::string normalizeBaseUrl(std::string url)
{
    url = trim(url);
    while (!url.empty() && url.back() == '/') {
        url.pop_back();
    }
    return url;
}

} // namespace

CCGSLAiClient &CCGSLAiClient::instance()
{
    static CCGSLAiClient client;
    return client;
}

void CCGSLAiClient::test(const std::string &baseUrl, const std::string &apiKey,
                         const std::string &model)
{
    post(baseUrl, apiKey, model, std::string(), "ping", 8);
}

void CCGSLAiClient::post(const std::string &baseUrl, const std::string &apiKey, const std::string &model,
                         const std::string &prompt, const std::string &userContent, int maxTokens)
{
    const std::string base = normalizeBaseUrl(baseUrl);
    const std::string url = base + "/chat/completions";
    const std::string apiKeyTrimmed = trim(apiKey);

    json messages = json::array();
    if (!prompt.empty()) {
        messages.push_back(json{{"role", "system"}, {"content", prompt}});
    }
    messages.push_back(json{{"role", "user"}, {"content", userContent}});

    const json body{
        {"model", trim(model)},
        {"messages", messages},
        {"max_tokens", maxTokens},
        {"temperature", 0},
    };

    runDetached([this, url, apiKeyTrimmed, body]() {
        winrt::init_apartment(winrt::apartment_type::multi_threaded);
        // 所有成败路径统一经 emitTestFinished 回调。
        const auto emitFinish = [this](bool ok, const std::string& err) {
            emitTestFinished(ok, err);
        };
        try {
            winrt::Windows::Web::Http::HttpClient client;
            winrt::Windows::Web::Http::HttpRequestMessage msg;
            msg.Method(winrt::Windows::Web::Http::HttpMethod::Post());
            msg.RequestUri(winrt::Windows::Foundation::Uri(utf8ToWide(url)));
            if (!apiKeyTrimmed.empty()) {
                msg.Headers().Append(L"Authorization", utf8ToWide("Bearer " + apiKeyTrimmed));
            }
            winrt::Windows::Web::Http::HttpStringContent content(
                utf8ToWide(body.dump()),
                winrt::Windows::Storage::Streams::UnicodeEncoding::Utf8,
                L"application/json");
            msg.Content(content);
            const auto response = client.SendRequestAsync(msg).get();
            const winrt::hstring respBodyW = response.Content().ReadAsStringAsync().get();
            const std::string dataStr = winrt::to_string(respBodyW);

            json obj;
            bool parsed = false;
            try {
                obj = json::parse(dataStr);
                parsed = obj.is_object();
            } catch (...) {
            }

            if (!response.IsSuccessStatusCode()) {
                std::string err = "HTTP " + std::to_string(static_cast<int>(response.StatusCode()));
                if (parsed) {
                    const json errObj = ccgsl::jget(obj, "error", json::object());
                    if (errObj.is_object() && errObj.contains("message")
                        && errObj["message"].is_string()) {
                        err = errObj["message"].get<std::string>();
                    }
                }
                emitFinish(false, err);
                return;
            }
            if (!parsed || ccgsl::jget(obj, "choices", json::array()).empty()) {
                emitFinish(false, "服务端返回空响应");
                return;
            }
            const json choices = ccgsl::jget(obj, "choices", json::array());
            if (!(choices.is_array() && !choices.empty() && choices[0].is_object())) {
                emitFinish(false, "服务端返回异常");
                return;
            }
            const json message = ccgsl::jget(choices[0], "message", json::object());
            const json contentJson = message.is_object()
                ? ccgsl::jget(message, "content", json())
                : json();
            if (!contentJson.is_string()) {
                emitFinish(false, "服务端返回无内容");
                return;
            }
            emitFinish(true, std::string());
        } catch (const winrt::hresult_error &e) {
            const std::string err = "0x" + [&]() {
                char buf[16];
                snprintf(buf, sizeof(buf), "%08X", static_cast<unsigned>(e.code()));
                return std::string(buf);
            }() + " " + winrt::to_string(e.message());
            emitFinish(false, err);
        } catch (const std::exception &e) {
            emitFinish(false, e.what());
        } catch (...) {
            emitFinish(false, "unknown");
        }
    });
}

} // namespace ccgsl
