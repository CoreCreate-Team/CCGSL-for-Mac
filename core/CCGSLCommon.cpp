#include "pch.h"
#include "CCGSLCommon.h"

#include "CCGSLConfigManager.h"
#include "CCGSLFileUtils.h"
#include "CCGSLZipUtils.h"

#include <algorithm>
#include <cwctype>
#include <filesystem>
#include <regex>
#include <sstream>

namespace ccgsl {

namespace {

// 最近一次编码转换失败的中文诊断(线程局部,见 lastEncodingError)。
thread_local std::string t_lastEncodingError;

// 核心转换:失败返回 false,out 不会被半成品污染。
bool convertMbToWide(UINT codePage, DWORD flags, const std::string& s, std::wstring& out)
{
    out.clear();
    if (s.empty()) {
        return true;
    }
    const int size = MultiByteToWideChar(codePage, flags, s.data(),
                                         static_cast<int>(s.size()), nullptr, 0);
    if (size <= 0) {
        return false;
    }
    std::wstring wide(static_cast<size_t>(size), L'\0');
    const int written = MultiByteToWideChar(codePage, flags, s.data(),
                                            static_cast<int>(s.size()), wide.data(), size);
    if (written <= 0) {
        return false;
    }
    wide.resize(static_cast<size_t>(written));
    out = std::move(wide);
    return true;
}

bool convertWideToMb(UINT codePage, DWORD flags, const std::wstring& s, std::string& out)
{
    out.clear();
    if (s.empty()) {
        return true;
    }
    const int size = WideCharToMultiByte(codePage, flags, s.data(),
                                         static_cast<int>(s.size()), nullptr, 0,
                                         nullptr, nullptr);
    if (size <= 0) {
        return false;
    }
    std::string narrow(static_cast<size_t>(size), '\0');
    const int written = WideCharToMultiByte(codePage, flags, s.data(),
                                             static_cast<int>(s.size()), narrow.data(), size,
                                             nullptr, nullptr);
    if (written <= 0) {
        return false;
    }
    narrow.resize(static_cast<size_t>(written));
    out = std::move(narrow);
    return true;
}

} // namespace

const std::string& lastEncodingError()
{
    return t_lastEncodingError;
}

void clearEncodingError()
{
    t_lastEncodingError.clear();
}

bool utf8ToWideChecked(const std::string& s, std::wstring& out, std::string& error)
{
    if (convertMbToWide(CP_UTF8, MB_ERR_INVALID_CHARS, s, out)) {
        error.clear();
        return true;
    }
    error = "UTF-8 → 宽字符转换失败:输入含非法 UTF-8 字节序列,Win32 错误码 "
            + std::to_string(GetLastError());
    return false;
}

bool wideToUtf8Checked(const std::wstring& s, std::string& out, std::string& error)
{
    if (convertWideToMb(CP_UTF8, WC_ERR_INVALID_CHARS, s, out)) {
        error.clear();
        return true;
    }
    error = "宽字符 → UTF-8 转换失败:含未配对的代理项(无效 UTF-16),Win32 错误码 "
            + std::to_string(GetLastError());
    return false;
}

std::wstring utf8ToWide(const std::string& s)
{
    if (s.empty()) {
        return std::wstring();
    }
    std::wstring wide;
    std::string error;
    if (utf8ToWideChecked(s, wide, error)) {
        t_lastEncodingError.clear();
        return wide;
    }
    // 兼容回退:旧配置或第三方工具可能写入 GBK 窄路径。按 CP_ACP 再解释
    // 一次,并把诊断留下(不静默、不返回空串)。
    if (convertMbToWide(CP_ACP, 0, s, wide)) {
        t_lastEncodingError = error + ";已回退按系统 ANSI(CP_ACP)解释";
        return wide;
    }
    t_lastEncodingError = error + ";回退 CP_ACP 亦失败,已按字节逐一扩展(可能乱码)";
    return std::wstring(s.begin(), s.end());
}

std::string wideToUtf8(const std::wstring& s)
{
    if (s.empty()) {
        return std::string();
    }
    std::string out;
    std::string error;
    if (wideToUtf8Checked(s, out, error)) {
        t_lastEncodingError.clear();
        return out;
    }
    if (convertWideToMb(CP_ACP, 0, s, out)) {
        t_lastEncodingError = error + ";已回退按系统 ANSI(CP_ACP)窄化";
        return out;
    }
    t_lastEncodingError = error + ";回退 CP_ACP 亦失败,已按字节逐一截断(可能乱码)";
    out.clear();
    out.reserve(s.size());
    for (const wchar_t ch : s) {
        out.push_back(static_cast<char>(ch & 0xFF));
    }
    return out;
}

std::filesystem::path fsPath(const std::string& utf8Path)
{
    // 绝不使用 path(std::string):那会按 CP_ACP(中文系统 = GBK)解释
    // UTF-8 字节,生成乱码路径。
    return std::filesystem::path(utf8ToWide(utf8Path));
}

std::string fsPathUtf8(const std::filesystem::path& p)
{
    // 绝不使用 path::string()/generic_string():那会按 CP_ACP 窄化。
    return wideToUtf8(p.wstring());
}

std::string fsFileNameUtf8(const std::filesystem::path& p)
{
    return fsPathUtf8(p.filename());
}

std::wstring decodeServerOutput(const std::string& data, const std::string& encoding)
{
    UINT codePage = CP_ACP;
    if (encoding == "utf-8") {
        codePage = CP_UTF8;
    } else if (encoding == "GB18030") {
        codePage = 54936; // GB18030
    } else if (encoding == "ansi") {
        codePage = CP_ACP;
    } else if (encoding == "utf-16le" || encoding == "utf-16") {
        // UTF-16LE(Windows 控制台程序默认宽字符流):直接按 wchar_t 解析。
        const auto* p = reinterpret_cast<const wchar_t*>(data.data());
        const size_t n = data.size() / sizeof(wchar_t);
        if (n == 0) {
            return std::wstring();
        }
        const size_t off = (n > 0 && p[0] == 0xFEFF) ? 1 : 0;
        return stripAnsi(std::wstring(p + off, n - off));
    } else if (encoding == "utf-16be") {
        // UTF-16BE:按字节序翻转后同 UTF-16LE 处理。
        std::wstring wide;
        wide.reserve(data.size() / 2);
        for (size_t i = 0; i + 1 < data.size(); i += 2) {
            wide.push_back(static_cast<wchar_t>(
                (static_cast<unsigned char>(data[i]) << 8)
                | static_cast<unsigned char>(data[i + 1])));
        }
        if (!wide.empty() && wide[0] == 0xFEFF) {
            wide.erase(wide.begin());
        }
        return stripAnsi(wide);
    }
    if (data.empty()) {
        return std::wstring();
    }
    std::wstring wide;
    // 长路径/长输出:不再静默按字节扩展,先按配置代码页解,失败再回退
    // CP_ACP,仍失败才逐字节扩展,并把中文诊断留在 lastEncodingError()。
    if (convertMbToWide(codePage, 0, data, wide)) {
        // 服务端(Forge/Arclight/ModernFix 等)控制台流带 ANSI 转义序列(光标
        // 定位/清行/颜色/窗口标题等),与编码无关都必须剥离,否则快捷终端乱码。
        return stripAnsi(wide);
    }
    if (codePage != CP_ACP && convertMbToWide(CP_ACP, 0, data, wide)) {
        t_lastEncodingError = "服务端输出按配置编码解码失败,已回退按系统 ANSI(CP_ACP)解释"
                              "(输出可能乱码,可在「服务器设置 → 输出解码」改为 GB18030/utf-8)";
        return stripAnsi(wide);
    }
    t_lastEncodingError = "服务端输出无法按任何代码页解码(输出可能乱码),"
                          "Win32 错误码 " + std::to_string(GetLastError());
    return stripAnsi(std::wstring(data.begin(), data.end()));
}

std::string toLower(std::string s)
{
    std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return static_cast<char>(::tolower(c)); });
    return s;
}

