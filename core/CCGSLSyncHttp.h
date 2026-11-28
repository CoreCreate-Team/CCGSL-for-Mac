/*
 * CCGSL - CoreCreateGameServerLauncher
 * 同步 HTTP 请求(单一实现:更新检查 GET 与基岩 wiki POST form 共用):
 * 带超时的 winrt HttpClient 封装;成功返回 body,失败/超时返回空串。
 */
#pragma once

#include "CCGSLCommon.h"

#include <chrono>
#include <mutex>
#include <string>

#if defined(_WIN32)
#else
// [macOS] 用 libcurl(系统自带)替代 winrt HttpClient:
//   · 语义完全一致:成功返回 body,失败/超时返回空串
//   · 支持 GET / POST(form 与 JSON 由 contentType 区分)
#include <curl/curl.h>
#endif

namespace ccgsl {

// method: "GET" / "POST"。bodyUtf8/contentType 仅 POST 使用(可空)。
inline std::string syncHttpRequest(const std::wstring& method, const std::wstring& url,
                                   const std::string& bodyUtf8, const std::wstring& contentType,
                                   int timeoutSec, const wchar_t* userAgent)
{
#if !defined(_WIN32)
    // [macOS] libcurl 实现。返回值语义与 Windows 分支一致:失败/超时返回空串。
    struct Buf {
        std::string data;
    } buf;
    const auto writeCb = [](char* ptr, size_t size, size_t nmemb, void* userdata) -> size_t {
        auto* b = static_cast<Buf*>(userdata);
        b->data.append(ptr, size * nmemb);
        return size * nmemb;
    };
    static std::once_flag curlOnce;
    std::call_once(curlOnce, [] { curl_global_init(CURL_GLOBAL_DEFAULT); });
    CURL* curl = curl_easy_init();
    if (curl == nullptr) {
        return std::string();
    }
    const std::string urlUtf8 = wideToUtf8(url);
    curl_easy_setopt(curl, CURLOPT_URL, urlUtf8.c_str());
    curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(curl, CURLOPT_MAXREDIRS, 10L);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, static_cast<long>(timeoutSec));
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, static_cast<long>(timeoutSec));
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, +writeCb);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &buf);
    if (userAgent != nullptr) {
        curl_easy_setopt(curl, CURLOPT_USERAGENT, wideToUtf8(userAgent).c_str());
    }
    if (method == L"POST") {
        curl_easy_setopt(curl, CURLOPT_POST, 1L);
        curl_easy_setopt(curl, CURLOPT_POSTFIELDS, bodyUtf8.c_str());
        curl_easy_setopt(curl, CURLOPT_POSTFIELDSIZE, static_cast<long>(bodyUtf8.size()));
        const std::string ctype = wideToUtf8(contentType);
        if (!ctype.empty()) {
            struct curl_slist* headers = nullptr;
            headers = curl_slist_append(headers, ("Content-Type: " + ctype).c_str());
            curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
            const CURLcode rc = curl_easy_perform(curl);
            curl_slist_free_all(headers);
            curl_easy_cleanup(curl);
            return rc == CURLE_OK ? buf.data : std::string();
        }
    }
    const CURLcode rc = curl_easy_perform(curl);
    curl_easy_cleanup(curl);
    return rc == CURLE_OK ? buf.data : std::string();
#else
    try {
        winrt::Windows::Web::Http::HttpClient client;
        client.DefaultRequestHeaders().UserAgent().TryParseAdd(userAgent);
        winrt::Windows::Web::Http::HttpRequestMessage msg;
        msg.RequestUri(winrt::Windows::Foundation::Uri(url));
        if (method == L"POST") {
            msg.Method(winrt::Windows::Web::Http::HttpMethod::Post());
            msg.Content(winrt::Windows::Web::Http::HttpStringContent(
                winrt::hstring(utf8ToWide(bodyUtf8)),
                winrt::Windows::Storage::Streams::UnicodeEncoding::Utf8,
                contentType));
        } else {
            msg.Method(winrt::Windows::Web::Http::HttpMethod::Get());
        }
        auto async = client.SendRequestAsync(msg);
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
#endif
}

} // namespace ccgsl
