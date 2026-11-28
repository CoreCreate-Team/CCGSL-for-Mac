//
//  App/CloudSaveScheduler.swift
//  CCGSL(macOS)· 云存档自动备份调度(桌面端 core/CCGSLCloudScheduler.{h,cpp} 的 mac 等价物)
//
//  线程模型(照 `core/CCGSLScheduler.cpp:76-97` 的成熟形态,**逐条照搬**):
//    · **单条线程** + 每 tick 重新捕获配置;
//    · 任何异常都在 tick 内落地成日志,**绝不允许逃逸** —— 工作线程里逃逸 = 进程直接没了,
//      而"云端/磁盘出问题"恰恰是最该活下来的时刻;
//    · 停止 = 标志位 + **join(不 detach)**。
//
//  触发(§8-E23;两者都配时**以「每 N 分钟」为准**):
//    · `intervalMinutes > 0`:距上次运行 ≥ N 分钟 ⇒ 触发(没有上次记录 ⇒ 立刻算 due);
//    · 否则 `dailyAt "HH:MM"`:当天还没跑过 **且** 已过该时刻 ⇒ 触发;
//    · **首次启用不补跑**:`setConfig` 会把"今天已跑"标记写成本日(并保留上次运行时间戳)。
//
//  触发时必须满足(SPEC 第 8 节验收):
//    1) 未登录 ⇒ 跳过并把原因写进 `lastRunText`(**不静默**);
//    2) 正在跑 ⇒ 跳过(不可重入);
//    3) 跑完把结果写进历史与 `lastRunText`;
//    4) 成功后按 `keepCount` **滚动删除最旧的**(只删服务端成功删掉的)。
//

import Foundation

/// tick 节拍:200ms × 25 = **5 秒**一次判定(与桌面端 `kTickSleepMs/kTickSleeps` 同值)。
let kCloudSchedTickMs = 200
let kCloudSchedTickSleeps = 25

final class CloudScheduler {
    static let shared = CloudScheduler()

    private let lock = NSRecursiveLock()
    private var cfg = CloudAutoBackupConfig()
    private var stopFlag = false
    private var running = false
    private var thread: Thread?
    /// **仅自测**:一次 runOnce 执行体内注入"会抛"的钩子(生产路径永不设置)。
    /// mac 没有"逃逸的 C++ 异常",但有一条等价的硬约束:**任何 Swift 错误/崩溃都不许
    /// 带走 tick 线程** —— 注入器抛出的错误必须被 tick 内的 catch 接住,线程继续活着。
    private var faultInjector: (() throws -> Void)?

    private init() {}

    // ---- 生命周期 ----

    /// 幂等:已在跑就是 no-op。
    func start() {
        markFirstRunBaselineIfNeeded()   // H4:与桌面端 start() 同一条纪律
        lock.lock()
        if thread != nil { lock.unlock(); return }
        stopFlag = false
        let t = Thread { [weak self] in self?.loop() }
        t.name = "ccgsl-cloud-scheduler"
        t.stackSize = 512 * 1024
        thread = t
        lock.unlock()
        t.start()
    }

    /// 停线程并 **join**(幂等)。
    func stop() {
        lock.lock()
        stopFlag = true
        let t = thread
        thread = nil
        lock.unlock()
        // 不 detach:最多等一个 tick(5 秒)+ 余量。桌面端也是 join。
        if let t = t {
            var waited = 0.0
            while !t.isFinished && waited < 8.0 {
                Thread.sleep(forTimeInterval: 0.05)
                waited += 0.05
            }
        }
    }

    func isRunning() -> Bool { lock.lock(); defer { lock.unlock() }; return running }
    func threadAlive() -> Bool {
        lock.lock(); let t = thread; lock.unlock()
        return t?.isFinished == false
    }

    // ---- 配置 ----

    func config() -> CloudAutoBackupConfig { lock.lock(); defer { lock.unlock() }; return cfg }

    /// 写配置(**含"首次启用不补跑"那条**):把"今天已跑"标记写成本日,保留上次运行时间戳。
    @discardableResult
    func setConfig(_ c: CloudAutoBackupConfig) -> Bool {
        lock.lock(); cfg = c; lock.unlock()
        var o: [String: Any] = [
            "enabled": c.enabled, "dailyAt": c.dailyAt, "intervalMinutes": c.intervalMinutes,
            "keepCount": c.keepCount, "servers": c.servers,
            "sel": cloudSelectionToJSON(cloudSelectionFromConfig()),
        ]
        // ★ H4:**刚启用不补跑** —— 这条对**两种**触发都要成立。
        //   桌面端 `CloudScheduler::setConfig` 在 `lastRunAtMs == 0` 时写成本刻
        //   (`core/CCGSLCloudScheduler.cpp:176-192`),`start()` 再兜一次(`:204-206`);
        //   只写"今天已跑"标记的话,`intervalMinutes > 0` 会**立刻**跑一次
        //   (tick 的判定是 `lastAt == 0 || now - lastAt >= due`)。
        let nowMs = Int64(Date().timeIntervalSince1970 * 1000)
        let prevAt = CloudBackupStore.shared.lastRunAtMs()
        o["lastRunAtMs"] = prevAt == 0 ? nowMs : prevAt
        o["lastRunText"] = CloudBackupStore.shared.lastRunText()
        o["lastRunDailyDate"] = cloudDateText(Date())
        return CloudBackupStore.shared.setAutoConfig(o)
    }

