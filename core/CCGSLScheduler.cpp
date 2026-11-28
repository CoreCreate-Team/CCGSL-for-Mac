#include "pch.h"
#include "CCGSLScheduler.h"

#include "CCGSLCommon.h"
#include "CCGSLCron.h"
#include "CCGSLFileUtils.h"
#include "CCGSLI18n.h"
#include "CCGSLJsonSafe.h"
#include "CCGSLLogger.h"
#include "CCGSLServerManager.h"
#include "CCGSLServerProcess.h"

#include <regex>

#ifdef __APPLE__
#include "bridge/CCGSLInstanceLock.h"

#include <cstdio>
#include <cstdlib>
#include <fcntl.h>
#include <sys/file.h>
#include <unistd.h>
#endif

namespace ccgsl {

namespace {

// 计划任务配置:存于受保护的 serverconfig/<name>/scheduler_config.json
// (外部导入/自定义路径的服务器目录不可写入,统一放 serverconfig)。
std::string taskFilePath(const std::string& serverName)
{
    return "serverconfig/" + serverName + "/scheduler_config.json";
}

// 旧位置(上一版目录名 ServersConfig/ 与服务器目录内),读取时回退兼容。
std::string legacyTaskFilePath(const std::string& serverName)
{
    return ccgsl::serverRootDir() + "/" + serverName + "/scheduler_config.json";
}

std::string legacyConfigDirTaskFilePath(const std::string& serverName)
{
    return "ServersConfig/" + serverName + "/scheduler_config.json";
}

json readTasks(const std::string& serverName)
{
#ifdef __APPLE__
    // Keep the first existing file authoritative, even when malformed.
    // A worker must not migrate a legacy file over unreadable canonical data.
    for (const auto& file : {taskFilePath(serverName), legacyConfigDirTaskFilePath(serverName),
                             legacyTaskFilePath(serverName)}) {
        std::error_code error;
        const bool exists = std::filesystem::exists(utf8ToWide(file), error);
        if (error) return json::array();
        if (!exists) continue;
        const auto parsed = json::parse(readFile(file), nullptr, false);
        if (!parsed.is_object() || !parsed.contains("tasks") || !parsed["tasks"].is_array()) {
            return json::array();
        }
        return parsed["tasks"];
    }
#else
    std::string content = readFile(taskFilePath(serverName));
    if (content.empty()) {
        content = readFile(legacyConfigDirTaskFilePath(serverName));
    }
    if (content.empty()) {
        content = readFile(legacyTaskFilePath(serverName));
    }
    if (content.empty()) {
        return json::array();
    }
    try {
        auto root = json::parse(content);
        if (root.is_object() && root.contains("tasks") && root["tasks"].is_array()) {
            return root["tasks"];
        }
    } catch (...) {
    }
#endif
    return json::array();
}

std::vector<std::string> allServerNames()
{
    std::vector<std::string> names;
    for (const auto& v : CCGSLServerManager::instance().serverList()) {
        if (v.is_object() && !jget(v, "name", std::string()).empty()) {
            names.push_back(jget(v, "name", std::string()));
        }
    }
    return names;
}

#ifdef __APPLE__
// The periodic worker and editors in other windows share the on-disk task list.
class TaskFileLease
{
public:
    TaskFileLease()
        : m_fd(::open("CCGSL/.scheduler.lock", O_RDWR | O_CREAT | O_CLOEXEC | O_NOFOLLOW, 0600))
    {
        if (m_fd >= 0 && ::flock(m_fd, LOCK_EX | LOCK_NB) == 0) {
            return;
        }
        if (m_fd >= 0) {
            ::close(m_fd);
        }
        m_fd = -1;
    }

