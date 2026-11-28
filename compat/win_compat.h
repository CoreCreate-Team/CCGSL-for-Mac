/*
 * CCGSL for macOS —— Win32 兼容壳(最小集):只补 CCGSLCommon.h 那句
 * `#include <windows.h>` 逼出来的"纯工具类"符号,core/ 源码不改。
 *
 * 刻意不在这里 shim 的(必须在 macOS 上有真正的实现,不能糊):
 *   CreateProcessW / CreatePipe / PeekNamedPipe / ReadFile / WriteFile /
 *   TerminateProcess / WaitForSingleObject / GetExitCodeProcess / CloseHandle
 * —— 属 IProcess / ITerminal 接口,macOS 侧用 posix_spawn + forkpty 实现。
 */
#pragma once

#if defined(_WIN32)
#error "win_compat.h 只用于非 Windows 构建"
#endif

#include <cstdarg>
#include <chrono>
#include <cstdio>
#include <pthread.h>
#include <unistd.h>
#include <ctime>
#include <mach-o/dyld.h>
#include <sys/wait.h>
#include <spawn.h>
#include <cstdint>
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>

extern char** environ;

using DWORD = uint32_t;
using ULONG = unsigned long;
using UINT = unsigned int;
using WORD = uint16_t;
using BYTE = uint8_t;
using BOOL = int;
using HANDLE = void*;
using HWND = void*;
using HINSTANCE = void*;
using LPVOID = void*;
using LPCVOID = const void*;
using LPWSTR = wchar_t*;
using LPCWSTR = const wchar_t*;
using LPSTR = char*;
using LPCSTR = const char*;

#ifndef TRUE
#define TRUE 1
#endif
#ifndef FALSE
#define FALSE 0
#endif
#ifndef MAX_PATH
#define MAX_PATH 260
#endif
#ifndef INVALID_HANDLE_VALUE
#define INVALID_HANDLE_VALUE reinterpret_cast<HANDLE>(-1)
#endif

