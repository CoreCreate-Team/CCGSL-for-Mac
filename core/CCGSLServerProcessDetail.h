#pragma once

#include <cctype>

// ServerProcess 内部小工具(首次启动时间戳/错误行喂入/玩家进出解析)。
// 仅在 CCGSLServerProcess 相关 cpp 的 namespace ccgsl 内包含。

namespace {
// 首次成功启动时在服务器配置中记录时间戳(概览页已运行时间/日历使用)。
void stampFirstStart(const std::string& name, const json& cfg)
{
    if (jget(cfg, "first_start_time", 0LL) != 0) {
        return;
    }
    json stamped = cfg;
    stamped["first_start_time"] = static_cast<long long>(std::time(nullptr));
    CCGSLServerManager::instance().writeServerConfig(name, stamped);
}

// Feed a text block line-by-line to the error handler; return the incremental explanations.
std::wstring feedErrorHandler(CCGSLServerErrorHandler* handler, std::string& pending,
                              const std::wstring& text)
{
    std::wstring result;
    if (!handler) {
        return result;
    }
    const std::string utf8 = wideToUtf8(text);
    size_t start = 0;
    for (size_t i = 0; i < utf8.size(); ++i) {
        if (utf8[i] == '\n') {
            const std::string line = pending + utf8.substr(start, i - start);
            pending.clear();
            start = i + 1;
            result += utf8ToWide(handler->detect(line));
        }
    }
    pending += utf8.substr(start);
    return result;
}

bool envFlag(const char* name)
{
    char buf[16] = {};
    return GetEnvironmentVariableA(name, buf, 16) > 0 && buf[0] == '1';
}

#if !defined(_WIN32)
// ---- 容器后端(第二阶段)小工具 ----
//
// 注:这些 helper 只在 macOS/Posix 分支用到,放在匿名 namespace 里,
// 与 CCGSLServerProcess 的两个 cpp 各自复制一份,不污染头文件外的符号。

// 找 docker CLI。**.app 里的 PATH 很干净**(从 Finder 启动时只有
// /usr/bin:/bin:/usr/sbin:/sbin),而 docker 通常装在 Homebrew 前缀下 ——
// 所以必须显式扫安装目录,不能只靠 execvp 的 PATH 查找。
// CCGSL_DOCKER_CLI 环境变量优先(自检/测试用)。
std::string findDockerCli()
{
    if (const char* env = std::getenv("CCGSL_DOCKER_CLI"); env && *env) {
        if (::access(env, X_OK) == 0) {
            return env;
        }
    }
    static const char* kDirs[] = {
        "/opt/homebrew/bin",   // Apple Silicon Homebrew
        "/usr/local/bin",      // Intel Homebrew / Docker Desktop CLI 软链
        "/opt/podman/bin",     // podman 提供 docker 兼容 CLI
        "/usr/bin",
        "/Applications/Docker.app/Contents/Resources/bin",
    };
    for (const char* dir : kDirs) {
        const std::string cand = std::string(dir) + "/docker";
        if (::access(cand.c_str(), X_OK) == 0) {
            return cand;
        }
    }
    return std::string();
}

// 同步跑一个 CLI,把 stdout+stderr 一起收回来(带超时,超时 SIGKILL)。
// 返回 {退出码, 合并输出};退出码 124 = 超时(与 coreutils timeout 一致),
// -1 = 无法启动。
//
// 输出走**临时文件**而不是管道:docker build / docker pull 的输出可以远超
// 64KB 的管道缓冲区,只读不写的父子进程会互相死等(经典管道死锁)。
std::pair<int, std::string> runCliCapture(const std::vector<std::string>& args, int timeoutSec)
{
    if (args.empty()) {
        return { -1, "empty argv" };
    }
    char tmpl[] = "/tmp/ccgsl-cli-XXXXXX";
    const int fd = ::mkstemp(tmpl);
    if (fd < 0) {
        return { -1, "mkstemp failed" };
    }
    ::unlink(tmpl); // 立刻解除目录项:进程异常退出也不会留下垃圾文件
    posix_spawn_file_actions_t fa;
    posix_spawn_file_actions_init(&fa);
    posix_spawn_file_actions_adddup2(&fa, fd, STDOUT_FILENO);
    posix_spawn_file_actions_adddup2(&fa, fd, STDERR_FILENO);
    posix_spawn_file_actions_addclose(&fa, fd);
    std::vector<char*> argv;
    argv.reserve(args.size() + 1);
    for (const auto& a : args) {
        argv.push_back(const_cast<char*>(a.c_str()));
    }
    argv.push_back(nullptr);
    pid_t pid = 0;
    const int rc = posix_spawn(&pid, args[0].c_str(), &fa, nullptr, argv.data(), environ);
    posix_spawn_file_actions_destroy(&fa);
    if (rc != 0) {
        ::close(fd);
        return { -1, "posix_spawn 失败(" + args[0] + "): rc=" + std::to_string(rc) };
    }
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(timeoutSec);
    int status = 0;
    bool timedOut = false;
    for (;;) {
        const pid_t r = ::waitpid(pid, &status, WNOHANG);
        if (r == pid) {
            break;
        }
        if (std::chrono::steady_clock::now() >= deadline) {
            ::kill(pid, SIGKILL);
            ::waitpid(pid, &status, 0);
            timedOut = true;
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
    ::lseek(fd, 0, SEEK_SET);
    std::string out;
    char buf[8192];
    ssize_t n = 0;
    while ((n = ::read(fd, buf, sizeof(buf))) > 0) {
        out.append(buf, static_cast<size_t>(n));
    }
    ::close(fd);
    if (timedOut) {
        return { 124, out + "\n[超时 " + std::to_string(timeoutSec) + "s,已 SIGKILL]" };
    }
    const int code = WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status);
    return { code, out };
}

// docker 容器名:只允许 [a-zA-Z0-9][a-zA-Z0-9_.-]*,其余字符换成 '-'。
std::string sanitizeContainerName(const std::string& raw)
{
    std::string out;
    for (unsigned char c : raw) {
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9')
            || c == '_' || c == '.' || c == '-') {
            out.push_back(static_cast<char>(c));
        } else if (c >= 0x80) {
            // 中文服务器名:逐字节转十六进制,保证容器名合法且可区分。
            char hex[8];
            std::snprintf(hex, sizeof(hex), "_%02x", c);
            out += hex;
        } else {
            out.push_back('-');
        }
    }
    if (out.empty() || !(std::isalnum(static_cast<unsigned char>(out[0])))) {
        out = "s" + out;
    }
    return out;
}

// ============================================================================
// 容器后端抽象(第三阶段:主后端 = Apple 原生 `container`)
// ============================================================================
//
// 背景(macOS 26.6.2 / Apple M4 实测,2026-09-18):
//   macOS 26 起 Apple 自带 `container`(Containerization 框架,每容器一台轻量 VM,
//   Apache-2.0,免 sudo)。本机实测:
//     · amd64 经 Rosetta 真的跑得起来(`--platform linux/amd64` → uname -m = x86_64);
//     · `-p 宿主:容器/udp` 与 `/tcp` 都能在**宿主**上看到监听并真收发包;
//     · 挂载**不限 $HOME**(/tmp 挂得进去)—— 这点比 colima 强(colima 只共享 $HOME);
//     · 控制台 attach 正常(`container run --rm -i -t` 经 pty,stdout 与 stdin 都通,
//       实测 `read LINE` 收得到宿主发进去的整行)。
//   但有两个硬前提必须记住:
//     · **Docker Hub 直连超时** → 镜像必须带加速器前缀(imageReference 就是干这个的);
//     · `container` **没有全局镜像加速器配置**:`container system property` 只有 list
//       (只读),系统配置的 `[registry]` 段只有 `domain` 一个键(官方文档
//       docs/container-system-config.md),apple/container#164「Docker Mirrors Support」
//       还是 open 状态 —— 所以只能在部署时把加速器域名拼到镜像名前。
//
//   回退:Apple container **只在 macOS 26+ 存在**。本 app 面向更低版本,所以
//   Docker/colima 作为**自动回退**保留:macOS < 26 或 container 不可用时走它。
//   选中的后端由调用方在日志/界面上如实标明(不假装两个一样)。
//
// 两个后端的差异**只有 4 处**(其余 argv 逐字相同,这是刻意的:同一条部署路径
// 只多一个分支,不是两套实现):
//   ① 平台参数:apple 额外加 `--rosetta`(amd64 模拟的显式开关);
//   ② `run` 的进度输出:apple 必须 `--progress none` —— 否则它连缓存命中的镜像
//      也会往 pty 里打 6 步转圈动画(`[3/6] Fetching kernel` 之类,实测),
//      服务器控制台会被这一坨转义序列糊住;
//   ③ 删容器:docker `rm -f`,apple `delete --force`(`rm` 是 delete 的别名,
//      `rm -f` 两边都认,但显式写全更稳);
//   ④ 列容器:docker `ps --format {{.Names}}`,apple `list --format json`。
//   `stop -t <秒> <名>`、`kill <名>`、`logs <名>`、`-v 宿主:容器`、
//   `-p [ip:]宿主:容器[/proto]`、`-e K=V`、`-w 目录` 两边语法一致(逐条实测过)。

enum class ContainerRuntimeKind { Docker, Apple };

inline const char* containerRuntimeName(ContainerRuntimeKind k)
{
    return k == ContainerRuntimeKind::Apple ? "container" : "docker";
}

/// 找后端 CLI。**不能只靠 PATH**:.app 从 Finder 启动时 PATH 只有
/// /usr/bin:/bin:/usr/sbin:/sbin,而两者通常都装在 Homebrew 前缀下。
/// 环境变量优先(CCGSL_CONTAINER_CLI / CCGSL_DOCKER_CLI)是为了让自检能
/// 指向替身脚本,不必真在机器上装/卸一个后端。
std::string findContainerCli(ContainerRuntimeKind kind)
{
    if (kind == ContainerRuntimeKind::Docker) {
        return findDockerCli();
    }
    if (const char* env = std::getenv("CCGSL_CONTAINER_CLI"); env && *env) {
        if (::access(env, X_OK) == 0) {
            return env;
        }
    }
    static const char* kDirs[] = { "/opt/homebrew/bin", "/usr/local/bin", "/usr/bin" };
    for (const char* dir : kDirs) {
        const std::string cand = std::string(dir) + "/container";
        if (::access(cand.c_str(), X_OK) == 0) {
            return cand;
        }
    }
    return std::string();
}

/// macOS 产品版本主号("26.6.2" → 26)。走 /usr/bin/sw_vers 而不是 sysctl:
/// core 是与 Windows 端共用的纯 C++,不想为一个数字把 <sys/sysctl.h> 塞进
/// 被 namespace 包着的 Detail.h。进程内缓存一次(版本号不会中途变)。
int macOSMajorVersion()
{
    static const int major = [] {
        const auto r = runCliCapture({ "/usr/bin/sw_vers", "-productVersion" }, 10);
        return std::atoi(r.second.c_str());
    }();
    return major;
}

/// Apple container 的服务在跑吗。
///
/// 判据不能只 `contains("running")`:服务**没起**时 `container system status`
/// 打印的是 `apiserver is not running and not registered with launchd` —— 里面也有
/// running 字样(实测),那样会把"没在跑"判成"在跑"。只认表格里 `status` 那一行的值。
bool appleContainerServiceRunning(const std::string& cli)
{
    if (cli.empty()) {
        return false;
    }
    const auto r = runCliCapture({ cli, "system", "status" }, 25);
    if (r.first != 0) {
        return false;
    }
    std::istringstream in(r.second);
    std::string line;
    while (std::getline(in, line)) {
        std::istringstream ls(line);
        std::string k;
        std::string v;
        if ((ls >> k >> v) && k == "status") {
            return v == "running";
        }
    }
    return false;
}

/// 一个后端实例(种类 + CLI 绝对路径)。构造 argv 全走它,所以"同一件事在两个
/// 后端上分别是什么命令"只有一份实现,自检可以离线断言。
class ContainerCli
{
public:
    ContainerRuntimeKind kind = ContainerRuntimeKind::Docker;
    std::string cli;

