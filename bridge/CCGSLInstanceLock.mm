// 跨实例共用同一份数据时的保护:说明见 CCGSLInstanceLock.h。
//
// 用 flock 而不是"自己写个 pid 文件当锁":flock 是内核级的,进程无论正常退出、崩溃还是被 kill -9
// 都会自动释放,不会留下"死锁把用户拦在门外"。登记文件只用来**读懂状态**(谁在跑、跑的是哪台),
// 真正互斥靠 flock;所以文件内容过时也只会退化成"陈旧 → 接管"。
#include "CCGSLInstanceLock.h"

#include "nlohmann/json.hpp"

#include <cerrno>
#include <cstdlib>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <mutex>
#include <string>
#include <sys/file.h>
#include <sys/stat.h>
#include <fcntl.h>
#include <signal.h>
#include <unistd.h>
#if defined(__APPLE__)
#include <libproc.h>
#endif

using json = nlohmann::json;

namespace {

std::mutex g_mutex;          // 同进程内串行化(多条启动路径可能并发)
std::string g_root;

std::string ccgslDir()      { return g_root.empty() ? std::string() : g_root + "/CCGSL"; }
std::string guardPath()     { return ccgslDir() + "/.crossinstance.lock"; }
std::string instancesPath() { return ccgslDir() + "/.instance.lock"; }
std::string runningPath()   { return ccgslDir() + "/.servers-running.json"; }

std::string readAll(const std::string &path)
{
    if (path.empty()) return std::string();
    FILE *f = std::fopen(path.c_str(), "rb");
    if (f == nullptr) return std::string();
    std::string out;
    char buf[8192];
    size_t n = 0;
    while ((n = std::fread(buf, 1, sizeof(buf), f)) > 0) out.append(buf, n);
    std::fclose(f);
    return out;
}

bool writeAll(const std::string &path, const std::string &data)
{
    if (path.empty()) return false;
    std::error_code ec;
    std::filesystem::create_directories(std::filesystem::path(path).parent_path(), ec);
    FILE *f = std::fopen(path.c_str(), "wb");
    if (f == nullptr) return false;
    const bool ok = std::fwrite(data.data(), 1, data.size(), f) == data.size()
                 && std::fflush(f) == 0;
    std::fclose(f);
    return ok;
}

json parseOr(const std::string &text, const json &fallback)
{
    if (text.empty()) return fallback;
    try {
        auto parsed = json::parse(text);
        return parsed.is_null() ? fallback : parsed;
    } catch (...) {
        return fallback;
    }
}

/// flock 有界等待:另一个实例正在读-改-写时等一小会,**绝不无限等**
/// (把用户界面卡住比重复启动更糟)。
class RootGuard
{
public:
    explicit RootGuard(int attempts = 50)
    {
        const std::string p = guardPath();
        if (p.empty()) return;
        std::error_code ec;
        std::filesystem::create_directories(std::filesystem::path(p).parent_path(), ec);
        m_fd = ::open(p.c_str(), O_RDWR | O_CREAT, 0644);
        if (m_fd < 0) return;
        for (int i = 0; i < attempts; ++i) {       // 默认最多 5 秒
            if (::flock(m_fd, LOCK_EX | LOCK_NB) == 0) { m_locked = true; return; }
            if (i + 1 < attempts) ::usleep(100 * 1000);
        }
    }
    ~RootGuard()
    {
        if (m_fd >= 0) {
            if (m_locked) ::flock(m_fd, LOCK_UN);
            ::close(m_fd);
        }
    }
    RootGuard(const RootGuard &) = delete;
    RootGuard &operator=(const RootGuard &) = delete;
    bool locked() const { return m_locked; }

private:
    int m_fd = -1;
    bool m_locked = false;
};

// 进程探测 = kill(0) + 可执行路径/进程名,用来区分"还活着"和"pid 被复用了"。

bool procAlive(long long pid)
{
    if (pid <= 0) return false;
    if (::kill(static_cast<pid_t>(pid), 0) == 0) return true;
    return errno == EPERM;      // 活着但没有权限发信号
}

struct ProcId {
    std::string name;           // proc_name(≈ ps -o comm=)
    std::string exec;           // proc_pidpath(可执行文件绝对路径)
    long long startSec = 0;     // 进程创建时刻(proc_pidinfo 的 pbi_start_tv*)
    long long startUsec = 0;

