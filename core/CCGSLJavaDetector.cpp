#include "pch.h"
#include "CCGSLJavaDetector.h"
#include "CCGSLCommon.h"
#include "CCGSLFileUtils.h"
#include "CCGSLLogger.h"
#include "CCGSLVersion.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <iterator>
#include <regex>

#include <windows.h>

namespace ccgsl {

namespace {

// only descend into directories whose
// (lowercased) name contains one of these substrings.
const std::vector<std::string> kMatchKeywords = {
    "1.", "bin", "cache", "client", "craft", "data", "download", "eclipse", "mine", "mc", "launch",
    "hotspot", "java", "jdk", "jre", "zulu", "dragonwell", "jvm", "microsoft", "corretto", "sigma",
    "mod", "mojang", "net", "netease", "forge", "liteloader", "fabric", "game", "vanilla", "server",
    "optifine", "oracle", "path", "program", "roaming", "local", "run", "runtime", "software", "daemon",
    "temp", "users", "x64", "x86", "lib", "usr", "env", "ext", "file", "green", "vape",
    "badlion", "blc", "lunar", "tlauncher", "soar", "cheatbreaker", "hmcl", "pcl", "bakaxl", "fsm",
    "jetbrains", "intellij", "idea", "pycharm", "webstorm", "clion", "goland", "rider", "datagrip",
    "jbr", "android", "mcsm", "msl", "mcsl",
    // 桌面/文档/常用软件目录:启动器自带 JRE、绿色版 JDK 常驻于此。
    "desktop", "document", "tool", "soft", "app", "portable", "sdk", "dev", "opt", "admin",
    "config", "cloud", "work", "workspace", "studio", "mobile", "phone", "gamecenter", "wegame",
    // Chinese launcher/runtime folder names (UTF-8 bytes in lowercased form).
    "\xe6\x88\x91\xe7\x9a\x84", "\xe4\xb8\x96\xe7\x95\x8c", "\xe5\x89\x8d\xe7\xbd\xae",
    "\xe5\x8e\x9f\xe7\x89\x88", "\xe5\x90\xaf\xe5\x8a\xa8", "\xe5\x9b\xbd\xe6\x9c\x8d",
    "\xe5\xae\x98\xe5\x90\xaf", "\xe5\xae\x98\xe6\x96\xb9", "\xe5\xae\xa2\xe6\x88\xb7",
    "\xe5\xba\x94\xe7\x94\xa8", "\xe6\x95\xb4\xe5\x90\x88", "\xe6\x9c\x8d\xe5\x8a\xa1",
    "\xe6\xb8\xb8\xe6\x88\x8f", "\xe7\x8e\xaf\xe5\xa2\x83", "\xe7\xa8\x8b\xe5\xba\x8f",
    "\xe7\xbd\x91\xe6\x98\x93", "\xe8\xbd\xaf\xe4\xbb\xb6", "\xe8\xbf\x90\xe8\xa1\x8c",
    "\xe9\xab\x98\xe6\xb8\x85", "\xe7\xbb\x84\xe4\xbb\xb6",
    "\xe6\xa1\x8c\xe9\x9d\xa2", "\xe6\x96\x87\xe6\xa1\xa3", "\xe5\xb7\xa5\xe5\x85\xb7",
    "\xe4\xb8\x8b\xe8\xbd\xbd",
};

constexpr auto kDetectedJavaPath = "CCGSL/CCGSL_DetectedJava.json";
// 磁盘扫描时间预算:阶段2最多花这么多时间,绝不拖垮首次打开表单。
constexpr uint64_t kDriveScanBudgetMs = 8000;

bool dirMatches(const std::string& lower)
{
    if (lower.find('$') != std::string::npos || lower.find('{') != std::string::npos
        || lower.find('}') != std::string::npos || lower.find("__") != std::string::npos) {
        return false;
    }
    for (const auto& kw : kMatchKeywords) {
        if (lower.find(kw) != std::string::npos) {
            return true;
        }
    }
    return false;
}

void scanDirForJava(const std::filesystem::path& dir, int depth, std::vector<std::string>& out,
                    const std::chrono::steady_clock::time_point& deadline)
{
    if (depth > 10 || std::chrono::steady_clock::now() >= deadline) {
        return;
    }
    std::error_code ec;
    for (const auto& entry : std::filesystem::directory_iterator(dir, ec)) {
        if (ec) {
            return;
        }
        if (std::chrono::steady_clock::now() >= deadline) {
            return; // 预算耗尽:立即收手,本次扫描结果照常使用。
        }
        // 跳过重解析点(junction/符号链接):防目录环、防误入网络位置。
        const DWORD attrs = GetFileAttributesW(entry.path().c_str());
        if (attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_REPARSE_POINT)) {
            continue;
        }
        if (!entry.is_directory(ec)) {
            continue;
        }
        const std::string name = toLower(wideToUtf8(entry.path().filename().wstring()));
        if (name == "bin") {
            // A JDK/JRE home: bin\java.exe directly inside.
            const std::string javaExe =
                wideToUtf8(entry.path().wstring()) + "\\java.exe";
            if (fileExists(javaExe)) {
                out.push_back(wideToUtf8(entry.path().parent_path().wstring()));
            }
            continue; // never descend into bin
        }
        if (dirMatches(name)) {
            scanDirForJava(entry.path(), depth + 1, out, deadline);
        }
    }
}

// A-Z drive scan, keyword-filtered recursion, fixed drives only, time-bounded.
std::vector<std::string> driveScanJavaHomes(uint64_t budgetMs)
{
    const auto deadline =
        std::chrono::steady_clock::now() + std::chrono::milliseconds(budgetMs);
    std::vector<std::string> out;
    for (char drive = 'A'; drive <= 'Z'; ++drive) {
        if (std::chrono::steady_clock::now() >= deadline) {
            break;
        }
        const std::wstring root = std::wstring(1, drive) + L":\\";
        // 只扫固定磁盘:网络盘/可移动盘遍历极慢且绝大多数不是 Java 安装位置。
        if (GetDriveTypeW(root.c_str()) != DRIVE_FIXED) {
            continue;
        }
        std::error_code ec;
        if (!std::filesystem::is_directory(std::filesystem::path(root), ec)) {
            continue;
        }
        scanDirForJava(std::filesystem::path(root), 0, out, deadline);
    }
    return out;
}

json loadPersistedJava()
{
    const std::string content = readFile(kDetectedJavaPath);
    if (content.empty()) {
        return json::array();
    }
    try {
        const auto root = json::parse(content);
        if (root.is_object() && root.contains("java") && root["java"].is_array()) {
            return root["java"];
        }
    } catch (...) {
    }
    return json::array();
}

void savePersistedJava(const json& list)
{
    json root;
    root["java"] = list;
    writeFile(kDetectedJavaPath, root.dump(4));
}

// 读取一个注册表 hive 下所有 Java 发行商键的 JavaHome(指定视图)。
std::vector<std::wstring> registryJavaHomesFor(HKEY hive, REGSAM view)
{
    std::vector<std::wstring> result;
    const wchar_t* roots[] = {
        L"SOFTWARE\\JavaSoft\\Java Development Kit",
        L"SOFTWARE\\JavaSoft\\Java Runtime Environment",
        L"SOFTWARE\\Eclipse Adoptium\\JDK",
        L"SOFTWARE\\Eclipse Foundation\\JDK",
        L"SOFTWARE\\Microsoft\\JDK",
        L"SOFTWARE\\Azul Systems\\Zulu",
        L"SOFTWARE\\Amazon\\Corretto\\JDK",
        L"SOFTWARE\\BellSoft\\Liberica JDK",
        L"SOFTWARE\\SAP\\Machine\\JDK",
        L"SOFTWARE\\Semeru\\JDK",
    };
    for (const wchar_t* root : roots) {
        HKEY key = nullptr;
        if (RegOpenKeyExW(hive, root, 0, KEY_READ | view, &key) != ERROR_SUCCESS) {
            continue;
        }
        wchar_t name[256];
        DWORD idx = 0;
        DWORD nameSize = 0;
        while (true) {
            nameSize = static_cast<DWORD>(std::size(name));
            const LONG enumR = RegEnumKeyExW(key, idx++, name, &nameSize, nullptr,
                                             nullptr, nullptr, nullptr);
            if (enumR != ERROR_SUCCESS) {
                break;
            }
            HKEY sub = nullptr;
            if (RegOpenKeyExW(key, name, 0, KEY_READ | view, &sub) == ERROR_SUCCESS) {
                wchar_t home[1024] = {};
                DWORD size = sizeof(home);
                DWORD type = 0;
                if (RegQueryValueExW(sub, L"JavaHome", nullptr, &type,
                                     reinterpret_cast<LPBYTE>(home), &size) == ERROR_SUCCESS
                    && home[0] != L'\0') {
                    std::wstring h(home);
                    if (type == REG_EXPAND_SZ) {
                        wchar_t expanded[1024] = {};
                        if (ExpandEnvironmentStringsW(home, expanded,
                                                      static_cast<DWORD>(std::size(expanded))) > 0) {
                            h = expanded;
                        }
                    }
                    result.push_back(h);
                }
                RegCloseKey(sub);
            }
        }
        RegCloseKey(key);
    }
    return result;
}

// 注册表 JavaHome:HKLM(64 位 + 32 位视图)+ HKCU(64 位 + 32 位视图)。
std::vector<std::string> registryJavaHomes()
{
    std::vector<std::string> result;
    const auto pushAll = [&result](const std::vector<std::wstring>& homes) {
        for (const auto& w : homes) {
            if (!w.empty()) {
                result.push_back(wideToUtf8(w));
            }
        }
    };
    pushAll(registryJavaHomesFor(HKEY_LOCAL_MACHINE, KEY_WOW64_64KEY));
    pushAll(registryJavaHomesFor(HKEY_LOCAL_MACHINE, KEY_WOW64_32KEY));
    pushAll(registryJavaHomesFor(HKEY_CURRENT_USER, KEY_WOW64_64KEY));
    pushAll(registryJavaHomesFor(HKEY_CURRENT_USER, KEY_WOW64_32KEY));
    return result;
}

// 路径归一化(大小写 + 斜杠风格):注册表 JavaHome 可能是正斜杠或
// 大小写不同,扫描结果是反斜杠——同一 Java 不得因写法不同重复入列。
std::string normPathKey(const std::string& p)
{
    std::string k = toLower(p);
    for (auto& c : k) {
        if (c == '/') {
            c = '\\';
        }
    }
    while (!k.empty() && k.back() == '\\') {
        k.pop_back();
    }
    return k;
}

// home 目录列表 → [{path: java.exe 全路径, version}]。
json probeHomesToJson(const std::vector<std::string>& homes)
{
    json result = json::array();
    for (const auto& home : homes) {
        const std::string javaExe = home + "/bin/java.exe";
        if (!fileExists(javaExe)) {
            continue;
        }
        const bool dup = std::any_of(result.begin(), result.end(), [&](const json& r) {
            return r.is_object() && normPathKey(r.value("path", "")) == normPathKey(javaExe);
        });
        if (dup) {
            continue;
        }
        std::string version = CCGSLJavaDetector::probeVersion(javaExe);
        if (version.empty()) {
            version = CCGSLJavaDetector::guessVersion(home);
        }
        result.push_back({ { "path", javaExe }, { "version", version } });
    }
    return result;
}

// 并入持久化记录(丢弃已失效条目)。
void mergePersistedInto(json& result)
{
    for (const auto& e : loadPersistedJava()) {
        if (!e.is_object()) {
            continue;
        }
        const std::string path = e.value("path", "");
        if (path.empty() || !fileExists(path)) {
            CCGSL_LOG_WARNING("java: 已失效 " + path);
            continue;
        }
        const bool already = std::any_of(result.begin(), result.end(), [&](const json& r) {
            return r.is_object() && normPathKey(r.value("path", "")) == normPathKey(path);
        });
        if (!already) {
            result.push_back({ { "path", path }, { "version", e.value("version", "") } });
        }
    }
}

// 最新版本在前:默认选中项即现代服务器所需版本。
void sortJavaNewestFirst(json& result)
{
    std::sort(result.begin(), result.end(), [](const json& a, const json& b) {
        return ccgsl::versionGreater(a.value("version", ""), b.value("version", ""));
    });
}

} // namespace

