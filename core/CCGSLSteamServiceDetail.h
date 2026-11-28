#pragma once

// SteamService 内部小工具(进程树终止/大小格式化/常量)。
// 仅在 CCGSLSteamService 相关 cpp 的 namespace ccgsl 内包含。

namespace {
constexpr auto kSteamcmdUrl = "https://steamcdn-a.akamaihd.net/client/installer/steamcmd.zip";
constexpr auto kUserAgent =
    L"Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36 "
    L"(KHTML, like Gecko) Chrome/140.0.0.0 Safari/537.36 Edg/140.0.0.0";

// 终止整个进程树(steamcmd 自更新会残留子进程)。
void killProcessTree(DWORD pid)
{
    if (pid == 0) {
        return;
    }
    const HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap != INVALID_HANDLE_VALUE) {
        PROCESSENTRY32W pe{};
        pe.dwSize = sizeof(pe);
        if (Process32FirstW(snap, &pe)) {
            do {
                if (pe.th32ParentProcessID == pid) {
                    killProcessTree(pe.th32ProcessID);
                }
            } while (Process32NextW(snap, &pe));
        }
        CloseHandle(snap);
    }
    const HANDLE h = OpenProcess(PROCESS_TERMINATE, FALSE, pid);
    if (h) {
        TerminateProcess(h, 1);
        CloseHandle(h);
    }
}

std::string formatDecimal(double v)
{
    char buf[64];
    snprintf(buf, sizeof(buf), "%.1f", v);
    return std::string(buf);
}

// steamcmd.zip 解压出的 steamcmd.exe 是引导器,首次运行必须联网自更新,
// 否则后续 app_update 会以 "Steam needs to be online to update" 失败
// (国内网络常见)。返回 true 表示更新检查正常结束;false 时 err 带提示。
bool runSteamcmdSelfUpdate(const std::string& steamcmdDir, std::string& err)
{
    constexpr DWORD kStillActive = 259;
    const std::wstring exeW = utf8ToWide(steamcmdDir + "/steamcmd.exe");
    std::vector<std::wstring> args{ exeW, L"+quit" };
    const std::wstring cmdline = buildWindowsCmdline(args);

    SECURITY_ATTRIBUTES sa{};
    sa.nLength = sizeof(sa);
    sa.bInheritHandle = TRUE;
    HANDLE readPipe = INVALID_HANDLE_VALUE;
    HANDLE writePipe = INVALID_HANDLE_VALUE;
    if (!CreatePipe(&readPipe, &writePipe, &sa, 0)) {
        err = "创建输出管道失败";
        return false;
    }
    SetHandleInformation(readPipe, HANDLE_FLAG_INHERIT, 0);

    STARTUPINFOW si{};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdError = writePipe;
    si.hStdOutput = writePipe;
    PROCESS_INFORMATION pi{};
    std::wstring mutableCmd = cmdline;
    const bool started = CreateProcessW(nullptr, mutableCmd.data(), nullptr, nullptr, TRUE,
                                        CREATE_NO_WINDOW, nullptr, utf8ToWide(steamcmdDir).c_str(),
                                        &si, &pi) != FALSE;
    CloseHandle(writePipe);
    if (!started) {
        const DWORD code = GetLastError();
        CloseHandle(readPipe);
        err = "启动 steamcmd 失败 (WinError " + std::to_string(code) + ")";
        return false;
    }

    std::string output;
    char buf[4096];
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(120);
    for (;;) {
        DWORD code = 0;
        GetExitCodeProcess(pi.hProcess, &code);
        if (code != kStillActive) {
            break;
        }
        DWORD available = 0;
        if (PeekNamedPipe(readPipe, nullptr, 0, nullptr, &available, nullptr) && available > 0) {
            DWORD got = 0;
            if (ReadFile(readPipe, buf, sizeof(buf) - 1, &got, nullptr) && got > 0) {
                buf[got] = 0;
                output += buf;
                if (output.size() > 256 * 1024) {
                    output.erase(0, output.size() - 256 * 1024);
                }
            }
        } else {
            Sleep(50);
        }
        if (std::chrono::steady_clock::now() > deadline) {
            killProcessTree(pi.dwProcessId);
            CloseHandle(pi.hThread);
            CloseHandle(pi.hProcess);
            CloseHandle(readPipe);
            err = "自更新检查超时(120 秒),请检查网络后重试";
            return false;
        }
    }
    for (;;) { // 排空剩余输出
        DWORD available = 0;
        if (!PeekNamedPipe(readPipe, nullptr, 0, nullptr, &available, nullptr) || available == 0) {
            break;
        }
        DWORD got = 0;
        if (!ReadFile(readPipe, buf, sizeof(buf) - 1, &got, nullptr) || got == 0) {
            break;
        }
        buf[got] = 0;
        output += buf;
    }
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    CloseHandle(readPipe);

    const std::string low = toLower(output);
    if (low.find("steam needs to be online") != std::string::npos
        || low.find("fatal error") != std::string::npos) {
        err = "SteamCMD 首次自更新失败(无法连接 Steam 更新服务器,请检查网络/代理)。"
              "可在「设置 → Steam 设置」指向已更新的 SteamCMD 目录,或手动放置更新后的 steamcmd 到: "
              + steamcmdDir;
        return false;
    }
    return true;
}

} // namespace