    ContainerCli() = default;
    ContainerCli(ContainerRuntimeKind k, std::string path) : kind(k), cli(std::move(path)) {}

    bool apple() const { return kind == ContainerRuntimeKind::Apple; }
    bool valid() const { return !cli.empty(); }
    const char* name() const { return containerRuntimeName(kind); }

    /// 镜像引用。**这是唯一需要改镜像名的地方**。
    ///
    /// Apple 侧没有 daemon/全局加速器配置(见文件头),Docker Hub 直连又超时,
    /// 所以把加速器域名拼到镜像名前;Docker 侧加速器配在 daemon 上,镜像名照写。
    /// 已经带 registry 主机(含 `.` 或 `:` 或 localhost 的第一段)的镜像不重复加前缀,
    /// 否则 `docker.m.daocloud.io/docker.m.daocloud.io/library/alpine` 会拉不到。
    std::string imageReference(const std::string& image, const std::string& mirrorHost) const
    {
        const std::string host = trimSlash(mirrorHost);
        if (!apple() || host.empty() || image.empty()) {
            return image;
        }
        return host + "/" + stripRegistryHost(image);
    }

    /// 去掉镜像名里已有的 registry 主机,只留 repository[:tag]。
    static std::string stripRegistryHost(const std::string& image)
    {
        const size_t slash = image.find('/');
        if (slash == std::string::npos) {
            return image;   // `alpine` / `alpine:3.20`
        }
        const std::string head = image.substr(0, slash);
        if (head.find('.') != std::string::npos || head.find(':') != std::string::npos
            || head == "localhost") {
            return image.substr(slash + 1);
        }
        return image;       // `library/alpine` 这种不带主机的照旧
    }