    /// pid 对应的**就是当初那个进程**吗(排除 pid 复用)。
    ///
    /// 判据优先用**进程创建时刻**:它在 fork 那一刻就定了,exec 也不会变 ——
    /// 而进程名/可执行路径会变。真机踩到过:启动闸门在 fork 之后、子进程 exec 之前
    /// 拿到 pid,那时子进程还是本应用的镜像(process=CCGSL),等它 exec 成 sh/java 之后
    /// 再比就"对不上" —— 于是另一实例把在跑的服务器判成 pid 复用,又启动了一遍。
    bool sameAs(const json &rec) const
    {
        const long long rs = rec.value("startSec", 0LL);
        const long long ru = rec.value("startUsec", 0LL);
        if (rs > 0 && startSec > 0) return rs == startSec && ru == startUsec;
        const std::string rn = rec.value("process", std::string());
        const std::string re = rec.value("executable", std::string());
        if (rn.empty() && re.empty()) return true;          // 没有身份信息 → 不据此误判
        if (!rn.empty() && !name.empty() && rn == name) return true;
        if (!re.empty() && !exec.empty() && re == exec) return true;
        return false;
    }
};

ProcId probeProcId(long long pid)
{
    ProcId id;
    if (pid <= 0) return id;
#if defined(__APPLE__)
    char buf[PROC_PIDPATHINFO_MAXSIZE];
    std::memset(buf, 0, sizeof(buf));
    if (::proc_name(static_cast<int>(pid), buf, sizeof(buf)) > 0) id.name = buf;
    std::memset(buf, 0, sizeof(buf));
    if (::proc_pidpath(static_cast<int>(pid), buf, sizeof(buf)) > 0) id.exec = buf;
    struct proc_bsdinfo info;
    std::memset(&info, 0, sizeof(info));
    if (::proc_pidinfo(static_cast<int>(pid), PROC_PIDTBSDINFO, 0, &info, sizeof(info))
        == static_cast<int>(sizeof(info))) {
        id.startSec = static_cast<long long>(info.pbi_start_tvsec);
        id.startUsec = static_cast<long long>(info.pbi_start_tvusec);
    }
#endif
    return id;
}

json myIdentity()
{
    const long long pid = static_cast<long long>(::getpid());
    const ProcId id = probeProcId(pid);
    json j;
    j["pid"] = pid;
    j["startedAt"] = static_cast<long long>(std::time(nullptr));
    j["process"] = id.name;
    j["executable"] = id.exec;
    j["startSec"] = id.startSec;
    j["startUsec"] = id.startUsec;
    return j;
}

json readInstances()
{
    const json doc = parseOr(readAll(instancesPath()), json::object());
    json list = json::array();
    if (doc.is_object() && doc.contains("instances") && doc["instances"].is_array()) {
        list = doc["instances"];
    }
    return list;
}


json readRunning()
{
    const json doc = parseOr(readAll(runningPath()), json::object());
    return doc.is_object() ? doc : json::object();
}

bool writeRunning(const json &doc)
{
    return writeAll(runningPath(), doc.dump(2) + "\n");
}

json recordFor(const json &doc, const std::string &name)
{
    if (!doc.is_object() || !doc.contains(name)) return json();
    return doc[name];
}

long long pidOf(const json &rec, const char *key)
{
    if (!rec.is_object() || !rec.contains(key)) return 0;
    if (rec[key].is_number_integer()) return rec[key].get<long long>();
    return 0;
}

json probeFor(const json &rec, long long myPid)
{
    json p;
    p["myPid"] = myPid;
    const long long owner = pidOf(rec, "instancePid");
    const long long srv = pidOf(rec, "serverPid");
    p["ownerAlive"] = rec.is_object() ? procAlive(owner) : false;
    const bool srvAlive = rec.is_object() && procAlive(srv);
    p["serverAlive"] = srvAlive;
    p["sameProcess"] = srvAlive ? probeProcId(srv).sameAs(rec) : false;
    return p;
}

thread_local std::string g_buffer;

const char *ret(const std::string &s)
{
    g_buffer = s;
    return g_buffer.c_str();
}

} // namespace

