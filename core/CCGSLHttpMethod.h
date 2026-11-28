/*
 * CCGSL - CoreCreateGameServerLauncher
 * HTTP 方法的平台中立表示。
 *
 * 为什么需要它:core/CCGSLDownloadApi.cpp 里原本直接写
 * `winrt::Windows::Web::Http::HttpMethod::Get()`,macOS 上不存在 winrt。
 * 与其在 macOS 侧伪造一个 winrt 命名空间(那会让"哪里真的依赖 winrt"变得不可见),
 * 不如把方法标记抽成常量:Windows 映射到 winrt 枚举,其它平台映射到本地枚举。
 * 调用点语义完全不变。
 */
#pragma once

#if defined(_WIN32)
#include <winrt/Windows.Web.Http.h>

#define CCGSL_HTTP_METHOD_GET winrt::Windows::Web::Http::HttpMethod::Get()
#define CCGSL_HTTP_METHOD_POST winrt::Windows::Web::Http::HttpMethod::Post()
#else
namespace ccgsl {
enum class HttpMethodKind { Get, Post };
}
#define CCGSL_HTTP_METHOD_GET ::ccgsl::HttpMethodKind::Get
#define CCGSL_HTTP_METHOD_POST ::ccgsl::HttpMethodKind::Post
#endif
