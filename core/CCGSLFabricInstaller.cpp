#include "pch.h"
#include "CCGSLFabricInstaller.h"

#include "CCGSLCommon.h"
#include "CCGSLFileUtils.h"
#include "CCGSLLogger.h"
#include "CCGSLZipUtils.h"

#include <chrono>
#include <filesystem>
#include <sstream>
#include <vector>

namespace ccgsl {

namespace {

constexpr auto kLaunchJarName = "fabric-installer.jar";

// Fabric 安装器按系统 ANSI 代码页输出(中文系统 = GBK),直接按 UTF-8
// 显示会乱码;转换为 UTF-8 后再交给界面与日志。已经是合法 UTF-8 的
// 行(英文/UTF-8 环境)原样返回。
std::string decodeAnsiLine(const std::string& raw)
{
    if (raw.empty()) {
        return raw;
    }
    if (MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, raw.c_str(),
                            static_cast<int>(raw.size()), nullptr, 0) > 0) {
        return raw;
    }
    const int wlen = MultiByteToWideChar(CP_ACP, 0, raw.c_str(), static_cast<int>(raw.size()),
                                         nullptr, 0);
    if (wlen <= 0) {
        return raw;
    }
    std::wstring wide(static_cast<size_t>(wlen), L'\0');
    MultiByteToWideChar(CP_ACP, 0, raw.c_str(), static_cast<int>(raw.size()), wide.data(), wlen);
    const int ulen = WideCharToMultiByte(CP_UTF8, 0, wide.c_str(), wlen, nullptr, 0, nullptr,
                                         nullptr);
    if (ulen <= 0) {
        return raw;
    }
    std::string utf8(static_cast<size_t>(ulen), '\0');
    WideCharToMultiByte(CP_UTF8, 0, wide.c_str(), wlen, utf8.data(), ulen, nullptr, nullptr);
    return utf8;
}

bool parseProperties(const std::string& content, std::string& gameVersion,
                     std::string& loaderVersion)
{
    const auto props = ccgsl::parseKeyValueLines(content);
    gameVersion.clear();
    loaderVersion.clear();
    const auto g = props.find("game-version");
    if (g != props.end()) {
        gameVersion = g->second;
    }
    const auto l = props.find("fabric-loader-version");
    if (l != props.end()) {
        loaderVersion = l->second;
    }
    return !gameVersion.empty();
}

// 官方安装器命令: java -jar <installer> server
// 注意:不能附加 -mcversion/-downloadMinecraft —— 安装器内置的
// ServerLauncher 会把安装器的参数原样转发给服务端(joptsimple 直接
// 报 "m is not a recognized option");MC 版本来自 install.properties,
// 服务端 jar 会自动下载。工作目录 = 服务器目录(就地安装)。
std::wstring fabricCommandLine(const std::string& javaPath, const std::string& installerAbs)
{
    const std::string java = javaPath.empty() ? "java" : javaPath;
    const std::vector<std::wstring> command{
        utf8ToWide(java),
        L"-jar",
        utf8ToWide(installerAbs),
        L"server",
    };
    const std::wstring cmdline = buildWindowsCmdline(command);
    CCGSL_LOG_INFO("Fabric 安装器启动: " + wideToUtf8(cmdline));
    return cmdline;
}

// 启动 Fabric 安装器子进程(输出重定向到管道);失败时设置 error。
bool spawnFabricInstaller(const std::wstring& cmdline, const std::wstring& cwd,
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
    std::wstring mutableCmd = cmdline;
    const bool started = CreateProcessW(nullptr, mutableCmd.data(), nullptr, nullptr, TRUE,
                                        CREATE_NO_WINDOW, nullptr, cwd.c_str(), &si, &pi) != FALSE;
    if (writePipe != INVALID_HANDLE_VALUE) {
        CloseHandle(writePipe);
    }
    if (!started) {
        if (readPipe != INVALID_HANDLE_VALUE) {
            CloseHandle(readPipe);
        }
        const DWORD err = GetLastError();
        error = "Fabric 安装器启动失败 (WinError " + std::to_string(err) + ")";
        CCGSL_LOG_ERROR("FabricInstaller: CreateProcessW 失败 err=" + std::to_string(err)
                        + " cmd=" + wideToUtf8(cmdline) + " cwd=" + wideToUtf8(cwd));
        return false;
    }
    return true;
}

// 解码并转发一行安装器输出(ANSI 转义清理 + 日志回调)。
void emitFabricLine(std::string line, const std::function<void(const std::string&)>& logCb)
{
    line = decodeAnsiLine(trim(line));
    if (line.empty()) {
        return;
    }
    CCGSL_LOG_INFO("FabricInstaller: " + line);
    if (logCb) {
        logCb(line);
    }
}

// 非阻塞读取管道并把完整行交给 emitFabricLine。
void drainFabricPipe(HANDLE readPipe, char* buffer, size_t bufferSize, std::string& pending,
                     const std::function<void(const std::string&)>& logCb)
{
    DWORD available = 0;
    if (!PeekNamedPipe(readPipe, nullptr, 0, nullptr, &available, nullptr) || available == 0) {
        return;
    }
    DWORD read = 0;
    if (!ReadFile(readPipe, buffer, std::min(available, static_cast<DWORD>(bufferSize)), &read,
                  nullptr)) {
        return;
    }
    pending.append(buffer, read);
    size_t idx = 0;
    while ((idx = pending.find('\n')) != std::string::npos) {
        std::string line = pending.substr(0, idx);
        pending.erase(0, idx + 1);
        if (!line.empty() && line.back() == '\r') {
            line.pop_back();
        }
        emitFabricLine(line, logCb);
    }
}

// 进程退出后阻塞排空剩余输出(含 "Unable to access jarfile" 等启动错误)。
void drainRemainingFabric(HANDLE readPipe, char* buffer, size_t bufferSize, std::string& pending,
                          const std::function<void(const std::string&)>& logCb)
{
    for (;;) {
        DWORD available = 0;
        if (!PeekNamedPipe(readPipe, nullptr, 0, nullptr, &available, nullptr) || available == 0) {
            break;
        }
        DWORD read = 0;
        if (!ReadFile(readPipe, buffer, std::min(available, static_cast<DWORD>(bufferSize)), &read,
                      nullptr)
            || read == 0) {
            break;
        }
        pending.append(buffer, read);
    }
    if (!pending.empty()) {
        emitFabricLine(pending, logCb);
        pending.clear();
    }
}

// 轮询安装器进程:流式转发输出;超时(10 分钟)终止进程并返回 -1。
int waitFabricInstaller(PROCESS_INFORMATION& pi, HANDLE readPipe, std::string& pending,
                        const std::function<void(const std::string&)>& logCb, std::string& error)
{
    char buffer[4096];
    int exitCode = 0;
    const auto startTime = std::chrono::steady_clock::now();
    for (;;) {
        DWORD code = 0;
        GetExitCodeProcess(pi.hProcess, &code);
        if (code != STILL_ACTIVE) {
            exitCode = static_cast<int>(code);
            break;
        }
        if (std::chrono::steady_clock::now() - startTime > std::chrono::minutes(10)) {
            TerminateProcess(pi.hProcess, 1);
            WaitForSingleObject(pi.hProcess, 5000);
            if (readPipe != INVALID_HANDLE_VALUE) {
                CloseHandle(readPipe);
            }
            CloseHandle(pi.hThread);
            CloseHandle(pi.hProcess);
            error = "Fabric 安装器执行超时(10 分钟)";
            return -1;
        }
        if (readPipe != INVALID_HANDLE_VALUE) {
            drainFabricPipe(readPipe, buffer, sizeof(buffer), pending, logCb);
        }
        Sleep(100);
    }
    return exitCode;
}

// 安装成功判据是产物而非退出码:安装器首次启动预检会以
// "server.properties 不存在" 结束(正常现象,退出码非 0)。
// 产物完整后把安装器复制进服务器目录作为启动核心(ServerLauncher)。
std::string verifyFabricProducts(const std::string& serverDir, const FabricInstallerInfo& info,
                                 const std::string& installerAbs, int exitCode, std::string& error)
{
    const bool hasLoader = fileExists(serverDir + "/libraries/net/fabricmc/fabric-loader/"
                                      + info.loaderVersion + "/fabric-loader-" + info.loaderVersion + ".jar");
    const bool hasServer = fileExists(serverDir + "/.fabric/server/" + info.mcVersion + "-server.jar")
        || fileExists(serverDir + "/versions/" + info.mcVersion + "/server-" + info.mcVersion + ".jar");
    if (!hasLoader || !hasServer) {
        error = "Fabric 安装未完成(退出码 " + std::to_string(exitCode) + "),请检查网络后重试";
        return {};
    }
    if (exitCode != 0) {
        CCGSL_LOG_INFO("FabricInstaller: 退出码非 0(首次预检正常现象),产物完整,视为安装成功");
    }
    const std::string launchJar = serverDir + "/" + kLaunchJarName;
    if (!fileExists(launchJar)) {
        std::error_code ec;
        // 两端都必须走 UTF-8 → 宽路径:直接传 std::string 会按 CP_ACP 解释,
        // 中文服务器目录下复制安装器必失败。
        std::filesystem::copy_file(fsPath(installerAbs), fsPath(launchJar),
                                   std::filesystem::copy_options::overwrite_existing, ec);
        if (ec) {
            error = "复制安装器到服务器目录失败";
            return {};
        }
    }
    CCGSL_LOG_INFO("Fabric 服务端安装完成");
    return kLaunchJarName;
}

} // namespace