extern "C" int ccgsl_runlock_decide(const char *recordJson, const char *probeJson)
{
    const json rec = parseOr(recordJson != nullptr ? std::string(recordJson) : std::string(),
                             json());
    if (!rec.is_object() || (pidOf(rec, "instancePid") == 0 && pidOf(rec, "serverPid") == 0)) {
        return 0;                                   // 无登记 → 空闲
    }
    const json p = parseOr(probeJson != nullptr ? std::string(probeJson) : std::string(),
                           json::object());
    const long long myPid = p.value("myPid", 0LL);
    const long long owner = pidOf(rec, "instancePid");
    const bool ownerIsMe = owner != 0 && owner == myPid;
    const bool ownerAlive = p.value("ownerAlive", false);
    const std::string state = rec.value("state", std::string("running"));

    // starting/restarting 期间服务端 pid 还不是最终值,只能看"认领实例是否还在"。
    if (state == "starting" || state == "restarting") {
        if (!ownerAlive || ownerIsMe) return 3;      // 认领者已经不在了(崩了)→ 陈旧,接管
        return 2;                                   // 另一个实例正在启动/重启它,别插一脚
    }
    const long long srv = pidOf(rec, "serverPid");
    if (srv <= 0) {
        // 这类服务器(容器等)拿不到服务端 pid:还有活着的实例就只能保守拒绝
        return (ownerAlive && !ownerIsMe) ? 2 : 3;
    }
    const bool srvAlive = p.value("serverAlive", false);
    const bool sameProc = p.value("sameProcess", false);
    if (srvAlive && sameProc) {
        return ownerIsMe ? 1 : 2;                   // 真的在跑:自己的交给 core 原提示,别人的拒绝
    }
    return 3;
}

extern "C" const char *ccgsl_instancelock_decide(const char *lockJson, const char *probeJson)
{
    const json doc = parseOr(lockJson != nullptr ? std::string(lockJson) : std::string(),
                             json::object());
    const json p = parseOr(probeJson != nullptr ? std::string(probeJson) : std::string(),
                           json::object());
    const long long myPid = p.value("myPid", 0LL);
    json live = json::array(), stale = json::array(), reused = json::array();
    if (doc.is_object() && doc.contains("instances") && doc["instances"].is_array()) {
        for (const auto &e : doc["instances"]) {
            if (!e.is_object()) continue;
            const long long pid = pidOf(e, "pid");
            if (pid <= 0 || pid == myPid) continue;             // 自己不算"另一个实例"
            const std::string key = std::to_string(pid);
            const bool alive = p.contains("alive") && p["alive"].is_object()
                                   && p["alive"].contains(key)
                                   && p["alive"][key].is_boolean()
                               ? p["alive"][key].get<bool>() : false;
            const bool same = p.contains("sameProcess") && p["sameProcess"].is_object()
                                  && p["sameProcess"].contains(key)
                                  && p["sameProcess"][key].is_boolean()
                              ? p["sameProcess"][key].get<bool>() : true;
            if (!alive) stale.push_back(pid);
            else if (same) live.push_back(pid);
            else reused.push_back(pid);                          // pid 复用 → 当死条目
        }
    }
    json out;
    out["live"] = live;
    out["stale"] = stale;
    out["reused"] = reused;
    return ret(out.dump());
}

