#include "pch.h"
#include "CCGSLSteamService.h"

#include "CCGSLAssetRepo.h"
#include "CCGSLCommon.h"
#include "CCGSLConfigManager.h"
#include "CCGSLFileUtils.h"
#include "CCGSLHttpDownload.h"
#include "CCGSLJsonSafe.h"
#include "CCGSLLogger.h"
#include "CCGSLServerManager.h"
#include "CCGSLSteamEgg.h"
#include "CCGSLSteamServerRegistry.h"
#include "CCGSLThreading.h"
#include "CCGSLZipUtils.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <regex>
#include <thread>
#include <tlhelp32.h>

namespace ccgsl {

#include "CCGSLSteamServiceDetail.h"

CCGSLSteamService &CCGSLSteamService::instance()
{
    static CCGSLSteamService service;
    return service;
}

std::string CCGSLSteamService::steamcmdDir() const
{
    const std::string custom = CCGSLConfigManager::instance().value("Steam", "steamCmdPath");
    return custom.empty() ? "CCGSL/SteamCMD" : custom;
}

bool CCGSLSteamService::isInstalled() const
{
    return fileExists(steamcmdDir() + "/steamcmd.exe");
}

void CCGSLSteamService::installSteamCmd()
{
    const std::string targetDir = steamcmdDir();
    std::error_code ec;
    std::filesystem::create_directories(fsPath(targetDir), ec);
    const std::string zipPath = targetDir + "/steamcmd.zip";
    m_installZipPath = zipPath;
    m_cancelInstall = false;

    runDetached([this, targetDir, zipPath]() {
        winrt::init_apartment(winrt::apartment_type::multi_threaded);
        bool ok = false;
        std::string err;
        try {
            winrt::Windows::Web::Http::HttpClient client;
            client.DefaultRequestHeaders().UserAgent().TryParseAdd(kUserAgent);
            winrt::Windows::Foundation::Uri uri(utf8ToWide(kSteamcmdUrl));
            const auto response = client.GetAsync(uri).get();
            if (!response.IsSuccessStatusCode()) {
                err = "HTTP " + std::to_string(static_cast<int>(response.StatusCode()));
            } else {
                // 宽路径直开:std::ofstream 的窄路径按 CP_ACP 转换,应用装在
                // 中文目录时 steamcmd.zip 写不出来("无法写入 ...")。
                FILE* file = nullptr;
                if (_wfopen_s(&file, fsPath(zipPath).c_str(), L"wb") != 0 || file == nullptr) {
                    err = "无法写入 " + zipPath;
                } else {
                    const auto stream = response.Content().ReadAsInputStreamAsync().get();
                    int64_t total = -1;
                    const auto len = response.Content().Headers().ContentLength();
                    if (len) {
                        total = len.Value();
                    }
                    int64_t received = 0;
                    winrt::Windows::Storage::Streams::Buffer buffer(64 * 1024);
                    for (;;) {
                        if (m_cancelInstall) {
                            fclose(file);
                            std::error_code e2;
                            std::filesystem::remove(fsPath(zipPath), e2);
                            emitInstalled(false, "用户取消");
                            return;
                        }
                        const auto read = stream.ReadAsync(
                            buffer, buffer.Capacity(),
                            winrt::Windows::Storage::Streams::InputStreamOptions::None).get();
                        if (read.Length() == 0) {
                            break;
                        }
                        fwrite(reinterpret_cast<const char *>(read.data()), 1, read.Length(), file);
                        received += read.Length();
                        emitInstallProgress(received, total);
                    }
                    fclose(file);
                    ok = true;
                }
            }
        } catch (const std::exception &e) {
            err = e.what();
        }
        if (!ok) {
            std::error_code e2;
            std::filesystem::remove(fsPath(zipPath), e2);
            emitInstalled(false, err);
            return;
        }
        // 解压(迁移到临时路径再落位,规避沙箱路径中毒)
        const std::string tempDir = targetDir + "_tmp_" + std::to_string(GetTickCount64());
        const ZipExtractResult r = extractZip(zipPath, tempDir);
        if (r.ok) {
            // 移动临时目录内容到目标目录
            std::error_code e2;
            for (const auto &e : std::filesystem::directory_iterator(fsPath(tempDir), e2)) {
                if (e2) {
                    break;
                }
                const std::string dest = targetDir + "/" + fsFileNameUtf8(e.path());
                if (e.is_directory()) {
                    std::filesystem::rename(e.path(), fsPath(dest), e2);
                } else {
                    std::filesystem::remove(fsPath(dest), e2);
                    std::filesystem::rename(e.path(), fsPath(dest), e2);
                }
            }
            std::filesystem::remove(fsPath(tempDir), e2);
        }
        std::error_code e3;
        std::filesystem::remove(fsPath(zipPath), e3);
        if (!r.ok) {
            emitInstalled(false, r.error);
            return;
        }
        // 引导器自更新(联网):steamcmd.zip 解压出的 steamcmd.exe 首次
        // 运行必须完成自更新,否则后续部署必然失败——安装阶段就给出
        // 明确提示,而不是等部署时才报错。
        std::string updateErr;
        if (!runSteamcmdSelfUpdate(targetDir, updateErr)) {
            emitInstalled(false, updateErr);
            return;
        }
        emitInstalled(true, "");
    });
}

void CCGSLSteamService::cancelInstallSteamCmd()
{
    m_cancelInstall = true;
}

// steamcmd 部署两阶段(在部署线程内执行):
// 1) 自更新检查:空运行 +quit,输出经管道实时显示,90 秒超时后终止进程树;
// 2) 部署主运行:最多 3 次尝试(Steam 匿名 appinfo 临时拒绝会偶发失败),
//    按输出判定失败并校验安装产物。
// 返回 (ok, lastError);取消/启动失败等状态经 m_deployCancelled /
// m_deployErrorReported 表达,结果回调与状态复位由 deploy() 统一收尾。

bool CCGSLSteamService::installHasGameFiles(const std::string &dir) const
{
    std::error_code ec;
    std::filesystem::directory_iterator it(std::filesystem::path(utf8ToWide(dir)), ec);
    if (ec) {
        return false;
    }
    for (const auto &e : it) {
        const std::string name = fsFileNameUtf8(e.path());
        // steamcmd 自产文件不算游戏产物。
        if (name == "steamapps" || name == "installscript.vdf") {
            continue;
        }
        return true; // 任何其他文件/目录都算真实下载内容
    }
    return false;
}

void CCGSLSteamService::parseProgressLine(const std::string &line)
{
    std::smatch m;
    // [ 45%] 正在检查可用更新… (steamcmd 自更新检查的百分比格式)
    static const std::regex reBracket(R"(\[\s*(\d+)\s*%\]\s*(.*))");
    if (std::regex_search(line, m, reBracket)) {
        emitDeployProgress(std::stod(m[1].str()), m[2].str());
        return;
    }
    // Update state (0x61) downloading, progress: 26.33 (4084232384 / 15513364630)
    static const std::regex re("progress:\\s*([\\d.]+)\\s*\\(\\s*(\\d+)\\s*/\\s*(\\d+)\\s*\\)");
    if (!std::regex_search(line, m, re)) {
        return;
    }
    // 进度条 0-100 映射:超出范围的值夹取(steamcmd 偶发 >100 的尖峰,
    // 直接设 Value 会抛「值不得大于最大值」异常)。
    const double percent = std::clamp(std::stod(m[1].str()), 0.0, 100.0);
    const int64_t received = std::stoll(m[2].str());
    const int64_t total = std::stoll(m[3].str());
    emitDeployProgress(percent, formatDecimal(percent) + "%  (" + ccgsl::humanBytes(received) + " / "
                                  + ccgsl::humanBytes(total) + ")");
}

std::string CCGSLSteamService::deployLogBuffer()
{
    std::lock_guard<std::mutex> lock(m_deployLogMutex);
    return m_deployLogBuf;
}

std::string CCGSLSteamService::deployStatusText()
{
    std::lock_guard<std::mutex> lock(m_deployStatusMutex);
    return m_deployLastStatus;
}

int64_t CCGSLSteamService::dirSize(const std::string &path) const
{
    int64_t total = 0;
    std::error_code ec;
    // path 是 UTF-8:必须转宽 path(直接传 std::string 会按 CP_ACP 解释,
    // 中文/emoji 安装目录下体积恒为 0)。
    const std::filesystem::path dirW = fsPath(path);
    if (!std::filesystem::is_directory(dirW, ec)) {
        return total;
    }
    for (const auto &entry : std::filesystem::recursive_directory_iterator(dirW, ec)) {
        if (ec) {
            break;
        }
        if (entry.is_regular_file()) {
            total += static_cast<int64_t>(entry.file_size(ec));
            if (ec) {
                ec.clear();
            }
        }
    }
    return total;
}

} // namespace ccgsl
