//
//  App/CloudSaveSelection.swift
//  CCGSL(macOS)· 每服务器「备份内容」选择(桌面端 core/CCGSLBackupFilter.{h,cpp} 的
//  `BackupContent` / `resolveBackupSelection` / 迁移 部分)
//
//  权威排序(§B8.6,只有一份实现):
//    ① 该服务器自己的 `extra_data.backup_content`(权威)
//    ② 旧全局 `cloud_backups.json` 的 `auto.sel`(只在 ① 缺失时兜底,并**一次性迁移**到 ①)
//    ③ SPEC 第 11 节的契约默认值
//
//  落点 = `serverconfig/<name>/CCGSLServerConfig.json` 的 `extra_data.backup_content`。
//  为什么是这里(文件的三个代码事实):它天然是每服务器的、且**已经在备份范围内**;
//  `extra_data` 是自由对象、被整体透传;写者都是 read→改→write ⇒ 不会被别的写者冲掉。
//  **不变量**:任何"改服务器设置"的路径都不许从零构造配置再写(那会整份替换 extra_data
//  ⇒ 用户的选择/`external_dir`/`server_id` 一起丢)。本文件只改 `extra_data.backup_content` 一项。
//

import Foundation

/// 内容的形态(与桌面端 `kBackupContent*` 常量同字面量)。
let kCloudBackupContentKey = "backup_content"
let kCloudBackupContentModeDirs = "dirs"
let kCloudBackupContentMigratedFrom = "auto.sel"
let kCloudBackupContentVersion = 1

struct CloudBackupContent {
    var present = false
    var wellFormed = true
    var version = kCloudBackupContentVersion
    var mode = kCloudBackupContentModeDirs
    var include: [String] = []
    var exclude: [String] = []
    var hasSwitches = false
    var switches = CloudBackupSelection()
    var migratedFrom = ""
    var updatedAt = ""
    var raw: [String: Any] = [:]
}

/// 8 个开关的**快照**(键名与落盘/迁移/调度器同一张表)。
func cloudSelectionToJSON(_ sel: CloudBackupSelection) -> [String: Any] {
    ["include": sel.extraIncludes,
     "exclude": sel.extraExcludes,
     "switches": [
        "includeWorlds": sel.includeWorlds,
        "includeMods": sel.includeMods,
        "includePlugins": sel.includePlugins,
        "includeConfig": sel.includeConfig,
        "includeLibraries": sel.includeLibraries,
        "includeVersions": sel.includeVersions,
        "includeCoreJar": sel.includeCoreJar,
        "includeRunningData": sel.includeRunningData,
     ]]
}

/// nil 让现有上传流程解析每台服务器的自定义选择和旧配置。
func cloudSelectionForUploadMode(_ mode: CloudUploadMode, serverName: String) -> CloudBackupSelection? {
    guard mode != .custom else { return nil }
    var selection = CloudBackupSelection()
    selection.uploadMode = mode
    if mode == .full {
        selection.includeLibraries = true
        selection.includeVersions = true
        selection.includeCoreJar = true
        return selection
    }

    let worlds = cloudWorldDirsForServer(cloudServerDirPath(serverName))
    let worldPaths = worlds.isEmpty ? ["world", "world_nether", "world_the_end"] : worlds
    selection.extraIncludes = [
        "mods", "plugins", "config", "server.properties", "ops.json", "whitelist.json",
        "banned-ips.json", "banned-players.json", "permissions.yml", "bukkit.yml",
        "spigot.yml", "paper.yml", "server-icon.png"
    ]
    var knownPaths = Set(selection.extraIncludes)
    for path in worldPaths {
        guard let normalized = cloudNormalizeRelPath(path),
              knownPaths.insert(normalized.lowercased()).inserted else { continue }
        selection.extraIncludes.append(normalized)
    }
    return selection
}

/// 反向:从快照读回。返回 (sel, malformed)。
func cloudSelectionFromJSON(_ v: Any?) -> (sel: CloudBackupSelection, malformed: Bool) {
    var sel = CloudBackupSelection()
    guard let o = v as? [String: Any] else { return (sel, true) }
    var malformed = false
    if let inc = o["include"] {
        if let a = inc as? [String] { sel.extraIncludes = a } else { malformed = true }
    }
    if let exc = o["exclude"] {
        if let a = exc as? [String] { sel.extraExcludes = a } else { malformed = true }
    }
    if let sw = o["switches"] {
        guard let s = sw as? [String: Any] else { return (sel, true) }
        func b(_ k: String, _ d: Bool) -> Bool {
            if let v = s[k] { if let x = v as? Bool { return x }; malformed = true }
            return d
        }
        sel.includeWorlds = b("includeWorlds", sel.includeWorlds)
        sel.includeMods = b("includeMods", sel.includeMods)
        sel.includePlugins = b("includePlugins", sel.includePlugins)
        sel.includeConfig = b("includeConfig", sel.includeConfig)
        sel.includeLibraries = b("includeLibraries", sel.includeLibraries)
        sel.includeVersions = b("includeVersions", sel.includeVersions)
        sel.includeCoreJar = b("includeCoreJar", sel.includeCoreJar)
        sel.includeRunningData = b("includeRunningData", sel.includeRunningData)
    }
    return (sel, malformed)
}

