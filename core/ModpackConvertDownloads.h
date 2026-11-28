#pragma once

// 下载列表构建/并发下载/Java 探测/Fabric 安装命令与进程启动。
// 仅在 CCGSLModpackConverter 相关 cpp 的 namespace ccgsl 内按序包含。

namespace {
struct DownloadItem {
    std::string url;
    std::string dest;
    std::string sha1;
    std::string name;
};

// CurseForge:POST 解析 fileID → fileName/downloadUrl。
bool resolveCurseForgeFiles(const std::vector<long long>& fileIds, const std::string& apiKey,
                            const std::atomic<bool>& cancel,
                            std::map<long long, std::pair<std::string, std::string>>& out,
                            std::string& error)
{
    json req;
    req["fileIds"] = fileIds;
    int status = 0;
    std::string body, e;
    const std::map<std::string, std::string> headers = {
        { "x-api-key", apiKey },
    };
    if (!httpRequest({"POST", "https://api.curseforge.com/v1/mods/files", headers, req.dump(),
                     cancel, status, body, e})
        || status != 200) {
        error = "CurseForge 模组查询失败: " + (e.empty() ? "HTTP " + std::to_string(status) : e);
        return false;
    }
    std::vector<std::pair<std::string, std::string>> ordered; // fileName, downloadUrl
    try {
        const json resp = json::parse(body);
        const json data = subArr(resp, "data");
        for (const auto& item : data) {
            if (!item.is_object()) {
                continue;
            }
            const long long fid = jget(item, "id", 0LL);
            const std::string fileName = jget(item, "fileName", std::string());
            const std::string dl = jget(item, "downloadUrl", std::string());
            if (fileName.empty() || dl.empty()) {
                continue;
            }
            if (fid > 0) {
                out[fid] = { fileName, dl };
            }
            ordered.emplace_back(fileName, dl);
        }
    } catch (...) {
        error = "CurseForge 模组响应解析失败";
        return false;
    }
    // 兜底:响应未携带 id 时按请求顺序对应。
    if (out.empty() && ordered.size() == fileIds.size()) {
        for (size_t i = 0; i < fileIds.size(); ++i) {
            out[fileIds[i]] = ordered[i];
        }
    }
    return true;
}

// 下载清单构建的参数包。
struct DownloadsBuildSpec {
    std::string kind;
    const ModpackMeta& meta;
    const json& cfFiles;
    const json& mrFiles;
    std::string workDir;
    const std::atomic<bool>& cancel;
    const std::function<void(const std::string&)>& logCb;
    std::vector<DownloadItem>& out;
    std::string& error;
};

bool buildDownloads(const DownloadsBuildSpec& s)
{
    const std::string& kind = s.kind;
    const ModpackMeta& meta = s.meta;
    const json& cfFiles = s.cfFiles;
    const json& mrFiles = s.mrFiles;
    const std::string& workDir = s.workDir;
    const std::atomic<bool>& cancel = s.cancel;
    const std::function<void(const std::string&)>& logCb = s.logCb;
    std::vector<DownloadItem>& out = s.out;
    std::string& error = s.error;
    out.clear();
    if (kind == "curseforge") {
        std::vector<long long> fileIds;
        if (cfFiles.is_array()) {
            for (const auto& f : cfFiles) {
                if (!f.is_object()) {
                    continue;
                }
                const long long fid = jget(f, "fileID", 0LL);
                if (fid > 0) {
                    fileIds.push_back(fid);
                }
            }
        }
        if (fileIds.empty()) {
            return true; // 没有需要下载的模组
        }
        const std::string apiKey =
            trim(CCGSLConfigManager::instance().value("ModpackConverter", "CurseForgeApiKey", ""));
        if (apiKey.empty()) {
            error = "CurseForge API Key 未配置,请在设置页填写";
            return false;
        }
        std::map<long long, std::pair<std::string, std::string>> resolved;
        if (!resolveCurseForgeFiles(fileIds, apiKey, cancel, resolved, error)) {
            return false;
        }
        for (const long long fid : fileIds) {
            const auto it = resolved.find(fid);
            if (it == resolved.end()) {
                logCb("警告:fileID " + std::to_string(fid) + " 未解析到下载地址,已跳过");
                continue;
            }
            DownloadItem item;
            item.url = it->second.second;
            item.dest = workDir + "/mods/" + it->second.first;
            item.name = it->second.first;
            out.push_back(std::move(item));
        }
        if (out.empty()) {
            error = "CurseForge 模组解析失败(无可用下载)";
            return false;
        }
        return true;
    }

    // Modrinth
    if (mrFiles.is_array()) {
        for (const auto& f : mrFiles) {
            if (!f.is_object()) {
                continue;
            }
            const std::string path = jget(f, "path", std::string());
            if (path.empty() || !safeRelativeName(path)) {
                logCb("警告:跳过非法文件路径");
                continue;
            }
            if (isRootEulaPath(path)) {
                continue;
            }
            const json env = subObj(f, "env");
            const std::string clientEnv = jget(env, "client", std::string());
            const std::string serverEnv = jget(env, "server", std::string());
            if (clientEnv == "required" && serverEnv == "unsupported") {
                logCb("跳过客户端专用文件: " + path);
                continue;
            }
            std::string url;
            const json downloads = subArr(f, "downloads");
            if (downloads.is_array() && !downloads.empty() && downloads[0].is_string()
                && !downloads[0].get<std::string>().empty()) {
                url = downloads[0].get<std::string>();
            } else {
                const json hashes = subObj(f, "hashes");
                const std::string sha1 = jget(hashes, "sha1", std::string());
                if (sha1.empty()) {
                    logCb("跳过无法解析下载地址的文件: " + path);
                    continue;
                }
                int status = 0;
                std::string body, e;
                if (!httpRequest({"GET", std::string(kModrinthBase) + "/version_file/" + sha1
                                             + "?algorithm=sha1",
                                 {}, "", cancel, status, body, e})
                    || status != 200) {
                    logCb("跳过无法解析下载地址的文件: " + path);
                    continue;
                }
                try {
                    const json vf = json::parse(body);
                    url = jget(vf, "url", std::string());
                } catch (...) {
                }
                if (url.empty()) {
                    logCb("跳过无法解析下载地址的文件: " + path);
                    continue;
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(200)); // 限速
            }
            DownloadItem item;
            item.url = url;
            item.dest = workDir + "/" + path;
            item.sha1 = jget(subObj(f, "hashes"), "sha1", std::string());
            item.name = path;
            out.push_back(std::move(item));
        }
    }
    return true;
}

// 并发下载(默认 4);任一失败即中止并返回错误。
bool downloadConcurrent(const std::vector<DownloadItem>& items, int concurrency,
                        const std::atomic<bool>& cancel,
                        const std::function<void(int, int)>& progressCb, std::string& error)
{
    if (items.empty()) {
        return true;
    }
    std::atomic<int> next{ 0 };
    std::atomic<int> done{ 0 };
    std::atomic<bool> failed{ false };
    std::mutex errMutex;
    std::string firstErr;
    if (concurrency < 1) {
        concurrency = 1;
    }
    std::vector<std::thread> workers;
    for (int w = 0; w < concurrency; ++w) {
        workers.emplace_back([&]() {
    #if defined(_WIN32)
        // winrt 单元初始化只在 Windows 上需要
    #if defined(_WIN32)
    winrt::init_apartment(winrt::apartment_type::multi_threaded);
#endif
#endif
            for (;;) {
                if (cancel || failed.load()) {
                    break;
                }
                const int i = next.fetch_add(1);
                if (i >= static_cast<int>(items.size())) {
                    break;
                }
                std::error_code ec;
                std::filesystem::create_directories(
                    std::filesystem::path(utf8ToWide(items[i].dest)).parent_path(), ec);
                std::string err;
                if (!httpGetFile(items[i].url, items[i].dest, items[i].sha1, cancel, err,
                                 nullptr, 2)) {
                    std::lock_guard<std::mutex> lk(errMutex);
                    if (firstErr.empty()) {
                        firstErr = err.empty() ? items[i].name : err;
                    }
                    failed = true;
                    break;
                }
                const int d = done.fetch_add(1) + 1;
                if (progressCb) {
                    progressCb(d, static_cast<int>(items.size()));
                }
            }
        });
    }
    for (auto& t : workers) {
        if (t.joinable()) {
            t.join();
        }
    }
    if (failed.load()) {
        error = firstErr.empty() ? "模组下载失败" : firstErr;
        return false;
    }
    if (cancel) {
        error = "用户取消";
        return false;
    }
    return true;
}


std::string findJavaExe()
{
    for (const auto& cand : CCGSLJavaDetector::candidates()) {
        std::string dir = trim(cand);
        while (!dir.empty() && (dir.back() == '/' || dir.back() == '\\')) {
            dir.pop_back();
        }
        if (dir.empty()) {
            continue;
        }
#if defined(_WIN32)
        // Windows:候选是 JDK 家目录 → <home>/bin/java.exe
        const std::string exe = dir + "/bin/java.exe";
        if (fileExists(exe)) {
            return exe;
        }
#else
        // [macOS] JavaDetector 的候选**已经是 java 可执行文件路径**
        // (.../Contents/Home/bin/java),不能再拼 /bin/java —— 否则会得到
        // ".../bin/java/bin/java" 这种不存在的路径,报"未检测到可用的 Java"。
        // 这里两种形态都兼容:是文件直接用;是目录再按 JDK 家目录拼。
        if (fileExists(dir)) {
            return dir;
        }
        const std::string exe = dir + "/bin/java";
        if (fileExists(exe)) {
            return exe;
        }
#endif
    }
    return std::string();
}

// §4:下载原版服务端 core。镜像链:FastMirror(国内高速)→ BMCLAPI → Mojang。
bool downloadServerJar(const std::string& mcVersion, const std::string& target,
                       const std::atomic<bool>& cancel, std::string& error,
                       const std::function<void(int64_t, int64_t)>& progressCb = {})
{
    // 1) FastMirror 原版核心(公开镜像):/download/Vanilla/<mc>/release
    {
        const std::string url =
            "https://download.fastmirror.net/download/Vanilla/" + mcVersion + "/release";
        std::string e;
        if (httpGetFile(url, target, "", cancel, e, progressCb, 2)
            && fileSize(target) >= 10 * 1024 * 1024) {
            return true;
        }
        CCGSL_LOG_INFO("FastMirror 服务端下载失败(" + e + "),回退 BMCLAPI");
        std::error_code ec;
        std::filesystem::remove(std::filesystem::path(utf8ToWide(target)), ec);
    }
    // 2) BMCLAPI 镜像
    const bool mirror =
        CCGSLConfigManager::instance().boolValue("ModpackConverter", "MirrorBmclapi", true);
    if (mirror) {
        const std::string url = "https://bmclapi2.bangbang93.com/version/" + mcVersion + "/server";
        std::string e;
        if (httpGetFile(url, target, "", cancel, e, progressCb, 2)
            && fileSize(target) >= 10 * 1024 * 1024) {
            return true;
        }
        CCGSL_LOG_INFO("BMCLAPI 服务端下载失败(" + e + "),回退 Mojang 官方源");
        std::error_code ec;
        std::filesystem::remove(std::filesystem::path(utf8ToWide(target)), ec);
    }

    std::string manifest, e;
    int status = 0;
    if (!httpRequest({"GET", "https://launchermeta.mojang.com/mc/game/version_manifest.json",
                     {}, "", cancel, status, manifest, e})
        || status != 200) {
        error = "无法获取 Mojang 版本清单: " + (e.empty() ? "HTTP " + std::to_string(status) : e);
        return false;
    }
    std::string versionUrl;
    try {
        const json obj = json::parse(manifest);
        const json versions = subArr(obj, "versions");
        for (const auto& v : versions) {
            if (v.is_object() && jget(v, "id", std::string()) == mcVersion) {
                versionUrl = jget(v, "url", std::string());
                break;
            }
        }
    } catch (...) {
    }
    if (versionUrl.empty()) {
        error = "版本清单中找不到 " + mcVersion;
        return false;
    }
    std::string vjson;
    if (!httpRequest({"GET", versionUrl, {}, "", cancel, status, vjson, e}) || status != 200) {
        error = "无法获取版本信息: " + (e.empty() ? "HTTP " + std::to_string(status) : e);
        return false;
    }
    std::string url, sha1;
    try {
        const json obj = json::parse(vjson);
        const json server = subObj(subObj(obj, "downloads"), "server");
        url = jget(server, "url", std::string());
        sha1 = jget(server, "sha1", std::string());
    } catch (...) {
    }
    if (url.empty()) {
        error = "服务端下载地址缺失";
        return false;
    }
    if (!httpGetFile(url, target, sha1, cancel, error, progressCb, 3)) {
        return false;
    }
    return true;
}

bool downloadFabricInstaller(const std::string& ver, const std::string& target,
                             const std::atomic<bool>& cancel, std::string& error)
{
    const std::vector<std::string> urls = {
        "https://maven.fabricmc.net/net/fabricmc/fabric-installer/" + ver
            + "/fabric-installer-" + ver + ".jar",
        "https://maven.fabricmc.net/net/fabricmc/fabric-installer/0.11.2/fabric-installer-0.11.2.jar",
    };
    for (const auto& u : urls) {
        std::string e;
        if (httpGetFile(u, target, "", cancel, e, nullptr, 2)) {
            return true;
        }
        error = e;
    }
    return false;
}

// GBK(CP936)控制台输出解码为 UTF-8。
std::string gbkToUtf8(const std::string& s)
{
    if (s.empty()) {
        return s;
    }
    const int wlen = MultiByteToWideChar(936, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    if (wlen <= 0) {
        return s;
    }
    std::wstring w(static_cast<size_t>(wlen), 0);
    MultiByteToWideChar(936, 0, s.data(), static_cast<int>(s.size()), w.data(), wlen);
    return wideToUtf8(w);
}

// 直接运行官方 Fabric 安装器(raw jar):
//   java -jar <installer> server -mcversion <mc> -loader <ver> -downloadMinecraft -dir .
// 工作目录 = 服务器目录;成功后目录中出现 fabric-server-launch.jar。
// Fabric 安装器命令行。maven 镜像:直连 maven.fabricmc.net 在部分网络极慢,
// BMCLAPI 显著更快(必须以 '/' 结尾,安装器会原样拼接路径)。
// 注意:不要加 -downloadMinecraft —— 该标志会经 mavenurl 前缀查询 Mojang
// 版本元数据(BMCLAPI maven 无此资源)导致安装失败;server.jar 已由本引擎
// 先行下载并校验,安装器会直接使用。
std::string buildFabricCmdline(const std::string& javaExe, const std::string& installerAbs,
                               const std::string& mcVersion, const std::string& loaderVersion,
                               bool mirror)
{
    const auto quote = [](const std::string& s) {
        return s.find(' ') == std::string::npos ? s : "\"" + s + "\"";
    };
    std::string cmdline = quote(javaExe) + " -jar " + quote(installerAbs)
                          + " server -mcversion " + mcVersion + " -loader " + loaderVersion
                          + " -dir .";
    if (mirror) {
        cmdline += " -mavenurl https://bmclapi2.bangbang93.com/maven/";
    }
    return cmdline;
}

#if defined(_WIN32)
// 启动 Fabric 安装器子进程(输出重定向到管道);失败时设置 error。
bool spawnFabricProcess(const std::string& cmdline, const std::string& workAbs,
                        HANDLE& readPipe, PROCESS_INFORMATION& pi, std::string& error)
{
    SECURITY_ATTRIBUTES sa{};
    sa.nLength = sizeof(sa);
    sa.bInheritHandle = TRUE;
    HANDLE writePipe = INVALID_HANDLE_VALUE;
    if (CreatePipe(&readPipe, &writePipe, &sa, 0)) {
        SetHandleInformation(readPipe, HANDLE_FLAG_INHERIT, 0);
    }
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdError = writePipe;
    si.hStdOutput = writePipe;
    std::wstring mutableCmd = utf8ToWide(cmdline);
    const bool started = CreateProcessW(nullptr, mutableCmd.data(), nullptr, nullptr, TRUE,
                                        CREATE_NO_WINDOW, nullptr, utf8ToWide(workAbs).c_str(),
                                        &si, &pi) != FALSE;
    if (writePipe != INVALID_HANDLE_VALUE) {
        CloseHandle(writePipe);
    }
    if (!started) {
        if (readPipe != INVALID_HANDLE_VALUE) {
            CloseHandle(readPipe);
        }
        error = "Fabric 安装器启动失败 (WinError " + std::to_string(GetLastError()) + ")";
        return false;
    }
    return true;
}

#endif  // _WIN32(Fabric 子进程:macOS 走 ccgsl_compat::platformRunProcess)

} // namespace

