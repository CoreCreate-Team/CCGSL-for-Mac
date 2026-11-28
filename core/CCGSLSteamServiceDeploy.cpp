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

std::pair<bool, std::string> CCGSLSteamService::runSteamcmdDeployPhases(
    const std::string& appid, const std::string& installAbs,
    const std::vector<std::wstring>& wargs, const std::wstring& cwd, const std::wstring& exeW)
{
    // steamcmd 首次运行会自更新并重启自身,真实会话会脱离本管道,
    // 导致我们把自更新启动器的退出码(0)误报为部署成功。先用一次
    // 空运行(+quit)让自更新落地,再运行真正的部署命令。
    // 更新检查输出经管道捕获实时显示进度,90 秒超时后终止整个
    // 进程树(更新器会残留子进程)并继续部署。
    {
        emitDeployLog("正在检查 SteamCMD 更新…");
        std::string updateOut; // 更新检查输出滚动缓冲(致命错误判定用)
        std::vector<std::wstring> preArgs{ exeW, L"+quit" };
        const std::wstring preCmdline = buildWindowsCmdline(preArgs);
        SECURITY_ATTRIBUTES sa{};
        sa.nLength = sizeof(sa);
        sa.bInheritHandle = TRUE;
        HANDLE readPipe = INVALID_HANDLE_VALUE;
        HANDLE writePipe = INVALID_HANDLE_VALUE;
        if (CreatePipe(&readPipe, &writePipe, &sa, 0)) {
            SetHandleInformation(readPipe, HANDLE_FLAG_INHERIT, 0);
            STARTUPINFOW si{};
            si.cb = sizeof(si);
            si.dwFlags = STARTF_USESTDHANDLES;
            si.hStdError = writePipe;
            si.hStdOutput = writePipe;
            PROCESS_INFORMATION pi{};
            std::wstring mutablePre = preCmdline;
            if (CreateProcessW(nullptr, mutablePre.data(), nullptr, nullptr, TRUE,
                               CREATE_NO_WINDOW, nullptr, cwd.c_str(), &si, &pi)) {
                CloseHandle(writePipe);
                // 更新检查进程也要能被「取消部署」立即终止。
                {
                    std::lock_guard<std::mutex> lock(m_deployMutex);
                    m_deployProcHandle = pi.hProcess;
                }
                const auto deadline = std::chrono::steady_clock::now()
                    + std::chrono::seconds(90);
                char buf[2048];
                std::string pending;
                for (;;) {
                    DWORD code = 0;
                    GetExitCodeProcess(pi.hProcess, &code);
                    if (code != STILL_ACTIVE) {
                        break;
                    }
                    if (m_deployCancelled) {
                        break;
                    }
                    DWORD available = 0;
                    if (PeekNamedPipe(readPipe, nullptr, 0, nullptr, &available, nullptr)
                        && available > 0) {
                        DWORD got = 0;
                        if (ReadFile(readPipe, buf, sizeof(buf) - 1, &got, nullptr) && got > 0) {
                            buf[got] = 0;
                            pending += buf;
                            size_t pos = 0;
                            while ((pos = pending.find('\n')) != std::string::npos) {
                                std::string line = pending.substr(0, pos);
                                pending.erase(0, pos + 1);
                                if (!line.empty() && line.back() == '\r') {
                                    line.pop_back();
                                }
                                if (!line.empty()) {
                                    updateOut += line + "\n";
                                    emitDeployLog(line);
                                }
                            }
                        }
                    } else {
                        Sleep(50);
                    }
                    if (std::chrono::steady_clock::now() > deadline) {
                        emitDeployLog("SteamCMD 更新检查超时，终止更新进程并继续部署…");
                        break;
                    }
                }
                if (!pending.empty()) {
                    updateOut += pending + "\n";
                    emitDeployLog(pending);
                }
                DWORD finalCode = STILL_ACTIVE;
                GetExitCodeProcess(pi.hProcess, &finalCode);
                if (finalCode == STILL_ACTIVE) {
                    killProcessTree(pi.dwProcessId);
                }
                CloseHandle(pi.hThread);
                CloseHandle(pi.hProcess);
                CloseHandle(readPipe);
                {
                    std::lock_guard<std::mutex> lock(m_deployMutex);
                    m_deployProcHandle = nullptr;
                }
                Sleep(1000);
                // 引导器自更新致命失败:继续部署必然失败,直接给出可行动提示。
                const std::string lowUpdate = toLower(updateOut);
                if (lowUpdate.find("steam needs to be online") != std::string::npos
                    || lowUpdate.find("fatal error") != std::string::npos) {
                    const std::string msg =
                        "SteamCMD 自更新失败(无法连接 Steam 更新服务器,可能需要网络加速器)。"
                        "请检查网络后重试;或在「设置 → Steam 设置」指向已更新的 SteamCMD 目录。";
                    emitDeployLog(msg);
                    m_deployErrorReported = true;
                    return { false, msg };
                }
            } else {
                CloseHandle(readPipe);
                CloseHandle(writePipe);
            }
        }
    }

    // 取消部署:更新检查阶段被终止后直接收尾,不再进入下载。
    if (m_deployCancelled) {
        return { false, "已取消部署" };
    }

    // 部署主运行:Steam 侧对匿名 appinfo 的临时拒绝会让 app_update
    // 以 "Missing configuration" 失败,自动重试最多 3 次。
    bool ok = false;
    std::string lastError = "部署失败";
    for (int attempt = 1; attempt <= 3 && !ok; ++attempt) {
        if (attempt > 1) {
            emitDeployLog("部署失败(第 " + std::to_string(attempt - 1)
                          + " 次尝试)，30 秒后自动重试…");
            for (int i = 0; i < 30 && !m_deployCancelled; ++i) {
                Sleep(1000);
            }
            if (m_deployCancelled) {
                break;
            }
            emitDeployLog("> 自动重试第 " + std::to_string(attempt) + " 次");
        }

        const std::wstring cmdline = buildWindowsCmdline(wargs);

        SECURITY_ATTRIBUTES sa{};
        sa.nLength = sizeof(sa);
        sa.bInheritHandle = TRUE;
        HANDLE readPipe = INVALID_HANDLE_VALUE;
        HANDLE writePipe = INVALID_HANDLE_VALUE;
        if (!CreatePipe(&readPipe, &writePipe, &sa, 0)) {
            m_deployErrorReported = true;
            return { false, "SteamCMD 启动失败，请检查是否已安装。" };
        }
        SetHandleInformation(readPipe, HANDLE_FLAG_INHERIT, 0);

        STARTUPINFOW si{};
        si.cb = sizeof(si);
        si.dwFlags = STARTF_USESTDHANDLES;
        si.hStdError = writePipe;
        si.hStdOutput = writePipe;
        PROCESS_INFORMATION pi{};
        std::wstring cmdMutable = cmdline;
        const bool started = CreateProcessW(nullptr, cmdMutable.data(), nullptr, nullptr, TRUE,
                                            CREATE_NO_WINDOW, nullptr, cwd.c_str(), &si, &pi) != FALSE;
        CloseHandle(writePipe);
        if (!started) {
            CloseHandle(readPipe);
            const DWORD err = GetLastError();
            CCGSL_LOG_ERROR("SteamCMD 启动失败 err=" + std::to_string(err)
                            + " cmd=" + wideToUtf8(cmdline) + " cwd=" + wideToUtf8(cwd));
            m_deployErrorReported = true;
            return { false,
                     "SteamCMD 启动失败 (WinError " + std::to_string(err)
                         + ")，请检查 SteamCMD 是否已正确安装。" };
        }
        {
            std::lock_guard<std::mutex> lock(m_deployMutex);
            m_deployProcHandle = pi.hProcess;
        }

        std::string pending;
        auto lastProgress = std::chrono::steady_clock::now();
        char buffer[4096];
        int exitCode = 0;
        bool failedLine = false;
        const auto markFailure = [&failedLine](const std::string& text) {
            // steamcmd 即便 app_update 失败也可能以 0 退出,必须按输出判定。
            if (text.find("Failed installing AppID") != std::string::npos
                || text.find("ERROR!") != std::string::npos) {
                failedLine = true;
            }
        };
        for (;;) {
            DWORD code = 0;
            GetExitCodeProcess(pi.hProcess, &code);
            if (code != STILL_ACTIVE) {
                exitCode = static_cast<int>(code);
                break;
            }
            DWORD available = 0;
            if (PeekNamedPipe(readPipe, nullptr, 0, nullptr, &available, nullptr) && available > 0) {
                DWORD read = 0;
                if (ReadFile(readPipe, buffer, std::min(available, static_cast<DWORD>(sizeof(buffer))), &read, nullptr)) {
                    pending.append(buffer, read);
                    size_t idx = 0;
                    while ((idx = pending.find('\n')) != std::string::npos) {
                        const std::string line = pending.substr(0, idx);
                        pending.erase(0, idx + 1);
                        const std::string text = trim(line);
                        if (!text.empty()) {
                            markFailure(text);
                            emitDeployLog(text);
                            parseProgressLine(text);
                        }
                    }
                }
            }
            const auto now = std::chrono::steady_clock::now();
            if (now - lastProgress >= std::chrono::seconds(10)) {
                lastProgress = now;
                // 心跳只更新状态文字,进度条保持最近一次解析的 0-100
                // 数值。
                if (!m_installDir.empty()) {
                    emitDeployProgress(m_deployLastPercent,
                                       "下载中，已下载 " + ccgsl::humanBytes(dirSize(m_installDir)));
                }
            }
            Sleep(100);
        }
        // 排空剩余输出
        for (;;) {
            DWORD available = 0;
            if (!PeekNamedPipe(readPipe, nullptr, 0, nullptr, &available, nullptr) || available == 0) {
                break;
            }
            DWORD read = 0;
            if (!ReadFile(readPipe, buffer, std::min(available, static_cast<DWORD>(sizeof(buffer))), &read, nullptr)
                || read == 0) {
                break;
            }
            pending.append(buffer, read);
        }
        if (!pending.empty()) {
            const std::string text = trim(pending);
            if (!text.empty()) {
                markFailure(text);
                emitDeployLog(text);
                parseProgressLine(text);
            }
        }
        CloseHandle(readPipe);
        CloseHandle(pi.hThread);
        {
            std::lock_guard<std::mutex> lock(m_deployMutex);
            m_deployProcHandle = nullptr;
        }
        CloseHandle(pi.hProcess);
        if (m_deployErrorReported) {
            return { false, lastError };
        }
        ok = !failedLine && exitCode == 0;
        if (ok) {
            // 产物验证:steamcmd 可能以 0 退出但实际一个字节都没下载
            // (AppID 不支持匿名登录 → 0 mounted depots,仅生成空的
            // appmanifest/installscript)。此时安装目录里除 steamcmd
            // 自产文件外没有任何游戏文件,必须视为失败。
            const std::string acf = installAbs + "/steamapps/appmanifest_" + appid + ".acf";
            if (!fileExists(acf)) {
                ok = false;
                lastError = "未生成 " + acf;
                emitDeployLog("警告：steamcmd 已退出但未生成 " + acf + "，视为部署失败。");
            } else if (!installHasGameFiles(installAbs)) {
                ok = false;
                lastError = "AppID " + appid
                    + " 下载内容为空：该 AppID 可能不支持匿名下载（需要登录拥有该游戏的 Steam 账号）。"
                      "请改用支持匿名下载的 Egg，或在 SteamCMD 终端手动登录后重试。";
                emitDeployLog("警告：steamcmd 报告成功，但安装目录为空（0 mounted depots）。"
                              "该 AppID 大概率需要 Steam 正版账号登录，匿名下载不可用。");
            }
        } else {
            lastError = "steamcmd 失败(exit " + std::to_string(exitCode) + ")";
        }
    }
    return { ok, lastError };
}

