/*
 * CCGSL - CoreCreateGameServerLauncher
 * Logger. "{time} | {level} | {message}", hourly rotation, 14-day retention,
 * level DEBUG, utf-8, stdout mirror.
 */
#pragma once

#include <filesystem>
#include <mutex>
#include <string>

namespace ccgsl {

class CCGSLLogger
{
public:
    static CCGSLLogger& instance();

    void init(const std::string& logDir);

    // 开发模式开关:关闭时不写任何日志文件/不镜像 stdout(仅当
    // 未初始化时保留 stderr 兜底)。由设置页「开发模式」控制。
    void setEnabled(bool enabled);
    bool enabled() const;

    // ---- 第 13 轮(H2,独立审计实测的假"不会写")-----------------------------------------------
    // 留存的**唯一一份判据**:`init()` 里那次删除 pass 与只读预检 `hasStaleLogToPrune()` 共用
    // 同一个函数、同一个阈值常量,所以"预检说不会删、真跑却删了"这种走偏在结构上不可能出现。
    //
    // 为什么必须建模:第 12 轮的只读预检只看了"开发模式会不会写日志头",而 `init()` 的留存
    // 删除发生在 `if (!m_enabled) return;` **之前** —— 于是 `devMode` 关着也会删:审计实测
    // seeded decoy + 一个 2020 年的 `<数据根>/CCGSL/Logs/CCGSL_2020-01-01.log` ⇒ 预检返回
    // "不会写"、护栏放行、文件**被删掉**。
    static bool logEntryIsPrunable(const std::string& fileName,
                                   std::filesystem::file_time_type mtime,
                                   std::filesystem::file_time_type cutoff);
    /// 只读:`logDir` 里**有没有**会被留存 pass 删掉的文件(一个字节都不写)。
    /// 返回 true 也包含"目录读不到 / 不存在"这种说不清的情形(fail-closed:调用方按"会写")。
    static bool hasStaleLogToPrune(const std::string& logDir);
    /// 留存天数(与 `init()` 的删除阈值同源:`now - kRetentionDays` 天)。
    static constexpr int kRetentionDays = 14;

    // 取舍(第 13 轮决定):**没有**把留存 pass 挪到 `if (!m_enabled) return;` 之后。理由:
    //   ① 挪动会改变产品行为:devMode 关着时不再清理上次开着时留下的旧日志。当前顺序是有意的
    //      ("这个目录里的旧日志该收就收",与本次是否开日志无关);
    //   ② 护栏要的是**诚实**,不是产品行为改变:把留存建进预检之后,只要有过期日志预检就返回
    //      "会写"、护栏拒绝,数据根一个字节都不会动 —— 性质已经成立;
    //   ③ 风险面更大的一侧是产品行为:挪顺序会改 Windows/macOS 两端的长期日志行为,收益却只是
    //      "让一部分拒绝变成放行",不值得。
    // 因此本轮的改动是**加法**:判据常数化 + 只读预检,`init()` 的执行顺序与逐条行为一字未变。
    // Windows 兼容性:新增代码只用 `std::filesystem`(`directory_iterator` / `is_regular_file` /
    // `last_write_time`)+ `<chrono>`,没有 POSIX 调用、没有 `#ifdef`,MSVC 与 clang 同一份源码。

    void debug(const std::string& msg);
    void info(const std::string& msg);
    void warning(const std::string& msg);
    void error(const std::string& msg);
    void critical(const std::string& msg);

private:
    CCGSLLogger() = default;
    void ensureOpen();
    void write(const std::string& level, const std::string& msg);

    std::mutex m_mutex;
    std::string m_logDir;
    std::string m_currentHour;
    bool m_inited = false;
    bool m_enabled = false;
    void* m_fileHandle = nullptr; // std::ofstream*
};

#define CCGSL_LOG_DEBUG(msg)   ::ccgsl::CCGSLLogger::instance().debug(msg)
#define CCGSL_LOG_INFO(msg)    ::ccgsl::CCGSLLogger::instance().info(msg)
#define CCGSL_LOG_WARNING(msg) ::ccgsl::CCGSLLogger::instance().warning(msg)
#define CCGSL_LOG_ERROR(msg)   ::ccgsl::CCGSLLogger::instance().error(msg)
#define CCGSL_LOG_CRITICAL(msg) ::ccgsl::CCGSLLogger::instance().critical(msg)

} // namespace ccgsl
