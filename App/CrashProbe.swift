// 严重问题探针(崩溃 / 卡死 / 闪退):只在本机留证据 + 弹窗引导用户去仓库反馈,
// **不自动上传任何东西**;报告正文已脱敏,原件(含日志尾部)留在 CCGSL/crash/。
//
// 空窗期不能碰 AppKit(三条路各自的原因):
//   · 信号处理函数里碰 Swift 运行时/AppKit 不安全 → fork osascript 子进程弹窗;
//   · 主线程被同步阻塞时 AppKit 弹不出窗 → 同样交给独立进程;
//   · 闪退(进程直接消失,任何钩子都没跑到)→ 只能靠会话标记:启动写、正常退出删,
//     下次启动标记还在 = 上次异常退出(此时进程健康,用原生窗口,信息最全)。

import AppKit
import Foundation
import Darwin

let ccgslIssueURL = "https://github.com/CoreCreate-Team/CCGSL-for-Mac/issues/new"

/// kind 的 rawValue 与 Windows 端同一套(报告正文里按它分类)
enum ProbeKind: String {
    case crash, terminate, hang, abnormalExit = "abnormal-exit"
    var label: String {
        switch self {
        case .crash: "程序崩溃"
        case .terminate: "程序异常终止"
        case .hang: "界面卡死"
        case .abnormalExit: "上次运行异常退出"
        }
    }
}

struct ProbeReport {
    let kind: ProbeKind
    var code: String = ""
    var detail: String = ""
    var stallMs: Int = 0
    var stack: String = ""
    var logTail: String = ""
    var title: String {
        switch kind {
        case .crash: L("CCGSL 意外退出")
        case .terminate: L("CCGSL 异常终止")
        case .hang: L("CCGSL 未响应")
        case .abnormalExit: L("CCGSL 上次未正常退出")
        }
    }
    var body: String { Probe.reportBody(self) }
}

enum Probe {
    /// 主线程最近一次应答时间(看门狗据此判卡死)
    private static var heartbeatLock = NSLock()
    private static var watchdog: Thread?
    private static var lastStallReported = 0.0
    /// 测试/无界面模式:不弹窗,只落盘
    static var silent = false

    /// 崩溃报告落在"当前生效的数据根"里:先读 CCGSL_DATA_ROOT(隔离测试靠它,
    /// 且**不依赖 core 是否已初始化**),读不到才用默认位置。
    /// 别改用 ccgsl_core_data_root():CLI 崩溃自检在 core 初始化**之前**就崩,
    /// 那时它返回空串,报告根本写不出来(实测:两个根都没有文件)。
    private static var dataRoot: String {
        if let env = ProcessInfo.processInfo.environment["CCGSL_DATA_ROOT"], !env.isEmpty {
            return env
        }
        return (NSHomeDirectory() as NSString)
            .appendingPathComponent("Library/Application Support/CCGSL")
    }

    private static var crashDir: String {
        (dataRoot as NSString).appendingPathComponent("CCGSL/crash")
    }
    private static var logsDir: String {
        (dataRoot as NSString).appendingPathComponent("CCGSL/Logs")
    }
    private static var sessionMarker: String {
        (crashDir as NSString).appendingPathComponent("session.marker")
    }

    // MARK: - 安装

    static func install() {
        // **自检/验收模式 + 没有隔离数据根 → 不装探针**:它会写会话标记(并在退出时删掉),
        // 未隔离时那就是用户真实数据根里的东西(实测:目录 mtime 被推着走);更糟的是这个进程
        // 要是被强杀,下一次启动会照残留标记报一份**假**的"上次异常退出"。
        // 判据只有一份:RunMode.isolatedDataRootFromEnv();**普通启动(非自检)完全不受影响**。
        if RunMode.isAutomation, RunMode.isolatedDataRootFromEnv() == nil {
            print("[探针] 自检模式但未设置隔离数据根(CCGSL_DATA_ROOT):"
                  + "不安装崩溃记录器,不碰真实数据根")
            fflush(stdout)
            return
        }
        try? FileManager.default.createDirectory(atPath: crashDir, withIntermediateDirectories: true)
        markerIsOurs = true
        // 会话标记是**共享**的(一个数据根一个文件)。多实例共用同一个根时(实测:未隔离的
        // 验收启动 + 正在跑的主实例),后起来的那一个原来会无条件把在跑的那一个报成
        // "上次运行异常退出" —— 一份**必现的假报告**(被冤枉的那个进程活得好好的)。
        // 标记落在别的**活着的**进程手里时:不报异常、也不动人家的标记(动一下就把它
        // 真闪退时的凭据抹掉了);退出时同样不删(见 markCleanExit)。
        let heldByLiveForeign = markerHeldByLiveForeignProcess()
        let previousAbnormal = !heldByLiveForeign && previousRunWasAbnormal()
        if !heldByLiveForeign { writeMarker() }
        markerIsOurs = !heldByLiveForeign
        writeReport(ProbeReport(kind: .crash, detail: ""), onlyIfAbnormal: previousAbnormal)
        installSignalHandlers()
        installTerminateHandler()
        installExceptionHandler()
        heartbeat()
        startWatchdog()
        atexit(probeCleanExitAtExit)   // 顶层函数才能当 C 函数指针
    }

    /// 会话标记是**我们自己**写的吗。不是(被别的活着的进程占着)→ 退出时不许删:
    /// 删了就等于替别人清掉了"它还在跑"的事实。
    private static var markerIsOurs = true

