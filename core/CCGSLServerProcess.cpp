#include "pch.h"
#include "CCGSLServerProcess.h"

#include "CCGSLCommon.h"
#include "CCGSLConfigManager.h"
#include "CCGSLConPty.h"
#include "CCGSLFileUtils.h"
#include "CCGSLForgeInstaller.h"
#include "CCGSLJavaDetector.h"
#include "CCGSLJsonSafe.h"
#include "CCGSLLogger.h"
#include "CCGSLRconClient.h"
#include "CCGSLResourceMonitor.h"
#include "CCGSLServerErrorHandler.h"
#include "CCGSLServerManager.h"
#include "CCGSLServerManagerUtils.h"
#include "CCGSLSteamEgg.h"

#include <ctime>
#include <filesystem>

namespace ccgsl {

#include "CCGSLServerProcessDetail.h"

CCGSLServerProcess::CCGSLServerProcess()
{
    // Any exception escaping pollLoop would call std::terminate (detached
    // thread) and kill the app; the loop body is therefore total.
    m_pollThread = std::thread([this] {
        while (!m_stop) {
            try {
                pollLoopOnce();
            } catch (const std::exception& e) {
                CCGSL_LOG_ERROR("pollLoop exception: " + std::string(e.what()));
            } catch (...) {
                CCGSL_LOG_ERROR("pollLoop unknown exception");
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
        }
    });
}

CCGSLServerProcess::~CCGSLServerProcess()
{
    m_stop = true;
    if (m_pollThread.joinable()) {
        m_pollThread.join();
    }
    for (auto& [name, rs] : m_servers) {
        if (rs.conpty) {
            rs.conpty->terminate();
            rs.conpty->close();
        }
    }
#if !defined(_WIN32)
    // The polling thread is gone. Give pending child exits a short shared
    // budget to finish terminal teardown and be reaped.
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(1);
    while (std::chrono::steady_clock::now() < deadline) {
        bool pending = false;
        for (auto& [name, rs] : m_servers) {
            if (rs.conpty && rs.conpty->isRunning()) pending = true;
        }
        if (!pending) break;
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
#endif
}

CCGSLServerProcess& CCGSLServerProcess::instance()
{
    static CCGSLServerProcess process;
    return process;
}

bool CCGSLServerProcess::isRunning(const std::string& name) const
{
    std::lock_guard<std::recursive_mutex> lock(m_mutex);
    return m_servers.count(name) != 0;
}

std::vector<std::string> CCGSLServerProcess::runningServers() const
{
    std::lock_guard<std::recursive_mutex> lock(m_mutex);
    std::vector<std::string> out;
    for (const auto& [name, rs] : m_servers) {
        out.push_back(name);
    }
    return out;
}

int64_t CCGSLServerProcess::serverPid(const std::string& name) const
{
    std::lock_guard<std::recursive_mutex> lock(m_mutex);
    const auto it = m_servers.find(name);
    if (it == m_servers.end() || !it->second.conpty) {
        return 0;
    }
    return it->second.conpty->pid();
}

std::string CCGSLServerProcess::startTrackedServer(const std::string& name, int64_t& pid)
{
    std::lock_guard<std::recursive_mutex> lock(m_mutex);
    pid = 0;
    // Reaping the container client's attach process does not prove the game stopped.
    const auto cfg = CCGSLServerManager::instance().readServerConfig(name);
    if (jget(cfg, "server_type", std::string()) == "docker") {
        return "--start-test 仅支持本机服务器";
    }
    const auto error = startServer(name);
    if (!error.empty()) {
        return error;
    }
    auto& rs = m_servers.at(name);
    m_trackedExits.erase(name);
    rs.trackExit = true;
    pid = rs.conpty->pid();
    return {};
}

int CCGSLServerProcess::trackedExitStatus(const std::string& name, int64_t pid,
                                         ServerExitStatus& result) const
{
    std::lock_guard<std::recursive_mutex> lock(m_mutex);
    if (pid <= 0) {
        return -1;
    }
    const auto exit = m_trackedExits.find(name);
    if (exit != m_trackedExits.end() && exit->second.pid == pid) {
        result = exit->second;
        return 1;
    }
    const auto rs = m_servers.find(name);
    return rs != m_servers.end() && rs->second.trackExit && rs->second.conpty->pid() == pid ? 0 : -1;
}

std::wstring CCGSLServerProcess::serverLogBuffer(const std::string& name) const
{
    std::lock_guard<std::recursive_mutex> lock(m_mutex);
    const auto it = m_servers.find(name);
    return it == m_servers.end() ? std::wstring() : it->second.outputBuffer;
}

std::vector<std::wstring> CCGSLServerProcess::onlinePlayers(const std::string& name) const
{
    std::lock_guard<std::recursive_mutex> lock(m_mutex);
    const auto it = m_servers.find(name);
    if (it == m_servers.end()) {
        return {};
    }
    return std::vector<std::wstring>(it->second.players.begin(), it->second.players.end());
}

void CCGSLServerProcess::emitState(const std::string& name, bool running)
{
    if (m_stateCb) {
        m_stateCb(name, running);
    }
    std::lock_guard<std::mutex> lock(m_listenerMutex);
    for (const auto& cb : m_stateListeners) {
        if (cb) {
            cb(name, running);
        }
    }
}

void CCGSLServerProcess::emitOutput(const std::string& name, const std::wstring& text)
{
    if (m_outputCb) {
        m_outputCb(name, text);
    }
    std::lock_guard<std::mutex> lock(m_listenerMutex);
    for (const auto& cb : m_outputListeners) {
        if (cb) {
            cb(name, text);
        }
    }
}

void CCGSLServerProcess::emitRconResult(const std::string& name, const std::wstring& text)
{
    // 来自 RCON 后台线程:emitOutput 经 UI 总线调度,线程安全。
    emitOutput(name, text);
}

void CCGSLServerProcess::emitError(const std::string& name, const std::wstring& text)
{
    if (m_errorCb) {
        m_errorCb(name, text);
    }
    std::lock_guard<std::mutex> lock(m_listenerMutex);
    for (const auto& cb : m_errorListeners) {
        if (cb) {
            cb(name, text);
        }
    }
}

void CCGSLServerProcess::addOutputListener(OutputCallback cb)
{
    std::lock_guard<std::mutex> lock(m_listenerMutex);
    m_outputListeners.push_back(std::move(cb));
}

void CCGSLServerProcess::addStateListener(StateCallback cb)
{
    std::lock_guard<std::mutex> lock(m_listenerMutex);
    m_stateListeners.push_back(std::move(cb));
}

void CCGSLServerProcess::addErrorListener(ErrorCallback cb)
{
    std::lock_guard<std::mutex> lock(m_listenerMutex);
    m_errorListeners.push_back(std::move(cb));
}

std::string CCGSLServerProcess::stopServer(const std::string& name, int64_t expectedPid)
{
    std::lock_guard<std::recursive_mutex> lock(m_mutex);
    const auto it = m_servers.find(name);
    if (expectedPid != 0 && (it == m_servers.end() || !it->second.trackExit
        || it->second.conpty->pid() != expectedPid || !it->second.conpty->isRunning())) {
        return "本次启动的服务器已退出或无法确认进程身份";
    }
    if (it == m_servers.end()) {
        return std::string();
    }
    RunningServer& rs = it->second;
    rs.expectExit = true; // user-initiated: no crash auto-restart
    const bool sendStop = CCGSLConfigManager::instance().boolValue(
        "Server", "sendStopInsteadOfKill", true);

#if !defined(_WIN32)
    // ---- 容器后端:① 容器内 stdio 指令 → ② <cli> stop → ③ <cli> kill 兜底 ----
    //
    // 为什么必须先 stop 而不是直接 kill 掉 attach 的 CLI 进程:
    // attach 的 CLI 被杀掉时容器**仍然在跑**(只是没人 attach 了),端口不释放 ——
    // 那正是"停止后端口没释放"的假成功。所以停止动作必须发给容器本身。
    //
    // 用**起这个容器时的那个后端**(rs.containerCli):容器名只存在于那个后端里,
    // 换一个后端 stop 会报"找不到容器",同样表现为端口不释放。
    if (rs.docker) {
        const std::string container = rs.containerName;
        const ContainerCli rt(rs.containerApple ? ContainerRuntimeKind::Apple
                                                : ContainerRuntimeKind::Docker,
                              rs.containerCli);
        std::string cli = rt.cli;
        if (cli.empty()) {
            // 兼容旧记录(本字段是第三阶段加的):退回按当前后端解析。
            cli = resolveContainerRuntime(json::object()).cli;
        }
        const std::string backendName = rs.containerApple ? "container" : "docker";
        // 容器内的关闭指令(如基岩版 stop / 帕鲁的 save+shutdown)先送,
        // 让服务端有机会存档 —— 送不到也不影响后续 stop(SIGTERM)。
        if (sendStop) {
            std::string stopCmd = trim(rs.stopCommand);
            try {
                const json cfg = CCGSLServerManager::instance().readServerConfig(name);
                const json extra = jget(cfg, "extra_data", json::object());
                const std::string configured =
                    trim(jget(extra, serverManagerDetail::kStopCommandKey, std::string()));
                if (!configured.empty()) {
                    stopCmd = configured;
                }
            } catch (...) {
            }
            const serverManagerDetail::StopPlan plan = serverManagerDetail::planStopCommand(
                rs.stopMethod == "docker_stop" ? std::string("stdin") : rs.stopMethod,
                rs.stopCommands, rs.steam, stopCmd);
            for (const auto& c : plan.commands) {
                sendCommand(name, c);
            }
        }
        std::thread([this, name, container, cli, backendName, sendStop]() {
            try {
                if (sendStop) {
                    // 给容器里的服务端几秒钟处理刚送进去的 stdio 指令。
                    std::this_thread::sleep_for(std::chrono::seconds(3));
                }
                if (cli.empty()) {
                    emitOutput(name, L"[CCGSL | 提示]: 未找到容器运行时命令,"
                                      L"无法优雅停止容器,改为直接结束 attach 的进程。\n");
                    return;
                }
                const ContainerCli rt2(backendName == std::string("container")
                                           ? ContainerRuntimeKind::Apple
                                           : ContainerRuntimeKind::Docker,
                                       cli);
                const auto stop = runCliCapture(rt2.stopArgs(container, 45), 120);
                emitOutput(name, utf8ToWide(backendName) + L" stop " + utf8ToWide(container)
                                  + L" → 退出码 " + std::to_wstring(stop.first) + L"\n");
                // 兜底:stop 超时(124)或失败 → kill,确保端口一定释放。
                if (stop.first != 0) {
                    const auto killed = runCliCapture(rt2.killArgs(container), 60);
                    emitOutput(name, utf8ToWide(backendName) + L" stop 未成功,已 "
                                      + utf8ToWide(backendName) + L" kill "
                                      + utf8ToWide(container) + L" → 退出码 "
                                      + std::to_wstring(killed.first) + L"\n");
                }
                std::lock_guard<std::recursive_mutex> lock2(m_mutex);
                const auto it2 = m_servers.find(name);
                if (it2 != m_servers.end() && it2->second.conpty
                    && it2->second.conpty->isRunning()) {
                    // 容器已停,attach 的客户端理论上已退出;极少数情况下
                    // (服务断连)它还挂着 —— 此时再结束它才是安全的。
                    std::this_thread::sleep_for(std::chrono::seconds(5));
                    if (it2->second.conpty && it2->second.conpty->isRunning()) {
                        it2->second.conpty->terminate();
                    }
                }
            } catch (...) {
                CCGSL_LOG_ERROR("容器停止线程异常: " + name);
            }
        }).detach();
        return std::string();
    }
#endif

    if (sendStop) {
        if (rs.stopDeadline) {
            return {};
        }
        // 「关闭命令」:服务器设置页每服务器可配(存 serverconfig/<name>/,
        // 空 = 未配置)。停服前重新读一次配置,设置改动无需重启服务器即可生效。
        std::string stopCmd = trim(rs.stopCommand);
        try {
            const json cfg = CCGSLServerManager::instance().readServerConfig(name);
            const json extra = jget(cfg, "extra_data", json::object());
            const std::string configured =
                trim(jget(extra, serverManagerDetail::kStopCommandKey, std::string()));
            if (!configured.empty()) {
                stopCmd = configured;
            }
        } catch (...) {
            // 配置读取失败不阻断停服:沿用启动时的快照/默认值。
        }

        // 关闭指令决策集中在 serverManagerDetail::planStopCommand(探针可测):
        // ctrl_c → Ctrl-C;配置了「关闭命令」→ 该命令;egg stop_commands →
        // 逐个发送;Steam → quit/exit;其余 → 默认 stop。
        const serverManagerDetail::StopPlan plan = serverManagerDetail::planStopCommand(
            rs.stopMethod, rs.stopCommands, rs.steam, stopCmd);
        bool sent = true;
        if (expectedPid != 0) {
            // The CLI must distinguish a request that reached the terminal
            // from a child that happened to exit while the request was sent.
            if (rs.steam && !rs.rconConfigFile.empty() && !plan.ctrlC) {
                sent = false;
            } else if (plan.ctrlC) {
                sent = rs.conpty->writeInput(std::string(1, '\x03'));
            } else {
                sent = !plan.commands.empty();
                for (const auto& command : plan.commands) {
                    if (!sent) break;
                    sent = rs.conpty->writeInput(command + "\n");
                }
            }
        } else if (plan.ctrlC) {
            if (rs.conpty) {
                rs.conpty->writeInput(std::string(1, '\x03'));
            }
        } else {
            for (const auto& c : plan.commands) {
                sendCommand(name, c);
            }
        }
        // 保存世界需要时间。截止时间随当前进程退出一起移除。
        const int graceSeconds = rs.minecraftJava && !plan.ctrlC ? 60
            : (rs.steam && !rs.rconConfigFile.empty() ? 45 : 10);
        rs.stopDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(graceSeconds);
        return sent ? std::string() : "未能向本次进程的终端写入停服指令";
    }

    if (rs.conpty) {
        rs.forceAttempted = true;
        rs.conpty->terminate();
    }
    return std::string();
}

void CCGSLServerProcess::killServer(const std::string& name)
{
    std::lock_guard<std::recursive_mutex> lock(m_mutex);
    const auto it = m_servers.find(name);
    if (it == m_servers.end()) {
        return;
    }
    it->second.expectExit = true; // user-initiated force kill: no crash auto-restart
    it->second.stopDeadline.reset();
    if (it->second.conpty) {
        it->second.forceAttempted = true;
        it->second.conpty->terminate();
    }
    CCGSL_LOG_INFO("服务器已被强制结束: " + name);
}

bool CCGSLServerProcess::isStopCommand(const std::string& command) const
{
    const std::string cmd = toLower(trim(command));
    if (cmd.empty()) {
        return false;
    }
    return cmd == "quit" || cmd == "exit" || cmd == "shutdown" || cmd == "stop";
}

void CCGSLServerProcess::sendCommand(const std::string& name, const std::string& command, int mode)
{
    std::lock_guard<std::recursive_mutex> lock(m_mutex);
    const auto it = m_servers.find(name);
    if (it == m_servers.end()) {
        return;
    }
    RunningServer& rs = it->second;

    // 模式:0=自动,1=强制 RCON,2=传统终端。
    const bool wantRcon = mode == 1 || (mode == 0 && rs.steam && !rs.rconConfigFile.empty());
    if (rs.steam && wantRcon && mode != 2) {
        std::string configFile = rs.rconConfigFile;
        if (configFile.empty() && !rs.appid.empty()) {
            // 旧版部署无 RCON 字段:按 AppID 回填游戏专属 RCON(如帕鲁)。
            const json rcon = CCGSLSteamEgg::rconFallback(rs.appid);
            configFile = jget(rcon, "config_file", std::string());
            if (!configFile.empty()) {
                rs.rconHost = jget(rcon, "host", std::string("127.0.0.1"));
                const int port = jget(rcon, "default_port", 0);
                rs.rconPort = port > 0 ? port : 25575;
                rs.rconConfigFile = configFile;
            }
        }
        if (!configFile.empty()) {
            const std::string cwd = ccgsl::serverRootDir() + "/" + name;
            const auto resolved = CCGSLRconClient::ensurePalworldRcon(
                cwd, configFile, rs.rconHost, rs.rconPort);
            if (resolved.size() == 3) {
                const std::string normalized = CCGSLRconClient::normalizeRconCommand(command);
                // RCON 结果/错误回显到该服务器终端。
                CCGSLRconClient::instance().setResultCallback(
                    [this, name](const std::string& cmd, const std::string& body) {
                        emitRconResult(name, body.empty()
                            ? L"[CCGSL | RCON]: " + utf8ToWide(cmd) + L" 已执行(无输出)\n"
                            : L"[CCGSL | RCON]: " + utf8ToWide(cmd) + L" → " + utf8ToWide(body) + L"\n");
                    });
                CCGSLRconClient::instance().setErrorCallback(
                    [this, name](const std::string& cmd, const std::string& error) {
                        emitRconResult(name, L"[CCGSL | RCON 错误]: " + utf8ToWide(cmd)
                                           + L" — " + utf8ToWide(error) + L"\n");
                    });
                emitOutput(name, L"[CCGSL | 提示]: 正在通过 RCON 发送命令: " + utf8ToWide(normalized) + L"\n");
                CCGSLRconClient::instance().sendCommand(
                    resolved[0], std::stoi(resolved[1]), resolved[2], normalized);
                return;
            }
            emitOutput(name, L"[CCGSL | 错误]: RCON 配置不可用,请检查服务器的 RCON 设置或改用「传统」模式。\n");
            return;
        }
        if (mode == 1) {
            // 强制 RCON 但服务器没有 RCON 配置。
            emitOutput(name, L"[CCGSL | 错误]: 该服务器未配置 RCON,无法通过 RCON 发送。\n");
            return;
        }
    }
    if (rs.steam && rs.stopMethod == "ctrl_c" && mode != 1) {
        if (isStopCommand(command)) {
            if (rs.conpty) {
                rs.conpty->writeInput(std::string(1, '\x03'));
            }
        } else {
            emitOutput(name, L"[CCGSL | 提示]: 该游戏不支持通过终端输入命令。\n");
        }
        return;
    }

    if (!rs.conpty) {
        return;
    }
#if defined(_WIN32)
    // Windows ReadConsoleW requires CR to complete the input line.
    if (rs.conpty->mode() == CCGSLConPty::Mode::ConPty) {
        rs.conpty->writeInput(command + "\r\n");
        return;
    }
#endif
    // POSIX terminals may map CR to LF, so CRLF would submit an extra line.
    rs.conpty->writeInput(command + "\n");
}

void CCGSLServerProcess::flushServerOutput(RunningServer& rs, bool force)
{
    if (rs.pendingEmit.empty()) {
        return;
    }
    const auto now = std::chrono::steady_clock::now();
    if (!force && now - rs.lastEmit < std::chrono::milliseconds(150)
        && rs.pendingEmit.size() <= 8192) {
        return;
    }
    emitOutput(rs.name, rs.pendingEmit);
    rs.pendingEmit.clear();
    rs.lastEmit = now;
}

void CCGSLServerProcess::processServerOutput(RunningServer& rs, const std::wstring& text)
{
    rs.pendingEmit += text;
    flushServerOutput(rs);
    // Steam startup_done detection
    if (rs.steam && !rs.steamReadyLogged && !rs.startupDone.is_null()) {
        bool hit = false;
        if (rs.startupDone.is_string() && !rs.startupDone.get<std::string>().empty()) {
            hit = text.find(utf8ToWide(rs.startupDone.get<std::string>())) != std::wstring::npos;
        } else if (rs.startupDone.is_array()) {
            for (const auto& marker : rs.startupDone) {
                if (marker.is_string() && !marker.get<std::string>().empty()
                    && text.find(utf8ToWide(marker.get<std::string>())) != std::wstring::npos) {
                    hit = true;
                    break;
                }
            }
        }
        if (hit) {
            rs.steamReadyLogged = true;
            emitOutput(rs.name, L"[CCGSL | 提示]: 服务器启动完成。\n");
        }
    }
    // Java startup completion: (?=.*Done)(?=.*!) or "help" prompt.
    if (!rs.steam && !rs.startupNotified) {
        if ((text.find(L"Done") != std::wstring::npos
             && text.find(L'!') != std::wstring::npos)
            || text.find(L"\"help\"") != std::wstring::npos) {
            rs.startupNotified = true;
            std::wstring hint = L"[CCGSL | 提示]: 服务器启动完毕！";
            // server-port from server.properties.
            const auto props = ccgsl::parseKeyValueLines(
                readFile(ccgsl::serverRootDir() + "/" + rs.name + "/server.properties"));
            const auto pit = props.find("server-port");
            if (pit != props.end() && !pit->second.empty()) {
                hint += L" 端口: " + utf8ToWide(pit->second);
            }
            hint += L"\n";
            emitOutput(rs.name, hint);
        }
    }
    const std::wstring errAdd = feedErrorHandler(rs.errorHandler.get(), rs.pendingLine, text);
    if (!errAdd.empty()) {
        emitError(rs.name, errAdd);
    }
}

void CCGSLServerProcess::pollLoopOnce()
{
    std::vector<std::string> exited;
    std::vector<std::pair<std::string, bool>> restarts;
    {
            std::lock_guard<std::recursive_mutex> lock(m_mutex);
            for (auto& [name, rs] : m_servers) {
                if (!rs.conpty) {
                    continue;
                }
                const auto drainOutput = [&] {
                    const std::string raw = rs.conpty->readOutput();
                    if (raw.empty()) {
                        return;
                    }
                    const std::wstring text = decodeServerOutput(raw, rs.outputEncoding);
                    rs.outputBuffer += text;
                    if (rs.outputBuffer.size() > 65536) {
                        rs.outputBuffer.erase(0, rs.outputBuffer.size() - 65536);
                    }
                    if (!rs.steam) {
                        updatePlayers(rs, text);
                    }
                    processServerOutput(rs, text);
                };
                drainOutput();
                // A final short batch still needs to flush when the child goes quiet.
                flushServerOutput(rs);
                if (rs.stopDeadline && std::chrono::steady_clock::now() >= *rs.stopDeadline) {
                    rs.stopDeadline.reset();
                    if (rs.conpty->isRunning()) {
                        rs.forceAttempted = true;
                        rs.conpty->terminate();
                        CCGSL_LOG_WARNING("服务器未响应 stop,已强制结束: " + name);
                    }
                }
                if (!rs.conpty->isRunning()) {
                    const DWORD code = rs.conpty->exitCode();
                    // Read the final writes made between the first drain and waitpid.
                    drainOutput();
                    if (rs.trackExit) {
                        m_trackedExits.insert_or_assign(name, ServerExitStatus{
                            rs.conpty->pid(), code, rs.expectExit, rs.forceAttempted});
                    }
                    rs.conpty->close();
                    flushServerOutput(rs, true);
                    emitOutput(rs.name, L"\n[服务器已退出，退出码 " + std::to_wstring(code) + L"]\n");
                    if (rs.errorHandler && !rs.errorHandler->message().empty()) {
                        emitError(rs.name, utf8ToWide(rs.errorHandler->message()));
                    }
                    // 异常崩溃(非用户停止且退出码非 0):通知 UI 弹「是否 AI
                    // 协助排查」。宽限期 force-terminate 也会留下非 0 退出码,
                    // 但用户主动停止时 expectExit 已置位,不会误报。
                    if (!rs.expectExit && code != 0 && m_crashCb) {
                        std::string detail = "退出码 " + std::to_string(code);
                        if (rs.errorHandler && !rs.errorHandler->message().empty()) {
                            detail += "; " + rs.errorHandler->message();
                        }
                        m_crashCb(name, detail);
                    }
                    exited.push_back(name);
                    // auto-restart only on abnormal exits (non-zero),
                    // never on a clean exit-0 shutdown.
                    if (!rs.expectExit && code != 0
                        && CCGSLConfigManager::instance().boolValue("Server", "restartServerWhenCrashed", false)) {
                        restarts.emplace_back(name, true);
                    }
                }
            }
            for (const auto& name : exited) {
                m_servers.erase(name);
                emitState(name, false);
                // 进程退出:停止该服务器的资源采样(历史保留供监控页查看)。
                CCGSLResourceMonitor::instance().detach(name);
                CCGSL_LOG_INFO("服务器已退出: " + name);
            }
        }
        // Auto-restart crashed servers (outside the lock; fresh startServer call).
        for (const auto& [name, flag] : restarts) {
            emitOutput(name, L"[CCGSL | 提示]: 服务器异常退出，正在自动重启...\n");
            std::this_thread::sleep_for(std::chrono::seconds(3));
            try {
                const std::string err = startServer(name);
                if (!err.empty()) {
                    emitError(name, utf8ToWide("自动重启失败: " + err + "\n"));
                }
            } catch (const std::exception& e) {
                emitError(name, utf8ToWide("自动重启异常: " + std::string(e.what()) + "\n"));
            } catch (...) {
                emitError(name, L"自动重启异常。\n");
            }
        }
}

void CCGSLServerProcess::cleanup(const std::string& name)
{
    const auto it = m_servers.find(name);
    if (it == m_servers.end()) {
        return;
    }
    if (it->second.conpty) {
        it->second.conpty->close();
    }
    m_servers.erase(it);
}

} // namespace ccgsl
