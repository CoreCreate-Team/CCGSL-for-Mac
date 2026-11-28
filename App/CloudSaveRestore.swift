//
//  App/CloudSaveRestore.swift
//  CCGSL(macOS)· 云存档:包内清单 + **两阶段恢复**(桌面端 `core/CCGSLRestoreFlow.h` +
//  `core/CCGSLBackup.cpp` 的 `prepareRestore`/`applyPreparedRestore` + `core/CCGSLBackupManifest.h`)
//
//  契约要点(逐条来自桌面端源码,不是自拟):
//    · **两阶段**:阶段一(下载 + 逐卷校验 + 读包内清单逐条核对 + 算"将要恢复什么")
//      **目标目录零改动**;中间夹 UI 确认清单(可取消);阶段二 登记 → 落地 → 配置 → 记录。
//    · **合并语义**:只做「建目录 + 覆盖写文件」,**从不删除目标里的任何东西**;
//      下载/校验阶段失败 ⇒ 目标目录一个字节都不动。
//    · 两条硬约束:① `createServer` 必须在落地**之前**;② **显式登记**。
//    · `applyStarted` 记事实;**`rolledBackAfterApply` 恒为 false ——「已落地的文件绝不回滚」**。
//    · 本机已有同名服务器 ⇒ `targetExistedBefore = true` ⇒ **不许静默覆盖**(要用户确认)。
//    · 归属:`server_id` 优先;名字冲突 / 身份不一致 ⇒ **需要用户决定**。
//    · 缺核心文件 ⇒ 响亮报告 + 交接(**绝不静默下载**;必须用户显式触发)。
//
//  包内清单:`CCGSLBackupManifest.json`(**根级**条目,不进 payload ⇒ 不会落成用户服务器
//  目录里的一个文件)。清单里**不带任何打包时刻**(确定性:同输入 ⇒ 同字节),
//  也**不放任何文件内容字节**(凭据纪律)。
//

import Foundation

// ===========================================================================================
// MARK: 包内清单
// ===========================================================================================

let kCloudManifestEntryName = "CCGSLBackupManifest.json"
let kCloudManifestKind = "ccgsl.backup.manifest"
let kCloudManifestVersion = 1

struct CloudManifestEntry {
    var path = ""
    var size: Int64 = 0
    var tree = "server"
    var explicit = false
}

struct CloudBackupManifest {
    var ok = false
    var error = ""
    var version = 0
    var kind = ""
    var serverName = ""
    var serverId = ""
    var serverIdRegistered = false
    var partIndex = 0
    var partCount = 0
    var excludedCount: Int64 = 0
    var selectionSource = ""
    var effective = CloudBackupSelection()
    var entries: [CloudManifestEntry] = []
    var entriesBytes: Int64 = 0
}

/// 构造清单 JSON(**确定性**:条目按 path 排序、不带墙钟)。
func cloudBuildManifestJSON(serverName: String, serverId: String, partIndex: Int, partCount: Int,
                            excludedCount: Int64, source: String, effective: CloudBackupSelection,
                            entries: [(path: String, size: Int64, tree: String)],
                            explicitPaths: [String]) -> String {
    var root: [String: Any] = [
        "manifest_version": kCloudManifestVersion,
        "manifest_kind": kCloudManifestKind,
        "server_name": serverName,
        "server_id": serverId,
        // 没登记就**说出来**:恢复路径据此知道"包内归属只能靠名字"
        "server_id_registered": !serverId.isEmpty,
        "part_index": partIndex,
        "part_count": partCount,
        "excluded_count": excludedCount,
        "selection_source": source,
        "selection": cloudSelectionToJSON(effective),
    ]
    let sorted = entries.sorted { $0.path < $1.path }
    var arr: [Any] = []
    var bytes: Int64 = 0
    for e in sorted {
        bytes += e.size
        arr.append(["path": e.path, "size": e.size, "tree": e.tree,
                    "explicit": explicitPaths.contains(e.path)])
    }
    root["entries"] = arr
    root["entries_count"] = arr.count
    root["entries_bytes"] = bytes
    guard let d = try? JSONSerialization.data(withJSONObject: root, options: [.sortedKeys]),
          let s = String(data: d, encoding: .utf8) else { return "" }
    // 凭据纪律:清单里不许出现敏感值(形状扫描;命中即拒)
    var hits: [CloudCredentialHit] = []
    var notes: [String] = []
    if cloudManifestHasSecrets(s, &hits, &notes) { return "" }
    return s
}

/// 清单的**凭据负向断言**:命中即为"清单形状非法"(清单只该有路径/字节数/布尔)。
func cloudManifestHasSecrets(_ json: String, _ hits: inout [CloudCredentialHit],
                             _ notes: inout [String]) -> Bool {
    let scanner = CloudCredentialScanner()
    scanner.beginEntry(kCloudManifestEntryName)
    scanner.feed(Data(json.utf8))
    scanner.endEntry()
    hits = scanner.hits
    for h in hits { notes.append("manifest:\(h.entry):\(h.shape)") }
    return !hits.isEmpty
}

func cloudParseManifest(_ json: String) -> CloudBackupManifest {
    var m = CloudBackupManifest()
    guard let d = json.data(using: .utf8),
          let o = try? JSONSerialization.jsonObject(with: d) as? [String: Any] else {
        m.error = "包内清单不是 JSON 对象"
        return m
    }
    m.version = cloudInt(o, "manifest_version")
    m.kind = cloudStr(o, "manifest_kind")
    if m.kind != kCloudManifestKind {
        m.error = "包内清单的 kind 不对:" + m.kind
        return m
    }
    m.serverName = cloudStr(o, "server_name")
    m.serverId = cloudStr(o, "server_id")
    m.serverIdRegistered = cloudBool(o, "server_id_registered") || !m.serverId.isEmpty
    m.partIndex = cloudInt(o, "part_index")
    m.partCount = cloudInt(o, "part_count")
    m.excludedCount = cloudInt64(o, "excluded_count")
    m.selectionSource = cloudStr(o, "selection_source")
    if let sel = o["selection"] {
        let (s, bad) = cloudSelectionFromJSON(sel)
        if bad {
            m.error = "清单里的 selection 形状不符"
            return m
        }
        m.effective = s
    }
    guard let arr = o["entries"] as? [Any] else {
        m.error = "清单里没有 entries 数组"
        return m
    }
    for e in arr {
        guard let eo = e as? [String: Any], !cloudStr(eo, "path").isEmpty else {
            m.error = "entries 里有一条没有 path"
            return m
        }
        m.entries.append(CloudManifestEntry(path: cloudStr(eo, "path"),
                                            size: cloudInt64(eo, "size"),
                                            tree: cloudStr(eo, "tree").isEmpty ? "server" : cloudStr(eo, "tree"),
                                            explicit: cloudBool(eo, "explicit")))
    }
    m.entriesBytes = cloudInt64(o, "entries_bytes")
    m.ok = true
    return m
}

/// 把清单作为**根级条目**加进已经打好的 zip。
/// 冲突处理:payload 里若**恰好**有同名根文件 ⇒ **响亮失败**(绝不静默漏掉清单)。
func cloudAttachManifestToZip(_ zipPath: String, manifestJSON: String,
                              error: inout String) -> Bool {
    error = ""
    let listing = cloudZipEntries(zipPath)
    for e in listing.entries where e == kCloudManifestEntryName {
        error = L("包内已有一个同名文件,清单不能静默覆盖它:") + kCloudManifestEntryName
        return false
    }
    let dir = (zipPath as NSString).deletingLastPathComponent
    let manifestPath = (dir as NSString).appendingPathComponent(kCloudManifestEntryName)
    guard (try? Data(manifestJSON.utf8).write(to: URL(fileURLWithPath: manifestPath))) != nil else {
        error = L("清单写不进临时目录")
        return false
    }
    let pr = Process()
    pr.executableURL = URL(fileURLWithPath: "/usr/bin/zip")
    // -j:丢掉目录前缀 ⇒ 条目就是根级 `CCGSLBackupManifest.json`
    pr.arguments = ["-q", "-j", zipPath, manifestPath]
    pr.standardError = Pipe()
    do { try pr.run() } catch let spawnError {
        _ = spawnError
        error = L("清单没能加进包(打包工具起不来)")
        return false
    }
    pr.waitUntilExit()
    guard pr.terminationStatus == 0 else {
        error = L("清单没能加进包(打包退出码 ") + "\(pr.terminationStatus))"
        return false
    }
    try? FileManager.default.removeItem(atPath: manifestPath)
    return true
}

/// 从包里读回清单(单卷与逐卷共用)。
func cloudReadManifestFromZip(_ zipPath: String) -> CloudBackupManifest {
    let data = csTarEntryData(zipPath, kCloudManifestEntryName)
    guard let d = data, let s = String(data: d, encoding: .utf8) else {
        var m = CloudBackupManifest()
        m.error = "包里没有清单(" + kCloudManifestEntryName + ")"
        return m
    }
    return cloudParseManifest(s)
}