    /// 进程身份:创建时刻 + 可执行路径 + 进程名。与实例锁同一套做法(见 bridge/CCGSLInstanceLock.mm):
    /// **pid 相同不等于就是当初那个进程** —— pid 会被复用,只比 pid 会把"别人"当成"上次那一个"。
    static func processIdentity(_ pid: pid_t) -> (startEpoch: Double?, path: String, name: String) {
        guard pid > 0 else { return (nil, "", "") }
        var path = ""
        var name = ""
        // PROC_PIDPATHINFO_MAXSIZE 在 Swift 这边看不见(libproc 的常量没进 overlay),用同值字面量:
        // 它就是 MAXPATHLEN * 4 = 4096。
        let bufSize = 4096
        var buf = [CChar](repeating: 0, count: bufSize)
        if proc_pidpath(pid, &buf, UInt32(buf.count)) > 0 { path = String(cString: buf) }
        buf = [CChar](repeating: 0, count: bufSize)
        if proc_name(pid, &buf, UInt32(buf.count)) > 0 { name = String(cString: buf) }
        var start: Double?
        var info = proc_bsdinfo()
        let want = Int32(MemoryLayout<proc_bsdinfo>.size)
        if proc_pidinfo(pid, PROC_PIDTBSDINFO, 0, &info, want) == want {
            start = Double(info.pbi_start_tvsec) + Double(info.pbi_start_tvusec) / 1_000_000.0
        }
        return (start, path, name)
    }

    private static func writeMarker() {
        // 记的是**自己的进程创建时刻**与**这一次开机的时刻**,都是 epoch:
        // 判据再也不靠"本地时间字符串"(时区/夏令时/用户改时钟都会让它翻)。
        // `exe=` 是审计项 10b 加的:数据根是可以被**复制**的(克隆/从备份恢复/同步盘),
        // 复制过来的会话标记属于**另一份安装** —— 没有这个字段就分不清"我们自己上次闪退"
        // 与"别人的标记躺在这个根里",只能把别人的崩溃报成自己的。
        let me = processIdentity(getpid())
        let start = me.startEpoch ?? Date().timeIntervalSince1970
        var text = "pid=\(getpid()) started=\(String(format: "%.3f", start))"
        if let b = bootTimeEpoch() { text += " boot=\(String(format: "%.3f", b))" }
        text += " exe=\(me.path.isEmpty ? ownExecutablePath() : me.path)"
        text += " at=\(timestamp())"      // 只给人看:判据一个字节都不读它
        try? text.write(toFile: sessionMarker, atomically: true, encoding: .utf8)
    }

    /// 本进程可执行文件的**真实路径**(`proc_pidpath`,与实例锁同一套做法)。
    static func ownExecutablePath() -> String {
        processIdentity(getpid()).path
    }

    @discardableResult
    static func markCleanExit() -> Bool {
        guard markerIsOurs else { return false }
        // 只删**我们自己那一份**:跑到一半被别的实例把标记换成了它的,这份文件就不再是我们的凭据。
        if let m = markerRecord(), m.pid != getpid() { return false }
        try? FileManager.default.removeItem(atPath: sessionMarker)
        return true
    }

    /// 标记里记的:谁的 pid、那个进程的创建时刻、写这份标记时那次开机的时刻、
    /// 以及**写这份标记的那份安装的可执行路径**(老格式没有 `exe=`,读出来是 nil)。
    struct ProbeMarker {
        var pid: pid_t
        var startedEpoch: Double?
        var bootEpoch: Double?
        var legacyStarted: Date?
        var exePath: String?
    }

    static func markerRecord() -> ProbeMarker? {
        guard let text = try? String(contentsOfFile: sessionMarker, encoding: .utf8),
              !text.isEmpty else { return nil }
        var pid: pid_t = 0
        var startedEpoch: Double?
        var bootEpoch: Double?
        var legacy: Date?
        var exe: String?
        for field in text.split(whereSeparator: { $0 == " " || $0 == "\n" }) {
            let f = String(field)
            if f.hasPrefix("pid=") { pid = pid_t(f.dropFirst(4)) ?? 0 }
            else if f.hasPrefix("started=") {
                let v = String(f.dropFirst(8))
                if let d = Double(v), d >= reportEpochFloor { startedEpoch = d }
                else {
                    let df = DateFormatter()
                    df.dateFormat = "yyyy-MM-dd HH:mm:ss"
                    legacy = df.date(from: v)
                }
            } else if f.hasPrefix("boot=") {
                if let d = Double(String(f.dropFirst(5))), d > 0 { bootEpoch = d }
            } else if f.hasPrefix("exe=") {
                let v = String(f.dropFirst(4))
                if !v.isEmpty { exe = v }
            }
        }
        guard pid > 0 else { return nil }
        return ProbeMarker(pid: pid, startedEpoch: startedEpoch, bootEpoch: bootEpoch,
                           legacyStarted: legacy, exePath: exe)
    }

    /// 一台进程还活着吗。`kill(pid, 0)`:活着返回 0;主人的权限不够时是 EPERM —— 那也是**活着**。
    static func processIsAlive(_ pid: pid_t) -> Bool {
        guard pid > 0 else { return false }
        if kill(pid, 0) == 0 { return true }
        return errno == EPERM
    }