    /// amd64 服务端在 arm64 宿主上要显式声明平台;apple 再补一个 --rosetta。
    std::vector<std::string> platformArgs(const std::string& platform) const
    {
        std::vector<std::string> a;
        if (platform.empty()) {
            return a;
        }
        a.push_back("--platform");
        a.push_back(platform);
        if (apple() && platform.find("amd64") != std::string::npos) {
            a.push_back("--rosetta");
        }
        return a;
    }

    /// `run` 骨架(不含挂载/端口/env,由调用方按顺序追加)。
    /// 顺序不能变:`run [OPTIONS] IMAGE [COMMAND] [ARG...]`。
    ///
    /// `memoryMB > 0` 时给 Apple 侧加 `-m`。**这一条不是可选优化,是硬前提**:
    /// `container` 默认每个容器只有 1GB(`container system property list` 的
    /// `[container] memory = "1gb"`),而游戏服务端远超这个数 —— 不显式给就会在
    /// 加载途中被 SIGKILL(本机实测:PZ 380870 启动到 30 秒、正在 LOADING ASSETS
    /// 时进程消失,退出码 137 = 128+9)。Docker 侧不加:它没有这个默认值,
    /// 加了反而会改掉既有docker 路径的行为。
    std::vector<std::string> runArgsHead(const std::string& name,
                                         const std::string& platform,
                                         int memoryMB = 0) const
    {
        std::vector<std::string> a = { cli, "run", "--rm", "-i", "-t" };
        if (apple()) {
            // 缓存命中时也会打转圈动画糊住控制台(实测),必须关掉。
            a.push_back("--progress");
            a.push_back("none");
            if (memoryMB > 0) {
                a.push_back("-m");
                a.push_back(std::to_string(memoryMB) + "M");
            }
        }
        a.push_back("--name");
        a.push_back(name);
        const auto p = platformArgs(platform);
        a.insert(a.end(), p.begin(), p.end());
        return a;
    }