/// **包内条目名安全闸**(H1;语义照抄桌面端 `core/CCGSLZipUtils.cpp:144-166` 的 `safeEntryName()`,
/// 并按 mac 的恢复路径再收紧一档)。桌面端在**解压前逐条**挡住,这里在**列条目(阶段一)与落盘(阶段二)
/// 两处**都挡 —— 只挡一处不够:阶段一的"清单 ↔ 条目"核对挡不住穿越路径,因为清单就在**同一个**
/// zip 里,攻击者把恶意路径同时写进 `entries[]` 即可通过 missing/extra 检查。
/// 拒绝的形态:
///   · 空名 / 前导 '/' 或 '\\'(绝对路径);Windows 盘符(`C:`)与 UNC(`\\server\share`);
///   · 任何 `..` 段(反斜杠先归一为 '/' 再切段,`..\x` 与 `../x` 等价);
///   · 含控制字符(会污染日志/记录);
///   · 归一后为空('.' 段被折掉后什么都不剩)。
/// 允许:`a/b.txt`、`a/./b.txt`(折掉 '.' 段)、中文与空格。
func cloudSafeEntryName(_ raw: String) -> Bool {
    guard !raw.isEmpty else { return false }
    // 反斜杠归一(H1 里点名的 `..\win-outside.txt`)
    var name = raw.replacingOccurrences(of: "\\", with: "/")
    if name.hasPrefix("/") { return false }
    // 盘符 / UNC(绝对路径的另一种写法)
    if name.count >= 2, name[name.index(name.startIndex, offsetBy: 1)] == ":" { return false }
    for u in name.unicodeScalars where u.value < 0x20 || u.value == 0x7F { return false }
    var parts: [String] = []
    for seg in name.split(separator: "/", omittingEmptySubsequences: true) {
        let t = String(seg)
        if t == "." { continue }
        if t == ".." { return false }        // ← 穿越的唯一形式
        if t.isEmpty { continue }
        parts.append(t)
    }
    if parts.isEmpty { return false }
    name = parts.joined(separator: "/")
    return !name.isEmpty
}

/// 一次条目安全扫描的结果(阶段一用它给出**如实**的失败原因)。
struct CloudEntrySafetyReport {
    var unsafe: [String] = []
    var total = 0
    var ok: Bool { unsafe.isEmpty }
    var summary: String {
        unsafe.isEmpty ? "" : L("包内含不安全路径的条目: ") + unsafe.prefix(5).joined(separator: "、")
            + (unsafe.count > 5 ? L("等 ") + "\(unsafe.count)" + L(" 条") : "")
    }
}

/// 扫描一批条目名(阶段一:清单条目 + 包内条目都扫)。
func cloudScanEntryNames(_ names: [String]) -> CloudEntrySafetyReport {
    var r = CloudEntrySafetyReport()
    r.total = names.count
    var seen = Set<String>()
    for n in names where !cloudSafeEntryName(n) {
        if seen.contains(n) { continue }   // 同一个条目可能在"包内条目"与"清单条目"里各出现一次
        seen.insert(n)
        r.unsafe.append(n)
    }
    return r
}

/// 取包内某条目字节(**流式工具 bsdtar**;中文条目名安全 —— 见 CloudSaveTransfer 的说明)。
/// ⚠ 调用方**必须先过 `cloudSafeEntryName`**:bsdtar 会把 `../x` 原样交给 stdout,内容本身没问题,
/// 但"把内容写到哪"必须由我们决定(H1 出问题的正是这一步)。
func csTarEntryData(_ zipPath: String, _ entry: String, maximumBytes: Int? = nil) -> Data? {
    let pr = Process()
    pr.executableURL = URL(fileURLWithPath: "/usr/bin/tar")
    pr.arguments = ["-xOf", zipPath, "./" + entry]
    // H7:显式带上 UTF-8 locale(GUI 进程可能一个 locale 变量都没有)
    pr.environment = cloudToolEnvironment()
    let out = Pipe()
    pr.standardOutput = out
    pr.standardError = FileHandle.nullDevice
    do { try pr.run() } catch { return nil }
    var data = Data()
    while true {
        let chunk = out.fileHandleForReading.availableData
        if chunk.isEmpty { break }
        if let limit = maximumBytes, chunk.count > limit - data.count {
            pr.terminate()
            out.fileHandleForReading.closeFile()
            pr.waitUntilExit()
            return nil
        }
        data.append(chunk)
    }
    pr.waitUntilExit()
    return pr.terminationStatus == 0 ? data : nil
}

// ===========================================================================================
// MARK: 恢复:分类 / 清单核对 / 归属 / 交接 / 启动前清单
// ===========================================================================================

struct CloudRestoreFileClassification {
    var sameNameOverwrites: [String] = []
    var newFiles: [String] = []
    var localOnlyKept: [String] = []
    var presentCoreFiles: [String] = []
    var missingCoreFiles: [String] = []
    var overwriteCount = 0
    var newCount = 0
    var localOnlyCount = 0
}

struct CloudRestorePackageVerification {
    var ok = false
    var error = ""
    /// H1:包内**不安全路径**的条目名(`..` 段 / 绝对路径 / 控制字符)—— 非空即中止
    var unsafe: [String] = []
    var downloadedParts = 0
    var declaredPartCount = 0
    var manifestEntries: Int64 = 0
    var manifestEntriesBytes: Int64 = 0
    var manifestPresent = false
    var problems: [String] = []
    var missing: [String] = []
    var extra: [String] = []
    var sizeMismatch: [String] = []
    var partInconsistent: [String] = []
}

struct CloudCoreFileHandoff {
    var needed = false
    var missing: [String] = []
    var headline = ""
    var actionLabel = ""
    var nextStep = ""
    // 五条契约(§Σ.9.1 第 2 条 + §B10.1):缺一条判据就红。
    var requiresExplicitUserTrigger = true
    var visibleAndCancellable = true
    var preConfirmList = true
    var silentDownload = false          // 恒 false:绝不静默下载
    var claimsDirectStart = false        // 恒 false:不许承诺"可以直接启动"
    var crossDeviceUnverified = true
}

struct CloudAttribution {
    var kind = "unknown_identity"     // server_id / name_match / name_conflict / new_server / unknown_identity
    var sameServer = false
    var needsUserDecision = false     // ⇒ 第 2 层(不静默选择)
    var reason = ""
    var identitySource = "none"       // server_id / name / none
}

struct CloudChecklistItem {
    var keyPath = ""
    var title = ""
    var suggested = ""
    var value = ""
    var decided = false
    var acceptsSuggested = false
}

struct CloudRestoreChecklist {
    var items: [CloudChecklistItem] = []
    var headline = ""
    var undecidedCount: Int { items.filter { !$0.decided }.count }
}

struct CloudRestorePreview {
    var ok = false
    var error = ""
    var backupId = ""
    var targetServerName = ""
    var targetIsNewServer = false
    var targetExistedBefore = false
    var targetIdentity: CloudRestoreTargetIdentity?
    var parts = 0
    var entries: Int64 = 0
    var entriesBytes: Int64 = 0
    var localExistingFiles: Int64 = 0
    var sessionDir = ""
    var zipPaths: [String] = []
    var manifest: CloudBackupManifest?
    var recipe: CloudRestoreRecipe?
    var smartEnvironmentUnavailableReason = L("此备份没有可用的运行环境清单。")
    var smartEnvironmentAvailable: Bool { recipe?.nativeSupported == true && smartEnvironmentUnavailableReason.isEmpty }
    var manifestPartCount = 0
    var verification = CloudRestorePackageVerification()
    var classification = CloudRestoreFileClassification()
    var handoff = CloudCoreFileHandoff()
    var checklist = CloudRestoreChecklist()
    var attribution = CloudAttribution()
    var attributionLine = ""
    var selectionSummary = ""
    var previewText = ""
    var layerAuditLines: [String] = []
    var problems: [String] = []
}

struct CloudRestoreOutcome {
    var ok = false
    var smartEnvironmentApplied = false
    var error = ""
    var targetServerName = ""
    var targetWasNewServer = false
    var targetRegisteredExplicitly = false
    var entries: Int64 = 0
    var parts = 0
    var filesApplied = false
    var writtenFiles = 0
    var configApplied = false
    var createServerOk = false
    var createdByThisCall = false
    var applyStarted = false
    var rolledBackAfterApply = false        // **恒为 false**
    var orderConstraint = ""
    var registrationConstraint = ""
    var rollbackSafety = ""
    var preStartOk = false
    var preStartMissing: [String] = []
    var preStartSummary = ""
    var auditLines: [String] = []
    var checklistLines: [String] = []
    var rejectedLines: [String] = []
    var coreFileMissing: [String] = []
    var coreFileHandoff = ""
    var attributionLine = ""
    var visibleRecord = ""
    /// H2:每服务器配置**实际落到**的位置(空 = 包里没有配置)
    var configLandedInto = ""
}

/// 该服务器目录里**已有**的文件(相对路径;用于分类与"从不删除"的取证)。
func cloudListTargetFiles(_ dir: String) -> [String] {
    var out: [String] = []
    guard let en = FileManager.default.enumerator(atPath: dir) else { return out }
    for case let rel as String in en {
        let full = (dir as NSString).appendingPathComponent(rel)
        var isDir: ObjCBool = false
        guard FileManager.default.fileExists(atPath: full, isDirectory: &isDir), !isDir.boolValue else { continue }
        out.append(rel)
    }
    return out.sorted()
}

