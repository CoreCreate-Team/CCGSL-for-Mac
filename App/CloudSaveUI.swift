//
//  App/CloudSaveUI.swift
//  CCGSL(macOS)· 云存档页 —— **诚实骨架**(§8-F1/F5/F6/F7/F8 的 STAGE 1 部分)
//
//  四个分区照 §5.1:账号 / 云端备份 / 立即备份 / 页脚。
//  纪律:
//    · 界面上的每个控件都**真的能做事**(做不到的面**不摆控件**,不放假按钮);
//    · 文案一律走 `L()`(中英成对;新增键必须同步 kEnTable 的计数与密封值);
//    · 登录复用 `passportRunBrowserLogin`(**唯一实现**,不写第二份登录流程)。
//  留 STAGE 2:恢复两阶段、常驻「核心文件补齐」入口、每服务器「备份内容…」覆盖、调度器 UI。
//

import Foundation
import SwiftUI

/// 云存档页页脚该显示哪一条(**纯函数**,判据可测;审计项 3)。
///
/// 规则:谁**最后写进来**就显示谁(序号大者胜);同一序号下**错误优先于结果**。
/// 空文本永远不是候选 ⇒ 清掉的消息不会占位。
///
/// 为什么不是写死的 `lastError > lastResult > listError`:审计实测「刷新列表」失败后,
/// 页脚仍显示上一次「已把这套预设套用到 N 台服务器。」—— 一条**新的列表错误**被一条
/// **旧的、无关的成功**盖住,页脚等于在撒谎。返回 nil ⇒ 调用方给默认提示文案。
func cloudFooterPick(lastError: (text: String, seq: Int),
                     lastResult: (text: String, seq: Int),
                     listError: (text: String, seq: Int)) -> String? {
    var best: (text: String, seq: Int, isError: Bool)? = nil
    for c in [(lastError.text, lastError.seq, true),
              (lastResult.text, lastResult.seq, false),
              (listError.text, listError.seq, true)] where !c.0.isEmpty {
        if let b = best {
            if c.1 > b.seq || (c.1 == b.seq && c.2 && !b.isError) { best = (c.0, c.1, c.2) }
        } else {
            best = (c.0, c.1, c.2)
        }
    }
    return best?.text
}

/// 云存档设置页两个数字框(「间隔分钟」「保留份数」)的**唯一**解析口径
/// (独立审计 H1 的 (b) 路线)。
///
/// 为什么必须自己解析:这两个框以前是 `TextField(value: $interval, format: .number)` 直接绑 `Int`,
/// 用户打进 **2147483648** 会一路走到桥的 `ccgsl_config_set_int(…, int)` —— `Int32(value)`
/// 在 32 位存不下时**直接 EXC_BREAKPOINT**(实测:SIGTRAP、崩在设置页提交那一步)。
/// 桌面端的对应实现在 `ui/Pages/SettingsPageBuildMisc.cpp:91` 的 `parseCloudInt(raw, def, lo, hi)`,
/// 界线**逐条照抄**:空/非数字 ⇒ def、超上限 ⇒ 夹到 hi(interval 0~1440、keepCount 0~1000)。
/// 两处**有意**的差异(都比桌面端更严,因为桌面端是静默取值、用户看不见):
///   ① 空/非数字在这里是**拒绝**(这次不写任何键 + 界面说明),桌面端是取 def;
///   ② 被夹时界面**明说**夹到了多少,桌面端是静默夹。
enum CloudScheduleNumbers: Equatable {
    /// 两个值都落在合法区间(可能有一个被夹过 ⇒ note 非空,要如实告诉用户)。
    case ok(interval: Int, keep: Int, note: String)
    /// 至少一个框不是数字 ⇒ **这次改动一律不保存**(与「每日时间」同一条口径)。
    case rejected(note: String)
}

/// 上限与界面里的说明共用一处常量(改这里就够)。
enum CloudScheduleLimit {
    static let intervalMin = 0
    static let intervalMax = 1440      // 桌面端 SettingsPageBuildMisc.cpp:470-471
    static let keepMin = 0
    static let keepMax = 1000          // 桌面端 SettingsPageBuildMisc.cpp:472-473
}

/// 单个框的解析:与桌面端 `parseCloudInt` 同判据(只认十进制数字)。
/// 返回 (值, 是否被夹);nil = 不是数字。
func cloudParseDigits(_ raw: String, clampTo hi: Int) -> (value: Int, clamped: Bool)? {
    let s = raw.trimmingCharacters(in: .whitespaces)
    guard !s.isEmpty else { return nil }
    for c in s where c < "0" || c > "9" { return nil }
    // 逐位累加并按 hi 夹住:超长输入也不会溢出(桌面端 parseCloudInt 里同一条写法)。
    var v = 0
    for c in s {
        v = v * 10 + Int(String(c))!
        if v > hi { return (hi, true) }
    }
    return (v, false)
}

func cloudScheduleNumbers(intervalText: String, keepText: String) -> CloudScheduleNumbers {
    guard let iv = cloudParseDigits(intervalText, clampTo: CloudScheduleLimit.intervalMax) else {
        return .rejected(note: L("间隔分钟只能是 0~1440 的整数;这次改动没有保存。"))
    }
    guard let kc = cloudParseDigits(keepText, clampTo: CloudScheduleLimit.keepMax) else {
        return .rejected(note: L("保留份数只能是 0~1000 的整数;这次改动没有保存。"))
    }
    var note = ""
    if iv.clamped { note = L("间隔分钟最大 1440,已按 1440 保存。") }
    if kc.clamped { note = note.isEmpty ? L("保留份数最大 1000,已按 1000 保存。")
                                        : L("间隔分钟与保留份数都超过了上限,已按各自的最大值保存。") }
    return .ok(interval: iv.value, keep: kc.value, note: note)
}