    /// 启动期装载之后的兜底(与桌面端 `start()` 同一条纪律):
    /// 只要 `lastRunAtMs == 0`(从没跑过),就把它写成本刻 ⇒ 首次运行在 N 分钟之后。
    func markFirstRunBaselineIfNeeded() {
        if CloudBackupStore.shared.lastRunAtMs() == 0 {
            _ = CloudBackupStore.shared.setLastRun(atMs: Int64(Date().timeIntervalSince1970 * 1000),
                                                   text: CloudBackupStore.shared.lastRunText(),
                                                   dailyDate: cloudDateText(Date()))
        }
    }

    /// 从 `cloud_backups.json` 的 `auto` 键装载(启动时调一次)。
    func loadConfigFromStore() {
        let auto = CloudBackupStore.shared.autoConfig()
        var c = cloudAutoConfigFromSettings()
        if !auto.isEmpty {
            if auto["enabled"] != nil { c.enabled = cloudBool(auto, "enabled") }
            if let at = auto["dailyAt"] as? String, cloudValidDailyAt(at) { c.dailyAt = at }
            if auto["intervalMinutes"] != nil { c.intervalMinutes = cloudInt(auto, "intervalMinutes") }
            if auto["keepCount"] != nil { c.keepCount = cloudInt(auto, "keepCount") }
            if let sv = auto["servers"] as? [String] { c.servers = sv }
        }
        lock.lock(); cfg = c; lock.unlock()
    }

    // ---- 状态文案 ----

    func lastRunText() -> String { CloudBackupStore.shared.lastRunText() }

    /// 下一次运行的时刻文本(空 = 未启用 / 日程非法)。**与 tick 的判定同源**。
    func nextRunDate(now: Date = Date()) -> Date? {
        let c = config()
        if !c.enabled { return nil }
        let lastAt = CloudBackupStore.shared.lastRunAtMs()
        let nowMs = Int64(now.timeIntervalSince1970 * 1000)
        if c.intervalMinutes > 0 {
            let base = lastAt == 0 ? nowMs : lastAt
            return Date(timeIntervalSince1970: Double(base + Int64(c.intervalMinutes) * 60_000) / 1000.0)
        }
        guard let daily = cloudDailyMinutes(c.dailyAt) else { return nil }
        var cal = Calendar.current
        cal.timeZone = TimeZone.current
        var comps = cal.dateComponents([.year, .month, .day], from: now)
        comps.hour = daily / 60
        comps.minute = daily % 60
        comps.second = 0
        guard let todayRun = cal.date(from: comps) else { return nil }
        let nowMinutes = cal.component(.hour, from: now) * 60 + cal.component(.minute, from: now)
        let ranToday = CloudBackupStore.shared.lastRunDailyDate() == cloudDateText(now)
        if nowMinutes >= daily || ranToday {
            return cal.date(byAdding: .day, value: 1, to: todayRun)
        }
        return todayRun
    }

    func nextRunText() -> String {
        guard let d = nextRunDate() else { return "" }
        let f = DateFormatter()
        f.dateFormat = "yyyy-MM-dd HH:mm"
        return f.string(from: d)
    }

    // ---- 判定与执行 ----

    private func loop() {
        while true {
            lock.lock(); let stop = stopFlag; lock.unlock()
            if stop { break }
            // **任何错误都不许逃逸**(逃出去 = 这条线程死了,调度静默失效)。
            do {
                try tick()
            } catch {
                // 单一 catch 就够(Swift 没有"非 std::exception 派生"的那种漏接问题),
                // 但要**确认它真的接住**:自测用故障注入器钉这条。
                ccgslLogLine("cloud scheduler tick error: \(error)")
            }
            for _ in 0..<kCloudSchedTickSleeps {
                lock.lock(); let s = stopFlag; lock.unlock()
                if s { return }
                Thread.sleep(forTimeInterval: Double(kCloudSchedTickMs) / 1000.0)
            }
        }
    }