/// dirs 模式的开关基线(**只有 includeWorlds 保持 true**,其余可选组一律关):
/// 没勾的留在外面靠第 4 步的开关挡,勾了的靠第 3 步 include 放行。
func cloudDirsModeSwitchBaseline() -> CloudBackupSelection {
    var base = CloudBackupSelection()
    base.includeMods = false
    base.includePlugins = false
    base.includeConfig = false
    return base
}

/// 内容 ⇒ 直接喂 `cloudDecideEntry` 的选择(**唯一实现**)。
/// `content.present == false` ⇒ 返回**契约默认值**,不是"全不选"。
func cloudSelectionFromBackupContent(_ c: CloudBackupContent) -> CloudBackupSelection {
    if !c.present { return CloudBackupSelection() }
    if !c.wellFormed {
        // 形状坏:只读(可按兜底判定),**绝不回写覆盖**(留着原文给人查)
        return CloudBackupSelection()
    }
    if c.mode != kCloudBackupContentModeDirs {
        // 不认识的 mode 按 dirs 处理(前向兼容)
    }
    var sel = c.hasSwitches ? c.switches : cloudDirsModeSwitchBaseline()
    // content.include/exclude 是**权威**;开关快照叠加在同一份上。
    sel.extraIncludes = c.include
    sel.extraExcludes = c.exclude
    return sel
}

// ---- 每服务器配置的读写(只碰 extra_data.backup_content)----

func cloudServerConfigPath(_ name: String) -> String {
    // ★ 项 3:非法名字 ⇒ **空串**(不拼路径)。所有读写函数都在空串上自然失败,
    //   于是"名字」→ 路径"这一类输入被彻底关掉(H7b 的同类,只是这一路的输入来自本地配置)。
    if !cloudValidateServerName(name).isEmpty { return "" }
    return cloudDataPath("serverconfig/\(name)/CCGSLServerConfig.json")
}

/// 读该服务器的 `extra_data.backup_content`。
/// ⚠ 配置文件**读不出来**时必须响亮(返回 unreadable=true)且**禁止回写**。
func cloudReadBackupContentForServer(_ name: String) -> (content: CloudBackupContent,
                                                         unreadable: Bool,
                                                         detail: String) {
    var c = CloudBackupContent()
    let nameErr = cloudValidateServerName(name)
    if !nameErr.isEmpty {
        return (c, true, L("服务器名不合法: ") + nameErr)
    }
    let path = cloudServerConfigPath(name)
    if path.isEmpty { return (c, true, L("服务器名不合法,已拒绝拼配置路径。")) }
    guard FileManager.default.fileExists(atPath: path) else {
        return (c, false, "")   // 没有这个文件 = 没有这一项(走兜底),不是"读不出来"
    }
    guard let root = cloudReadJSONFile(path) else {
        return (c, true, "这台服务器的配置文件读不出来(可能是非法 JSON);已按只读处理,不会覆盖它。")
    }
    guard let extra = root["extra_data"] as? [String: Any],
          let v = extra[kCloudBackupContentKey] else {
        return (c, false, "")
    }
    c.present = true
    guard let o = v as? [String: Any] else {
        c.wellFormed = false
        c.raw = [:]
        return (c, false, "备份内容那一项的形状不对(不是对象),已按只读处理。")
    }
    c.raw = o
    if let ver = o["version"] as? NSNumber { c.version = ver.intValue }
    if let m = o["mode"] as? String, !m.isEmpty { c.mode = m }
    c.migratedFrom = cloudStr(o, "migratedFrom")
    c.updatedAt = cloudStr(o, "updatedAt")
    var malformed = false
    if let inc = o["include"] {
        if let a = inc as? [String] { c.include = a } else { malformed = true }
    }
    if let exc = o["exclude"] {
        if let a = exc as? [String] { c.exclude = a } else { malformed = true }
    }
    if let sw = o["switches"] {
        if let s = sw as? [String: Any] {
            c.hasSwitches = true
            let (sel, bad) = cloudSelectionFromJSON(["switches": s])
            c.switches = sel
            if bad { malformed = true }
        } else {
            malformed = true
        }
    }
    if malformed {
        c.wellFormed = false
        return (c, false, "备份内容那一项的字段形状不对,已按只读处理(不会覆盖它)。")
    }
    return (c, false, "")
}

