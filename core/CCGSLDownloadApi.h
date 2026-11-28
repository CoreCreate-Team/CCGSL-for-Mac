/*
 * CCGSL - CoreCreateGameServerLauncher
 * Download-source API service. Uses WinRT HttpClient on background threads.
 */
#pragma once

#include <functional>
#include <string>
#include <utility>
#include <vector>

#include "nlohmann/json.hpp"

namespace ccgsl {

using json = nlohmann::json;

class CCGSLDownloadApi
{
public:
    static CCGSLDownloadApi& instance();

    // FastMirror: https://download.fastmirror.net/api/v3
    void fetchFastMirrorCores();
    void fetchFastMirrorBuilds(const std::string& name, const std::string& mcVersion);

    // 创云镜像: https://www.coremirrors.com/api/v1 (mcjars 风格 API)
    void fetchCoreyunCores();
    void fetchCoreyunVersions(const std::string& type);
    void fetchCoreyunBuilds(const std::string& type, const std::string& mcVersion);

    // MCSL-Sync: https://sync-api.mcsl.com.cn/core
    void fetchMcsSyncCores();
    void fetchMcsSyncVersions(const std::string& coreType);
    void fetchMcsSyncBuilds(const std::string& coreType, const std::string& mcVersion);
    void fetchMcsSyncBuildDetails(const std::string& coreType, const std::string& mcVersion,
                                  const std::string& build);

    // Polars: https://mirror.polars.cc/api/query/minecraft/core
    void fetchPolarsCores();
    void fetchPolarsVersions(const std::string& coreType);

    // AList sources (rainyun / java)
    void fetchAlistDir(const std::string& source, const std::string& path);

    // 通用 JSON GET(模组/插件页等)。回调在工作线程;响应解析失败时
    // 回调收到 {"__error": 说明}。
    void fetchJson(const std::wstring& url, std::function<void(const json&)> onDone);
    void fetchJsonHeaders(const std::wstring& url,
                          const std::vector<std::pair<std::wstring, std::wstring>>& headers,
                          std::function<void(const json&)> onDone);
    // 空请求体 POST(MCIM 简介翻译等)。
    void postJsonEmpty(const std::wstring& url, std::function<void(const json&)> onDone);
    // JSON 请求体 POST(OpenList 等)。
    void postJsonBody(const std::wstring& url, const json& body, std::function<void(const json&)> onDone);

    // Callbacks (fired from background threads; marshal in the UI layer).
    using CoresCallback = std::function<void(const json&)>;
    using VersionsCallback = std::function<void(const json&)>;
    using BuildsCallback = std::function<void(const json&)>;
    using ApiErrorCallback = std::function<void(const std::string& api, const std::string& error)>;

    void setFastMirrorCoresCallback(CoresCallback cb) { m_fmCoresCb = std::move(cb); }
    void setFastMirrorBuildsCallback(std::function<void(const std::string&, const std::string&, const json&)> cb) { m_fmBuildsCb = std::move(cb); }
    void setCoreyunCoresCallback(CoresCallback cb) { m_cyCoresCb = std::move(cb); }
    void setCoreyunVersionsCallback(std::function<void(const std::string&, const json&)> cb) { m_cyVersionsCb = std::move(cb); }
    void setCoreyunBuildsCallback(std::function<void(const std::string&, const std::string&, const json&)> cb) { m_cyBuildsCb = std::move(cb); }
    void setMcsSyncCoresCallback(CoresCallback cb) { m_msCoresCb = std::move(cb); }
    void setMcsSyncVersionsCallback(std::function<void(const std::string&, const json&)> cb) { m_msVersionsCb = std::move(cb); }
    void setMcsSyncBuildsCallback(std::function<void(const std::string&, const std::string&, const json&)> cb) { m_msBuildsCb = std::move(cb); }
    void setMcsSyncBuildDetailCallback(std::function<void(const std::string&, const std::string&, const std::string&, const std::string&)> cb) { m_msDetailCb = std::move(cb); }
    void setPolarsCoresCallback(CoresCallback cb) { m_polarsCoresCb = std::move(cb); }
    void setPolarsVersionsCallback(std::function<void(const std::string&, const json&)> cb) { m_polarsVersionsCb = std::move(cb); }
    void setAlistDirCallback(std::function<void(const std::string&, const std::string&, const json&)> cb) { m_alistCb = std::move(cb); }
    void setApiErrorCallback(ApiErrorCallback cb) { m_errorCb = std::move(cb); }

private:
    CCGSLDownloadApi() = default;

    void runAsync(std::function<void()> fn);
    void getJson(const std::wstring& url, const std::string& api, std::function<void(const json&)> onDone);
    void postJson(const std::wstring& url, const json& body, const std::string& api, std::function<void(const json&)> onDone);

    CoresCallback m_fmCoresCb;
    std::function<void(const std::string&, const std::string&, const json&)> m_fmBuildsCb;
    CoresCallback m_cyCoresCb;
    std::function<void(const std::string&, const json&)> m_cyVersionsCb;
    std::function<void(const std::string&, const std::string&, const json&)> m_cyBuildsCb;
    CoresCallback m_msCoresCb;
    std::function<void(const std::string&, const json&)> m_msVersionsCb;
    std::function<void(const std::string&, const std::string&, const json&)> m_msBuildsCb;
    std::function<void(const std::string&, const std::string&, const std::string&, const std::string&)> m_msDetailCb;
    CoresCallback m_polarsCoresCb;
    std::function<void(const std::string&, const json&)> m_polarsVersionsCb;
    std::function<void(const std::string&, const std::string&, const json&)> m_alistCb;
    ApiErrorCallback m_errorCb;
};

} // namespace ccgsl