namespace ccgsl_compat {

// Windows 宽字符是 UTF-16(2 字节),macOS wchar_t 是 UTF-32(4 字节)——
// 移植里最容易静默出错的地方,所以中转一律走 char16_t,不直接用 wchar_t。
inline std::u16string utf8ToUtf16(const std::string& s)
{
    std::u16string out;
    out.reserve(s.size());
    for (size_t i = 0; i < s.size();) {
        const unsigned char c = static_cast<unsigned char>(s[i]);
        uint32_t cp = 0;
        size_t len = 1;
        if (c < 0x80) {
            cp = c;
        } else if ((c & 0xE0) == 0xC0) {
            cp = c & 0x1F;
            len = 2;
        } else if ((c & 0xF0) == 0xE0) {
            cp = c & 0x0F;
            len = 3;
        } else if ((c & 0xF8) == 0xF0) {
            cp = c & 0x07;
            len = 4;
        } else {
            cp = 0xFFFD;
        }
        if (i + len > s.size()) {
            cp = 0xFFFD;
            len = 1;
        } else {
            for (size_t k = 1; k < len; ++k) {
                cp = (cp << 6) | (static_cast<unsigned char>(s[i + k]) & 0x3F);
            }
        }
        if (cp <= 0xFFFF) {
            out.push_back(static_cast<char16_t>(cp));
        } else {  // 代理对
            cp -= 0x10000;
            out.push_back(static_cast<char16_t>(0xD800 + (cp >> 10)));
            out.push_back(static_cast<char16_t>(0xDC00 + (cp & 0x3FF)));
        }
        i += len;
    }
    return out;
}

inline std::string utf16ToUtf8(const char16_t* w, int count)
{
    std::string out;
    for (int i = 0; i < count; ++i) {
        uint32_t cp = w[i];
        if (cp >= 0xD800 && cp <= 0xDBFF && i + 1 < count
            && w[i + 1] >= 0xDC00 && w[i + 1] <= 0xDFFF) {
            cp = 0x10000 + ((cp - 0xD800) << 10) + (w[i + 1] - 0xDC00);
            ++i;
        }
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

}  // namespace ccgsl_compat


inline std::string ccgsl_compat_w32ToUtf8(const wchar_t* w)
{
    std::string out;
    if (w == nullptr) {
        return out;
    }
    for (const wchar_t* p = w; *p != 0; ++p) {
        const uint32_t cp = static_cast<uint32_t>(*p);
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


/// POSIX 上反斜杠是普通字符:core 里 Windows 风格的路径("CCGSL\\Logs\\x.log")不归一化
/// 就会"文件明明存在却打不开"。只在确认是路径的边界(文件打开)调用,不碰普通文本。
inline std::string ccgsl_compat_normalizePath(std::string p)
{
    for (char& c : p) {
        if (c == '\\') {
            c = '/';
        }
    }
    return p;
}

// 这里的宽窄转换按 UTF-8 ⇄ UTF-32 走:macOS 的 wchar_t 是 4 字节,不存在 UTF-16 代理对。
constexpr unsigned int CP_ACP = 0;
constexpr unsigned int CP_UTF8 = 65001;
constexpr DWORD MB_ERR_INVALID_CHARS = 0x00000008;
constexpr DWORD WC_ERR_INVALID_CHARS = 0x00000080;
constexpr DWORD MB_PRECOMPOSED = 0x00000001;

inline int MultiByteToWideChar(unsigned int /*codePage*/, DWORD /*flags*/, const char* src,
                               int srcLen, wchar_t* dst, int dstLen)
{
    if (src == nullptr) {
        return 0;
    }
    const std::string s = srcLen < 0 ? std::string(src) : std::string(src, srcLen);
    std::u32string w;
    w.reserve(s.size());
    for (size_t i = 0; i < s.size();) {
        const unsigned char c = static_cast<unsigned char>(s[i]);
        uint32_t cp = 0;
        size_t len = 1;
        if (c < 0x80) { cp = c; }
        else if ((c & 0xE0) == 0xC0) { cp = c & 0x1F; len = 2; }
        else if ((c & 0xF0) == 0xE0) { cp = c & 0x0F; len = 3; }
        else if ((c & 0xF8) == 0xF0) { cp = c & 0x07; len = 4; }
        else { cp = 0xFFFD; }
        if (i + len > s.size()) { cp = 0xFFFD; len = 1; }
        else {
            for (size_t k = 1; k < len; ++k) {
                cp = (cp << 6) | (static_cast<unsigned char>(s[i + k]) & 0x3F);
            }
        }
        w.push_back(static_cast<wchar_t>(cp));
        i += len;
    }
    if (dst == nullptr || dstLen == 0) {
        return static_cast<int>(w.size()) + 1;
    }
    const int n = static_cast<int>(w.size()) < dstLen - 1 ? static_cast<int>(w.size())
                                                         : dstLen - 1;
    std::memcpy(dst, w.data(), static_cast<size_t>(n) * sizeof(wchar_t));
    dst[n] = 0;
    return n;
}

inline int WideCharToMultiByte(unsigned int /*codePage*/, DWORD /*flags*/, const wchar_t* src,
                               int srcLen, char* dst, int dstLen, const char* /*defChar*/,
                               BOOL* /*usedDefault*/)
{
    if (src == nullptr) {
        return 0;
    }
    const int len = srcLen < 0 ? static_cast<int>(std::wcslen(src)) : srcLen;
    std::string out;
    out.reserve(static_cast<size_t>(len) * 2);
    for (int i = 0; i < len; ++i) {
        uint32_t cp = static_cast<uint32_t>(src[i]);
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
    if (dst == nullptr || dstLen == 0) {
        return static_cast<int>(out.size()) + 1;
    }
    const int n = static_cast<int>(out.size()) < dstLen - 1 ? static_cast<int>(out.size())
                                                           : dstLen - 1;
    std::memcpy(dst, out.data(), static_cast<size_t>(n));
    dst[n] = 0;
    return n;
}


/// localtime_s(struct tm*, const time_t*) —— 注意参数顺序与 POSIX 的 localtime_r 相反。
inline int localtime_s(struct tm* tmOut, const time_t* timer)
{
    if (tmOut == nullptr || timer == nullptr) {
        return -1;
    }
    return ::localtime_r(timer, tmOut) != nullptr ? 0 : -1;
}

inline int _wfopen_s(FILE** file, const wchar_t* path, const wchar_t* mode)
{
    if (file == nullptr || path == nullptr || mode == nullptr) {
        return -1;
    }
    const std::string p = ccgsl_compat_normalizePath(ccgsl_compat_w32ToUtf8(path));
    const std::string m = ccgsl_compat_w32ToUtf8(mode);
    *file = std::fopen(p.c_str(), m.c_str());
    return *file != nullptr ? 0 : -1;
}




/// swprintf_s(buf, fmt, ...) —— MSVC 的数组重载:自动用数组长度当上限。
/// core 里有 `wchar_t hex[4]; swprintf_s(hex, L"%%%02X", b);` 这种写法。
template <size_t N, typename... Args>
inline int swprintf_s(wchar_t (&buf)[N], const wchar_t* fmt, Args... args)
{
    return ::swprintf(buf, N, fmt, args...);
}

inline int swprintf_s(wchar_t* buf, size_t size, const wchar_t* fmt, ...)
{
    va_list args;
    va_start(args, fmt);
    const int n = ::vswprintf(buf, size, fmt, args);
    va_end(args);
    return n;
}

/// _wfopen_s 的窄字符重载。
/// 为什么需要:Windows 上 `std::filesystem::path::c_str()` 返回 `const wchar_t*`,
/// 而 POSIX 上返回 `const char*` —— core 里 `_wfopen_s(&f, path.c_str(), …)` 这种写法
/// 在两个平台要能编过,所以两个重载都提供(各平台用到各自那个)。
inline int _wfopen_s(FILE** file, const char* path, const char* mode)
{
    if (file == nullptr || path == nullptr || mode == nullptr) {
        return -1;
    }
    const std::string p = ccgsl_compat_normalizePath(path);
    *file = std::fopen(p.c_str(), mode);
    return *file != nullptr ? 0 : -1;
}
inline int _wfopen_s(FILE** file, const char* path, const wchar_t* mode)
{
    return _wfopen_s(file, path, ccgsl_compat_w32ToUtf8(mode).c_str());
}

constexpr int STD_OUTPUT_HANDLE = -11;
constexpr int STD_ERROR_HANDLE = -12;
constexpr DWORD FILE_TYPE_CHAR = 0x0002;
constexpr DWORD FILE_TYPE_UNKNOWN = 0x0000;

inline HANDLE GetStdHandle(int which)
{
    return which == STD_ERROR_HANDLE ? reinterpret_cast<HANDLE>(2)
                                     : reinterpret_cast<HANDLE>(1);
}

/// GetFileType:只有"是终端"才算字符设备(与 Windows 语义对齐)。
inline DWORD GetFileType(HANDLE h)
{
    const int fd = static_cast<int>(reinterpret_cast<intptr_t>(h));
    return ::isatty(fd) != 0 ? FILE_TYPE_CHAR : FILE_TYPE_UNKNOWN;
}



inline DWORD GetModuleFileNameW(void* /*module*/, wchar_t* buf, DWORD size)
{
    char raw[4096] = {};
    uint32_t rawSize = sizeof(raw);
    if (_NSGetExecutablePath(raw, &rawSize) != 0) {
        return 0;
    }
    char resolved[4096] = {};
    const char* path = ::realpath(raw, resolved) != nullptr ? resolved : raw;
    const std::u16string u16 = ccgsl_compat::utf8ToUtf16(path);
    const size_t n = u16.size() < size - 1 ? u16.size() : size - 1;
    for (size_t i = 0; i < n; ++i) {
        buf[i] = static_cast<wchar_t>(u16[i]);
    }
    buf[n] = 0;
    return static_cast<DWORD>(n);
}

/// SHGetKnownFolderPath:FOLDERID_LocalAppData → ~/Library/Application Support
/// (Windows 的 %LOCALAPPDATA% 在 macOS 上的对应物)。
using KNOWNFOLDERID = int;
inline constexpr KNOWNFOLDERID FOLDERID_LocalAppData = 1;
inline constexpr DWORD KF_FLAG_CREATE = 0x00008000;

inline long SHGetKnownFolderPath(KNOWNFOLDERID /*id*/, DWORD /*flags*/, void* /*token*/,
                                 wchar_t** out)
{
    if (out == nullptr) {
        return static_cast<long>(0x80004003L);  // E_POINTER
    }
    const char* home = std::getenv("HOME");
    std::string dir = home != nullptr ? std::string(home) : std::string(".");
    dir += "/Library/Application Support";
    const std::u16string u16 = ccgsl_compat::utf8ToUtf16(dir);
    auto* buf = static_cast<wchar_t*>(std::malloc((u16.size() + 1) * sizeof(wchar_t)));
    if (buf == nullptr) {
        return static_cast<long>(0x8007000EL);  // E_OUTOFMEMORY
    }
    for (size_t i = 0; i < u16.size(); ++i) {
        buf[i] = static_cast<wchar_t>(u16[i]);
    }
    buf[u16.size()] = 0;
    *out = buf;
    return 0;  // S_OK
}

inline void CoTaskMemFree(void* p)
{
    std::free(p);
}

/// ShellExecuteW 起子进程失败的返回码(沿用 Win32 的 SE_ERR_OOM = 8),仅让失败可被日志/自检观测。
inline constexpr long CCGSL_SHELLEXEC_FAILED = 8;

namespace ccgsl_shell_open {

inline size_t& liveReapers()
{
    static size_t n = 0;
    return n;
}

inline std::mutex& reaperMutex()
{
    static std::mutex m;
    return m;
}

/// 起一个"阻塞等这一个 pid"的分离线程:永远返回 true;创建失败已在上面登记,由调用方如实返回失败。
inline bool reapAsync(pid_t pid)
{
    try {
        std::thread([pid] {
            int status = 0;
            // 循环只为容忍 EINTR;ECHILD 表示"已被收走或不是我的孩子",直接结束。
            while (::waitpid(pid, &status, 0) < 0 && errno == EINTR) {
            }
            std::lock_guard<std::mutex> lock(reaperMutex());
            if (liveReapers() > 0) {
                --liveReapers();
            }
        }).detach();
        return true;
    } catch (...) {
        return false;
    }
}

}  // namespace ccgsl_shell_open

inline void* ShellExecuteW(void* /*hwnd*/, const wchar_t* /*op*/, const wchar_t* file,
                           const wchar_t* /*params*/, const wchar_t* /*dir*/, int /*show*/)
{
    if (file == nullptr) {
        std::fprintf(stderr, "[win_compat] ShellExecuteW: file 为空,没有可打开的目标\n");
        return reinterpret_cast<void*>(static_cast<long>(CCGSL_SHELLEXEC_FAILED));
    }
    const std::string path = ccgsl_compat_w32ToUtf8(file);

    char* const argv[] = { const_cast<char*>("/usr/bin/open"), const_cast<char*>(path.c_str()),
                           nullptr };
    pid_t pid = 0;
    // file_actions 传 nullptr:与旧 execl 一样,子进程原样继承父进程的 stdio。
    const int rc = ::posix_spawn(&pid, "/usr/bin/open", nullptr, nullptr, argv, environ);
    if (rc != 0) {
        std::fprintf(stderr, "[win_compat] ShellExecuteW: posix_spawn(/usr/bin/open) 失败 rc=%d path=%s\n",
                     rc, path.c_str());
        return reinterpret_cast<void*>(static_cast<long>(CCGSL_SHELLEXEC_FAILED));
    }

    {
        std::lock_guard<std::mutex> lock(ccgsl_shell_open::reaperMutex());
        ++ccgsl_shell_open::liveReapers();
    }
    if (!ccgsl_shell_open::reapAsync(pid)) {
        int status = 0;
        ::waitpid(pid, &status, WNOHANG);
        {
            std::lock_guard<std::mutex> lock(ccgsl_shell_open::reaperMutex());
            if (ccgsl_shell_open::liveReapers() > 0) {
                --ccgsl_shell_open::liveReapers();
            }
        }
        std::fprintf(stderr, "[win_compat] ShellExecuteW: 回收线程创建失败,pid=%d(已尽力非阻塞回收)\n",
                     static_cast<int>(pid));
        return reinterpret_cast<void*>(static_cast<long>(CCGSL_SHELLEXEC_FAILED));
    }
    return nullptr;
}
constexpr int SW_SHOWNORMAL = 1;



using __int64 = long long;

inline __int64 _ftelli64(FILE* f)
{
    return static_cast<__int64>(::ftello(f));
}

inline int _fseeki64(FILE* f, __int64 offset, int origin)
{
    return ::fseeko(f, static_cast<off_t>(offset), origin);
}


struct SYSTEMTIME {
    WORD wYear = 0;
    WORD wMonth = 0;
    WORD wDayOfWeek = 0;
    WORD wDay = 0;
    WORD wHour = 0;
    WORD wMinute = 0;
    WORD wSecond = 0;
    WORD wMilliseconds = 0;
};

inline void GetLocalTime(SYSTEMTIME* st)
{
    if (st == nullptr) {
        return;
    }
    const std::time_t now = std::time(nullptr);
    struct tm lt {};
    ::localtime_r(&now, &lt);
    st->wYear = static_cast<WORD>(lt.tm_year + 1900);
    st->wMonth = static_cast<WORD>(lt.tm_mon + 1);
    st->wDay = static_cast<WORD>(lt.tm_mday);
    st->wDayOfWeek = static_cast<WORD>(lt.tm_wday);
    st->wHour = static_cast<WORD>(lt.tm_hour);
    st->wMinute = static_cast<WORD>(lt.tm_min);
    st->wSecond = static_cast<WORD>(lt.tm_sec);
    st->wMilliseconds = 0;
}

/// fopen_s 的 macOS 实现:参数顺序是 (FILE**, path, mode),与 fopen 不同。
inline int fopen_s(FILE** file, const char* path, const char* mode)
{
    if (file == nullptr || path == nullptr || mode == nullptr) {
        return -1;
    }
    *file = std::fopen(ccgsl_compat_normalizePath(path).c_str(), mode);
    return *file != nullptr ? 0 : -1;
}

inline unsigned long GetCurrentThreadId()
{
    uint64_t tid = 0;
    ::pthread_threadid_np(nullptr, &tid);
    return static_cast<unsigned long>(tid);
}

struct FILETIME {
    DWORD dwLowDateTime;
    DWORD dwHighDateTime;
};

using ULONGLONG = unsigned long long;
using ULONG64 = unsigned long long;
using DWORD64 = unsigned long long;
using LONGLONG = long long;
struct LARGE_INTEGER {
    LONGLONG QuadPart;
};


inline DWORD GetTickCount64()
{
    return static_cast<DWORD>(
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now().time_since_epoch())
            .count());
}

inline void Sleep(DWORD ms)
{
    std::this_thread::sleep_for(std::chrono::milliseconds(ms));
}

inline DWORD GetLastError()
{
    return static_cast<DWORD>(errno);
}

inline DWORD GetEnvironmentVariableA(const char* name, char* buf, DWORD size)
{
    if (name == nullptr) {
        return 0;
    }
    const char* v = std::getenv(name);
    if (v == nullptr) {
        return 0;
    }
    const DWORD n = static_cast<DWORD>(std::strlen(v));
    if (n + 1 > size) {
        return n + 1;
    }
    std::memcpy(buf, v, n + 1);
    return n;
}

// [macOS] 宽字符必须按 UTF-32 解码:当 char16_t 解会把 "PATH" 读成 "P",setenv 静默成功但环境变量没变(表现为 java 落到系统桩)。
inline std::string wideToUtf8Compat(const wchar_t* w)
{
    if (w == nullptr) {
        return std::string();
    }
    std::string out;
    for (const wchar_t* p = w; *p != 0; ++p) {
        uint32_t cp = static_cast<uint32_t>(*p);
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

inline DWORD GetEnvironmentVariableW(const wchar_t* name, wchar_t* buf, DWORD size)
{
    // 名字按 UTF-32 解析:macOS 的 wchar_t 是 4 字节(Windows 是 2 字节)。
    const std::string n = wideToUtf8Compat(name);
    const char* v = std::getenv(n.c_str());
    if (v == nullptr) {
        return 0;
    }
    // 回写:逐码点展开成 wchar_t(UTF-32),按 size 截断并保证结尾 NUL。
    std::size_t i = 0;
    for (const unsigned char* p = reinterpret_cast<const unsigned char*>(v); *p != 0 && i + 1 < size;) {
        uint32_t cp = 0;
        int extra = 0;
        if (*p < 0x80) { cp = *p; }
        else if ((*p & 0xE0) == 0xC0) { cp = *p & 0x1F; extra = 1; }
        else if ((*p & 0xF0) == 0xE0) { cp = *p & 0x0F; extra = 2; }
        else { cp = *p & 0x07; extra = 3; }
        ++p;
        for (int k = 0; k < extra && (*p & 0xC0) == 0x80; ++k, ++p) {
            cp = (cp << 6) | (*p & 0x3F);
        }
        if (buf != nullptr) {
            buf[i] = static_cast<wchar_t>(cp);
        }
        ++i;
    }
    if (buf != nullptr && size > 0) {
        buf[i < size ? i : size - 1] = 0;
    }
    return static_cast<DWORD>(i);
}


inline BOOL SetEnvironmentVariableW(const wchar_t* name, const wchar_t* value)
{
    const std::string n = wideToUtf8Compat(name);
    if (value == nullptr) {
        return ::unsetenv(n.c_str()) == 0 ? TRUE : FALSE;
    }
    const std::string v = wideToUtf8Compat(value);
    return ::setenv(n.c_str(), v.c_str(), 1) == 0 ? TRUE : FALSE;
}

#if !defined(_WIN32)
#include <spawn.h>
#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>
#include <fcntl.h>
#include <string>
#include <vector>
#include <functional>
#include <thread>
#include <chrono>

extern char** environ;

namespace ccgsl_compat {

// 把 Windows 风格命令行(带引号)拆成 argv。仅支持 "..." 与空格分隔 —— 与
// core 里 buildWindowsCmdline 的产物对应。
inline std::vector<std::string> splitCommandLine(const std::string& cmdline)
{
    std::vector<std::string> out;
    std::string cur;
    bool inQuote = false;
    for (char c : cmdline) {
        if (c == '"') {
            inQuote = !inQuote;
            continue;
        }
        if (c == ' ' && !inQuote) {
            if (!cur.empty()) {
                out.push_back(cur);
                cur.clear();
            }
            continue;
        }
        cur.push_back(c);
    }
    if (!cur.empty()) {
        out.push_back(cur);
    }
    return out;
}

// 运行进程:stdout/stderr 合并按行回调;cancel 为真时 SIGTERM → 3 秒 → SIGKILL。
// 返回退出码;无法启动返回 -999(与 core 原有约定一致)。
inline int platformRunProcess(const std::vector<std::string>& argv,
                              const std::string& cwd,
                              const std::function<void(const std::string&)>& onLine,
                              const std::function<bool()>& cancel)
{
    if (argv.empty()) {
        return -999;
    }
    std::vector<char*> cargv;
    for (const auto& a : argv) {
        cargv.push_back(const_cast<char*>(a.c_str()));
    }
    cargv.push_back(nullptr);

    int pipeFd[2] = { -1, -1 };
    if (::pipe(pipeFd) != 0) {
        return -999;
    }
    posix_spawn_file_actions_t actions;
    posix_spawn_file_actions_init(&actions);
    posix_spawn_file_actions_adddup2(&actions, pipeFd[1], STDOUT_FILENO);
    posix_spawn_file_actions_adddup2(&actions, pipeFd[1], STDERR_FILENO);
    posix_spawn_file_actions_addclose(&actions, pipeFd[0]);
    posix_spawn_file_actions_addclose(&actions, pipeFd[1]);
    if (!cwd.empty()) {
        posix_spawn_file_actions_addchdir_np(&actions, cwd.c_str());
    }

    pid_t pid = 0;
    const int rc = posix_spawn(&pid, argv[0].c_str(), &actions, nullptr, cargv.data(), environ);
    posix_spawn_file_actions_destroy(&actions);
    ::close(pipeFd[1]);
    if (rc != 0) {
        ::close(pipeFd[0]);
        return -999;
    }
    const int flags = ::fcntl(pipeFd[0], F_GETFL, 0);
    ::fcntl(pipeFd[0], F_SETFL, flags | O_NONBLOCK);

    std::string pending;
    char buffer[4096];
    int exitCode = 0;
    bool killed = false;
    for (;;) {
        if (!killed && cancel && cancel()) {
            ::kill(pid, SIGTERM);
            std::this_thread::sleep_for(std::chrono::seconds(3));
            ::kill(pid, SIGKILL);
            killed = true;
        }
        const ssize_t n = ::read(pipeFd[0], buffer, sizeof(buffer));
        if (n > 0) {
            pending.append(buffer, static_cast<size_t>(n));
            size_t idx = 0;
            while ((idx = pending.find('\n')) != std::string::npos) {
                if (onLine) {
                    onLine(pending.substr(0, idx));
                }
                pending.erase(0, idx + 1);
            }
        }
        int status = 0;
        const pid_t done = ::waitpid(pid, &status, WNOHANG);
        if (done == pid) {
            exitCode = WIFEXITED(status) ? WEXITSTATUS(status)
                                         : (WIFSIGNALED(status) ? 128 + WTERMSIG(status) : -1);
            for (;;) {
                const ssize_t m = ::read(pipeFd[0], buffer, sizeof(buffer));
                if (m <= 0) {
                    break;
                }
                pending.append(buffer, static_cast<size_t>(m));
            }
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
    ::close(pipeFd[0]);
    if (!pending.empty() && onLine) {
        onLine(pending);
    }
    return killed ? -1 : exitCode;
}

}  // namespace ccgsl_compat
#endif  // !_WIN32