bool iequals(const std::string& a, const std::string& b)
{
    return toLower(a) == toLower(b);
}

std::string trim(const std::string& s)
{
    size_t first = s.find_first_not_of(" \t\r\n");
    if (first == std::string::npos) {
        return std::string();
    }
    size_t last = s.find_last_not_of(" \t\r\n");
    return s.substr(first, last - first + 1);
}

std::vector<std::string> splitLines(const std::string& s)
{
    std::vector<std::string> out;
    size_t start = 0;
    for (;;) {
        const size_t nl = s.find('\n', start);
        if (nl == std::string::npos) {
            std::string rest = s.substr(start);
            if (!rest.empty()) {
                out.push_back(rest);
            }
            break;
        }
        std::string line = s.substr(start, nl - start);
        if (!line.empty() && line.back() == '\r') {
            line.pop_back();
        }
        out.push_back(line);
        start = nl + 1;
    }
    return out;
}

bool startsWith(const std::string& s, const std::string& prefix)
{
    return s.size() >= prefix.size() && s.compare(0, prefix.size(), prefix) == 0;
}

bool endsWith(const std::string& s, const std::string& suffix)
{
    return s.size() >= suffix.size() && s.compare(s.size() - suffix.size(), suffix.size(), suffix) == 0;
}

std::string lastErrorText(const char* what)
{
    const DWORD code = GetLastError();
    return std::string(what) + " (WinError " + std::to_string(code) + ")";
}

