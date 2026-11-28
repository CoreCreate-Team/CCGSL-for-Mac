#include "pch.h"
#include "CCGSLCrashReporter.h"

#include "CCGSLCommon.h"
#include "CCGSLJsonSafe.h"
#include "CCGSLLogger.h"
#include "CCGSLProbe.h"
#include "CCGSLSystemInfo.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <dbghelp.h>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <shellapi.h>
#include <sstream>
#include <thread>
#include <tlhelp32.h>
#include <vector>

namespace ccgsl {
namespace crashreport {

const char* const kIssueUrl = "https://gitee.com/shanghai-xinchuang-and-network/ccgsl/issues/new";

namespace {

constexpr const char* kCrashDir = "CCGSL\\crash";
constexpr long long kUiStallLogMs = 5000;      // UI 侧记录阈值(只留档)
constexpr long long kUiStallDialogMs = 10000;  // UI 侧弹窗阈值(异常卡死)
constexpr long long kWatchdogStallMs = 15000;  // 看门狗弹窗阈值
constexpr long long kHangQuietMs = 60000;      // 同一场卡死的静默期
constexpr size_t kMaxReportTailChars = 6000;   // 报告里的日志尾部上限
constexpr size_t kMaxPending = 10;             // 本地保留的问题记录上限

void pruneReports();

std::mutex g_stateMutex;
std::atomic<long long> g_lastUiBeatMs{ 0 };
std::atomic<bool> g_installed{ false };
std::atomic<bool> g_watchdogStop{ false };
std::atomic<bool> g_watchdogStarted{ false };
std::atomic<long long> g_lastHangNotifiedMs{ 0 };
std::atomic<long long> g_lastCrashReportMs{ 0 };
std::atomic<unsigned long> g_lastCrashCode{ 0 };
DialogHook g_dialogHook;
// 上次异常退出的提示不在启动路径上弹(那时窗口还没出来,模态窗会让软件
// 看着像卡死):先存下来,等窗口就绪后由 showStartupReportIfAny 弹出。
Report g_startupReport;
std::atomic<bool> g_hasStartupReport{ false };

// ---------- 小工具 ----------

long long nowMs()
{
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

std::string nowStamp()
{
    SYSTEMTIME st{};
    GetLocalTime(&st);
    char buf[32] = {};
    std::snprintf(buf, sizeof(buf), "%04d%02d%02d-%02d%02d%02d", st.wYear, st.wMonth,
                  st.wDay, st.wHour, st.wMinute, st.wSecond);
    return std::string(buf);
}

std::string nowText()
{
    SYSTEMTIME st{};
    GetLocalTime(&st);
    char buf[32] = {};
    std::snprintf(buf, sizeof(buf), "%04d-%02d-%02d %02d:%02d:%02d", st.wYear, st.wMonth,
                  st.wDay, st.wHour, st.wMinute, st.wSecond);
    return std::string(buf);
}

void ensureCrashDir()
{
    std::error_code ec;
    std::filesystem::create_directories(kCrashDir, ec);
}

bool devModeOn()
{
    // 本地记录与弹窗都跟随"开发模式"开关(与既有崩溃日志/弹窗口径一致):
    // 关掉时不写文件、不弹窗,保持原样。
    return ccgsl::CCGSLLogger::instance().enabled();
}

void showDialog(const Report& rep)
{
    DialogHook hook;
    {
        std::lock_guard<std::mutex> lock(g_stateMutex);
        hook = g_dialogHook;
    }
    if (!hook) {
        return;
    }
    try {
        hook(rep);
    } catch (...) {
        // 弹窗失败绝不能反过来影响崩溃处理路径。
    }
}

std::string envUtf8(const wchar_t* name)
{
    wchar_t buf[512] = {};
    const DWORD n = GetEnvironmentVariableW(name, buf, 512);
    if (n == 0 || n >= 512) {
        return std::string();
    }
    return wideToUtf8(std::wstring(buf, n));
}

// ---------- 脱敏 ----------

// IP / 邮箱 / UNC 共享路径:issue 是公开的,这些能定位到人且与诊断无关。
std::string maskIdentifiers(std::string text)
{
    size_t i = 0;
    while (i < text.size()) {
        const size_t start = text.find_first_of("0123456789", i);
        if (start == std::string::npos) {
            break;
        }
        size_t j = start;
        int dots = 0;
        bool ok = true;
        while (j < text.size() && dots < 4) {
            if (text[j] == '.') {
                ++dots;
                ++j;
            } else if (text[j] >= '0' && text[j] <= '9') {
                ++j;
            } else {
                ok = false;
                break;
            }
        }
        // 排除版本号(1.0.0.132):末段 > 255 时保留原样。
        if (ok && dots == 3 && j - start >= 7 && j - start <= 15) {
            const size_t lastDot = text.rfind('.', j - 1);
            const int last = std::atoi(text.substr(lastDot + 1, j - lastDot - 1).c_str());
            if (last <= 255) {
                text.replace(start, j - start, "<IP>");
                i = start + 4;
                continue;
            }
        }
        i = start + 1;
    }
    size_t at = 0;
    while ((at = text.find('@', at)) != std::string::npos) {
        size_t b = at;
        while (b > 0 && (std::isalnum(static_cast<unsigned char>(text[b - 1]))
                         || text[b - 1] == '.' || text[b - 1] == '_' || text[b - 1] == '-')) {
            --b;
        }
        size_t e = at + 1;
        while (e < text.size() && (std::isalnum(static_cast<unsigned char>(text[e]))
                                   || text[e] == '.' || text[e] == '-' || text[e] == '_')) {
            ++e;
        }
        if (e > at + 1 && b < at) {
            text.replace(b, e - b, "<邮箱>");
            at = b + 4;
        } else {
            ++at;
        }
    }
    size_t unc = 0;
    while ((unc = text.find("\\\\", unc)) != std::string::npos) {
        size_t e = unc + 2;
        while (e < text.size() && text[e] != '\\' && text[e] != ' ' && text[e] != '\n') {
            ++e;
        }
        text.replace(unc, e - unc, "\\\\<主机>");
        unc += 6;
    }
    return text;
}

// ---------- 日志尾部 ----------

std::string newestLogTail(size_t maxChars)
{
    try {
        std::error_code ec;
        const std::filesystem::path dir("CCGSL/Logs");
        std::filesystem::path newest;
        std::filesystem::file_time_type newestTime{};
        for (const auto& entry : std::filesystem::directory_iterator(dir, ec)) {
            if (ec || !entry.is_regular_file(ec)) {
                continue;
            }
            const std::wstring name = entry.path().filename().wstring();
            if (name.rfind(L"CCGSL_", 0) != 0 || name.find(L".log") == std::wstring::npos) {
                continue;
            }
            const auto t = entry.last_write_time(ec);
            if (newest.empty() || t > newestTime) {
                newest = entry.path();
                newestTime = t;
            }
        }
        if (newest.empty()) {
            return std::string();
        }
        std::ifstream in(newest, std::ios::binary);
        if (!in) {
            return std::string();
        }
        in.seekg(0, std::ios::end);
        const std::streamoff size = in.tellg();
        const std::streamoff want = static_cast<std::streamoff>(maxChars);
        in.seekg(size > want ? size - want : 0);
        const std::string data((std::istreambuf_iterator<char>(in)),
                               std::istreambuf_iterator<char>());
        return sanitizeUiText(sanitizeUtf8(data), maxChars);
    } catch (...) {
        return std::string();
    }
}

std::string lastStageFromDisk()
{
    try {
        std::ifstream in("CCGSL\\Logs\\last-stage.log", std::ios::binary);
        if (!in) {
            return std::string();
        }
        std::string line;
        std::getline(in, line);
        return sanitizeUiText(sanitizeUtf8(line), 200);
    } catch (...) {
        return std::string();
    }
}

// ---------- minidump ----------

void writeDump(const char* path)
{
    HMODULE dbghelp = LoadLibraryW(L"dbghelp.dll");
    if (!dbghelp) {
        return;
    }
    using MDWDFn = BOOL(WINAPI*)(HANDLE, DWORD, HANDLE, MINIDUMP_TYPE,
                                 PMINIDUMP_EXCEPTION_INFORMATION,
                                 PMINIDUMP_USER_STREAM_INFORMATION,
                                 PMINIDUMP_CALLBACK_INFORMATION);
    const auto mdwd = reinterpret_cast<MDWDFn>(GetProcAddress(dbghelp, "MiniDumpWriteDump"));
    if (mdwd) {
        const std::wstring wpath = utf8ToWide(path);
        HANDLE file = CreateFileW(wpath.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
                                  FILE_ATTRIBUTE_NORMAL, nullptr);
        if (file != INVALID_HANDLE_VALUE) {
            mdwd(GetCurrentProcess(), GetCurrentProcessId(), file, MiniDumpNormal, nullptr,
                 nullptr, nullptr);
            CloseHandle(file);
        }
    }
    FreeLibrary(dbghelp);
}

// ---------- 报告 ----------

std::string kindLabel(const std::string& kind)
{
    if (kind == "crash") {
        return "程序崩溃";
    }
    if (kind == "terminate") {
        return "程序异常终止";
    }
    if (kind == "hang") {
        return "界面卡死";
    }
    if (kind == "abnormal-exit") {
        return "上次运行异常退出";
    }
    return kind;
}

std::string buildReportBody(const std::string& kind, const std::string& code,
                            const std::string& detail, long long stallMs,
                            const std::string& stack, const std::string& logTail)
{
    std::ostringstream md;
    md << "### CCGSL 问题报告(由软件自动生成,可直接粘贴到 issue)\n\n";
    md << "- 问题类型: " << kindLabel(kind) << "\n";
    md << "- 发生时间: " << nowText() << "\n";
    md << "- 软件版本: " << ccgsl::appVersion() << "\n";
    md << "- 系统: " << ccgsl::osDisplayName() << " " << ccgsl::systemArchitecture() << "\n";
    if (!code.empty()) {
        md << "- 异常/退出码: " << code << "\n";
    }
    if (stallMs > 0) {
        md << "- 卡死时长: " << stallMs << " 毫秒\n";
    }
    const std::string stage = probeLastStage().empty() ? lastStageFromDisk() : probeLastStage();
    if (!stage.empty()) {
        md << "- 最后完成的阶段: " << stage << "\n";
    }
    if (!detail.empty()) {
        md << "\n#### 详细信息\n\n```\n" << detail << "\n```\n";
    }
    if (!stack.empty()) {
        md << "\n#### 调用栈(需配合本机 pdb 还原)\n\n```\n" << stack << "\n```\n";
    }
    if (!logTail.empty()) {
        md << "\n#### 日志尾部\n\n```\n" << logTail << "\n```\n";
    }
    if (kind == "abnormal-exit") {
        md << "\n> 说明:上一次运行时进程直接消失,没有走到正常的退出流程 —— "
              "可能是崩溃、被任务管理器结束或断电。\n";
    }
    md << "\n---\n请在提交前确认:已升级到最新版本、并大致描述一下当时在做什么操作。\n";
    return md.str();
}

// 落盘 + 返回报告;任何异常都吞掉(可能跑在崩溃线程/看门狗线程里)。
Report captureReport(const std::string& kind, const std::string& code,
                     const std::string& detail, long long stallMs, bool withDump,
                     const std::string& stack)
{
    Report rep;
    rep.kind = kind;
    rep.title = kindLabel(kind);
    try {
        ensureCrashDir();
        const std::string stackText = redactText(stack);
        const std::string logTail = redactText(newestLogTail(kMaxReportTailChars));
        rep.body = buildReportBody(kind, code, redactText(detail), stallMs, stackText, logTail);
        if (withDump) {
            const std::string dumpPath = std::string(kCrashDir) + "\\dump-" + nowStamp() + ".dmp";
            writeDump(dumpPath.c_str());
        }
        const std::string path = std::string(kCrashDir) + "\\report-" + nowStamp() + "-"
                                 + std::to_string(GetCurrentProcessId()) + "-"
                                 + std::to_string(nowMs() % 1000) + ".md";
        std::ofstream out(path, std::ios::binary | std::ios::trunc);
        if (out) {
            out << rep.body;
            rep.file = path;
        }
        pruneReports();
    } catch (...) {
    }
    return rep;
}

void pruneReports()
{
    try {
        std::error_code ec;
        std::vector<std::filesystem::path> files;
        for (const auto& entry : std::filesystem::directory_iterator(kCrashDir, ec)) {
            if (ec) {
                break;
            }
            const std::wstring name = entry.path().filename().wstring();
            if (name.rfind(L"report-", 0) == 0) {
                files.push_back(entry.path());
            }
        }
        if (files.size() <= kMaxPending) {
            return;
        }
        std::sort(files.begin(), files.end());
        for (size_t i = 0; i + kMaxPending < files.size(); ++i) {
            std::filesystem::remove(files[i], ec);
        }
    } catch (...) {
    }
}

// ---------- 会话标记(闪退识别)----------

std::filesystem::path sessionPath()
{
    return std::filesystem::path(kCrashDir) / "session.json";
}

bool processAlive(unsigned long pid)
{
    if (pid == 0) {
        return false;
    }
    HANDLE h = OpenProcess(SYNCHRONIZE, FALSE, pid);
    if (!h) {
        return false;
    }
    const DWORD w = WaitForSingleObject(h, 0);
    CloseHandle(h);
    return w == WAIT_TIMEOUT;
}

void writeSessionMarker()
{
    try {
        ensureCrashDir();
        json s = json::object();
        s["pid"] = static_cast<unsigned long>(GetCurrentProcessId());
        s["version"] = ccgsl::appVersion();
        s["start"] = nowText();
        std::ofstream out(sessionPath(), std::ios::binary | std::ios::trunc);
        if (out) {
            out << s.dump(2);
        }
    } catch (...) {
    }
}

json readJson(const std::filesystem::path& p)
{
    try {
        std::ifstream in(p, std::ios::binary);
        if (!in) {
            return json::object();
        }
        json j;
        in >> j;
        return j;
    } catch (...) {
        return json::object();
    }
}

// 上次会话是否异常结束?是则提示用户反馈(带上次的日志尾部)。
void reportPreviousAbnormalExit()
{
    try {
        const auto p = sessionPath();
        std::error_code ec;
        if (!std::filesystem::exists(p, ec)) {
            return;
        }
        const json s = readJson(p);
        const unsigned long pid = static_cast<unsigned long>(jget(s, "pid", 0));
        const std::string start = jget(s, "start", std::string());
        std::filesystem::remove(p, ec);
        if (processAlive(pid)) {
            return;  // 上一个实例还在跑(多实例/重启),不算异常
        }
        // 崩溃钩子已经就这一次弹过窗时不再重复提示。
        const long long now = nowMs();
        if (now - g_lastCrashReportMs.load() < 10 * 60 * 1000) {
            return;
        }
        g_startupReport = captureReport(
            "abnormal-exit", "", "上次运行于 " + start + " 开始,结束时进程直接消失。", 0,
            false, "");
        g_hasStartupReport.store(true);
    } catch (...) {
    }
}

// ---------- 看门狗 ----------

std::string threadList()
{
    std::ostringstream ss;
    const HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
    if (snap == INVALID_HANDLE_VALUE) {
        return std::string();
    }
    THREADENTRY32 te{ sizeof(te) };
    int n = 0;
    if (Thread32First(snap, &te)) {
        do {
            if (te.th32OwnerProcessID == GetCurrentProcessId()) {
                ss << "tid=" << te.th32ThreadID << " basePri=" << te.tpBasePri << "\n";
                ++n;
            }
        } while (Thread32Next(snap, &te));
    }
    CloseHandle(snap);
    return "线程数 " + std::to_string(n) + ":\n" + ss.str();
}

void startWatchdog()
{
    if (g_watchdogStarted.exchange(true)) {
        return;
    }
    std::thread([] {
        CCGSL_LOG_INFO("crashreport: 看门狗线程已启动 tid="
                       + std::to_string(GetCurrentThreadId()));
        long long lastTraceMs = 0;
        while (!g_watchdogStop.load()) {
            for (int i = 0; i < 20 && !g_watchdogStop.load(); ++i) {
                std::this_thread::sleep_for(std::chrono::milliseconds(100));
            }
            if (!devModeOn()) {
                continue;
            }
            const long long beat = g_lastUiBeatMs.load();
            if (beat == 0) {
                continue;  // UI 还没起来
            }
            const long long idle = nowMs() - beat;
            // 每 10 秒留一行"我还在看着"的痕迹(idle 超过 3 秒才记):
            // 没有它就无法区分"看门狗没跑"和"跑了但没到阈值"。
            if (idle > 1000 && nowMs() - lastTraceMs > 10000) {
                lastTraceMs = nowMs();
                CCGSL_LOG_INFO("crashreport: 看门狗 idle=" + std::to_string(idle)
                               + "ms(阈值 " + std::to_string(kWatchdogStallMs) + "ms)");
            }
            if (idle < kWatchdogStallMs) {
                continue;
            }
            const long long last = g_lastHangNotifiedMs.load();
            if (last != 0 && nowMs() - last < kHangQuietMs) {
                continue;  // 同一场卡死只提示一次
            }
            g_lastHangNotifiedMs.store(nowMs());
            const Report rep = captureReport(
                "hang", "ui-stall",
                "界面已超过 " + std::to_string(idle / 1000)
                    + " 秒没有响应(看门狗判定,可能仍处于卡死状态)。",
                idle, true, threadList());
            CCGSL_LOG_CRITICAL("crashreport: 检测到界面卡死 " + std::to_string(idle) + "ms");
            showDialog(rep);
        }
    }).detach();
}

}  // namespace

// ---------- 对外接口 ----------

void install()
{
    if (g_installed.exchange(true)) {
        return;
    }
    if (!devModeOn()) {
        return;  // 开发模式关闭:不写标记、不起线程,保持原样
    }
    ensureCrashDir();
    reportPreviousAbnormalExit();
    writeSessionMarker();
    std::atexit([] { markCleanExit(); });
    startWatchdog();
    CCGSL_LOG_INFO("crashreport: 探针已启用(仅本机记录与弹窗,不自动上传)");
}

void setDialogHook(DialogHook hook)
{
    std::lock_guard<std::mutex> lock(g_stateMutex);
    g_dialogHook = std::move(hook);
}

void showStartupReportIfAny()
{
    if (!g_hasStartupReport.exchange(false)) {
        return;
    }
    showDialog(g_startupReport);
}

void markCleanExit()
{
    try {
        std::error_code ec;
        std::filesystem::remove(sessionPath(), ec);
    } catch (...) {
    }
}

void onCrash(unsigned long code, const std::string& detail)
{
    if (!devModeOn()) {
        return;
    }
    // 同一次崩溃可能同时被 VEH(硬故障)和未处理异常过滤器看到 —— 3 秒内
    // 同一个异常码只记一条/只弹一次窗。
    const long long now = nowMs();
    if (g_lastCrashCode.load() == code && now - g_lastCrashReportMs.load() < 3000) {
        return;
    }
    g_lastCrashCode.store(code);
    g_lastCrashReportMs.store(now);
    char buf[32] = {};
    std::snprintf(buf, sizeof(buf), "0x%08lX", code);
    std::ostringstream ss;
    void* frames[40];
    const USHORT n = CaptureStackBackTrace(0, 40, frames, nullptr);
    for (USHORT i = 0; i < n; ++i) {
        ss << "  " << frames[i] << "\n";
    }
    // 只落盘:窗口由 AppCrashDetail 的崩溃弹窗统一弹(它也在崩溃线程上,
    // 两边都弹会出现两个窗口)。
    captureReport("crash", buf, detail, 0, true, ss.str());
}

void onFatalFault(unsigned long code, const std::string& detail)
{
    onCrash(code, detail);
}

void onTerminate(const std::string& detail)
{
    if (!devModeOn()) {
        return;
    }
    std::ostringstream ss;
    void* frames[40];
    const USHORT n = CaptureStackBackTrace(0, 40, frames, nullptr);
    for (USHORT i = 0; i < n; ++i) {
        ss << "  " << frames[i] << "\n";
    }
    captureReport("terminate", "std::terminate", detail, 0, true, ss.str());
}

void onUiHeartbeat()
{
    g_lastUiBeatMs.store(nowMs());
}

void onUiStall(long long stallMs)
{
    if (!devModeOn() || stallMs < kUiStallLogMs) {
        return;
    }
    // ≥10 秒的卡死是异常,恢复后弹一次反馈窗(更久的卡死由看门狗在卡住时弹;
    // 两条路径共用 kHangQuietMs 静默期,不会弹两个窗)。
    const bool severe = stallMs >= kUiStallDialogMs;
    const long long last = g_lastHangNotifiedMs.load();
    const bool quiet = last != 0 && nowMs() - last < kHangQuietMs;
    if (!severe || quiet) {
        captureReport("hang", "ui-stall",
                      "界面被阻塞 " + std::to_string(stallMs) + " 毫秒后恢复(仅留档)。",
                      stallMs, false, "");
        CCGSL_LOG_WARNING("crashreport: 界面卡顿 " + std::to_string(stallMs) + "ms 已恢复");
        return;
    }
    g_lastHangNotifiedMs.store(nowMs());
    const Report rep = captureReport(
        "hang", "ui-stall",
        "界面刚刚卡死 " + std::to_string(stallMs / 1000) + " 秒(现已恢复)。",
        stallMs, true, std::string());
    CCGSL_LOG_WARNING("crashreport: 界面卡死 " + std::to_string(stallMs) + "ms 已恢复,弹窗提示");
    showDialog(rep);
}

void devBlockUi(long long ms)
{
    if (ms <= 0 || ms > 120000) {
        return;
    }
    CCGSL_LOG_WARNING("dev: 故意阻塞 UI 线程 " + std::to_string(ms) + "ms");
    Sleep(static_cast<DWORD>(ms));
}

int pendingCount()
{
    try {
        std::error_code ec;
        int n = 0;
        for (const auto& entry : std::filesystem::directory_iterator(kCrashDir, ec)) {
            if (ec) {
                break;
            }
            const std::wstring name = entry.path().filename().wstring();
            if (name.rfind(L"report-", 0) == 0) {
                ++n;
            }
        }
        return n;
    } catch (...) {
        return 0;
    }
}

std::string redactText(const std::string& text)
{
    std::string out = text;
    const std::string profile = envUtf8(L"USERPROFILE");
    if (profile.size() > 3) {
        size_t pos = 0;
        while ((pos = out.find(profile, pos)) != std::string::npos) {
            out.replace(pos, profile.size(), "C:\\Users\\<用户>");
            pos += 14;
        }
    }
    const struct {
        const wchar_t* key;
        const char* repl;
    } kNames[] = { { L"USERNAME", "<用户名>" }, { L"COMPUTERNAME", "<主机名>" } };
    for (const auto& n : kNames) {
        const std::string v = envUtf8(n.key);
        if (v.size() < 3) {
            continue;
        }
        size_t pos = 0;
        while ((pos = out.find(v, pos)) != std::string::npos) {
            out.replace(pos, v.size(), n.repl);
            pos += 4;
        }
    }
    return maskIdentifiers(std::move(out));
}

bool copyToClipboard(const std::string& utf8Text)
{
    try {
        if (!OpenClipboard(nullptr)) {
            return false;
        }
        EmptyClipboard();
        const std::wstring wide = utf8ToWide(utf8Text);
        const size_t bytes = (wide.size() + 1) * sizeof(wchar_t);
        HGLOBAL mem = GlobalAlloc(GMEM_MOVEABLE, bytes);
        if (!mem) {
            CloseClipboard();
            return false;
        }
        if (void* dst = GlobalLock(mem)) {
            memcpy(dst, wide.c_str(), bytes);
            GlobalUnlock(mem);
            SetClipboardData(CF_UNICODETEXT, mem);
        }
        CloseClipboard();
        return true;
    } catch (...) {
        return false;
    }
}

void openIssuePage()
{
    try {
        ShellExecuteW(nullptr, L"open", utf8ToWide(kIssueUrl).c_str(), nullptr, nullptr,
                      SW_SHOWNORMAL);
    } catch (...) {
    }
}

}  // namespace crashreport
}  // namespace ccgsl