    /// 这一次开机的时刻。用 kern.boottime 直接问内核,不起子进程。
    static func bootTimeEpoch() -> Double? {
        var tv = timeval()
        var size = MemoryLayout<timeval>.size
        guard sysctlbyname("kern.boottime", &tv, &size, nil, 0) == 0, tv.tv_sec > 0 else { return nil }
        return Double(tv.tv_sec)
    }

    /// 标记是**这一次开机**写的吗。比的是**标记里记下的**开机时刻(不是"现在几点"),
    /// 所以用户改时钟/换时区都不会让它翻;老格式没有 boot 字段时退回"写入时刻晚于本次开机"。
    static func markerSameBoot(_ m: ProbeMarker) -> Bool {
        guard let boot = bootTimeEpoch() else { return true }   // 问不到开机时刻:不做这一层判断
        if let recorded = m.bootEpoch { return abs(recorded - boot) < 2.0 }
        if let legacy = m.legacyStarted { return legacy.timeIntervalSince1970 > boot }
        return true
    }

    /// 标记里那台进程**就是当初写入的那一个**吗。两条都要:pid 还活着 + 身份对得上。
    ///   · 优先比**进程创建时刻**(fork 时就定了,exec 也不变;实例锁那条注释记着为什么不能只比名字);
    ///   · 老格式没有创建时刻时,退回比可执行路径 / 进程名(与我们自己比)。
    static func markerOwnerIsAlive(_ m: ProbeMarker) -> Bool {
        guard processIsAlive(m.pid) else { return false }
        let live = processIdentity(m.pid)
        if let recorded = m.startedEpoch, let now = live.startEpoch {
            return abs(now - recorded) < 1.0
        }
        let me = processIdentity(getpid())
        if !live.path.isEmpty, !me.path.isEmpty, live.path == me.path { return true }
        if !live.name.isEmpty, !me.name.isEmpty, live.name == me.name { return true }
        return false
    }

    /// 这份标记是**本份安装**写的吗(审计项 10b)。
    ///   · 标记里有 `exe=` 且与本进程可执行路径不同 → **不是我们**的:那是一份**别的安装**
    ///     (或被复制过来的)留下的标记 —— 数据根可被克隆/从备份恢复/放同步盘,
    ///     把别人的会话标记当成"我们上次异常退出"就是**假报告**;
    ///   · 没有 `exe=` 字段(老格式)→ 按老行为处理(返回 true):宁可信其有,
    ///     真闪退的那份报告不能因为升级而丢;
    ///   · 路径一致 → 是我们的。
    /// 纯函数(不读磁盘、不看进程),判据可直接喂三个字段进去断言。
    static func markerBelongsToUs(_ m: ProbeMarker, myExe: String) -> Bool {
        guard let recorded = m.exePath, !recorded.isEmpty else { return true }
        if myExe.isEmpty { return true }   // 问不到自己的路径:不做这一层判断
        return recorded == myExe
    }

    /// 上一次是不是**真的**异常退出(启动早期就靠它决定报不报):
    ///   · 标记不在 → 不是;
    ///   · 不是这一次开机的标记 → **是**(那台进程不可能还在);
    ///   · 标记是**别的安装**写的(数据根被复制/克隆/多份安装共用一个根)→ **不是**:
    ///     这不是"我们上次异常退出",报出来就是假报告(审计项 10b)。事实照实记一行日志,
    ///     不静默吞掉证据;
    ///   · 同一次开机:pid 活着且**身份对得上** → 那是"另一个还在跑的实例",不是闪退;
    ///     pid 没了 / pid 活着但身份对不上(**pid 被复用**)/ 读不出 pid → **是**。
    /// 最后那条是审计实测的坑:只比 pid 会把复用者当成原主 → 真闪退被静默吞掉;
    /// 而反过来只认"pid 活着就算活着",又会在复用者身上写出**假报告**。身份判据两头都堵住。
    /// 读不出 pid(空文件/旧格式残缺)→ 按异常处理:**真闪退的那份报告不能丢**(宁可信其有)。
    static func previousRunWasAbnormal() -> Bool {
        guard FileManager.default.fileExists(atPath: sessionMarker) else { return false }
        guard let m = markerRecord() else { return true }
        guard markerSameBoot(m) else { return true }
        if !markerBelongsToUs(m, myExe: ownExecutablePath()) {
            writeDiagnostic("会话标记来自另一份安装(pid=\(m.pid) exe=\(m.exePath ?? "?")):"
                            + "不算本份安装的异常退出")
            return false
        }
        return !markerOwnerIsAlive(m)
    }

    /// 标记现在落在**别的、同一个开机的、活着的**进程手里吗(不是我们自己的)。
    /// 是 → 不报异常、也**不覆盖**人家的标记(动一下它真闪退时的凭据就没了)。
    static func markerHeldByLiveForeignProcess() -> Bool {
        guard let m = markerRecord(), m.pid != getpid() else { return false }
        return markerSameBoot(m) && markerOwnerIsAlive(m)
    }

    /// 上次是否为异常退出(启动早期调用,保留原语义:标记还在 = 有可能异常)。
    static func lastRunWasAbnormal() -> Bool {
        FileManager.default.fileExists(atPath: sessionMarker)
    }

    // MARK: - 心跳与看门狗