extern "C" const char *ccgsl_instance_lock_path(void)
{
    return ret(instancesPath());
}

extern "C" void ccgsl_instance_lock_set_root(const char *root)
{
    std::lock_guard<std::mutex> lock(g_mutex);
    g_root = root != nullptr ? std::string(root) : std::string();
}

extern "C" const char *ccgsl_instance_lock_register(void)
{
    std::lock_guard<std::mutex> lock(g_mutex);
    if (g_root.empty()) return ret("{\"status\":\"first\",\"others\":[],\"pruned\":0}");

    const json me = myIdentity();
    const long long myPid = me.value("pid", 0LL);
    json others = json::array();
    int pruned = 0;

    {
        RootGuard gate;
        json list = readInstances();
        json keep = json::array();
        for (const auto &e : list) {
            if (!e.is_object()) continue;
            const long long pid = pidOf(e, "pid");
            if (pid <= 0 || pid == myPid) continue;
            if (!procAlive(pid) || !probeProcId(pid).sameAs(e)) { pruned += 1; continue; }
            others.push_back(e);
            keep.push_back(e);
        }
        keep.push_back(me);
        json doc;
        doc["instances"] = keep;
        writeAll(instancesPath(), doc.dump(2) + "\n");
    }

    json out;
    out["status"] = others.empty() ? "first" : "shared";
    out["mine"] = myPid;
    out["others"] = others;
    out["pruned"] = pruned;
    return ret(out.dump());
}

extern "C" void ccgsl_instance_lock_unregister(void)
{
    std::lock_guard<std::mutex> lock(g_mutex);
    if (g_root.empty()) return;
    const long long myPid = static_cast<long long>(::getpid());
    RootGuard gate;
    json list = readInstances();
    json keep = json::array();
    for (const auto &e : list) {
        if (!e.is_object()) continue;
        if (pidOf(e, "pid") == myPid) continue;
        keep.push_back(e);
    }
    json doc;
    doc["instances"] = keep;
    writeAll(instancesPath(), doc.dump(2) + "\n");
}

extern "C" const char *ccgsl_run_gate_try(const char *serverName)
{
    std::lock_guard<std::mutex> lock(g_mutex);
    const std::string name = serverName != nullptr ? serverName : "";
    if (g_root.empty() || name.empty()) return ret("");

    const long long myPid = static_cast<long long>(::getpid());
    RootGuard gate;
    if (!gate.locked()) return ret("无法锁定服务器运行状态，请稍后再试。");
    json doc = readRunning();
    const json rec = recordFor(doc, name);
    const int verdict =
        ccgsl_runlock_decide(rec.dump().c_str(), probeFor(rec, myPid).dump().c_str());
    if (verdict == 2) {
        const bool starting = rec.is_object() && rec.value("state", std::string()) == "starting";
        return ret(starting
            ? "另一个窗口正在启动这台服务器，请稍候再试。"
            : "这台服务器已经在另一个窗口里启动了，这里不能重复启动。\n"
              "请先在那个窗口里停止它，再回到这里启动。");
    }
// 本实例已经在跑这一台:一个字都不动登记,原样交给 core 回它原来那句「服务器已在运行」。**必须**这样:
// core 会回失败,而失败路径会撤销认领 —— 若把在跑的那条登记改写成认领,撤销就把"这台在跑"的事实抹掉了,
// 另一个实例随即能再启一台(实测推演过,是真会漏的)。
    if (verdict == 1) return ret("");
    // 判定为 0(空闲)/ 3(陈旧)时写一条 state=starting 的认领,避免两个实例同时点启动都放行。
    json claim;
    claim["instancePid"] = myPid;
    const ProcId mine = probeProcId(myPid);
    claim["process"] = mine.name;
    claim["executable"] = mine.exec;
    claim["startSec"] = mine.startSec;
    claim["startUsec"] = mine.startUsec;
    claim["serverPid"] = 0;
    claim["state"] = "starting";
    claim["at"] = static_cast<long long>(std::time(nullptr));
    doc[name] = claim;
    if (!writeRunning(doc)) return ret("无法保存服务器运行状态，请稍后再试。");
    return ret("");
}

