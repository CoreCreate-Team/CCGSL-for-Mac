/*
 * CCGSL - CoreCreateGameServerLauncher
 * 多服务器资源监控:1s 轮询所有已 attach 的服务器进程(内存 USS->RSS
 * 回退 / CPU GetProcessTimes 差值 / 系统网络速率),中心化保存每服务器
 * 10 分钟历史(跨页面共享,页面销毁重建后依然完整)。
 */
#pragma once

#include <atomic>
#include <deque>
#include <functional>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#if defined(_WIN32)
#include <windows.h>
#else
// [macOS] 公有接口不依赖任何 Windows 类型;私有实现各平台一套(见下)。
#include <cstdint>
#endif

namespace ccgsl {

struct ResourceStats {
    double memMb = 0.0;
    double memPercent = 0.0;
    double memTotalMb = 0.0;
    double cpuPercent = 0.0;
    double netDownBps = 0.0; // 系统网络接口下行字节/秒
    double netUpBps = 0.0;   // 系统网络接口上行字节/秒
};

// 每服务器一个历史样本(1 样本/秒,timestampMs=GetTickCount64)。
struct MonitorSample {
    uint64_t timestampMs = 0;
    double cpuPercent = 0.0;
    double memMb = 0.0;
};

class CCGSLResourceMonitor
{
public:
    static CCGSLResourceMonitor& instance();

    // 引用计数挂载:同一服务器可被多处订阅(进程生命周期 + 页面),计数归零才停止采样。
    void attach(const std::string& name, int64_t pid);
    void detach(const std::string& name);

    // 实时回调(poll 线程触发,须线程安全):每个已挂载服务器每秒一次。
    using StatsCallback = std::function<void(const std::string& name, const ResourceStats&)>;
    void setStatsCallback(StatsCallback cb) { m_statsCb = std::move(cb); }

    // 中心化历史(上限 600 样本 ≈ 10 分钟;返回拷贝,跨线程安全)。
    std::deque<MonitorSample> historyFor(const std::string& name) const;
    std::deque<double> globalNetDownHistory() const;
    std::deque<double> globalNetUpHistory() const;
    std::vector<std::string> trackedNames() const;

private:
    // CPU 采样基线状态(poll 线程独占)。
    // [macOS] 分平台:Windows 用 FILETIME 累计值算差值;macOS 用 proc_pidinfo
    // 的累计 CPU 时间(纳秒)+ 系统 tick 差值。
    struct CpuBaseline {
        int64_t pid = 0;
        bool ready = false;
        bool unavailable = false;
#if defined(_WIN32)
        FILETIME prevKernel{};
        FILETIME prevUser{};
        ULONGLONG prevSysTime = 0;
#else
        uint64_t prevCpuNs = 0;
        uint64_t prevWallNs = 0;
#endif
    };

    CCGSLResourceMonitor();
    ~CCGSLResourceMonitor();
    void poll();
#if defined(_WIN32)
    // SEH 隔离的 CPU 采样(函数内不得有需要展开的对象,C2712)。
    static void sampleCpuPct(HANDLE h, CpuBaseline& bl, double& cpuPercent);
#else
    // [macOS] 用 libproc 的累计 CPU 时间算占用率(无需句柄)。
    static void sampleCpuPct(int64_t pid, CpuBaseline& bl, double& cpuPercent);
#endif

    struct Target {
        int64_t pid = 0;
        int refs = 0;
    };

    mutable std::mutex m_mutex;
    std::map<std::string, Target> m_targets;
    std::map<std::string, std::deque<MonitorSample>> m_history;
    std::deque<double> m_netDownHistory;
    std::deque<double> m_netUpHistory;
    std::atomic<bool> m_stop{ false };
    std::thread m_thread;
    StatsCallback m_statsCb;

    std::map<std::string, CpuBaseline> m_baselines;
    bool m_netBaseline = false;
#if defined(_WIN32)
    ULONG64 m_prevNetIn = 0;
    ULONG64 m_prevNetOut = 0;
    ULONGLONG m_prevNetTick = 0;
#else
    uint64_t m_prevNetIn = 0;
    uint64_t m_prevNetOut = 0;
    uint64_t m_prevNetTick = 0;
#endif
};

} // namespace ccgsl