/// 云存档页的界面状态(**全部派生自真实的存储/网络调用**,不放"看着像真的"的假状态)。
@MainActor
final class CloudSaveModel: ObservableObject {
    @Published var auth: CloudAuthState = cloudAuthState()
    @Published var quota = gCloudQuotaCache
    @Published var quotaBusy = false
    @Published var quotaError = ""
    @Published var loggingIn = false
    @Published var loginStatus = ""
    @Published var records: [CloudBackupRecord] = []
    @Published var listBusy = false
    /// 页脚三条消息的**写入序号**:谁后写进来谁的序号大(`cloudFooterPick` 的唯一输入依据)。
    /// 为什么必须有序号:页脚过去是写死的 `lastError > lastResult > listError`,
    /// 于是「刷新列表」失败后的**新错误**会被上一次「套用预设成功」的**旧成功**压住——
    /// 页面底下一行写着成功,实际刚刚失败。序号让"最新那条"说话,而不是按字段名排座次。
    /// ⚠ 序号**每次写入都 +1**,不再"只在文本变了才 +1"(独立审计 H4):写入**同一句**文本
    /// 也是一次"又一次发生"的事实,必须排到最新 —— 旧写法下"拒绝文案 A → 列表错误 B → 又是 A"
    /// 会让页脚停在 B 上,而最后真正发生的是 A。空文本仍会 +1,但空文本永远不是候选
    /// (`cloudFooterPick` 里 `where !c.0.isEmpty`),所以"清掉的消息不占位"这条语义不变。
    private var msgSeq = 0
    private(set) var lastErrorSeq = 0
    private(set) var lastResultSeq = 0
    private(set) var listErrorSeq = 0
    @Published var listError = "" { didSet { msgSeq += 1; listErrorSeq = msgSeq } }
    @Published var servers: [ServerItem] = []
    @Published var selectedServers: Set<String> = []
    @Published var sel = cloudSelectionFromConfig()
    @Published var busy = false
    @Published private(set) var cancellingBackup = false
    @Published var progressPhase = ""
    @Published var progressPercent = 0.0
    @Published var progressDetail = ""
    @Published var lastError = "" { didSet { msgSeq += 1; lastErrorSeq = msgSeq } }
    @Published var lastResult = "" { didSet { msgSeq += 1; lastResultSeq = msgSeq } }
    @Published var deleteNote = ""
    @Published var renameTarget: CloudBackupRecord? = nil
    @Published var renameText = ""

    @Published var restoreRecord: CloudBackupRecord?
    @Published var restorePreview: CloudRestorePreview? = nil
    @Published var restoreChecklist = CloudRestoreChecklist()
    @Published var restoreTarget = ""
    @Published var restoreResult = ""
    @Published var restoreBusy = false
    @Published var restoreProgress = ""
    @Published var restoreConfirmed = false
    @Published var restoreWithEnvironment = false
    /// F2:常驻「核心文件补齐」入口(恢复后缺核心文件 ⇒ 一直显示,直到用户显式触发或补齐)
    @Published var handoffServer = ""
    @Published var handoffText = ""
    /// 未登录跳转提示(F11)
    @Published var needLoginHint = ""

    private var backupCancel: PassportLoginCancelFlag?

    init() {
        reloadServers()
        reloadRecords()
        if auth == .ready { refreshQuota() }
    }

    // ---- 服务器列表(与其它页同源:`ccgsl_core_servers_json`)----
    func reloadServers() {
        let json = String(cString: ccgsl_core_servers_json())
        if let list = try? JSONDecoder().decode([ServerItem].self, from: Data(json.utf8)) {
            servers = list
            selectedServers = selectedServers.filter { n in list.contains { $0.name == n } }
        }
    }

    func reloadRecords() {
        records = CloudBackupStore.shared.list()
    }

    // ---- 账号 ----
    func startLogin() {
        if loggingIn { cancelPassportLogin(from: .cloudSave); return }
        let started = startPassportLogin(from: .cloudSave, onMessage: { [weak self] message in
            self?.loginStatus = message
        }, onFinish: { [weak self] outcome in
            guard let self else { return }
            self.loggingIn = false
            self.auth = cloudAuthState()
            if outcome.ok {
                self.loginStatus = L("已登录")
                self.refreshQuota()
            } else if outcome.cancelled {
                self.loginStatus = outcome.error
            } else {
                self.loginStatus = (outcome.timedOut ? L("浏览器登录未完成:") : L("浏览器登录失败: ")) + outcome.error
            }
        })
        loggingIn = started
        loginStatus = started ? SettingsPageChrome.AI.loginWorking : SettingsPageChrome.AI.loginAlreadyWaiting
    }

    func syncSignedInAccount() {
        let current = cloudAuthState()
        guard auth != current else { return }
        auth = current
        if auth == .ready { refreshQuota() }
    }

    func doLogout() {
        let confirmed = cloudSaveLogout()
        auth = cloudAuthState()
        quota = CloudQuotaInfo()
        loginStatus = confirmed ? L("已登出云存档账号。")
                                : L("已在本地登出(服务端未确认,本地凭据已删除)。")
    }

    func refreshQuota() {
        quotaBusy = true
        quotaError = ""
        let token = cloudCurrentToken()
        DispatchQueue.global(qos: .userInitiated).async {
            let (r, q) = cloudSaveFetchMeRaw(token: token)
            Task { @MainActor in
                self.quotaBusy = false
                self.auth = cloudAuthState()
                if q.ok {
                    self.quota = q
                    gCloudQuotaCache = q
                } else if r.status == 401 || r.status == 403 {
                    self.quota = CloudQuotaInfo()
                    self.quotaError = cloudAuthErrorText(r)
                } else {
                    self.quotaError = L("读取云端用量失败: ") + q.error
                }
            }
        }
    }

    // ---- 列表 ----
    func refreshList() {
        listBusy = true
        listError = ""
        DispatchQueue.global(qos: .userInitiated).async {
            var err = ""
            let ok = CloudBackupStore.shared.refreshFromServer(&err)
            Task { @MainActor in
                self.listBusy = false
                self.listError = ok ? "" : err
                self.reloadRecords()
            }
        }
    }

    func delete(_ rec: CloudBackupRecord) {
        var err = ""
        if CloudBackupStore.shared.deleteOnServer(rec.id, &err) {
            deleteNote = CloudBackupStore.shared.lastDeleteNote()
            reloadRecords()
        } else {
            listError = L("删除失败: ") + err
        }
    }

    func beginRename(_ rec: CloudBackupRecord) {
        renameTarget = rec
        renameText = rec.name
    }

    func commitRename() {
        guard let t = renameTarget else { return }
        let name = CloudBackupStore.sanitizeName(renameText)
        if name.isEmpty {
            listError = L("名字长度必须在 1..80 个字符之间。")
            return
        }
        var err = ""
        if CloudBackupStore.shared.renameOnServer(t.id, name, &err) {
            renameTarget = nil
        } else {
            listError = L("重命名失败: ") + err
        }
        reloadRecords()
    }

    // ---- 恢复(两阶段:阶段一零改动 → 清单确认 → 阶段二落地)----
    func beginRestore(_ rec: CloudBackupRecord) {
        guard !busy, restoreRecord == nil else { return }
        guard auth == .ready else {
            listError = L("未登录或登录已失效,请先登录云存档账号。")
            return
        }
        restoreTarget = rec.server.isEmpty ? rec.name : rec.server
        restoreResult = ""
        listError = ""
        restoreRecord = rec
    }

