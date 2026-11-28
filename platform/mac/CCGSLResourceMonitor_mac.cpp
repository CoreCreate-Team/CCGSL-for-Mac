// [macOS] 平台实现 —— 替代 core/CCGSLResourceMonitor.cpp(Windows 用 PDH / GetProcessTimes / GetIfTable)。
//   · 进程 CPU : proc_pidinfo(PROC_PIDTASKINFO) 的累计 CPU 时间(纳秒)差值
//   · 进程内存 : 同一结构里的 resident_size(常驻集,对应 Windows 工作集)
//   · 系统内存 : host_statistics64 的活跃/联动/写入页 + sysctl hw.memsize
//   · 网络速率 : getifaddrs 的接口字节计数差值(与 Windows 的"系统级"口径一致)
// 历史与回调语义与 Windows 版一致:每秒一采样、每服务器保留 10 分钟、跨页面共享。
#include "core/CCGSLResourceMonitor.h"

#include "core/CCGSLLogger.h"

#include <ifaddrs.h>
#include <libproc.h>
#include <mach/mach.h>
#include <net/if.h>
#include <sys/sysctl.h>
#include <unistd.h>

#include <algorithm>
#include <cstring>

namespace ccgsl {

namespace {

constexpr size_t kMaxSamples = 600;   // 10 分钟 @1s,与 Windows 版一致

uint64_t nowNs()
{
    return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                     std::chrono::steady_clock::now().time_since_epoch())
                                     .count());
}

/// 系统内存总量(MB)
double totalMemoryMb()
{
    uint64_t bytes = 0;
    size_t len = sizeof(bytes);
    if (::sysctlbyname("hw.memsize", &bytes, &len, nullptr, 0) != 0) {
        return 0.0;
    }
    return static_cast<double>(bytes) / (1024.0 * 1024.0);
}

/// 系统已用内存(MB):活跃 + 联动 + 压缩 + 写入中(与活动监视器的口径接近)
double usedMemoryMb()
{
    mach_port_t host = mach_host_self();
    vm_statistics64_data_t vm{};
    mach_msg_type_number_t count = HOST_VM_INFO64_COUNT;
    if (host_statistics64(host, HOST_VM_INFO64, reinterpret_cast<host_info64_t>(&vm), &count)
        != KERN_SUCCESS) {
        return 0.0;
    }
    const double pageMb = static_cast<double>(vm_page_size) / (1024.0 * 1024.0);
    const double pages = static_cast<double>(vm.active_count) + vm.wire_count
                         + vm.compressor_page_count;
    return pages * pageMb;
}

/// 网络累计字节(getifaddrs:所有 Up 且非回环接口)
void netTotals(uint64_t& in, uint64_t& out)
{
    in = 0;
    out = 0;
    struct ifaddrs* addrs = nullptr;
    if (::getifaddrs(&addrs) != 0 || addrs == nullptr) {
        return;
    }
    for (struct ifaddrs* a = addrs; a != nullptr; a = a->ifa_next) {
        if (a->ifa_addr == nullptr || a->ifa_addr->sa_family != AF_LINK) {
            continue;
        }
        if ((a->ifa_flags & IFF_UP) == 0 || (a->ifa_flags & IFF_LOOPBACK) != 0) {
            continue;
        }
        if (a->ifa_data == nullptr) {
            continue;
        }
        const auto* data = static_cast<const struct if_data*>(a->ifa_data);
        in += data->ifi_ibytes;
        out += data->ifi_obytes;
    }
    ::freeifaddrs(addrs);
}

}  // namespace

CCGSLResourceMonitor& CCGSLResourceMonitor::instance()
{
    static CCGSLResourceMonitor monitor;
    return monitor;
}

CCGSLResourceMonitor::CCGSLResourceMonitor()
{
    m_thread = std::thread([this] {
        while (!m_stop.load()) {
            std::this_thread::sleep_for(std::chrono::seconds(1));
            if (m_stop.load()) {
                break;
            }
            try {
                poll();
            } catch (...) {
                // 采样线程绝不能被异常打死:它挂了监控页会一直空白且没有提示。
            }
        }
    });
}

CCGSLResourceMonitor::~CCGSLResourceMonitor()
{
    m_stop = true;
    if (m_thread.joinable()) {
        m_thread.join();
    }
}

void CCGSLResourceMonitor::attach(const std::string& name, int64_t pid)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    auto& t = m_targets[name];
    t.pid = pid;
    ++t.refs;   // 引用计数:进程生命周期与页面各订阅一次,谁先退都不影响另一个
    CCGSL_LOG_INFO("monitor: attach " + name + " pid=" + std::to_string(pid)
                   + " refs=" + std::to_string(t.refs));
}

void CCGSLResourceMonitor::detach(const std::string& name)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    const auto it = m_targets.find(name);
    if (it == m_targets.end()) {
        return;
    }
    if (--it->second.refs <= 0) {
        m_targets.erase(it);
        m_baselines.erase(name);
    }
}

