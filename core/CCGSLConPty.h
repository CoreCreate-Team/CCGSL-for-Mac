/*
 * CCGSL - CoreCreateGameServerLauncher
 * 终端/进程 I/O 抽象:Windows 侧是 ConPTY(伪控制台 + 继承管道 + STARTUPINFOEX),
 * macOS 侧是 forkpty(伪终端)。
 *
 * [macOS] 改动说明(跨平台移植):
 *   - 公有接口**完全不变**,所以 CCGSLServerProcess* 一行都不用改;
 *   - 私有成员按平台切分:Windows 用 HANDLE,macOS 用文件描述符 + pid;
 *   - macOS 实现见 platform/mac/CCGSLConPty_mac.cpp(core 那份 .cpp 不参与编译)。
 */
#pragma once

#include <string>
#include <vector>

#if defined(_WIN32)
#include <windows.h>
#else
// [macOS] 公有接口里用到 DWORD(退出码),这里借兼容层拿类型定义 ——
// 语义仍是 Windows 的 DWORD(uint32),上层代码无需改动。
#include <cstdint>
#include "compat/win_compat.h"
#endif

namespace ccgsl {

class CCGSLConPty
{
public:
    enum class Mode {
        ConPty,     // pseudo terminal (default; full console semantics)
        PlainPipe,  // classic pipe redirection fallback
    };

    CCGSLConPty() = default;
    ~CCGSLConPty();
    CCGSLConPty(const CCGSLConPty&) = delete;
    CCGSLConPty& operator=(const CCGSLConPty&) = delete;

    // Start child process; false => error() has the reason.
    bool start(const std::vector<std::wstring>& command, const std::wstring& cwd,
               Mode mode = Mode::ConPty, int cols = 120, int rows = 30);

    bool isRunning() const;
    // Process exit code; STILL_ACTIVE while running.
    DWORD exitCode() const;
    const std::string& error() const { return m_error; }
    int64_t pid() const { return m_pid; }
    // 当前启动模式(ConPty 控制台语义 / PlainPipe 原始管道)。
    Mode mode() const { return m_mode; }

    // Write input to the pseudo terminal (caller appends newline).
    bool writeInput(const std::string& data);

    // Non-blocking output read; empty = no data available.
    std::string readOutput();

    void terminate();
    void close();

    static bool isSupported();

private:
    bool startConPty(const std::vector<std::wstring>& command, const std::wstring& cwd, int cols, int rows);
    bool startPlainPipe(const std::vector<std::wstring>& command, const std::wstring& cwd);

#if defined(_WIN32)
    HANDLE m_inputWrite = INVALID_HANDLE_VALUE; // parent write end
    HANDLE m_outputRead = INVALID_HANDLE_VALUE; // parent read end
    HANDLE m_hpc = INVALID_HANDLE_VALUE;        // pseudo console handle
    HANDLE m_hProcess = INVALID_HANDLE_VALUE;
#else
    // [macOS] forkpty:masterFd 同时读写(伪终端本身就是双向的),
    // 进程组 id 用于整组终止 —— 只杀父进程会留下 java 子进程占着内存。
    int m_masterFd = -1;
    int m_childPid = -1;
    int m_exitCode = -1;
    bool m_exited = false;
#endif
    int64_t m_pid = 0;
    std::string m_error;
    Mode m_mode = Mode::ConPty;
    bool m_closed = false;
};

} // namespace ccgsl
