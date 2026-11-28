#include "pch.h"
#include "CCGSLUpdateService.h"

#include "CCGSLCommon.h"
#include "CCGSLConfigManager.h"
#include "CCGSLFileUtils.h"
#include "CCGSLHttpDownload.h"
#include "CCGSLJsonSafe.h"
#include "CCGSLLogger.h"
#include "CCGSLServerProcess.h"
#include "CCGSLSyncHttp.h"
#include "CCGSLThreading.h"
#include "CCGSLVersion.h"
#include "CCGSLZipUtils.h"

#include <algorithm>
#include <filesystem>
#include <thread>
#include <vector>

#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Web.Http.h>

namespace ccgsl {

namespace {

// 当前版本(轮次号与交付 rNN 一致;发布新版本时 tag 用更大的轮次号)。
constexpr auto kCurrentVersion = "1.0.0.139";

// 同步 GET:统一走 ccgsl::syncHttpRequest(CCGSLSyncHttp.h 单一实现)。
std::string syncGet(const std::wstring& url, int timeoutSec)
{
    return ccgsl::syncHttpRequest(L"GET", url, std::string(), L"", timeoutSec,
                                  L"CCGSL/1.0 (Updater)");
}

// 可执行文件所在目录(应用根目录;数据目录 CCGSL/、Servers/ 等都在其下)。
std::string exeDir()
{
    wchar_t buf[MAX_PATH]{};
    const DWORD n = GetModuleFileNameW(nullptr, buf, MAX_PATH);
    if (n == 0 || n >= MAX_PATH) {
        return std::string();
    }
    std::wstring path(buf, n);
    const size_t pos = path.find_last_of(L"\\/");
    if (pos == std::wstring::npos) {
        return std::string();
    }
    return wideToUtf8(path.substr(0, pos));
}

} // namespace

CCGSLUpdateService &CCGSLUpdateService::instance()
{
    static CCGSLUpdateService service;
    return service;
}

std::string CCGSLUpdateService::currentVersion() const
{
    return kCurrentVersion;
}

void CCGSLUpdateService::check()
{
    runDetached([this]() {
        winrt::init_apartment(winrt::apartment_type::multi_threaded);
        const json r = checkSync();
        emitUpdateChecked(r.value("has_update", false),
                          r.value("latest", ""), r.value("current", ""),
                          r.value("asset_url", ""), r.value("error", ""));
    });
}

nlohmann::json CCGSLUpdateService::checkSync()
{
    const std::string repo = CCGSLConfigManager::instance().value(
        "Other", "updateRepo", "shanghai-xinchuang-and-network/ccgsl");
    const std::string base = CCGSLConfigManager::instance().value(
        "Other", "updateBase", "https://gitee.com");
    const std::string current = currentVersion();
    const auto fail = [&](const std::string& err) {
        return json{{"ok", false}, {"has_update", false}, {"latest", ""},
                    {"current", current}, {"asset_url", ""}, {"error", err}};
    };
    try {
        const std::string listUrl = base + "/api/v5/repos/" + repo
                                    + "/releases?per_page=100&page=1";
        const std::string body = syncGet(utf8ToWide(listUrl), 25);
        if (body.empty()) {
            return fail("无法访问发行版列表(检查网络或仓库设置)");
        }
        const json list = json::parse(body);
        if (!list.is_array() || list.empty()) {
            return fail("仓库还没有发布任何版本");
        }
        std::string bestTag;
        std::string bestId;
        std::string bestName;
        for (const auto& r : list) {
            const std::string tag = jsonString(r, "tag_name");
            if (tag.empty() || !bestTag.empty() && compareVersion(tag, bestTag) <= 0) {
                continue;
            }
            bestTag = tag;
            bestId = std::to_string(static_cast<long long>(r.value("id", 0)));
            bestName = jsonString(r, "name");
        }
        if (bestTag.empty()) {
            return fail("发行版列表缺少版本号");
        }
        if (compareVersion(bestTag, current) <= 0) {
            return json{{"ok", true}, {"has_update", false}, {"latest", bestTag},
                        {"current", current}, {"asset_url", ""}, {"error", ""}};
        }
        const std::string detailUrl =
            base + "/api/v5/repos/" + repo + "/releases/" + bestId;
        const std::string detail = syncGet(utf8ToWide(detailUrl), 25);
        std::string assetUrl;
        if (!detail.empty()) {
            try {
                const json d = json::parse(detail);
                const auto assets = d.value("assets", json::array());
                for (const auto& a : assets) {
                    const std::string name = jsonString(a, "name");
                    const std::string url = jsonString(a, "browser_download_url");
                    if (!url.empty() && toLower(name).find(".zip") != std::string::npos) {
                        assetUrl = url;
                        break;
                    }
                }
            } catch (...) {
            }
        }
        if (assetUrl.empty()) {
            return fail("发行版 " + bestTag + " 没有可用的 zip 附件");
        }
        CCGSL_LOG_INFO("update: found " + bestTag + " (" + (bestName.empty() ? std::string("-") : bestName) + ")");
        return json{{"ok", true}, {"has_update", true}, {"latest", bestTag},
                    {"current", current}, {"asset_url", assetUrl},
                    {"error", ""}, {"release_name", bestName}};
    } catch (const std::exception &e) {
        return fail(e.what());
    } catch (...) {
        return fail("unknown");
    }
}

void CCGSLUpdateService::applyUpdate(
    const std::string &version, const std::string &assetUrl,
    std::function<void(const std::string &phase, int percent, const std::string &detail)> progress,
    std::function<void(bool, const std::string &)> done)
{
    runDetached([this, version, assetUrl, progress = std::move(progress), done = std::move(done)]() {
        winrt::init_apartment(winrt::apartment_type::multi_threaded);
        CCGSL_LOG_INFO("update: apply worker start");
        const auto report = [&](const std::string& phase, int pct, const std::string& detail) {
            if (progress) {
                progress(phase, pct, detail);
            }
        };
        try {
            const std::string root = exeDir();
            CCGSL_LOG_INFO("update: exeDir=" + root);
            if (root.empty()) {
                report("error", 0, "无法确定应用目录");
                if (done) done(false, "无法确定应用目录");
                return;
            }
            const std::string staging = root + "\\.update";
            const std::string newDir = staging + "\\new";
            const std::string zipPath = staging + "\\update.zip";
            // 清理上次残留(上次更新失败留下的半成品)。
            removePath(staging);
            std::error_code ec;
            std::filesystem::create_directories(std::filesystem::path(utf8ToWide(newDir)), ec);

            // 1) 下载更新包。
            report("download", 0, "正在下载更新包…");
            HttpFileSpec spec;
            spec.url = assetUrl;
            spec.target = zipPath;
            spec.displayName = "CCGSL 更新包";
            spec.retries = 3;
            spec.slowStartSeconds = 30;
            spec.slowStartBytes = 64 * 1024;
            spec.progress = [&](int64_t received, int64_t total) {
                int pct = 0;
                if (total > 0) {
                    pct = static_cast<int>(received * 100 / total);
                }
                report("download", pct, "正在下载更新包… " + std::to_string(received / 1024 / 1024)
                                        + " / " + (total > 0 ? std::to_string(total / 1024 / 1024) : "?")
                                        + " MB");
            };
            std::string err;
            if (!httpDownloadFile(spec, &err)) {
                removePath(staging);
                report("error", 0, "下载失败");
                if (done) done(false, "下载更新包失败: " + err);
                return;
            }
            if (fileSize(zipPath) < 1024 * 1024) {
                removePath(staging);
                report("error", 0, "更新包不完整");
                if (done) done(false, "更新包不完整,请稍后重试");
                return;
            }

            // 2) 解压到暂存目录。
            report("extract", 100, "正在解压更新包…");
            const ZipExtractResult zr = extractZip(zipPath, newDir);
            if (!zr.ok) {
                removePath(staging);
                report("error", 0, "解压失败");
                if (done) done(false, "解压更新包失败: " + zr.error);
                return;
            }
            if (!fileExists(newDir + "\\CCGSL.exe")) {
                removePath(staging);
                report("error", 0, "更新包内容异常");
                if (done) done(false, "更新包内容异常(缺少 CCGSL.exe)");
                return;
            }

            // 3) 更新包就绪:由调用方启动 CCGSLUpdater.exe(原生 GUI
            //    进度窗口,不弹 CMD),主程序退出后更新器负责覆盖与重启。
            CCGSL_LOG_INFO("update: package staged for " + version);
            report("done", 100, "更新已就绪");
            if (done) done(true, staging);
        } catch (const std::exception &e) {
            report("error", 0, std::string("更新异常: ") + e.what());
            if (done) done(false, std::string("更新异常: ") + e.what());
        } catch (...) {
            report("error", 0, "更新异常(未知错误)");
            if (done) done(false, "更新异常(未知错误)");
        }
    });
}

bool CCGSLUpdateService::launchUpdater(const std::string &staging)
{
    try {
        const std::string root = exeDir();
        if (root.empty() || !fileExists(root + "\\CCGSLUpdater.exe")) {
            CCGSL_LOG_ERROR("update: CCGSLUpdater.exe missing in " + root);
            return false;
        }
        const std::wstring exeW = utf8ToWide(root + "\\CCGSLUpdater.exe");
        const std::wstring stagingW = utf8ToWide(staging);
        const std::wstring rootW = utf8ToWide(root);
        std::wstring cmdline = L"\"";
        cmdline += exeW;
        cmdline += L"\" \"";
        cmdline += stagingW;
        cmdline += L"\" \"";
        cmdline += rootW;
        cmdline += L"\" ";
        cmdline += std::to_wstring(static_cast<unsigned long>(GetCurrentProcessId()));
        STARTUPINFOW si{};
        si.cb = sizeof(si);
        PROCESS_INFORMATION pi{};
        std::vector<wchar_t> buf(cmdline.begin(), cmdline.end());
        buf.push_back(L'\0');
        const BOOL ok = CreateProcessW(exeW.c_str(), buf.data(), nullptr, nullptr, FALSE,
                                       CREATE_NO_WINDOW, nullptr, rootW.c_str(), &si, &pi);
        if (!ok) {
            return false;
        }
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
        CCGSL_LOG_INFO("update: CCGSLUpdater.exe launched");
        return true;
    } catch (...) {
        return false;
    }
}

void CCGSLUpdateService::cleanupStaging()
{
    // 上次更新后残留的暂存目录(apply.bat 无法删除自身所在目录,
    // 由下次启动兜底清理)。延迟 6 秒:更新脚本在启动新进程后还要
    // 几秒才退出(此时目录被占用,立即删除会失败)。
    runDetached([]() {
        std::this_thread::sleep_for(std::chrono::seconds(6));
        const std::string root = exeDir();
        if (!root.empty()) {
            removePath(root + "\\.update");
        }
    });
}

bool CCGSLUpdateService::anyServerRunning() const
{
    try {
        return !CCGSLServerProcess::instance().runningServers().empty();
    } catch (...) {
        return false;
    }
}

} // namespace ccgsl