std::deque<MonitorSample> CCGSLResourceMonitor::historyFor(const std::string& name) const
{
    std::lock_guard<std::mutex> lock(m_mutex);
    const auto it = m_history.find(name);
    return it == m_history.end() ? std::deque<MonitorSample>() : it->second;
}

std::deque<double> CCGSLResourceMonitor::globalNetDownHistory() const
{
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_netDownHistory;
}

std::deque<double> CCGSLResourceMonitor::globalNetUpHistory() const
{
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_netUpHistory;
}

std::vector<std::string> CCGSLResourceMonitor::trackedNames() const
{
    std::lock_guard<std::mutex> lock(m_mutex);
    std::vector<std::string> names;
    names.reserve(m_targets.size());
    for (const auto& [name, _] : m_targets) {
        names.push_back(name);
    }
    return names;
}

void CCGSLResourceMonitor::sampleCpuPct(int64_t pid, CpuBaseline& bl, double& cpuPercent)
{
    cpuPercent = 0.0;
    if (pid <= 0) {
        bl.unavailable = true;
        return;
    }
    struct proc_taskinfo info {};
    const int r = ::proc_pidinfo(static_cast<int>(pid), PROC_PIDTASKINFO, 0, &info, sizeof(info));
    if (r != static_cast<int>(sizeof(info))) {
        bl.unavailable = true;
        return;
    }
    const uint64_t cpuNs = static_cast<uint64_t>(info.pti_total_user + info.pti_total_system);
    const uint64_t wallNs = nowNs();
    if (bl.ready) {
        const uint64_t dCpu = cpuNs >= bl.prevCpuNs ? cpuNs - bl.prevCpuNs : 0;
        const uint64_t dWall = wallNs > bl.prevWallNs ? wallNs - bl.prevWallNs : 0;
        if (dWall > 0) {
            // 与 Windows 版口径一致:相对单核的百分比(多核可超过 100%)
            cpuPercent = 100.0 * static_cast<double>(dCpu) / static_cast<double>(dWall);
        }
    }
    bl.prevCpuNs = cpuNs;
    bl.prevWallNs = wallNs;
    bl.ready = true;
    bl.unavailable = false;
}

void CCGSLResourceMonitor::poll()
{
    const double totalMb = totalMemoryMb();
    uint64_t netIn = 0;
    uint64_t netOut = 0;
    netTotals(netIn, netOut);
    const uint64_t now = static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now().time_since_epoch())
            .count());
    double netDown = 0.0;
    double netUp = 0.0;
    if (m_netBaseline && now > m_prevNetTick) {
        const double dt = static_cast<double>(now - m_prevNetTick) / 1000.0;
        if (dt > 0) {
            netDown = static_cast<double>(netIn >= m_prevNetIn ? netIn - m_prevNetIn : 0) / dt;
            netUp = static_cast<double>(netOut >= m_prevNetOut ? netOut - m_prevNetOut : 0) / dt;
        }
    }
    m_prevNetIn = netIn;
    m_prevNetOut = netOut;
    m_prevNetTick = now;
    m_netBaseline = true;

    std::vector<std::pair<std::string, int64_t>> targets;
    StatsCallback cb;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        for (const auto& [name, t] : m_targets) {
            targets.emplace_back(name, t.pid);
        }
        cb = m_statsCb;
    }

    for (const auto& [name, pid] : targets) {
        ResourceStats stats;
        stats.memTotalMb = totalMb;
        stats.netDownBps = netDown;
        stats.netUpBps = netUp;

        struct proc_taskinfo info {};
        const int r = ::proc_pidinfo(static_cast<int>(pid), PROC_PIDTASKINFO, 0, &info, sizeof(info));
        if (r == static_cast<int>(sizeof(info))) {
            stats.memMb = static_cast<double>(info.pti_resident_size) / (1024.0 * 1024.0);
            if (totalMb > 0) {
                stats.memPercent = 100.0 * stats.memMb / totalMb;
            }
        }
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            sampleCpuPct(pid, m_baselines[name], stats.cpuPercent);
        }

        {
            std::lock_guard<std::mutex> lock(m_mutex);
            auto& hist = m_history[name];
            hist.push_back(MonitorSample { now, stats.cpuPercent, stats.memMb });
            while (hist.size() > kMaxSamples) {
                hist.pop_front();
            }
            m_netDownHistory.push_back(netDown);
            while (m_netDownHistory.size() > kMaxSamples) {
                m_netDownHistory.pop_front();
            }
            m_netUpHistory.push_back(netUp);
            while (m_netUpHistory.size() > kMaxSamples) {
                m_netUpHistory.pop_front();
            }
        }

        if (cb) {
            cb(name, stats);   // 回调在采样线程:调用方自行切线程(与 Windows 版一致)
        }
    }
}

}  // namespace ccgsl
