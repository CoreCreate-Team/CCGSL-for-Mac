/*
 * CCGSL - CoreCreateGameServerLauncher
 * Per-server scheduled tasks. 60s cron tick + output pattern matching.
 * Semantics fix kept: last_run=0 now fires on the current minute match.
 */
#pragma once

#include <functional>
#include <ctime>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <atomic>

#include "nlohmann/json.hpp"

namespace ccgsl {

using json = nlohmann::json;

class CCGSLScheduler
{
public:
    static CCGSLScheduler& instance();
#ifdef __APPLE__
    using StartServer = std::function<std::string(const std::string&)>;
    void start(StartServer startServer);
    std::string saveTasksIfCurrent(const std::string& serverName, const json& tasks,
                                   const std::string& snapshot);
#endif

    json tasks(const std::string& serverName) const;
    std::string saveTasks(const std::string& serverName, const json& tasks);
    std::string validateTask(const json& task) const;
    std::string cronNextRun(const std::string& expr) const; // "yyyy-MM-dd HH:mm" or ""
    // 任务下次执行时间(cron/interval/once 通用;已执行的 once 返回 "已执行")。
    std::string nextRun(const json& task) const;

    using TaskLogCallback = std::function<void(const std::string& serverName, const std::string& message)>;
    void setTaskLogCallback(TaskLogCallback cb) { m_taskLogCb = std::move(cb); }

private:
    CCGSLScheduler();
    ~CCGSLScheduler();

    void tick();
    void startWorker();
    static bool advanceTasks(json& list, std::time_t now,
                      const std::tm& localTime,
                      const std::function<bool(const json&, const char*)>& dispatch);
    void onServerOutput(const std::string& name, const std::wstring& text);
    void executeTask(const std::string& serverName, const json& task, const std::string& reason);

    mutable std::mutex m_mutex;
    std::map<std::string, json> m_cache;
    std::thread m_thread;
    std::atomic<bool> m_stop{ false };
#ifdef __APPLE__
    struct Listener {
        std::mutex mutex;
        bool active = true;
        std::deque<std::pair<std::string, std::wstring>> pending;
    };
    std::once_flag m_start;
    std::shared_ptr<Listener> m_listener = std::make_shared<Listener>();
    StartServer m_startServer;
#endif
    TaskLogCallback m_taskLogCb;
};

} // namespace ccgsl
