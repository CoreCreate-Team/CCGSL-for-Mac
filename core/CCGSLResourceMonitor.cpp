#include "pch.h"
#include "CCGSLResourceMonitor.h"

#include <windows.h>
#include <psapi.h>
#include <iphlpapi.h>
#include <chrono>
#include <vector>

namespace ccgsl {

namespace {
// 系统网络接口总收发字节(排除回环)。GetIfTable 的计数为 32 位,按模 2^32 求差。
bool systemNetOctets(ULONG64& inOctets, ULONG64& outOctets)
{
    ULONG size = 0;
    if (GetIfTable(nullptr, &size, FALSE) != ERROR_INSUFFICIENT_BUFFER) {
        return false;
    }
    std::vector<BYTE> buf(size);
    auto* table = reinterpret_cast<PMIB_IFTABLE>(buf.data());
    if (GetIfTable(table, &size, FALSE) != NO_ERROR) {
        return false;
    }
    ULONG64 in = 0;
    ULONG64 out = 0;
    for (DWORD i = 0; i < table->dwNumEntries; ++i) {
        const MIB_IFROW& row = table->table[i];
        if (row.dwType == IF_TYPE_SOFTWARE_LOOPBACK) {
            continue;
        }
        in += row.dwInOctets;
        out += row.dwOutOctets;
    }
    inOctets = in;
    outOctets = out;
    return true;
}

constexpr size_t kHistoryCap = 600; // 10 分钟(1 样本/秒)
} // namespace

CCGSLResourceMonitor::CCGSLResourceMonitor()
{
    m_thread = std::thread([this] { poll(); });
}

CCGSLResourceMonitor::~CCGSLResourceMonitor()
{
    m_stop = true;
    if (m_thread.joinable()) {
        m_thread.join();
    }
}

CCGSLResourceMonitor& CCGSLResourceMonitor::instance()
{
    static CCGSLResourceMonitor monitor;
    return monitor;
}

void CCGSLResourceMonitor::attach(const std::string& name, int64_t pid)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    auto& t = m_targets[name];
    ++t.refs;
    t.pid = pid;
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
        // 历史保留:监控页仍可查看该服务器停止前的曲线。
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
    std::vector<std::string> out;
    out.reserve(m_targets.size());
    for (const auto& [name, t] : m_targets) {
        (void)t;
        out.push_back(name);
    }
    return out;
}