/// 序列化这一项(`updatedAt`/`migratedFrom` 为空则不写那个键 ⇒ 两次迁移字节相同)。
func cloudBackupContentToJSON(_ c: CloudBackupContent) -> [String: Any] {
    var out = c.raw
    out["version"] = c.version
    out["mode"] = c.mode.isEmpty ? kCloudBackupContentModeDirs : c.mode
    out["include"] = c.include
    out["exclude"] = c.exclude
    if c.hasSwitches { out["switches"] = cloudSelectionToJSON(c.switches)["switches"] }
    if c.migratedFrom.isEmpty { out.removeValue(forKey: "migratedFrom") }
    else { out["migratedFrom"] = c.migratedFrom }
    if c.updatedAt.isEmpty { out.removeValue(forKey: "updatedAt") }
    else { out["updatedAt"] = c.updatedAt }
    return out
}

/// 旧 8 开关 ⇒ 每服务器 dirs 内容(§B8.3 的迁移展开,单向)。
/// 语义与收集阶段的 level-name 缺口逐条对齐:`includeWorlds=true ⇒ 世界目录进 include`,
/// `false ⇒ 进 exclude`;关着的开关**绝不**展开成 exclude(否则会把用户 extraIncludes
/// 想救的目录一起排掉,与旧行为不等价)。
func cloudBackupContentFromSelection(_ sel: CloudBackupSelection,
                                     worldDirs: [String],
                                     coreJarName: String) -> CloudBackupContent {
    var out = CloudBackupContent()
    out.present = true
    out.wellFormed = true
    out.mode = kCloudBackupContentModeDirs
    out.hasSwitches = true
    out.switches = sel
    out.migratedFrom = kCloudBackupContentMigratedFrom
    var inc = sel.extraIncludes
    var exc = sel.extraExcludes
    func push(_ list: inout [String], _ v: String) {
        if !v.isEmpty && !list.contains(v) { list.append(v) }
    }
    for s in sel.extraIncludes { push(&inc, s) }
    for s in sel.extraExcludes { push(&exc, s) }
    let worlds = worldDirs.isEmpty ? ["world", "world_nether", "world_the_end"] : worldDirs
    for d in worlds {
        if sel.includeWorlds { push(&inc, d) } else { push(&exc, d) }
    }
    if sel.includeMods { push(&inc, "mods") }
    if sel.includePlugins { push(&inc, "plugins") }
    if sel.includeConfig { push(&inc, "config") }
    if sel.includeLibraries { push(&inc, "libraries") }
    if sel.includeVersions { push(&inc, "versions") }
    if sel.includeCoreJar { push(&inc, coreJarName) }
    out.include = inc
    out.exclude = exc
    return out
}

/// 旧全局 `auto.sel` 的状态(读的是 `cloud_backups.json` 的整份内容)。
enum CloudLegacySelState {
    case missing
    case unreadable          // 文件在但解析不了/形状坏 ⇒ **响亮**,不许用默认值覆盖任何服务器配置
    case noSelection         // 根是对象但没有 sel
    case readable(CloudBackupSelection)
}

func cloudReadLegacyAutoSelection() -> (state: CloudLegacySelState, detail: String) {
    let path = CloudBackupStore.filePath()
    guard FileManager.default.fileExists(atPath: path) else { return (.missing, "") }
    guard let root = cloudReadJSONFile(path) else {
        return (.unreadable, "旧云备份清单读不出来(非法 JSON);已按只读处理,不会覆盖任何服务器配置。")
    }
    guard let auto = root[CloudBackupStore.kRootKeyAuto] as? [String: Any] else {
        return (.noSelection, "")
    }
    guard let selv = auto["sel"] else { return (.noSelection, "") }
    let (sel, malformed) = cloudSelectionFromJSON(selv)
    if malformed {
        return (.unreadable, "旧全局备份选择(auto.sel)形状不对;已按只读处理,不会覆盖任何服务器配置。")
    }
    return (.readable(sel), "")
}

/// 解析结果(§B8.6 的 `SelectionResolution`)。
struct CloudSelectionResolution {
    var sel = CloudBackupSelection()
    var source = "contract_defaults"   // backup_content / legacy_auto_sel / contract_defaults
    var content = CloudBackupContent()
    var needsPersist = false
    var detail = ""
    var allowWriteBack = true
}

