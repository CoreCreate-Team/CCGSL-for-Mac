/* CCGSL for macOS —— <ws2tcpip.h> 的替身:inet_pton / getaddrinfo 在 POSIX 上来自
 * <arpa/inet.h> 与 <netdb.h>,这里只做转发。 */
#pragma once

#include "winsock2.h"

#include <netdb.h>