    func prepareRestore() {
        guard let rec = restoreRecord, restorePreview == nil, !restoreBusy else { return }
        let nameError = cloudValidateServerName(restoreTarget)
        guard nameError.isEmpty else {
            restoreResult = nameError
            return
        }
        guard auth == .ready else {
            restoreResult = L("未登录或登录已失效,请先登录云存档账号。")
            return
        }
        restoreBusy = true
        restoreResult = ""
        restoreProgress = L("正在准备…")
        let target = restoreTarget
        let isNewServer = !servers.contains { $0.name == target }
        DispatchQueue.global(qos: .userInitiated).async {
            var err = ""
            let pv = cloudPrepareRestore(backupId: rec.id, targetServerName: target,
                                         targetIsNewServer: isNewServer,
                                         progress: { phase, _, _ in
                Task { @MainActor in
                    if self.restoreBusy { self.restoreProgress = cloudProgressText(phase) }
                }
            }, cancel: nil,
                                         error: &err)
            Task { @MainActor in
                self.restoreBusy = false
                self.restoreProgress = ""
                if let pv = pv {
                    self.restorePreview = pv
                    self.restoreChecklist = pv.checklist
                    self.restoreConfirmed = false
                    self.restoreWithEnvironment = pv.smartEnvironmentAvailable
                } else {
                    self.restoreResult = L("恢复失败: ") + err
                }
            }
        }
    }

    private func decideAllRestoreItems() {
        for i in restoreChecklist.items.indices {
            restoreChecklist.items[i].decided = true
            restoreChecklist.items[i].acceptsSuggested = true
            if restoreChecklist.items[i].value.isEmpty {
                restoreChecklist.items[i].value = restoreChecklist.items[i].suggested
            }
        }
    }

    func confirmRestore() {
        guard let pv = restorePreview, !restoreBusy else { return }
        guard restoreConfirmed || !(pv.targetExistedBefore || pv.attribution.needsUserDecision) else { return }
        decideAllRestoreItems()
        restoreBusy = true
        restoreResult = ""
        restoreProgress = L("正在准备…")
        let list = restoreChecklist
        let smart = restoreWithEnvironment && pv.smartEnvironmentAvailable
        DispatchQueue.global(qos: .userInitiated).async {
            var err = ""
            let out = cloudApplyPreparedRestore(pv, checklist: list, smartEnvironment: smart,
                                                progress: { phase, _, _ in
                Task { @MainActor in
                    if self.restoreBusy {
                        self.restoreProgress = cloudProgressText(phase)
                    }
                }
            }, error: &err)
            Task { @MainActor in
                self.restoreBusy = false
                self.restoreProgress = ""
                if out.ok || out.applyStarted {
                    if !out.ok { cloudDiscardPreparedRestore(pv) }
                    self.restorePreview = nil
                    self.restoreRecord = nil
                    if !out.coreFileHandoff.isEmpty {
                        // F2:这条入口**一直在**(不是一次性对话框)—— 用户错过了还能回来
                        self.handoffServer = out.targetServerName
                        self.handoffText = out.coreFileHandoff
                    }
                    self.reloadServers()
                    self.reloadRecords()
                    if out.ok {
                        let status = out.smartEnvironmentApplied ? L("原版本核心和 Java 启动配置已就绪。")
                            : out.preStartSummary
                        self.lastResult = L("已恢复到服务器: ") + out.targetServerName + "\n" + status
                    } else {
                        let detail = err.isEmpty ? out.error : err
                        self.lastError = detail.isEmpty ? L("恢复失败") : L("恢复失败: ") + detail
                    }
                } else {
                    self.restoreResult = err.isEmpty ? L("恢复失败") : (L("恢复失败: ") + err)
                }
            }
        }
    }

    func cancelRestore() {
        guard !restoreBusy, restoreRecord != nil else { return }
        if let pv = restorePreview {
            cloudDiscardPreparedRestore(pv)
        }
        restorePreview = nil
        restoreRecord = nil
        restoreResult = ""
    }

    // ---- H3b:未完成备份的「继续上传」/「放弃并删除」(不再是指引不到的控件) ----
    func resumeUpload(_ rec: CloudBackupRecord) {
        listError = ""
        listBusy = true
        let id = rec.id
        DispatchQueue.global(qos: .userInitiated).async {
            let r = cloudResumeBackupUpload(id, progress: nil, cancel: nil)
            Task { @MainActor in
                self.listBusy = false
                if r.ok {
                    self.lastResult = L("继续上传完成。")
                    self.refreshList()
                } else {
                    // `no_local_plan:` / `bad_local_plan:` 前缀是**判据**:这两种情况**绝不假装续传**,
                    // 只提供「放弃并删除」这一条可行动作。
                    self.lastError = r.error.hasPrefix("no_local_plan:")
                        ? L("无法续传: ") + String(r.error.dropFirst("no_local_plan: ".count))
                        : (r.error.hasPrefix("bad_local_plan:")
                           ? L("无法续传: ") + String(r.error.dropFirst("bad_local_plan: ".count))
                           : (L("继续上传失败: ") + r.error))
                }
            }
        }
    }

    func abandonAndDelete(_ rec: CloudBackupRecord) {
        listError = ""
        var err = ""
        let ok = CloudBackupStore.shared.deleteOnServer(rec.id, &err)
        // 本机的续传清单与临时物一起清掉(与桌面端「放弃并删除」同一条语义)
        _ = cloudRemoveUploadMeta(rec.id)
        cloudSweepOwnTempDirs()
        if ok {
            lastResult = L("已放弃这个未完成的备份,已上传的分卷不会保留;我们自己的配额账本已释放。")
        } else {
            listError = L("删除失败: ") + err
        }
        reloadRecords()
    }

    // ---- 预设套用到所选服务器(F4:这 8 个开关是**预设**)----
    func applyPresetToSelectedServers() {
        writeSelectionToConfig()
        var written = 0
        var unchanged = 0
        var failed: [String] = []
        for name in selectedServers.sorted() {
            let worlds = cloudWorldDirsForServer(cloudServerDirPath(name))
            let content = cloudBackupContentFromSelection(sel, worldDirs: worlds,
                                                          coreJarName: cloudServerCoreJarName(name))
            // 三种结局分开数:过去 Bool 把「一字未变」和「写失败」压成一个 false,
            // 界面上就出现「已把这套预设套用到 0 台服务器。」这种谁看了都不知道成没成的话(审计项 4)。
            switch cloudPersistBackupContentForServerDetailed(name, content) {
            case .written: written += 1
            case .unchanged: unchanged += 1
            case .refused(let why): failed.append(name + "(" + why + ")")
            }
        }
        // 写失败是**错误**(红色),幂等与成功是**结果** —— 让页脚按"最新那条"显示时也有正确的性质。
        let text = cloudPresetApplyText(selected: selectedServers.count, written: written,
                                       unchanged: unchanged, failed: failed)
        if failed.isEmpty { lastResult = text } else { lastError = text }
    }