/// 分类(§B12.3):会被覆盖的 / 新增的 / 目标里已有而包里没有(**不删**) / 核心文件缺失。
func cloudClassifyRestore(targetDir: String, packagePaths: [String],
                          coreFileName: String) -> CloudRestoreFileClassification {
    var c = CloudRestoreFileClassification()
    let local = Set(cloudListTargetFiles(targetDir))
    // H2:分类按**落点**算 —— `serverconfig/<源名>/…` 那条不进服务器目录,
    // 不能拿它跟服务器目录里的文件比"同名覆盖/新增"(否则计数是假的)。
    let serverPaths = packagePaths.filter { p in
        guard let plan = cloudRestoreLanding(p) else { return false }
        return plan.area == .serverDir
    }
    let pkg = Set(serverPaths)
    for p in serverPaths {
        if local.contains(p) { c.sameNameOverwrites.append(p) } else { c.newFiles.append(p) }
    }
    for l in local where !pkg.contains(l) { c.localOnlyKept.append(l) }
    c.overwriteCount = c.sameNameOverwrites.count
    c.newCount = c.newFiles.count
    c.localOnlyCount = c.localOnlyKept.count
    let core = coreFileName.isEmpty ? "server.jar" : coreFileName
    // 核心 jar = 服务器根级那个 .jar
    if pkg.contains(core) { c.presentCoreFiles.append(core) }
    if !pkg.contains(core) && !local.contains(core) { c.missingCoreFiles.append(core) }
    for d in ["libraries", "versions"] {
        let inPkg = serverPaths.contains { $0 == d || $0.hasPrefix(d + "/") }
        let inLocal = local.contains { $0 == d || $0.hasPrefix(d + "/") }
        if inPkg { c.presentCoreFiles.append(d + "/") }
        if !inPkg && !inLocal { c.missingCoreFiles.append(d + "/") }
    }
    return c
}

/// 缺核心文件 ⇒ 报告 + 交接(**不静默下载**,由用户显式触发既有安装/修复流程)。
func cloudBuildCoreFileHandoff(_ missing: [String], _ coreFileName: String) -> CloudCoreFileHandoff {
    var h = CloudCoreFileHandoff()
    if missing.isEmpty { return h }
    h.needed = true
    h.missing = missing
    h.headline = L("这个备份里没有核心文件:") + missing.joined(separator: "、")
        + L(";恢复出来的服务器现在还不能直接启动。")
    h.actionLabel = L("去补齐核心文件")
    h.nextStep = L("交给「服务器安装 / 修复」流程补齐(需要你点一下才会开始,它不会自己下载)。")
    return h
}

/// 归属判定(§B12.6):`server_id` 优先;名字冲突 / 身份不一致 ⇒ 需要用户决定。
func cloudDecideAttribution(manifest: CloudBackupManifest?, targetName: String,
                            localServerIds: [String: String]) -> CloudAttribution {
    var a = CloudAttribution()
    guard let m = manifest else {
        a.kind = "unknown_identity"
        a.reason = L("这个包里没有清单,无法核对归属(只能按名字恢复)。")
        return a
    }
    if !m.serverId.isEmpty {
        if let localId = localServerIds[targetName], localId == m.serverId {
            a.kind = "server_id"
            a.sameServer = true
            a.identitySource = "server_id"
            a.reason = L("归属核对通过(server_id 一致)。")
            return a
        }
        if localServerIds.values.contains(m.serverId) {
            a.kind = "server_id"
            a.sameServer = true
            a.identitySource = "server_id"
            a.reason = L("归属核对通过(server_id 在本机存在,只是目录名不同)。")
            return a
        }
        if localServerIds[targetName] != nil {
            a.kind = "name_conflict"
            a.needsUserDecision = true
            a.identitySource = "server_id"
            a.reason = L("目标服务器的 server_id 与备份里的不一致 ⇒ 请你确认要不要把这份备份恢复进去。")
            return a
        }
        a.kind = "new_server"
        a.identitySource = "server_id"
        a.reason = L("这台服务器本机还没有(备份带 server_id)。")
        return a
    }
    if !m.serverName.isEmpty, m.serverName == targetName {
        a.kind = "name_match"
        a.sameServer = true
        a.identitySource = "name"
        a.reason = L("备份没有登记 server_id,按名字核对(一致)。")
        return a
    }
    if !m.serverName.isEmpty, m.serverName != targetName {
        a.kind = "name_conflict"
        a.needsUserDecision = true
        a.identitySource = "name"
        a.reason = L("备份来自「") + m.serverName + L("」,与你选的目标不是同一个名字 ⇒ 请你确认。")
        return a
    }
    a.reason = L("这个包没有可用的归属信息。")
    return a
}

/// 启动前清单(逐项可确认/可改写)。
func cloudBuildRestoreChecklist(serverName: String, isNewServer: Bool, worlds: [String],
                                worldsPresent: Bool, coreFileName: String, coreMissing: [String],
                                overwriteCount: Int, newCount: Int, localOnlyCount: Int,
                                attribution: CloudAttribution) -> CloudRestoreChecklist {
    var c = CloudRestoreChecklist()
    c.headline = L("恢复前请过一眼下面几项:")
    func add(_ key: String, _ title: String, _ suggested: String, _ value: String) {
        c.items.append(CloudChecklistItem(keyPath: key, title: title, suggested: suggested,
                                          value: value, decided: false, acceptsSuggested: false))
    }
    add("target.server_name", L("目标服务器"), serverName, serverName)
    add("target.create_if_missing", L("本机还没有这台服务器时"), L("建立目录并登记"), isNewServer ? L("建立目录并登记") : L("已存在,只合并文件"))
    if worldsPresent {
        add("world.level_name", L("世界目录(level-name)"), worlds.first ?? "world",
            worlds.first ?? "world")
    }
    add("payload.core_jar", L("核心文件"), coreFileName.isEmpty ? "server.jar" : coreFileName,
        coreMissing.isEmpty ? L("包内已带上") : L("缺:"))
    if isNewServer == false {
        // §B11 判据 9n:**目标本来就在** ⇒ 不许静默覆盖 —— 清单里必须有一项由用户显式确认。
        add("target.existed_before", L("目标目录里已经有东西"), L("按覆盖合并"),
            L("按覆盖合并(不会删除目标里其它文件)"))
    }
    add("policy.overwrite", L("同名文件"), L("覆盖"), L("覆盖(不会删除目标里其它文件)"))
    add("policy.keep_local_only", L("目标里已有、包里没有的文件"), L("保留"),
        L("保留 ") + "\(localOnlyCount)" + L(" 个"))
    add("report.counts", L("本次会写入"), "\(overwriteCount + newCount)" + L(" 个文件"),
        L("覆盖 ") + "\(overwriteCount)" + L(" · 新增 ") + "\(newCount)")
    if attribution.needsUserDecision {
        add("attribution.confirm", L("归属提示"), attribution.reason, attribution.reason)
    }
    return c
}

// ===========================================================================================
// MARK: 阶段一 / 阶段二
// ===========================================================================================

