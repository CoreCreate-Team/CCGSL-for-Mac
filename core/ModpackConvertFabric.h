#pragma once

// Fabric 安装进程管道轮询与超时终止/Forge 安装桥接。
// 仅在 CCGSLModpackConverter 相关 cpp 的 namespace ccgsl 内按序包含。

namespace {
// 读取管道并逐行回调(GBK → UTF-8 转换后);blocking=true 时阻塞读空。
#if defined(_WIN32)
template <size_t N>
void drainPipeLines(HANDLE readPipe, char (&buffer)[N], std::string& pending,
                    const std::function<void(const std::string&)>& logCb, bool blocking)
{
    for (;;) {
        DWORD available = 0;
        if (blocking) {
            DWORD read = 0;
            if (!ReadFile(readPipe, buffer, static_cast<DWORD>(N), &read, nullptr) || read == 0) {
                return;
            }
            pending.append(buffer, read);
        } else {
            if (!PeekNamedPipe(readPipe, nullptr, 0, nullptr, &available, nullptr)
                || available == 0) {
                return;
            }
            DWORD read = 0;
            if (!ReadFile(readPipe, buffer,
                          std::min(available, static_cast<DWORD>(N)), &read, nullptr)) {
                return;
            }
            pending.append(buffer, read);
        }
        size_t idx = 0;
        while ((idx = pending.find('\n')) != std::string::npos) {
            std::string line = pending.substr(0, idx);
            pending.erase(0, idx + 1);
            if (!line.empty() && line.back() == '\r') {
                line.pop_back();
            }
            line = trim(line);
            if (!line.empty()) {
                logCb(gbkToUtf8(line));
            }
        }
    }
}

#endif  // _WIN32

// 终止安装器进程并清理句柄(取消/超时共用)。
#if defined(_WIN32)
void terminateFabricProc(PROCESS_INFORMATION& pi, HANDLE readPipe)
{
    TerminateProcess(pi.hProcess, 1);
    WaitForSingleObject(pi.hProcess, 5000);
    if (readPipe != INVALID_HANDLE_VALUE) {
        CloseHandle(readPipe);
    }
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
}

#endif  // _WIN32

// 路径是否全 ASCII(minizip 以窄字符路径打开非 ASCII 路径会失败)。
bool isAsciiPath(const std::string& p)
{
    for (const unsigned char c : p) {
        if (c >= 0x80) {
            return false;
        }
    }
    return true;
}

// Forge/NeoForge 安装器的镜像链:BMCLAPI maven(快)→ 官方 maven(慢)。
// 直连部分网络会长期停滞,慢启动检测会放弃并回退。
std::vector<std::string> forgeInstallerUrls(const ModpackMeta& meta, bool mirror)
{
    std::vector<std::string> urls;
    if (meta.loaderType == "neoforge") {
        if (mirror) {
            urls.push_back("https://bmclapi2.bangbang93.com/maven/net/neoforged/neoforge/"
                           + meta.loaderVersion + "/neoforge-" + meta.loaderVersion
                           + "-installer.jar");
        }
        urls.push_back("https://maven.neoforged.net/releases/net/neoforged/neoforge/"
                       + meta.loaderVersion + "/neoforge-" + meta.loaderVersion
                       + "-installer.jar");
    } else {
        if (mirror) {
            urls.push_back("https://bmclapi2.bangbang93.com/maven/net/minecraftforge/forge/"
                           + meta.mcVersion + "-" + meta.loaderVersion + "/forge-"
                           + meta.mcVersion + "-" + meta.loaderVersion + "-installer.jar");
        }
        urls.push_back("https://maven.minecraftforge.net/net/minecraftforge/forge/"
                       + meta.mcVersion + "-" + meta.loaderVersion + "/forge-" + meta.mcVersion
                       + "-" + meta.loaderVersion + "-installer.jar");
    }
    return urls;
}

// 轮询安装器进程:逐行转发输出;取消/超时终止进程并返回 -1(error 已设置)。
#if defined(_WIN32)
int waitFabricProcess(PROCESS_INFORMATION& pi, HANDLE readPipe, const std::atomic<bool>& cancel,
                      std::string& pending,
                      const std::function<void(const std::string&)>& logCb, std::string& error)
{
    int exitCode = 0;
    const auto startTime = std::chrono::steady_clock::now();
    for (;;) {
        DWORD code = 0;
        GetExitCodeProcess(pi.hProcess, &code);
        if (code != STILL_ACTIVE) {
            exitCode = static_cast<int>(code);
            break;
        }
        if (cancel) {
            terminateFabricProc(pi, readPipe);
            error = "用户取消";
            return -1;
        }
        if (std::chrono::steady_clock::now() - startTime > std::chrono::minutes(12)) {
            terminateFabricProc(pi, readPipe);
            error = "Fabric 安装器执行超时(12 分钟)";
            return -1;
        }
        if (readPipe != INVALID_HANDLE_VALUE) {
            char buf[4096];
            drainPipeLines(readPipe, buf, pending, logCb, false);
        }
        Sleep(100);
    }
    return exitCode;
}

#endif  // _WIN32

bool runFabricInstallRaw(const std::string& installerPath, const std::string& workDir,
                         const std::string& javaExe, const std::string& mcVersion,
                         const std::string& loaderVersion, const std::atomic<bool>& cancel,
                         const std::function<void(const std::string&)>& logCb, std::string& error)
{
    // 路径必须绝对化:installerPath/workDir 为相对路径时,子进程 cwd 已切到
    // workDir,相对 -jar 参数会解析成双重路径("Unable to access jarfile")。
    std::error_code ec;
    // .string() 是 ANSI(CP_ACP)窄化:中文/emoji 整合包目录下会抛 1113 或
    // 得到乱码路径,随后 java -jar 直接 "Unable to access jarfile"。
    const std::string installerAbs =
        fsPathUtf8(std::filesystem::absolute(fsPath(installerPath), ec));
    const std::string workAbs =
        fsPathUtf8(std::filesystem::absolute(fsPath(workDir), ec));
    const bool mirror =
        CCGSLConfigManager::instance().boolValue("ModpackConverter", "MirrorBmclapi", true);
    const std::string cmdline =
        buildFabricCmdline(javaExe, installerAbs, mcVersion, loaderVersion, mirror);
    logCb("运行官方 Fabric 安装器: " + cmdline);
    CCGSL_LOG_INFO("runFabricInstallRaw: " + cmdline);

#if !defined(_WIN32)
    // [macOS] 用 compat 里的通用进程助手(posix_spawn + 管道 + 可取消),
    // 语义与 Windows 分支一致:按行回调日志、取消时先 SIGTERM 再 SIGKILL。
    const auto argv = ccgsl_compat::splitCommandLine(cmdline);
    const int exitCode = ccgsl_compat::platformRunProcess(
        argv, workAbs, [&logCb](const std::string& line) { logCb(line); },
        [&cancel]() { return cancel.load(); });
    if (exitCode == -999) {
        error = "Fabric 安装器启动失败(" + argv[0] + " 无法执行)";
        return false;
    }
    if (exitCode == -1) return false;
#else
    HANDLE readPipe = INVALID_HANDLE_VALUE;
    PROCESS_INFORMATION pi{};
    if (!spawnFabricProcess(cmdline, workAbs, readPipe, pi, error)) {
        return false;
    }
    std::string pending;
    char buffer[4096];
    const int exitCode = waitFabricProcess(pi, readPipe, cancel, pending, logCb, error);
    if (exitCode == -1) return false;
    // 进程已退出:排空剩余输出(含 "Unable to access jarfile" 等启动错误)。
    if (readPipe != INVALID_HANDLE_VALUE) {
        drainPipeLines(readPipe, buffer, pending, logCb, true);
        CloseHandle(readPipe);
    }
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
#endif
    if (exitCode != 0) {
        error = "Fabric 安装器退出码 " + std::to_string(exitCode);
        return false;
    }
    if (!fileExists(workDir + "/fabric-server-launch.jar")) {
        error = "Fabric 安装完成但未生成 fabric-server-launch.jar";
        return false;
    }
    return true;
}

// Forge/NeoForge 安装是异步的(单例后台线程),这里同步等待其 finished 回调。
json runForgeInstall(const std::string& installerPath, const std::string& workDir,
                     const std::string& javaExe, const std::atomic<bool>& cancel,
                     const std::function<void(const std::string&)>& logCb, std::string& error)
{
    auto& inst = CCGSLForgeInstaller::instance();
    if (inst.isRunning()) {
        error = "已有加载器安装任务进行中";
        return json::object();
    }
    std::atomic<bool> done{ false };
    std::string err;
    json result = json::object();
    inst.setLogOutputCallback(logCb);
    inst.setFinishedCallback([&](bool ok, const std::string& msg, const json& res) {
        if (!ok) {
            err = msg;
        }
        result = res.is_object() ? res : json::object();
        done = true;
    });
    inst.install(installerPath, workDir, javaExe);
    const auto t0 = std::chrono::steady_clock::now();
    while (!done.load()) {
        if (cancel) {
            inst.cancel();
        }
        if (std::chrono::steady_clock::now() - t0 > std::chrono::minutes(30)) {
            inst.cancel();
            error = "加载器安装超时(30 分钟)";
            inst.setLogOutputCallback(nullptr);
            inst.setFinishedCallback(nullptr);
            return json::object();
        }
        Sleep(100);
    }
    inst.setLogOutputCallback(nullptr);
    inst.setFinishedCallback(nullptr);
    if (cancel) {
        error = "用户取消";
        return json::object();
    }
    if (!err.empty()) {
        error = err;
        return json::object();
    }
    return result;
}

// 在 workDir/libraries 下递归查找指定文件名,返回相对 workDir 的 '/' 分隔路径。
std::string findArgFile(const std::string& workDir, const std::string& fileName)
{
    std::error_code ec;
    const std::filesystem::path libs(std::filesystem::path(utf8ToWide(workDir + "/libraries")));
    if (!std::filesystem::is_directory(libs, ec)) {
        return std::string();
    }
    const std::wstring want = utf8ToWide(fileName);
    for (auto it = std::filesystem::recursive_directory_iterator(libs, ec);
         it != std::filesystem::recursive_directory_iterator(); it.increment(ec)) {
        if (ec) {
            return std::string();
        }
        if (it->is_regular_file(ec) && it->path().filename() == want) {
            auto rel = std::filesystem::relative(it->path(), std::filesystem::path(utf8ToWide(workDir)), ec);
            if (ec) {
                return std::string();
            }
            std::string s = wideToUtf8(rel.wstring());
            std::replace(s.begin(), s.end(), '\\', '/');
            return s;
        }
    }
    return std::string();
}

std::string joinJvmArgs(const json& args)
{
    std::string out;
    if (args.is_array()) {
        for (const auto& a : args) {
            if (a.is_string()) {
                if (!out.empty()) {
                    out += " ";
                }
                out += a.get<std::string>();
            }
        }
    }
    return out;
}

// 生成 run.bat / run.sh。forgeResult 为 Forge 安装器 finished 回调的 result。
// 启动脚本的默认堆内存上限(后续可改为读取服务器内存配置)。
constexpr const char* kLaunchScriptHeapSize = "4G";

void writeLaunchScripts(const std::string& workDir, const std::string& loaderType,
                        const std::string& fabricLaunchJar, const json& forgeResult,
                        const std::function<void(const std::string&)>& logCb)
{
    if (loaderType == "fabric") {
        std::string jar = fabricLaunchJar.empty() ? "fabric-installer.jar" : fabricLaunchJar;
        bool serverArg = true;
        if (fileExists(workDir + "/fabric-server-launch.jar")) {
            jar = "fabric-server-launch.jar";
            serverArg = false;
        }
        const std::string cmd =
            std::string("java -Xmx") + kLaunchScriptHeapSize + " -jar " + jar
            + (serverArg ? " server" : "") + " nogui";
        writeFile(workDir + "/run.bat", "@echo off\r\n" + cmd + " %*\r\n");
        writeFile(workDir + "/run.sh", "#!/bin/sh\n" + cmd + " \"$@\"\n");
        logCb("启动脚本已生成(run.bat / run.sh)");
        return;
    }

    // forge / neoforge
    if (fileExists(workDir + "/run.bat")) {
        logCb("加载器已生成 run.bat,保留使用");
    } else {
        std::string args = joinJvmArgs(forgeResult.contains("jvm_args") ? forgeResult["jvm_args"] : json::array());
        if (args.empty()) {
            const std::string argFile = findArgFile(workDir, "win_args.txt");
            if (!argFile.empty()) {
                args = "@" + argFile;
            } else if (forgeResult.contains("core_file") && forgeResult["core_file"].is_string()) {
                args = "-jar " + forgeResult["core_file"].get<std::string>();
            }
        }
        if (!args.empty()) {
            writeFile(workDir + "/run.bat",
                      "@echo off\r\njava -Xmx" + std::string(kLaunchScriptHeapSize) + " "
                          + args + " nogui %*\r\n");
            logCb("启动脚本已生成(run.bat)");
        }
    }
    std::string unixArg = findArgFile(workDir, "unix_args.txt");
    if (unixArg.empty()) {
        unixArg = findArgFile(workDir, "win_args.txt");
    }
    if (!unixArg.empty()) {
        writeFile(workDir + "/run.sh",
                  "#!/bin/sh\njava -Xmx" + std::string(kLaunchScriptHeapSize) + " @"
                      + unixArg + " nogui \"$@\"\n");
    }
}

} // namespace