    func refreshSchedulerStatus() {
        lastResult = L("上次运行: ")
            + (CloudBackupStore.shared.lastRunText().isEmpty ? L("(还没有运行过)")
                                                             : CloudBackupStore.shared.lastRunText())
            + " · " + L("下次运行: ")
            + (CloudScheduler.shared.nextRunText().isEmpty ? L("(未启用)")
                                                           : CloudScheduler.shared.nextRunText())
    }

    // ---- 立即备份 ----
    func writeSelectionToConfig() {
        cfgSet("Cloud", "includeWorlds", sel.includeWorlds)
        cfgSet("Cloud", "includeMods", sel.includeMods)
        cfgSet("Cloud", "includePlugins", sel.includePlugins)
        cfgSet("Cloud", "includeConfig", sel.includeConfig)
        cfgSet("Cloud", "includeLibraries", sel.includeLibraries)
        cfgSet("Cloud", "includeVersions", sel.includeVersions)
        cfgSet("Cloud", "includeCoreJar", sel.includeCoreJar)
        cfgSet("Cloud", "includeRunningData", sel.includeRunningData)
    }

    var canRunBackup: Bool { !busy && restoreRecord == nil && auth == .ready && !selectedServers.isEmpty }

    func runBackup(mode: CloudUploadMode, names: [String]) {
        guard !busy, restoreRecord == nil else { return }
        if auth != .ready {
            lastError = L("请先在上面的「账号」区登录,再上传到云端。")
            return
        }
        guard !names.isEmpty else {
            lastError = L("请先勾选至少一个要备份的服务器。")
            return
        }
        writeSelectionToConfig()
        busy = true
        cancellingBackup = false
        lastError = ""
        lastResult = ""
        progressPhase = L("开始备份…")
        progressPercent = 0
        progressDetail = ""
        let cancellation = PassportLoginCancelFlag()
        backupCancel = cancellation
        DispatchQueue.global(qos: .userInitiated).async {
            var okCount = 0
            var lastErr = ""
            var anyCancelled = false
            for (i, name) in names.enumerated() {
                if cancellation.isCancelled { anyCancelled = true; break }
                let display = name + " · " + backupStamp()
                Task { @MainActor in
                    guard self.backupCancel === cancellation, !self.cancellingBackup else { return }
                    self.progressPhase = L("正在收集要备份的文件…")
                    self.progressDetail = name
                }
                let r = cloudRunBackup(serverName: name, displayName: display,
                                       progress: { phase, pct, detail in
                    Task { @MainActor in
                        guard self.backupCancel === cancellation, !self.cancellingBackup else { return }
                        self.progressPhase = cloudProgressText(phase)
                        // 多份时的总百分比:已完成的部分 + 本次的份额
                        let share = 100.0 / Double(max(1, names.count))
                        self.progressPercent = (Double(i) * share + share * Double(pct) / 100.0) / 100.0
                        self.progressDetail = detail
                    }
                }, cancel: { cancellation.isCancelled },
                                       selection: cloudSelectionForUploadMode(mode, serverName: name),
                                       recordEnvironment: true)
                if r.ok { okCount += 1 } else { lastErr = r.error }
                if cancellation.isCancelled {
                    anyCancelled = !r.ok || i + 1 < names.count
                    break
                }
            }
            Task { @MainActor in
                self.busy = false
                self.backupCancel = nil
                self.cancellingBackup = false
                self.reloadRecords()
                self.refreshQuota()
                var s = L("云备份结束:成功 ") + "\(okCount)/\(names.count)"
                if !lastErr.isEmpty { s += L(";最近一次失败: ") + lastErr }
                if anyCancelled { s += L("(已取消,未处理的服务器没有上传)") }
                self.lastResult = s
            }
        }
    }

    func cancelBackup() {
        guard let backupCancel else { return }
        backupCancel.cancel()
        cancellingBackup = true
        progressPhase = L("正在取消:当前分片结束后停止。")
    }
}

/// 阶段关键字(ASCII pack/hash/upload/complete/download/extract/verify/done)**不进 UI**;
/// UI 只显示本地化文案(§F6)。
func cloudProgressText(_ phase: String) -> String {
    switch phase {
    case "pack": return L("正在压缩打包…")
    case "hash": return L("正在计算校验值…")
    case "upload": return L("正在上传到云端…")
    case "retry": return L("正在等待服务端重试…")
    case "complete": return L("正在等待服务端校验…")
    case "download": return L("正在从云端下载…")
    case "extract": return L("正在解压备份包…")
    case "verify": return L("正在校验下载内容…")
    case "environment": return L("正在下载并验证原版本核心…")
    case "java_environment": return L("正在下载并验证 Java…")
    case "done": return L("完成")
    default: return L("正在准备…")
    }
}

// -------------------------------------------------------------------------------------------
// MARK: 云存档页
// -------------------------------------------------------------------------------------------

struct CloudSavePage: View {
    private struct UploadRequest: Identifiable {
        let id = UUID()
        let serverNames: [String]
    }

    @StateObject private var m = CloudSaveModel()
    @State private var uploadRequest: UploadRequest?