extern "C" int ccgsl_run_gate_owned_elsewhere(const char *serverName)
{
    std::unique_lock<std::mutex> lock(g_mutex, std::try_to_lock);
    if (!lock.owns_lock()) return 1;
    const std::string name = serverName != nullptr ? serverName : "";
    if (g_root.empty() || name.empty()) return 1;
    RootGuard gate(1);
    if (!gate.locked()) return 1;
    const json rec = recordFor(readRunning(), name);
    const long long myPid = static_cast<long long>(::getpid());
    return ccgsl_runlock_decide(rec.dump().c_str(), probeFor(rec, myPid).dump().c_str()) == 2;
}

extern "C" void ccgsl_run_gate_commit(const char *serverName, long long serverPid)
{
    std::lock_guard<std::mutex> lock(g_mutex);
    const std::string name = serverName != nullptr ? serverName : "";
    if (g_root.empty() || name.empty()) return;
    RootGuard gate;
    json doc = readRunning();
    json rec = recordFor(doc, name);
    if (!rec.is_object() || pidOf(rec, "instancePid") != static_cast<long long>(::getpid())) {
        return;
    }
    rec["serverPid"] = serverPid;
    rec["state"] = "running";
    if (serverPid > 0) {
        const ProcId id = probeProcId(serverPid);
        rec["process"] = id.name;
        rec["executable"] = id.exec;
        rec["startSec"] = id.startSec;      // fork 那刻就定了,不受"还没 exec"影响
        rec["startUsec"] = id.startUsec;
    }
    rec["at"] = static_cast<long long>(std::time(nullptr));
    doc[name] = rec;
    writeRunning(doc);
}

extern "C" void ccgsl_run_gate_abort(const char *serverName)
{
// 撤销**认领**:只清 state=starting 那一条。
// 为什么不能照清不误:同一个实例里重复点启动时闸门判成"本实例已在跑"而放行,core 接着回「服务器已在运行」
// ——**那也是失败路径**,会走到这里;若把在跑的登记一起清掉,另一个实例立刻就能再启一台(真漏点,自检逮到过)。
    std::lock_guard<std::mutex> lock(g_mutex);
    const std::string name = serverName != nullptr ? serverName : "";
    if (g_root.empty() || name.empty()) return;
    RootGuard gate;
    json doc = readRunning();
    json rec = recordFor(doc, name);
    if (!rec.is_object()) return;
    if (rec.value("state", std::string()) != "starting") return;
    if (pidOf(rec, "instancePid") != static_cast<long long>(::getpid())) return;
    doc.erase(name);
    writeRunning(doc);
}

// 只改状态、保留 pid:stopping=已经请它停但没退干净(必须继续挡别人);restarting=崩了自动重启中(别人别插一脚)。
extern "C" void ccgsl_run_gate_mark(const char *serverName, const char *state)
{
    std::lock_guard<std::mutex> lock(g_mutex);
    const std::string name = serverName != nullptr ? serverName : "";
    const std::string want = state != nullptr ? state : "";
    if (g_root.empty() || name.empty() || want.empty()) return;
    RootGuard gate;
    json doc = readRunning();
    json rec = recordFor(doc, name);
    if (!rec.is_object()) return;
    if (pidOf(rec, "instancePid") != static_cast<long long>(::getpid())) return;
    rec["state"] = want;
    doc[name] = rec;
    writeRunning(doc);
}

extern "C" void ccgsl_run_gate_clear(const char *serverName)
{
    std::lock_guard<std::mutex> lock(g_mutex);
    const std::string name = serverName != nullptr ? serverName : "";
    if (g_root.empty() || name.empty()) return;
    RootGuard gate;
    json doc = readRunning();
    if (!doc.contains(name)) return;
    doc.erase(name);
    writeRunning(doc);
}