std::vector<std::string> CCGSLJavaDetector::candidates()
{
    std::vector<std::string> result;

    const auto addIfJava = [&result](const std::string& dir) {
        const std::string javaExe = dir + "/bin/java.exe";
        if (fileExists(javaExe)) {
            result.push_back(dir);
        }
    };

    // JAVA_HOME
    wchar_t buf[4096] = {};
    if (GetEnvironmentVariableW(L"JAVA_HOME", buf, 4096) > 0) {
        addIfJava(wideToUtf8(buf));
    }

    for (const auto& home : registryJavaHomes()) {
        addIfJava(home);
    }

    // Common install directories (two-level scan, incl. Microsoft/jdk-x/windows-x64).
    const std::vector<std::string> baseDirs = {
        "C:/Program Files/Java",
        "C:/Program Files (x86)/Java",
        "C:/Program Files/Eclipse Adoptium",
        "C:/Program Files/Microsoft",
        "C:/Program Files/Amazon Corretto",
        "C:/Program Files/Zulu",
        "C:/Program Files/BellSoft",
    };
    for (const auto& base : baseDirs) {
        std::error_code ec;
        if (!std::filesystem::is_directory(base, ec)) {
            continue;
        }
        // 入口用宽路径枚举,回传字符串一律 UTF-8:path::string() 是 ANSI(CP_ACP)
        // 转换,目录名含 emoji / 非 GBK 字符时抛 ERROR_NO_UNICODE_TRANSLATION(1113),
        // 会把 Java 探测(以及调用它的服务端文件夹识别)整条打断。
        for (const auto& sub : std::filesystem::directory_iterator(fsPath(base), ec)) {
            if (ec) {
                break;
            }
            if (!sub.is_directory()) {
                continue;
            }
            const std::string subPath = fsPathUtf8(sub.path());
            addIfJava(subPath);
            for (const auto& inner : std::filesystem::directory_iterator(sub.path(), ec)) {
                if (ec) {
                    break;
                }
                if (inner.is_directory()) {
                    addIfJava(fsPathUtf8(inner.path()));
                }
            }
        }
    }

    // Deduplicate preserving order.
    std::vector<std::string> unique;
    for (const auto& p : result) {
        if (std::find(unique.begin(), unique.end(), p) == unique.end()) {
            unique.push_back(p);
        }
    }
    return unique;
}