/// **唯一实现**:解析一台服务器"这次用哪份选择"。
func cloudResolveSelectionForServerDetailed(_ name: String, worldDirs: [String],
                                            coreJarName: String) -> CloudSelectionResolution {
    var out = CloudSelectionResolution()
    let read = cloudReadBackupContentForServer(name)
    if read.content.present, read.content.wellFormed {
        // ① 权威
        out.content = read.content
        out.sel = cloudSelectionFromBackupContent(read.content)
        out.source = "backup_content"
        return out
    }
    if read.content.present, !read.content.wellFormed {
        // 形状坏:**不回写**;旧全局可读就按它,否则契约默认值 —— 两者都把 detail 填上
        out.detail = read.detail
        out.allowWriteBack = false
        let legacy = cloudReadLegacyAutoSelection()
        if case .readable(let s) = legacy.state {
            out.sel = s
            out.source = "legacy_auto_sel"
        } else {
            out.source = "contract_defaults"
        }
        return out
    }
    if read.unreadable {
        // 磁盘上那份配置读不出来 ⇒ 只读 + **禁止回写**(绝不用回退内容覆盖用户文件)
        out.detail = read.detail
        out.allowWriteBack = false
        out.sel = cloudSelectionFromConfig()
        out.source = "contract_defaults"
        return out
    }
    // ② 缺失 ⇒ 旧全局可读就迁移
    let legacy = cloudReadLegacyAutoSelection()
    switch legacy.state {
    case .readable(let s):
        out.sel = s
        out.source = "legacy_auto_sel"
        out.content = cloudBackupContentFromSelection(s, worldDirs: worldDirs, coreJarName: coreJarName)
        out.needsPersist = true          // 一次性迁移(§C-6)
        return out
    case .unreadable:
        out.detail = legacy.detail
        out.allowWriteBack = false       // 响亮处理,不静默清空用户选择
        out.sel = CloudBackupSelection()
        out.source = "contract_defaults"
        return out
    case .noSelection, .missing:
        // ③ 契约默认值
        out.sel = CloudBackupSelection()
        out.source = "contract_defaults"
        return out
    }
}

/// 调度器/上传路径用的薄封装(把"读不出来"落成 detail,把选择交出去)。
func cloudResolveSelectionForServer(_ name: String) -> (sel: CloudBackupSelection, detail: String) {
    // ★ 项 3:名字非法 ⇒ **不碰文件系统**、不拼路径,只回一份契约默认值 + 响亮 detail
    //   (调度器会把它写进 lastRunText 摘要,不静默)。
    let nameErr = cloudValidateServerName(name)
    if !nameErr.isEmpty {
        return (CloudBackupSelection(), L("服务器名不合法: ") + nameErr)
    }
    let dir = name.withCString { String(cString: ccgsl_server_dir($0)) }
    let worlds = dir.isEmpty ? [] : cloudWorldDirsForServer(dir)
    let coreJar = cloudServerCoreJarName(name)
    let r = cloudResolveSelectionForServerDetailed(name, worldDirs: worlds, coreJarName: coreJar)
    return (r.sel, r.detail)
}

/// 该服务器的 level-name 家族(**E3**:mac 端本来就正确读 `server.properties`)。
func cloudWorldDirsForServer(_ serverDir: String) -> [String] {
    let dirs = backupSaveDirs(serverDir: serverDir)
    if !dirs.isEmpty { return dirs }
    return [levelNameOfServer(serverDir)]
}

/// 该服务器的核心 jar 名(配置里的 `core_file_name`;读不到 ⇒ 空)。
func cloudServerCoreJarName(_ name: String) -> String {
    let json = name.withCString { String(cString: ccgsl_server_config_json($0)) }
    guard let d = json.data(using: .utf8),
          let o = try? JSONSerialization.jsonObject(with: d) as? [String: Any] else { return "" }
    return cloudStr(o, "core_file_name")
}

/// 写回 `backup_content` 的**三种结局**(审计项 4)。
/// 为什么需要它:过去的 Bool 返回值把「一字未变(幂等)」和「写失败/拒绝写」压成同一个 false,
/// 界面上于是出现了「已把这套预设套用到 **0** 台服务器。」—— 一句既不像成功也不像失败的话,
/// 用户根本不知道预设到底生效没有。现在两种情况分开说。
enum CloudPersistOutcome: Equatable {
    /// 真的落盘了(内容变了并写成功)
    case written
    /// 一字未变:本来就一样,不需要写(幂等,不是失败)
    case unchanged
    /// 没写(名字非法 / 读不出配置 / 不变量拒绝 / 落盘失败),带原因
    case refused(String)
}