    /// 一次判定(纯逻辑 + 一次可能的 runOnce)。
    func tick(now: Date = Date()) throws {
        let c = config()
        if !c.enabled { return }
        let today = cloudDateText(now)
        let lastAt = CloudBackupStore.shared.lastRunAtMs()
        if c.intervalMinutes > 0 {
            let due = Int64(c.intervalMinutes) * 60_000
            let nowMs = Int64(now.timeIntervalSince1970 * 1000)
            if lastAt == 0 || nowMs - lastAt >= due {
                _ = try runOnce(reason: "interval", now: now)
            }
            return
        }
        guard let daily = cloudDailyMinutes(c.dailyAt) else { return }   // 格式非法:静默不动(设置页负责校验)
        if CloudBackupStore.shared.lastRunDailyDate() == today { return }
        let cal = Calendar.current
        let nowMinutes = cal.component(.hour, from: now) * 60 + cal.component(.minute, from: now)
        if nowMinutes >= daily {
            _ = try runOnce(reason: "daily", now: now)
        }
    }

    func setTestRunFaultInjector(_ f: (() throws -> Void)?) {
        lock.lock(); faultInjector = f; lock.unlock()
    }

    /// 手动触发(**与定时触发同一条路径**)。返回 false = 这次没跑,`error` 给原因。
    func triggerNow(error: inout String) -> Bool {
        error = ""
        let c = config()
        if isRunning() { error = "already-running"; return false }
        if cloudCurrentToken().isEmpty { error = "not-logged-in"; return false }
        if c.servers.isEmpty { error = "no-servers"; return false }
        do {
            return try runOnce(reason: "manual", now: Date())
        } catch let runError {
            ccgslLogLine("cloud scheduler manual run failed: \(runError)")
            error = "run-failed"
            return false
        }
    }

    /// 实际执行一次。**可重入保护 + 钩子必须被 catch 接住**(硬约束)。
    @discardableResult
    func runOnce(reason: String, now: Date = Date()) throws -> Bool {
        lock.lock()
        if running {
            lock.unlock()
            persistLastRun("skipped(running)")
            ccgslLogLine("cloud scheduler skipped: previous run still in progress")
            return false
        }
        running = true
        lock.unlock()
        defer { lock.lock(); running = false; lock.unlock() }

        var fault: (() throws -> Void)?
        lock.lock(); fault = faultInjector; lock.unlock()
        if let f = fault {
            // 自测注入:抛出的错误由调用方(tick 的 catch / 自测)接住。
            try f()
        }
        let c = config()
        if cloudCurrentToken().isEmpty {
            // 未登录:跳过并**记原因**(用户在云存档页要看到为什么没跑)
            persistLastRun("skipped(not-logged-in)")
            ccgslLogLine("cloud scheduler skipped: not logged in")
            return false
        }
        if c.servers.isEmpty {
            persistLastRun("skipped(no-servers)")
            return false
        }
        var summary = cloudDateTimeText(now) + " " + reason
        var okCount = 0
        var failCount = 0
        for server in c.servers {
            lock.lock(); let stop = stopFlag; lock.unlock()
            if stop { break }
            // ★ 自动备份读的**就是卡片上那一份**(每服务器 backup_content 权威;
            //   旧全局 auto.sel 只作兜底)。读不出来就**不用全局开关去猜**。
            let resolved = cloudResolveSelectionForServer(server)
            var notes: [String] = []
            if !resolved.detail.isEmpty { notes.append("selection(\(resolved.detail))") }
            let r = cloudRunBackup(serverName: server,
                                   displayName: "auto " + cloudDateTimeText(now),
                                   progress: nil, cancel: nil, selection: resolved.sel)
            if r.ok {
                okCount += 1
                notes.append("ok")
                let pruned = cloudPruneOldBackups(server: server, keepCount: c.keepCount)
                if pruned > 0 { notes.append("pruned=\(pruned)") }
            } else {
                failCount += 1
                notes.append("failed(\(r.error))")
                ccgslLogLine("cloud scheduler backup failed server=\(server) err=\(r.error)")
            }
            summary += "; " + server + ":" + notes.joined(separator: ",")
        }
        summary += "; ok=" + "\(okCount)" + " fail=" + "\(failCount)"
        persistLastRun(summary)
        return okCount > 0
    }

    private func persistLastRun(_ text: String, now: Date = Date()) {
        _ = CloudBackupStore.shared.setLastRun(atMs: Int64(now.timeIntervalSince1970 * 1000),
                                               text: text, dailyDate: cloudDateText(now))
    }
}

/// `HH:MM` ⇒ 当天分钟数;非法 ⇒ nil(桌面端 `parseDailyMinutes` 同口径)。
func cloudDailyMinutes(_ hhmm: String) -> Int? {
    let parts = hhmm.split(separator: ":", omittingEmptySubsequences: false)
    guard parts.count == 2, let h = Int(parts[0]), let m = Int(parts[1]),
          h >= 0, h <= 23, m >= 0, m <= 59 else { return nil }
    return h * 60 + m
}

func cloudDateText(_ d: Date) -> String {
    let f = DateFormatter()
    f.dateFormat = "yyyy-MM-dd"
    return f.string(from: d)
}

func cloudDateTimeText(_ d: Date) -> String {
    let f = DateFormatter()
    f.dateFormat = "yyyy-MM-dd HH:mm:ss"
    return f.string(from: d)
}
