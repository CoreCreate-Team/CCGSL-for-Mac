// [macOS] 平台实现 —— 替代 core/CCGSLJavaDetector.cpp(Windows 那份扫注册表 + 常见安装目录)。
//
// 本机 JDK 的位置按「最可信 → 最兜底」排列(与 Windows 的 candidates() 同一个契约:
// 返回的是 **java 可执行文件** 全路径,不是家目录):
//   1) $JAVA_HOME                                            用户显式指定,最可信
//   2) /usr/libexec/java_home -V                             系统自己的权威表(stderr)
//   3) <数据根>/CCGSL/Java/* 与 CCGSL/JDK/*                   应用自己下载安装的
//   4) /Library/Java/JavaVirtualMachines/* 与 ~/Library/...   系统级 / 用户级 JDK
//   5) Homebrew 两个前缀(/opt/homebrew、/usr/local)          opt/<formula>/bin/java、
//                                                            Cellar/openjdk*/<ver>/bin/java、
//                                                            <keg>/libexec/openjdk.jdk/Contents/Home
//   5b) MacPorts 前缀 /opt/local                                <prefix>/Library/Java/JavaVirtualMachines/*、
//                                                            <prefix>/share/java/*(一层)、<prefix>/bin/java
//   6) 版本管理器 ~/.sdkman / ~/.jenv / ~/.asdf / ~/.mise
//   7) /Applications、~/Applications 下的通配 JBR(*.app/Contents/jbr/Contents/Home)
//   8) PATH 里的 java(/usr/bin/which -a + readlink;Apple 的 /usr/bin/java 桩必须丢掉)
//   9) ~/jdks/*                                               用户态安装约定
//  10) 持久化列表 CCGSL/CCGSL_DetectedJava.json(与 Windows **同一份文件格式**,可两端搬用)
//
// ⚠️ 两条踩出来的规矩,改这个文件前先读:
//  ① **家目录形态** 与 **可执行文件形态** 必须分开:addCandidate(家目录) 内部拼 "/bin/java",
//     addJavaExe(可执行文件) 原样校验。Homebrew 的调用点传的是 keg 目录(不是家目录),
//     而持久化列表里存的是**可执行文件**路径 —— 两种形态混用就会拼出 "<keg>/bin/bin/java"
//     这种永远不存在的路径(现场事故:brew 装的 JDK 一个都探不到 + 手动登记的 JDK 登记完就消失)。
//  ② 绝对系统根**全部**经过 sysRoot():唯一目的是让自检能把它们挪进一棵合成树
//     (CCGSL_JAVA_SCAN_ROOT,TEST-ONLY)。该变量未设置时 sysRoot() 恒等返回 ——
//     生产行为就是真实文件系统本身,这一点有一条判据钉着。
//
// ⚠️ 纯逻辑函数(majorOfVersion / minJavaMajorForMcVersion / pickJavaExeForMajor)与 Windows 版
// **逐字节一致**;guessVersion 也与 Windows 同实现(同一份正则)。改一处要同步另一处,否则两端会漂移。
#include "core/CCGSLJavaDetector.h"

#include "core/CCGSLCommon.h"
#include "core/CCGSLFileUtils.h"
#include "core/CCGSLJavaArtifactRequirement.h"
#include "core/CCGSLLogger.h"
#include "core/CCGSLVersion.h"
#include "core/CCGSLZipUtils.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <map>
#include <mutex>
#include <regex>
#include <set>
#include <sstream>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