std::wstring buildWindowsCmdline(const std::vector<std::wstring>& args)
{
    std::wstring out;
    for (const auto& arg : args) {
        if (!out.empty()) {
            out += L' ';
        }
        if (arg.empty()) {
            out += L"\"\"";
            continue;
        }
        const bool needsQuote = arg.find(L' ') != std::wstring::npos || arg.find(L'\t') != std::wstring::npos
                                || arg.find(L'"') != std::wstring::npos;
        if (needsQuote) {
            std::wstring quoted = arg;
            size_t pos = 0;
            while ((pos = quoted.find(L'"', pos)) != std::wstring::npos) {
                quoted.insert(pos, L"\\");
                pos += 2;
            }
            out += L'"' + quoted + L'"';
        } else {
            out += arg;
        }
    }
    return out;
}

std::wstring stripAnsi(const std::wstring& s)
{
    // 手写扫描,剥离全部 ANSI 转义:
    //   CSI: ESC [ 参数(0x30-0x3F)* 中间(0x20-0x2F)* 终止(0x40-0x7E)
    //        —— 覆盖 [29;120H / [K / [?2004l / [1;31m 等;
    //   OSC: ESC ] ... (BEL 或 ESC \),覆盖窗口标题序列;
    //   单独 ESC:丢弃。
    std::wstring out;
    out.reserve(s.size());
    for (size_t i = 0; i < s.size();) {
        if (s[i] != L'\x1b') {
            out += s[i++];
            continue;
        }
        if (i + 1 < s.size() && s[i + 1] == L'[') {
            size_t j = i + 2;
            while (j < s.size() && s[j] >= 0x30 && s[j] <= 0x3F) {
                ++j;
            }
            while (j < s.size() && s[j] >= 0x20 && s[j] <= 0x2F) {
                ++j;
            }
            if (j < s.size() && s[j] >= 0x40 && s[j] <= 0x7E) {
                i = j + 1;
            } else {
                i = j; // 不完整序列,整体丢弃。
            }
            continue;
        }
        if (i + 1 < s.size() && s[i + 1] == L']') {
            size_t j = i + 2;
            while (j < s.size()) {
                if (s[j] == L'\x07') {
                    ++j;
                    break;
                }
                if (s[j] == L'\x1b' && j + 1 < s.size() && s[j + 1] == L'\\') {
                    j += 2;
                    break;
                }
                ++j;
            }
            i = j;
            continue;
        }
        ++i; // 单个 ESC 丢弃。
    }
    return out;
}

