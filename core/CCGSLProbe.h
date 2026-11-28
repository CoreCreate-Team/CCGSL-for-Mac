/*
 * CCGSL - CoreCreateGameServerLauncher
 * 取证埋点(诊断用,统一前缀 probe:)—— 单一实现,header-only。
 *
 * 为什么放在 core:网络拉取(CCGSLDownloadApi)、已下载核心清单/整文件 MD5
 * (CCGSLDownloadEntries)都在 core 层,这些点必须能看到"耗时 + 线程 id +
 * 是否 UI 线程",所以实现放在下层;ui 层通过 ui/ActionGuard.h 转发使用。
 *
 * 设计目标:没有 dump 时,用户下次卡死/闪退后能直接从磁盘日志读出
 * 「卡在哪一步、卡了多久、在哪个线程上」。
 *   1) ProbeScope 成对记录阶段(进入/离开),带毫秒时间戳、耗时、线程 id、
 *      是否 UI 线程;耗时 > kProbeSlowMs 打 [SLOW xxxms];离开时正在抛异常
 *      打 [EXCEPTION]。
 *   2) 全局"最近阶段"标记:内存一份 + 每次阶段切换覆盖写
 *      CCGSL\Logs\last-stage.log。fail-fast(0xC000027B)会绕过 VEH /
 *      std::terminate / 未处理异常过滤器 / XAML UnhandledException 全部钩子,
 *      普通日志可能丢掉最后一行,而这个文件仍能从磁盘读到"最后一步"。
 *
 * 开销与行为:每个阶段两次小文件覆盖写(约 100 字节)+ 一行日志;不睡眠、
 * 不改超时、不改任何 UI/业务逻辑。阶段+耗时+线程常开(last-stage.log 不受
 * 「开发模式」开关影响);详细日志行走 CCGSLLogger(跟随开发模式)。
 * 本文件与各调用点可在定位完成后整体删除。
 *
 * 依赖:需要 pch.h 已引入的 <windows.h>(GetCurrentThreadId / GetLocalTime);
 * 本项目所有 TU 都以 pch.h 开头,故此处不再重复引入 windows.h。
 */
#pragma once

#include "core/CCGSLLogger.h"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <exception>
#include <mutex>
#include <string>

namespace ccgsl {

// 慢阈值(毫秒):超过即视为可疑并打 [SLOW]。
constexpr long long kProbeSlowMs = 300;

namespace probe_detail {

inline long long probeNowMs()
{
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

// 以下函数内静态量在 inline 函数里跨 TU 唯一,保证全进程一份状态。
inline std::mutex& probeStageMutex()
{
    static std::mutex m;
    return m;
}

inline std::string& probeStageRef()
{
    static std::string s;
    return s;
}

inline std::atomic<unsigned long>& probeUiThreadRef()
{
    static std::atomic<unsigned long> id{ 0 };
    return id;
}

// 墙钟毫秒:与 CCGSLLogger 的 "YYYY-MM-DD HH:MM:SS" 前缀可直接对齐。
inline std::string probeWallClockMs()
{
    SYSTEMTIME st{};
    GetLocalTime(&st);
    char buf[40] = {};
    std::snprintf(buf, sizeof(buf), "%04d-%02d-%02d %02d:%02d:%02d.%03d",
                  st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond,
                  st.wMilliseconds);
    return std::string(buf);
}

// 覆盖写"最后阶段"文件(常开,不受开发模式影响)。
inline void probeWriteStageFile(std::string const& line)
{
    FILE* f = nullptr;
    if (fopen_s(&f, "CCGSL\\Logs\\last-stage.log", "w") == 0 && f != nullptr) {
        std::fputs(line.c_str(), f);
        std::fputc('\n', f);
        std::fclose(f);
    }
}

} // namespace probe_detail

// 记录 UI 线程 id(主窗口创建时调用一次);用于判定"是否 UI 线程"。
inline void probeMarkUiThread()
{
    probe_detail::probeUiThreadRef().store(GetCurrentThreadId());
}

inline bool probeIsUiThread()
{
    const unsigned long ui = probe_detail::probeUiThreadRef().load();
    return ui != 0 && ui == GetCurrentThreadId();
}

// 记录一次阶段(带线程信息):写内存标记 + last-stage.log。
inline void probeStage(std::string const& stage)
{
    const bool ui = probeIsUiThread();
    const std::string line = probe_detail::probeWallClockMs() + " stage=" + stage
                             + " tid=" + std::to_string(GetCurrentThreadId())
                             + (ui ? " ui=yes" : " ui=no");
    {
        std::lock_guard<std::mutex> lock(probe_detail::probeStageMutex());
        probe_detail::probeStageRef() = line;
    }
    probe_detail::probeWriteStageFile(line);
}

// 最近一次记录的阶段文本(供 UnhandledException / terminate / crashFilter 打印)。
inline std::string probeLastStage()
{
    std::lock_guard<std::mutex> lock(probe_detail::probeStageMutex());
    return probe_detail::probeStageRef();
}

// 成对阶段计时器(RAII)。exitOnly=true 时只在离开时记一行,用于每卡片
// 这类高频点,避免日志与 last-stage.log 被刷爆。
class ProbeScope {
public:
    explicit ProbeScope(char const* stage, bool exitOnly = false)
        : m_stage(stage != nullptr ? stage : "?"), m_startMs(probe_detail::probeNowMs()),
          m_uncaughtAtCtor(std::uncaught_exceptions()), m_exitOnly(exitOnly),
          m_isUiThread(probeIsUiThread())
    {
        if (!m_exitOnly) {
            probeStage(std::string(m_stage) + " enter");
            // 日志写入本身不抛(CCGSLLogger 内部吞掉一切),不会干扰被观测路径。
            CCGSL_LOG_INFO("probe: " + std::string(m_stage) + " enter tid="
                           + std::to_string(GetCurrentThreadId())
                           + (m_isUiThread ? " ui=yes" : " ui=no"));
        }
    }

    ~ProbeScope()
    {
        const long long dt = probe_detail::probeNowMs() - m_startMs;
        const bool unwinding = std::uncaught_exceptions() > m_uncaughtAtCtor;
        const bool slow = dt > kProbeSlowMs;
        std::string tail;
        if (slow) {
            tail += " [SLOW " + std::to_string(dt) + "ms]";
        }
        if (unwinding) {
            tail += " [EXCEPTION]";
        }
        // 高频点(exitOnly)只在可疑时才动 last-stage.log,避免无谓写盘。
        if (!m_exitOnly || slow || unwinding) {
            probeStage(std::string(m_stage) + " done dt=" + std::to_string(dt) + "ms");
        }
        const std::string line = std::string("probe: ") + m_stage + " exit dt="
                                 + std::to_string(dt) + "ms tid="
                                 + std::to_string(GetCurrentThreadId())
                                 + (m_isUiThread ? " ui=yes" : " ui=no") + tail;
        if (slow || unwinding) {
            // 可疑阶段用 WARNING,便于事后一条 grep 捞出全部慢点。
            CCGSL_LOG_WARNING(line);
        } else {
            CCGSL_LOG_INFO(line);
        }
    }

    ProbeScope(ProbeScope const&) = delete;
    ProbeScope& operator=(ProbeScope const&) = delete;

private:
    char const* m_stage;
    long long m_startMs;
    int m_uncaughtAtCtor;
    bool m_exitOnly;
    bool m_isUiThread;
};

} // namespace ccgsl