/// **阶段一**:下载 + 逐卷校验 + 读包内清单逐条核对 + 算"将要恢复什么"。
/// **目标服务器目录一个字节都不动**(连新服务器目录都还没建 —— 建目录属于阶段二)。
func cloudPrepareRestore(backupId: String, targetServerName: String, targetIsNewServer: Bool,
                         progress: ((String, Int, String) -> Void)?,
                         cancel: (() -> Bool)?,
                         error: inout String) -> CloudRestorePreview? {
    error = ""
    var p = CloudRestorePreview()
    p.backupId = backupId
    p.targetServerName = targetServerName
    p.targetIsNewServer = targetIsNewServer
    guard cloudSafeId(backupId) else { error = L("非法备份 id"); return nil }
    // ★ H7b:目标名是**服务端可控字段**(备份记录的 `server`)⇒ 变成路径分量之前必须过闸。
    //   桌面端在恢复定名那一步显式调 `validateServerName`(判据 9i);mac 侧同一道防线在这里。
    let nameErr = cloudValidateServerName(targetServerName)
    if !nameErr.isEmpty {
        error = L("服务器名不合法: ") + nameErr + L(";已中止恢复(没有写入任何文件)。")
        return nil
    }
    let token = cloudCurrentToken()
    guard !token.isEmpty else { error = L("未登录云存档账号"); return nil }
    // 服务端详情(取分卷信息与 sha)
    let g = cloudRequest(method: "GET", path: "/backups/" + backupId, base: .account, token: token)
    guard g.transportOk, g.status == 200,
          let gd = g.body.data(using: .utf8),
          let j = try? JSONSerialization.jsonObject(with: gd) as? [String: Any] else {
        error = g.transportOk ? cloudHttpErrorText(g) : g.error
        return nil
    }
    let partCount = max(1, cloudInt(j, "partCount"))
    p.parts = partCount
    let sessionDir = cloudBackupTempDir() + "/restore_" + String(UUID().uuidString.prefix(8))
    p.sessionDir = sessionDir
    try? FileManager.default.createDirectory(atPath: sessionDir, withIntermediateDirectories: true)
    // 下载(逐卷;整份入口对多分卷会 409)
    for i in 1...partCount {
        if cancel?() == true { error = L("用户取消"); cloudDiscardPreparedRestore(p); return nil }
        let dest = sessionDir + "/part_\(i).zip"
        var dlErr = ""
        var ok = false
        if partCount == 1 {
            ok = cloudDownloadBackup(backupId, destZipPath: dest, progress: progress,
                                     cancel: cancel, error: &dlErr)
        } else {
            ok = cloudDownloadBackupPart(backupId, partIndex: i, destZipPath: dest,
                                         progress: progress, cancel: cancel, error: &dlErr)
        }
        if !ok {
            error = dlErr
            cloudDiscardPreparedRestore(p)
            return nil
        }
        p.zipPaths.append(dest)
    }
    p.verification.downloadedParts = p.zipPaths.count
    // 逐卷读清单 + 逐条核对
    var allPaths: [String] = []
    var declaredPartCount = 0
    var manifestEntries: Int64 = 0
    var manifestBytes: Int64 = 0
    var excludedEULABytes: Int64 = 0
    var firstManifest: CloudBackupManifest?
    var sawRecipe = false
    for (idx, zip) in p.zipPaths.enumerated() {
        let m = cloudReadManifestFromZip(zip)
        if !m.ok {
            p.verification.error = m.error
            p.verification.problems.append(m.error)
            error = L("包内清单读不出来:") + m.error
            cloudDiscardPreparedRestore(p)
            return nil
        }
        p.verification.manifestPresent = true
        if firstManifest == nil { firstManifest = m }
        if m.partCount > 0 {
            if declaredPartCount == 0 { declaredPartCount = m.partCount }
            else if declaredPartCount != m.partCount {
                p.verification.partInconsistent.append("part_count \(declaredPartCount) vs \(m.partCount)")
            }
        }
        if m.partIndex > 0, p.zipPaths.count > 1, m.partIndex != idx + 1 {
            p.verification.partInconsistent.append("第 \(idx + 1) 个下载物的清单写着 part_index=\(m.partIndex)")
        }
        guard m.entriesBytes >= 0, m.entriesBytes <= Int64.max - manifestBytes else {
            error = L("包内清单的文件总大小无效。")
            cloudDiscardPreparedRestore(p)
            return nil
        }
        manifestEntries += Int64(m.entries.count)
        manifestBytes += m.entriesBytes
        let listingReply = cloudZipEntries(zip)
        if !listingReply.ok || listingReply.entries.isEmpty {
            error = L("压缩包读不出来(归档工具/编码问题),已中止恢复;这不是路径或凭据问题。")
                + "(" + listingReply.detail + ")"
            p.verification.problems.append(error)
            cloudDiscardPreparedRestore(p)
            return nil
        }
        let rawListing = listingReply.entries
        let listing = rawListing
            .filter { $0 != kCloudManifestEntryName && !$0.hasSuffix("/") }
        // ★ H1:列条目时就挡一次(清单条目 + 包内条目**都扫**)。
        //   为什么必须在这里挡:清单与条目在**同一个** zip 里(服务端可控),
        //   把 `../x` 同时写进 entries[] 就能通过 missing/extra 核对 ⇒ 只靠清单不够。
        let safety = cloudScanEntryNames(rawListing + m.entries.map { $0.path })
        if !safety.ok {
            p.verification.ok = false
            p.verification.problems.append(safety.summary)
            p.verification.unsafe = safety.unsafe
            error = safety.summary + L(";已中止恢复(不会写入任何文件)。")
            cloudDiscardPreparedRestore(p)
            return nil
        }
        let manifestPaths = Set(m.entries.map { $0.path })
        for e in m.entries where !listing.contains(e.path) {
            p.verification.missing.append(e.path)
        }
        for e in listing where !manifestPaths.contains(e) { p.verification.extra.append(e) }
        let recipeEntries = listing.filter(cloudIsRecipeEntry)
        let declaredRecipes = m.entries.filter { cloudIsRecipeEntry($0.path) }
        if !recipeEntries.isEmpty || !declaredRecipes.isEmpty {
            guard idx == 0, !sawRecipe, recipeEntries.count == 1, declaredRecipes.count == 1,
                  let entry = recipeEntries.first, let declared = declaredRecipes.first,
                  entry == declared.path, declared.tree == "server",
                  declared.size >= 0, declared.size <= m.entriesBytes else {
                error = L("运行环境清单重复、位置错误或与包内清单不符。")
                cloudDiscardPreparedRestore(p)
                return nil
            }
            sawRecipe = true
            let actualSize = cloudZipCentralDirectory(zip)?.recipeSizes[entry]
            if (actualSize != nil && actualSize != declared.size)
                || (actualSize == nil && (declared.size == 0 || declared.size > Int64(kCloudRecipeLimit))) {
                error = L("运行环境清单的大小与包内清单不符。")
                cloudDiscardPreparedRestore(p)
                return nil
            }
            if declared.size > 0, declared.size <= Int64(kCloudRecipeLimit) {
                guard let data = csTarEntryData(zip, entry, maximumBytes: Int(declared.size)),
                      Int64(data.count) == declared.size else {
                    error = L("运行环境清单读不出来或大小与包内清单不符。")
                    cloudDiscardPreparedRestore(p)
                    return nil
                }
                p.recipe = cloudDecodeRecipe(data)
            }
            p.smartEnvironmentUnavailableReason = p.recipe?.unavailableReason
                ?? L("运行环境清单格式不受支持，请使用手动恢复。")
            manifestEntries -= 1
            manifestBytes -= declared.size
        }
        var remainingBytes = m.entriesBytes - (declaredRecipes.first?.size ?? 0)
        for entry in m.entries where cloudRestoreIsEULAPath(entry.path) {
            let bytes = min(remainingBytes, max(0, entry.size))
            excludedEULABytes += bytes
            remainingBytes -= bytes
        }
        allPaths.append(contentsOf: listing.filter { !cloudIsRecipeEntry($0) && !cloudRestoreIsEULAPath($0) })
    }
    p.manifest = firstManifest
    p.manifestPartCount = declaredPartCount
    p.verification.declaredPartCount = declaredPartCount
    p.verification.manifestEntries = manifestEntries
    p.verification.manifestEntriesBytes = manifestBytes
    if !p.verification.missing.isEmpty || !p.verification.extra.isEmpty
        || !p.verification.partInconsistent.isEmpty {
        p.verification.ok = false
        // 如实给出**对不上的细节**(条数 + 头几条名字):只回一句"对不上"用户在工单里说不清,
        // 支持也查不动(H3 的自检第一次跑就是靠这条细化了原因)。
        var detail = L("包内清单与包内条目对不上")
        if !p.verification.partInconsistent.isEmpty {
            detail += ";" + L("分卷计数不一致: ")
                + p.verification.partInconsistent.prefix(3).joined(separator: "、")
        }
        if !p.verification.missing.isEmpty {
            detail += ";" + L("清单有、包里没有 ") + "\(p.verification.missing.count)"
                + L(" 条(如 ") + p.verification.missing.prefix(3).joined(separator: "、") + ")"
        }
        if !p.verification.extra.isEmpty {
            detail += ";" + L("包里有、清单没登记 ") + "\(p.verification.extra.count)"
                + L(" 条(如 ") + p.verification.extra.prefix(3).joined(separator: "、") + ")"
        }
        p.verification.error = detail
        p.problems.append(detail)
        error = detail
        cloudDiscardPreparedRestore(p)
        return nil
    }
    p.verification.ok = true
    // 目标目录实况(**只读**)
    let targetDir = cloudServerDirPath(targetServerName)
    let localServers = cloudLocalServerIds()
    let identity = cloudRestoreTargetIdentity(targetServerName, directory: targetDir,
                                              registeredId: localServers[targetServerName])
    p.targetIdentity = identity
    p.targetExistedBefore = identity.exists
    guard identity.safe else {
        error = L("恢复目录或配置路径不是安全的普通目录。")
        cloudDiscardPreparedRestore(p)
        return nil
    }
    p.localExistingFiles = Int64(cloudListTargetFiles(targetDir).count)
    let coreFileName = cloudServerCoreJarName(targetServerName)
    p.classification = cloudClassifyRestore(targetDir: targetDir, packagePaths: allPaths,
                                            coreFileName: coreFileName)
    p.handoff = cloudBuildCoreFileHandoff(p.classification.missingCoreFiles, coreFileName)
    p.attribution = cloudDecideAttribution(manifest: firstManifest, targetName: targetServerName,
                                           localServerIds: localServers)
    p.attributionLine = p.attribution.reason
    p.selectionSummary = cloudFilterSummary(firstManifest?.effective ?? CloudBackupSelection())
    let worlds = cloudWorldDirsForServer(targetDir)
    let worldsPresent = worlds.contains { w in allPaths.contains { $0 == w || $0.hasPrefix(w + "/") } }
    p.checklist = cloudBuildRestoreChecklist(serverName: targetServerName,
                                             isNewServer: !p.targetExistedBefore,
                                             worlds: worlds, worldsPresent: worldsPresent,
                                             coreFileName: coreFileName,
                                             coreMissing: p.classification.missingCoreFiles,
                                             overwriteCount: p.classification.overwriteCount,
                                             newCount: p.classification.newCount,
                                             localOnlyCount: p.classification.localOnlyCount,
                                             attribution: p.attribution)
    p.entries = Int64(allPaths.count)
    p.entriesBytes = max(0, manifestBytes - excludedEULABytes)
    p.previewText = L("备份: ") + (firstManifest?.serverName ?? targetServerName)
        + " · " + "\(p.parts)" + L(" 卷 · ") + "\(p.entries)" + L(" 个文件")
        + " · " + L("覆盖 ") + "\(p.classification.overwriteCount)"
        + L(" · 新增 ") + "\(p.classification.newCount)"
        + L(" · 目标里另有 ") + "\(p.classification.localOnlyCount)" + L(" 个文件会保留")
    p.layerAuditLines = [
        L("阶段一:只读 —— 目标目录一个字节都没动。"),
        L("包内清单:") + "\(manifestEntries)" + L(" 条,runtime 排除 ") + "\(firstManifest?.excludedCount ?? 0)",
        L("归属:") + p.attribution.kind + "(依据:" + p.attribution.identitySource + ")",
    ]
    if p.attribution.needsUserDecision {
        p.problems.append(L("归属需要你确认:") + p.attribution.reason)
    }
    if p.handoff.needed { p.problems.append(p.handoff.headline) }
    p.ok = true
    progress?("download", 60, "parts=\(p.parts)")
    return p
}

/// 用户取消(阶段一之后):会话目录清掉,**一个字节都不应用**。
func cloudDiscardPreparedRestore(_ p: CloudRestorePreview) {
    if !p.sessionDir.isEmpty {
        try? FileManager.default.removeItem(atPath: p.sessionDir)
    }
}

private func cloudRestoreIsEULAPath(_ entry: String) -> Bool {
    cloudNormalizeRelPath(entry)?.split(separator: "/").contains {
        $0.caseInsensitiveCompare("eula.txt") == .orderedSame
    } ?? false
}