std::string CCGSLJavaDetector::guessVersion(const std::string& path)
{
    // regex on the lowercased path.
    static const std::regex re(
        "(?:jdk|jre|java|zulu|corretto|temurin|liberica)[-_]?(\\d+)(?:[._](\\d+))?(?:[._](\\d+))?",
        std::regex::icase);
    std::smatch m;
    if (std::regex_search(path, m, re)) {
        std::string v = m[1].str();
        if (m[2].matched) {
            v += "." + m[2].str();
            if (m[3].matched) {
                v += "." + m[3].str();
            }
        }
        return v;
    }
    return std::string();
}

std::string CCGSLJavaDetector::probeVersion(const std::string& javaExe)
{
    // Run `java -version` and capture stderr (Java prints version to stderr).
    std::wstring cmdline = L"\"" + utf8ToWide(javaExe) + L"\" -version";

    SECURITY_ATTRIBUTES sa{};
    sa.nLength = sizeof(sa);
    sa.bInheritHandle = TRUE;
    HANDLE readPipe = INVALID_HANDLE_VALUE;
    HANDLE writePipe = INVALID_HANDLE_VALUE;
    if (!CreatePipe(&readPipe, &writePipe, &sa, 0)) {
        return std::string();
    }
    SetHandleInformation(readPipe, HANDLE_FLAG_INHERIT, 0);

    STARTUPINFOW si{};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdError = writePipe;
    si.hStdOutput = writePipe;
    PROCESS_INFORMATION pi{};

    std::wstring cmdMutable = cmdline;
    bool ok = CreateProcessW(nullptr, cmdMutable.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW,
                             nullptr, nullptr, &si, &pi) != FALSE;
    CloseHandle(writePipe);
    if (!ok) {
        CloseHandle(readPipe);
        return std::string();
    }

    // Read until process exit or timeout (~5s).
    std::string output;
    char buffer[4096];
    for (int waited = 0; waited < 50; ++waited) {
        DWORD exitCode = 0;
        GetExitCodeProcess(pi.hProcess, &exitCode);
        if (exitCode != STILL_ACTIVE) {
            break;
        }
        DWORD available = 0;
        if (PeekNamedPipe(readPipe, nullptr, 0, nullptr, &available, nullptr) && available > 0) {
            DWORD read = 0;
            if (ReadFile(readPipe, buffer, (std::min)(available, static_cast<DWORD>(sizeof(buffer))), &read, nullptr)) {
                output.append(buffer, read);
            }
        }
        Sleep(100);
    }
    for (;;) {
        DWORD available = 0;
        if (!PeekNamedPipe(readPipe, nullptr, 0, nullptr, &available, nullptr) || available == 0) {
            break;
        }
        DWORD read = 0;
        if (!ReadFile(readPipe, buffer, (std::min)(available, static_cast<DWORD>(sizeof(buffer))), &read, nullptr) || read == 0) {
            break;
        }
        output.append(buffer, read);
    }
    CloseHandle(readPipe);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);

    // version extraction:
    // 1) quote "1.8.0_331" / "17.0.2"  2) version "17.0.2" 3) temurin style "17.0.2" before "+" / "_"
    static const std::regex reQuote("\"([0-9]+(?:\\.[0-9]+){0,2}(?:_[0-9]+)?)\"");
    static const std::regex reVersion("version\\s+\"([0-9]+(?:\\.[0-9]+){0,2})");
    static const std::regex rePlain("(?:openjdk|java)\\s+version\\s+\"?([0-9]+(?:\\.[0-9]+){0,2})");

    std::smatch m;
    if (std::regex_search(output, m, reQuote)) {
        std::string v = m[1].str();
        return v;
    }
    if (std::regex_search(output, m, reVersion)) {
        return m[1].str();
    }
    if (std::regex_search(output, m, rePlain)) {
        return m[1].str();
    }
    return std::string();
}

