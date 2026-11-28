#include "pch.h"
#include "CCGSLServerProcess.h"

#include "CCGSLCommon.h"
#include "CCGSLConfigManager.h"
#include "CCGSLConPty.h"
#include "CCGSLFileUtils.h"
#include "CCGSLForgeInstaller.h"
#include "CCGSLJavaDetector.h"
#include "CCGSLJavaLaunchEntry.h"
#include "CCGSLJsonSafe.h"
#include "CCGSLLogger.h"
#include "CCGSLRconClient.h"
#include "CCGSLResourceMonitor.h"
#include "CCGSLServerErrorHandler.h"
#include "CCGSLServerManager.h"
#include "CCGSLServerManagerUtils.h"
#include "CCGSLSteamEgg.h"

#include <ctime>
#include <filesystem>
#include <sstream>

namespace ccgsl {

#include "CCGSLServerProcessDetail.h"

namespace {

constexpr const char* kEulaRequiredMessage =
    "请先同意 Minecraft EULA（eula.txt 不存在或为 eula=false）";

bool serverEulaAccepted(const std::string& serverDir)
{
    std::istringstream file(readFile(serverDir + "/eula.txt"));
    std::string line;
    bool accepted = false;
    while (std::getline(file, line)) {
        const size_t equals = line.find('=');
        if (equals != std::string::npos && toLower(trim(line.substr(0, equals))) == "eula") {
            accepted = toLower(trim(line.substr(equals + 1))) == "true";
        }
    }
    return accepted;
}

} // namespace

std::string CCGSLServerProcess::startServer(const std::string& name)
{
    std::lock_guard<std::recursive_mutex> lock(m_mutex);
    if (m_servers.count(name)) {
        return "服务器已在运行";
    }
    const json cfgJson = CCGSLServerManager::instance().readServerConfig(name);
    if (!cfgJson.is_object() || jget(cfgJson, "name", std::string()).empty()) {
        return "服务器配置不存在";
    }
    const ServerConfig cfg = ServerConfig::fromJson(cfgJson);
    if (cfg.name.empty()) {
        return "服务器配置不存在";
    }

    if (cfg.serverType == "steam") {
        return startSteam(name, cfgJson);
    }
#if !defined(_WIN32)
    // 容器后端(第二阶段):服务端只有 Linux 版时,把整个服务端放进
    // `--platform linux/amd64` 的容器里跑(amd64 由 VZ 的 Rosetta 转译)。
    if (cfg.serverType == "docker") {
        return startDocker(name, cfgJson);
    }
#endif

    // Converted Minecraft packs launch through a script, before the Java JAR
    // path below. Apply the same gate before starting their script.
    if (jget(cfg.extraData, "requires_minecraft_eula", false)
        && !serverEulaAccepted(CCGSLServerManager::instance().serverDir(name))) {
        return kEulaRequiredMessage;
    }

    // EXE/BAT 统一开服:核心为可执行程序(.exe/.bat/.cmd)时直接经
    // ConPTY 启动,输出重定向到内置快捷终端,不弹独立终端窗口。
    const std::string lowCore = toLower(cfg.coreFileName);
#if !defined(_WIN32)
    // [macOS] 整合包转换后的服务端用 run.sh 启动(Windows 那边是 run.bat):
    // 同样按"可执行脚本"处理,走通用程序启动路径。
    if (endsWith(lowCore, ".sh")) {
        return startGenericProgram(name, cfgJson, "sh");
    }
#endif
    if (endsWith(lowCore, ".exe") || endsWith(lowCore, ".bat") || endsWith(lowCore, ".cmd")) {
        const std::string ext = endsWith(lowCore, ".bat") || endsWith(lowCore, ".cmd")
            ? "bat" : "exe";
        return startGenericProgram(name, cfgJson, ext);
    }

    // 核心与 eula 一律按服务器实际目录解析:外部控制器模式(导入/自定义
    // bat 不复制文件)的目录在用户原位置,不在 Servers/<name> 下。
    const std::string srvDir = ccgsl::wideToUtf8(std::filesystem::path(
        ccgsl::utf8ToWide(ccgsl::CCGSLServerManager::instance().serverDir(name))).lexically_normal().wstring());
    const std::string corePath = srvDir + "/" + cfg.coreFileName;
    if (!fileExists(corePath)) {
        return "服务器核心文件不存在";
    }
    if (!fileExists(cfg.javaPath)) {
        return "Java 不存在";
    }
    // runtime EULA gate (eula.txt must say true).
    if (!serverEulaAccepted(srvDir)) {
        return kEulaRequiredMessage;
    }
    const std::string cwd = srvDir;

    // Command line:
    //   forge/neoforge: java -Xms.. -Xmx.. [jvm args] nogui
    //                   (startup args come from @libraries/.../win_args.txt in jvm args)
    //   others:         java -Xms.. -Xmx.. [jvm args] -jar <core> nogui
    const bool forgeLike = cfg.serverType == "forge" || cfg.serverType == "neoforge";
    const bool fabricLike = cfg.serverType == "fabric";
    // Guard 1: 自动安装正在进行时禁止启动(否则安装器会被当作核心启动)。
    if (CCGSLForgeInstaller::instance().isRunning()) {
        return "Forge/NeoForge 自动安装仍在进行中，请等待安装完成后再启动。";
    }
    // Guard 2: a Forge INSTALLER jar left as the core (auto-install failed or
    // is still running) would open the installer GUI instead of booting the
    // server. Detect by CONTENT (install_profile.json inside the jar) — the
    // file name alone is not reliable. (Fabric 安装器核心走 fabric 分支,
    // 不含 install_profile.json,不会被误判。)
    {
        const json forgeInfo = CCGSLForgeInstaller::instance().inspectInstaller(corePath);
        if (forgeInfo.is_object()
            && (jget(forgeInfo, "isForge", false) || jget(forgeInfo, "isNeoForge", false))) {
            return "该核心是 Forge/NeoForge 安装器，自动安装未完成或失败。\n"
                   "请删除服务器后重新导入安装器核心，并等待「Forge 自动安装」完成。";
        }
    }
    std::vector<std::wstring> command;
    command.push_back(utf8ToWide(cfg.javaPath));
    // Forge/NeoForge 安装器生成的 win_args 可能包含实验性 JVM 参数
    // (如 UseCompactObjectHeaders),须先解锁,否则 JVM 直接启动失败。
    if (forgeLike) {
        command.push_back(L"-XX:+UnlockExperimentalVMOptions");
    }
    command.push_back(L"-Xms" + std::to_wstring(cfg.minMemory) + utf8ToWide(cfg.memoryUnit));
    command.push_back(L"-Xmx" + std::to_wstring(cfg.maxMemory) + utf8ToWide(cfg.memoryUnit));
    for (const auto& arg : cfg.jvmArgs) {
        command.push_back(utf8ToWide(arg));
    }
    if (fabricLike) {
        // Fabric 服务端经安装器 jar 内的 ServerLauncher 启动:
        //   java -Xms.. -Xmx.. -jar fabric-installer.jar server nogui
        command.push_back(L"-jar");
        command.push_back(utf8ToWide(cfg.coreFileName));
        command.push_back(L"server");
        command.push_back(L"nogui");
    } else {
        for (const auto& arg : javaCoreEntryArguments(forgeLike, cfg.jvmArgs, cfg.coreFileName, true)) {
            command.push_back(utf8ToWide(arg));
        }
    }

    RunningServer rs;
    rs.name = name;
    rs.minecraftJava = true;
    rs.outputEncoding = cfg.outputDecoding.empty() ? "utf-8" : cfg.outputDecoding;
    rs.errorHandler = std::make_unique<CCGSLServerErrorHandler>();
    // 「关闭命令」快照(服务器设置页可改;空 = 未配置,停服时按默认 stop)。
    rs.stopCommand = trim(jget(jget(cfgJson, "extra_data", json::object()),
                               serverManagerDetail::kStopCommandKey, std::string()));

    std::string err;
    auto conpty = startConpty(command, cwd, err);
    if (!conpty) {
        return "启动失败：" + err;
    }
    rs.conpty = std::move(conpty);
    m_servers.emplace(name, std::move(rs));
    stampFirstStart(name, cfgJson);
    // 资源监控挂载:进程生命周期内持续采样(详情页/监控页共享中心历史)。
    if (const auto it = m_servers.find(name); it != m_servers.end() && it->second.conpty) {
        CCGSLResourceMonitor::instance().attach(name, it->second.conpty->pid());
    }
    CCGSL_LOG_INFO("服务器已启动: " + name);
    emitState(name, true);
    // 记录最近启动的服务器(设置页「自动运行上次服务器」依赖)。
    ccgsl::CCGSLConfigManager::instance().setString("Other", "lastServer", name);
    return std::string();
}

std::string CCGSLServerProcess::startDocker(const std::string& name, const json& cfgJson)
{
    const json extra = cfgJson.contains("extra_data") && cfgJson["extra_data"].is_object()
                           ? cfgJson["extra_data"] : json::object();
    const std::string image = trim(jget(extra, "docker_image", std::string()));
    if (image.empty()) {
        return "请先配置容器镜像(docker_image)";
    }
    // 后端:Apple 原生 container 优先,不可用自动回退 Docker/colima。
    // 每服务器 extra_data.container_backend 显式记录时以它为准(见 resolveContainerRuntime)。
    const ContainerCli rt = resolveContainerRuntime(extra);
    if (!rt.valid()) {
        return std::string("未找到容器运行时命令:本机该装 ") + rt.name()
               + "(macOS 26+ 用 `brew install container`,更低版本用 `brew install colima docker`),"
                 "装好启动服务后回到本页重新检测。";
    }
    // 镜像引用:Apple 侧没有全局加速器配置,镜像名要在这里补加速器域名
    // (Docker Hub 直连超时);Docker 侧照写。
    //
    // **要按顺序试多个加速器**:不同加速器覆盖的命名空间不一样 —— 本机实测
    // docker.m.daocloud.io 拉 library/alpine 正常、拉 cm2network/steamcmd 直接 403,
    // 而 dockerproxy.net 拉得下来。所以先挑一个真能拉的前缀,再拿它去 run。
    std::vector<std::string> mirrors;
    if (extra.contains("docker_mirrors") && extra["docker_mirrors"].is_array()) {
        for (const auto& m : extra["docker_mirrors"]) {
            if (m.is_string() && !trim(m.get<std::string>()).empty()) {
                mirrors.push_back(trim(m.get<std::string>()));
            }
        }
    }
    const std::string singleMirror = trim(jget(extra, "docker_mirror", std::string()));
    if (mirrors.empty() && !singleMirror.empty()) {
        mirrors.push_back(singleMirror);
    }
    std::string mirrorHost = singleMirror;
    std::string mirrorTrace;
    std::string imageRef;
    if (rt.apple() && !mirrors.empty()) {
        // 真的拉一次,挑一个拉得动的引用(不同加速器的命名空间/路径规则不一样)
        imageRef = resolveAppleImageRef(rt, image, mirrors, mirrorTrace);
        CCGSL_LOG_INFO("Apple 镜像引用解析: " + mirrorTrace);
    } else {
        imageRef = rt.imageReference(image, mirrorHost);
        mirrorTrace = "docker 侧加速器在 daemon 上,镜像名照写";
    }
    const std::string srvDir = ccgsl::wideToUtf8(std::filesystem::path(
        ccgsl::utf8ToWide(CCGSLServerManager::instance().serverDir(name))).lexically_normal().wstring());
    if (!fileExists(srvDir)) {
        return "服务器目录不存在，请重新创建";
    }
    const std::string platform = trim(jget(extra, "docker_platform", std::string("linux/amd64")));
    const std::string container = trim(jget(extra, "docker_container",
                                            std::string("ccgsl-") + sanitizeContainerName(name)));

    // 上一次异常退出可能留下同名容器(docker run --name 会直接报冲突)。
    // 启动前先清掉:失败(不存在)是正常情况,忽略。
    if (const auto stale = runCliCapture(rt.rmForceArgs(container), 60); stale.first != 0) {
        CCGSL_LOG_INFO("容器残留清理(可忽略): " + container + " · " + trim(stale.second));
    }

    // ---- 拼起容器的命令 ----
    // 顺序不能变:run [OPTIONS] IMAGE [COMMAND] [ARG...];
    // 除了 --progress none(apple)与 --rosetta(apple 的 amd64 开关),
    // 两个后端的 argv 逐字相同 —— 差异全在 ContainerCli 里。
    // 容器内存:Apple 侧默认只有 1GB,必须显式给(否则游戏服务端加载途中被 SIGKILL)。
    const int heapMB = static_cast<int>(jget(cfgJson, "max_memory", 0LL));
    const std::string memUnit = toLower(trim(jget(cfgJson, "memory_unit", std::string("M"))));
    const int heapMBnormalized = memUnit == "g" ? heapMB * 1024 : heapMB;
    const int containerMB = ContainerCli::containerMemoryMB(heapMBnormalized);
    const auto argv = rt.runArgsHead(container, platform, containerMB);
    std::vector<std::wstring> command;
    command.reserve(argv.size() + 16);
    for (const auto& a : argv) {
        command.push_back(utf8ToWide(a));
    }
    // 挂载:宿主 Servers/<名> ↔ 容器内路径。用 bind mount 而不是 named volume ——
    // 服务器窗口的「文件」页、配置页、模组页都是直接读写宿主 Servers/<名>,
    // named volume 会让这些既有功能全部失效(数据在 VM 里,宿主看不见)。
    // (Apple 侧实测还能挂 $HOME 之外的目录 —— 这点比 colima 强,colima 只共享 $HOME。)
    // 容器内的数据目录:args 里的 {DIR} 要用它 —— 参数是**容器内**命令行,
    // 写宿主路径会被当成容器内路径,直接 "no such file or directory"
    // (实测:pzdocker 第一次跑就撞上这个)。
    std::string containerMount = "/data";
    bool mountSeen = false;
    if (extra.contains("docker_mount") && extra["docker_mount"].is_array()) {
        for (const auto& m : extra["docker_mount"]) {
            std::string host;
            std::string cont;
            if (m.is_object()) {
                host = jget(m, "host", std::string());
                cont = jget(m, "container", std::string());
            } else if (m.is_string()) {
                // "宿主:容器" 简写
                const std::string s = m.get<std::string>();
                const size_t colon = s.find(':');
                if (colon != std::string::npos) {
                    host = s.substr(0, colon);
                    cont = s.substr(colon + 1);
                }
            }
            if (host.empty() || cont.empty()) {
                continue;
            }
            const size_t pos = host.find("{DIR}");
            if (pos != std::string::npos) {
                host = host.substr(0, pos) + srvDir + host.substr(pos + 5);
            }
            command.push_back(L"-v");
            command.push_back(utf8ToWide(host + ":" + cont));
            if (!mountSeen) {
                containerMount = cont;
                mountSeen = true;
            }
        }
    }
    // 端口映射:字符串数组,形如 "28015:28015/udp"(两个后端同语法,含 UDP)。
    int primaryPort = 0;
    std::string primaryProto = "UDP";
    if (extra.contains("docker_ports") && extra["docker_ports"].is_array()) {
        for (const auto& p : extra["docker_ports"]) {
            if (!p.is_string()) {
                continue;
            }
            const std::string spec = trim(p.get<std::string>());
            if (spec.empty()) {
                continue;
            }
            command.push_back(L"-p");
            command.push_back(utf8ToWide(spec));
            if (primaryPort == 0) {
                const size_t colon = spec.find(':');
                const std::string hostPart = colon == std::string::npos ? spec : spec.substr(0, colon);
                primaryPort = std::atoi(hostPart.c_str());
                primaryProto = toLower(spec).find("/tcp") != std::string::npos ? "TCP" : "UDP";
            }
        }
    }
    if (extra.contains("docker_env") && extra["docker_env"].is_array()) {
        for (const auto& e : extra["docker_env"]) {
            if (e.is_string()) {
                command.push_back(L"-e");
                command.push_back(utf8ToWide(e.get<std::string>()));
            }
        }
    }
    // 容器内工作目录:默认就是数据挂载点。**必须显式给** —— startConpty 传下去的
    // cwd 是宿主服务器目录,那个路径在容器里不存在,容器会退到镜像的 WORKDIR,
    // 于是配方里 `-classpath java/:java/projectzomboid.jar` 这类相对路径全部落空
    // (实测:java.lang.ClassNotFoundException: zombie.network.GameServer)。
    const std::string workdir = trim(jget(extra, "docker_workdir", containerMount));
    if (!workdir.empty()) {
        command.push_back(L"-w");
        command.push_back(utf8ToWide(workdir));
    }
    command.push_back(utf8ToWide(imageRef));

    std::vector<std::string> argList;
    if (extra.contains("args") && extra["args"].is_array()) {
        for (const auto& v : extra["args"]) {
            if (v.is_string()) {
                argList.push_back(v.get<std::string>());
            }
        }
    }
    for (auto& a : argList) {
        // 参数里的占位符(三者语义不同,别混):
        //   {DIR}      → **容器内**的数据目录(= 第一个 docker_mount 的容器侧路径)
        //   {HOSTDIR}  → 宿主的服务器目录
        //   {SERVER}   → 服务器名
        // 规则是"参数属于容器":宿主路径在容器里根本不存在,写错了 docker 会在
        // 启动瞬间报 exec: no such file or directory。
        auto replaceAll = [](std::string& hay, const std::string& needle, const std::string& repl) {
            if (needle.empty()) {
                return;
            }
            size_t pos = 0;
            while ((pos = hay.find(needle, pos)) != std::string::npos) {
                hay.replace(pos, needle.size(), repl);
                pos += repl.size(); // 跳过替换结果,避免 value 含 token 时死循环
            }
        };
        // 先换 {HOSTDIR}:它含有 "DIR" 字样,顺序反了会被 {DIR} 吃进一半。
        replaceAll(a, "{HOSTDIR}", srvDir);
        replaceAll(a, "{DIR}", containerMount);
        replaceAll(a, "{SERVER}", name);
        command.push_back(utf8ToWide(a));
    }
    CCGSL_LOG_INFO(std::string("startDocker: name=") + name + " backend=" + rt.name()
                   + " cli=" + rt.cli + " image=" + imageRef + (mirrorHost.empty() ? "" :
                       (" (原始镜像 " + image + ",加速器 " + mirrorHost + ")"))
                   + " container=" + container + " platform=" + platform);

    RunningServer rs;
    rs.name = name;
    rs.outputEncoding = jget(cfgJson, "output_decoding", std::string("utf-8"));
    rs.errorHandler = std::make_unique<CCGSLServerErrorHandler>();
    rs.docker = true;
    rs.containerName = container;
    // 记住**是哪个后端起的这个容器**:停止/日志必须走同一个后端,
    // 否则用户中途换后端后,stop 会打在另一个后端上(那里没有这个容器),
    // 表现为"停止没反应、端口没释放"的假成功。
    rs.containerCli = rt.cli;
    rs.containerApple = rt.apple();
    if (extra.contains("stop_commands") && extra["stop_commands"].is_array()) {
        for (const auto& v : extra["stop_commands"]) {
            if (v.is_string()) {
                rs.stopCommands.push_back(v.get<std::string>());
            }
        }
    }
    rs.stopMethod = jget(extra, "stop_method", std::string("docker_stop"));
    rs.stopCommand = trim(jget(extra, serverManagerDetail::kStopCommandKey, std::string()));
    rs.startupDone = extra.contains("startup_done") ? extra["startup_done"] : json();
    rs.appid = jget(extra, "appid", std::string());
    rs.steamReadyLogged = false;
    (void)primaryPort;
    (void)primaryProto;

    std::string err;
    auto conpty = startConpty(command, srvDir, err);
    if (!conpty) {
        return "启动失败：" + err;
    }
    rs.conpty = std::move(conpty);
    m_servers.emplace(name, std::move(rs));
    stampFirstStart(name, cfgJson);
    if (const auto it = m_servers.find(name); it != m_servers.end() && it->second.conpty) {
        CCGSLResourceMonitor::instance().attach(name, it->second.conpty->pid());
    }
    emitState(name, true);
    ccgsl::CCGSLConfigManager::instance().setString("Other", "lastServer", name);
    return std::string();
}

std::string CCGSLServerProcess::startSteam(const std::string& name, const json& cfgJson)
{
    std::string program = trim(jget(cfgJson, "core_file_name", std::string()));
    if (program.empty()) {
        return "请先配置可执行文件路径";
    }
    const std::string cwd = ccgsl::wideToUtf8(std::filesystem::path(
        ccgsl::utf8ToWide(ccgsl::CCGSLServerManager::instance().serverDir(name))).lexically_normal().wstring());
    if (!fileExists(cwd)) {
        return "服务器目录不存在，请重新部署";
    }
    // CreateProcess 对相对程序名的解析基于父进程目录而非 lpCurrentDirectory,
    // 导致 WinError 2「找不到文件」——先解析为绝对路径再启动。
    // 路径构造必须走宽字符(中文服务器名经窄字符串直转 path 会按 ANSI 码页
    // 解码产生乱码)。
    {
        std::filesystem::path progPath(ccgsl::utf8ToWide(program));
        if (progPath.is_relative()) {
            progPath = std::filesystem::path(ccgsl::utf8ToWide(cwd)) / progPath;
        }
        program = ccgsl::wideToUtf8(progPath.lexically_normal().wstring());
    }
    CCGSL_LOG_INFO("startSteam: name=" + name + " cwd=" + cwd + " program=" + program);

    const json extra = cfgJson.contains("extra_data") && cfgJson["extra_data"].is_object()
                           ? cfgJson["extra_data"] : json::object();
    json rcon = extra.contains("rcon") && extra["rcon"].is_object() ? extra["rcon"] : json::object();
    if (rcon.empty()) {
        // 兼容旧版已部署服务器:按 AppID 回填游戏专属 RCON 信息(如帕鲁),
        // 并写回配置,使概览页端口卡与重启后的启动保持一致。
        rcon = CCGSLSteamEgg::rconFallback(jget(extra, "appid", std::string()));
        if (!rcon.empty()) {
            json cfg2 = cfgJson;
            json extra2 = cfg2.contains("extra_data") && cfg2["extra_data"].is_object()
                              ? cfg2["extra_data"] : json::object();
            extra2["rcon"] = rcon;
            cfg2["extra_data"] = extra2;
            CCGSLServerManager::instance().updateServer(name, cfg2, "", false);
        }
    }

    std::vector<std::wstring> args;
    if (extra.contains("args") && extra["args"].is_array()) {
        for (const auto& v : extra["args"]) {
            if (v.is_string()) {
                args.push_back(utf8ToWide(v.get<std::string>()));
            }
        }
    }

    // #3 Unity 引擎游戏(7 日杀等)默认附加 -nographics -batchmode:
    // Server Core 无桌面环境时 Unity 服务端仍可能尝试创建图形/控制台窗口,
    // 这两个标准 Unity 参数可强制无窗口运行(设置 Steam.unityNoWindowArgs 可关)。
    {
        const std::string appid = jget(extra, "appid", std::string());
        const bool inject = CCGSLConfigManager::instance().boolValue(
            "Steam", "unityNoWindowArgs", true);
        if (inject && CCGSLSteamEgg::isUnityGame(appid)) {
            auto lowerArg = [](const std::wstring& s) {
                std::wstring out = s;
                for (auto& c : out) {
                    if (c >= L'A' && c <= L'Z') {
                        c = c - L'A' + L'a';
                    }
                }
                return out;
            };
            bool hasNoGraphics = false;
            bool hasBatch = false;
            for (const auto& a : args) {
                const std::wstring low = lowerArg(a);
                if (low.find(L"-nographics") != std::wstring::npos) {
                    hasNoGraphics = true;
                }
                if (low.find(L"-batchmode") != std::wstring::npos) {
                    hasBatch = true;
                }
            }
            if (!hasNoGraphics) {
                args.push_back(L"-nographics");
            }
            if (!hasBatch) {
                args.push_back(L"-batchmode");
            }
            if (!hasNoGraphics || !hasBatch) {
                emitOutput(name, L"[CCGSL | 提示]: Unity 游戏服务端已自动附加 -nographics -batchmode"
                                 L"(防独立窗口;配置文件 Steam.unityNoWindowArgs=false 可关闭)。\n");
            }
        }
    }

    // Ensure game RCON is ready before launch (write config file back if needed).
    const std::string rconConfigFile = jget(rcon, "config_file", std::string());
    if (!rconConfigFile.empty()) {
        const std::string rconHost = jget(rcon, "host", std::string("127.0.0.1"));
        const int rconPort = jget(rcon, "default_port", 25575);
        const auto resolved = CCGSLRconClient::ensurePalworldRcon(
            cwd, rconConfigFile, rconHost, rconPort > 0 ? rconPort : 25575);
        if (resolved.size() == 3) {
            emitOutput(name, L"[CCGSL | 提示]: 已启用游戏 RCON (" + utf8ToWide(resolved[0]) + L":"
                              + utf8ToWide(resolved[1]) + L")，密码见 " + utf8ToWide(rconConfigFile) + L"。\n");
        } else {
            CCGSL_LOG_WARNING("Steam 服务器 " + name + " 无法自动启用 RCON，命令可能无法送达。");
        }
    }

    // Command line: .bat/.cmd via cmd.exe; otherwise direct.
    std::vector<std::wstring> command;
    const std::string lowProgram = toLower(program);
    if (endsWith(lowProgram, ".bat") || endsWith(lowProgram, ".cmd")) {
        command.push_back(L"cmd.exe");
        command.push_back(L"/c");
        command.push_back(utf8ToWide(program));
    } else {
        command.push_back(utf8ToWide(program));
    }
    for (const auto& a : args) {
        command.push_back(a);
    }

    RunningServer rs;
    rs.name = name;
    rs.outputEncoding = "utf-8";
    rs.errorHandler = std::make_unique<CCGSLServerErrorHandler>();
    rs.steam = true;
    if (extra.contains("stop_commands") && extra["stop_commands"].is_array()) {
        for (const auto& v : extra["stop_commands"]) {
            if (v.is_string()) {
                rs.stopCommands.push_back(v.get<std::string>());
            }
        }
    }
    rs.stopMethod = jget(extra, "stop_method", std::string("stdin"));
    rs.stopCommand = trim(jget(extra, serverManagerDetail::kStopCommandKey, std::string()));
    rs.startupDone = extra.contains("startup_done") ? extra["startup_done"] : json();
    rs.rconHost = jget(rcon, "host", std::string("127.0.0.1"));
    const int port = jget(rcon, "default_port", 0);
    rs.rconPort = port > 0 ? port : 25575;
    rs.rconConfigFile = rconConfigFile;
    rs.appid = jget(extra, "appid", std::string());
    rs.steamReadyLogged = false;

    std::string err;
    auto conpty = startConpty(command, cwd, err);
    if (!conpty) {
        return "启动失败：" + err;
    }
    rs.conpty = std::move(conpty);
    m_servers.emplace(name, std::move(rs));
    stampFirstStart(name, cfgJson);
    // 资源监控挂载:进程生命周期内持续采样(详情页/监控页共享中心历史)。
    if (const auto it = m_servers.find(name); it != m_servers.end() && it->second.conpty) {
        CCGSLResourceMonitor::instance().attach(name, it->second.conpty->pid());
    }
    emitState(name, true);
    // 记录最近启动的服务器(设置页「自动运行上次服务器」依赖)。
    ccgsl::CCGSLConfigManager::instance().setString("Other", "lastServer", name);
    return std::string();
}

std::string CCGSLServerProcess::startGenericProgram(const std::string& name, const json& cfgJson,
                                                    const std::string& ext)
{
    std::string program = trim(jget(cfgJson, "core_file_name", std::string()));
    if (program.empty()) {
        return "请先配置可执行文件路径";
    }
    const std::string cwd = ccgsl::wideToUtf8(std::filesystem::path(
        ccgsl::utf8ToWide(ccgsl::CCGSLServerManager::instance().serverDir(name))).lexically_normal().wstring());
    if (!fileExists(cwd)) {
        return "服务器目录不存在，请重新创建";
    }
    // 同 startSteam:相对程序名必须解析为绝对路径(WinError 2 根因);
    // 宽字符路径构造避免中文服务器名被 ANSI 码页破坏。
    if (ext != "bat") {
        std::filesystem::path progPath(ccgsl::utf8ToWide(program));
        if (progPath.is_relative()) {
            progPath = std::filesystem::path(ccgsl::utf8ToWide(cwd)) / progPath;
        }
        program = ccgsl::wideToUtf8(progPath.lexically_normal().wstring());
    }
    CCGSL_LOG_INFO("startGenericProgram: name=" + name + " cwd=" + cwd + " program=" + program);

    // Command line: .bat/.cmd via cmd.exe; otherwise direct.
    std::vector<std::wstring> command;
    if (ext == "bat") {
        command.push_back(L"cmd.exe");
        command.push_back(L"/c");
        command.push_back(utf8ToWide(program));
#if !defined(_WIN32)
    } else if (ext == "sh") {
        // [macOS] run.sh:先补可执行位(整合包解出来的脚本默认没有),再用 /bin/sh 执行。
        // 脚本内部引用相对路径,所以必须在服务器目录(cwd)下运行 —— conpty 启动时
        // 已经把 cwd 设成服务器目录,这里只需给出绝对脚本路径。
        try {
            std::filesystem::permissions(ccgsl::utf8ToWide(program),
                                         std::filesystem::perms::owner_exec
                                             | std::filesystem::perms::group_exec
                                             | std::filesystem::perms::others_exec,
                                         std::filesystem::perm_options::add);
        } catch (...) {
        }
        command.push_back(L"/bin/sh");
        command.push_back(utf8ToWide(program));
#endif
    } else {
        command.push_back(utf8ToWide(program));
    }

    RunningServer rs;
    rs.name = name;
    rs.outputEncoding = jget(cfgJson, "output_decoding", std::string("utf-8"));
    rs.errorHandler = std::make_unique<CCGSLServerErrorHandler>();
    // egg 风格关闭指令适配:通用程序服务器也可在 extra_data 里声明
    // stop_commands / stop_method(stdin|ctrl_c),优雅关闭优先走这些指令。
    const json extra = cfgJson.contains("extra_data") && cfgJson["extra_data"].is_object()
                           ? cfgJson["extra_data"] : json::object();
    rs.minecraftJava = jget(extra, "mc_server", false);
    if (extra.contains("stop_commands") && extra["stop_commands"].is_array()) {
        for (const auto& v : extra["stop_commands"]) {
            if (v.is_string()) {
                rs.stopCommands.push_back(v.get<std::string>());
            }
        }
    }
    rs.stopMethod = jget(extra, "stop_method", std::string("stdin"));
    rs.stopCommand = trim(jget(extra, serverManagerDetail::kStopCommandKey, std::string()));

    // .bat 启动脚本内部通常直接调用 `java -jar …`:把检测到的 Java bin
    // 目录临时前置到 PATH(ConPTY 子进程继承),启动后恢复本进程环境。
    wchar_t oldPathBuf[32768];
    oldPathBuf[0] = 0;
    GetEnvironmentVariableW(L"PATH", oldPathBuf, 32768);
    std::wstring javaPrefix;
    if (ext == "bat") {
        for (const auto& cand : CCGSLJavaDetector::candidates()) {
            std::string dir = trim(cand);
            while (!dir.empty() && (dir.back() == '/' || dir.back() == '\\')) {
                dir.pop_back();
            }
            if (dir.empty()) {
                continue;
            }
            if (!javaPrefix.empty()) {
                javaPrefix += L";";
            }
            javaPrefix += utf8ToWide(dir) + L"/bin";
        }
        if (!javaPrefix.empty()) {
            SetEnvironmentVariableW(L"PATH", (javaPrefix + L";" + std::wstring(oldPathBuf)).c_str());
        }
    }

#if defined(__APPLE__)
    // [macOS] 与 Windows 的三点差异(实测踩到才写的,别删):
    //   1) PATH 分隔符是 ':' 而不是 ';';
    //   2) **不只是 .bat 场景**:Mohist / Forge 这类"包装 jar"启动后
    //      内部会再起一个 java 子进程,它们靠 JAVA_HOME / PATH 找 java ——
    //      不设就会报 "Unable to locate a Java Runtime" 然后整个服务端退出;
    //   3) JAVA_HOME 要指向 JDK 家目录(从配置的 java_path 去掉 /bin/java 得到)。
    {
        std::wstring prefix;
        for (const auto& cand : CCGSLJavaDetector::candidates()) {
            std::string dir = trim(cand);
            while (!dir.empty() && (dir.back() == '/' || dir.back() == '\\')) {
                dir.pop_back();
            }
            if (dir.empty()) {
                continue;
            }
            // [macOS] JavaDetector 的候选是 java **可执行文件**路径
            // (.../Contents/Home/bin/java)。PATH 里必须放它所在的目录 ——
            // 直接把文件路径塞进 PATH 等于没塞,脚本里的 `java` 会落到
            // /usr/bin/java 桩上,启动时报 "Unable to locate a Java Runtime"
            // (整合包转换出来的 run.sh 实测踩到)。目录形态也兼容。
            std::error_code ec;
            if (std::filesystem::is_regular_file(fsPath(dir), ec)) {
                const std::string parent = fsPathUtf8(std::filesystem::path(fsPath(dir)).parent_path());
                if (!parent.empty()) {
                    dir = parent;
                }
            }
            if (!prefix.empty()) {
                prefix += L":";
            }
            prefix += utf8ToWide(dir);
        }
        if (!prefix.empty()) {
            SetEnvironmentVariableW(L"PATH", (prefix + L":" + std::wstring(oldPathBuf)).c_str());
        }
        // java_path 形如 <home>/bin/java → JAVA_HOME = <home>
        // 注意:本函数(startGenericProgram)拿到的是 cfgJson,不是 ServerConfig。
        std::string jp = trim(jget(cfgJson, "java_path", std::string()));
        const std::string binJava = "/bin/java";
        if (jp.size() > binJava.size() && jp.compare(jp.size() - binJava.size(), binJava.size(), binJava) == 0) {
            const std::string home = jp.substr(0, jp.size() - binJava.size());
            SetEnvironmentVariableW(L"JAVA_HOME", utf8ToWide(home).c_str());
            CCGSL_LOG_INFO("macOS 启动环境: JAVA_HOME=" + home);
        }
    }
#endif

    std::string err;
    auto conpty = startConpty(command, cwd, err);
    if (!javaPrefix.empty()) {
        SetEnvironmentVariableW(L"PATH", oldPathBuf);
    }
    if (!conpty) {
        return "启动失败：" + err;
    }
    rs.conpty = std::move(conpty);
    m_servers.emplace(name, std::move(rs));
    stampFirstStart(name, cfgJson);
    // 资源监控挂载:进程生命周期内持续采样(详情页/监控页共享中心历史)。
    if (const auto it = m_servers.find(name); it != m_servers.end() && it->second.conpty) {
        CCGSLResourceMonitor::instance().attach(name, it->second.conpty->pid());
    }
    CCGSL_LOG_INFO("程序服务器已启动: " + name);
    emitState(name, true);
    // 记录最近启动的服务器(设置页「自动运行上次服务器」依赖)。
    ccgsl::CCGSLConfigManager::instance().setString("Other", "lastServer", name);
    return std::string();
}

std::unique_ptr<CCGSLConPty> CCGSLServerProcess::startConpty(
    const std::vector<std::wstring>& command, const std::string& cwd, std::string& err)
{
    // 统一启动:ConPTY 优先,失败自动回退 PlainPipe
    // (CCGSL_FORCE_PLAINPIPE 强制经典管道)。
    auto conpty = std::make_unique<CCGSLConPty>();
    bool started = false;
    if (CCGSLConPty::isSupported() && !envFlag("CCGSL_FORCE_PLAINPIPE")) {
        started = conpty->start(command, utf8ToWide(cwd), CCGSLConPty::Mode::ConPty);
        if (!started) {
            CCGSL_LOG_WARNING("ConPTY 启动失败,回退经典管道: " + conpty->error());
        }
    }
    if (!started) {
        started = conpty->start(command, utf8ToWide(cwd), CCGSLConPty::Mode::PlainPipe);
    }
    if (!started) {
        err = conpty->error();
        return nullptr;
    }
    return conpty;
}

} // namespace ccgsl