    var body: some View {
        ScrollView {
            VStack(alignment: .leading, spacing: 16) {
                // 0) 标题区
                VStack(alignment: .leading, spacing: 4) {
                    Text(L("云存档")).font(.system(size: 28, weight: .semibold))
                    Text(L("把服务器存档备份到云端:登录后可查看云端备份、恢复、改名与删除,也可以立刻把选中的服务器打包上传。"))
                        .font(.callout).foregroundStyle(.secondary)
                }

                // 1) 账号
                Card {
                    VStack(alignment: .leading, spacing: 10) {
                        Text(L("账号")).font(.headline)
                        accountSection
                    }
                }

                // 2) 云端备份
                Card {
                    VStack(alignment: .leading, spacing: 10) {
                        Text(L("云端备份")).font(.headline)
                        backupsSection
                    }
                }

                // 3) 立即备份
                Card {
                    VStack(alignment: .leading, spacing: 10) {
                        Text(L("立即备份")).font(.headline)
                        immediateSection
                    }
                }

                // 3.5) F2 · 常驻「核心文件补齐」入口
                //  恢复完成时那条对话框**只出现一次**;错过了(点稍后/关掉)之后用户仍然必须能回到
                //  这个动作 ⇒ 入口做成页面上**一直在**的一条。它本身**一个字节都不下载**:
                //  补齐一律交给既有「服务器安装 / 修复」流程,且必须由用户点按钮显式触发。
                if !m.handoffText.isEmpty {
                    Card {
                        VStack(alignment: .leading, spacing: 8) {
                            Text(L("核心文件补齐")).font(.headline)
                            Text(m.handoffText).font(.callout)
                            HStack {
                                Button(L("去补齐核心文件")) {
                                    // 显式触发:跳到「服务器管理」,由那里的安装/修复流程补齐
                                    gCloudHandoffRequest = m.handoffServer
                                }
                                Button(L("重新扫描(补齐后这条会自动消失)")) {
                                    let dir = cloudServerDirPath(m.handoffServer)
                                    let core = cloudServerCoreJarName(m.handoffServer)
                                    if cloudPreStartMissing(targetDir: dir, coreFileName: core).isEmpty {
                                        m.handoffText = ""
                                    }
                                }
                            }
                            Text(L("这条入口本身不下载任何东西;补齐动作要你点按钮才会开始。"))
                                .font(.caption).foregroundStyle(.secondary)
                        }
                    }
                }

                if let footerText {
                    Text(footerText).font(.callout).foregroundStyle(.secondary)
                        .frame(maxWidth: .infinity, alignment: .leading)
                }
            }
            .padding(24)
            .frame(maxWidth: 900, alignment: .leading)
            .frame(maxWidth: .infinity, alignment: .leading)
        }
        .safeAreaInset(edge: .bottom, spacing: 0) {
            if m.busy {
                VStack(alignment: .leading, spacing: 6) {
                    Divider()
                    HStack(spacing: 16) {
                        VStack(alignment: .leading, spacing: 4) {
                            Text(m.progressPhase + (m.progressDetail.isEmpty ? "" : " · " + m.progressDetail))
                                .font(.caption).lineLimit(1)
                            ProgressView(value: max(0, min(1, m.progressPercent)))
                                .accessibilityLabel(L("上传进度"))
                        }
                        Button(L("取消")) { m.cancelBackup() }
                            .disabled(m.cancellingBackup)
                    }
                    .padding(.horizontal, 24)
                    .padding(.bottom, 10)
                }
                .background(.regularMaterial)
            }
        }
        .sheet(isPresented: Binding(get: { m.restoreRecord != nil },
                                    set: { if !$0 { m.cancelRestore() } })) {
            restoreSheet
                .interactiveDismissDisabled(m.restoreBusy)
        }
        .sheet(item: $uploadRequest) { request in
            CloudUploadModeSheet(serverNames: request.serverNames) { mode in
                m.runBackup(mode: mode, names: request.serverNames)
            }
        }
        .onAppear { m.reloadServers(); m.reloadRecords(); m.syncSignedInAccount() }
        .onReceive(NotificationCenter.default.publisher(for: .passportDidSignIn)) { _ in
            m.syncSignedInAccount()
        }
    }

    private var restoreSheet: some View {
        VStack(alignment: .leading, spacing: 16) {
            Text(m.restorePreview == nil ? L("选择恢复目标") : L("恢复前请过一眼"))
                .font(.headline)
            ScrollView {
                VStack(alignment: .leading, spacing: 12) {
                    if let preview = m.restorePreview {
                        restoreConfirmation(preview)
                    } else {
                        TextField(L("目标服务器"), text: $m.restoreTarget)
                            .disabled(m.restoreBusy)
                        if !m.servers.isEmpty {
                            Menu(L("选择已有服务器")) {
                                ForEach(m.servers) { server in
                                    Button(server.name) { m.restoreTarget = server.name }
                                }
                            }
                            .disabled(m.restoreBusy)
                        }
                    }
                    if !m.restoreResult.isEmpty {
                        Text(m.restoreResult).font(.callout).foregroundStyle(.orange)
                            .textSelection(.enabled)
                    }
                }
                .frame(maxWidth: .infinity, alignment: .leading)
            }
            HStack(spacing: 12) {
                if m.restoreBusy {
                    ProgressView().controlSize(.small)
                    Text(m.restoreProgress).font(.caption).foregroundStyle(.secondary).lineLimit(2)
                }
                Spacer(minLength: 8)
                Button(L("取消")) { m.cancelRestore() }
                    .keyboardShortcut(.cancelAction)
                    .disabled(m.restoreBusy)
                if let preview = m.restorePreview {
                    Button(L("开始恢复")) { m.confirmRestore() }
                        .buttonStyle(.borderedProminent)
                        .disabled(m.restoreBusy || ((preview.targetExistedBefore || preview.attribution.needsUserDecision)
                                                    && !m.restoreConfirmed))
                } else {
                    Button(L("下一步")) { m.prepareRestore() }
                        .buttonStyle(.borderedProminent)
                        .disabled(m.restoreBusy || m.restoreTarget.isEmpty)
                }
            }
        }
        .padding(24)
        .frame(idealWidth: 500, maxWidth: 540, minHeight: 300, idealHeight: 360, maxHeight: 440)
    }

    private func restoreConfirmation(_ preview: CloudRestorePreview) -> some View {
        VStack(alignment: .leading, spacing: 12) {
            LabeledContent(L("目标服务器"), value: preview.targetServerName)
            LabeledContent(L("备份文件"), value: "\(preview.entries)" + L(" 个文件"))
            if preview.classification.overwriteCount > 0 {
                Text(L("将覆盖同名文件") + " · \(preview.classification.overwriteCount)" + L(" 个文件"))
                    .font(.callout).foregroundStyle(.orange)
            }
            if preview.attribution.needsUserDecision {
                Text(preview.attribution.reason).font(.callout).foregroundStyle(.orange)
            }
            if preview.targetExistedBefore || preview.attribution.needsUserDecision {
                Toggle(L("我确认恢复到此服务器"), isOn: $m.restoreConfirmed)
            }
            if preview.smartEnvironmentAvailable {
                Picker(L("恢复方式"), selection: $m.restoreWithEnvironment) {
                    Text(L("智能恢复")).tag(true)
                    Text(L("手动恢复")).tag(false)
                }
                .pickerStyle(.radioGroup)
                if m.restoreWithEnvironment {
                    Text(L("从镜像补齐核心并配置 Java 与启动参数。"))
                        .font(.caption).foregroundStyle(.secondary)
                }
            } else {
                Text(L("手动恢复")).font(.callout.weight(.semibold))
                if !preview.smartEnvironmentUnavailableReason.isEmpty {
                    Text(preview.smartEnvironmentUnavailableReason).font(.caption).foregroundStyle(.secondary)
                }
            }
            DisclosureGroup(L("配置与核验详情")) {
                VStack(alignment: .leading, spacing: 6) {
                    ForEach(Array(m.restoreChecklist.items.enumerated()), id: \.offset) { _, item in
                        LabeledContent(item.title, value: item.value.isEmpty ? item.suggested : item.value)
                    }
                    ForEach(Array(preview.layerAuditLines.enumerated()), id: \.offset) { _, line in
                        Text(line)
                    }
                }
                .font(.caption).foregroundStyle(.secondary).textSelection(.enabled)
            }
        }
        .disabled(m.restoreBusy)
    }