std::wstring fileUriFromPath(const std::wstring& path)
{
    std::wstring out = L"file:///";
    for (const wchar_t ch : path) {
        const bool safe = (ch >= L'a' && ch <= L'z') || (ch >= L'A' && ch <= L'Z')
            || (ch >= L'0' && ch <= L'9') || ch == L'/' || ch == L':'
            || ch == L'.' || ch == L'-' || ch == L'_';
        if (safe) {
            out += ch;
            continue;
        }
        // 空格与中文等:按 UTF-8 字节百分号编码,UriSource 才能正确解析。
        const std::string bytes = wideToUtf8(std::wstring(1, ch));
        wchar_t hex[4];
        for (const unsigned char b : bytes) {
            swprintf_s(hex, L"%%%02X", b);
            out += hex;
        }
    }
    return out;
}

std::string serverRootDir()
{
    // 设置「服务器设置 → 开服目录」可改;空值回退默认 "Servers"。
    std::string base = CCGSLConfigManager::instance().value("Server", "serverDirectory", "");
    if (base.empty()) {
        base = "Servers";
    }
    while (!base.empty() && (base.back() == '/' || base.back() == '\\')) {
        base.pop_back();
    }
    if (base.empty()) {
        base = "Servers";
    }
    // 相对路径锚定到应用数据目录(exe 目录),避免工作目录不同导致
    // 服务器/下载文件被写到别处。
    if (!std::filesystem::path(utf8ToWide(base)).is_absolute()) {
        base = dataPath(base);
    }
    return base;
}

std::string detectCoreTypeByName(const std::string& coreFileName)
{
    return canonicalCoreType(coreFileName);
}

// 核心/加载器类型 → 规范键(单一实现):识别失败返回空。
std::string canonicalCoreType(const std::string& nameOrType)
{
    const std::string f = toLower(trim(nameOrType));
    if (f.empty()) {
        return std::string();
    }
    // 更具体的分支(hybrid/插件端)在前,避免被 paper/spigot 之类的宽匹配吞掉。
    if (f.find("purpur") != std::string::npos) return "purpur";
    if (f.find("pufferfish") != std::string::npos) return "pufferfish";
    if (f.find("leaves") != std::string::npos) return "leaves";
    if (f.find("folia") != std::string::npos) return "folia";
    if (f.find("mohist") != std::string::npos) return "mohist";
    if (f.find("arclight") != std::string::npos) return "arclight";
    if (f.find("catserver") != std::string::npos) return "catserver";
    if (f.find("banner") != std::string::npos) return "banner";
    if (f.find("sponge") != std::string::npos) return "sponge";
    if (f.find("canvas") != std::string::npos) return "canvas";
    if (f.find("neoforge") != std::string::npos) return "neoforge";
    if (f.find("waterfall") != std::string::npos) return "waterfall";
    if (f.find("waterdog") != std::string::npos) return "waterdog";
    if (f.find("bungeecord") != std::string::npos) return "bungeecord";
    if (f.find("velocity") != std::string::npos) return "velocity";
    if (f.find("paper") != std::string::npos) return "paper";
    if (f.find("spigot") != std::string::npos) return "spigot";
    if (f.find("forge") != std::string::npos) return "forge";
    if (f.find("fabric") != std::string::npos) return "fabric";
    if (f.find("quilt") != std::string::npos) return "quilt";
    return std::string();
}