// Java 版本比较统一实现见 core/CCGSLVersion.h(versionGreater 覆盖 _ 后缀)。

int CCGSLJavaDetector::majorOfVersion(const std::string& version)
{
    const size_t dot = version.find('.');
    const std::string first = dot == std::string::npos ? version : version.substr(0, dot);
    try {
        const int m = std::stoi(first);
        return m == 1 ? 8 : m;
    } catch (...) {
        return 0;
    }
}

int CCGSLJavaDetector::minJavaMajorForMcVersion(const std::string& mcVersion)
{
    if (mcVersion.empty()) {
        return 8;
    }
    const size_t dot = mcVersion.find('.');
    if (dot == std::string::npos) {
        return 8;
    }
    int major = 0;
    int minor = 0;
    int patch = 0;
    try {
        major = std::stoi(mcVersion.substr(0, dot));
        // 第二段:取其后连续数字(兼容两段式 "1.21" 与三段式 "1.21.1")。
        const size_t numEnd = mcVersion.find_first_not_of("0123456789", dot + 1);
        const size_t minorEnd = numEnd == std::string::npos ? mcVersion.size() : numEnd;
        const std::string minorStr = mcVersion.substr(dot + 1, minorEnd - dot - 1);
        minor = minorStr.empty() ? 0 : std::stoi(minorStr);
        // 第三段 patch(可选)。
        const size_t dot3 = mcVersion.find('.', minorEnd);
        if (dot3 != std::string::npos) {
            const size_t numEnd3 = mcVersion.find_first_not_of("0123456789", dot3 + 1);
            const size_t patchEnd = numEnd3 == std::string::npos ? mcVersion.size() : numEnd3;
            const std::string patchStr = mcVersion.substr(dot3 + 1, patchEnd - dot3 - 1);
            patch = patchStr.empty() ? 0 : std::stoi(patchStr);
        }
    } catch (...) {
        return 8;
    }
    if (major >= 2) {
        // 26.x 年号版本(2025 新命名)需要 Java 25;其余年号版本按 21。
        return major >= 26 ? 25 : 21;
    }
    if (major == 1) {
        if (minor >= 21) {
            return 21;
        }
        if (minor == 20 && patch >= 5) {
            return 21;
        }
        if (minor >= 18) {
            return 17;
        }
        if (minor == 17) {
            return 16;
        }
    }
    return 8;
}