namespace ccgsl {

namespace {

constexpr auto kDetectedJavaPath = "CCGSL/CCGSL_DetectedJava.json";

// 阶段2(限时)的补充扫描预算:只扫用户自己的几个目录,绝不遍历 /System、/Volumes。
constexpr int kHeavyScanBudgetMs = 2500;

// ---- TEST-ONLY 根重定向 ------------------------------------------------------
// CCGSL_JAVA_SCAN_ROOT 非空时,所有**绝对系统根**都被挪到 "<该值><原绝对路径>" 之下,
// 自检于是能在 /tmp 里造出合成的 brew / 版本管理器 / /Library 前缀。
// 未设置 ⇒ 每个函数都走真实绝对路径(生产行为),sysRoot() 是恒等映射。
std::string scanRoot()
{
    const char* env = std::getenv("CCGSL_JAVA_SCAN_ROOT");
    if (env == nullptr || *env == '\0' || env[0] != '/') {
        return std::string();
    }
    std::string r(env);
    while (r.size() > 1 && r.back() == '/') {
        r.pop_back();
    }
    return r;
}

std::string sysRoot(const std::string& absPath)
{
    if (absPath.empty() || absPath[0] != '/') {
        return absPath;
    }
    const std::string root = scanRoot();
    if (root.empty()) {
        return absPath;   // 生产:恒等
    }
    return root + absPath;
}

std::string envOrEmpty(const char* name)
{
    const char* v = std::getenv(name);
    return v != nullptr ? std::string(v) : std::string();
}

std::string stripTrailingSlashes(std::string s)
{
    while (s.size() > 1 && s.back() == '/') {
        s.pop_back();
    }
    return s;
}

bool isExecutableFile(const std::string& path)
{
    struct stat st {};
    if (::stat(path.c_str(), &st) != 0) {
        return false;
    }
    return S_ISREG(st.st_mode) && (st.st_mode & S_IXUSR) != 0;
}

bool isDirectory(const std::string& path)
{
    struct stat st {};
    if (::stat(path.c_str(), &st) != 0) {
        return false;
    }
    return S_ISDIR(st.st_mode);
}

// 解符号链接后的**真实**路径:去重的键、以及读 release 的键都用它。
// brew 的 <keg>/bin/java 与 <keg>/libexec/openjdk.jdk/Contents/Home/bin/java 是同一个文件,
// 不解链接就会被当成两个 JDK(现场会看到同一版本出现两次)。
std::string resolvedPath(const std::string& path)
{
    if (path.empty()) {
        return path;
    }
    std::error_code ec;
    const auto canon = std::filesystem::canonical(path, ec);
    if (!ec) {
        return canon.string();
    }
    return stripTrailingSlashes(path);
}

// macOS 自带的 /usr/bin/java 是**桩**,不是 JDK:没有真 JDK 时它只会打印
// "Unable to locate a Java Runtime"。把它当候选,「本机没有 JDK」就会变成
// "探测到一个用不了的 Java"(判据 6 专门钉这条)。
bool isAppleJavaStub(const std::string& exe)
{
    if (exe == "/usr/bin/java" || exe == "/usr/bin/javac") {
        return true;
    }
    static const std::string kFramework = "/System/Library/Frameworks/JavaVM.framework/";
    const std::string real = resolvedPath(exe);
    return real.rfind(kFramework, 0) == 0;
}

std::string runCapture(const std::string& cmd, size_t maxBytes = 8192)
{
    FILE* pipe = ::popen(cmd.c_str(), "r");
    if (pipe == nullptr) {
        return std::string();
    }
    std::string output;
    std::array<char, 512> buf {};
    while (std::fgets(buf.data(), static_cast<int>(buf.size()), pipe) != nullptr) {
        output += buf.data();
        if (output.size() > maxBytes) {
            break;
        }
    }
    ::pclose(pipe);
    return output;
}

// ---- java_home -V 表格里 home → 版本(读不到 release 的 JDK 用它兜底,不用 fork)----
std::map<std::string, std::string>& javaHomeTableVersions()
{
    // thread_local:这张表只在**同一次探测**里"先填后读",而 candidates() 会被
    // 工作线程(服务端启动时拼 PATH)与界面线程同时调用 —— 共享一张表就是数据竞争。
    static thread_local std::map<std::string, std::string> table;
    return table;
}

std::string versionHintForHome(const std::string& home)
{
    const auto& table = javaHomeTableVersions();
    const auto it = table.find(resolvedPath(home));
    return it == table.end() ? std::string() : it->second;
}

std::string homeOfJavaExe(const std::string& javaExe)
{
    // <home>/bin/java → <home>
    const std::filesystem::path exe(javaExe);
    return exe.parent_path().parent_path().string();
}

// 从 JDK 目录的 release 文件里读版本 —— 比 fork 一个 java 进程快得多,
// 而且不依赖 -version 的输出格式(各发行版措辞不一)。
// **必须先解符号链接**:brew 的 <prefix>/opt/openjdk/bin/java 是 shim,不解链接就会
// 去读 <prefix>/opt/openjdk/release(不存在)⇒ 每次都白 fork 一个 java -version。
std::string javaReleaseField(const std::string& javaExe, const std::string& key)
{
    try {
        const std::filesystem::path exe(resolvedPath(javaExe));
        // <home>/bin/java → <home>/release
        const auto release = exe.parent_path().parent_path() / "release";
        std::error_code ec;
        if (!std::filesystem::is_regular_file(release, ec)
            || std::filesystem::file_size(release, ec) > 128 * 1024 || ec) {
            return {};
        }
        std::ifstream in(release);
        if (!in) {
            return std::string();
        }
        const std::string prefix = key + "=";
        std::string line;
        while (std::getline(in, line)) {
            if (line.rfind(prefix, 0) == 0) {
                std::string v = trim(line.substr(prefix.size()));
                if (v.size() >= 2 && v.front() == '"' && v.back() == '"') {
                    v = v.substr(1, v.size() - 2);
                }
                return v;
            }
        }
    } catch (...) {
    }
    return std::string();
}

std::string javaArchitecture(const std::string& javaExe)
{
    const std::string arch = toLower(javaReleaseField(javaExe, "OS_ARCH"));
    if (arch == "arm64" || arch == "aarch64") {
        return "aarch64";
    }
    if (arch == "amd64" || arch == "x86_64" || arch == "x64") {
        return "x86_64";
    }
    return {};
}

std::string trimAll(const std::string& s)
{
    return trim(s);
}

// 可执行文件形态:原样校验 —— **绝不再拼 "/bin/java"**。
void addJavaExe(std::vector<std::string>& out, std::set<std::string>& seen,
                const std::string& exe)
{
    if (exe.empty() || !isExecutableFile(exe)) {
        return;
    }
    if (isAppleJavaStub(exe)) {
        return;
    }
    if (seen.insert(resolvedPath(exe)).second) {
        out.push_back(stripTrailingSlashes(exe));
    }
}

// 家目录形态:拼 "/bin/java"。只有传进来的**确实是家目录**时才用它。
void addCandidate(std::vector<std::string>& out, std::set<std::string>& seen,
                  const std::string& dir)
{
    if (dir.empty()) {
        return;
    }
    addJavaExe(out, seen, stripTrailingSlashes(dir) + "/bin/java");
}

// 一层目录里每一个子目录都当成 JDK 家目录试两种布局:
//   <dir>/<name>/Contents/Home(JDK bundle / Temurin)
//   <dir>/<name>              (jenv 的 versions/*、老式 *.jdk 直接放 bin/java)
void scanJavaHomeDir(std::vector<std::string>& out, std::set<std::string>& seen,
                     const std::string& base)
{
    std::error_code ec;
    for (const auto& entry : std::filesystem::directory_iterator(base, ec)) {
        if (ec) {
            break;
        }
        std::error_code dirEc;
        if (!entry.is_directory(dirEc)) {
            continue;   // is_directory() 跟随符号链接:symlink 出来的 *.jdk 条目照样认
        }
        const std::string dir = entry.path().string();
        addCandidate(out, seen, dir + "/Contents/Home");
        addCandidate(out, seen, dir);
    }
}

// Homebrew:只有名字像 JDK 的 formula 才值得 stat(prefix 下通常有上百个 formula,
// 全部 stat 一遍在 100 项合成树上要 < 1s 的判据里是浪费;真机上也是白扫)。
bool looksLikeJdkFormula(const std::string& lowerName)
{
    return lowerName.rfind("openjdk", 0) == 0 || lowerName.find("jdk") != std::string::npos;
}

void scanHomebrewPrefix(std::vector<std::string>& out, std::set<std::string>& seen,
                        const std::string& prefix)
{
    // ① opt/<formula>:符号链接,可执行在 **<keg>/bin/java**(不是 <keg>/bin/bin/java)
    {
        std::error_code ec;
        for (const auto& entry : std::filesystem::directory_iterator(prefix + "/opt", ec)) {
            if (ec) {
                break;
            }
            std::error_code dirEc;
            if (!entry.is_directory(dirEc)) {
                continue;
            }
            if (!looksLikeJdkFormula(toLower(entry.path().filename().string()))) {
                continue;
            }
            const std::string keg = entry.path().string();
            addJavaExe(out, seen, keg + "/bin/java");
            addCandidate(out, seen, keg + "/libexec/openjdk.jdk/Contents/Home");
        }
    }
    // ② Cellar/<formula>/<version>:brew 的真身
    {
        std::error_code ec;
        for (const auto& formula : std::filesystem::directory_iterator(prefix + "/Cellar", ec)) {
            if (ec) {
                break;
            }
            std::error_code dirEc;
            if (!formula.is_directory(dirEc)) {
                continue;
            }
            if (!looksLikeJdkFormula(toLower(formula.path().filename().string()))) {
                continue;
            }
            std::error_code verEc;
            for (const auto& ver : std::filesystem::directory_iterator(formula.path(), verEc)) {
                if (verEc) {
                    break;
                }
                std::error_code vdirEc;
                if (!ver.is_directory(vdirEc)) {
                    continue;
                }
                const std::string keg = ver.path().string();
                addJavaExe(out, seen, keg + "/bin/java");
                addCandidate(out, seen, keg + "/libexec/openjdk.jdk/Contents/Home");
            }
        }
    }
}

// /Applications 与 ~/Applications 下的通用 JBR 扫描:只下钻一层,只 stat 一个路径,
// **绝不递归进 .app 包内部**(那是几百 MB 的目录树,遍历一次够卡住界面好几秒)。
void scanJbrApps(std::vector<std::string>& out, std::set<std::string>& seen,
                 const std::string& base, int maxEntries = 400)
{
    std::error_code ec;
    int visited = 0;
    for (const auto& entry : std::filesystem::directory_iterator(base, ec)) {
        if (ec || ++visited > maxEntries) {
            break;
        }
        const std::string name = entry.path().filename().string();
        if (name.size() < 5 || name.compare(name.size() - 4, 4, ".app") != 0) {
            continue;   // 名字闸:只认 *.app
        }
        addCandidate(out, seen, entry.path().string() + "/Contents/jbr/Contents/Home");
    }
}

// /usr/libexec/java_home -V:macOS 自己的权威表(表在 **stderr**)。
// 也用它给"读不到 release"的 JDK 记一份版本兜底。
void addFromJavaHomeTool(std::vector<std::string>& out, std::set<std::string>& seen)
{
    const std::string tool = sysRoot("/usr/libexec/java_home");
    if (!isExecutableFile(tool)) {
        return;
    }
    const std::string text = runCapture("\"" + tool + "\" -V 2>&1");
    std::istringstream in(text);
    std::string line;
    while (std::getline(in, line)) {
        const std::string trimmed = trimAll(line);
        if (trimmed.empty()) {
            continue;
        }
        // 形如:    21.0.2 (arm64) "Eclipse Adoptium" - "OpenJDK 21.0.2" /path/Contents/Home
        const size_t space = trimmed.find_last_of(' ');
        const std::string home = space == std::string::npos ? trimmed : trimmed.substr(space + 1);
        if (home.empty() || home[0] != '/') {
            continue;   // 表头 / "Unable to locate a Java Runtime" 一类文案
        }
        std::string version;
        const size_t firstSpace = trimmed.find(' ');
        const std::string head = firstSpace == std::string::npos ? trimmed : trimmed.substr(0, firstSpace);
        if (!head.empty() && std::isdigit(static_cast<unsigned char>(head[0]))
            && head.find('.') != std::string::npos) {
            version = head;
        }
        if (!version.empty() && isExecutableFile(home + "/bin/java")) {
            javaHomeTableVersions()[resolvedPath(home)] = version;
        }
        addCandidate(out, seen, home);
    }
}

// PATH 里的 java(可选来源,失败/不存在都无所谓):`which -a java` + readlink。
// 合成树模式下 which 也走重定向:合成树里没有 which 就整段跳过 ——
// 这样"合成树里一个 JDK 都没有"的判据不会被宿主机 PATH 上的真 Java 破坏。
void addFromPath(std::vector<std::string>& out, std::set<std::string>& seen)
{
    const std::string which = sysRoot("/usr/bin/which");
    if (!isExecutableFile(which)) {
        return;
    }
    const std::string text = runCapture("\"" + which + "\" -a java 2>/dev/null");
    std::istringstream in(text);
    std::string line;
    const std::string root = scanRoot();
    while (std::getline(in, line)) {
        const std::string hit = stripTrailingSlashes(trimAll(line));
        if (hit.empty() || hit[0] != '/') {
            continue;
        }
        const std::string real = resolvedPath(hit);
        if (!root.empty() && real.rfind(root, 0) != 0) {
            continue;   // TEST-ONLY:只认合成树里的命中
        }
        addJavaExe(out, seen, real);
    }
}

// 版本兜底链:release → java -version → java_home 表格 → 路径名猜。
std::string versionFor(const std::string& exe)
{
    std::string version = CCGSLJavaDetector::probeVersion(exe);
    if (version.empty()) {
        version = versionHintForHome(homeOfJavaExe(exe));
    }
    if (version.empty()) {
        version = CCGSLJavaDetector::guessVersion(exe);
    }
    if (version.empty()) {
        version = CCGSLJavaDetector::guessVersion(homeOfJavaExe(exe));
    }
    return version;
}

std::mutex& detectMutex()
{
    static std::mutex m;
    return m;
}

// 把当前列表写回持久化文件(与 Windows savePersistedJava 同一件事),顺手把
// **已经不在磁盘上的**陈旧条目丢掉(跨机器搬配置留下的绝对路径就是这么积累起来的)。
// 两条安全线:列表为空时绝不写(一次瞬时故障不该把用户的登记项清空);
// 内容没变时不写(否则每次探测都动一次盘)。
void savePersistedJava(const json& list)
{
    if (!list.is_array() || list.empty()) {
        return;
    }
    json keep = json::array();
    std::set<std::string> keys;
    for (const auto& e : list) {
        if (!e.is_object()) {
            continue;
        }
        const std::string path = e.value("path", "");
        if (path.empty()) {
            continue;
        }
        if (!keys.insert(resolvedPath(path)).second) {
            continue;
        }
        // versionKnown 一路带到持久化:探测出来的条目里它标着"这条的版本没探到"。
        // 丢了它,读回文件的那一端就只能自己猜(审计 H4:写了却没人用 = 假字段)。
        // 版本串是唯一事实来源,所以这里按 version 是否为空**重算**,不照抄可能自相矛盾的入参。
        const std::string version = e.value("version", "");
        keep.push_back({ { "path", path }, { "version", version },
                         { "arch", e.value("arch", "") },
                         { "versionKnown", !version.empty() } });
    }
    if (keep.empty()) {
        return;
    }
    const std::string text = json{ { "javaList", keep } }.dump(4);
    if (text == readFile(kDetectedJavaPath)) {
        return;
    }
    writeFile(kDetectedJavaPath, text);
}

std::vector<std::string> collectCandidates();

// 阶段2:限时(2.5s)+ 名字闸 + 只下钻 3 层,扫用户自己的几个目录。
// 用途:用户把 JDK 解压到"任意目录"(下载目录、桌面、文档)时,固定位置一个都不覆盖。
// 与 Windows 的 A-Z 全盘扫描是同一个位置(阶段2),但 macOS 不做全盘遍历:
// /System 与 Time Machine 快照会让全盘扫描慢到不可用,而收益几乎为零。
bool dirLooksLikeJdk(const std::string& lowerName)
{
    static const char* kKeywords[] = { "jdk", "jre", "java", "jbr", "temurin", "zulu",
                                       "corretto", "liberica", "openj9", "hotspot", "runtime" };
    for (const char* kw : kKeywords) {
        if (lowerName.find(kw) != std::string::npos) {
            return true;
        }
    }
    return false;
}

void scanDirDeep(std::vector<std::string>& out, std::set<std::string>& seen,
                 const std::string& base, int depth,
                 const std::chrono::steady_clock::time_point& deadline)
{
    if (depth > 3 || std::chrono::steady_clock::now() >= deadline) {
        return;
    }
    std::error_code ec;
    for (const auto& entry : std::filesystem::directory_iterator(base, ec)) {
        if (ec || std::chrono::steady_clock::now() >= deadline) {
            return;
        }
        std::error_code dirEc;
        if (!entry.is_directory(dirEc)) {
            continue;
        }
        const std::string name = entry.path().filename().string();
        if (name.size() >= 4 && name.compare(name.size() - 4, 4, ".app") == 0) {
            continue;   // 永不递归进 .app 包
        }
        const std::string dir = entry.path().string();
        addCandidate(out, seen, dir + "/Contents/Home");
        addCandidate(out, seen, dir);
        if (dirLooksLikeJdk(toLower(name))) {
            scanDirDeep(out, seen, dir, depth + 1, deadline);
        }
    }
}

json buildList(bool heavy)
{
    json list = json::array();
    std::set<std::string> seen;
    for (const auto& exe : collectCandidates()) {
        if (!seen.insert(resolvedPath(exe)).second) {
            continue;
        }
        const std::string version = versionFor(exe);
        // versionKnown **恒有**:版本读不出来(既没有 release,探测也失败,路径名里也没有版本号)
        // 时如实标 false。显示层据此显示「? · 未知版本」而不是把它冒充成 "Java 0"。
        json item = { { "path", exe }, { "version", version }, { "arch", javaArchitecture(exe) },
                      { "versionKnown", !version.empty() } };
        list.push_back(item);
    }
    if (heavy) {
        std::vector<std::string> extra;
        std::set<std::string> extraSeen;
        const auto deadline = std::chrono::steady_clock::now()
                              + std::chrono::milliseconds(kHeavyScanBudgetMs);
        const std::string userHome = envOrEmpty("HOME");
        for (const char* rel : { "/Downloads", "/Desktop", "/Documents", "/" }) {
            if (userHome.empty()) {
                break;
            }
            scanDirDeep(extra, extraSeen, sysRoot(userHome + rel), 0, deadline);
            if (std::chrono::steady_clock::now() >= deadline) {
                break;
            }
        }
        for (const auto& exe : extra) {
            if (!seen.insert(resolvedPath(exe)).second) {
                continue;
            }
            const std::string version = versionFor(exe);
            json item = { { "path", exe }, { "version", version }, { "arch", javaArchitecture(exe) },
                          { "versionKnown", !version.empty() } };
            list.push_back(item);
        }
    }
    // 最新版本在前:与 Windows sortJavaNewestFirst 同一判据(默认选中项即现代服务器所需版本)。
    std::stable_sort(list.begin(), list.end(), [](const json& a, const json& b) {
        return versionGreater(a.value("version", ""), b.value("version", ""));
    });
    return list;
}

std::vector<std::string> collectCandidates()
{
    std::vector<std::string> out;
    std::set<std::string> seen;

    // 1) JAVA_HOME 优先(用户显式指定的一定最可信)
    {
        const std::string jh = envOrEmpty("JAVA_HOME");
        if (!jh.empty()) {
            addCandidate(out, seen, jh);
        }
    }

    // 2) 系统权威表(/usr/libexec/java_home -V)
    addFromJavaHomeTool(out, seen);

    const std::string userHome = envOrEmpty("HOME");

    // 3) 应用自己装的 JDK:Java 页「下载并安装」把包解到 <数据根>/CCGSL/Java/<jdk-…>/
    // (结构与 Temurin 一致:Contents/Home/bin/java)。**必须扫这里** ——
    // 否则装完在列表里看不到,用户会以为没装上(实测踩到)。
    for (const char* sub : { "CCGSL/Java", "CCGSL/JDK" }) {
        const std::string own = ccgsl::dataPath(sub);
        if (!own.empty()) {
            scanJavaHomeDir(out, seen, own);   // 两种布局都在里面(Contents/Home 与直接 bin/java)
        }
    }

    // 4) 系统级 / 用户级 JDK 目录(含符号链接出来的 *.jdk 与老式 *.jdk/bin/java)
    scanJavaHomeDir(out, seen, sysRoot("/Library/Java/JavaVirtualMachines"));
    if (!userHome.empty()) {
        scanJavaHomeDir(out, seen, sysRoot(userHome + "/Library/Java/JavaVirtualMachines"));
    }

    // 5) Homebrew(Apple Silicon 在 /opt/homebrew,Intel 在 /usr/local)
    scanHomebrewPrefix(out, seen, sysRoot("/opt/homebrew"));
    scanHomebrewPrefix(out, seen, sysRoot("/usr/local"));

    // 5b) MacPorts(前缀 /opt/local)。布局按**上游 Portfile**核对过,不是猜的:
    //     java/openjdk11 `set tpath ${prefix}/Library/Java`、java/openjdk8 `set tpath /Library/Java`,
    //     两者的 destroot 都把 JDK bundle 放进 `${tpath}/JavaVirtualMachines/<name>/Contents/Home`,
    //     并在 /Library/Java/JavaVirtualMachines/<name> 建一个**符号链接**指回前缀里那份。
    //     所以默认安装其实已经被 (4) 的 /Library 扫描(跟随符号链接)覆盖;
    //     这里补的是「/Library 那条链接没建 / 被删掉 / 只有前缀里那一份」的安装
    //     (审计 H3:MacPorts 的 JDK 不能只靠 /Library 兜着)。
    scanJavaHomeDir(out, seen, sysRoot("/opt/local/Library/Java/JavaVirtualMachines"));
    // 老式/第三方 java 端口 + `${prefix}/bin` 里的 `java` 包装:上游 Portfile 里**没有**核对到这两种
    // 布局(所以不当成"确定存在"),但两条都只对**存在且可执行**的东西生效 ——
    // 目录不存在时 directory_iterator 恒空、文件不存在时 addJavaExe 直接返回,
    // 不会凭空造出条目,也不会拖慢探测。
    scanJavaHomeDir(out, seen, sysRoot("/opt/local/share/java"));
    addJavaExe(out, seen, sysRoot("/opt/local/bin/java"));

    // 6) 版本管理器(SDKMAN / jenv / asdf / mise)
    if (!userHome.empty()) {
        for (const char* rel : { "/.sdkman/candidates/java", "/.jenv/versions",
                                 "/.asdf/installs/java", "/.mise/installs/java" }) {
            scanJavaHomeDir(out, seen, sysRoot(userHome + rel));
        }
    }

    // 7) JetBrains Runtime:装了 IDE 的机器上常有一个可直接用的 JDK。
    // 先点名 Android Studio(最可能有),再通配 *.app(IntelliJ IDEA / CLion / PyCharm …)
    addCandidate(out, seen, sysRoot("/Applications/Android Studio.app/Contents/jbr/Contents/Home"));
    scanJbrApps(out, seen, sysRoot("/Applications"));
    if (!userHome.empty()) {
        scanJbrApps(out, seen, sysRoot(userHome + "/Applications"));
    }

    // 8) PATH(可选来源)
    addFromPath(out, seen);

    // 9) ~/jdks/*(用户态安装约定)
    if (!userHome.empty()) {
        scanJavaHomeDir(out, seen, sysRoot(userHome + "/jdks"));
    }

    // 10) 持久化列表(与 Windows 端同格式:CCGSL/CCGSL_DetectedJava.json)。放最后。
    {
        const std::string content = readFile(kDetectedJavaPath);
        if (!content.empty()) {
            try {
                const json root = json::parse(content);
                const json list = root.contains("javaList") ? root["javaList"] : root;
                if (list.is_array()) {
                    for (const auto& e : list) {
                        if (!e.is_object()) {
                            continue;
                        }
                        std::string path = trimAll(e.value("path", std::string()));
                        if (path.empty()) {
                            continue;
                        }
                        // 相对路径按数据根解开(老版本写过 "CCGSL/Java/…" 这种形态)
                        if (path[0] != '/') {
                            path = ccgsl::dataPath(path);
                        }
                        // **可执行文件形态**(与 Windows 的持久化契约一致):
                        // 原样校验,绝不再拼 "/bin/java"。
                        addJavaExe(out, seen, path);
                        // 兼容早期 mac 版把家目录写进列表的形态。
                        addCandidate(out, seen, path);
                    }
                }
            } catch (...) {
            }
        }
    }
    return out;
}

}  // namespace

std::vector<std::string> CCGSLJavaDetector::candidates()
{
    return collectCandidates();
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
    if (javaExe.empty() || !isExecutableFile(javaExe)) {
        return std::string();
    }
    // 先读 release 文件(快、稳);读不到再真的跑一次 -version。
    // release 会先解符号链接 —— 否则 brew 的 shim 每次都白 fork 一个 java 进程。
    if (const std::string v = javaReleaseField(javaExe, "JAVA_VERSION"); !v.empty()) {
        return v;
    }
    const std::string output = runCapture("\"" + javaExe + "\" -version 2>&1", 4096);
    // 形如:openjdk version "21.0.12" / java version "1.8.0_402"
    const size_t q1 = output.find('"');
    if (q1 == std::string::npos) {
        return std::string();
    }
    const size_t q2 = output.find('"', q1 + 1);
    if (q2 == std::string::npos) {
        return std::string();
    }
    return output.substr(q1 + 1, q2 - q1 - 1);
}

json CCGSLJavaDetector::detect()
{
    std::lock_guard<std::mutex> detectLock(detectMutex());
    const json list = buildList(false);
    // 与 Windows detectProgressive 的阶段1 同一个收尾:并回持久化记录 + 写回。
    savePersistedJava(list);
    CCGSL_LOG_INFO("java: 检测到 " + std::to_string(list.size()) + " 个 JDK(macOS)");
    return list;
}

void CCGSLJavaDetector::detectProgressive(const std::function<void(const json&, bool)>& onUpdate)
{
    std::lock_guard<std::mutex> detectLock(detectMutex());

    // 阶段1(秒级):JAVA_HOME / java_home -V / 数据根自己的 JDK / /Library / Homebrew /
    // 版本管理器 / JBR / PATH / ~/jdks / 持久化列表。常规安装的 Java 在这一步全部可见。
    json fast = buildList(false);
    savePersistedJava(fast);
    CCGSL_LOG_INFO("java: fast phase done, " + std::to_string(fast.size()) + " results");
    if (onUpdate) {
        onUpdate(fast, false);
    }

    // 阶段2(限时 2.5s,在工作线程调用):只补「用户把 JDK 解压到任意目录」这一类。
    // 预算耗尽立即收手,阶段1 的结果照常使用。
    const json full = buildList(true);
    savePersistedJava(full);
    CCGSL_LOG_INFO("java: probe loop done, " + std::to_string(full.size()) + " results");
    if (onUpdate) {
        onUpdate(full, true);
    }
}

void CCGSLJavaDetector::registerJava(const std::string& javaExePath, const std::string& version)
{
    std::string exe = stripTrailingSlashes(trimAll(javaExePath));
    if (exe.empty()) {
        return;
    }
    // 允许传家目录:归一成**可执行文件**全路径再存 —— 持久化契约是 exe
    // (与 Windows 的 registerJava 一致),列表读回来时才能原样校验。
    if (!isExecutableFile(exe) && isExecutableFile(exe + "/bin/java")) {
        exe += "/bin/java";
    }
    if (!isExecutableFile(exe)) {
        return;
    }
    std::lock_guard<std::mutex> detectLock(detectMutex());
    json root = json::object();
    const std::string content = readFile(kDetectedJavaPath);
    if (!content.empty()) {
        try {
            root = json::parse(content);
        } catch (...) {
            root = json::object();
        }
    }
    if (!root.contains("javaList") || !root["javaList"].is_array()) {
        root["javaList"] = json::array();
    }
    const std::string key = resolvedPath(exe);
    for (const auto& e : root["javaList"]) {
        if (e.is_object() && resolvedPath(e.value("path", "")) == key) {
            return;
        }
    }
    root["javaList"].push_back({ { "path", exe }, { "version", version },
                                 { "arch", javaArchitecture(exe) },
                                 { "versionKnown", !version.empty() } });
    writeFile(kDetectedJavaPath, root.dump(4));
    CCGSL_LOG_INFO("java: registered " + exe);
}

// ---- 以下四个函数与 Windows 版逐行一致(纯逻辑,改一处要同步另一处)----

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

int CCGSLJavaDetector::minJavaMajorForCoreJar(const std::string& mcVersion, const std::string& corePath)
{
    const int minimum = minJavaMajorForMcVersion(mcVersion);
    if (corePath.empty()) {
        return minimum;
    }
    const auto manifest = readZipEntryBounded(corePath, "META-INF/MANIFEST.MF", 64 * 1024);
    return java_artifact::requiredMajor(minimum, manifest, [&](const std::string& entry) {
        return readZipEntryBounded(corePath, entry, 1024 * 1024);
    });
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

// ---- mac 专属:按主版本直接问系统(/usr/libexec/java_home -v <major>)------------
// 为什么单独一条:界面「装 Java N」「按主版本复用」这类路径**已经知道**要哪个主版本,
// 走一遍全量探测再筛是浪费,也不够权威(系统自己的表里可能有扫描位置覆盖不到的 JDK)。
// 返回的是 **java 可执行文件**全路径(可直接写进 java_path),不是家目录。
extern "C" const char* ccgsl_java_home_for_major(int major)
{
    static thread_local std::string result;
    result.clear();
    if (major <= 0) {
        return result.c_str();
    }
    const std::string tool = sysRoot("/usr/libexec/java_home");
    if (isExecutableFile(tool)) {
        const std::string out =
            runCapture("\"" + tool + "\" -v " + std::to_string(major) + " 2>/dev/null");
        const std::string home = stripTrailingSlashes(trimAll(out));
        if (!home.empty() && home[0] == '/' && isExecutableFile(home + "/bin/java")) {
            result = home + "/bin/java";
            return result.c_str();
        }
    }
    // 系统表里没有 ⇒ 退回扫描结果里主版本匹配的那一个。
    // **版本未知的条目不算匹配** —— 显式写出来(而不是靠 majorOfVersion("")==0 恰好不相等):
    // "读不出版本"不是"这个主版本已经装好了"的证据,按主版本复用必须只认真探到版本的条目。
    const json list = CCGSLJavaDetector::detect();
    for (const auto& j : list) {
        if (!j.is_object()) {
            continue;
        }
        const std::string version = j.value("version", "");
        if (version.empty() || j.value("versionKnown", true) == false) {
            continue;
        }
        if (CCGSLJavaDetector::majorOfVersion(version) == major) {
            const std::string path = j.value("path", "");
            if (!path.empty() && isExecutableFile(path)) {
                result = path;
                return result.c_str();
            }
        }
    }
    return result.c_str();
}

}  // namespace ccgsl
