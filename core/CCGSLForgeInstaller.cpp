#include "pch.h"
#include "CCGSLForgeInstaller.h"

#include "CCGSLCommon.h"
#include "CCGSLConfigManager.h"
#include "CCGSLFileUtils.h"
#include "CCGSLForgeInstallerDetail.h"
#include "CCGSLHttpDownload.h"
#include "CCGSLJsonSafe.h"
#include "CCGSLLogger.h"
#include "CCGSLVersion.h"
#include "CCGSLZipUtils.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cctype>
#include <filesystem>
#include <fstream>
#include <map>
#include <sstream>
#include <thread>
#include <vector>

#if defined(_WIN32)
#include <wincrypt.h>
#else

#include "core/CCGSLSyncHttp.h"   // [macOS] 同步 GET(libcurl 实现)
#include <fcntl.h>
#include <signal.h>
#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>
extern char** environ;
#endif  // _WIN32

namespace ccgsl {

// Forge/NeoForge 预装包结构(如 forge-1.20.1-47.4.23.zip):
//   根目录: server.jar(ForgeBootstrap 启动 jar)
//   libraries/.../<loader>-<version>/win_args.txt(启动参数)
// 该 zip 不是安装器,无需运行 --installServer;解压到服务器目录后按
// `java -Xms.. -Xmx.. @libraries/.../win_args.txt nogui` 启动。

ForgeZipInfo inspectForgePreinstalledZip(const std::string& zipPath)
{
    ForgeZipInfo info;
    const std::vector<std::string> entries = listZipEntries(zipPath);
    if (entries.empty()) {
        return info;
    }
    for (const auto& e : entries) {
        const std::string low = toLower(e);
        // 根目录服务端 jar(无子路径)。
        if (low.find('/') == std::string::npos && endsWith(low, ".jar")
            && info.serverJarEntry.empty()) {
            info.serverJarEntry = e;
            continue;
        }
        if (endsWith(low, "/win_args.txt") && startsWith(low, "libraries/")) {
            // 存在多个 win_args.txt 时优先 loader 自身的(路径含 forge)。
            if (info.winArgsEntry.empty() || low.find("forge") != std::string::npos) {
                info.winArgsEntry = e;
            }
        }
    }
    if (info.serverJarEntry.empty() || info.winArgsEntry.empty()) {
        info = ForgeZipInfo{};
        return info;
    }
    const std::string lowArgs = toLower(info.winArgsEntry);
    info.isNeoForge = lowArgs.find("neoforged") != std::string::npos;
    info.isForgePreinstalled = true;
    CCGSL_LOG_INFO("ForgeZip: 预装包识别 server=" + info.serverJarEntry
                   + " winArgs=" + info.winArgsEntry
                   + " neo=" + std::to_string(info.isNeoForge ? 1 : 0));
    return info;
}

void CCGSLForgeInstaller::finish(bool ok, const std::string &message, const json &result)
{
    CCGSL_LOG_INFO("ForgeInstaller 结束: ok=" + std::to_string(ok ? 1 : 0) + " msg=" + message);
    emitFinished(ok, message, result);
}

void CCGSLForgeInstaller::log(const std::string &msg)
{
    CCGSL_LOG_INFO("ForgeInstaller: " + msg);
    emitLog(msg);
}

bool CCGSLForgeInstaller::httpGetString(const std::string &url, std::string *out, std::string *err,
                                        int retries)
{
#if !defined(_WIN32)
    // [macOS] 与 core 其它网络调用共用同一份同步 HTTP 实现(libcurl),
    // 语义一致:成功返回 body,失败/超时给出原因并重试。
    for (int attempt = 0; attempt < retries; ++attempt) {
        if (m_cancelled) {
            if (err) *err = "用户取消";
            return false;
        }
        // syncHttpRequest 的 userAgent 参数是 wchar_t*,这里直接把宽常量传进去
        const std::string body = ccgsl::syncHttpRequest(L"GET", utf8ToWide(url), std::string(),
                                                        L"", 30, kUserAgent);
        if (!body.empty()) {
            if (out) *out = body;
            return true;
        }
        if (err) *err = "请求失败或超时";
        if (attempt < retries - 1) {
            std::this_thread::sleep_for(std::chrono::seconds(2));
        }
    }
    return false;
#else
    for (int attempt = 0; attempt < retries; ++attempt) {
        if (m_cancelled) {
            if (err) *err = "用户取消";
            return false;
        }
        try {
            winrt::Windows::Web::Http::HttpClient client;
            client.DefaultRequestHeaders().UserAgent().TryParseAdd(kUserAgent);
            winrt::Windows::Foundation::Uri uri(utf8ToWide(url));
            auto async = client.GetAsync(uri);
            if (async.wait_for(std::chrono::seconds(30))
                != winrt::Windows::Foundation::AsyncStatus::Completed) {
                async.Cancel();
                if (err) *err = "请求超时";
                if (attempt < retries - 1) {
                    std::this_thread::sleep_for(std::chrono::seconds(2));
                }
                continue;
            }
            const auto response = async.GetResults();
            if (response.IsSuccessStatusCode()) {
                auto body = response.Content().ReadAsStringAsync();
                if (body.wait_for(std::chrono::seconds(30))
                    != winrt::Windows::Foundation::AsyncStatus::Completed) {
                    body.Cancel();
                    if (err) *err = "读取超时";
                    if (attempt < retries - 1) {
                        std::this_thread::sleep_for(std::chrono::seconds(2));
                    }
                    continue;
                }
                *out = winrt::to_string(body.GetResults());
                return true;
            }
            if (err) *err = "HTTP " + std::to_string(static_cast<int>(response.StatusCode()));
        } catch (const std::exception &e) {
            if (err) *err = e.what();
        }
        if (attempt < retries - 1) {
            std::this_thread::sleep_for(std::chrono::seconds(2));
        }
    }
    return false;
#endif  // _WIN32(httpGetString)
}

bool CCGSLForgeInstaller::httpGetFile(const std::string &url, const std::string &target,
                                      const std::string &sha1, const std::string &displayName,
                                      std::string *err, int retries)
{
    // 统一实现见 core/CCGSLHttpDownload.h(与 ModpackConverter 共用)。
    ccgsl::HttpFileSpec spec;
    spec.url = url;
    spec.target = target;
    spec.sha1 = sha1;
    spec.displayName = displayName;
    spec.retries = retries;
    spec.requestTimeout = std::chrono::seconds(30);
    spec.readTimeout = std::chrono::seconds(60);
    spec.cancel = [this] { return m_cancelled.load(); };
    spec.progress = [this, displayName](int64_t received, int64_t total) {
        emitDownloadInfo(displayName, received, total);
    };
    spec.log = [this](const std::string &line) { log(line); };
    return ccgsl::httpDownloadFile(spec, err);
}

bool CCGSLForgeInstaller::downloadLibrary(const std::string &url, const std::string &target,
                                          const std::string &sha1, std::string *err)
{
    log("  Downloading library from " + url);
    // path(target).filename().string() 会先按 CP_ACP 把 UTF-8 路径转宽、再按
    // CP_ACP 窄化回文件名:中文/emoji 库文件名会抛 1113 或得到乱码名。
    return httpGetFile(url, target, sha1, fsFileNameUtf8(fsPath(target)), err);
}

std::string CCGSLForgeInstaller::mirrorUrl(const std::string &url) const
{
    if (!m_useBmclapi) {
        return url;
    }
    if (url.find("maven.neoforged.net") != std::string::npos && !m_bmclapiForNeoForge) {
        return url;
    }
    if (url.find("maven.minecraftforge.net") != std::string::npos && !m_bmclapiForForge) {
        return url;
    }
    const size_t idx = url.find('/', 8); // 越过 https://
    if (idx == std::string::npos) {
        return url;
    }
    std::string path = url.substr(idx);
    // [macOS/通用] BMCLAPI 的 maven 镜像**不含仓库段**:NeoForge 的地址是
    //   https://maven.neoforged.net/releases/net/neoforged/...
    // 直接拼会得到 .../maven/releases/net/neoforged/... → 404(实测),
    // 去掉 /releases/ 或 /snapshots/ 后 .../maven/net/neoforged/... → 200(实测)。
    // 这就是"NeoForge 依赖库下载失败"的真正原因(源站 maven.neoforged.net 在本机
    // 完全不通,只能靠镜像)。
    for (const char *seg : { "/releases/", "/snapshots/" }) {
        const size_t segLen = std::strlen(seg);
        if (path.rfind(seg, 0) == 0) {
            path = "/" + path.substr(segLen);
            break;
        }
    }
    return std::string(kBmclapiRoot) + "/maven" + path;
}

bool CCGSLForgeInstaller::downloadVanilla(const std::string &mcVersion, const std::string &target,
                                          std::string *err)
{
    std::string sha1;
    if (m_useBmclapi) {
        std::string info;
        std::string infoErr;
        const std::string infoUrl = std::string(kBmclapiRoot) + "/version/" + mcVersion + "/json";
        if (httpGetString(infoUrl, &info, &infoErr)) {
            try {
                const json obj = json::parse(info);
                const json server = jsonObject(jsonObject(obj, "downloads"), "server");
                sha1 = jsonString(server, "sha1");
            } catch (...) {
            }
        } else {
            log("  BMCLAPI version info failed: " + infoErr);
        }
        const std::string dlUrl = std::string(kBmclapiRoot) + "/version/" + mcVersion + "/server";
        if (httpGetFile(dlUrl, target, sha1, fsFileNameUtf8(fsPath(target)), err)) {
            return true;
        }
        log("  BMCLAPI server jar failed: " + (err ? *err : std::string())
            + "; falling back to Mojang...");
        std::error_code ec;
        std::filesystem::remove(fsPath(target), ec);
    }

    // 回退官方源: version manifest → version json → downloads.server
    std::string manifest;
    if (!httpGetString(std::string(kMojangManifest), &manifest, err)) {
        return false;
    }
    std::string versionUrl;
    try {
        const json obj = json::parse(manifest);
        const json versions = jsonArray(obj, "versions");
        for (const auto &v : versions) {
            if (v.is_object() && jsonString(v, "id") == mcVersion) {
                versionUrl = jsonString(v, "url");
                break;
            }
        }
    } catch (...) {
    }
    if (versionUrl.empty()) {
        if (err) *err = "版本清单中找不到 " + mcVersion;
        return false;
    }
    std::string vjson;
    if (!httpGetString(versionUrl, &vjson, err)) {
        return false;
    }
    std::string url;
    try {
        const json obj = json::parse(vjson);
        const json server = jsonObject(jsonObject(obj, "downloads"), "server");
        url = jsonString(server, "url");
        sha1 = jsonString(server, "sha1");
    } catch (...) {
    }
    if (url.empty()) {
        if (err) *err = "服务端下载地址缺失";
        return false;
    }
    return httpGetFile(url, target, sha1, fsFileNameUtf8(fsPath(target)), err);
}

int CCGSLForgeInstaller::runJava(const std::vector<std::string> &args, bool streamLog)
{
#if !defined(_WIN32)
    // [macOS] posix_spawn + 管道。语义与 Windows 分支一致:
    //   · 在工作目录 m_target 下运行
    //   · 实时把子进程输出按行喂给日志回调
    //   · 可取消(SIGTERM → 3 秒后 SIGKILL)
    //   · 无法启动返回 -999(调用方据此区分"环境问题"与"安装失败")
    std::string javaPath = m_java.empty() ? std::string("java") : m_java;

    std::vector<std::string> argvStore;
    argvStore.push_back(javaPath);
    for (const auto &a : args) {
        argvStore.push_back(a);
    }
    std::vector<char *> argv;
    for (auto &s : argvStore) {
        argv.push_back(const_cast<char *>(s.c_str()));
    }
    argv.push_back(nullptr);

    int pipeFd[2] = { -1, -1 };
    if (::pipe(pipeFd) != 0) {
        return -999;
    }

    posix_spawn_file_actions_t actions;
    posix_spawn_file_actions_init(&actions);
    posix_spawn_file_actions_adddup2(&actions, pipeFd[1], STDOUT_FILENO);
    posix_spawn_file_actions_adddup2(&actions, pipeFd[1], STDERR_FILENO);
    posix_spawn_file_actions_addclose(&actions, pipeFd[0]);
    posix_spawn_file_actions_addclose(&actions, pipeFd[1]);

    // [macOS] 必须在**目标目录**里跑安装器:Forge/NeoForge 的 --installServer 是把
    // libraries/、run.sh、user_jvm_args.txt 装到"当前目录"的。原来这里没有 chdir,
    // 安装器就装到了应用的工作目录(数据根)里 —— 结果服务器目录空空如也,
    // 报"找不到启动参数文件",而数据根里多出一堆 libraries/run.sh/installer.log(实测)。
    // macOS 10.15+ 支持 posix_spawn_file_actions_addchdir_np。
    if (!m_target.empty()) {
        if (posix_spawn_file_actions_addchdir_np(&actions, m_target.c_str()) != 0) {
            CCGSL_LOG_WARNING("ForgeInstaller: 切换工作目录失败,将在继承目录下运行: " + m_target);
        }
    }

    pid_t pid = 0;
    const int rc = posix_spawn(&pid, javaPath.c_str(), &actions, nullptr, argv.data(), environ);
    posix_spawn_file_actions_destroy(&actions);
    ::close(pipeFd[1]);
    if (rc != 0) {
        ::close(pipeFd[0]);
        CCGSL_LOG_ERROR("ForgeInstaller: posix_spawn 失败 rc=" + std::to_string(rc)
                        + " java=" + javaPath + " cwd=" + m_target);
        return -999;
    }

    // 非阻塞读:边读边等,避免子进程输出把管道写满而卡死
    const int flags = ::fcntl(pipeFd[0], F_GETFL, 0);
    ::fcntl(pipeFd[0], F_SETFL, flags | O_NONBLOCK);

    std::string pending;
    char buffer[4096];
    int exitCode = 0;
    bool reaped = false;
    for (;;) {
        if (m_cancelled && !reaped) {
            ::kill(pid, SIGTERM);
            std::this_thread::sleep_for(std::chrono::seconds(3));
            ::kill(pid, SIGKILL);
        }
        const ssize_t n = ::read(pipeFd[0], buffer, sizeof(buffer));
        if (n > 0) {
            pending.append(buffer, static_cast<size_t>(n));
            size_t idx = 0;
            while ((idx = pending.find('\n')) != std::string::npos) {
                const std::string line = trim(pending.substr(0, idx));
                pending.erase(0, idx + 1);
                if (streamLog && !line.empty()) {
                    log(line);
                }
            }
        }
        int status = 0;
        const pid_t done = ::waitpid(pid, &status, WNOHANG);
        if (done == pid) {
            reaped = true;
            exitCode = WIFEXITED(status) ? WEXITSTATUS(status)
                                         : (WIFSIGNALED(status) ? 128 + WTERMSIG(status) : -1);
            // 把管道里剩下的读完
            for (;;) {
                const ssize_t m = ::read(pipeFd[0], buffer, sizeof(buffer));
                if (m <= 0) {
                    break;
                }
                pending.append(buffer, static_cast<size_t>(m));
            }
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
    ::close(pipeFd[0]);
    if (!pending.empty()) {
        const std::string line = trim(pending);
        if (streamLog && !line.empty()) {
            log(line);
        }
    }
    return m_cancelled ? -1 : exitCode;
}
#else
{
    std::string javaPath = m_java;
    if (javaPath.empty()) {
        javaPath = "java";
    }

    std::vector<std::wstring> command;
    command.push_back(utf8ToWide(javaPath));
    for (const auto &a : args) {
        command.push_back(utf8ToWide(a));
    }
    const std::wstring cmdline = buildWindowsCmdline(command);
    const std::wstring cwd = utf8ToWide(m_target);

    SECURITY_ATTRIBUTES sa{};
    sa.nLength = sizeof(sa);
    sa.bInheritHandle = TRUE;
    HANDLE readPipe = INVALID_HANDLE_VALUE;
    HANDLE writePipe = INVALID_HANDLE_VALUE;
    if (!CreatePipe(&readPipe, &writePipe, &sa, 0)) {
        return -999; // 无法启动(受限环境或 Java 无效)
    }
    SetHandleInformation(readPipe, HANDLE_FLAG_INHERIT, 0);

    STARTUPINFOW si{};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdError = writePipe;
    si.hStdOutput = writePipe;
    PROCESS_INFORMATION pi{};
    std::wstring cmdMutable = cmdline;
    const bool started = CreateProcessW(nullptr, cmdMutable.data(), nullptr, nullptr, TRUE,
                                        CREATE_NO_WINDOW, nullptr, cwd.c_str(), &si, &pi) != FALSE;
    CloseHandle(writePipe);
    if (!started) {
        CloseHandle(readPipe);
        CCGSL_LOG_ERROR("ForgeInstaller: CreateProcessW 失败 err="
                        + std::to_string(GetLastError()) + " cmd=" + wideToUtf8(cmdline)
                        + " cwd=" + wideToUtf8(cwd));
        return -999; // 无法启动(受限环境或 Java 无效)
    }

    std::string pending;
    char buffer[4096];
    int exitCode = 0;
    for (;;) {
        DWORD code = 0;
        GetExitCodeProcess(pi.hProcess, &code);
        if (code != STILL_ACTIVE) {
            exitCode = static_cast<int>(code);
            break;
        }
        DWORD available = 0;
        if (PeekNamedPipe(readPipe, nullptr, 0, nullptr, &available, nullptr) && available > 0) {
            DWORD read = 0;
            if (ReadFile(readPipe, buffer, std::min(available, static_cast<DWORD>(sizeof(buffer))), &read, nullptr)) {
                pending.append(buffer, read);
                size_t idx = 0;
                while ((idx = pending.find('\n')) != std::string::npos) {
                    const std::string line = trim(pending.substr(0, idx));
                    pending.erase(0, idx + 1);
                    if (streamLog && !line.empty()) {
                        log(line);
                    }
                }
            }
        }
        if (m_cancelled) {
            TerminateProcess(pi.hProcess, 1);
            WaitForSingleObject(pi.hProcess, 5000);
            CloseHandle(readPipe);
            CloseHandle(pi.hThread);
            CloseHandle(pi.hProcess);
            return -1;
        }
        Sleep(100);
    }
    for (;;) {
        DWORD available = 0;
        if (!PeekNamedPipe(readPipe, nullptr, 0, nullptr, &available, nullptr) || available == 0) {
            break;
        }
        DWORD read = 0;
        if (!ReadFile(readPipe, buffer, std::min(available, static_cast<DWORD>(sizeof(buffer))), &read, nullptr)
            || read == 0) {
            break;
        }
        pending.append(buffer, read);
    }
    if (!pending.empty()) {
        const std::string line = trim(pending);
        if (streamLog && !line.empty()) {
            log(line);
        }
    }
    CloseHandle(readPipe);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return exitCode;
}

#endif  // _WIN32(runJava)

void CCGSLForgeInstaller::runWorker()
{
    const FailFn fail = [this](const std::string &msg) {
        log(msg);
        finish(false, msg);
    };

    if (m_cancelled) {
        finish(false, "用户取消");
        return;
    }

    json profile;
    bool isNeoForge = false;
    std::string mcVersion;
    std::string forgeVersion;
    if (!readProfile(profile, fail)
        || !identifyFlavor(profile, isNeoForge, mcVersion, forgeVersion, fail)) {
        return;
    }

    const int plan = planForFlavor(isNeoForge, mcVersion);
    if (plan < 0) {
        fail("不支持的自动安装版本: " + std::string(isNeoForge ? "NeoForge" : "Forge")
             + " " + mcVersion);
        return;
    }

    std::error_code ec;
    std::filesystem::create_directories(fsPath(m_target), ec);
    const std::string typeName = isNeoForge ? "NeoForge" : "Forge";
    log(typeName + " 安装: MC " + mcVersion + ", " + typeName + " " + forgeVersion);

    if (plan == 0) {
        // PlanA: 经典安装器(Forge 1.8–1.16)
        runPlanAClassic(profile, mcVersion, forgeVersion, fail);
        return;
    }

    // PlanB: 预下载 + 离线安装(Forge 1.17+ / NeoForge 1.20+)
    std::string mainArtFile;
    if (!extractMainJar(profile, mainArtFile, fail)) return;
    if (!prepareServerJar(profile, mcVersion, fail)) return;
    if (!downloadLibraries(profile, fail)) return;
    finishPlanB(isNeoForge, mcVersion, forgeVersion, mainArtFile, fail);
}

CCGSLForgeInstaller &CCGSLForgeInstaller::instance()
{
    static CCGSLForgeInstaller installer;
    return installer;
}

json CCGSLForgeInstaller::inspectInstaller(const std::string &path) const
{
    json result{
        {"isForge", false},
        {"isNeoForge", false},
        {"supported", false},
        {"mcVersion", ""},
        {"forgeVersion", ""},
        {"reason", ""},
    };
    if (!fileExists(path) || fileSize(path) > 30LL * 1024 * 1024) {
        // >30MB 几乎不可能是安装器(启发式)
        result["reason"] = "文件过大,不是安装器";
        return result;
    }
    std::string text = readZipEntry(path, "install_profile.json");
    if (text.empty()) {
        text = readZipEntry(path, "version.json");
    }
    if (text.empty()) {
        result["reason"] = "非 Forge/NeoForge 安装器";
        return result;
    }
    json profile = json::object();
    try {
        const json parsed = json::parse(text);
        profile = parsed.is_object() ? parsed : json::object();
    } catch (...) {
    }
    const std::string version = jsonString(profile, "version");
    const std::string versionInfoId = jsonString(jsonObject(profile, "versionInfo"), "id");
    const std::string id = jsonString(profile, "id");
    std::string mcVersion;
    std::string forgeVersion;

    if (containsCI(version, "neoforge")) {
        result["isNeoForge"] = true;
        mcVersion = jsonString(profile, "minecraft");
        forgeVersion = removeAllCI(version, "neoforge-");
    } else if (containsCI(versionInfoId, "forge") || containsCI(version, "forge")
               || containsCI(id, "forge")) {
        result["isForge"] = true;
        const std::string vId = !versionInfoId.empty()
            ? versionInfoId : (!version.empty() ? version : id);
        const size_t dash = vId.find('-');
        mcVersion = dash == std::string::npos ? vId : vId.substr(0, dash);
        forgeVersion = vId.substr(mcVersion.size());
        forgeVersion.erase(std::remove(forgeVersion.begin(), forgeVersion.end(), '-'),
                           forgeVersion.end());
    } else {
        result["reason"] = "非 Forge/NeoForge 安装器";
        return result;
    }

    result["mcVersion"] = mcVersion;
    result["forgeVersion"] = forgeVersion;
    const bool isNeoForge = result["isNeoForge"] == true;
    bool supported = false;
    std::string reason;
    if (isNeoForge) {
        supported = compareVersion(mcVersion, "1.20") >= 0;
        reason = supported ? std::string() : "NeoForge 自动安装仅支持 Minecraft 1.20+";
    } else {
        supported = compareVersion(mcVersion, "1.8") >= 0;
        reason = supported ? std::string() : "Forge 自动安装仅支持 Minecraft 1.8+";
    }
    result["supported"] = supported;
    result["reason"] = reason;
    return result;
}

void CCGSLForgeInstaller::install(const std::string &installerPath, const std::string &targetDir,
                                  const std::string &javaPath)
{
    if (m_running.exchange(true)) {
        emitLog("已有安装任务进行中");
        return;
    }
    m_cancelled = false;
    // 安装器路径必须绝对化:runJava 的子进程 CWD 是目标目录,相对路径
    // 会导致 "Error: Unable to access jarfile"。转绝对路径也必须走 UTF-8
    // (absolute(std::string).string() 两端都按 CP_ACP,中文路径直接乱码)。
    std::error_code absEc;
    m_installer = fsPathUtf8(std::filesystem::absolute(fsPath(installerPath), absEc));
    m_target = targetDir;
    m_java = javaPath;
    m_useBmclapi = CCGSLConfigManager::instance().boolValue("Download", "useBMCLAPI", true);
    m_bmclapiForForge = CCGSLConfigManager::instance().boolValue(
        "Download", "useBMCLAPIForForge", true);
    m_bmclapiForNeoForge = CCGSLConfigManager::instance().boolValue(
        "Download", "useBMCLAPIForNeoForge", true);

    std::thread([this]() {
#if defined(_WIN32)
        // winrt 的单元初始化只在 Windows 上需要;非 Windows 平台没有 winrt。
        winrt::init_apartment(winrt::apartment_type::multi_threaded);
#endif
        try {
            runWorker();
        } catch (const std::exception &e) {
            finish(false, e.what());
        } catch (...) {
            finish(false, "未知错误");
        }
        m_running = false;
    }).detach();
}

void CCGSLForgeInstaller::cancel()
{
    m_cancelled = true;
}

bool CCGSLForgeInstaller::isRunning() const
{
    return m_running;
}

} // namespace ccgsl