void CCGSLResourceMonitor::sampleCpuPct(HANDLE h, CpuBaseline& bl, double& cpuPercent)
{
    cpuPercent = 0.0;
    if (bl.unavailable) {
        return;
    }
    __try {
        FILETIME kernel, user, create, exit;
        if (GetProcessTimes(h, &create, &exit, &kernel, &user)) {
            if (!bl.ready) {
                bl.prevKernel = kernel;
                bl.prevUser = user;
                FILETIME idle, sysKernel, sysUser;
                GetSystemTimes(&idle, &sysKernel, &sysUser);
                bl.prevSysTime =
                    (static_cast<ULONGLONG>(sysKernel.dwHighDateTime) << 32)
                    | sysKernel.dwLowDateTime;
                bl.ready = true;
                return;
            }
            const ULONGLONG k =
                (static_cast<ULONGLONG>(kernel.dwHighDateTime) << 32) | kernel.dwLowDateTime;
            const ULONGLONG u =
                (static_cast<ULONGLONG>(user.dwHighDateTime) << 32) | user.dwLowDateTime;
            const ULONGLONG prevK =
                (static_cast<ULONGLONG>(bl.prevKernel.dwHighDateTime) << 32)
                | bl.prevKernel.dwLowDateTime;
            const ULONGLONG prevU =
                (static_cast<ULONGLONG>(bl.prevUser.dwHighDateTime) << 32)
                | bl.prevUser.dwLowDateTime;
            const ULONGLONG procDelta = (k + u) - prevK - prevU;
            FILETIME idle, sysKernel, sysUser;
            if (GetSystemTimes(&idle, &sysKernel, &sysUser)) {
                const ULONGLONG sysNow =
                    (static_cast<ULONGLONG>(sysKernel.dwHighDateTime) << 32)
                    | sysKernel.dwLowDateTime;
                const ULONGLONG sysDelta = sysNow - bl.prevSysTime;
                if (sysDelta > 0) {
                    cpuPercent = static_cast<double>(procDelta) * 100.0
                                 / static_cast<double>(sysDelta);
                }
                bl.prevSysTime = sysNow;
            }
            bl.prevKernel = kernel;
            bl.prevUser = user;
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        bl.unavailable = true;
        cpuPercent = 0.0;
    }
}

void CCGSLResourceMonitor::poll()
{
    while (!m_stop) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1000));
        std::vector<std::pair<std::string, int64_t>> targets;
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            for (const auto& [name, t] : m_targets) {
                targets.emplace_back(name, t.pid);
            }
        }
        // 网络速率:每 tick 一次(系统级)。
        double netDown = 0.0;
        double netUp = 0.0;
        {
            ULONG64 in = 0, out = 0;
            if (systemNetOctets(in, out)) {
                const ULONGLONG now = GetTickCount64();
                if (!m_netBaseline) {
                    m_prevNetIn = in;
                    m_prevNetOut = out;
                    m_prevNetTick = now;
                    m_netBaseline = true;
                } else {
                    const ULONGLONG dt = now > m_prevNetTick ? now - m_prevNetTick : 0;
                    if (dt > 0) {
                        constexpr ULONG64 kCounterMod = 0x100000000ULL;
                        constexpr ULONG64 kMaxRatePerSec = 3000000000ULL; // 24 Gbps
                        ULONG64 dIn = (in >= m_prevNetIn) ? (in - m_prevNetIn)
                                                          : (kCounterMod - (m_prevNetIn - in));
                        ULONG64 dOut = (out >= m_prevNetOut) ? (out - m_prevNetOut)
                                                            : (kCounterMod - (m_prevNetOut - out));
                        if (dIn > kMaxRatePerSec) {
                            dIn = 0;
                        }
                        if (dOut > kMaxRatePerSec) {
                            dOut = 0;
                        }
                        netDown = static_cast<double>(dIn) * 1000.0 / static_cast<double>(dt);
                        netUp = static_cast<double>(dOut) * 1000.0 / static_cast<double>(dt);
                    }
                    m_prevNetIn = in;
                    m_prevNetOut = out;
                    m_prevNetTick = now;
                }
            }
        }
        const uint64_t tick = GetTickCount64();
        std::vector<std::pair<std::string, ResourceStats>> results;
        for (const auto& [name, pid] : targets) {
            if (pid == 0) {
                continue;
            }
            ResourceStats stats;
            HANDLE h = OpenProcess(PROCESS_QUERY_INFORMATION | PROCESS_VM_READ, FALSE,
                                   static_cast<DWORD>(pid));
            if (h) {
                // 内存。
                PROCESS_MEMORY_COUNTERS_EX pmc{};
                pmc.cb = sizeof(pmc);
                if (GetProcessMemoryInfo(h, reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&pmc),
                                         sizeof(pmc))) {
                    const SIZE_T bytes = pmc.PrivateUsage ? pmc.PrivateUsage : pmc.WorkingSetSize;
                    stats.memMb = static_cast<double>(bytes) / (1024.0 * 1024.0);
                    MEMORYSTATUSEX ms{};
                    ms.dwLength = sizeof(ms);
                    if (GlobalMemoryStatusEx(&ms)) {
                        stats.memPercent =
                            static_cast<double>(bytes) / static_cast<double>(ms.ullTotalPhys);
                        stats.memTotalMb =
                            static_cast<double>(ms.ullTotalPhys) / (1024.0 * 1024.0);
                    }
                }
                // CPU(每服务器独立基线,pid 变化自动重置)。
                CpuBaseline& bl = m_baselines[name];
                if (bl.pid != pid) {
                    bl = CpuBaseline{};
                    bl.pid = pid;
                }
                sampleCpuPct(h, bl, stats.cpuPercent);
                CloseHandle(h);
            }
            stats.netDownBps = netDown;
            stats.netUpBps = netUp;
            {
                std::lock_guard<std::mutex> lock(m_mutex);
                auto& hist = m_history[name];
                hist.push_back(MonitorSample{ tick, stats.cpuPercent, stats.memMb });
                while (hist.size() > kHistoryCap) {
                    hist.pop_front();
                }
                m_netDownHistory.push_back(netDown);
                while (m_netDownHistory.size() > kHistoryCap) {
                    m_netDownHistory.pop_front();
                }
                m_netUpHistory.push_back(netUp);
                while (m_netUpHistory.size() > kHistoryCap) {
                    m_netUpHistory.pop_front();
                }
            }
            results.emplace_back(name, stats);
        }
        if (m_statsCb) {
            for (const auto& [name, stats] : results) {
                m_statsCb(name, stats);
            }
        }
    }
}

} // namespace ccgsl