    private var footerText: String? {
        cloudFooterPick(lastError: (m.lastError, m.lastErrorSeq),
                        lastResult: (m.lastResult, m.lastResultSeq),
                        listError: (m.listError, m.listErrorSeq))
    }

    @ViewBuilder private var accountSection: some View {
        switch m.auth {
        case .notLoggedIn, .expired:
            VStack(alignment: .leading, spacing: 6) {
                if m.auth == .expired {
                    Text(L("登录已过期,请重新登录云存档账号。")).foregroundStyle(.orange)
                } else {
                    Text(L("还没有登录。登录会在系统浏览器里完成,请在那里输入手机号与短信验证码。"))
                        .foregroundStyle(.secondary)
                }
                HStack {
                    Button(m.loggingIn ? L("取消登录") : L("登录 / 注册")) {
                        m.startLogin()
                    }
                    if m.loggingIn { ProgressView().controlSize(.small) }
                }
                if !m.loginStatus.isEmpty {
                    Text(m.loginStatus).font(.callout).foregroundStyle(.secondary).textSelection(.enabled)
                }
            }
        case .ready:
            VStack(alignment: .leading, spacing: 6) {
                HStack {
                    Text(L("已登录")).font(.headline)
                    if !m.quota.phoneMasked.isEmpty {
                        Text(m.quota.phoneMasked).foregroundStyle(.secondary)
                    }
                }
                if m.quotaBusy {
                    Text(L("正在读取云端用量…")).foregroundStyle(.secondary)
                } else if !m.quotaError.isEmpty {
                    Text(m.quotaError).foregroundStyle(.orange)
                } else {
                    Text(quotaLine(m.quota)).font(.callout)
                }
                HStack {
                    Button(L("刷新用量")) { m.refreshQuota() }
                    Button(L("登出")) { m.doLogout() }
                }
            }
        }
    }

    @ViewBuilder private var backupsSection: some View {
        HStack {
            Button(L("刷新列表")) { m.refreshList() }
            if m.listBusy { ProgressView().controlSize(.small) }
        }
        if m.records.isEmpty {
            Text(m.listBusy ? L("正在读取云端备份…") : L("云端还没有备份。")).foregroundStyle(.secondary)
        } else {
            VStack(alignment: .leading, spacing: 8) {
                ForEach(m.records, id: \.id) { rec in
                    HStack(alignment: .top, spacing: 12) {
                        VStack(alignment: .leading, spacing: 2) {
                            let displayName: String = rec.name.isEmpty ? L("(未命名备份)") : rec.name
                            let meta: String = L("服务器: ") + rec.server + " · "
                                + cloudStateText(rec.state) + " · " + cloudSizeText(rec.sizeBytes)
                            Text(displayName).font(.body)
                            Text(meta).font(.caption).foregroundStyle(.secondary)
                            if rec.partCount > 1 {
                                Text("\(rec.partsReady)/\(rec.partCount)" + L(" 卷就绪"))
                                    .font(.caption).foregroundStyle(.secondary)
                            }
                        }
                        Spacer()
                        // 未完成的备份(**真的**只能继续上传或放弃):按 §5.3 的判据给出这两条
                        if !cloudRecordIsReady(rec) {
                            Button(L("继续上传")) { m.resumeUpload(rec) }
                            Button(L("放弃并删除")) { m.abandonAndDelete(rec) }
                        } else {
                            Button(L("恢复")) { m.beginRestore(rec) }
                                .disabled(m.busy)
                        }
                        Button(L("改名")) { m.beginRename(rec) }
                        Button(L("删除")) { m.delete(rec) }
                    }
                    Divider()
                }
            }
            if !m.deleteNote.isEmpty {
                Text(L("备份已从云端删除,我们自己的配额账本已经释放。")).font(.caption)
                    .foregroundStyle(.secondary)
                Text(m.deleteNote).font(.caption2).foregroundStyle(.secondary)
            } else if !m.records.isEmpty {
                Text(L("删除会立即释放我们自己的配额账本;123 云盘平台侧的容量要等你在 123 云盘客户端清空回收站后才真正释放。"))
                    .font(.caption2).foregroundStyle(.secondary)
            }
        }
        // 改名(真的调用 PATCH /backups/{id})
        if m.renameTarget != nil {
            HStack(spacing: 8) {
                Text(L("重命名云端备份")).font(.callout)
                TextField(L("名字"), text: $m.renameText).frame(width: 220)
                Button(L("确定")) { m.commitRename() }
                Button(L("取消")) { m.renameTarget = nil }
            }
            Text(L("名字长度 1..80 个字符,不能包含控制字符。")).font(.caption2).foregroundStyle(.secondary)
        }
    }

    @ViewBuilder private var immediateSection: some View {
        Text(L("选择要备份的服务器(可多选)")).font(.callout)
        if m.servers.isEmpty {
            Text(L("还没有服务器。")).foregroundStyle(.secondary)
        } else {
            LazyVGrid(columns: [GridItem(.adaptive(minimum: 200), spacing: 8)],
                      alignment: .leading, spacing: 6) {
                ForEach(m.servers) { s in
                    Toggle(isOn: Binding(
                        get: { m.selectedServers.contains(s.name) },
                        set: { on in
                            if on { m.selectedServers.insert(s.name) }
                            else { m.selectedServers.remove(s.name) }
                        })) {
                        Text(s.name).lineLimit(1)
                    }
                }
            }
        }
        HStack {
            Button(L("重新扫描")) { m.reloadServers() }
        }
        Text(L("备份内容")).font(.callout)
        // 8 个勾选(**真的写配置,也真的决定包里的东西** —— 不是预设贴纸)
        LazyVGrid(columns: [GridItem(.adaptive(minimum: 260), spacing: 8)],
                  alignment: .leading, spacing: 4) {
            Toggle(L("存档(世界数据)"), isOn: $m.sel.includeWorlds)
            Toggle(L("模组(mods/)"), isOn: $m.sel.includeMods)
            Toggle(L("插件(plugins/)"), isOn: $m.sel.includePlugins)
            Toggle(L("服务器配置(config/)"), isOn: $m.sel.includeConfig)
            Toggle(L("依赖库(libraries/,体积大,可重新下载)"), isOn: $m.sel.includeLibraries)
            Toggle(L("版本文件(versions/,体积大,可重新下载)"), isOn: $m.sel.includeVersions)
            Toggle(L("核心 jar(server.jar 本体,可重新下载)"), isOn: $m.sel.includeCoreJar)
            Toggle(L("运行中的数据(打开后备份可能不一致)"), isOn: $m.sel.includeRunningData)
        }
        .onChange(of: m.sel.includeWorlds) { _, _ in m.writeSelectionToConfig() }
        .onChange(of: m.sel.includeMods) { _, _ in m.writeSelectionToConfig() }
        .onChange(of: m.sel.includePlugins) { _, _ in m.writeSelectionToConfig() }
        .onChange(of: m.sel.includeConfig) { _, _ in m.writeSelectionToConfig() }
        .onChange(of: m.sel.includeLibraries) { _, _ in m.writeSelectionToConfig() }
        .onChange(of: m.sel.includeVersions) { _, _ in m.writeSelectionToConfig() }
        .onChange(of: m.sel.includeCoreJar) { _, _ in m.writeSelectionToConfig() }
        .onChange(of: m.sel.includeRunningData) { _, _ in m.writeSelectionToConfig() }
        Text(cloudFilterSummary(m.sel)).font(.caption).foregroundStyle(.secondary)
        HStack {
            Button(L("把这套预设套用到所选服务器")) { m.applyPresetToSelectedServers() }
                .disabled(m.selectedServers.isEmpty)
            Text(L("每台服务器的实际内容以卡片上的「备份内容…」为准,自动备份也按那一份跑。"))
                .font(.caption).foregroundStyle(.secondary)
        }

        Button(L("立即上传")) {
            let names = m.selectedServers.sorted()
            guard !names.isEmpty else { return }
            uploadRequest = UploadRequest(serverNames: names)
        }
        .buttonStyle(.borderedProminent)
        .disabled(!m.canRunBackup)
    }
}