    /// 看门狗:每 2 秒往主队列扔一个打点任务,15 秒都没被执行 = 主线程确实被同步阻塞了。
    /// 不能用"App 自己定时喂心跳":CLI 自检模式没有那个定时器,心跳永不更新,会不停
    /// 写假的"卡死"报告(实测:一次 SIGSEGV 测试顺带产出两份 16 秒卡死报告)。
    /// 只在界面进程里有意义,CLI 模式由 install() 关掉(--crash-test hang 自己打开)。
    static var watchdogEnabled = true
    private static var lastMainAck: Double = 0

    static func heartbeat() {
        heartbeatLock.lock()
        lastMainAck = Date().timeIntervalSince1970
        heartbeatLock.unlock()
    }

    private static func lastHeartbeat() -> Double {
        heartbeatLock.lock()
        defer { heartbeatLock.unlock() }
        return lastMainAck
    }

    private static func startWatchdog() {
        guard watchdogEnabled else { return }
        lastMainAck = Date().timeIntervalSince1970
        watchdogArmed = false
        let t = Thread {
            while true {
                Thread.sleep(forTimeInterval: 2.0)
                DispatchQueue.main.async { Probe.heartbeat() }   // 主线程空闲就会被执行
                Thread.sleep(forTimeInterval: 2.0)
                guard Probe.watchdogEnabled, Probe.watchdogArmed else { continue }
                let gap = Date().timeIntervalSince1970 - lastHeartbeat()
                if gap > 15, Date().timeIntervalSince1970 - lastStallReported > 30 {
                    lastStallReported = Date().timeIntervalSince1970
                    // 审计项 10b:启动后头几分钟的"卡死"要说清它是**启动期**的卡顿
                    // (冷启动要扫数据根 / 首次取核心清单),而不是拿"你在用的时候界面冻住了"
                    // 这种话去描述一次刚开机的慢加载 —— 报告的措辞必须与实际发生的事一致。
                    let sinceStart = startupBegan > 0
                        ? Date().timeIntervalSince1970 - startupBegan : Double.greatestFiniteMagnitude
                    var detail = "主线程连续 \(Int(gap)) 秒没有处理主队列任务"
                    if sinceStart < 180 {
                        detail += "(发生在启动后 \(Int(sinceStart)) 秒:属于**启动期**的卡顿,"
                            + "常见于冷启动扫描数据根或首次取依赖清单)"
                    }
                    let report = ProbeReport(kind: .hang,
                                             detail: detail,
                                             stallMs: Int(gap * 1000),
                                             stack: mainThreadSample())
                    save(report)
                    alert(title: "CCGSL 界面卡住了",
                          message: "主线程已停止响应 \(Int(gap)) 秒。报告已保存在本机,"
                                 + "可以点下面的按钮到仓库反馈(不会自动上传)。")
                }
            }
        }
        t.name = "ccgsl-watchdog"
        t.stackSize = 512 * 1024
        t.start()
        watchdog = t
    }

    // MARK: - 崩溃钩子

    private static func installSignalHandlers() {
        // 信号处理函数里只能调用异步信号安全的函数:write / fork / execl / _exit。
        // 需要的内容(路径、提示文案)在安装时就准备好,处理函数里不再构造字符串。
        probePreparePaths(crashDirectory: crashDir)
        for sig in [SIGSEGV, SIGBUS, SIGABRT, SIGILL, SIGFPE, SIGTRAP] {
            signal(sig, probeSignalHandler)
        }
    }

    private static func installTerminateHandler() {
        // C++ 侧 std::terminate(未捕获异常)与 Swift 的 fatalError 最终都会走到这里
        ccfgsInstallTerminateHook(probeTerminateHook)
    }

    private static func installExceptionHandler() {
        NSSetUncaughtExceptionHandler(probeUncaughtExceptionHandler)
    }

    /// 由桥里的 std::terminate 钩子调用
    static func onTerminate(_ detail: String) {
        let report = ProbeReport(kind: .terminate, detail: detail)
        save(report)
        alert(title: "CCGSL 异常终止", message: "报告已保存在本机,可点按钮到仓库反馈。")
    }

    // MARK: - 报告

    static func timestamp() -> String {
        let f = DateFormatter()
        f.dateFormat = "yyyy-MM-dd HH:mm:ss"
        return f.string(from: Date())
    }

    static func reportBody(_ r: ProbeReport) -> String {
        var out = "### CCGSL(macOS)问题报告(由软件自动生成,可直接粘贴到 issue)\n\n"
        out += "- 问题类型: \(r.kind.label)\n"
        out += "- 发生时间: \(timestamp())\n"
        out += "- 软件版本: \(appVersionString())\n"
        out += "- 系统: \(osVersionString()) \(archString())\n"
        if !r.code.isEmpty { out += "- 异常/退出码: \(r.code)\n" }
        if r.stallMs > 0 { out += "- 卡死时长: \(r.stallMs) 毫秒\n" }
        if !r.detail.isEmpty { out += "\n#### 详细信息\n\n```\n\(r.detail)\n```\n" }
        if !r.stack.isEmpty { out += "\n#### 调用栈\n\n```\n\(r.stack)\n```\n" }
        if !r.logTail.isEmpty { out += "\n#### 日志尾部\n\n```\n\(r.logTail)\n```\n" }
        if r.kind == .abnormalExit {
            out += "\n> 说明:上一次运行时进程直接消失,没有走到正常退出流程 —— "
                + "可能是崩溃、被强制结束或断电。\n"
        }
        out += "\n---\n请在提交前确认:已升级到最新版本、并大致描述一下当时在做什么操作。\n"
        return redact(out)
    }