private let cloudRestoreMachineKeys: Set<String> = [
    "externaldir", "serverid", "serverdirectory", "serverdir", "workingdirectory", "workingdir", "workdir",
    "javapath", "javahome", "javaexe", "jvmarg", "jvmargs", "serverarg", "serverargs", "args",
    "env", "environment", "command", "startcommand", "startupcommand", "customcommand", "launchcommand",
    "stopcommand", "stopcommands", "stopmethod", "rcon", "firststarttime", "pid", "launchpid",
    "runtimepath", "runtimehome", "installpath", "installdir", "steamcmdpath", "steamcmdhome",
    "winepath", "wineprefix", "protonpath",
]

private func cloudRestoreTargetConfig(_ archived: [String: Any], current: [String: Any],
                                      targetName: String, targetRoot: String) -> Data? {
    func keyForm(_ key: String) -> String {
        key.lowercased().filter { $0.isLetter || $0.isNumber }
    }
    func localBinding(_ key: String) -> Bool {
        let form = keyForm(key)
        return cloudRestoreMachineKeys.contains(form) || form.hasPrefix("docker")
            || form.hasPrefix("container") || form.contains("eula")
    }
    func portability(_ source: [String: Any], local: [String: Any]) -> [String: Any] {
        func createArgument(_ key: String) -> Bool {
            ["fromzipdir", "requirenewserverdir"].contains(keyForm(key)) || key == "_external_dir"
        }
        var result = source.filter { !localBinding($0.key) && !createArgument($0.key) }
        for (key, value) in local where localBinding(key) && !createArgument(key) {
            result[key] = value
        }
        return result
    }
    var config = portability(archived, local: current)
    config["name"] = targetName
    config["java_path"] = current["java_path"] as? String ?? ""
    config["jvm_arg"] = current["jvm_arg"] as? [String] ?? []
    let archivedExtra = archived["extra_data"] as? [String: Any] ?? [:]
    let currentExtra = current["extra_data"] as? [String: Any] ?? [:]
    var extra = portability(archivedExtra, local: currentExtra)
    // This marker is a requirement to obtain local consent. It cannot
    // authorize acceptance and an archive cannot weaken a local requirement.
    let eulaRequirement = "requires_minecraft_eula"
    if archivedExtra[eulaRequirement] as? Bool == true || currentExtra[eulaRequirement] as? Bool == true {
        extra[eulaRequirement] = true
    }
    config["extra_data"] = extra

    // A contained core path is portable. Absolute paths and paths through a
    // local symlink cannot become executable bindings from the archived config.
    let candidates = [cloudStr(archived, "core_file_name"), cloudStr(current, "core_file_name"), "server.jar"]
    config["core_file_name"] = candidates.compactMap(cloudNormalizeRelPath).first {
        !cloudRestoreIsEULAPath($0)
            && cloudRestoreDestinationIsSafe(root: targetRoot, relative: $0, isDirectory: false)
    } ?? ""
    return try? JSONSerialization.data(withJSONObject: config, options: [.sortedKeys])
}

private struct CloudRestoreDestination {
    let entry: String
    let root: String
    let landing: CloudRestoreLanding
    let path: String
    let isDirectory: Bool
    var archivedConfig: [String: Any]? = nil

    var safe: Bool {
        cloudRestoreDestinationIsSafe(root: root, relative: landing.rel, isDirectory: isDirectory)
    }
}

private struct CloudRestoreVolume {
    let zip: String
    let destinations: [CloudRestoreDestination]
}

private func cloudPlanRestoreWrites(_ paths: [String], targetRoot: String, configRoot: String,
                                    recipe: CloudRestoreRecipe?, error: inout String) -> [CloudRestoreVolume]? {
    guard !paths.isEmpty, targetRoot.hasPrefix("/"), configRoot.hasPrefix("/") else {
        error = L("恢复目录或配置路径不是安全的普通目录。")
        return nil
    }
    // Canonicalize each root once. Foundation can spell an existing
    // /private/tmp root as /tmp while leaving a nonexistent child under
    // /private/tmp, so canonicalizing the two strings separately is unsound.
    let serverBase = URL(fileURLWithPath: targetRoot, isDirectory: true).standardizedFileURL.path
    let configBase = URL(fileURLWithPath: configRoot, isDirectory: true).standardizedFileURL.path
    var files = Set<String>()
    var directories = Set<String>()

    func register(_ destination: CloudRestoreDestination, base: String) -> Bool {
        guard destination.safe else { return false }
        let path = destination.path
        if destination.isDirectory {
            guard !files.contains(path) else { return false }
            directories.insert(path)
        } else {
            guard path != base, !directories.contains(path), files.insert(path).inserted else { return false }
        }
        if path != base {
            var parent = (path as NSString).deletingLastPathComponent
            while parent != base {
                guard parent.hasPrefix(base.hasSuffix("/") ? base : base + "/"),
                      !files.contains(parent) else { return false }
                directories.insert(parent)
                parent = (parent as NSString).deletingLastPathComponent
            }
        }
        return true
    }

    var volumes: [CloudRestoreVolume] = []
    for zip in paths {
        let archive = cloudZipEntries(zip)
        guard archive.ok, !archive.entries.isEmpty else {
            error = L("包读不出来(条目为空)。")
            return nil
        }
        var destinations: [CloudRestoreDestination] = []
        for entry in archive.entries {
            if entry == kCloudManifestEntryName || cloudIsRecipeEntry(entry) { continue }
            guard cloudSafeEntryName(entry), let landing = cloudRestoreLanding(entry) else {
                error = L("包内含不安全路径的条目: ") + entry
                return nil
            }
            if cloudRestoreIsEULAPath(entry) { continue }
            if let recipe {
                if landing.area == .serverDir,
                   landing.rel.caseInsensitiveCompare(recipe.coreFileName) == .orderedSame { continue }
                if landing.perServerConfigBody { continue }
            }
            let root = landing.area == .serverDir ? targetRoot : configRoot
            let base = landing.area == .serverDir ? serverBase : configBase
            let path = landing.rel.isEmpty ? base : (base as NSString).appendingPathComponent(landing.rel)
            var destination = CloudRestoreDestination(entry: entry, root: root, landing: landing,
                                                      path: path, isDirectory: entry.hasSuffix("/"))
            if landing.perServerConfigBody {
                guard !destination.isDirectory, let bytes = csTarEntryData(zip, entry, maximumBytes: 4 * 1024 * 1024),
                      let config = (try? JSONSerialization.jsonObject(with: bytes)) as? [String: Any] else {
                    error = L("备份中的服务器配置无法读取或格式无效。")
                    return nil
                }
                destination.archivedConfig = config
            }
            guard register(destination, base: base) else {
                error = L("恢复目标存在冲突或不安全的路径: ") + entry
                return nil
            }
            if landing.perServerConfigBody, FileManager.default.fileExists(atPath: path),
               cloudReadJSONFile(path) == nil {
                error = L("目标服务器配置无法读取或格式无效。")
                return nil
            }
            destinations.append(destination)
        }
        volumes.append(.init(zip: zip, destinations: destinations))
    }

    let configFile = (configBase as NSString).appendingPathComponent(kCloudPerServerConfigFileName)
    guard !directories.contains(configFile) else {
        error = L("恢复目标存在冲突或不安全的路径: ") + kCloudPerServerConfigFileName
        return nil
    }

    if let recipe {
        let core = CloudRestoreDestination(entry: recipe.coreFileName, root: targetRoot,
                                           landing: .init(area: .serverDir, rel: recipe.coreFileName),
                                           path: (serverBase as NSString).appendingPathComponent(recipe.coreFileName),
                                           isDirectory: false)
        guard register(core, base: serverBase) else {
            error = L("恢复目标存在冲突或不安全的路径: ") + recipe.coreFileName
            return nil
        }
    }
    return volumes
}

