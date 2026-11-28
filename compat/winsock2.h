/*
 * CCGSL for macOS —— <winsock2.h> 的替身(Winsock → BSD socket 映射)。
 *
 * Winsock 本就是 BSD socket 的封装,概念一一对应(AF_INET / SOCK_STREAM / select /
 * fd_set 同源),差别只在句柄类型(int vs SOCKET)、包装函数名字与头文件位置 ——
 * 所以这里是真映射,不是拿假函数冒充进程/注册表那种 API。
 */
#pragma once

#include "win_compat.h"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/ioctl.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <unistd.h>

#include <cerrno>

using SOCKET = int;
constexpr SOCKET INVALID_SOCKET = -1;
constexpr int SOCKET_ERROR = -1;

/// POSIX 上没有 DLL 层:WSAStartup/WSACleanup 保留同名空实现直接"成功",core 的两处调用不必被 #ifdef 掉。
struct WSADATA {
    int unused = 0;
};

inline int WSAStartup(unsigned short /*version*/, WSADATA* data)
{
    if (data != nullptr) {
        data->unused = 0;
    }
    return 0;
}

inline int WSACleanup()
{
    return 0;
}

inline int WSAGetLastError()
{
    return errno;
}

inline int closesocket(SOCKET s)
{
    return ::close(s);
}

// ioctlsocket(s, FIONBIO, &mode):Winsock 的非阻塞开关 → POSIX 的 ioctl(FIONBIO) 同样可用
#ifndef FIONBIO
#define FIONBIO 0x8004667E
#endif

inline int ioctlsocket(SOCKET s, long cmd, unsigned long* argp)
{
    return ::ioctl(s, static_cast<unsigned long>(cmd), argp);
}

/// WSAStartup 的版本号打包宏:低字节 major、高字节 minor。
inline unsigned short MAKEWORD(unsigned char low, unsigned char high)
{
    return static_cast<unsigned short>((static_cast<unsigned short>(high) << 8) | low);
}

/// 最后一个参数 Winsock 是 `int*`、POSIX 要 `socklen_t*`;core 里写的是
/// `getsockopt(fd, SOL_SOCKET, SO_ERROR, (char*)&err, &len)`,所以需要这层薄包装。
inline int getsockopt(SOCKET s, int level, int optname, void* optval, int* optlen)
{
    socklen_t len = optlen != nullptr ? static_cast<socklen_t>(*optlen) : 0;
    const int r = ::getsockopt(s, level, optname, optval, &len);
    if (optlen != nullptr) {
        *optlen = static_cast<int>(len);
    }
    return r;
}

inline int setsockopt(SOCKET s, int level, int optname, const void* optval, int optlen)
{
    return ::setsockopt(s, level, optname, optval, static_cast<socklen_t>(optlen));
}