std::string CCGSLJavaDetector::pickJavaExeForMajor(int minMajor,
                                                   const std::string& preferredJavaExe,
                                                   int& outMaxMajor)
{
    outMaxMajor = 0;
    // 首选:用户当前选中的 Java(满足要求时直接使用)。
    if (!preferredJavaExe.empty() && fileExists(preferredJavaExe)) {
        const int m = majorOfVersion(probeVersion(preferredJavaExe));
        outMaxMajor = m;
        if (m >= minMajor) {
            return preferredJavaExe;
        }
    }
    std::string best;
    int bestMajor = 0;
    const json list = detect();
    if (list.is_array()) {
        for (const auto& j : list) {
            if (!j.is_object()) {
                continue;
            }
            const std::string path = j.value("path", "");
            const std::string version = j.value("version", "");
            if (path.empty() || !fileExists(path)) {
                continue;
            }
            const int m = majorOfVersion(version);
            if (m > outMaxMajor) {
                outMaxMajor = m;
            }
            if (m >= minMajor && (best.empty() || m < bestMajor)) {
                best = path;
                bestMajor = m;
            }
        }
    }
    if (!best.empty()) {
        CCGSL_LOG_INFO("java: pick " + best + " for min " + std::to_string(minMajor));
    } else {
        CCGSL_LOG_WARNING("java: 没有满足 Java " + std::to_string(minMajor)
                          + " 的运行环境,当前最高 " + std::to_string(outMaxMajor));
    }
    return best;
}