/// **阶段二**:登记(**硬约束 1 顺序铁律 + 硬约束 2 显式登记**)→ 逐卷落地 → 配置 → 记录
/// → 启动前置校验。合并只做「建目录 + 覆盖写」,**从不删除目标里的任何东西**。
func cloudApplyPreparedRestore(_ preview: CloudRestorePreview,
                               checklist: CloudRestoreChecklist,
                               smartEnvironment: Bool = false,
                               progress: ((String, Int, String) -> Void)?,
                               error: inout String) -> CloudRestoreOutcome {
    error = ""
    var out = CloudRestoreOutcome()
    out.targetServerName = preview.targetServerName
    out.parts = preview.parts
    out.entries = preview.entries
    out.applyStarted = false
    out.rolledBackAfterApply = false   // 恒 false:已落地的文件绝不回滚
    out.rollbackSafety = L("已落地的文件绝不回滚(失败也不会把你已经有的东西删掉)。")
    out.checklistLines = checklist.items.map { "\($0.title)=\($0.value)\($0.decided ? " ✓" : " (未确认)")" }
    func fail(_ reason: String) -> CloudRestoreOutcome {
        if out.writtenFiles > 0 {
            error = reason + " " + L("已写入 ") + String(out.writtenFiles)
                + L(" 个备份文件。已写入的内容会保留。")
        } else if out.applyStarted {
            error = reason + " " + L("恢复已开始，目标文件、目录或登记状态可能已变化。")
        } else {
            error = reason + " " + L("目标服务器未写入。")
        }
        out.error = error
        return out
    }
    // 清单**逐项确认**才允许落地(fail-closed):留空/未决定 ⇒ 拒绝
    if checklist.undecidedCount > 0 {
        error = L("还有 ") + "\(checklist.undecidedCount)" + L(" 项没有确认,已中止(不会写入任何文件)。")
        return out
    }
    if preview.attribution.needsUserDecision,
       !checklist.items.contains(where: { $0.keyPath == "attribution.confirm" && $0.decided }) {
        error = L("归属需要你确认后才能恢复。")
        return out
    }
    // 目标本来就在 ⇒ 必须**显式**确认过(不许静默覆盖;这一条与归属确认是两件事)
    if preview.targetExistedBefore,
       !checklist.items.contains(where: { $0.keyPath == "target.existed_before" && $0.decided }) {
        error = L("目标服务器目录里已经有东西,需要你确认「按覆盖合并」后才能恢复(不会静默覆盖)。")
        return out
    }
    // ★ H7b(纵深防御):阶段二再校验一次目标名 —— 阶段一到阶段二之间名字可能被改过
    let nameErr2 = cloudValidateServerName(preview.targetServerName)
    if !nameErr2.isEmpty {
        error = L("服务器名不合法: ") + nameErr2 + L(";已中止恢复(没有写入任何文件)。")
        return out
    }
    guard FileManager.default.fileExists(atPath: preview.sessionDir) else {
        error = L("阶段一的下载物已不在,请重新开始恢复。")
        return out
    }
    let targetDir = cloudServerDirPath(preview.targetServerName)
    let targetName = preview.targetServerName
    let configRoot = cloudServerConfigDirFor(targetName)
    let fm = FileManager.default
    func identityNow() -> CloudRestoreTargetIdentity {
        cloudRestoreTargetIdentity(targetName, directory: targetDir, registeredId: cloudLocalServerIds()[targetName])
    }
    func targetRunning() -> Bool {
        targetName.withCString { ccgsl_server_running($0) != 0 || ccgsl_server_pid($0) > 0 }
    }
    let identity = identityNow()
    let existedBefore = identity.exists
    guard identity.safe,
          cloudRestoreDestinationIsSafe(root: configRoot, relative: kCloudPerServerConfigFileName,
                                        isDirectory: false),
          preview.targetIdentity.map({ $0 == identity }) ?? (existedBefore == preview.targetExistedBefore) else {
        error = L("目标服务器状态已改变，请重新检查恢复内容。")
        return out
    }
    guard !targetRunning() else {
        error = L("请先停止目标服务器再恢复。")
        return out
    }
    let configPath = (configRoot as NSString).appendingPathComponent(kCloudPerServerConfigFileName)
    if fm.fileExists(atPath: configPath) {
        guard let local = cloudReadJSONFile(configPath) else {
            return fail(L("目标服务器配置无法读取或格式无效。"))
        }
        let persistedName = cloudStr(local, "name")
        let localExtra = local["extra_data"] as? [String: Any] ?? [:]
        if persistedName != targetName
            && (!persistedName.isEmpty || !cloudStr(localExtra, "external_dir").isEmpty) {
            return fail(L("目标配置的服务器名与登记不一致，请使用新目标或先修复登记。"))
        }
    }
    var smartRecipe: CloudRestoreRecipe?
    if smartEnvironment {
        guard !identity.exists || identity.registeredId != nil else {
            return fail(L("请先导入目标服务器，或换一个目标名称后再智能恢复。"))
        }
        guard preview.smartEnvironmentAvailable, let recipe = preview.recipe else {
            return fail(preview.smartEnvironmentUnavailableReason)
        }
        smartRecipe = recipe
    }
    var planningError = ""
    guard let volumes = cloudPlanRestoreWrites(preview.zipPaths, targetRoot: targetDir, configRoot: configRoot,
                                               recipe: smartRecipe, error: &planningError) else {
        return fail(planningError)
    }

    var nativeEnvironment: (recipe: CloudRestoreRecipe, core: URL, java: CloudPreparedJava)?
    if let recipe = smartRecipe {
        progress?("environment", 65, "")
        guard let core = cloudPrepareNativeCore(recipe, session: preview.sessionDir) else {
            return fail(L("无法下载并验证原版本核心，请重试或选择手动恢复。"))
        }
        guard let java = cloudPrepareNativeJava(recipe, session: preview.sessionDir, progress: progress) else {
            return fail(L("无法验证适用于本机的 Java。请先安装对应主版本，再重试智能恢复。"))
        }
        nativeEnvironment = (recipe, core, java)
    }

    // The target may have changed while the archives were read or the
    // environment downloaded. Check the full plan again before registration.
    guard identityNow() == identity, !targetRunning(),
          cloudRestoreDestinationIsSafe(root: configRoot, relative: kCloudPerServerConfigFileName,
                                        isDirectory: false),
          volumes.allSatisfy({ $0.destinations.allSatisfy(\.safe) }),
          smartRecipe.map({ cloudRestoreDestinationIsSafe(root: targetDir, relative: $0.coreFileName,
                                                          isDirectory: false) }) ?? true else {
        return fail(L("目标服务器状态已改变，请重新检查恢复内容。"))
    }
    // ---- 硬约束 1/2:**先登记,再落地** ----
    if !identity.exists {
        out.orderConstraint = L("顺序铁律:先 createServer,再落地文件。")
        // (名字已在校验过;这里再挡一次是为了"任何人将来直接调这个函数"也安全)
        let createNameErr = cloudValidateServerName(preview.targetServerName)
        if !createNameErr.isEmpty {
            error = L("服务器名不合法: ") + createNameErr
            return out
        }
        out.applyStarted = true
        let err = cloudCreateAndRegisterServer(name: preview.targetServerName,
                                              coreFileName: checklist.items.first {
                                                  $0.keyPath == "payload.core_jar" }?.value ?? "")
        if !err.isEmpty { return fail(L("登记服务器失败:") + err) }
        out.createServerOk = true
        out.createdByThisCall = true
        out.targetRegisteredExplicitly = true
        out.registrationConstraint = L("已登记目标服务器。")
    } else {
        out.orderConstraint = L("顺序铁律:目标已存在,直接进入合并。")
        out.createServerOk = true
        out.targetRegisteredExplicitly = identity.registeredId != nil
        out.registrationConstraint = out.targetRegisteredExplicitly
            ? L("目标已登记。") : L("已合并到现有目录，请在应用中导入该服务器。")
        if identity.directory == nil {
            out.applyStarted = true
            do { try fm.createDirectory(atPath: targetDir, withIntermediateDirectories: true) }
            catch { return fail(L("无法重建已登记的服务器目录。")) }
        }
    }
    out.targetWasNewServer = !existedBefore
    // Stop on the first changed destination. Known conflicts were refused
    // above, so a late failure reports only writes that actually completed.
    var applyingIdentity = identityNow()
    guard applyingIdentity.safe else { return fail(L("目标服务器目录已改变。")) }
    for volume in volumes {
        guard identityNow().sameServer(as: applyingIdentity), !targetRunning() else {
            return fail(L("目标服务器状态已改变，已停止恢复。"))
        }
        for destination in volume.destinations {
            guard destination.safe, !targetRunning() else {
                return fail(L("恢复目标存在冲突或不安全的路径: ") + destination.entry)
            }
            if destination.isDirectory {
                if !fm.fileExists(atPath: destination.path) {
                    out.applyStarted = true
                    do {
                        try fm.createDirectory(atPath: destination.path, withIntermediateDirectories: true)
                    } catch let writeError {
                        return fail(L("创建目录失败: ") + destination.entry + " " + writeError.localizedDescription)
                    }
                }
                continue
            }
            let data: Data
            if let archived = destination.archivedConfig {
                let current: [String: Any]
                if let local = cloudReadJSONFile(destination.path) {
                    current = local
                } else if fm.fileExists(atPath: destination.path) {
                    return fail(L("目标服务器配置无法读取或格式无效。"))
                } else if applyingIdentity.registeredId != nil {
                    let json = targetName.withCString { String(cString: ccgsl_server_config_json($0)) }
                    guard let local = (try? JSONSerialization.jsonObject(with: Data(json.utf8))) as? [String: Any],
                          !local.isEmpty else { return fail(L("目标服务器配置无法读取或格式无效。")) }
                    current = local
                } else {
                    current = [:]
                }
                guard let rebased = cloudRestoreTargetConfig(archived, current: current,
                                                             targetName: targetName, targetRoot: targetDir) else {
                    return fail(L("无法生成目标服务器配置。"))
                }
                data = rebased
            } else {
                guard let bytes = csTarEntryData(volume.zip, destination.entry) else {
                    return fail(L("包内条目读不出来:") + destination.entry)
                }
                data = bytes
            }
            guard destination.safe, !targetRunning() else {
                return fail(L("恢复目标存在冲突或不安全的路径: ") + destination.entry)
            }
            out.applyStarted = true
            do {
                try fm.createDirectory(atPath: (destination.path as NSString).deletingLastPathComponent,
                                       withIntermediateDirectories: true)
                try data.write(to: URL(fileURLWithPath: destination.path), options: [.atomic])
                out.writtenFiles += 1
                out.filesApplied = true
            } catch let writeError {
                return fail(L("写文件失败:") + destination.entry + " " + writeError.localizedDescription)
            }
            if destination.landing.area == .perServerConfigDir {
                out.configLandedInto = configRoot
                if destination.landing.perServerConfigBody {
                    // Restoring settings does not change the target registration.
                    let updated = identityNow()
                    guard updated.sameServer(as: applyingIdentity),
                          URL(fileURLWithPath: cloudServerDirPath(targetName)).standardizedFileURL
                            == URL(fileURLWithPath: targetDir).standardizedFileURL else {
                        return fail(L("目标服务器状态已改变，已停止恢复。"))
                    }
                    applyingIdentity = updated
                }
            }
        }
        progress?("extract", 80, "part=\(volume.zip)")
    }
    if let native = nativeEnvironment {
        guard identityNow().sameServer(as: applyingIdentity), !targetRunning(),
              cloudRestoreDestinationIsSafe(root: targetDir, relative: native.recipe.coreFileName,
                                            isDirectory: false),
              cloudRestoreDestinationIsSafe(root: configRoot, relative: kCloudPerServerConfigFileName,
                                            isDirectory: false) else {
            return fail(L("目标服务器状态已改变，已停止恢复。"))
        }
        out.applyStarted = true
        guard let java = cloudCommitPreparedJava(native.java),
              cloudApplyNativeCore(native.recipe, stagedCore: native.core, java: java,
                                   target: targetDir, serverName: targetName) else {
            return fail(L("核心或启动配置写入失败。"))
        }
        out.smartEnvironmentApplied = true
        out.auditLines.append(L("原版本核心和 Java 启动配置已就绪。"))
    }
    out.auditLines.append(L("已写入 ") + "\(out.writtenFiles)" + L(" 个文件(只覆盖同名文件,没有删除任何东西)"))
    if !out.configLandedInto.isEmpty {
        out.auditLines.append(L("每服务器配置已落到应用真正读取的位置: ") + out.configLandedInto)
    }
    // ---- 配置:写回这台服务器的"备份内容"(选择随备份回来了)----
    if let m = preview.manifest, m.effective.includeWorlds || !m.effective.extraIncludes.isEmpty {
        guard identityNow().sameServer(as: applyingIdentity), !targetRunning(),
              cloudRestoreDestinationIsSafe(root: configRoot, relative: kCloudPerServerConfigFileName,
                                            isDirectory: false) else {
            return fail(L("目标服务器状态已改变，已停止恢复。"))
        }
        var content = CloudBackupContent()
        content.present = true
        content.wellFormed = true
        content.mode = kCloudBackupContentModeDirs
        content.hasSwitches = true
        content.switches = m.effective
        content.include = m.effective.extraIncludes
        content.exclude = m.effective.extraExcludes
        let wrote = cloudPersistBackupContentForServer(preview.targetServerName, content)
        out.applyStarted = out.applyStarted || wrote
        out.configApplied = wrote
        out.auditLines.append(wrote ? L("已把这台服务器的「备份内容」写回配置。")
                                    : L("这台服务器的「备份内容」本来就是这样,没有改动。"))
    }
    // ---- 记录 + 启动前校验 ----
    out.rejectedLines = []   // 包内非白名单键:本实现按"只落地清单登记过的条目"处理 ⇒ 空
    out.coreFileMissing = preview.classification.missingCoreFiles
    out.coreFileHandoff = preview.handoff.needed ? preview.handoff.headline : ""
    out.attributionLine = preview.attributionLine
    let core = nativeEnvironment?.recipe.coreFileName
        ?? checklist.items.first { $0.keyPath == "payload.core_jar" }?.value ?? ""
    if out.smartEnvironmentApplied {
        out.preStartMissing = []
        out.coreFileMissing = []
        out.coreFileHandoff = ""
    } else {
        out.preStartMissing = cloudPreStartMissing(targetDir: targetDir, coreFileName: core)
    }
    out.preStartOk = out.preStartMissing.isEmpty
    if out.smartEnvironmentApplied {
        out.preStartSummary = L("原版本核心和 Java 启动配置已就绪。")
    } else {
        out.preStartSummary = out.preStartOk
            ? L("启动前检查通过。")
            : (L("启动前检查:缺 ") + out.preStartMissing.joined(separator: "、"))
    }
    out.visibleRecord = (out.auditLines + out.checklistLines
        + (out.coreFileHandoff.isEmpty ? [] : [out.coreFileHandoff])).joined(separator: "\n")
    out.ok = true
    // 落地完成:会话目录清掉(**成功后**才清;失败保留现场供排查)
    cloudDiscardPreparedRestore(preview)
    progress?("done", 100, "files=\(out.writtenFiles)")
    return out
}