// 规范类型 → Modrinth loader 名(空 = 不限加载器)。
std::string modrinthLoaderFor(const std::string& canonicalType)
{
    const std::string t = toLower(trim(canonicalType));
    if (t.empty()) {
        return std::string();
    }
    if (t == "forge" || t == "mohist" || t == "arclight" || t == "catserver"
        || t == "banner") {
        return "forge";
    }
    if (t == "neoforge") return "neoforge";
    if (t == "fabric") return "fabric";
    if (t == "quilt") return "quilt";
    if (t == "paper" || t == "purpur" || t == "pufferfish" || t == "leaves") return "paper";
    if (t == "spigot") return "spigot";
    if (t == "folia" || t == "canvas") return "folia";
    if (t == "velocity") return "velocity";
    if (t == "waterfall") return "waterfall";
    if (t == "bungeecord" || t == "waterdog") return "bungeecord";
    if (t == "bukkit") return "bukkit";
    return std::string();
}

// 规范类型 → CurseForge modLoaderType:1=Forge 4=Fabric 5=Quilt 6=NeoForge 0=any。
int cfLoaderFor(const std::string& canonicalType)
{
    const std::string t = toLower(trim(canonicalType));
    if (t == "forge" || t == "mohist" || t == "arclight" || t == "catserver"
        || t == "banner") {
        return 1;
    }
    if (t == "neoforge") return 6;
    if (t == "fabric") return 4;
    if (t == "quilt") return 5;
    return 0;
}

// 规范类型 → 插件平台(true:plugins/,false:mods/)。
bool isPluginFamily(const std::string& canonicalType)
{
    const std::string t = toLower(trim(canonicalType));
    return t == "paper" || t == "purpur" || t == "pufferfish" || t == "spigot"
        || t == "folia" || t == "leaves" || t == "canvas"
        || t == "velocity" || t == "waterfall" || t == "bungeecord" || t == "waterdog";
}

// 已下载核心条目字段兜底解析(单一实现):type/mc/build 为空时按文件名兜底。
void resolveCoreFieldsFromName(const std::string& fileName,
                               std::string& type, std::string& mc, std::string& build)
{
    if (type.empty()) {
        type = detectCoreTypeByName(fileName);
    }
    if (mc.empty()) {
        mc = parseCoreMcVersion(fileName);
    }
    if (build.empty()) {
        build = parseCoreBuild(fileName, mc);
    }
}

// Mod 平台源索引 ↔ 源名(单一实现):0=modrinth 1=curseforge 2=hangar。
std::string modSourceName(int index)
{
    if (index == 1) {
        return kModSourceCurseforge;
    }
    if (index == 2) {
        return kModSourceHangar;
    }
    return kModSourceModrinth;
}

int modSourceIndex(const std::string& source)
{
    const std::string t = toLower(trim(source));
    if (t == kModSourceCurseforge) {
        return 1;
    }
    if (t == kModSourceHangar) {
        return 2;
    }
    return 0;
}

std::string detectCoreTypeFromJar(const std::string& corePath)
{
    if (!fileExists(corePath)) {
        return std::string();
    }
    try {
        // 加载器/插件元数据文件(读不到返回空串)。
        const std::string mf = toLower(readZipEntry(corePath, "META-INF/MANIFEST.MF"));
        if (mf.find("paperclip") != std::string::npos
            || mf.find("io.papermc") != std::string::npos) {
            return "paper";
        }
        if (mf.find("craftbukkit") != std::string::npos
            || mf.find("org.bukkit") != std::string::npos) {
            return "spigot";
        }
        if (mf.find("net.neoforged") != std::string::npos) {
            return "neoforge";
        }
        if (mf.find("net.minecraftforge") != std::string::npos
            || mf.find("cpw.mods.bootstraplauncher") != std::string::npos) {
            return "forge";
        }
        if (mf.find("net.fabricmc") != std::string::npos) {
            return "fabric";
        }
        if (!readZipEntry(corePath, "paper-plugin.yml").empty()) {
            return "paper";
        }
        if (!readZipEntry(corePath, "fabric.mod.json").empty()) {
            return "fabric";
        }
        if (!readZipEntry(corePath, "META-INF/neoforge.mods.toml").empty()) {
            return "neoforge";
        }
        if (!readZipEntry(corePath, "META-INF/mods.toml").empty()) {
            return "forge";
        }
        if (!readZipEntry(corePath, "bungee.yml").empty()) {
            return "bungeecord";
        }
        if (!readZipEntry(corePath, "plugin.yml").empty()) {
            // 有 plugin.yml 但无 bukkit 类标记者按 spigot 家族处理。
            return "spigot";
        }
    } catch (...) {
    }
    return std::string();
}