void CCGSLSteamService::deploy(const std::string &appid, const std::string &installDir,
                               bool anonymous, const std::string &branch, bool windowsInstall,
                               const json &directDownload)
{
    bool expected = false;
    if (!m_deployActive.compare_exchange_strong(expected, true)) {
        emitDeployLog("已有 SteamCMD 任务正在运行，请稍候。");
        return;
    }
    // 等待上一次取消部署的目录删除线程结束,避免旧目录删除与本次
    // 部署写盘并发互踩(同一服务器名指向同一目录)。
    if (m_deployCleanupThread.joinable()) {
        m_deployCleanupThread.join();
    }
    m_currentAppid = appid;
    m_deployErrorReported = false;
    m_deployCancelled = false;
    // 后台任务注册(服务侧收敛):红点/「部署中」状态与页面无关,
    // 页面销毁或切走都不会导致任务状态卡死。
    {
        // installDir 是 UTF-8:path(std::string).filename().string() 两端都按
        // CP_ACP 转换,中文安装目录名会抛 1113 或变成乱码任务名。
        const std::string serverName = fsFileNameUtf8(fsPath(installDir));
        m_deployTaskId = AppBus::instance().beginTask("steam", "部署 " + serverName, serverName);
    }
    // absolute/std::string 组合同样按 CP_ACP:中文安装目录会得到乱码绝对路径,
    // 随后 +force_install_dir 把游戏装到不存在的目录,部署"成功但没有文件"。
    std::error_code ec;
    const std::string installAbs =
        fsPathUtf8(std::filesystem::absolute(fsPath(installDir), ec));
    std::filesystem::create_directories(fsPath(installAbs), ec);
    m_installDir = installAbs;

    // 直链部署分支:egg 声明了 ccgsl.download_url(非 SteamCMD 服务器,
    // 如泰拉瑞亚/tShock/tModLoader),直接下载 zip 解压安装。
    const std::string directUrl =
        directDownload.is_object() ? jsonString(directDownload, "url") : std::string();
    if (!directUrl.empty()) {
        deployDirect(appid, installAbs, directDownload);
        return;
    }

    const std::string exe = steamcmdDir() + "/steamcmd.exe";
    // 顺序很重要:force_install_dir 必须在 login 之前,否则 steamcmd 会
    // 警告 "Please use force_install_dir before logon!" 并让 app_update
    // 以 "Missing configuration" 失败。
    std::vector<std::string> args{
        "+force_install_dir", installAbs,
        "+login", "anonymous",
        "+@ShutdownOnFailedCommand", "1",
        "+@NoPromptForPassword", "1",
    };
    if (windowsInstall) {
        args.push_back("+@sSteamCmdForcePlatformType");
        args.push_back("windows");
    }
    if (!anonymous) {
        emitDeployLog("提示：该游戏可能不支持匿名下载，CCSL 将尝试匿名登录；如失败，请在 SteamCMD 终端手动登录。");
    }
    args.push_back("+app_update");
    args.push_back(appid);
    if (!branch.empty()) {
        args.push_back("-beta");
        args.push_back(branch);
    }
    args.push_back("validate");
    args.push_back("+quit");

    std::string joined;
    for (size_t i = 0; i < args.size(); ++i) {
        if (i) {
            joined += " ";
        }
        joined += args[i];
    }
    emitDeployLog("> steamcmd " + joined);
    emitDeployLog("SteamCMD 首次运行会自动更新自身，之后开始下载，可能需要较长时间，请耐心等待。");

    // 子进程 CWD 也必须走 UTF-8 → 宽(absolute(std::string).string() 会按
    // CP_ACP 把中文 steamcmd 目录转成乱码,CreateProcess 直接失败)。
    std::error_code cwdEc;
    const std::wstring cwd = std::filesystem::absolute(fsPath(steamcmdDir()), cwdEc).wstring();
    std::vector<std::wstring> wargs;
    wargs.reserve(args.size() + 1);
    wargs.push_back(utf8ToWide(exe));
    for (const auto &a : args) {
        wargs.push_back(utf8ToWide(a));
    }

    std::thread([this, appid, wargs, cwd, exe, installAbs]() {
        try {
        // 两阶段部署(自更新检查 + 最多 3 次尝试)在 runSteamcmdDeployPhases
        // 内完成;这里只做收尾:错误上报、结果回调与状态复位。
        const auto [ok, lastError] =
            runSteamcmdDeployPhases(appid, installAbs, wargs, cwd, utf8ToWide(exe));
        if (m_deployErrorReported) {
            emitDeployFinished(appid, false, lastError);
            m_deployActive = false;
            return;
        }
        CCGSL_LOG_INFO("Steam 部署结束 appid=" + appid + " ok=" + (ok ? "1" : "0")
                       + " err=[" + lastError + "] cancelled="
                       + (m_deployCancelled ? "1" : "0"));
        if (m_deployCancelled) {
            emitDeployFinished(appid, false, "已取消部署");
        } else {
            emitDeployFinished(appid, ok, ok ? "部署完成" : ("部署失败: " + lastError));
        }
        m_deployActive = false;
        } catch (...) {
            m_deployErrorReported = true;
            emitDeployFinished(appid, false, "部署线程异常");
            m_deployActive = false;
        }
    }).detach();
}
} // namespace ccgsl