/// **服务器名校验**(H7b;桌面端 `core/CCGSLServerManager.cpp:488-508` 的
/// `validateServerName` 逐条照搬 + 按"名字会变成路径分量"再收紧一档)。返回空串 = 合法。
///
/// 桌面端规则(我读到的原文,`core/CCGSLServerManagerUtils.h:130-135` 的两张表):
///   · 空名 ⇒ "服务器名称检查: 出错，未填写";
///   · 名字(转小写后)命中 `kIllegalNames` = {aux, prn, con, lpt1, lpt2, nul, com0..com9}
///     ⇒ "…名称与操作系统冲突";
///   · 名字含 `kIllegalChars` = {`\`, `/`, `:`, `*`, `?`, `"`, `<`, `>`, `|`} 任一个
///     ⇒ "…名称含有不合法字符"。
///   ⚠ 桌面端这两条**挡不住 `..`**(只有点号,不在字符表里)—— 它的 `serverDir` 也是字符串拼接
///     (`ui/Pages/CloudSavePageCards.cpp:484-488` 的注释就写着"validate 是唯一防线")。
///     对一个**服务端可控**的名字,这里必须更严,所以**追加**下列拒绝(每一条都写清理由):
///       · `.` 与 `..`、以及任何以 `.` 开头的名字 ⇒ 路径语义(当前目录/上级目录/隐藏项);
///       · 含路径分隔符或反斜杠(已含在桌面字符表里,重复一次以防表格漂移)⇒ 路径分量;
///       · 首尾是空白 ⇒ 与用户/列表里的名字不是同一个(隐藏的歧义);
///       · 控制字符(<0x20、0x7F)⇒ 日志与记录里会被换行伪造;
///       · 名字里有退格/换行/制表(上面已覆盖,这里显式说明口径);
///       · UTF-8 字节数 > 255 ⇒ 超出常见文件系统单个分量上限,必然创建失败。
///   合法的中文/emoji/空格/短横线名字照旧放行(本应用的主流用法)。
func cloudValidateServerName(_ raw: String) -> String {
    let illegalNames: Set<String> = ["aux", "prn", "con", "lpt1", "lpt2", "nul",
                                     "com0", "com1", "com2", "com3", "com4", "com5", "com6",
                                     "com7", "com8", "com9"]
    let illegalChars: [Character] = ["\\", "/", ":", "*", "?", "\"", "<", ">", "|"]
    if raw.isEmpty { return L("服务器名称检查: 出错，未填写") }
    if illegalNames.contains(raw.lowercased()) {
        return L("服务器名称检查: 出错，名称与操作系统冲突")
    }
    for ch in illegalChars where raw.contains(ch) {
        return L("服务器名称检查: 出错，名称含有不合法字符")
    }
    // ---- 以下为 mac 追加的收紧(理由见函数头注释) ----
    if raw == "." || raw == ".." || raw.hasPrefix(".") {
        return L("服务器名称检查: 出错，名称不能以点开头(会变成上级目录)")
    }
    if raw != raw.trimmingCharacters(in: .whitespacesAndNewlines) {
        return L("服务器名称检查: 出错，名称首尾不能有空白")
    }
    for u in raw.unicodeScalars where u.value < 0x20 || u.value == 0x7F {
        return L("服务器名称检查: 出错，名称含有控制字符")
    }
    if raw.utf8.count > 255 {
        return L("服务器名称检查: 出错，名称过长(超过 255 字节)")
    }
    return ""
}

/// 恢复落地计划(§B10.4 步骤 4;桌面端 `core/CCGSLRestoreFlow.cpp:1044-1089` 的
/// `planRestoreLanding` 逐条照搬)。为什么不能按路径**字面**落地:同一棵 serverconfig 树在
/// 两条打包路上写出两种形状 —— 单卷 `serverconfig/<源名>/CCGSLServerConfig.json`(带前缀)、
/// 多卷 `CCGSLServerConfig.json`(只有末段)。按字面落地 ⇒ 单卷那份被套成
/// `<服务器目录>/serverconfig/<源名>/…`(应用读的是 `<数据根>/serverconfig/<新名>/…`,
/// 这份**永远不会被读**),还在用户服务器目录里留下一个垃圾目录(H2 就是这条)。
struct CloudRestoreLanding {
    enum Area { case serverDir, perServerConfigDir }
    var area: Area = .serverDir
    var rel = ""
    var perServerConfigBody = false
}

/// 续传失败的两个**结构化前缀**(裁决 §7-M3;UI 按前缀分派,不靠中文子串猜)。
let kCloudNoLocalPlanPrefix = "no_local_plan:"
let kCloudBadLocalPlanPrefix = "bad_local_plan:"

/// 每服务器配置本体的文件名(与桌面端 `perServerConfigFileName()` 同字面量)。
let kCloudPerServerConfigFileName = "CCGSLServerConfig.json"