std::string detectCoreType(const std::string& corePath)
{
    // corePath 是 UTF-8。取文件名必须走 UTF-8(utf8ToWide → 宽 path → wideToUtf8):
    // std::filesystem::path::string()/generic_string() 是 ANSI(CP_ACP)转换,
    // 路径或文件名里出现 emoji、U+2xxx 符号、CJK 扩展 B 等非 GBK 字符时
    // WideCharToMultiByte 失败并抛 ERROR_NO_UNICODE_TRANSLATION(1113),
    // "No mapping for the Unicode character exists in the target multi-byte code page."。
    // 该异常会打断整条识别链,UI 只看到"检测失败"后等不到结果。
    const std::string coreName = fsFileNameUtf8(fsPath(corePath));
    std::string t = detectCoreTypeByName(coreName);
    if (!t.empty()) {
        return t;
    }
    return detectCoreTypeFromJar(corePath);
}

std::string humanBytes(double bytes)
{
    if (bytes <= 0) {
        return std::string();
    }
    static const char* kUnits[] = {"B", "KB", "MB", "GB", "TB", "PB"};
    double v = bytes;
    int u = 0;
    while (v >= 1024.0 && u < 5) {
        v /= 1024.0;
        ++u;
    }
    char buf[40];
    snprintf(buf, sizeof(buf), "%.1f %s", v, kUnits[u]);
    return buf;
}

std::string urlEncode(const std::string& s)
{
    static const char* kHex = "0123456789ABCDEF";
    std::string out;
    for (const unsigned char c : s) {
        if (std::isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~') {
            out += static_cast<char>(c);
        } else {
            out += '%';
            out += kHex[(c >> 4) & 0xF];
            out += kHex[c & 0xF];
        }
    }
    return out;
}

// 任意字节序列 → 合法 UTF-8:非法序列整体替换为 U+FFFD。
// 单一实现:Agent 边界(工具结果/历史消息)与 MCP 工具结果共用——第三方
// 网页混入的 GBK 字节直接塞进 JSON 会让 nlohmann dump 抛 type_error.316。
std::string sanitizeUtf8(const std::string& s)
{
    std::string out;
    out.reserve(s.size());
    const auto* p = reinterpret_cast<const unsigned char*>(s.data());
    const size_t n = s.size();
    size_t i = 0;
    while (i < n) {
        const unsigned char c = p[i];
        size_t need = 0;
        if (c < 0x80) {
            need = 0;
        } else if ((c & 0xE0) == 0xC0) {
            need = 1;
        } else if ((c & 0xF0) == 0xE0) {
            need = 2;
        } else if ((c & 0xF8) == 0xF0) {
            need = 3;
        } else {
            out += "\xEF\xBF\xBD";
            ++i;
            continue;
        }
        if (i + need >= n) {
            out += "\xEF\xBF\xBD";
            ++i;
            continue;
        }
        bool ok = true;
        for (size_t j = 1; j <= need; ++j) {
            if ((p[i + j] & 0xC0) != 0x80) {
                ok = false;
                break;
            }
        }
        if (!ok) {
            out += "\xEF\xBF\xBD";
            ++i;
            continue;
        }
        out.append(s, i, need + 1);
        i += need + 1;
    }
    return out;
}

