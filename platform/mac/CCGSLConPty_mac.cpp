// [macOS] 平台实现 —— CCGSLConPty 的 macOS 版(替代 core/CCGSLConPty.cpp):Windows ConPTY → macOS forkpty,
// 公有接口完全一致,所以 CCGSLServerProcess* 一行都不用改。
//
// 为什么用 forkpty 而不是 posix_spawn + 管道:① 服务器程序(java)会判断 stdout 是不是 tty 来决定
// 彩色/缓冲策略,纯管道会让它按"非交互"跑,行缓冲变全缓冲 —— 表现就是"控制台半天不出字";
// ② 伪终端天然支持窗口尺寸(SIGWINCH)、Ctrl-C 等交互,与 ConPTY 语义对齐。
// 进程组:子进程 setsid 后自成会话/进程组,终止时对整组发信号 —— 只杀父进程会留下 java 孤儿进程占内存。
#include "core/CCGSLConPty.h"

#include "core/CCGSLLogger.h"

#include <cerrno>
#include <csignal>
#include <cstring>
#include <fcntl.h>
// macOS 上 forkpty 声明在 <util.h>(Linux 是 <pty.h>)—— 这是 POSIX 分歧点之一
#include <util.h>
#include <spawn.h>
#include <sys/ioctl.h>
#include <sys/wait.h>
#include <termios.h>
#include <unistd.h>

#include <chrono>
#include <vector>

extern char** environ;