/// 这份备份**上传完成了吗**(`ready` 才算完成;多分卷要求卷全就绪)。
/// 未完成 ⇒ 只能「继续上传」或「放弃并删除」——「恢复」对它没有意义(服务端会拒)。
func cloudRecordIsReady(_ rec: CloudBackupRecord) -> Bool {
    if rec.state != "ready" { return false }
    if rec.partCount > 1 && rec.partsReady < rec.partCount { return false }
    return true
}

func cloudStateText(_ state: String) -> String {
    switch state {
    case "ready": return L("可用")
    case "uploading", "upload": return L("上传中")
    case "verifying": return L("校验中")
    case "": return L("未知")
    default: return state
    }
}

func cloudSizeText(_ bytes: Int64) -> String {
    if bytes <= 0 { return "-" }
    if bytes >= 1024 * 1024 * 1024 {
        return String(format: "%.2f GB", Double(bytes) / 1073741824.0)
    }
    if bytes >= 1024 * 1024 { return String(format: "%.1f MB", Double(bytes) / 1048576.0) }
    if bytes >= 1024 { return String(format: "%.1f KB", Double(bytes) / 1024.0) }
    return "\(bytes) B"
}

func quotaLine(_ q: CloudQuotaInfo) -> String {
    var s = L("已用 ") + cloudSizeText(q.usedBytes) + " / " + cloudSizeText(q.quotaBytes)
    s += " · " + "\(q.backupCount)" + L(" 份备份")
    if q.trashedBytes > 0 {
        s += L(";其中回收站占用 ") + cloudSizeText(q.trashedBytes)
    }
    return s
}


// -------------------------------------------------------------------------------------------
// MARK: F10 · 设置页「云存档」分节(自动备份日程;**无地址字段**)
// -------------------------------------------------------------------------------------------

struct SettingsCloudPane: View {
    @AppStorage("langTick") private var langTick = 0
    @State private var enabled = cfgBool("Cloud", "autoBackupEnabled", false)
    @State private var dailyAt = cfgString("Cloud", "dailyAt", "04:00")
    // ⚠ 这两个是**文本**状态,不是 `Int` 绑定(独立审计 H1(b)):旧的
    // `TextField(value:format:.number)` 会把 2147483648 这种输入直接交给 `cfgSet(…, Int)`
    // ⇒ `Int32(value)` 崩在提交那一步。现在只有 `cloudScheduleNumbers(...)` 判定为合法才落盘。
    @State private var intervalText = cfgString("Cloud", "intervalMinutes", "0")
    @State private var keepCountText = cfgString("Cloud", "keepCount", "7")
    @State private var servers = cloudJsonStringArray(cfgString("Cloud", "servers", "[]"))
    @State private var status = ""
    @State private var allServers: [String] = []

    private func pushConfig() {
        guard cloudValidDailyAt(dailyAt) else {
            status = SettingsPageChrome.Cloud.invalidTime
            return
        }
        // 两个数字框先过闸:非法(空/非数字)⇒ **这次什么都不写**并说明;
        // 超上限 ⇒ 夹到上限再写,并把夹过的值回填到框里 + 说明(绝不带着越界值去碰桥的 int)。
        let numbers = cloudScheduleNumbers(intervalText: intervalText, keepText: keepCountText)
        let interval: Int
        let keepCount: Int
        var clampNote = ""
        switch numbers {
        case .rejected(let note):
            status = note
            return
        case .ok(let iv, let kc, let note):
            interval = iv
            keepCount = kc
            intervalText = "\(iv)"
            keepCountText = "\(kc)"
            clampNote = note
        }
        cfgSet("Cloud", "autoBackupEnabled", enabled)
        cfgSet("Cloud", "dailyAt", dailyAt)
        cfgSet("Cloud", "intervalMinutes", interval)
        cfgSet("Cloud", "keepCount", keepCount)
        cfgSet("Cloud", "servers", "[]")
        if let d = try? JSONSerialization.data(withJSONObject: servers),
           let s = String(data: d, encoding: .utf8) {
            cfgSet("Cloud", "servers", s)
        }
        var c = cloudAutoConfigFromSettings()
        c.enabled = enabled
        c.dailyAt = dailyAt
        c.intervalMinutes = interval
        c.keepCount = keepCount
        c.servers = servers
        _ = CloudScheduler.shared.setConfig(c)   // ★ 含"刚启用不补跑"
        if enabled { CloudScheduler.shared.start() } else { CloudScheduler.shared.stop() }
        // 夹过的值要**明说**(桌面端是静默夹,这里比它更诚实);没夹才是常规的「已保存：…」。
        status = clampNote.isEmpty ? (L("已保存：") + dailyAt) : clampNote
    }