// 镜像/接口文本 → 可安全进入 UI 的文本(详见头文件声明)。
std::string sanitizeUiText(const std::string& s, size_t maxChars)
{
    const std::string clean = sanitizeUtf8(s);
    std::string out;
    out.reserve(clean.size());
    size_t chars = 0;
    size_t i = 0;
    while (i < clean.size()) {
        const unsigned char c = static_cast<unsigned char>(clean[i]);
        size_t len = 1;
        if ((c & 0xE0) == 0xC0) {
            len = 2;
        } else if ((c & 0xF0) == 0xE0) {
            len = 3;
        } else if ((c & 0xF8) == 0xF0) {
            len = 4;
        }
        if (i + len > clean.size()) {
            break; // 残缺序列:sanitizeUtf8 已处理,这里只做保守收尾
        }
        // 独立代理区码位(U+D800–U+DFFF)在 UTF-8 里是 ED A0..BF ..:
        // Windows 侧按「非法 UTF-16」处理,统一替换为 U+FFFD。
        if (len == 3 && c == 0xED
            && (static_cast<unsigned char>(clean[i + 1]) & 0xE0) == 0xA0) {
            out += "\xEF\xBF\xBD";
            i += 3;
            ++chars;
            if (chars >= maxChars) {
                break;
            }
            continue;
        }
        if (chars >= maxChars) {
            break;
        }
        out.append(clean, i, len);
        i += len;
        ++chars;
    }
    if (i < clean.size() && chars > 0) {
        out += "…";
    }
    return out;
}

// 日志行 → 级别码(单一实现:控制台着色等共用级别分类):
// 0=无,1=info,2=warn,3=error,4=debug(子串关键字匹配)。
int logLevelForLine(const std::wstring& line)
{
    std::wstring lower;
    lower.reserve(line.size());
    for (const wchar_t c : line) {
        lower.push_back(static_cast<wchar_t>(std::towlower(c)));
    }
    if (lower.find(L"severe") != std::wstring::npos
        || lower.find(L"error") != std::wstring::npos) {
        return 3;
    }
    if (lower.find(L"warn") != std::wstring::npos) {
        return 2;
    }
    if (lower.find(L"info") != std::wstring::npos) {
        return 1;
    }
    if (lower.find(L"debug") != std::wstring::npos) {
        return 4;
    }
    return 0;
}

// 服务器/文件名净化(单一实现):剔除控制字符,Windows 非法文件名字符
// <>"|?*:/\ 替换为 '_',去尾随空格/点,结果为空用 fallback,超 maxLen 截断。
std::string sanitizeFileName(const std::string& name, size_t maxLen,
                             const std::string& fallback)
{
    std::string out;
    out.reserve(name.size());
    for (const char c : name) {
        if (static_cast<unsigned char>(c) < 0x20) {
            continue;
        }
        if (c == '<' || c == '>' || c == ':' || c == '"' || c == '/'
            || c == '\\' || c == '|' || c == '?' || c == '*') {
            out += '_';
        } else {
            out += c;
        }
    }
    while (!out.empty() && (out.back() == ' ' || out.back() == '.')) {
        out.pop_back();
    }
    if (out.empty()) {
        out = fallback;
    }
    if (out.size() > maxLen) {
        // 按 UTF-8 字符边界截断:避免把多字节字符切半(文件名为非法字节序列)。
        size_t cut = maxLen;
        while (cut > 0 && (static_cast<unsigned char>(out[cut]) & 0xC0) == 0x80) {
            --cut;
        }
        out = out.substr(0, cut);
    }
    return out;
}

bool hasIllegalFileNameChars(const std::string& name)
{
    return name.find_first_of("\\/:*?\"<>|") != std::string::npos;
}