namespace ccgsl {

namespace {

pid_t waitForChild(pid_t child, int& status, int options)
{
    pid_t result;
    do {
        result = ::waitpid(child, &status, options);
    } while (result < 0 && errno == EINTR);
    return result;
}

int childExitCode(int status)
{
    if (WIFEXITED(status)) {
        return WEXITSTATUS(status);
    }
    if (WIFSIGNALED(status)) {
        return 128 + WTERMSIG(status);
    }
    return -1;
}

std::string toUtf8(const std::wstring& w)
{
    // core 内部统一 UTF-8;macOS 的 wchar_t 是 4 字节(UTF-32),
    // 这里手工转,不依赖任何平台转换函数(与 compat 里的约定一致)。
    std::string out;
    for (const wchar_t ch : w) {
        const uint32_t cp = static_cast<uint32_t>(ch);
        if (cp < 0x80) {
            out.push_back(static_cast<char>(cp));
        } else if (cp < 0x800) {
            out.push_back(static_cast<char>(0xC0 | (cp >> 6)));
            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        } else if (cp < 0x10000) {
            out.push_back(static_cast<char>(0xE0 | (cp >> 12)));
            out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        } else {
            out.push_back(static_cast<char>(0xF0 | (cp >> 18)));
            out.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        }
    }
    return out;
}

}  // namespace

CCGSLConPty::~CCGSLConPty()
{
    close();
}

bool CCGSLConPty::isSupported()
{
    return true;  // forkpty 是 POSIX 标准能力
}

bool CCGSLConPty::start(const std::vector<std::wstring>& command, const std::wstring& cwd,
                        Mode mode, int cols, int rows)
{
    if (command.empty()) {
        m_error = "命令行是空的";
        return false;
    }
    m_mode = mode;

    // 1) 参数转 UTF-8(argv 在 exec 时必须是字节串)
    std::vector<std::string> argsUtf8;
    argsUtf8.reserve(command.size());
    for (const auto& a : command) {
        argsUtf8.push_back(toUtf8(a));
    }
    std::vector<char*> argv;
    argv.reserve(argsUtf8.size() + 1);
    for (auto& a : argsUtf8) {
        argv.push_back(const_cast<char*>(a.c_str()));
    }
    argv.push_back(nullptr);

    const std::string cwdUtf8 = toUtf8(cwd);
    if (!cwdUtf8.empty() && ::access(cwdUtf8.c_str(), F_OK) != 0) {
        m_error = "工作目录不存在: " + cwdUtf8;
        return false;
    }

    struct winsize ws {};
    ws.ws_col = static_cast<unsigned short>(cols > 0 ? cols : 120);
    ws.ws_row = static_cast<unsigned short>(rows > 0 ? rows : 30);

    // 3) forkpty:子进程拿到 slave 作为 stdin/stdout/stderr,父进程拿 master
    int master = -1;
    const pid_t pid = ::forkpty(&master, nullptr, nullptr, &ws);
    if (pid < 0) {
        m_error = std::string("forkpty 失败: ") + std::strerror(errno);
        return false;
    }

    if (pid == 0) {
        // ---- 子进程 ----
        // forkpty 已经 setsid + 把 slave 设为控制终端,这里只需切换目录并 exec。
        if (!cwdUtf8.empty()) {
            if (::chdir(cwdUtf8.c_str()) != 0) {
                std::fprintf(stderr, "chdir 失败: %s\n", cwdUtf8.c_str());
                ::_exit(127);
            }
        }
        ::execvp(argv[0], argv.data());
        // exec 失败:打印原因后退出(父进程会收到非 0 退出码)
        std::fprintf(stderr, "exec 失败: %s (%s)\n", argv[0], std::strerror(errno));
        ::_exit(127);
    }

    m_masterFd = master;
    m_childPid = pid;
    m_pid = pid;
    m_exited = false;
    m_exitCode = -1;

    // 非阻塞读:读输出不能把 UI/轮询线程卡住(pollLoop 每 50ms 调一次 readOutput)。
    const int flags = ::fcntl(m_masterFd, F_GETFL, 0);
    ::fcntl(m_masterFd, F_SETFL, flags | O_NONBLOCK);
    // 不用 SIGPIPE 杀掉自己:写已退出进程时返回 EPIPE 由我们处理。
    ::fcntl(m_masterFd, F_SETNOSIGPIPE, 1);

    CCGSL_LOG_INFO("进程已启动(forkpty): " + argsUtf8[0] + " pid=" + std::to_string(pid)
                   + " cwd=" + cwdUtf8);
    return true;
}

bool CCGSLConPty::isRunning() const
{
    if (m_childPid <= 0 || m_exited) {
        return false;
    }
    int status = 0;
    const pid_t r = waitForChild(m_childPid, status, WNOHANG);
    if (r == 0) {
        return true;
    }
    if (r == m_childPid || (r < 0 && errno == ECHILD)) {
        auto* self = const_cast<CCGSLConPty*>(this);
        self->m_exited = true;
        self->m_exitCode = r == m_childPid ? childExitCode(status) : -1;
    }
    return false;
}

DWORD CCGSLConPty::exitCode() const
{
    return static_cast<DWORD>(m_exitCode);
}

bool CCGSLConPty::writeInput(const std::string& data)
{
    if (m_masterFd < 0 || data.empty()) {
        return false;
    }
    size_t written = 0;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(1);
    while (written < data.size()) {
        const ssize_t n = ::write(m_masterFd, data.data() + written, data.size() - written);
        if (n > 0) {
            written += static_cast<size_t>(n);
        } else if (n < 0 && (errno == EAGAIN || errno == EINTR)) {
            if (std::chrono::steady_clock::now() >= deadline) return false;
            ::usleep(1000);
            continue;
        } else {
            return false;
        }
    }
    return true;
}

std::string CCGSLConPty::readOutput()
{
    if (m_masterFd < 0) {
        return std::string();
    }
    std::string out;
    char buf[8192];
    for (;;) {
        const ssize_t n = ::read(m_masterFd, buf, sizeof(buf));
        if (n > 0) {
            out.append(buf, static_cast<size_t>(n));
            if (static_cast<size_t>(n) < sizeof(buf)) {
                break;
            }
            continue;
        }
        if (n == 0) {
            break;  // EOF:对端已关闭
        }
        if (errno == EAGAIN || errno == EWOULDBLOCK) {
            break;
        }
        if (errno == EINTR) {
            continue;
        }
        break;
    }
    return out;
}

void CCGSLConPty::terminate()
{
    if (m_masterFd < 0 || !isRunning()) {
        return;
    }
    // 先给整个进程组发 TERM(服务器常会 spawn 子进程),再兜底 KILL。
    ::kill(-m_childPid, SIGTERM);
    ::kill(m_childPid, SIGTERM);
    for (int i = 0; i < 30; ++i) {          // 最多等 3 秒,与 Windows 侧宽限期一致
        if (!isRunning()) {
            return;
        }
        ::usleep(100 * 1000);
    }
    if (!isRunning()) {
        return;
    }
    ::kill(-m_childPid, SIGKILL);
    ::kill(m_childPid, SIGKILL);
    // A killed child can still be in kernel terminal teardown. Release the PTY
    // before reaping it, and let the normal poll continue if waitpid is not ready.
    close();
}

void CCGSLConPty::close()
{
    if (m_masterFd >= 0) {
        ::close(m_masterFd);
        m_masterFd = -1;
    }
    if (m_childPid > 0 && !m_exited) {
        // 还活着就不要再硬杀:交给调用方决定(terminate 才是显式终止)。
        // 但必须回收僵尸,否则会积累。
        (void)isRunning();
    }
    m_closed = true;
}

}  // namespace ccgsl