bool isPossibleFabricInstaller(const std::string& zipPath)
{
    FabricInstallerInfo info;
    return inspectFabricInstaller(zipPath, info);
}

bool inspectFabricInstaller(const std::string& zipPath, FabricInstallerInfo& info)
{
    const std::string content = readZipEntry(zipPath, "install.properties");
    if (content.empty()) {
        return false;
    }
    if (!parseProperties(content, info.mcVersion, info.loaderVersion)) {
        return false;
    }
    return true;
}

std::string installFabricServer(const std::string& zipPath, const std::string& serverDir,
                                const std::string& javaPath,
                                const std::function<void(const std::string&)>& logCb,
                                std::string& error)
{
    FabricInstallerInfo info;
    if (!inspectFabricInstaller(zipPath, info)) {
        error = "无法读取 Fabric 安装器信息";
        return {};
    }
    std::error_code ec;
    std::filesystem::create_directories(fsPath(serverDir), ec);
    // absolute/窄化都必须走 UTF-8:absolute(std::string).string() 两端都按
    // CP_ACP 转换,中文安装器路径会变成乱码传给 java -jar。
    const std::string installerAbs =
        fsPathUtf8(std::filesystem::absolute(fsPath(zipPath), ec));
    if (ec || installerAbs.empty()) {
        error = "安装器路径无效";
        return {};
    }
    // 流式读取安装器输出(进度对话框 + 文件日志)。
    const std::wstring cmdline = fabricCommandLine(javaPath, installerAbs);
    if (logCb) logCb("正在下载 Fabric 服务端与依赖库，请耐心等待…");
    HANDLE readPipe = INVALID_HANDLE_VALUE;
    PROCESS_INFORMATION pi{};
    if (!spawnFabricInstaller(cmdline, utf8ToWide(serverDir), readPipe, pi, error)) {
        return {};
    }
    CCGSL_LOG_INFO("FabricInstaller: 进程已启动,等待完成(最多 10 分钟)…");
    std::string pending;
    char buffer[4096];
    const int exitCode = waitFabricInstaller(pi, readPipe, pending, logCb, error);
    if (exitCode == -1) return {};
    if (readPipe != INVALID_HANDLE_VALUE) {
        drainRemainingFabric(readPipe, buffer, sizeof(buffer), pending, logCb);
        CloseHandle(readPipe);
    }
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    CCGSL_LOG_INFO("FabricInstaller: 安装器退出码 " + std::to_string(exitCode));
    return verifyFabricProducts(serverDir, info, installerAbs, exitCode, error);
}

} // namespace ccgsl
