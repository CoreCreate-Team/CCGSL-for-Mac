/*
 * CCGSL - CoreCreateGameServerLauncher
 * 轻量 i18n:UI 文本以中文原文为 key,en_US 时查表返回英文,查不到回退原文。
 * 语言配置 Software.language(zh_CN / en_US),启动时由 setLanguageFromConfig 读取。
 */
#pragma once

#include <string>
#include <unordered_map>

#if defined(_WIN32)
#include <winrt/base.h>
#endif

namespace ccgsl {

// 词条表(中文原文 → 英文译文):供遍历可视树批量替换 XAML 静态文本。
const std::unordered_map<std::wstring, std::wstring>& i18nDict();

#if defined(_WIN32)
// [macOS] 只有这个 hstring 版本依赖 winrt(XAML 的 Text/Content 要 hstring)。
// macOS 的界面是 SwiftUI,文本经桥以 UTF-8 交给 Swift,因此本函数在非 Windows
// 平台上不存在 —— core 内部一律用下面的 trs(std::wstring),不依赖 UI 类型。
// 按当前语言翻译;en_US 且词条存在时返回英文,否则返回原文。
winrt::hstring tr(const wchar_t* zh);
#endif

// std::wstring 版:用于与其他 std::wstring 拼接的场景。
std::wstring trs(const wchar_t* zh);

// 从配置读取当前语言(应用启动时调用一次)。
void setLanguageFromConfig();

// 当前语言代码(zh_CN / en_US)。
std::string currentLanguage();

} // namespace ccgsl
