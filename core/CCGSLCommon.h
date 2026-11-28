/*
 * CCGSL - CoreCreateGameServerLauncher
 * Common utilities: string/encoding conversions, Windows command line
 * building, ANSI stripping.
 */
#pragma once

#include <string>
#include <vector>
#include <cstdint>
#include <filesystem>
#include <map>

#include <windows.h>

namespace ccgsl {

// --- encoding helpers -----------------------------------------------------
// 宽窄转换一律走 UTF-8。utf8ToWide/wideToUtf8 是「宽容」版本:输入不是合法
// UTF-8(例如旧配置/第三方工具写入的 GBK 路径)时回退按 CP_ACP 解释一次,
// 并在 lastEncodingError() 里留下中文诊断,绝不静默返回空串。
std::wstring utf8ToWide(const std::string& s);
std::string wideToUtf8(const std::wstring& s);
std::wstring decodeServerOutput(const std::string& data, const std::string& encoding);

// 「严格」版本:失败时保持 out 不变、返回 false 并填充中文 error,
// 不会返回半成品,便于调用方给出明确提示。
bool utf8ToWideChecked(const std::string& s, std::wstring& out, std::string& error);
bool wideToUtf8Checked(const std::wstring& s, std::string& out, std::string& error);
// 最近一次转换失败的中文诊断(空 = 上次转换成功)。线程局部,可随时读取。
const std::string& lastEncodingError();
void clearEncodingError();

// --- UTF-8 路径助手(全仓库唯一入口)----------------------------------------
// 约定:进程内部所有路径一律是 UTF-8 std::string。禁止把 UTF-8 std::string
// 直接交给 std::filesystem(它按 CP_ACP 解释窄字符,中文路径在中文系统上
// 会被解析成乱码路径);也禁止用 path::string()/generic_string() 取窄路径
// (它按 CP_ACP 反向窄化,非 ANSI 可表示的字符会抛
// "No mapping for the Unicode character..." 或被替换成 '?')。
std::filesystem::path fsPath(const std::string& utf8Path);
std::string fsPathUtf8(const std::filesystem::path& p);
// 目录项文件名(UTF-8):server 目录名、核心 jar 名、steam 安装目录名等。
std::string fsFileNameUtf8(const std::filesystem::path& p);

// --- string helpers -------------------------------------------------------
std::string toLower(std::string s);
bool iequals(const std::string& a, const std::string& b);
std::string trim(const std::string& s);
std::vector<std::string> splitLines(const std::string& s);
bool startsWith(const std::string& s, const std::string& prefix);
bool endsWith(const std::string& s, const std::string& suffix);

// --- win32 helpers --------------------------------------------------------
std::string lastErrorText(const char* what);
std::wstring buildWindowsCmdline(const std::vector<std::wstring>& args);
std::wstring stripAnsi(const std::wstring& s);

// 把本地文件路径转成 file:// URI(非 ASCII/空格等按 UTF-8 字节百分号
// 编码):BitmapImage.UriSource 直接拼接原始路径时,中文/空格目录会解析
// 失败导致图标不显示。
std::wstring fileUriFromPath(const std::wstring& path);

// 服务器开服目录根(设置「服务器设置 → 开服目录」可改,默认 "Servers")。
std::string serverRootDir();

// 返回规范小写类型(paper/purpur/pufferfish/leaves/spigot/folia/canvas/
// velocity/waterfall/bungeecord/waterdog/forge/neoforge/fabric/quilt/
// mohist/arclight/catserver/banner),识别失败返回空。
std::string detectCoreTypeByName(const std::string& coreFileName);
// jar 内部元数据识别(MANIFEST / plugin.yml / mods.toml / fabric.mod.json)。
std::string detectCoreTypeFromJar(const std::string& corePath);
// 综合识别:文件名优先,其次 jar 元数据(corePath 为 jar 路径)。
std::string detectCoreType(const std::string& corePath);

// 字节数人性化格式(单一实现:DownloadPage/IconUtils/Steam 服务共用)。
// 例:humanBytes(48234496) -> "46.0 MB";<=0 返回空串。
std::string humanBytes(double bytes);

// URL 百分号编码(单一实现:AiClient/McSearch/McpServer 共用):
// 保留 alnum 与 -_.~,其余按 UTF-8 字节 %XX 编码(空格为 %20)。
std::string urlEncode(const std::string& s);

// 任意字节序列 → 合法 UTF-8(单一实现:Agent 边界与 MCP 工具结果共用):
// 非法序列整体替换为 U+FFFD,防止第三方 GBK 字节让 nlohmann dump 抛
// type_error.316。
std::string sanitizeUtf8(const std::string& s);

// 镜像/接口返回的显示文本净化 + 按字符边界截断(单一实现:下载页卡片共用):
// sanitizeUtf8 之后再剔掉 UTF-16 代理对区(U+D800–U+DFFF —— 某些服务端把
// 截断的 emoji 直接塞进 JSON,换到 hstring/XAML 文本会得到乱码或异常),
// 最后按 maxChars 个字符截断(绝不切断多字节序列,避免 nlohmann dump 抛
// type_error.316,与 AI 页 utf8Truncate 同一约定)。
std::string sanitizeUiText(const std::string& s, size_t maxChars);

// 日志行 → 级别码(单一实现:控制台着色等共用级别分类):
// 0=无,1=info,2=warn,3=error,4=debug(子串关键字匹配)。
int logLevelForLine(const std::wstring& line);

// 服务器/文件名净化(单一实现:新建/AI 开服/下载队列/基岩校验共用):
// 剔除控制字符,Windows 非法文件名字符 <>"|?*:/\ 替换为 '_',
// 去尾随空格/点,结果为空用 fallback,超 maxLen 截断。
std::string sanitizeFileName(const std::string& name, size_t maxLen,
                             const std::string& fallback);

// Windows 文件名非法字符检查(单一实现:「拒绝式」校验用,如基岩版创建)。
bool hasIllegalFileNameChars(const std::string& name);

// Java 下拉项显示标签(单一实现:新建页与服务器设置页共用):
// path + "  (Java <version>)"(version 为空时仅 path)。
std::string javaDisplayLabel(const std::string& path, const std::string& version);

// server.properties 风格 key=value 解析(单一实现:备份/基岩/Fabric/MCP/
// 端口提示共用):# 注释与空行跳过,key/value 去空白,重复 key 后者覆盖。
std::map<std::string, std::string> parseKeyValueLines(const std::string& content);

// 核心类型规范名清单(单一实现:图标匹配与核心识别共用,按匹配优先级
// 排序:插件/混合/模组/代理)。
const std::vector<std::string>& coreLogoKeys();

// 核心文件名/类型 → Logo 键(单一实现:IconUtils 与服务器管理页卡片
// 共用):serverType 精确命中或文件名字干前缀命中,返回规范名
// (调用方拼 CCGSL/CoreLogos/<key>.png);未命中返回空。
std::string matchCoreLogoKey(const std::string& coreFileName,
                             const std::string& serverType);

// 核心/加载器类型 → 规范键(单一实现:推荐/图标/Modrinth facet/
// CurseForge 类型/子目录等所有分类链一律派生自它):识别
// paper/purpur/pufferfish/spigot/folia/leaves/canvas/bukkit/forge/
// neoforge/fabric/quilt/mohist/arclight/catserver/banner/sponge/
// velocity/waterfall/bungeecord/waterdog,识别失败返回空。
std::string canonicalCoreType(const std::string& nameOrType);

// 规范类型 → Modrinth loader 名(空 = 不限加载器):mod 页搜索与 MCP
// facet 共用(纸面家族 → paper,mohist/arclight/catserver/banner → forge)。
std::string modrinthLoaderFor(const std::string& canonicalType);

// 规范类型 → CurseForge modLoaderType:1=Forge 4=Fabric 5=Quilt 6=NeoForge 0=any。
int cfLoaderFor(const std::string& canonicalType);

// 规范类型 → 插件平台(true:plugins/,false:mods/)。
bool isPluginFamily(const std::string& canonicalType);

// 已下载核心条目字段兜底解析(单一实现:下载页卡片与新建页选择对话框
// 共用):type/mc/build 为空时按文件名兜底(detectCoreTypeByName/
// parseCoreMcVersion/parseCoreBuild)。
void resolveCoreFieldsFromName(const std::string& fileName,
                               std::string& type, std::string& mc, std::string& build);

// Mod 平台源(单一实现:来源下拉框索引 ↔ 源名映射,ModPage 各分支共用):
constexpr const char* kModSourceModrinth = "modrinth";
constexpr const char* kModSourceCurseforge = "curseforge";
constexpr const char* kModSourceHangar = "hangar";

// 索引 → 源名:0=modrinth 1=curseforge 2=hangar,未知索引回退 modrinth。
std::string modSourceName(int index);

// 源名 → 索引(未知回退 0=modrinth)。
int modSourceIndex(const std::string& source);

// 从核心文件名解析 MC 版本(单一实现:下载页已下载卡片与新建服务器页共用):
// 匹配 1-2 段数字版本(如 26.2 / 1.21.11),失败返回空。
std::string parseCoreMcVersion(const std::string& fileName);

// 从核心文件名解析构建号(单一实现,同上):版本号之后的段,
// 去掉 -/_ 前缀,纯数字时加 "#" 前缀;失败返回空。
std::string parseCoreBuild(const std::string& fileName, const std::string& mcVersion);

} // namespace ccgsl