std::string javaDisplayLabel(const std::string& path, const std::string& version)
{
    std::string label = path;
    if (!version.empty()) {
        label += "  (Java " + version + ")";
    }
    return label;
}

// server.properties 风格 key=value 解析(单一实现):# 注释与空行跳过,
// key/value 去空白,重复 key 后者覆盖。
std::map<std::string, std::string> parseKeyValueLines(const std::string& content)
{
    std::map<std::string, std::string> out;
    std::istringstream ss(content);
    std::string line;
    while (std::getline(ss, line)) {
        const std::string t = trim(line);
        if (t.empty() || t[0] == '#') {
            continue;
        }
        const size_t eq = t.find('=');
        if (eq == std::string::npos) {
            continue;
        }
        const std::string key = trim(t.substr(0, eq));
        if (!key.empty()) {
            out[key] = trim(t.substr(eq + 1));
        }
    }
    return out;
}

// 核心类型规范名清单(单一实现):按匹配优先级排序(插件/混合/模组/代理)。
const std::vector<std::string>& coreLogoKeys()
{
    static const std::vector<std::string> keys = {
        "paper", "purpur", "pufferfish", "spigot", "folia", "leaves", "canvas",
        "forge", "neoforge", "fabric", "quilt", "mohist", "arclight", "sponge",
        "vanilla", "banner", "catserver", "waterfall", "velocity", "bungeecord",
        // 不需要 Java 运行环境的"核心":基岩版官方服务端(BDS)与 Steam 游戏服务端。
        // 它们的 server_type 分别可能是 bedrock / steam(macOS 上由容器型启动路径跑),
        // 两种写法都要能命中同一张随包图(Resources/CCGSL/CoreLogos/<key>.png)——
        // 服务器管理卡片要给它们显示各自的图标,而不是落到通用占位。
        // 放最后:这两个键与上面的核心名没有前缀冲突,顺序不影响既有匹配结果。
        "bedrock", "steam",
    };
    return keys;
}

// 核心文件名/类型 → Logo 键:serverType 精确命中或文件名字干前缀命中。
std::string matchCoreLogoKey(const std::string& coreFileName,
                             const std::string& serverType)
{
    const std::string stem = toLower(coreFileName);
    const std::string typeKey = toLower(serverType);
    for (const auto& key : coreLogoKeys()) {
        if ((!typeKey.empty() && key == typeKey) || stem.rfind(key, 0) == 0) {
            return key;
        }
    }
    return std::string();
}

std::string parseCoreMcVersion(const std::string& fileName)
{
    static const std::regex reVer(R"(\d{1,2}\.\d{1,2}(?:\.\d{1,2})?)");
    const auto separator = fileName.find_last_of("/\\");
    const auto basename = separator == std::string::npos ? fileName.cbegin()
        : fileName.cbegin() + separator + 1;
    std::match_results<std::string::const_iterator> match;
    return std::regex_search(basename, fileName.cend(), match, reVer) ? match[0].str()
                                                                    : std::string();
}

std::string parseCoreBuild(const std::string& fileName, const std::string& mcVersion)
{
    if (mcVersion.empty()) {
        return std::string();
    }
    std::string stem = fileName;
    const size_t dot = stem.find_last_of('.');
    if (dot != std::string::npos) {
        stem = stem.substr(0, dot);
    }
    const size_t pos = stem.find(mcVersion);
    if (pos == std::string::npos) {
        return std::string();
    }
    std::string rest = stem.substr(pos + mcVersion.size());
    while (!rest.empty() && (rest.front() == '-' || rest.front() == '_')) {
        rest.erase(rest.begin());
    }
    if (!rest.empty()) {
        const bool digits = std::all_of(rest.begin(), rest.end(),
                                        [](unsigned char c) { return std::isdigit(c); });
        if (digits) {
            rest = "#" + rest;
        }
    }
    return rest;
}

} // namespace ccgsl