    var body: some View {
        let _ = langTick
        SettingsGroup(title: SettingsPageChrome.Cloud.title,
                      note: SettingsPageChrome.Cloud.enableHelp) {
            Toggle(SettingsPageChrome.Cloud.enable, isOn: $enabled)
                .onChange(of: enabled) { _, _ in pushConfig() }
            HStack {
                Text(SettingsPageChrome.Cloud.dailyAt)
                TextField("04:00", text: $dailyAt).frame(width: 90)
                    .onSubmit { pushConfig() }
                Text(SettingsPageChrome.Cloud.dailyAtHelp).font(.caption).foregroundStyle(.secondary)
            }
            HStack {
                Text(SettingsPageChrome.Cloud.interval)
                TextField("0", text: $intervalText).frame(width: 70)
                    .onSubmit { pushConfig() }
                Text(SettingsPageChrome.Cloud.intervalHelp).font(.caption).foregroundStyle(.secondary)
            }
            HStack {
                Text(SettingsPageChrome.Cloud.keepCount)
                TextField("7", text: $keepCountText).frame(width: 70)
                    .onSubmit { pushConfig() }
                Text(SettingsPageChrome.Cloud.keepCountHelp).font(.caption).foregroundStyle(.secondary)
            }
        }
        SettingsGroup(title: SettingsPageChrome.Cloud.servers,
                      note: SettingsPageChrome.Cloud.serversHelp) {
            if allServers.isEmpty {
                Text(L("还没有服务器。")).foregroundStyle(.secondary)
            } else {
                ForEach(allServers, id: \.self) { name in
                    Toggle(name, isOn: Binding(
                        get: { servers.contains(name) },
                        set: { on in
                            if on { if !servers.contains(name) { servers.append(name) } }
                            else { servers.removeAll { $0 == name } }
                            pushConfig()
                        }))
                }
            }
        }
        SettingsGroup(title: SettingsPageChrome.Cloud.lastRun) {
            HStack {
                Button(SettingsPageChrome.Cloud.refresh) {
                    let last = CloudBackupStore.shared.lastRunText()
                    let next = CloudScheduler.shared.nextRunText()
                    status = SettingsPageChrome.Cloud.lastRun
                        + (last.isEmpty ? SettingsPageChrome.Cloud.never : last)
                        + " · " + SettingsPageChrome.Cloud.nextRun
                        + (next.isEmpty ? L("(未启用)") : next)
                }
                if !status.isEmpty {
                    Text(status).font(.caption).foregroundStyle(.secondary)
                }
            }
            Text(SettingsPageChrome.Cloud.contentNote).font(.caption).foregroundStyle(.secondary)
        }
        .onAppear {
            let json = String(cString: ccgsl_core_servers_json())
            if let d = json.data(using: .utf8),
               let list = try? JSONSerialization.jsonObject(with: d) as? [[String: Any]] {
                allServers = list.compactMap { $0["name"] as? String }
            }
        }
    }
}

/// F2:云存档页请求「去补齐核心文件」的**跨页信号**(由 AppState 消费;空 = 没有请求)。
/// ⚠ H6:这个变量**必须有读者** —— 曾经只写不读 = 假控件。读者在 `App.body` 的
/// `.onChange(of: gCloudHandoffRequest)`:切到「服务器管理」并把那台服务器打开
/// (核心文件补齐的既有入口就在服务器窗口里,本入口**不自己下载任何字节**)。
var gCloudHandoffRequest = ""

struct CloudUploadModeSheet: View {
    let serverNames: [String]
    let onConfirm: (CloudUploadMode) -> Void
    @Environment(\.dismiss) private var dismiss
    @State private var mode: CloudUploadMode
    private let smartUnavailableReason: String

    init(serverNames: [String], onConfirm: @escaping (CloudUploadMode) -> Void) {
        self.serverNames = serverNames
        self.onConfirm = onConfirm
        smartUnavailableReason = serverNames.lazy.map { cloudSmartUploadUnavailableReason(serverName: $0) }
            .first { !$0.isEmpty } ?? ""
        _mode = State(initialValue: smartUnavailableReason.isEmpty ? .smart : .custom)
    }

    var body: some View {
        VStack(alignment: .leading, spacing: 14) {
            Text(L("选择上传模式")).font(.headline)
            Text(serverNames.joined(separator: "、"))
                .font(.caption).foregroundStyle(.secondary).lineLimit(2)
            Picker(L("选择上传模式"), selection: $mode) {
                Text(L("智能上传")).tag(CloudUploadMode.smart)
                    .disabled(!smartUnavailableReason.isEmpty)
                Text(L("全量上传")).tag(CloudUploadMode.full)
                Text(L("自定义上传")).tag(CloudUploadMode.custom)
            }
            .labelsHidden()
            .pickerStyle(.radioGroup)
            Text(modeDescription).font(.callout).foregroundStyle(.secondary)
                .frame(minHeight: 34, alignment: .topLeading)
            if !smartUnavailableReason.isEmpty {
                Text(smartUnavailableReason).font(.caption).foregroundStyle(.secondary)
            }
            HStack {
                Spacer()
                Button(L("取消")) { dismiss() }.keyboardShortcut(.cancelAction)
                Button(L("开始上传")) {
                    dismiss()
                    onConfirm(mode)
                }
                .buttonStyle(.borderedProminent)
                .disabled(mode == .smart && !smartUnavailableReason.isEmpty)
            }
        }
        .padding(24)
        .frame(idealWidth: 480, maxWidth: 520)
    }

    private var modeDescription: String {
        switch mode {
        case .smart: return L("备份世界、模组、插件和必要配置，记录可重建的运行环境。")
        case .full: return L("包含核心、依赖库和版本文件，占用更多云空间。")
        case .custom: return L("按各服务器的「备份内容」设置上传。")
        }
    }
}

struct CloudUploadToCloudButton: View {
    let serverName: String
    @State private var busy = false
    @State private var msg = ""
    @State private var showUploadMode = false

    var body: some View {
        VStack(alignment: .leading, spacing: 4) {
            HStack {
                Button(L("上传到云")) {
                    guard cloudAuthState() == .ready else {
                        msg = SettingsPageChrome.Cloud.notLoggedIn
                        return
                    }
                    showUploadMode = true
                }
                .disabled(busy)
                if busy { ProgressView().controlSize(.small) }
            }
            if !msg.isEmpty {
                Text(msg).font(.caption).foregroundStyle(.secondary)
            }
        }
        .sheet(isPresented: $showUploadMode) {
            CloudUploadModeSheet(serverNames: [serverName], onConfirm: upload)
        }
    }

    private func upload(_ mode: CloudUploadMode) {
        guard !busy else { return }
        guard cloudAuthState() == .ready else {
            msg = SettingsPageChrome.Cloud.notLoggedIn
            return
        }
        busy = true
        msg = L("正在上传到云端…(可在任务中心查看进度)")
        let name = serverName
        DispatchQueue.global(qos: .userInitiated).async {
            let result = cloudRunBackup(serverName: name, displayName: name + " · " + backupStamp(),
                                        progress: nil, cancel: nil,
                                        selection: cloudSelectionForUploadMode(mode, serverName: name),
                                       recordEnvironment: true)
            Task { @MainActor in
                busy = false
                msg = result.ok ? L("已上传到云存档。") : (L("上传失败: ") + result.error)
            }
        }
    }
}