/// 把 `backup_content` 写回该服务器配置(**只改这一项 + 只改 extra_data 这一层**),
/// 并说清结局。`cloudPersistBackupContentForServer`(Bool 版)与它共用同一份实现,
/// 只是把结局压成「写了没有」——老调用方语义不变。
@discardableResult
func cloudPersistBackupContentForServerDetailed(_ name: String,
                                                _ content: CloudBackupContent) -> CloudPersistOutcome {
    guard cloudValidateServerName(name).isEmpty else {
        return .refused("服务器名非法,拒绝写")
    }
    let path = cloudServerConfigPath(name)
    if path.isEmpty { return .refused("找不到这台服务器的配置文件") }
    guard let root = cloudReadJSONFile(path) else {
        return .refused("读不出服务器配置(不敢盲写)")
    }
    var extra = (root["extra_data"] as? [String: Any]) ?? [:]
    let newValue = cloudBackupContentToJSON(content)
    if let old = extra[kCloudBackupContentKey] as? [String: Any],
       NSDictionary(dictionary: old).isEqual(to: newValue) {
        return .unchanged   // 幂等:一字未变 ⇒ 不落盘
    }
    extra[kCloudBackupContentKey] = newValue
    var out = root
    out["extra_data"] = extra
    // **不变量**:extra_data 的其它键一个都不能少(整体透传)
    let before = (root["extra_data"] as? [String: Any]) ?? [:]
    for (k, v) in before where k != kCloudBackupContentKey {
        guard let now = extra[k], NSDictionary(dictionary: now as? [String: Any] ?? [:])
            .isEqual(to: v as? [String: Any] ?? [:]) || "\(now)" == "\(v)" else {
            ccgslLogLine("cloud: refuse to write server config — extra_data.\(k) would change")
            return .refused("不变量拒绝写(extra_data.\(k) 会变)")
        }
    }
    return cloudWriteJSONFile(path, out) ? .written : .refused("写配置文件失败")
}

/// `CloudPersistOutcome` → Bool 的**唯一**一处压缩:只有 `.written` 算「写了」。
@discardableResult
func cloudPersistBackupContentForServer(_ name: String, _ content: CloudBackupContent) -> Bool {
    cloudPersistBackupContentForServerDetailed(name, content) == .written
}

/// 「把这套预设套用到所选服务器」的**结果文案**(纯函数,判据可测;审计项 4)。
/// 规则:
///   · 一台都没勾        → 说清是"没勾服务器",不是"成功了 0 台";
///   · 有写失败          → 错误优先,列出失败台数(成功台数也如实写);
///   · 都写成功          → 「已套用到 N 台」;
///   · 只是幂等无需改    → 「N 台本来就是这样,无需改动」——绝不冒充"套用到 0 台"。
/// 不做「已套用到 0 台服务器」这种既不像成功也不像失败的句子。
func cloudPresetApplyText(selected: Int, written: Int, unchanged: Int, failed: [String]) -> String {
    if selected == 0 { return L("还没有勾选服务器:请先在上面勾选要套用这套预设的服务器。") }
    if !failed.isEmpty {
        let head = L("有 ") + "\(failed.count)" + L(" 台没写成: ") + failed.joined(separator: "、")
        let tail = written > 0 ? (L(" · 已写入 ") + "\(written) " + L("台服务器")) : ""
        return head + tail
    }
    if written == 0 {
        return "\(unchanged)" + L(" 台服务器本来就是这样,无需改动。")
    }
    if unchanged == 0 {
        return L("已把这套预设套用到 ") + "\(written)" + L(" 台服务器。")
    }
    return L("已把这套预设套用到 ") + "\(written)" + L(" 台服务器 · ")
        + "\(unchanged)" + L(" 台本来就是这样,无需改动。")
}

/// 除 `backup_content` 外的**规范化** JSON(判据 8① 的比对基准:两次调用相等 ⇒ 其余字段一字未变)。
func cloudServerConfigFingerprintWithoutBackupContent(_ name: String) -> String {
    guard let root = cloudReadJSONFile(cloudServerConfigPath(name)) else { return "" }
    var copy = root
    if var extra = copy["extra_data"] as? [String: Any] {
        extra.removeValue(forKey: kCloudBackupContentKey)
        copy["extra_data"] = extra
    }
    guard let d = try? JSONSerialization.data(withJSONObject: copy, options: [.sortedKeys]) else {
        return ""
    }
    return SHA256Hex(d)
}