    /// 容器该给多少内存(纯函数)。Java 系服务端的 `max_memory` 是**堆**上限,
    /// 容器还要装元空间/线程栈/JVM 本地内存和一点点系统开销,所以留 1GB 余量,
    /// 并且不低于 2GB(比 1GB 默认值还小等于没配)。
    static int containerMemoryMB(int heapMB)
    {
        const int want = heapMB > 0 ? heapMB + 1024 : 0;
        return want < 2048 ? 2048 : want;
    }

    std::vector<std::string> rmForceArgs(const std::string& name) const
    {
        return apple() ? std::vector<std::string> { cli, "delete", "--force", name }
                       : std::vector<std::string> { cli, "rm", "-f", name };
    }

    /// `stop -t <秒> <名>` 两边语法一致;kill 也一致(docker kill = SIGKILL 默认,
    /// container kill 默认同为 KILL)。
    std::vector<std::string> stopArgs(const std::string& name, int seconds) const
    {
        return { cli, "stop", "-t", std::to_string(seconds), name };
    }

    std::vector<std::string> killArgs(const std::string& name) const
    {
        return { cli, "kill", name };
    }

    std::vector<std::string> logsArgs(const std::string& name) const
    {
        return { cli, "logs", name };
    }

    /// 拉镜像。apple 走 `image pull` 子命令;两边都关掉进度动画
    /// (部署进度由应用自己的任务卡呈现,不需要 CLI 再画一遍)。
    std::vector<std::string> pullArgs(const std::string& image) const
    {
        if (apple()) {
            return { cli, "image", "pull", "--progress", "none", image };
        }
        return { cli, "pull", image };
    }