func cloudRestoreLanding(_ rel: String) -> CloudRestoreLanding? {
    // 先过安全闸:归一化失败(穿越/绝对路径)⇒ nil
    guard let norm = cloudNormalizeRelPath(rel), !cloudIsRecipeEntry(norm) else { return nil }
    var p = CloudRestoreLanding()
    // `serverconfig` **目录本身**这一条:桌面端 `mergeUnpackedDir` 的第二条分支
    // (`name == kServerConfigKey && entryIsDir`)把它整段并进**配置目录**。
    // 落到服务器目录的话,恢复出来的服务器目录里会多一个应用永远不读的 `serverconfig/`
    // (H2 的自检抓到的正是这条)。
    let key = norm.lowercased()
    if key == "serverconfig" {
        p.area = .perServerConfigDir
        p.rel = ""
        return p
    }
    if norm.firstIndex(of: "/") == nil {
        // 只有末段:只有"每服务器配置本体"这个名字走配置目录,其余顶层文件仍落服务器目录
        // (不许把包里的任意同名文件当配置)。
        if norm.caseInsensitiveCompare(kCloudPerServerConfigFileName) == .orderedSame {
            p.area = .perServerConfigDir
            p.rel = kCloudPerServerConfigFileName
            p.perServerConfigBody = true
        } else {
            p.area = .serverDir
            p.rel = norm
        }
        return p
    }
    let prefix = "serverconfig/"
    if key.hasPrefix(prefix), norm.count > prefix.count {
        let rest = String(norm.dropFirst(prefix.count))
        guard let restSlash = rest.firstIndex(of: "/") else {
            // serverconfig/<X>:X == 配置本体名 ⇒ 多卷形状;否则 X 是**源服务器名那一段**
            // ⇒ 映射到配置目录**根**(rel 空),整段换掉。
            p.area = .perServerConfigDir
            if rest.caseInsensitiveCompare(kCloudPerServerConfigFileName) == .orderedSame {
                p.rel = kCloudPerServerConfigFileName
                p.perServerConfigBody = true
            } else {
                p.rel = ""
                p.perServerConfigBody = false
            }
            return p
        }
        let afterSrc = String(rest[rest.index(after: restSlash)...])
        p.area = .perServerConfigDir
        p.perServerConfigBody = afterSrc.caseInsensitiveCompare(kCloudPerServerConfigFileName) == .orderedSame
        p.rel = p.perServerConfigBody ? kCloudPerServerConfigFileName : afterSrc
        return p
    }
    // 其它:第一个 '/' 之前的段不是 serverconfig ⇒ 服务器目录
    p.area = .serverDir
    p.rel = norm
    return p
}

/// 数据根下的每服务器配置目录(应用**真正读**的地方)。
func cloudServerConfigDirFor(_ name: String) -> String {
    cloudDataPath("serverconfig/\(name)")
}

/// 目标服务器目录路径(不存在也要能算出路径)。
func cloudServerDirPath(_ name: String) -> String {
    let viaCore = name.withCString { String(cString: ccgsl_server_dir($0)) }
    if !viaCore.isEmpty { return viaCore }
    let root = String(cString: ccgsl_core_data_root())
    return (root as NSString).appendingPathComponent("Servers/\(name)")
}

/// 本机已登记服务器的 `name → server_id` 映射(从各服务器配置的 extra_data 读)。
struct CloudRestoreTargetIdentity: Equatable {
    struct Directory: Equatable {
        let volume: UInt64
        let inode: UInt64
    }

    let registeredId: String?
    let directory: Directory?
    let configDirectory: Directory?
    let safe: Bool

    var exists: Bool { registeredId != nil || directory != nil || configDirectory != nil }

    func sameServer(as other: Self) -> Bool {
        safe && registeredId == other.registeredId && directory == other.directory
            && (other.configDirectory == nil || configDirectory == other.configDirectory)
    }
}

func cloudRestoreTargetIdentity(_ name: String, directory: String, registeredId: String?) -> CloudRestoreTargetIdentity {
    let fm = FileManager.default
    func inspect(_ path: String) -> (CloudRestoreTargetIdentity.Directory?, Bool) {
        guard let attrs = try? fm.attributesOfItem(atPath: path) else {
            return (nil, !fm.fileExists(atPath: path))
        }
        guard attrs[.type] as? FileAttributeType == .typeDirectory,
              let volume = attrs[.systemNumber] as? NSNumber,
              let inode = attrs[.systemFileNumber] as? NSNumber else { return (nil, false) }
        return (.init(volume: volume.uint64Value, inode: inode.uint64Value), true)
    }
    let config = cloudServerConfigDirFor(name)
    let configParent = (config as NSString).deletingLastPathComponent
    let (root, rootOK) = inspect(directory)
    let (configRoot, configOK) = inspect(config)
    let (_, configParentOK) = inspect(configParent)
    return .init(registeredId: registeredId, directory: root, configDirectory: configRoot,
                 safe: rootOK && configOK && configParentOK)
}

func cloudRestoreDestinationIsSafe(root: String, relative: String, isDirectory: Bool? = nil) -> Bool {
    guard root.hasPrefix("/") else { return false }
    let fm = FileManager.default
    var path = URL(fileURLWithPath: root, isDirectory: true)
    func ordinary(_ url: URL, directory: Bool?) -> Bool {
        guard let attrs = try? fm.attributesOfItem(atPath: url.path) else {
            return !fm.fileExists(atPath: url.path)
        }
        let type = attrs[.type] as? FileAttributeType
        if let directory { return type == (directory ? .typeDirectory : .typeRegular) }
        return type == .typeDirectory || type == .typeRegular
    }
    guard ordinary(path, directory: true) else { return false }
    if relative.isEmpty { return isDirectory != false }
    guard let normalized = cloudNormalizeRelPath(relative), normalized == relative else { return false }
    let components = normalized.split(separator: "/")
    for (index, component) in components.enumerated() {
        path.appendPathComponent(String(component))
        let directory = index < components.count - 1 ? true : isDirectory
        guard ordinary(path, directory: directory) else { return false }
    }
    return true
}

func cloudLocalServerIds() -> [String: String] {
    var out: [String: String] = [:]
    let json = String(cString: ccgsl_core_servers_json())
    guard let d = json.data(using: .utf8),
          let list = try? JSONSerialization.jsonObject(with: d) as? [[String: Any]] else { return out }
    for s in list {
        let name = cloudStr(s, "name")
        if name.isEmpty { continue }
        let cfgJson = name.withCString { String(cString: ccgsl_server_config_json($0)) }
        var sid = ""
        if let cd = cfgJson.data(using: .utf8),
           let co = try? JSONSerialization.jsonObject(with: cd) as? [String: Any],
           let extra = co["extra_data"] as? [String: Any] {
            sid = cloudStr(extra, "server_id")
        }
        out[name] = sid
    }
    return out
}

/// 登记一台服务器(硬约束 1:必须在落地之前)。返回空串 = 成功。
func cloudCreateAndRegisterServer(name: String, coreFileName: String) -> String {
    var cfg: [String: Any] = [
        "name": name,
        "_require_new_server_dir": true,
        "server_type": "java",
        "core_file_name": coreFileName.isEmpty ? "server.jar" : coreFileName,
        "java_path": "", "min_memory": 1024, "max_memory": 2048, "memory_unit": "M",
        "icon": "Grass.png",
        "extra_data": ["server_id": "restored-" + UUID().uuidString.prefix(8).lowercased()],
    ]
    cfg["is_mc_server"] = true
    guard let d = try? JSONSerialization.data(withJSONObject: cfg),
          let s = String(data: d, encoding: .utf8) else { return L("配置序列化失败") }
    return s.withCString { String(cString: ccgsl_server_create($0, "", 0)) }
}

/// 启动前校验(缺核心文件 / 缺 libraries / 缺 versions)。
func cloudPreStartMissing(targetDir: String, coreFileName: String) -> [String] {
    var missing: [String] = []
    let fm = FileManager.default
    let core = coreFileName.isEmpty ? "server.jar" : coreFileName
    if !fm.fileExists(atPath: (targetDir as NSString).appendingPathComponent(core)) {
        missing.append(core)
    }
    for d in ["libraries", "versions"] {
        var isDir: ObjCBool = false
        let p = (targetDir as NSString).appendingPathComponent(d)
        if !fm.fileExists(atPath: p, isDirectory: &isDir) || !isDir.boolValue { missing.append(d + "/") }
    }
    return missing
}

/// 逐卷下载(整份入口对多分卷会 409 ⇒ 必须逐卷)。`partTotal` 让进度带 `part=<i>/<N>`。
func cloudDownloadBackupPart(_ id: String, partIndex: Int, destZipPath: String,
                             progress: ((String, Int, String) -> Void)?,
                             cancel: (() -> Bool)?, error: inout String) -> Bool {
    error = ""
    guard cloudSafeId(id), partIndex > 0 else { error = L("非法备份 id / 分卷号"); return false }
    let token = cloudCurrentToken()
    guard !token.isEmpty else { error = L("未登录云存档账号"); return false }
    let partial = destZipPath + ".partial"
    var resumeFrom: Int64 = 0
    if let a = try? FileManager.default.attributesOfItem(atPath: partial),
       let n = a[.size] as? Int64 { resumeFrom = n }
    let e = cloudEndpoints()
    let url = cloudApiURL(e.transfer, "/backups/\(id)/parts/\(partIndex)/content")
    if cancel?() == true { error = L("用户取消"); return false }
    progress?("download", 0, "part=\(partIndex)")
    let r = cloudGetToFile(url: url, token: token, file: partial, resumeFrom: resumeFrom)
    if !r.transportOk { error = L("下载失败:") + r.error; return false }
    if r.status == 416 {
        error = L("下载续传区间不被服务端接受(416)")
        try? FileManager.default.removeItem(atPath: partial)
        return false
    }
    if r.status != 200 && r.status != 206 {
        var reply = CloudReply()
        reply.transportOk = true
        reply.status = r.status
        reply.body = r.body
        reply.error = r.error
        reply.path = r.path
        reply.base = .transfer
        error = cloudHttpErrorText(reply)
        return false
    }
    do {
        if FileManager.default.fileExists(atPath: destZipPath) {
            try FileManager.default.removeItem(atPath: destZipPath)
        }
        try FileManager.default.moveItem(atPath: partial, toPath: destZipPath)
    } catch let e2 {
        error = L("改名落盘失败:") + e2.localizedDescription
        return false
    }
    progress?("verify", 50, "part=\(partIndex)")
    return true
}
