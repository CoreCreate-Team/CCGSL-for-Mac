/*
 * CCGSL - CoreCreateGameServerLauncher
 * Server process manager.
 */
#pragma once

#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include "nlohmann/json.hpp"

namespace ccgsl {

using json = nlohmann::json;

class CCGSLConPty;
class CCGSLServerErrorHandler;

struct RunningServer {
    std::string name;
    std::unique_ptr<CCGSLConPty> conpty;
    std::string outputEncoding;
    std::unique_ptr<CCGSLServerErrorHandler> errorHandler;
    std::string pendingLine; // output line buffer
    bool minecraftJava = false;
    std::optional<std::chrono::steady_clock::time_point> stopDeadline;

    // Steam extensions
    bool steam = false;
    std::string appid;
    std::vector<std::string> stopCommands;
    std::string stopMethod; // stdin | ctrl_c
    // 每服务器「关闭命令」(服务器设置页可配,存 serverconfig/<name>/;
    // 空 = 未配置,由 stopServer 按默认 stop 或 egg 声明兜底)。
    std::string stopCommand;
    json startupDone;       // string or array of strings
    std::string rconHost = "127.0.0.1";
    int rconPort = 25575;
    std::string rconConfigFile;
    bool steamReadyLogged = false;
    bool startupNotified = false; // Java servers: "Done!" / help prompt seen
    bool expectExit = false; // user-initiated stop in progress
    bool trackExit = false; // CLI lifecycle check needs the reaped child status
    bool forceAttempted = false;

    // 容器后端(第三阶段):server_type == "docker" 的服务器由容器 CLI 托管,
    // **主后端 = Apple 原生 `container`**(macOS 26+),不可用时自动回退 Docker/colima。
    // 控制台 = attach 到 `run -i -t` 的 pty;停止 = 先送容器内 stdio 指令,
    // 再 `<cli> stop -t`(失败/超时兜底 `<cli> kill`)。两个后端语法一致,
    // 差别只在 CLI 与个别参数,统一由 ContainerCli 构造(见 CCGSLServerProcessDetail.h)。
    bool docker = false;
    std::string containerName;
    // 起这个容器时用的是哪个后端的哪个 CLI(停止/日志必须回到同一个后端)。
    std::string containerCli;
    bool containerApple = false;

    // Rolling output buffer (<= 64KB) for AI analysis / log view.
    std::wstring outputBuffer;

    // Coalesced UI emission (flood throttling): pending text + last emit time.
    std::wstring pendingEmit;
    std::chrono::steady_clock::time_point lastEmit;

    // Online players parsed from the server output.
    std::set<std::wstring> players;
};

struct ServerExitStatus {
    int64_t pid;
    uint32_t code;
    bool stopRequested;
    bool forceAttempted;
};

class CCGSLServerProcess
{
public:
    static CCGSLServerProcess& instance();

    bool isRunning(const std::string& name) const;
    std::string startServer(const std::string& name);
    std::string startTrackedServer(const std::string& name, int64_t& pid);
    std::string stopServer(const std::string& name, int64_t expectedPid = 0);
    // Returns 0 for the matching child still tracked as running, 1 for a reaped child,
    // or -1 when this run is unknown. Copy the result while holding the process lock.
    int trackedExitStatus(const std::string& name, int64_t pid, ServerExitStatus& result) const;
    void killServer(const std::string& name);
    // mode: 0=自动(默认,有 RCON 配置走 RCON 否则终端),1=强制 RCON,2=传统终端输入。
    void sendCommand(const std::string& name, const std::string& command, int mode = 0);
    // RCON 结果/错误回显到对应服务器终端(RCON 后台线程回调)。
    void emitRconResult(const std::string& name, const std::wstring& text);
    std::vector<std::string> runningServers() const;
    int64_t serverPid(const std::string& name) const;
    std::wstring serverLogBuffer(const std::string& name) const;
    std::vector<std::wstring> onlinePlayers(const std::string& name) const;

    // Event callbacks (fired from the polling thread; marshal in the UI layer).
    using StateCallback = std::function<void(const std::string& name, bool running)>;
    using OutputCallback = std::function<void(const std::string& name, const std::wstring& text)>;
    using ErrorCallback = std::function<void(const std::string& name, const std::wstring& message)>;
    // 异常崩溃(非用户停止且退出码非 0)回调:name 为服务器名,detail 为
    // 退出码与错误摘要(供 UI 弹「是否 AI 协助排查」)。
    using CrashCallback = std::function<void(const std::string& name, const std::string& detail)>;
    void setStateCallback(StateCallback cb) { m_stateCb = std::move(cb); }
    void setOutputCallback(OutputCallback cb) { m_outputCb = std::move(cb); }
    void setErrorCallback(ErrorCallback cb) { m_errorCb = std::move(cb); }
    void setCrashCallback(CrashCallback cb) { m_crashCb = std::move(cb); }
    // Multiple-listener variants (scheduler etc. can subscribe without
    // displacing the UI's callback).
    void addOutputListener(OutputCallback cb);
    void addStateListener(StateCallback cb);
    void addErrorListener(ErrorCallback cb);

private:
    CCGSLServerProcess();
    ~CCGSLServerProcess();

    void pollLoopOnce();
    void flushServerOutput(RunningServer& rs, bool force = false);
    // 处理单个服务器的一批输出:节流上屏、Steam/Java 启动完成探测、
    // 错误解释。
    void processServerOutput(RunningServer& rs, const std::wstring& text);
    void cleanup(const std::string& name);
    std::string startSteam(const std::string& name, const json& cfg);
    // 容器后端:按 extra_data 的 docker_* 描述拼 `docker run` 并经 pty attach。
    // 仅 macOS(Posix)分支实现。
    std::string startDocker(const std::string& name, const json& cfgJson);
    // EXE/BAT 统一开服:可执行程序直接经 ConPTY 启动。
    std::string startGenericProgram(const std::string& name, const json& cfgJson, const std::string& ext);
    // ConPTY 优先、失败回退 PlainPipe 的统一启动(三处 start* 共用);
    // 失败返回 nullptr 且 err 填原因。
    std::unique_ptr<CCGSLConPty> startConpty(const std::vector<std::wstring>& command,
                                             const std::string& cwd, std::string& err);
    bool isStopCommand(const std::string& command) const;
    void emitState(const std::string& name, bool running);
    void emitOutput(const std::string& name, const std::wstring& text);
    void emitError(const std::string& name, const std::wstring& text);

    // Recursive: stopServer holds the lock while calling sendCommand /
    // the emit* helpers, which also lock (classic deadlock otherwise).
    mutable std::recursive_mutex m_mutex;
    std::map<std::string, RunningServer> m_servers;
    std::map<std::string, ServerExitStatus> m_trackedExits;
    std::thread m_pollThread;
    std::atomic<bool> m_stop{ false };

    StateCallback m_stateCb;
    OutputCallback m_outputCb;
    ErrorCallback m_errorCb;
    CrashCallback m_crashCb;

    std::mutex m_listenerMutex;
    std::vector<OutputCallback> m_outputListeners;
    std::vector<StateCallback> m_stateListeners;
    std::vector<ErrorCallback> m_errorListeners;
};

} // namespace ccgsl