    /// 构建镜像:平台参数两边同名。
    ///
    /// **不能复用 platformArgs**:那里的 apple 分支会追加 `--rosetta`,而
    /// `container build` **没有**这个选项(实测:`Error: Unknown option '--rosetta'`)——
    /// 构建器 VM 的 Rosetta 是系统级配置(`[build] rosetta = true`,默认就开),
    /// 不需要也不接受在命令行上给。所以这里只给 `--platform`。
    std::vector<std::string> buildArgs(const std::string& tag, const std::string& context,
                                       const std::string& platform) const
    {
        std::vector<std::string> a = { cli, "build" };
        if (!platform.empty()) {
            a.push_back("--platform");
            a.push_back(platform);
        }
        a.push_back("-t");
        a.push_back(tag);
        a.push_back(context);
        return a;
    }

    /// 列容器(自检确认"起过/删掉"用):docker 纯名字,apple 走 JSON。
    std::vector<std::string> listArgs() const
    {
        return apple() ? std::vector<std::string> { cli, "list", "--all", "--format", "json" }
                       : std::vector<std::string> { cli, "ps", "--all", "--format", "{{.Names}}" };
    }

    /// 就绪判据(服务/daemon 连得上吗)。docker 看 Server 段版本;apple 看表格 status。
    std::vector<std::string> readinessArgs() const
    {
        return apple() ? std::vector<std::string> { cli, "system", "status" }
                       : std::vector<std::string> { cli, "version", "--format",
                                                    "{{.Server.Version}}" };
    }

private:
    static std::string trimSlash(std::string s)
    {
        while (!s.empty() && s.back() == '/') {
            s.pop_back();
        }
        return s;
    }
};

/// Apple 侧**镜像引用的解析**(加速器前缀 + 官方镜像的 library/ 路径)。
///
/// 为什么不能"拼一个前缀就完事":加速器之间**连路径规则都不一样** ——
/// 本机实测:
///   · `docker.m.daocloud.io/ubuntu:22.04` ✓(接受省略 library/ 的官方镜像)
///   · `dockerproxy.net/ubuntu:22.04`     ✗ 404(它要求写全 `library/`)
///   · `dockerproxy.net/library/ubuntu:22.04` ✓
///   · `docker.m.daocloud.io/cm2network/steamcmd` ✗ 403(非 library 命名空间它不认)
///   · `dockerproxy.net/cm2network/steamcmd` ✓
/// 所以做法是**真的拉一次**:逐个加速器 × 逐个候选名,第一个拉得动的就是本次用的引用。
/// 已经带 registry 主机的镜像(本地构建的 `ccgsl/...`)原样返回,绝不加前缀 ——
/// 加了会变成"去加速器拉一个不存在的仓库"。
std::string resolveAppleImageRef(const ContainerCli& rt, const std::string& image,
                                 const std::vector<std::string>& mirrors, std::string& trace)
{
    if (!rt.apple() || mirrors.empty() || image.empty()) {
        return image;
    }
    if (ContainerCli::stripRegistryHost(image) != image) {
        trace += "镜像已带 registry 主机(" + image + "),不套加速器前缀";
        return image;
    }
    // 候选名:原名;官方镜像(namespace 省略)再补一个 library/ 形态。
    std::vector<std::string> names = { image };
    if (image.find('/') == std::string::npos) {
        names.push_back("library/" + image);
    }
    for (const auto& m : mirrors) {
        if (m.empty()) {
            continue;
        }
        for (const auto& n : names) {
            const std::string ref = rt.imageReference(n, m);
            const auto r = runCliCapture(rt.pullArgs(ref), 1800);
            if (r.first == 0) {
                trace += "加速器 " + m + " ✓ " + ref;
                return ref;
            }
            trace += m + "/" + n + " ✗ " + std::to_string(r.first) + " · "
                + trim(r.second.substr(0, 120)) + " | ";
        }
    }
    const std::string fallback = rt.imageReference(image, mirrors[0]);
    trace += "全部加速器都拉不动,仍用 " + fallback + " 硬试一次";
    return fallback;
}

/// 后端事实(探测结果)。抽成结构体是为了自检能离线喂构造输入:
/// 「给定这些事实 → 期望挑到哪个后端」这条断言不需要真把某个后端装/卸一遍。
struct ContainerRuntimeFacts {
    std::string dockerCli;
    bool dockerDaemonReady = false;
    std::string appleCli;
    bool appleServiceReady = false;
    int osMajor = 0;    // macOS 主版本;Apple container 需要 26+
};

/// Apple 原生 container 需要的最低 macOS 主版本。
inline constexpr int kAppleContainerMinMacOSMajor = 26;

/// **纯函数**:事实 → 挑哪个后端。规则按顺序:
///   ① 显式指定且那个后端**真的可用** → 用它(每服务器记录的后端优先,
///      否则"停止/日志"可能落到另一个后端上,容器名对不上);
///   ② 否则:**Apple 原生 container 优先**(主后端);
///   ③ Apple 不可用 → 回退 Docker/colima;
///   ④ 两个都不可用 → 仍然返回一个"该往哪修"的后端,由调用方报错
///      (绝不假装能跑)。
/// macOS < 26 时 Apple 直接判为不可用(那条系统上它根本不存在)。
ContainerCli pickContainerRuntime(const ContainerRuntimeFacts& f, const std::string& prefer)
{
    const bool appleAvailable =
        f.osMajor >= kAppleContainerMinMacOSMajor && !f.appleCli.empty() && f.appleServiceReady;
    if (prefer == "apple" && appleAvailable) {
        return ContainerCli(ContainerRuntimeKind::Apple, f.appleCli);
    }
    if (prefer == "docker" && f.dockerDaemonReady && !f.dockerCli.empty()) {
        return ContainerCli(ContainerRuntimeKind::Docker, f.dockerCli);
    }
    if (appleAvailable) {
        return ContainerCli(ContainerRuntimeKind::Apple, f.appleCli);
    }
    if (f.dockerDaemonReady && !f.dockerCli.empty()) {
        return ContainerCli(ContainerRuntimeKind::Docker, f.dockerCli);
    }
    // 都不可用:返回"应该往哪修"的那一个(Apple 装了但服务没起 → 报 Apple 的修法)。
    if (!f.appleCli.empty() && f.osMajor >= kAppleContainerMinMacOSMajor) {
        return ContainerCli(ContainerRuntimeKind::Apple, f.appleCli);
    }
    return ContainerCli(ContainerRuntimeKind::Docker, f.dockerCli);
}

/// 真机探测:把事实填出来(两个后端都真的连一次)。只读、不改机器状态。
ContainerRuntimeFacts probeContainerRuntimeFacts()
{
    ContainerRuntimeFacts f;
    f.osMajor = macOSMajorVersion();
    f.dockerCli = findContainerCli(ContainerRuntimeKind::Docker);
    if (!f.dockerCli.empty()) {
        const ContainerCli c(ContainerRuntimeKind::Docker, f.dockerCli);
        const auto r = runCliCapture(c.readinessArgs(), 20);
        f.dockerDaemonReady = r.first == 0
            && !r.second.empty();   // Server 段版本非空才算 daemon 真的连上
    }
    f.appleCli = findContainerCli(ContainerRuntimeKind::Apple);
    f.appleServiceReady = appleContainerServiceRunning(f.appleCli);
    return f;
}

/// 当前实际用的后端。每服务器显式记录的 `extra_data.container_backend` 优先 ——
/// 否则用户中途换了后端,已经在跑的容器会"停不掉、日志也读不到"(名字在另一个
/// 后端里根本不存在)。
ContainerCli resolveContainerRuntime(const json& extra)
{
    std::string prefer = jget(extra, "container_backend", std::string());
    if (prefer.empty()) {
        prefer = CCGSLConfigManager::instance().value("Other", "containerBackend", "auto");
    }
    if (prefer == "auto") {
        prefer.clear();
    }
    return pickContainerRuntime(probeContainerRuntimeFacts(), prefer);
}
#endif // !_WIN32

// extract join/leave events from the decoded output.
void updatePlayers(RunningServer& rs, const std::wstring& text)
{
    size_t pos = 0;
    while ((pos = text.find(L"logged in with entity id", pos)) != std::wstring::npos) {
        const size_t bracket = text.rfind(L"]: ", pos);
        if (bracket != std::wstring::npos) {
            const size_t nameStart = bracket + 3;
            const size_t nameEnd = text.find(L"[/", nameStart);
            if (nameEnd != std::wstring::npos && nameEnd > nameStart) {
                rs.players.insert(text.substr(nameStart, nameEnd - nameStart));
            }
        }
        pos += 1;
    }
    pos = 0;
    while ((pos = text.find(L" left the game", pos)) != std::wstring::npos) {
        const size_t bracket = text.rfind(L"]: ", pos);
        if (bracket != std::wstring::npos && pos > bracket + 3) {
            std::wstring name = text.substr(bracket + 3, pos - (bracket + 3));
            while (!name.empty() && (name.back() == L' ' || name.back() == L'\r')) {
                name.pop_back();
            }
            if (!name.empty()) {
                rs.players.erase(name);
            }
        }
        pos += 1;
    }
}

} // namespace