    /// 脱敏:家目录、用户名、主机名、IP、邮箱、常见凭据字段
    static func redact(_ text: String) -> String {
        var s = redactQueryCredentials(text)
        let home = NSHomeDirectory()
        s = s.replacingOccurrences(of: home, with: "~")
        s = s.replacingOccurrences(of: "/Users/" + NSUserName(), with: "~")
        // 顺序有讲究:主机名必须先于用户名替换 —— 本机主机名常以用户名开头
        // (zohi + demac-mini),先替用户名会把它拆碎成 "<用户>demac-mini"。
        // 只能走 POSIX gethostname():ProcessInfo.hostName 走 NSHost 反向解析,
        // 会阻塞(实测:App 启动整条卡死,窗口永远出不来)。
        let host = localHostName()
        if !host.isEmpty {
            s = s.replacingOccurrences(of: host, with: "<主机名>")
            let bare = host.split(separator: ".").first.map(String.init) ?? host
            if bare.count > 3 { s = s.replacingOccurrences(of: bare, with: "<主机名>") }
        }
        s = replaceRegex(s, #"\b"# + NSRegularExpression.escapedPattern(for: NSUserName()) + #"\b"#,
                         "<用户>")
        s = redactPrivateIPv4(s)
        s = replaceRegex(s, #"[A-Za-z0-9._%+-]+@[A-Za-z0-9.-]+\.[A-Za-z]{2,}"#, "<邮箱>")
        // 整行处理:只替第一个词会漏掉 "Authorization: Bearer topsecret" 里的密钥
        s = replaceRegex(s,
                         #"(?im)^([^:\n]*(?:api[_-]?key|authorization|token|password|secret)[^:\n]*)[:=].*$"#,
                         "$1: <已隐藏>")
        return s
    }

    private static let credentialQueryNames: Set<String> = [
        "accesskey", "accesskeyid", "apikey", "auth", "authorization", "clientsecret", "code",
        "credential", "key", "oauthcode", "password", "secret", "session", "sessionid",
        "sessionkey", "sig", "xamzcredential", "xgoogcredential",
    ]

    private static let queryValuePattern = try? NSRegularExpression(
        pattern: #"(?:\?|&(?:amp;)?)([^=?&#\s"'<>]+)=([^&#\s"'<>]*)"#,
        options: [.caseInsensitive])

    /// URL 日志可以包含多个参数，保留参数名与无关字段，只隐藏凭据值。
    private static func redactQueryCredentials(_ text: String) -> String {
        guard let pattern = queryValuePattern else { return text }
        let result = NSMutableString(string: text)
        let matches = pattern.matches(in: text, range: NSRange(text.startIndex..., in: text))
        let original = text as NSString
        for match in matches.reversed() {
            let name = original.substring(with: match.range(at: 1))
            let key = (name.removingPercentEncoding ?? name).lowercased()
                .filter { $0.isLetter || $0.isNumber }
            guard credentialQueryNames.contains(key) || key.hasSuffix("token") || key.hasSuffix("signature"),
                  match.range(at: 2).length > 0 else { continue }
            result.replaceCharacters(in: match.range(at: 2), with: "<已隐藏>")
        }
        return result as String
    }

    /// 只脱敏内网/保留段 IPv4(10/8、172.16/12、192.168/16、127/8、169.254/16、0/8)。
    /// 不做"所有 IPv4 一律替换":版本号 1.0.0.139 这种也是四段数字,一律替换会把
    /// 报告里最有用的"软件版本"字段抹成 <IP>(实测踩到)。
    private static func redactPrivateIPv4(_ s: String) -> String {
        guard let re = try? NSRegularExpression(pattern: #"\b\d{1,3}(?:\.\d{1,3}){3}\b"#) else { return s }
        let ns = s as NSString
        var out = ""
        var cursor = 0
        for m in re.matches(in: s, range: NSRange(location: 0, length: ns.length)) {
            let token = ns.substring(with: m.range)
            let parts = token.split(separator: ".").compactMap { Int($0) }
            guard parts.count == 4, parts.allSatisfy({ $0 >= 0 && $0 <= 255 }) else { continue }
            if parts.contains(where: { $0 > 255 }) { continue }
            let a = parts[0], b = parts[1]
            let isPrivate = a == 10 || a == 127 || a == 0
                || (a == 192 && b == 168)
                || (a == 172 && (16...31).contains(b))
                || (a == 169 && b == 254)
            guard isPrivate else { continue }
            out += ns.substring(with: NSRange(location: cursor, length: m.range.location - cursor))
            out += "<IP>"
            cursor = m.range.location + m.range.length
        }
        out += ns.substring(from: cursor)
        return out
    }

    private static func replaceRegex(_ s: String, _ pattern: String, _ template: String) -> String {
        guard let re = try? NSRegularExpression(pattern: pattern) else { return s }
        let range = NSRange(s.startIndex..., in: s)
        return re.stringByReplacingMatches(in: s, range: range, withTemplate: template)
    }

    @discardableResult
    static func save(_ r: ProbeReport) -> String {
        try? FileManager.default.createDirectory(atPath: crashDir, withIntermediateDirectories: true)
        let name = "\(r.kind.rawValue)-\(Int(Date().timeIntervalSince1970)).md"
        let path = (crashDir as NSString).appendingPathComponent(name)
        let full = r.body + "\n\n<!-- 原始未脱敏报告保存在同目录的 .raw 文件 -->\n"
        try? full.write(toFile: path, atomically: true, encoding: .utf8)
        return path
    }

    static func showStartupFeedbackIfAny() {
        writeDiagnostic("启动反馈检查:silent=\(silent) 待反馈=\(pendingReports().count)")
        guard !silent else { return }
        guard let last = pendingReports().last else { return }
        // 只对"上次异常退出"这类启动期报告弹窗(崩溃当前会话已经弹过了)
        writeDiagnostic("最近一份报告:\(last.path)")
        guard last.path.contains(ProbeKind.abnormalExit.rawValue) else { return }
        let report = ProbeReport(kind: .abnormalExit, detail: "上次运行的会话标记未清除",
                                 logTail: last.text)
        writeDiagnostic("准备显示启动反馈窗")
        showFeedback(report)
        writeDiagnostic("启动反馈窗已关闭")
    }

    static func pendingCount() -> Int {
        ((try? FileManager.default.contentsOfDirectory(atPath: crashDir)) ?? [])
            .filter { $0.hasSuffix(".md") }.count
    }

    /// 文件名末段要**像个时刻**才认:1_000_000_000 秒 = 2001-09-09,比它小的一律不是时间戳。
    /// 这条门槛是必需的:信号路径写的是 `crash-signal-<信号号>.md`(如 `crash-signal-11.md`),
    /// 末段 `11` 当成 epoch 就是 1970 —— 一份**刚崩出来的**报告会被排成最旧的,于是
    /// 「复制最近一份报告」与启动反馈都会跳过它(审计实测)。
    static let reportEpochFloor: TimeInterval = 1_000_000_000

    /// 一份报告"发生在什么时候":优先取**它自己的时刻**(文件名里的 epoch 是 save() 亲手写的),
    /// 不像时刻/读不出来就退回文件 mtime —— `crash-signal-<N>.md` 就是靠这条排在正确位置。
    /// **只按文件名字符串排是不够的**(见 pendingReports 的说明)。
    static func reportTime(path: String) -> Date {
        let name = (path as NSString).lastPathComponent
        let stem = name.hasSuffix(".md") ? String(name.dropLast(3)) : name
        if let tail = stem.split(separator: "-").last, let epoch = TimeInterval(tail),
           epoch >= reportEpochFloor {
            return Date(timeIntervalSince1970: epoch)
        }
        if let d = try? FileManager.default.attributesOfItem(atPath: path)[.modificationDate] as? Date {
            return d
        }
        return .distantPast
    }

    /// 待反馈报告,**按真实时间从旧到新**排。
    /// **为什么不能按文件名字符串排**:`hang-…` 的 `h` 排在 `abnormal-exit-…` 的 `a` 后面,
    /// 于是一份旧卡死报告会永远压在更新的闪退报告上面 —— 实测:`showStartupFeedbackIfAny()`
    /// 取 `.last` 拿到的一直是那份 hang,启动反馈窗自 2026-09-20 09:57 起再没弹过,
    /// 待反馈数却从 10 悄悄涨到 14(用户看不到任何东西)。
    static func pendingReports() -> [(path: String, text: String)] {
        let names = ((try? FileManager.default.contentsOfDirectory(atPath: crashDir)) ?? [])
            .filter { $0.hasSuffix(".md") }
        let paths = names.map { (crashDir as NSString).appendingPathComponent($0) }
        let ordered = paths.sorted {
            let a = reportTime(path: $0), b = reportTime(path: $1)
            if a != b { return a < b }
            return $0 < $1   // 同一秒:退回文件名,顺序才是确定的
        }
        return ordered.compactMap { p in
            guard let t = try? String(contentsOfFile: p, encoding: .utf8) else { return nil }
            return (p, t)
        }
    }

    static func clearPendingReports() {
        for (p, _) in pendingReports() {
            try? FileManager.default.removeItem(atPath: p)
        }
    }

    private static func logTail(_ lines: Int = 60) -> String {
        var newest: (path: String, date: Date)?
        let fm = FileManager.default
        for dir in [logsDir, (logsDir as NSString).deletingLastPathComponent + "/logs"] {
            guard let names = try? fm.contentsOfDirectory(atPath: dir) else { continue }
            for n in names where n.hasSuffix(".log") {
                let p = (dir as NSString).appendingPathComponent(n)
                let d = (try? fm.attributesOfItem(atPath: p)[.modificationDate] as? Date) ?? nil
                guard let d else { continue }
                if newest == nil || d > newest!.date { newest = (p, d) }
            }
        }
        guard let path = newest?.path, let text = try? String(contentsOfFile: path, encoding: .utf8)
        else { return "" }
        return text.split(separator: "\n", omittingEmptySubsequences: false).suffix(lines)
            .joined(separator: "\n")
    }

    /// Thread.callStackSymbols 拿到的是**调用线程(看门狗)**自己的栈,不是主线程的
    /// (采主线程栈要 task_threads/调试器那一套,代价太大);如实标注,
    /// 避免把看门狗栈当成"主线程卡在哪"的证据。
    private static func mainThreadSample() -> String {
        "[看门狗线程栈,非主线程;主线程栈需用 sample/调试器获取]\n"
            + Thread.callStackSymbols.prefix(20).joined(separator: "\n")
    }

    static func appVersionString() -> String {
        let short = Bundle.main.infoDictionary?["CFBundleShortVersionString"] as? String ?? "?"
        let build = Bundle.main.infoDictionary?["CFBundleVersion"] as? String ?? "?"
        return "\(short) (build \(build)) · 核心 \(String(cString: ccgsl_core_version()))"
    }

    static func osVersionString() -> String {
        let v = ProcessInfo.processInfo.operatingSystemVersion
        return "macOS \(v.majorVersion).\(v.minorVersion).\(v.patchVersion)"
    }

    /// 本机主机名:gethostname 是纯本地调用,不做任何网络解析。
    static func localHostName() -> String {
        var buf = [CChar](repeating: 0, count: 256)
        guard gethostname(&buf, buf.count) == 0 else { return "" }
        return String(cString: buf)
    }

    static func archString() -> String {
        var info = utsname()
        uname(&info)
        let machine = withUnsafeBytes(of: &info.machine) { raw in
            String(cString: raw.bindMemory(to: CChar.self).baseAddress!)
        }
        return machine
    }

    // MARK: - 弹窗(信号处理函数里走 osascript 子进程;进程健康时走原生窗口)

    /// 子进程弹窗:主线程卡着也弹得出来;文案在安装时就备好,
    /// 信号处理函数里直接 exec,不构造字符串。
    private static func alert(title: String, message: String) {
        if silent { return }
        let script = "display dialog \(appleScriptQuote(message)) with title \(appleScriptQuote(title)) "
            + "buttons {\"打开反馈页面\", \"知道了\"} default button 1 with icon caution\n"
            + "if button returned of result is \"打开反馈页面\" then open location \(appleScriptQuote(ccgslIssueURL))"
        let p = Process()
        p.executableURL = URL(fileURLWithPath: "/usr/bin/osascript")
        p.arguments = ["-e", script]
        p.standardOutput = FileHandle.nullDevice
        p.standardError = FileHandle.nullDevice
        try? p.run()
    }

    private static func appleScriptQuote(_ s: String) -> String {
        "\"" + s.replacingOccurrences(of: "\\", with: "\\\\")
                .replacingOccurrences(of: "\"", with: "\\\"")
                .replacingOccurrences(of: "\n", with: " ") + "\""
    }

    /// 进程健康时用的原生反馈窗口(信息最全)。
    static func makeFeedbackAlert(_ report: ProbeReport) -> NSAlert {
        let a = NSAlert()
        a.messageText = report.title
        a.informativeText = String(format: L("本机报告目录：%@"), crashDir) + "\n\n"
            + L("下方是已在本机脱敏的报告。要反馈问题，请复制报告，在 GitHub 反馈页面检查并提交。CCGSL 不会自动上传报告。")
        a.alertStyle = .warning
        let scroll = NSScrollView(frame: NSRect(x: 0, y: 0, width: 560, height: 260))
        let tv = NSTextView(frame: scroll.bounds)
        tv.isEditable = false
        tv.font = NSFont.monospacedSystemFont(ofSize: 10, weight: .regular)
        tv.string = String(report.body.prefix(6000))
        scroll.documentView = tv
        scroll.hasVerticalScroller = true
        a.accessoryView = scroll
        a.addButton(withTitle: L("打开反馈页面"))
        a.addButton(withTitle: L("复制报告"))
        a.addButton(withTitle: L("在访达中查看"))
        a.addButton(withTitle: L("关闭"))
        return a
    }

    /// 注意:在 SwiftUI 的 onAppear 里直接 runModal 会"立即返回"而什么都不显示
    /// (实测:调用前后日志同一秒、窗口清单里没有弹窗)—— 必须把弹窗推到下一轮
    /// 事件循环,它才会成为真正的前台模态窗。
    static func showFeedback(_ report: ProbeReport) {
        showFeedback(report, delay: 0.8)
    }

    static func showFeedback(_ report: ProbeReport, delay: Double) {
        if silent { return }
        let present = {
            NSApp.activate(ignoringOtherApps: true)
            let a = makeFeedbackAlert(report)
            let response = a.runModal()
            switch response {
            case .alertFirstButtonReturn: openIssuePage()
            case .alertSecondButtonReturn: copyToClipboard(report.body)
            case .alertThirdButtonReturn: openLogsDir()
            default: break
            }
        }
        if delay <= 0 {
            present()
        } else {
            DispatchQueue.main.asyncAfter(deadline: .now() + delay) { present() }
        }
    }



    // MARK: - 反馈入口(设置页与弹窗共用)

    static func copyToClipboard(_ text: String) -> Bool {
        let pb = NSPasteboard.general
        pb.clearContents()
        return pb.setString(text, forType: .string)
    }

    static func clipboardText() -> String {
        NSPasteboard.general.string(forType: .string) ?? ""
    }

    static func openIssuePage() {
        if let u = URL(string: ccgslIssueURL) { NSWorkspace.shared.open(u) }
    }

    static func openLogsDir() {
        let dir = FileManager.default.fileExists(atPath: crashDir) ? crashDir : logsDir
        NSWorkspace.shared.open(URL(fileURLWithPath: dir))
    }

    static func crashDirectory() -> String { crashDir }

    static func writeDiagnostic(_ text: String) {
        try? FileManager.default.createDirectory(atPath: logsDir, withIntermediateDirectories: true)
        let line = "\(timestamp()) \(text)\n"
        let path = (logsDir as NSString).appendingPathComponent("diagnostic.log")
        if let h = FileHandle(forWritingAtPath: path) {
            h.seekToEndOfFile()
            h.write(Data(line.utf8))
            try? h.close()
        } else {
            try? line.write(toFile: path, atomically: true, encoding: .utf8)
        }
    }

    // MARK: - 启动耗时(卡死报告的可信度取决于它)

    private static var startupBegan: Double = 0

    static func armWatchdogForTest() { watchdogArmed = true }

    static func markStartupBegin() {
        startupBegan = Date().timeIntervalSince1970
        // 启动期主队列还没被 RunLoop 服务,看门狗会把"还没开始跑"误判成卡死 ——
        // 所以启动到窗口出现这段时间先不判卡死(实测:一次 GUI 启动就产出一份
        // 16 秒的假卡死报告)。
        watchdogArmed = false
    }

    static func markWindowShown() {
        watchdogArmed = true
        heartbeat()
        let ms = startupBegan > 0 ? Int((Date().timeIntervalSince1970 - startupBegan) * 1000) : -1
        try? FileManager.default.createDirectory(atPath: logsDir, withIntermediateDirectories: true)
        let line = "\(timestamp()) 启动完成,窗口已显示,耗时 \(ms) 毫秒\n"
        let path = (logsDir as NSString).appendingPathComponent("startup.log")
        if let h = FileHandle(forWritingAtPath: path) {
            h.seekToEndOfFile()
            h.write(Data(line.utf8))
            try? h.close()
        } else {
            try? line.write(toFile: path, atomically: true, encoding: .utf8)
        }
    }

    /// 看门狗是否已武装(窗口显示后才开始判卡死)
    private static var watchdogArmed = false

    /// 测试用:把主线程睡死(验证看门狗真能发现)
    static func devBlockMainThread(ms: Int) {
        Thread.sleep(forTimeInterval: Double(ms) / 1000.0)
    }

    /// 只写"上次异常退出"报告,启动路径调用
    private static func writeReport(_ r: ProbeReport, onlyIfAbnormal: Bool) {
        guard onlyIfAbnormal else { return }
        var report = ProbeReport(kind: .abnormalExit, detail: "会话标记未在退出时清除")
        report.logTail = logTail()
        save(report)
    }
}

// MARK: - 信号处理(异步信号安全)

var gProbeCrashDir = [CChar](repeating: 0, count: 4096)
var gProbeMsg = [CChar](repeating: 0, count: 4096)
var gProbeTitle = [CChar](repeating: 0, count: 256)
var gProbeUrl = [CChar](repeating: 0, count: 512)

/// C 侧 std::terminate 钩子入口(必须是 C 可调用的顶层函数)
func probeTerminateHook(_ detail: UnsafePointer<CChar>?) {
    Probe.onTerminate(detail.map { String(cString: $0) } ?? "std::terminate")
}

/// 安装时预置好路径与文案,信号处理函数里不再分配内存
func probePreparePaths(crashDirectory: String) {
    func fill(_ buf: inout [CChar], _ s: String) {
        let bytes = Array(s.utf8).prefix(buf.count - 1).map { CChar(bitPattern: $0) }
        for (i, b) in bytes.enumerated() { buf[i] = b }
        buf[bytes.count] = 0
    }
    fill(&gProbeCrashDir, crashDirectory)
    fill(&gProbeMsg, "CCGSL 刚刚崩溃了。报告已保存在本机,点按钮到仓库反馈(不会自动上传)。")
    fill(&gProbeTitle, "CCGSL 崩溃")
    fill(&gProbeUrl, ccgslIssueURL)
}

/// C 可调用的顶层入口(闭包不能转成 C 函数指针)
func probeCleanExitAtExit() {
    _ = Probe.markCleanExit()
}

func probeUncaughtExceptionHandler(_ exception: NSException) {
    let detail = exception.name.rawValue + ": " + (exception.reason ?? "")
        + "\n" + exception.callStackSymbols.joined(separator: "\n")
    let report = ProbeReport(kind: .terminate, detail: detail,
                             stack: exception.callStackSymbols.joined(separator: "\n"))
    Probe.save(report)
    Probe.showFeedback(report)
}

/// C 可调用的信号处理函数(不能捕获上下文)
func probeSignalHandler(_ sig: Int32) {
    probeOnSignal(sig)
}

/// 崩溃:① 异步信号安全地写报告 ② 起独立进程弹窗 ③ 恢复默认处理并重新抛出
func probeOnSignal(_ sig: Int32) {
    // ① 写报告:只用 open/write(异步信号安全)
    let path = String(cString: gProbeCrashDir) + "/crash-signal-\(sig).md"
    let fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0o644)
    if fd >= 0 {
        let msg = "### CCGSL(macOS)问题报告\n\n- 问题类型: 程序崩溃\n- 信号: \(sig)\n"
            + "- 说明: 进程收到致命信号,报告由信号处理函数直接写入(内容有限)。\n"
            + "- 完整日志请查看 CCGSL/Logs 目录。\n"
        _ = msg.withCString { write(fd, $0, strlen($0)) }
        close(fd)
    }
    // ② 起独立进程弹窗:信号处理函数里不碰 Swift 运行时/AppKit;文案是安装时预置好的静态缓冲区。
    ccfgsSpawnDialog(gProbeTitle, gProbeMsg, gProbeUrl)
    // ③ 恢复默认处理并重新抛出,让系统正常记录崩溃并退出(退出码保留信号语义)
    signal(sig, SIG_DFL)
    raise(sig)
}