    ~TaskFileLease()
    {
        if (m_fd >= 0) ::close(m_fd);
    }
    TaskFileLease(const TaskFileLease&) = delete;
    TaskFileLease& operator=(const TaskFileLease&) = delete;
    bool locked() const { return m_fd >= 0; }

private:
    int m_fd;
};

bool writeTasks(const std::string& path, const std::string& bytes)
{
    std::error_code error;
    const std::filesystem::path target(utf8ToWide(path));
    std::filesystem::create_directories(target.parent_path(), error);
    if (error) return false;
    std::string temporary = path + ".tmp.XXXXXX";
    const int fd = ::mkstemp(temporary.data());
    if (fd < 0) return false;
    FILE* output = ::fdopen(fd, "wb");
    if (!output) {
        ::close(fd);
        ::unlink(temporary.c_str());
        return false;
    }
    const bool wrote = std::fwrite(bytes.data(), 1, bytes.size(), output) == bytes.size();
    const bool closed = std::fclose(output) == 0;
    if (wrote && closed && ::rename(temporary.c_str(), path.c_str()) == 0) return true;
    ::unlink(temporary.c_str());
    return false;
}

#endif

std::string persistTasks(const std::string& serverName, const json& tasks)
{
    json root;
    root["tasks"] = tasks.is_array() ? tasks : json::array();
#ifdef __APPLE__
    if (!writeTasks(taskFilePath(serverName), root.dump(2))) {
#else
    if (!writeFile(taskFilePath(serverName), root.dump(2))) {
#endif
        return "无法写入任务配置";
    }
    std::error_code ec;
    std::filesystem::remove(utf8ToWide(legacyTaskFilePath(serverName)), ec);
    ec.clear();
    std::filesystem::remove(utf8ToWide(legacyConfigDirTaskFilePath(serverName)), ec);
    return {};
}

} // namespace

CCGSLScheduler::CCGSLScheduler()
{
#ifndef __APPLE__
    startWorker();
    CCGSLServerProcess::instance().addOutputListener(
        [this](const std::string& name, const std::wstring& text) { onServerOutput(name, text); });
#endif
}

#ifdef __APPLE__
void CCGSLScheduler::start(StartServer startServer)
{
    std::call_once(m_start, [this, &startServer] {
        m_startServer = std::move(startServer);
        CCGSLServerProcess::instance().addOutputListener(
            [listener = m_listener](const std::string& name, const std::wstring& text) {
                std::lock_guard lock(listener->mutex);
                if (!listener->active) return;
                if (listener->pending.size() >= 512) listener->pending.pop_front();
                listener->pending.emplace_back(name, text);
            });
        startWorker();
    });
}
#endif

void CCGSLScheduler::startWorker()
{
    // An exception escaping this detached thread would std::terminate the
    // whole app (corrupt task files, invalid regex patterns...): every tick
    // is therefore total.
    m_thread = std::thread([this] {
        while (!m_stop) {
            try {
                tick();
            } catch (const std::exception& e) {
                CCGSLLogger::instance().error("scheduler tick exception: " + std::string(e.what()));
            } catch (...) {
                CCGSLLogger::instance().error("scheduler tick unknown exception");
            }
            for (int i = 0; i < 25 && !m_stop; ++i) {
#ifdef __APPLE__
                decltype(m_listener->pending) output;
                {
                    std::lock_guard lock(m_listener->mutex);
                    output.swap(m_listener->pending);
                }
                for (const auto& [name, text] : output) {
                    if (!m_stop) onServerOutput(name, text);
                }
#endif
                std::this_thread::sleep_for(std::chrono::milliseconds(200));
            }
        }
    });
}

CCGSLScheduler::~CCGSLScheduler()
{
#ifdef __APPLE__
    {
        std::lock_guard lock(m_listener->mutex);
        m_listener->active = false;
    }
#endif
    m_stop = true;
    if (m_thread.joinable()) {
        m_thread.join();
    }
}

CCGSLScheduler& CCGSLScheduler::instance()
{
    static CCGSLScheduler scheduler;
    return scheduler;
}

json CCGSLScheduler::tasks(const std::string& serverName) const
{
#ifdef __APPLE__
    return readTasks(serverName);
#else
    std::lock_guard<std::mutex> lock(m_mutex);
    const auto it = m_cache.find(serverName);
    return it != m_cache.end() ? it->second : readTasks(serverName);
#endif
}

std::string CCGSLScheduler::saveTasks(const std::string& serverName, const json& tasks)
{
#ifdef __APPLE__
    TaskFileLease lease;
    if (!lease.locked()) return "计划任务正在更新，请稍后重试";
    return persistTasks(serverName, tasks);
#else
    const auto error = persistTasks(serverName, tasks);
    if (!error.empty()) return error;
    std::lock_guard<std::mutex> lock(m_mutex);
    m_cache[serverName] = tasks;
    return std::string();
#endif
}

#ifdef __APPLE__
std::string CCGSLScheduler::saveTasksIfCurrent(const std::string& serverName, const json& tasks,
                                              const std::string& snapshot)
{
    TaskFileLease lease;
    if (!lease.locked() || readTasks(serverName).dump() != snapshot) {
        return "计划任务已更新，请重试";
    }
    return persistTasks(serverName, tasks);
}
#endif

std::string CCGSLScheduler::validateTask(const json& task) const
{
    const std::string name = trim(jget(task, "name", std::string()));
    if (name.empty()) {
        return "请输入任务名称";
    }
    const std::string type = jget(task, "type", std::string());
    const json extra = jget(task, "extra_data", json::object());
    if (type == "interval") {
        const long long interval = jget(extra, "interval_seconds", 0LL);
        if (interval <= 0) {
            return "间隔必须大于 0 秒";
        }
        if (interval > 365LL * 24 * 3600) {
            return "间隔不能超过一年";
        }
    } else if (type == "once") {
        if (jget(extra, "run_at", 0LL) <= 0) {
            return "延时单次任务缺少执行时间";
        }
    } else {
        const std::string trigger = trim(type == "cron" ? jget(task, "cron", std::string())
                                                        : jget(task, "pattern", std::string()));
        if (trigger.empty()) {
            return "请输入匹配模式或 Cron 表达式";
        }
        if (type == "pattern") {
            try {
                std::regex re(trigger);
            } catch (const std::exception& e) {
                return std::string("正则表达式无效: ") + e.what();
            }
        } else {
            std::string err;
            if (!CCGSLCron::validate(trigger, &err)) {
                return "Cron 表达式无效: " + err;
            }
        }
    }
    if (jget(task, "action", std::string()) == "command" && trim(jget(task, "value", std::string())).empty()) {
        return "请输入要发送的指令";
    }
    return std::string();
}

std::string CCGSLScheduler::cronNextRun(const std::string& expr) const
{
    std::string err;
    if (!CCGSLCron::validate(expr, &err)) {
        return std::string();
    }
    const auto next = CCGSLCron::nextRun(expr, std::chrono::system_clock::now());
    if (next.time_since_epoch().count() == 0) {
        return std::string();
    }
    const std::time_t tt = std::chrono::system_clock::to_time_t(next);
    std::tm tm{};
    localtime_s(&tm, &tt);
    char buf[32];
    std::strftime(buf, sizeof(buf), "%Y-%m-%d %H:%M", &tm);
    return buf;
}

std::string CCGSLScheduler::nextRun(const json& task) const
{
    const auto fmt = [](const std::time_t tt) {
        std::tm tm{};
        localtime_s(&tm, &tt);
        char buf[32];
        std::strftime(buf, sizeof(buf), "%Y-%m-%d %H:%M:%S", &tm);
        return std::string(buf);
    };
    const std::string type = jget(task, "type", std::string());
    const json extra = jget(task, "extra_data", json::object());
    if (type == "interval") {
        const long long due = jget(extra, "next_due", 0LL);
        return due > 0 ? fmt(static_cast<std::time_t>(due)) : std::string();
    }
    if (type == "once") {
        if (jget(extra, "executed", false)) {
            return ccgsl::wideToUtf8(ccgsl::trs(L"已执行(")) + (jget(extra, "executed_at", 0LL) > 0
                ? fmt(static_cast<std::time_t>(jget(extra, "executed_at", 0LL))) : std::string()) + ")";
        }
        const long long at = jget(extra, "run_at", 0LL);
        return at > 0 ? fmt(static_cast<std::time_t>(at)) : std::string();
    }
    if (type == "cron") {
        return cronNextRun(jget(task, "cron", std::string()));
    }
    return std::string();
}

void CCGSLScheduler::tick()
{
    const auto names = allServerNames();
    const auto now = std::chrono::system_clock::now();
    const std::time_t tNow = std::chrono::system_clock::to_time_t(now);
    std::tm tmNow{};
    localtime_s(&tmNow, &tNow);

    for (const auto& name : names) {
#ifdef __APPLE__
        const bool runningHere = CCGSLServerProcess::instance().isRunning(name);
        std::vector<std::pair<json, std::string>> due;
        {
            TaskFileLease lease;
            if (!lease.locked() || ccgsl_run_gate_owned_elsewhere(name.c_str())) continue;
            auto list = tasks(name);
            if (!advanceTasks(list, tNow, tmNow, [&due, runningHere](const json& task, const char* reason) {
                    if (runningHere || jget(task, "action", std::string()) == "start") {
                        due.emplace_back(task, reason);
                        return true;
                    }
                    return false;
                })) continue;
            // Claim each occurrence before dispatch. A second worker can never act on
            // the old occurrence while this one starts or talks to a server.
            const auto error = persistTasks(name, list);
            if (!error.empty()) {
                CCGSL_LOG_ERROR(error);
                continue;
            }
        }
        for (const auto& [task, reason] : due) {
            // Start also claims the ordinary run gate at launch. Other actions remain
            // local to the owner of the running process and never reach a remote window.
            const auto action = jget(task, "action", std::string());
            if (action == "start" || CCGSLServerProcess::instance().isRunning(name)) {
                executeTask(name, task, reason);
            }
        }
#else
        auto list = tasks(name);
        if (advanceTasks(list, tNow, tmNow, [this, &name](const json& task, const char* reason) {
                executeTask(name, task, reason);
                return true;
            })) saveTasks(name, list);
#endif
    }
}

bool CCGSLScheduler::advanceTasks(json& list, std::time_t now,
                                 const std::tm& localTime,
                                 const std::function<bool(const json&, const char*)>& dispatch)
{
    if (!list.is_array()) return false;
    const int64_t nowSecs = static_cast<int64_t>(now);
    bool dirty = false;
    for (auto& v : list) {
        if (!v.is_object() || !jget(v, "enabled", true)) continue;
        const std::string type = jget(v, "type", std::string());
        if (type == "cron") {
                const std::string expr = jget(v, "cron", std::string());
                const int64_t lastRun = jget(v, "last_run", 0LL);
                if (lastRun > 0 && nowSecs - lastRun < 60) {
                    continue; // same-minute de-dup
                }
                // Semantics fix: last_run=0 fires on current-minute match.
                if (CCGSLCron::matches(expr, localTime) && dispatch(v, "Cron 定时触发")) {
                    v["last_run"] = nowSecs;
                    dirty = true;
                }
        } else if (type == "interval") {
                // 每间隔 X 执行一次:next_due 到点即执行并顺延。
                json extra = jget(v, "extra_data", json::object());
                long long due = jget(extra, "next_due", 0LL);
                const long long interval = jget(extra, "interval_seconds", 0LL);
                if (interval <= 0) {
                    continue;
                }
                if (due <= 0) {
                    due = nowSecs + interval; // 首次:创建后一个间隔再执行
                    extra["next_due"] = due;
                    v["extra_data"] = extra;
                    dirty = true;
                } else if (nowSecs >= due && dispatch(v, "间隔触发")) {
                    v["last_run"] = nowSecs;
                    extra["next_due"] = nowSecs + interval;
                    v["extra_data"] = extra;
                    dirty = true;
                }
        } else if (type == "once") {
                // 延时单次:到点执行一次,随后标记已执行并停用。
                json extra = jget(v, "extra_data", json::object());
                const long long at = jget(extra, "run_at", 0LL);
                if (at > 0 && nowSecs >= at && dispatch(v, "延时单次触发")) {
                    v["last_run"] = nowSecs;
                    extra["executed"] = true;
                    extra["executed_at"] = nowSecs;
                    v["extra_data"] = extra;
                    v["enabled"] = false;
                    dirty = true;
                }
        }
    }
    return dirty;
}

void CCGSLScheduler::onServerOutput(const std::string& name, const std::wstring& text)
{
    const json list = tasks(name);
    if (!list.is_array()) {
        return;
    }
    const std::string utf8Text = wideToUtf8(text);
    for (const auto& v : list) {
        if (!v.is_object() || !jget(v, "enabled", true) || jget(v, "type", std::string()) != "pattern") {
            continue;
        }
        try {
            std::regex re(jget(v, "pattern", std::string()));
            if (std::regex_search(utf8Text, re)) {
                executeTask(name, v, "输出匹配触发");
            }
        } catch (...) {
        }
    }
}

void CCGSLScheduler::executeTask(const std::string& serverName, const json& task,
                                 const std::string& reason)
{
    const std::string action = jget(task, "action", std::string());
    const std::string value = jget(task, "value", std::string());
    const std::string taskName = jget(task, "name", std::string());
    std::string message = "执行任务「" + taskName + "」(" + reason + "): ";
    if (action == "command") {
        CCGSLServerProcess::instance().sendCommand(serverName, value);
        message += "发送指令 " + value;
    } else if (action == "save") {
        CCGSLServerProcess::instance().sendCommand(serverName, "save-all");
        message += "保存存档";
    } else if (action == "stop") {
        CCGSLServerProcess::instance().stopServer(serverName);
        message += "关闭服务器";
    } else if (action == "start") {
#ifdef __APPLE__
        const std::string err = m_startServer(serverName);
#else
        const std::string err = CCGSLServerProcess::instance().startServer(serverName);
#endif
        message += err.empty() ? "开启服务器" : "开启服务器失败: " + err;
    } else {
        message += "未知动作";
    }
    CCGSL_LOG_INFO(message);
    if (m_taskLogCb) {
        m_taskLogCb(serverName, message);
    }
}

} // namespace ccgsl