void CCGSLJavaDetector::registerJava(const std::string& javaExePath, const std::string& version)
{
    if (javaExePath.empty() || !fileExists(javaExePath)) {
        return;
    }
    json list = loadPersistedJava();
    if (!list.is_array()) {
        list = json::array();
    }
    for (const auto& e : list) {
        if (e.is_object() && e.value("path", "") == javaExePath) {
            return; // 已注册
        }
    }
    list.push_back({ { "path", javaExePath }, { "version", version } });
    savePersistedJava(list);
    CCGSL_LOG_INFO("java: registered " + javaExePath);
}

void CCGSLJavaDetector::detectProgressive(const std::function<void(const json&, bool)>& onUpdate)
{
    // Serialize concurrent detect() calls (two ConfigurePage instances can
    // both be refreshing) so the persisted list cannot be interleaved.
    static std::mutex detectMutex;
    std::lock_guard<std::mutex> detectLock(detectMutex);

    // 阶段1(秒级):JAVA_HOME + 注册表(64/32 位)+ 常见安装目录
    // + 上次持久化结果。常规安装的 Java 在此阶段即全部可见。
    json result = probeHomesToJson(candidates());
    mergePersistedInto(result);
    sortJavaNewestFirst(result);
    savePersistedJava(result);
    CCGSL_LOG_INFO("java: fast phase done, " + std::to_string(result.size()) + " results");
    if (onUpdate) {
        onUpdate(result, false);
    }

    // 阶段2(限时 ~8s):全盘关键词扫描,补漏启动器自带 JRE、绿色版
    // JDK 等非常规位置;预算耗尽立即收手。
    const auto scanned = driveScanJavaHomes(kDriveScanBudgetMs);
    bool added = false;
    for (const auto& home : scanned) {
        const std::string javaExe = home + "/bin/java.exe";
        if (!fileExists(javaExe)) {
            continue;
        }
        const bool dup = std::any_of(result.begin(), result.end(), [&](const json& r) {
            return r.is_object() && normPathKey(r.value("path", "")) == normPathKey(javaExe);
        });
        if (dup) {
            continue;
        }
        CCGSL_LOG_DEBUG("java: probe " + home);
        std::string version = probeVersion(javaExe);
        if (version.empty()) {
            version = guessVersion(home);
        }
        result.push_back({ { "path", javaExe }, { "version", version } });
        added = true;
    }
    if (added) {
        sortJavaNewestFirst(result);
        savePersistedJava(result);
    }
    CCGSL_LOG_INFO("java: probe loop done, " + std::to_string(result.size()) + " results");
    if (onUpdate) {
        onUpdate(result, true);
    }
}

json CCGSLJavaDetector::detect()
{
    json out = json::array();
    detectProgressive([&out](const json& v, bool) { out = v; });
    return out;
}

} // namespace ccgsl
