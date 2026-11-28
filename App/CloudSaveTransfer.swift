//
//  App/CloudSaveTransfer.swift
//  CCGSL(macOS)· 云存档:备份内容过滤 / 凭据剥离与闸门 / 打包 / 预检 / 上传 / 下载
//
//  规范条目:§8-E1..E26(单份上传与下载是 STAGE 1 的完整范围;多分卷给出**计划 +
//  v3 meta + 逐卷驱动**这三件缝,峰值约束(E4)在本文件里是可测的事实)。
//

import Foundation
import CryptoKit

// ===========================================================================================
// MARK: - §8-E2/E3 备份内容过滤(桌面端 core/CCGSLBackupFilter.cpp 的规则表逐条搬运)
// ===========================================================================================

/// 一个条目的判定结果。`reason` 直接给人看(与桌面端 `FilterDecision::reason` 同约定)。
struct CloudFilterDecision {
    var include = false
    var reason = ""
}

/// 13 条内置排除规则(**不可被用户的包含清单覆盖**;§C-7 的收紧 = 桌面端现行为)。
/// 规则形状照抄 `core/CCGSLBackupFilter.cpp` 的 `kExclusionRules`。
private let kCloudBuiltinRules: [(shape: String, kind: Int, a: String, b: String)] = [
    // kind: 0=DirPrefix 1=NameSuffix 2=BaseName 3=BaseAffix 4=Shape
    ("logs/", 0, "logs", ""),
    ("crash-reports/", 0, "crash-reports", ""),
    ("hs_err_pid*.log", 3, "hs_err_pid", ".log"),
    ("replay_pid*.log", 3, "replay_pid", ".log"),
    ("*.log.gz", 1, ".log.gz", ""),
    ("*.log", 1, ".log", ""),
    ("*.dmp", 1, ".dmp", ""),
    ("session.lock", 2, "session.lock", ""),
    ("usercache.json", 2, "usercache.json", ""),
    ("usernamecache.json", 2, "usernamecache.json", ""),
]

/// 内置排除规则的**类数**(= 13;与桌面端 `excludedRuleCount()` 同一个数)。
func cloudExcludedRuleCount() -> Int { 13 }

/// 规范化相对路径:**大小写不敏感**且 '\\' 与 '/' 等价;'.' 段与重复分隔符折掉。
/// 返回 nil = **不安全**(绝对路径 / 盘符 / 含 ".." / 含控制字符)⇒ 第 0 步安全闸排除。
func cloudNormalizeRelPath(_ raw: String) -> String? {
    var s = raw.replacingOccurrences(of: "\\", with: "/")
    if s.hasPrefix("/") { return nil }
    if s.count >= 2, s[s.index(s.startIndex, offsetBy: 1)] == ":" { return nil } // 盘符
    for u in s.unicodeScalars where u.value < 0x20 || u.value == 0x7F { return nil }
    var parts: [String] = []
    for seg in s.split(separator: "/", omittingEmptySubsequences: true) {
        let t = String(seg)
        if t == "." { continue }
        if t == ".." { return nil }
        parts.append(t)
    }
    if parts.isEmpty { return nil }
    return parts.joined(separator: "/")
}

private func cloudRelKey(_ rel: String) -> String { rel.lowercased() }

private func cloudUnderDir(_ key: String, _ dir: String) -> Bool {
    key == dir || key.hasPrefix(dir + "/")
}

private func cloudBaseName(_ key: String) -> String {
    if let i = key.lastIndex(of: "/") { return String(key[key.index(after: i)...]) }
    return key
}

private func cloudFirstSegmentStartsWith(_ key: String, _ prefix: String) -> Bool {
    let first = key.split(separator: "/", omittingEmptySubsequences: true).first.map(String.init) ?? ""
    return first.hasPrefix(prefix)
}

private func cloudIsRootJar(_ key: String, isDir: Bool) -> Bool {
    if isDir { return false }
    if key.contains("/") { return false }
    return key.hasSuffix(".jar")
}

/// 命中内置排除规则的**原因串**(未命中返回 nil)。13 条逐条。
func cloudBuiltinExclusionReason(_ rel: String, includeRunningData: Bool) -> String? {
    guard let norm = cloudNormalizeRelPath(rel) else { return nil }
    let key = cloudRelKey(norm)
    let base = cloudBaseName(key)
    if cloudIsRecipeEntry(norm) { return L("云存档运行环境清单由应用生成") }
    if cloudUnderDir(key, "logs") { return "logs/(服务器运行日志目录,每次启动重写)" }
    if cloudUnderDir(key, "crash-reports") { return "crash-reports/(服务端崩溃报告目录)" }
    if base.hasPrefix("hs_err_pid") && base.hasSuffix(".log") {
        return "hs_err_pid*.log(JVM/HotSpot 致命错误日志)"
    }
    if base.hasPrefix("replay_pid") && base.hasSuffix(".log") {
        return "replay_pid*.log(JVM 崩溃重放日志)"
    }
    if key.hasSuffix(".log.gz") { return "*.log.gz(轮转压缩日志)" }
    if key.hasSuffix(".log") { return "*.log(日志文件)" }
    if key.hasSuffix(".dmp") { return "*.dmp(崩溃转储)" }
    // session.lock 在 includeRunningData=true 时**不参与**判定(唯一一条看开关的规则)。
    if !includeRunningData, base == "session.lock" {
        return "session.lock(服务器运行中持续改写的世界锁,拷进包里等于拷一个中间态)"
    }
    if base == "usercache.json" { return "usercache.json(可重建的玩家 UUID/名字缓存)" }
    if base == "usernamecache.json" { return "usernamecache.json(可重建的玩家 UUID/名字缓存)" }
    for suffix in [".tmp", ".old", ".bak", ".parts"] where key.hasSuffix(suffix) {
        return "*.tmp|*.old|*.bak|*.parts(临时文件/旧版残留/分片中间物)"
    }
    return nil
}

/// 用户的显式清单:命中"该条目本身或它的后代"(末尾分隔符可有可无,不做通配符)。
func cloudListedAsUserEntry(_ list: [String], _ rel: String) -> Bool {
    guard let norm = cloudNormalizeRelPath(rel) else { return false }
    let key = cloudRelKey(norm)
    for raw in list {
        guard let n = cloudNormalizeRelPath(raw) else { continue }
        let e = cloudRelKey(n)
        if key == e || key.hasPrefix(e + "/") || e.hasPrefix(key + "/") { return true }
    }
    return false
}

/// 8 个开关的排除原因(桌面端 `gateExclusion`)。`worldDirs` = 该服务器 `level-name` 家族
/// (**E3:过滤器不做 level-name,mac 端把它显式喂进来** —— `BackupCore.levelNameOfServer` 已经读对了)。
private func cloudGateExclusionReason(_ rel: String, isDir: Bool,
                                      _ sel: CloudBackupSelection,
                                      worldDirs: [String]) -> String? {
    guard let norm = cloudNormalizeRelPath(rel) else { return nil }
    let key = cloudRelKey(norm)
    let worlds = worldDirs.map { cloudRelKey($0) }
    // 世界存档:显式喂进来的 level-name 家族优先;此外保留 world* 的兜底
    // (桌面端是 `firstSegmentStartsWith(key,"world")`,自定义世界名靠收集阶段喂清单)。
    if !sel.includeWorlds {
        if worlds.contains(where: { cloudUnderDir(key, $0) }) {
            return "world*(未勾选「世界存档」;SPEC 6:122)"
        }
        if cloudFirstSegmentStartsWith(key, "world") {
            return "world*(未勾选「世界存档」;SPEC 6:122)"
        }
    }
    if !sel.includeMods && cloudUnderDir(key, "mods") { return "mods/(未勾选「模组」)" }
    if !sel.includePlugins && cloudUnderDir(key, "plugins") { return "plugins/(未勾选「插件」)" }
    if !sel.includeConfig && cloudUnderDir(key, "config") { return "config/(未勾选「服务器配置」)" }
    if !sel.includeLibraries && cloudUnderDir(key, "libraries") {
        return "libraries/(未勾选「依赖库」;默认不含,可从 Maven 重新拉取)"
    }
    if !sel.includeVersions && cloudUnderDir(key, "versions") {
        return "versions/(未勾选「核心版本文件」;默认不含,可重新下载)"
    }
    if !sel.includeCoreJar && cloudIsRootJar(key, isDir: isDir) {
        return "核心 jar *.jar(未勾选「核心 jar」;只指服务器根目录那一个)"
    }
    return nil
}

/// 判定一个条目(判定顺序 = 桌面端 `decideEntry` 的五步)。
func cloudDecideEntry(_ rel: String, isDir: Bool, _ sel: CloudBackupSelection,
                      worldDirs: [String]) -> CloudFilterDecision {
    // 0) 安全闸
    guard let norm = cloudNormalizeRelPath(rel) else {
        return CloudFilterDecision(include: false, reason: "不安全的相对路径(绝对路径/'..'/控制字符)")
    }
    // 1) 用户显式排除优先于用户显式包含
    if cloudListedAsUserEntry(sel.extraExcludes, norm) {
        return CloudFilterDecision(include: false, reason: "用户排除清单命中(extraExcludes)")
    }
    // 2) 内置排除(**不可被用户包含清单覆盖**)
    if let why = cloudBuiltinExclusionReason(norm, includeRunningData: sel.includeRunningData) {
        return CloudFilterDecision(include: false, reason: why)
    }
    if sel.uploadMode == .smart {
        let key = cloudRelKey(norm)
        let allowed = sel.extraIncludes.compactMap(cloudNormalizeRelPath).map(cloudRelKey)
        guard allowed.contains(where: {
            key == $0 || key.hasPrefix($0 + "/") || (isDir && $0.hasPrefix(key + "/"))
        }) else { return CloudFilterDecision(include: false, reason: L("智能备份不包含此项")) }
    }
    // 3) 用户显式包含(逃生舱:可覆盖第 4 步,不可覆盖第 2 步)
    if cloudListedAsUserEntry(sel.extraIncludes, norm) {
        return CloudFilterDecision(include: true, reason: "用户包含清单命中(extraIncludes)")
    }
    // 4) 可选开关
    if let why = cloudGateExclusionReason(norm, isDir: isDir, sel, worldDirs: worldDirs) {
        return CloudFilterDecision(include: false, reason: why)
    }
    // 5) 默认包含(SPEC 6:117「默认 = 整个服务器目录」)
    return CloudFilterDecision(include: true, reason: "默认包含(SPEC 6:117:整个服务器目录)")
}

/// 一行的可读摘要(UI 与自检都读它)。
func cloudFilterSummary(_ sel: CloudBackupSelection) -> String {
    func yn(_ b: Bool) -> String { b ? L("开") : L("关") }
    var s = L("云存档备份内容:世界存档=") + yn(sel.includeWorlds)
    s += L(" 模组=") + yn(sel.includeMods)
    s += L(" 插件=") + yn(sel.includePlugins)
    s += L(" 服务器配置=") + yn(sel.includeConfig)
    s += L(" 依赖库=") + yn(sel.includeLibraries)
    s += L(" 核心版本=") + yn(sel.includeVersions)
    s += L(" 核心jar=") + yn(sel.includeCoreJar)
    s += L(" 运行中数据=") + yn(sel.includeRunningData)
    s += ";" + L("排除 ") + "\(cloudExcludedRuleCount())" + L(" 类运行期文件")
    if sel.includeRunningData { s += "," + L("打开后备份可能不一致") }
    return s
}

// ===========================================================================================
// MARK: - §8-E15/E16 凭据剥离与 fail-closed 闸门(桌面端 CCGSLBackupFilter.cpp 同一张表)
// ===========================================================================================

/// 值的形态(决定"值"这一段怎么取边界)。
enum CloudValueForm {
    case kvEol      // `Key=值`,值到行尾(server.properties)
    case kvIni      // `Key=值`,值以 ',' 或 ')' 或行尾终止(Palworld 一行多键)
    case xmlElement // `<Key>值</Key>`(ARK)
}

struct CloudStripRule {
    var fileBase: String
    var key: String
    var form: CloudValueForm
    var replacement: String
    var note: String
}

/// 剥离规则表(**唯一一份**;收集期的剥离与打包后的闸门共用它,不许两处各写一套)。
/// 凭据本身清成**空值**(不是占位符:写固定占位符等于给每台恢复出来的服务器配同一个已知密码),
/// 配套开关一并关掉(排除"已启用 RCON 但密码为空"这个更危险的中间态)。
let kCloudStripRules: [CloudStripRule] = [
    CloudStripRule(fileBase: "server.properties", key: "rcon.password", form: .kvEol,
                   replacement: "", note: "已剥离 server.properties 的 rcon.password 值"),
    CloudStripRule(fileBase: "server.properties", key: "enable-rcon", form: .kvEol,
                   replacement: "false", note: "并把 server.properties 的 enable-rcon 置为 false"),
    CloudStripRule(fileBase: "palworldsettings.ini", key: "adminpassword", form: .kvIni,
                   replacement: "", note: "已剥离 PalWorldSettings.ini 的 AdminPassword 值"),
    CloudStripRule(fileBase: "palworldsettings.ini", key: "serverpassword", form: .kvIni,
                   replacement: "", note: "已剥离 PalWorldSettings.ini 的 ServerPassword 值"),
    CloudStripRule(fileBase: "palworldsettings.ini", key: "rconenabled", form: .kvIni,
                   replacement: "False", note: "并把 PalWorldSettings.ini 的 RCONEnabled 置为 False"),
    CloudStripRule(fileBase: "serverconfig.xml", key: "serveradminpassword", form: .xmlElement,
                   replacement: "", note: "已剥离 serverconfig.xml 的 ServerAdminPassword 值"),
    CloudStripRule(fileBase: "serverconfig.xml", key: "serverpassword", form: .xmlElement,
                   replacement: "", note: "已剥离 serverconfig.xml 的 ServerPassword 值"),
]

func cloudBaseNameLower(_ rel: String) -> String {
    let n = rel.replacingOccurrences(of: "\\", with: "/")
    if let i = n.lastIndex(of: "/") { return String(n[n.index(after: i)...]).lowercased() }
    return n.lowercased()
}

/// 该条目是否"可能承载凭据"(按**末段名**)。收集期用它决定"必须走复制"而不是硬链接
/// —— 改写**硬链接**会连带改掉用户的原始文件。
func cloudIsCredentialBearingFile(_ rel: String) -> Bool {
    let base = cloudBaseNameLower(rel)
    return kCloudStripRules.contains { $0.fileBase == base }
}

/// 已知会承载明文凭据的键(限定文件)。
private let kCloudSensitiveKeys: [(fileBase: String, key: String, form: CloudValueForm, display: String)] = [
    ("server.properties", "rcon.password", .kvEol, "rcon.password"),
    ("palworldsettings.ini", "adminpassword", .kvIni, "AdminPassword"),
    ("palworldsettings.ini", "serverpassword", .kvIni, "ServerPassword"),
    ("serverconfig.xml", "serveradminpassword", .xmlElement, "ServerAdminPassword"),
    ("serverconfig.xml", "serverpassword", .xmlElement, "ServerPassword"),
]

/// 任意文件都算的键(威胁面是"明文文本文件",与文件名无关)。
private let kCloudAnyFileKeys: [(key: String, display: String)] = [
    ("rcon.password", "rcon.password"),
    ("adminpassword", "AdminPassword"),
    ("rconpassword", "RCONPassword"),
    ("serverpassword", "ServerPassword"),
    ("serveradminpassword", "ServerAdminPassword"),
]

/// 任意文件里的 XML 元素键(ARK 的 `serverconfig.xml` 只是其中一份;H5)。
private let kCloudXmlAnyFileKeys = ["ServerAdminPassword", "ServerPassword", "AdminPassword",
                                    "rcon.password", "RCONPassword", "apiKey", "password"]

/// 「已隐藏形态」判定(与 SPEC §B11-7b 的负向断言自洽:**报出来的命中文本自己不会成为命中**)。
func cloudIsHiddenValue(_ v: String) -> Bool {
    let t = v.trimmingCharacters(in: .whitespaces)
    if t.isEmpty { return true }
    var inner = t
    if t.count >= 2, (t.hasPrefix("\"") && t.hasSuffix("\"")) || (t.hasPrefix("'") && t.hasSuffix("'")) {
        inner = String(t.dropFirst().dropLast())
    }
    if inner.isEmpty { return true }
    if inner.count >= 3, inner.allSatisfy({ $0 == "*" }) { return true }
    if inner == "<redacted>" || inner == "redacted" || inner == "<REDACTED>" { return true }
    if inner == "<已隐藏>" || inner == "已隐藏" { return true }
    return false
}

/// 值是不是"疑似凭据"(非空白字符数 ≥ min,且不是已隐藏形态)。
func cloudLooksLikeSecret(_ v: String, minNonSpace: Int) -> Bool {
    if cloudIsHiddenValue(v) { return false }
    return v.filter { !$0.isWhitespace }.count >= minNonSpace
}

private func cloudIsKeyChar(_ c: Character) -> Bool {
    c.isLetter && c.isASCII || c.isNumber || c == "_" || c == "." || c == "-"
}

/// 在 `line` 里找 `key`(不区分大小写、要求整键:前一个字符不能是字母数字),
/// 返回值的 [start, end) 偏移(已按 form 决定终止符)。找不到返回 nil。
func cloudLocateValue(_ line: String, _ key: String, _ form: CloudValueForm,
                      allowQuotedKey: Bool = true) -> Range<String.Index>? {
    let lower = line.lowercased()
    let k = key.lowercased()
    var searchStart = lower.startIndex
    while let r = lower.range(of: k, range: searchStart..<lower.endIndex) {
        searchStart = lower.index(after: r.lowerBound)
        // 整键:前一个字符不能是字母数字
        if r.lowerBound != lower.startIndex {
            let prev = lower[lower.index(before: r.lowerBound)]
            if prev.isLetter || prev.isNumber { continue }
        }
        var i = r.upperBound
        // ★ H5:JSON 形态 —— `"password": "…"` / `"rcon.password": "…"`。
        //   通用规则原要求键后**紧跟** `=` 或 `:`,而 JSON 在键与分隔符之间多一个 `"`
        //   ⇒ 整类 JSON 凭据被漏掉(审计用独立编译的扫描器实测 0 命中)。
        //   这里把"键被引号包住"这一种形态也认下:键后允许(可选)一个 `"`。
        if allowQuotedKey, i < lower.endIndex, lower[i] == "\"" {
            i = lower.index(after: i)
        }
        while i < lower.endIndex, lower[i] == " " || lower[i] == "\t" { i = lower.index(after: i) }
        // XML 形态:<Key>值</Key> 或 <Key>…</Key>
        if form == .xmlElement {
            if i < lower.endIndex, lower[i] == ">" {
                let vStart = lower.index(after: i)
                if let close = lower.range(of: "</", range: vStart..<lower.endIndex) {
                    return vStart..<close.lowerBound
                }
            }
            continue
        }
        guard i < lower.endIndex, lower[i] == "=" || lower[i] == ":" else { continue }
        i = lower.index(after: i)
        while i < lower.endIndex, lower[i] == " " || lower[i] == "\t" { i = lower.index(after: i) }
        let vStart = i
        // JSON / 带引号的值:`"值"` ⇒ 只取引号内的内容(H5 的 JSON 形态)。
        // 与 kvIni 的引号分支同一套做法(不误吞后面的 `,` 与 `}`)。
        if vStart < line.endIndex, line[vStart] == "\"" {
            let afterQuote = line.index(after: vStart)
            if afterQuote < line.endIndex,
               let close = line.range(of: "\"", range: afterQuote..<line.endIndex) {
                return afterQuote..<close.lowerBound
            }
        }
        // 值的终止:行尾;kvIni 还要在 ',' 或 ')' 处终止(一行多键)
        if form == .kvIni, vStart < line.endIndex, line[vStart] == "\"" {
            // 引号形态:值就是引号内那一串
            let afterQuote = line.index(after: vStart)
            if let close = line.range(of: "\"", range: afterQuote..<line.endIndex) {
                return afterQuote..<close.lowerBound
            }
        }
        var vEnd = line.endIndex
        var j = vStart
        while j < line.endIndex {
            let c = line[j]
            if c == "\r" || c == "\n" { vEnd = j; break }
            if form == .kvIni, c == "," || c == ")" { vEnd = j; break }
            j = line.index(after: j)
        }
        // 去掉尾部空白
        while vEnd > vStart, line[line.index(before: vEnd)] == " " || line[line.index(before: vEnd)] == "\t" {
            vEnd = line.index(before: vEnd)
        }
        return vStart..<vEnd
    }
    return nil
}

/// 收集期剥离(§E15,**改写副本**):只动**值**,键名与文件其它字节(CRLF/BOM/编码)原样保留。
/// 返回 true = 内容确实被改过 ⇒ 调用方必须写一个新文件进 staging(**不许硬链接**)。
func cloudRedactCredentialsInText(_ rel: String, _ text: inout String,
                                  _ notes: inout [String]) -> Bool {
    if cloudCredentialStripDisabledForTest() { return false }
    let base = cloudBaseNameLower(rel)
    guard cloudIsCredentialBearingFile(rel), !text.isEmpty else { return false }
    var out = ""
    var changed = false
    // 逐行改写(按行重建,不原地改 —— 值被清空会让长度变化)。
    var lines = text.components(separatedBy: "\n")
    for (idx, rawLine) in lines.enumerated() {
        var line = rawLine
        // 最后一段在 split 时可能为空(原文以 \n 结尾),跳过
        if idx == lines.count - 1 && line.isEmpty && text.hasSuffix("\n") {
            out += line + (idx < lines.count - 1 ? "\n" : "")
            continue
        }
        var keepGoing = true
        for rule in kCloudStripRules where keepGoing {
            if rule.fileBase != base { continue }
            guard let r = cloudLocateValue(line, rule.key, rule.form) else { continue }
            let current = String(line[r])
            if current == rule.replacement { continue }        // 已经是目标值:不算改动
            if cloudIsHiddenValue(current) && rule.replacement.isEmpty { continue }
            line = String(line[line.startIndex..<r.lowerBound]) + rule.replacement
                + String(line[r.upperBound...])
            notes.append(rule.note + " [条目 " + rel + "]")
            changed = true
            // **不 break**:Palworld 的整份配置就在一行里,必须继续跑其余规则。
            keepGoing = true
        }
        out += line
        if idx < lines.count - 1 { out += "\n" }
    }
    if !changed { return false }
    text = out
    return true
}

/// 一次命中(**用户可见部分不含凭据原文**:entry = 条目名,shape = 键/形状名)。
struct CloudCredentialHit {
    var entry = ""
    var shape = ""
    var line: Int64 = 0
}

/// fail-closed 闸门的扫描器(流式:块进块出,不整包进内存)。
final class CloudCredentialScanner {
    private var entry = ""
    private var pending = ""
    private var lineNo: Int64 = 1
    private var binary = false
    private var seen: Int64 = 0
    private(set) var hits: [CloudCredentialHit] = []
    private let maxLine = 1024 * 1024
    private let lineOverlap = 64
    private let binaryProbe: Int64 = 8 * 1024

    func beginEntry(_ name: String) {
        flush(eof: true)
        entry = name
        pending = ""
        lineNo = 1
        binary = false
        seen = 0
    }

    func feed(_ data: Data) {
        if data.isEmpty { return }
        if !binary && seen < binaryProbe {
            let probe = Int(min(Int64(data.count), binaryProbe - seen))
            if data.prefix(probe).contains(0) { binary = true }
        }
        seen += Int64(data.count)
        pending += String(decoding: data, as: UTF8.self)
        flush(eof: false)
    }

    func endEntry() {
        flush(eof: true)
        pending = ""
    }

    private func flush(eof: Bool) {
        while let nl = pending.firstIndex(of: "\n") {
            processLine(String(pending[pending.startIndex..<nl]))
            lineNo += 1
            pending = String(pending[pending.index(after: nl)...])
        }
        while pending.count > maxLine {
            let cut = pending.index(pending.startIndex, offsetBy: pending.count - lineOverlap)
            processLine(String(pending[pending.startIndex..<cut]))
            pending = String(pending[cut...])
            lineNo += 1
        }
        if eof && !pending.isEmpty {
            processLine(pending)
            pending = ""
        }
    }

    private func note(_ shape: String) {
        hits.append(CloudCredentialHit(entry: entry, shape: shape, line: lineNo))
    }

    private func findNoCase(_ hay: String, _ needle: String) -> Range<String.Index>? {
        hay.range(of: needle, options: .caseInsensitive)
    }

    /// 任意 `.xml` 文件里的 `<Key>值</Key>`(H5:原来只有 `serverconfig.xml` 这个**文件名**
    /// 才走具名规则 ⇒ 插件自带/其它名字的 XML 里的管理密码一律漏掉)。
    private func matchXmlElementAny(_ line: String) -> String? {
        for k in kCloudXmlAnyFileKeys {
            let lower = line.lowercased()
            var start = lower.startIndex
            while let open = lower.range(of: "<" + k.lowercased() + ">", range: start..<lower.endIndex) {
                start = lower.index(after: open.lowerBound)
                let vStart = open.upperBound
                if let close = lower.range(of: "</", range: vStart..<lower.endIndex) {
                    let value = String(line[vStart..<close.lowerBound])
                    if cloudLooksLikeSecret(value, minNonSpace: 1) { return k }
                }
            }
        }
        return nil
    }

    /// Discord webhook URL(H5:整类漏掉过)。形状:`discord(app)?.com/api/webhooks/<id>/<token>`。
    private func matchDiscordWebhook(_ line: String) -> String? {
        let lower = line.lowercased()
        for host in ["discord.com/api/webhooks/", "discordapp.com/api/webhooks/"] {
            guard let r = lower.range(of: host) else { continue }
            let rest = line[r.upperBound...]
            // id/token 两段,合起来至少 20 个非空白字符才算真 webhook
            let token = rest.prefix { !$0.isWhitespace && $0 != "\"" && $0 != ")" }
            if token.filter({ !$0.isWhitespace }).count >= 20 { return "discord webhook" }
        }
        return nil
    }

    private func processLine(_ line: String) {
        if line.isEmpty { return }
        // 判定顺序(高 → 低):具名键(限定文件) → 具名键(任意文件) → PRIVATE KEY →
        //   bearer → api_key → client_secret → 通用 password。
        // **二进制条目不参与通用形状**(mods/*.jar 里自带的 `password=changeme` 会让备份
        // 永远打不出来,用户没有任何可行动的修法);具名形状对所有条目照常生效。
        let base = cloudBaseNameLower(entry)
        for k in kCloudSensitiveKeys where k.fileBase == base {
            if let r = cloudLocateValue(line, k.key, k.form), cloudLooksLikeSecret(String(line[r]), minNonSpace: 1) {
                note(k.display); return
            }
        }
        for k in kCloudAnyFileKeys {
            if let r = cloudLocateValue(line, k.key, .kvEol), cloudLooksLikeSecret(String(line[r]), minNonSpace: 1) {
                note(k.display); return
            }
        }
        // ---- H5 新增的两类 ----
        if let shape = matchXmlElementAny(line) { note(shape); return }
        if let shape = matchDiscordWebhook(line) { note(shape); return }
        if let p = findNoCase(line, "-----BEGIN "), findNoCase(String(line[p.upperBound...]), "PRIVATE KEY-----") != nil {
            note("-----BEGIN … PRIVATE KEY-----"); return
        }
        // bearer <token>(token 至少 20 个键字符)
        var searchFrom = line.startIndex
        while searchFrom < line.endIndex,
              let range = line.range(of: "bearer", options: .caseInsensitive,
                                     range: searchFrom..<line.endIndex) {
            let before = range.lowerBound == line.startIndex ? nil : line[line.index(before: range.lowerBound)]
            var i = range.upperBound
            if before == nil || !(cloudIsKeyChar(before!)) {
                if i < line.endIndex, line[i] == " " || line[i] == "\t" {
                    while i < line.endIndex, line[i] == " " || line[i] == "\t" { i = line.index(after: i) }
                    var n = 0
                    var j = i
                    while j < line.endIndex, cloudIsKeyChar(line[j]) || line[j] == "." { n += 1; j = line.index(after: j) }
                    if n >= 20 { note("bearer <已隐藏>"); return }
                }
            }
            searchFrom = line.index(after: range.lowerBound)
            if searchFrom >= line.endIndex { break }
        }
        for key in ["api_key", "apikey", "api-key"] {
            if let r = cloudLocateValue(line, key, .kvEol), String(line[r]).count >= 16 {
                note("api_key=<已隐藏>"); return
            }
        }
        if let r = cloudLocateValue(line, "client_secret", .kvEol), cloudLooksLikeSecret(String(line[r]), minNonSpace: 6) {
            note("client_secret=<已隐藏>"); return
        }
        if !binary, let r = cloudLocateValue(line, "password", .kvEol),
           cloudLooksLikeSecret(String(line[r]), minNonSpace: 6) {
            note("password=<已隐藏>"); return
        }
    }
}

/// 命中时的错误串前缀(结构化判定;UI/自检按它分派,不靠中文子串猜)。
let kCloudCredentialBlockedPrefix = "credential_blocked:"
/// **包读不出来**时的前缀(H7):与"检测到凭据"是**两件事**。
/// 为什么分开:读不出的成因可以是归档工具/编码问题(例如 GUI 进程没有 locale 时 `tar -tf`
/// 把中文条目名转义成 `\ooo`,拿转义名回查必然失败)。两种情况原来共用
/// `credential_blocked: 检测到敏感内容:(无法读取打包结果)`,那句是**误导**:
/// 用户会去翻自己的配置文件找凭据,而真正的问题在环境。
let kCloudArchiveUnreadablePrefix = "archive_unreadable:"

/// 用户可见文案三要素(§E16 / 判据 10b=10g):① 哪一项(文件名 + 命中形状)② 已中止上传
/// ③ "不会被上传"的明确承诺;且**不含凭据原文**。
func cloudCredentialBlockedMessage(_ hits: [CloudCredentialHit]) -> String {
    var s = kCloudCredentialBlockedPrefix + " " + L("检测到敏感内容:")
    if hits.isEmpty { s += L("(无法读取打包结果)") }
    for (i, h) in hits.enumerated() where i < 5 {
        if i != 0 { s += "、" }
        s += h.entry + L(" 的 ") + h.shape + L("(第 ") + "\(h.line)" + L(" 行)")
    }
    if hits.count > 5 { s += L("等 ") + "\(hits.count)" + L(" 处") }
    s += L("。已中止上传 —— 这些凭据不会被上传。请在该文件里清空这一项(或删掉该文件)后重新备份。")
    return s
}

/// 多分卷命中闸门时的补充文案。`cloudDeleted` 是**真话参数**:DELETE 失败时不许说"云端已一并删除"。
func cloudCredentialAbandonNote(_ cloudDeleted: Bool) -> String {
    if cloudDeleted {
        return L("本次备份已整份放弃:已上传的分卷与这次上传记录在云端已一并删除,本机的分卷临时文件与续传清单也已清除。")
    }
    return L("本次备份已整份放弃(已中止上传)。本机的分卷临时文件与续传清单已清除;但云端那次上传记录的删除没有成功,请在备份列表里对它点「放弃并删除」以释放配额。")
}

/// 「恢复后需要重设 RCON」的指引(恢复侧必须显示这一句,不许让服务器静默起不来)。
let kCloudRestoreGuidanceRcon = "恢复后的服务器没有 RCON 密码(备份里已剥离),RCON 已被关闭;需要 RCON 的话请在 server.properties 里重设 rcon.password 并把 enable-rcon 改回 true。"

/// 仅自测的负对照开关(生产路径恒 false):
///   `CCGSL_TEST_CREDSTRIP_DISABLE=1` ⇒ 收集期**不剥离**(构造"凭据进包"的负例)
///   `CCGSL_TEST_CREDGATE_DISABLE=1`  ⇒ 闸门**短路**(判据 10d:10a 必须反过来 FAIL)
func cloudCredentialStripDisabledForTest() -> Bool {
    (ProcessInfo.processInfo.environment["CCGSL_TEST_CREDSTRIP_DISABLE"] ?? "") == "1"
}
func cloudCredentialGateDisabledForTest() -> Bool {
    (ProcessInfo.processInfo.environment["CCGSL_TEST_CREDGATE_DISABLE"] ?? "") == "1"
}

/// 对**打完的 zip** 做凭据形状扫描(读解压后的字节,**流式、不落盘**)。
/// fail-closed:zip 读不开/读半失败 ⇒ 一样返回 false(不能证明干净就不放行)。
/// 闸门诊断(**仅 `CCGSL_CLOUDSAVE_TEST_TRACE=1` 时输出到 stderr**;生产路径一个字节都不打)。
func cloudGateTrace(_ s: String) {
    if (ProcessInfo.processInfo.environment["CCGSL_CLOUDSAVE_TEST_TRACE"] ?? "") != "1" { return }
    FileHandle.standardError.write(Data(("[gate] " + s + "\n").utf8))
}

/// 列出 zip 条目(**云存档自己的实现**,两条实测教训都在这里):
///   ① 不用 `App/BackupCore.swift` 的 `zipEntries`:它先 `waitUntilExit()` 再读 stdout,
///      子进程输出超过管道缓冲会死锁 —— 而且实测在应用进程里对同一份合法 zip 直接返回 0 条。
///   ② 不用 `unzip -Z1`:Info-ZIP 的 `unzip` 按**本地代码页**解码条目名,中文世界名
///      (`我的世界_nether/level.dat`)会变成乱码 ⇒ 拿着乱码名字再 `unzip -p` 取条目必然
///      rc=11(取不到)。macOS 自带的 **bsdtar**(`/usr/bin/tar`)按 UTF-8 处理,
///      实测中文条目名逐字正确。
/// 读的顺序:先抽干管道,再 `waitUntilExit`(避免大清单死锁)。
func cloudZipEntries(_ zipPath: String) -> (entries: [String], ok: Bool, detail: String) {
    // ★ H7(审计复验):**先读 zip 的中央目录**(纯字节,不经过任何工具、不依赖 locale)。
    //   为什么不靠 `tar -tf`:bsdtar 的**输出编码跟随 locale**;GUI 应用(macOS 由 Finder/launchd
    //   启动)**没有** `LANG`/`LC_*`(实测 launchctl getenv LANG 为空,真实 GUI 进程只有
    //   `__CF_USER_TEXT_ENCODING`),于是非 ASCII 条目名被转义成 `\346\210\221…`,
    //   拿这个转义名回查条目必然 `Not found in archive` ⇒ 含中文世界名的服务器
    //   **打包被误报成"检测到敏感内容"、恢复被误报成"不安全路径"**(fail-closed 但功能不可用)。
    //   中央目录里的名字就是**归档里的原始字节**,按 UTF-8 解码即可 —— 与 locale 无关。
    if let cd = cloudZipCentralDirectory(zipPath) {
        return (cd.names, true, "central-directory entries=\(cd.names.count) bytes=\(cd.bytes)")
    }
    // 兜底:中央目录读不出来(非常见的 zip 形态)⇒ 仍走 bsdtar,但**强制 UTF-8 locale**
    //   (`LC_ALL=C.UTF-8` 实测能让 `tar -tf` 原样输出中文;`--hdrcharset` 苹果版 bsdtar 不认,
    //    实测报 "Option --hdrcharset=UTF-8 is not supported")。
    let pr = Process()
    pr.executableURL = URL(fileURLWithPath: "/usr/bin/tar")
    pr.arguments = ["-tf", zipPath]
    pr.environment = cloudToolEnvironment()
    let out = Pipe()
    let err = Pipe()
    pr.standardOutput = out
    pr.standardError = err
    do { try pr.run() } catch let e {
        return ([], false, "tar 起不来:" + e.localizedDescription)
    }
    var data = Data()
    while true {
        let chunk = out.fileHandleForReading.availableData
        if chunk.isEmpty { break }
        data.append(chunk)
    }
    let errData = err.fileHandleForReading.readDataToEndOfFile()
    pr.waitUntilExit()
    let text = String(decoding: data, as: UTF8.self)
    // bsdtar 列出来的名字带 "./" 前缀(打包时的相对路径就是这么进的包)⇒ 统一剥掉,
    // 后面的"末段名判定"与用户可见的条目名才与桌面端同形。
    let entries0 = text.split(separator: "\n").map(String.init)
        .filter { !$0.isEmpty }
        .map { $0.hasPrefix("./") ? String($0.dropFirst(2)) : $0 }
        .filter { !$0.isEmpty }
    // ★ 重名条目:工具路径**同样拒绝**(上一版在这里静默去重 ⇒ 只列出 2 条、ok=true,
    //   而真实条目数是 3 —— 正是"静默列子集"的另一种形态)。
    let rawEntries = entries0
    let hasDuplicates = Set(rawEntries).count != rawEntries.count
    let entries = hasDuplicates
        ? rawEntries.reduce(into: [String]()) { acc, n in if !acc.contains(n) { acc.append(n) } }
        : rawEntries
    let detail = "rc=\(pr.terminationStatus) stdout=\(data.count)B stderr="
        + String(decoding: errData.prefix(200), as: UTF8.self)
    // ⚠ 工具兜底再补一条**一致性**:如果中央目录解析过但返回 nil(结构不自洽/重名),
    //   这里会把工具列出的条目数也报出来 —— 上层据此给"读不出来"的诚实原因。
    if hasDuplicates {
        return (entries, false, detail + " duplicate-entry-names=" + "\(rawEntries.count - Set(rawEntries).count)")
    }
    return (entries, pr.terminationStatus == 0 && !entries.isEmpty, detail)
}

func cloudAssertNoCredentialsInPackage(_ zipPath: String, hits: inout [CloudCredentialHit],
                                       error: inout String) -> Bool {
    hits = []
    error = ""
    if cloudCredentialGateDisabledForTest() {
        return true // 唯一例外:自测负对照
    }
    let listing = cloudZipEntries(zipPath)
    let entries = listing.entries
    cloudGateTrace("zip=\(zipPath) exists=\(FileManager.default.fileExists(atPath: zipPath)) entries=\(entries.count) \(listing.detail)")
    if entries.isEmpty || !listing.ok {
        // H7:**读不出来 ≠ 有凭据**。原来是 `credential_blockedMessage([])`(文案"检测到敏感内容:
        // (无法读取打包结果)"),用户会去翻自己的配置文件;而真实成因可能是归档工具/编码问题。
        hits = []
        error = kCloudArchiveUnreadablePrefix + " "
            + L("打包结果读不出来(归档工具/编码问题),已中止上传;这不是凭据问题。")
            + "(" + listing.detail + ")"
        return false
    }
    let scanner = CloudCredentialScanner()
    for e in entries {
        if e.hasSuffix("/") { continue }
        scanner.beginEntry(e)
        // `tar -xOf` 把该条目写到 stdout:分块读 → 分块喂给扫描器(不落盘、不整包进内存)。
        // ⚠ 条目名原样带上 "./" 前缀(bsdtar 按归档里的名字匹配)。
        let pr = Process()
        pr.executableURL = URL(fileURLWithPath: "/usr/bin/tar")
        pr.arguments = ["-xOf", zipPath, e.contains("/") ? "./" + e : "./" + e]
        let out = Pipe()
        pr.standardOutput = out
        pr.standardError = Pipe()
        do {
            try pr.run()
        } catch let spawnError {
            cloudGateTrace("entry=\(e) spawn failed: \(spawnError)")
            scanner.endEntry()
            hits = scanner.hits
            error = kCloudArchiveUnreadablePrefix + " " + L("打包结果读不出来(归档工具起不来),已中止上传;这不是凭据问题。")
            return false
        }
        let fh = out.fileHandleForReading
        while true {
            let chunk = fh.availableData
            if chunk.isEmpty { break }
            scanner.feed(chunk)
        }
        pr.waitUntilExit()
        scanner.endEntry()
        if pr.terminationStatus != 0 {
            cloudGateTrace("entry=\(e) tar -xOf rc=\(pr.terminationStatus)")
            // 读半失败 ⇒ fail-closed,而且**如实说成因**(读不出来 ≠ 有凭据)
            hits = scanner.hits
            error = kCloudArchiveUnreadablePrefix + " " + L("包内某个条目读不出来,已中止上传;这不是凭据问题。")
                + "(" + e + ")"
            return false
        }
    }
    hits = scanner.hits
    if !hits.isEmpty {
        error = cloudCredentialBlockedMessage(hits)
        return false
    }
    return true
}

// ===========================================================================================
// MARK: - §8-E1 打包(staging → zip;峰值 = S + 一个 zip)
// ===========================================================================================

struct CloudBackupPackageResult {
    var ok = false
    var zipPath = ""
    var sha256 = ""
    var md5 = ""
    var error = ""
    var sizeBytes: Int64 = 0
    var fileCount: Int64 = 0
    var excludedCount: Int64 = 0
    var redactedCount: Int64 = 0
    var redactNotes: [String] = []
    var entries: [String] = []
}

/// 大文件流式 sha256(小写 hex;打不开/读失败返回**空串**,不退化成 sha256(""))。
func cloudFileSha256Hex(_ path: String) -> String {
    guard let fh = FileHandle(forReadingAtPath: path) else { return "" }
    defer { try? fh.close() }
    var hasher = SHA256()
    while true {
        let chunk = fh.readData(ofLength: 1024 * 1024)
        if chunk.isEmpty { break }
        hasher.update(data: chunk)
    }
    return hasher.finalize().map { String(format: "%02x", $0) }.joined()
}

/// 一份文件的**两个**摘要,**一趟遍历同时算**(为 MD5 再整读一遍 10 GiB 的包不可接受)。
func cloudFileSha256AndMd5(_ path: String) -> (sha256: String, md5: String) {
    guard let fh = FileHandle(forReadingAtPath: path) else { return ("", "") }
    defer { try? fh.close() }
    var sha = SHA256()
    var md5 = Insecure.MD5()
    while true {
        let chunk = fh.readData(ofLength: 1024 * 1024)
        if chunk.isEmpty { break }
        sha.update(data: chunk)
        md5.update(data: chunk)
    }
    let sh = sha.finalize().map { String(format: "%02x", $0) }.joined()
    let md = md5.finalize().map { String(format: "%02x", $0) }.joined()
    return (sh, md)
}

/// 硬链接或复制(**现场探测**,不猜):APFS 同卷可硬链接、跨卷不行(E1/E13)。
/// 返回 true = 用了硬链接。
@discardableResult
func cloudLinkOrCopy(_ src: String, _ dst: String) -> Bool {
    let fm = FileManager.default
    try? fm.createDirectory(atPath: (dst as NSString).deletingLastPathComponent,
                            withIntermediateDirectories: true)
    if (try? fm.linkItem(atPath: src, toPath: dst)) != nil { return true }
    _ = try? fm.copyItem(atPath: src, toPath: dst)
    return false
}

/// 打包(§8-E1/E15/E16):收集(过滤器决定) → staging(硬链接优先,凭据文件**必须复制**) →
/// 整目录 zip(排除规则只经过 decideEntry **一处**) → 双摘要 → **凭据闸门**。
/// `bypassFilter` 仅自测负对照;**生产路径恒 false**。
func cloudPreparePackage(serverName: String, serverDir: String, sel: CloudBackupSelection,
                         progress: ((String, Int, String) -> Void)?,
                         bypassFilter: Bool, maxBytes: Int64,
                         manifestSource: String = "contract_defaults",
                         serverId: String = "", recipe: Data? = nil) -> CloudBackupPackageResult {
    var r = CloudBackupPackageResult()
    let fm = FileManager.default
    let tempRoot = cloudBackupTempDir()
    let session = tempRoot + "/stage_" + String(UUID().uuidString.prefix(8))
    let staging = session + "/payload"
    // ⚠ **zip 不能放在 staging 会话目录里**:那个目录在函数返回时被 defer 删掉,
    // 而调用方还要拿这个 zip 去上传(实测踩过一次:闸门看到 zip 在、条目却是 0)。
    let zipDir = tempRoot + "/zip_" + String(UUID().uuidString.prefix(8))
    defer {
        // **结束后必删(失败路径也删)** —— 用 defer 保证所有 return 都走到。
        try? fm.removeItem(atPath: session)
    }
    try? fm.createDirectory(atPath: zipDir, withIntermediateDirectories: true)
    do {
        try fm.createDirectory(atPath: staging, withIntermediateDirectories: true)
    } catch {
        r.error = L("建不了临时目录:") + session + "(" + error.localizedDescription + ")"
        return r
    }
    // E3:level-name 家族显式喂进过滤器(mac 端 `levelNameOfServer` 已经读对了;
    // Windows 侧这一环是补丁,不要照抄它的缺口)。
    var worldDirs = backupSaveDirs(serverDir: serverDir)
    if worldDirs.isEmpty { worldDirs = [levelNameOfServer(serverDir)] }

    var fileCount: Int64 = 0
    var excluded: Int64 = 0
    var redacted: Int64 = 0
    var notes: [String] = []
    var totalBytes: Int64 = 0
    // 包内清单的条目(路径 + 字节数 + 来自哪棵树);**不带墙钟** ⇒ 同输入同字节
    var manifestEntries: [(path: String, size: Int64, tree: String)] = []

    // 收集:**服务器目录**这一棵树(逐条判定,目录与文件同进同出)。
    guard let en = fm.enumerator(atPath: serverDir) else {
        r.error = L("读不了服务器目录:") + serverDir
        return r
    }
    // 先目录后文件的顺序由 enumerator 给出;目录条目也要过过滤器(否则会留下空目录)。
    var items: [String] = []
    for case let rel as String in en { items.append(rel) }
    items.sort()
    for rel in items {
        let full = (serverDir as NSString).appendingPathComponent(rel)
        var isDir: ObjCBool = false
        guard fm.fileExists(atPath: full, isDirectory: &isDir) else { continue }
        if isDir.boolValue {
            // 目录:命中排除 ⇒ 整棵子树跳过(enumerator 已给出后代条目,
            // 这里把"祖先被排除"的条目统一按同一判定处理即可)
            let d = cloudDecideEntry(rel, isDir: true, sel, worldDirs: worldDirs)
            if !d.include { excluded += 1 }
            continue
        }
        let d = bypassFilter
            ? CloudFilterDecision(include: true, reason: "bypassFilter(仅自测负对照)")
            : cloudDecideEntry(rel, isDir: false, sel, worldDirs: worldDirs)
        if !d.include { excluded += 1; continue }
        let dst = (staging as NSString).appendingPathComponent(rel)
        if cloudIsCredentialBearingFile(rel), !cloudCredentialStripDisabledForTest() {
            // 凭据文件:**必须复制**(改写硬链接会连带改掉用户的原始文件),然后改写副本。
            var text = (try? String(contentsOfFile: full, encoding: .utf8)) ?? ""
            var localNotes: [String] = []
            if !text.isEmpty, cloudRedactCredentialsInText(rel, &text, &localNotes) {
                try? fm.createDirectory(atPath: (dst as NSString).deletingLastPathComponent,
                                        withIntermediateDirectories: true)
                try? text.write(toFile: dst, atomically: true, encoding: .utf8)
                redacted += Int64(localNotes.count)
                notes.append(contentsOf: localNotes)
            } else {
                cloudLinkOrCopy(full, dst)
            }
        } else {
            cloudLinkOrCopy(full, dst)
        }
        fileCount += 1
        let sz = (try? fm.attributesOfItem(atPath: dst))?[.size] as? Int64 ?? 0
        totalBytes += sz
        manifestEntries.append((path: rel, size: sz, tree: "server"))
    }

    // 每服务器配置(第二棵树):`serverconfig/<name>/CCGSLServerConfig.json`。
    // 属于 SPEC 6:117 的**默认包含**,不在任何开关之下(关掉 includeConfig 不会把它一起关掉)。
    let scRoot = cloudDataPath("serverconfig/" + serverName)
    if let scFiles = try? fm.contentsOfDirectory(atPath: scRoot) {
        for f in scFiles {
            let full = (scRoot as NSString).appendingPathComponent(f)
            var isDir: ObjCBool = false
            guard fm.fileExists(atPath: full, isDirectory: &isDir), !isDir.boolValue else { continue }
            let rel = "serverconfig/" + serverName + "/" + f
            if !bypassFilter, cloudBuiltinExclusionReason(rel, includeRunningData: sel.includeRunningData) != nil {
                // serverconfig/<name>/ai_tasks.json 与 scheduler_config.json 是内置排除项
                excluded += 1
                continue
            }
            let dst = (staging as NSString).appendingPathComponent(rel)
            cloudLinkOrCopy(full, dst)
            fileCount += 1
            let sz = (try? fm.attributesOfItem(atPath: full))?[.size] as? Int64 ?? 0
            totalBytes += sz
            manifestEntries.append((path: rel, size: sz, tree: "serverconfig"))
        }
    }

    progress?("pack", 30, "files=\(fileCount) excluded=\(excluded)")
    if fileCount == 0 {
        r.error = L("按当前勾选没有任何文件需要备份(请检查勾选项或服务器目录)。")
        try? fm.removeItem(atPath: zipDir)
        return r
    }

    if let recipe {
        guard cloudWriteStagedRecipe(recipe, to: staging) else {
            r.error = L("运行环境清单未能写入临时备份。")
            return r
        }
        manifestEntries.append((path: kCloudRecipeEntryName, size: Int64(recipe.count), tree: "server"))
    }

    // zip:一卷一个**自包含** zip;调系统打包工具(mac 端本来就走 `/usr/bin/zip`)。
    let zipPath = zipDir + "/payload.zip"
    cloudGateTrace("prezip files=\(fileCount) staging=\(((try? fm.contentsOfDirectory(atPath: staging)) ?? []).count) stagingPath=\(staging)")
    let pr = Process()
    pr.executableURL = URL(fileURLWithPath: "/usr/bin/zip")
    pr.arguments = ["-qr", zipPath, "."]
    pr.currentDirectoryURL = URL(fileURLWithPath: staging)
    let errPipe = Pipe()
    pr.standardError = errPipe
    do {
        try pr.run()
    } catch {
        r.error = L("备份失败:系统打包工具没能启动")
        return r
    }
    pr.waitUntilExit()
    if pr.terminationStatus != 0 {
        let raw = String(data: errPipe.fileHandleForReading.readDataToEndOfFile(), encoding: .utf8) ?? ""
        r.error = L("备份失败(打包退出码 ") + "\(pr.terminationStatus))"
            + (raw.isEmpty ? "" : ":" + String(raw.prefix(160)))
        return r
    }
    cloudGateTrace("postzip rc=\(pr.terminationStatus) size=\(((try? fm.attributesOfItem(atPath: zipPath))?[.size] as? Int64) ?? -1)")
    // ★ 包内清单(§P3 / CCGSLBackupManifest):根级条目,**不进 payload**
    //   (否则它会落成用户服务器目录里的一个文件,又被下一份备份打包进去)。
    do {
        let mf = cloudBuildManifestJSON(serverName: serverName, serverId: serverId,
                                        partIndex: 1, partCount: 1, excludedCount: excluded,
                                        source: manifestSource, effective: sel,
                                        entries: manifestEntries,
                                        explicitPaths: sel.extraIncludes)
        if mf.isEmpty {
            r.error = L("包内清单构造失败(含敏感形状或序列化失败),已中止")
            try? fm.removeItem(atPath: zipDir)
            return r
        }
        var mfErr = ""
        if !cloudAttachManifestToZip(zipPath, manifestJSON: mf, error: &mfErr) {
            r.error = mfErr
            try? fm.removeItem(atPath: zipDir)
            return r
        }
    }
    // 落盘核对:文件真在、真不是 0 字节,才叫成功(照 App/BackupCore.swift 的纪律)。
    guard let attrs = try? fm.attributesOfItem(atPath: zipPath),
          let size = attrs[.size] as? Int64, size > 0 else {
        r.error = L("备份文件没有落盘或者是空的:") + zipPath
        return r
    }
    r.sizeBytes = size

    // ★ 凭据闸门(**上传前,single-backup 路径与多分卷路径共用同一份实现**)
    var hits: [CloudCredentialHit] = []
    var gateError = ""
    if !cloudAssertNoCredentialsInPackage(zipPath, hits: &hits, error: &gateError) {
        r.error = gateError
        try? fm.removeItem(atPath: zipDir)
        return r
    }

    // 单文件上限(E14):`0 = 不预检`(拿不到服务端上限时**不**凭空设硬上限)。
    if maxBytes > 0, size > maxBytes {
        r.error = "file_too_large: " + L("这份备份 ") + "\(size)" + L(" 字节超过服务端单文件上限 ")
            + "\(maxBytes)" + L(" 字节;请缩小勾选范围或改用「仅存档」模式后重试。")
        try? fm.removeItem(atPath: zipDir)
        return r
    }

    progress?("hash", 60, "bytes=\(size)/\(size)")
    let digests = cloudFileSha256AndMd5(zipPath)
    if digests.sha256.isEmpty {
        r.error = L("计算校验值失败(文件读不出来):") + zipPath
        try? fm.removeItem(atPath: zipDir)
        return r
    }
    // 把 zip 挪出 session 目录:上传期间 session 会留着 staging,而 zip 本体要活到上传结束。
    // ⚠ 峰值约束:全程**只有一个** zip(Q4)。
    r.ok = true
    r.zipPath = zipPath
    r.sha256 = digests.sha256
    r.md5 = digests.md5
    r.fileCount = fileCount
    r.excludedCount = excluded
    r.redactedCount = redacted
    r.redactNotes = notes
    _ = totalBytes
    progress?("pack", 40, "bytes=\(size)")
    return r
}

// ===========================================================================================
// MARK: - §8-E13/E14 服务端能力与本地预检(fail-closed)
// ===========================================================================================

struct CloudStorageCaps {
    var ok = false
    var maxFileBytes: Int64 = 0
    var partBytes: Int64 = 0
    var maxBackupBytes: Int64 = 0
    var maxParts = 0
    var partsSupported = false
    var lowSpace = false
    var error = ""
}

/// `GET <base>/health`(**根路径**)⇒ 公开白名单:`maxFileBytes` / `partBytes` / `maxParts` /
/// `maxBackupBytes` / `partsSupported` / `lowSpace`。**没有 `backend`**(裁决 §7-M1:禁止读该字段)。
/// 字段可挂在 `storage` 对象下,也兼容直接挂顶层。
func cloudFetchStorageCaps() -> CloudStorageCaps {
    var c = CloudStorageCaps()
    let r = cloudFetchHealthRaw()
    if !r.transportOk {
        c.error = r.error
        return c
    }
    if r.status != 200 {
        c.error = cloudHttpErrorText(r)
        return c
    }
    guard let d = r.body.data(using: .utf8),
          let root = try? JSONSerialization.jsonObject(with: d) as? [String: Any] else {
        c.error = L("服务端容量信息不是 JSON 对象")
        return c
    }
    let st = (root["storage"] as? [String: Any]) ?? root
    c.maxFileBytes = cloudInt64(st, "maxFileBytes")
    c.partBytes = cloudInt64(st, "partBytes")
    c.maxBackupBytes = cloudInt64(st, "maxBackupBytes")
    c.maxParts = cloudInt(st, "maxParts")
    c.partsSupported = cloudBool(st, "partsSupported")
    c.lowSpace = cloudBool(st, "lowSpace")
    c.ok = true
    return c
}

/// tempRoot 所在卷的可用字节;取不到返回 **-1(未知,不是 0)**。
func cloudVolumeAvailableBytes(_ path: String) -> Int64 {
    // **仅自测**:构造"磁盘不足"用例(生产路径永不设置这个变量)
    if let fake = ProcessInfo.processInfo.environment["CCGSL_CLOUDSAVE_TEST_FAKE_FREE_BYTES"],
       let v = Int64(fake) {
        return v
    }
    var st = statfs()
    var probe = path
    let fm = FileManager.default
    while !probe.isEmpty, probe != "/", !fm.fileExists(atPath: probe) {
        let parent = (probe as NSString).deletingLastPathComponent
        if parent.isEmpty || parent == probe { break }
        probe = parent
    }
    guard !probe.isEmpty, statfs(probe, &st) == 0 else { return -1 }
    let free = Int64(st.f_bavail) * Int64(st.f_bsize)
    return free > 0 ? free : -1
}

/// 工程边(**我们的边**,不是服务端契约值;一处可改)。
let kCloudPartTargetRatio = 0.9
let kCloudSafetyMinBytes: Int64 = 512 * 1024 * 1024
let kCloudSafetyRatio = 0.01
let kCloudLocalMinFreeBytes: Int64 = 256 * 1024 * 1024

struct CloudDiskPrecheck {
    var ok = false
    var planOnly = false
    var rawTotalBytes: Int64 = 0     // S
    var partBytes: Int64 = 0
    var targetPartBytes: Int64 = 0
    var partCount = 0
    var hardLinkOk = false
    var requiredBytes: Int64 = 0
    var availableBytes: Int64 = -1
    var error = ""
}

/// 现场探测硬链接是否可用(**靠猜会低估**:跨卷 / 权限都会失败)。
func cloudProbeHardLink(_ dir: String) -> Bool {
    let fm = FileManager.default
    try? fm.createDirectory(atPath: dir, withIntermediateDirectories: true)
    let a = dir + "/.link_probe_a_\(getpid())"
    let b = dir + "/.link_probe_b_\(getpid())"
    defer { try? fm.removeItem(atPath: a); try? fm.removeItem(atPath: b) }
    guard (try? Data([0x78]).write(to: URL(fileURLWithPath: a))) != nil else { return false }
    return (try? fm.linkItem(atPath: a, toPath: b)) != nil
}

/// 体积/配额预检(§E13,**fail-closed**):拿不到 `/health` 的容量字段 ⇒ **中止,一个上传请求都不发**。
func cloudPrecheckBackup(serverDir: String, _ sel: CloudBackupSelection,
                         caps: CloudStorageCaps, quotaBytes: Int64, usedBytes: Int64,
                         recipeBytes: Int = 0) -> CloudDiskPrecheck {
    var p = CloudDiskPrecheck()
    // ① 能力(fail-closed)
    if !caps.ok {
        p.error = "storage_caps_unavailable: " + L("无法读取服务端容量能力,已中止")
            + (caps.error.isEmpty ? "" : ("(" + caps.error + ")"))
        return p
    }
    if caps.partBytes <= 0 && caps.maxFileBytes <= 0 {
        p.error = "storage_caps_unavailable: " + L("服务端未给出任何容量上限")
        return p
    }
    // 估算总量:整棵服务器目录的字节数(与打包同口径的**上界**)。
    var total: Int64 = 0
    if let en = FileManager.default.enumerator(atPath: serverDir) {
        for case let rel as String in en {
            let full = (serverDir as NSString).appendingPathComponent(rel)
            var isDir: ObjCBool = false
            guard FileManager.default.fileExists(atPath: full, isDirectory: &isDir), !isDir.boolValue else { continue }
            if !cloudDecideEntry(rel, isDir: false, sel, worldDirs: [levelNameOfServer(serverDir)]).include {
                continue
            }
            if let sz = (try? FileManager.default.attributesOfItem(atPath: full))?[.size] as? Int64 {
                total += sz
            }
        }
    }
    total += Int64(recipeBytes)
    p.rawTotalBytes = total
    p.partBytes = caps.partBytes > 0 ? caps.partBytes : caps.maxFileBytes
    p.targetPartBytes = Int64(Double(p.partBytes) * kCloudPartTargetRatio)
    if p.targetPartBytes <= 0 { p.targetPartBytes = p.partBytes }
    p.partCount = total > 0 ? Int((total + p.targetPartBytes - 1) / p.targetPartBytes) : 1
    if caps.maxParts > 0 && p.partCount > caps.maxParts {
        p.error = "parts_too_many: " + L("需要 ") + "\(p.partCount)" + L(" 卷,超过服务端上限 ")
            + "\(caps.maxParts)" + L(" 卷;请增大单卷大小或缩小勾选范围。")
        return p
    }
    p.planOnly = (p.partCount <= 1)
    // ② 配额(拿不到**不据此拒绝**,服务端 413 兜底)
    if quotaBytes > 0 {
        let free = quotaBytes - usedBytes
        if total > free {
            p.error = "quota_exceeded: " + L("云端剩余配额 ") + "\(max(0, free) / 1048576)"
                + L(" MiB 不足,本次需要约 ") + "\(total / 1048576)" + L(" MiB;请先删除旧备份后重试。")
            return p
        }
    }
    // ③ 服务级硬顶
    if caps.maxBackupBytes > 0 && total > caps.maxBackupBytes {
        p.error = "quota_exceeded: " + L("这份备份超过服务端单份上限 ") + "\(caps.maxBackupBytes)" + L(" 字节。")
        return p
    }
    // ④ 本机磁盘(取不到 ⇒ -1 = 未知,**不当"没空间"**)
    let temp = cloudBackupTempDir()
    p.availableBytes = cloudVolumeAvailableBytes(temp)
    let safety = max(kCloudSafetyMinBytes, Int64(Double(total) * kCloudSafetyRatio))
    p.requiredBytes = total + safety
    if p.availableBytes >= 0 && p.availableBytes < p.requiredBytes {
        let missing = p.requiredBytes - p.availableBytes
        p.error = "disk_low_space: " + L("临时目录可用空间不足:需要约 ") + "\(p.requiredBytes / 1048576)"
            + L(" MiB(含差额 ") + "\(missing / 1048576)" + L(" MiB),当前可用 ")
            + "\(p.availableBytes / 1048576)" + L(" MiB。")
        return p
    }
    // ⑤ 硬链接现场探测
    p.hardLinkOk = cloudProbeHardLink(temp)
    p.ok = true
    return p
}

// ===========================================================================================
// MARK: - §8-E5..E12 单份上传(分片 / 水位续传 / 退避 / complete)
// ===========================================================================================

struct CloudUploadResult {
    var ok = false
    var id = ""
    var error = ""
    var uploadedBytes: Int64 = 0
}

let kCloudChunkRetries = 3
let kCloudChunkSendTimeoutMs = 300_000   // 5 分钟/片(分片最大 64 MiB 按 1 MiB/s 留足)
let kCloudJsonRequestTimeoutMs = 30_000

/// 分片重试的抖动种子:**从墙钟取**(不同进程/不同片错开);自测断言的是纯函数 `cloudPlanRetryWait`。
func cloudRetryJitterSeed(_ attempt: Int, _ sliceNo: Int) -> UInt32 {
    let now = UInt32(truncatingIfNeeded: Int(Date().timeIntervalSince1970 * 1000))
    return now ^ (UInt32(attempt) &* 2_654_435_761) ^ (UInt32(sliceNo) &* 40_503)
}

/// **归档工具的统一环境**(H7):显式带上 UTF-8 locale。
/// 为什么必须显式带:进程环境里可能**一个 locale 变量都没有**(macOS GUI 由 Finder/launchd 启动),
/// 那时 `tar -tf` 会把非 ASCII 条目名转义成 `\ooo`。带上 `LC_ALL/LANG=C.UTF-8` 后实测原样输出中文;
/// 而 `--hdrcharset` 苹果版 bsdtar **不支持**(实测 "Option --hdrcharset=UTF-8 is not supported")。
/// 注意:主路径其实**不走工具**(中央目录直读),这一份是兜底路径的环境保险。
func cloudToolEnvironment() -> [String: String] {
    var env = ProcessInfo.processInfo.environment
    env["LC_ALL"] = "C.UTF-8"
    env["LANG"] = "C.UTF-8"
    return env
}

/// 解析 zip 的**中央目录**(纯字节;不依赖任何工具与 locale)。返回条目名数组。
/// 为什么自己解析:见 `cloudZipEntries` 的注释(H7)。识别点:
///   · EOCD 签名 `PK\x05\x06`(从尾部 64 KiB 里往前找);
///   · 中央目录头 `PK\x01\x02`,取 `nameLen/extraLen/commentLen`,名字按 UTF-8 解码;
///   · Zip64 的 EOCD64 只在"条目数或偏移写满"时才需要 —— 我们的包(≤200 GB、条目数万级)
///     用 32 位字段足够;真遇到写满的形态就返回 nil 交给 bsdtar 兜底(诚实退化,不猜)。
func cloudZipCentralDirectory(_ path: String) -> (names: [String], bytes: Int, recipeSizes: [String: Int64])? {
    guard let fh = FileHandle(forReadingAtPath: path) else { return nil }
    defer { try? fh.close() }
    guard let attrs = try? FileManager.default.attributesOfItem(atPath: path),
          let total = attrs[.size] as? Int, total > 22 else {
        return nil
    }
    // 1) 从尾部最多 64 KiB 里往前找 EOCD("PK\x05\x06")
    let tailLen = min(total, 64 * 1024)
    guard (try? fh.seek(toOffset: UInt64(total - tailLen))) != nil,
          let tailData = try? fh.read(upToCount: tailLen) else { return nil }
    let tail = [UInt8](tailData)
    guard tail.count >= 22 else { return nil }
    var eocd = -1
    var i = tail.count - 22
    while i >= 0 {
        if tail[i] == 0x50, tail[i + 1] == 0x4B, tail[i + 2] == 0x05, tail[i + 3] == 0x06 {
            eocd = i
            break
        }
        i -= 1
    }
    guard eocd >= 0 else { return nil }
    func tu16(_ o: Int) -> Int { Int(tail[o]) | (Int(tail[o + 1]) << 8) }
    func tu32(_ o: Int) -> Int {
        Int(tail[o]) | (Int(tail[o + 1]) << 8) | (Int(tail[o + 2]) << 16) | (Int(tail[o + 3]) << 24)
    }
    let count = tu16(eocd + 10)
    let cdSize = tu32(eocd + 12)
    let cdOffset = tu32(eocd + 16)
    // Zip64(写满 32 位)⇒ 不猜,交给 bsdtar 兜底
    if count == 0xFFFF || cdOffset == 0xFFFF_FFFF { return nil }
    guard cdOffset >= 0, cdOffset < total else { return nil }
    // 2) 逐条读中央目录项("PK\x01\x02")
    guard (try? fh.seek(toOffset: UInt64(cdOffset))) != nil else { return nil }
    var names: [String] = []
    var recipeSizes: [String: Int64] = [:]
    var compressedTotal = 0
    var consumedCD = 0
    for _ in 0..<count {
        guard let hdrData = try? fh.read(upToCount: 46), hdrData.count == 46 else { return nil }
        consumedCD += 46
        let h = [UInt8](hdrData)
        guard h[0] == 0x50, h[1] == 0x4B, h[2] == 0x01, h[3] == 0x02 else { return nil }
        func hu16(_ o: Int) -> Int { Int(h[o]) | (Int(h[o + 1]) << 8) }
        func hu32(_ o: Int) -> Int {
            Int(h[o]) | (Int(h[o + 1]) << 8) | (Int(h[o + 2]) << 16) | (Int(h[o + 3]) << 24)
        }
        let nameLen = hu16(28)
        let extraLen = hu16(30)
        let commentLen = hu16(32)
        compressedTotal += hu32(20)
        guard nameLen > 0, let nameData = try? fh.read(upToCount: nameLen),
              nameData.count == nameLen else { return nil }
        consumedCD += nameLen
        if extraLen + commentLen > 0 {
            guard (try? fh.read(upToCount: extraLen + commentLen)) != nil else { return nil }
            consumedCD += extraLen + commentLen
        }
        // 归档里的原始字节 ⇒ UTF-8 优先;实在不是 UTF-8 才退 ISO-8859-1(不丢条目、不伪造名)
        let name = String(data: nameData, encoding: .utf8)
            ?? String(data: nameData, encoding: .isoLatin1)
        if let n = name, !n.isEmpty {
            names.append(n)
            if cloudIsRecipeEntry(n), hu32(24) != 0xFFFF_FFFF { recipeSizes[n] = Int64(hu32(24)) }
        }
    }
    guard !names.isEmpty else { return nil }
    // ★ 项 2(复验的边界发现):**EOCD 声明的条目数可以小于真实条目数** —— 那时我们只读到
    //   一个子集,隐藏的那个成员会被"静默跳过"(写集合 == 列出集合,所以今天不会越界,
    //   但静默漏读本身就是错的)。两道一致性检查:
    //     ① 走完 `count` 条之后的字节数必须**恰好等于** EOCD 里的中央目录长度 `cdSize`
    //        (少 ⇒ 还有条目没读 ⇒ 拒绝;多 ⇒ 解析跑偏 ⇒ 拒绝);
    //     ② `cdOffset + cdSize` 之后紧跟的必须是 EOCD 签名(结构自洽)。
    //   任一不成立 ⇒ 返回 nil,由调用方**退化到工具路径**;工具路径也失败才 fail-closed
    //   报 `archive_unreadable:`。**绝不静默列子集。**
    if consumedCD != cdSize { return nil }
    let cdEnd = cdOffset + cdSize
    //     ② `cdOffset + cdSize` 必须**正好**落在我定位到的 EOCD 签名上(结构自洽)。
    //        ⚠ 这里曾经写成 `if seek 失败, eocd != cdEnd { }` —— 逗号是"与",而 `seek`
    //        越过 EOF 是**会成功**的,于是这条判据在真实世界里恒不生效:只要伪造者把
    //        `条目数` 与 `cdSize` **一起**改小(两者自洽),① 就拦不住,② 又死了 ⇒
    //        静默列子集。现在改成无条件比对偏移,并**真的读 4 个字节**认签名。
    guard eocd >= 0, total - tailLen + eocd == cdEnd else { return nil }
    if cdEnd >= 0, cdEnd + 4 <= total {
        guard (try? fh.seek(toOffset: UInt64(cdEnd))) != nil,
              let sig = try? fh.read(upToCount: 4), sig.count == 4,
              sig[sig.startIndex] == 0x50, sig[sig.startIndex + 1] == 0x4B,
              sig[sig.startIndex + 2] == 0x05, sig[sig.startIndex + 3] == 0x06
        else { return nil }
    }
    // ★ 重名条目:**选择 fail-closed 拒绝**(而不是"取第一个/最后一个")。
    //   理由:`tar -xOf ./dup` 会把两个同名成员**拼接**成一个文件(实测),那样落盘的文件
    //   既不是第一个也不是第二个,且必然与包内清单的字节数对不上;与其产出损坏内容,
    //   不如按这条链路一贯的口径拒绝(恢复侧会给出 `archive_unreadable:` 的诚实原因)。
    var seenNames = Set<String>()
    for n in names where seenNames.contains(n) { return nil }
    if Set(names).count != names.count { return nil }
    return (names, compressedTotal, recipeSizes)
}

/// **仅自测**:本次进程里真正发出去的**分片 PUT 成功次数**(T2 的判据用它 ——
/// 进度回调次数不是权威,它含开头那次"当前水位"的 upload 回调)。
var gCloudTestSlicePutCount = 0

/// 一片的传输结果。
struct CloudSliceOutcome {
    var ok = false
    var retryable = true
    var cancelled = false
    var quotaExceeded = false
    var unauthorized = false
    var rateLimited = false
    var chunkConflict = false
    var retryAfterSec = 0
    var code = ""
    var error = ""
}

/// **proxy 模式**的一整片:`PUT /backups/{id}/content`(T 域,B11)。
/// 头: `Content-Range: bytes A-B/T` + `X-Chunk-Sha256` + `Content-Type: application/octet-stream`。
func cloudUploadSliceProxy(_ zipPath: String, token: String, id: String, partIndex: Int,
                           _ sliceNo: Int, _ first: Int64, _ len: Int64, _ total: Int64,
                           _ cancel: (() -> Bool)?) -> CloudSliceOutcome {
    var out = CloudSliceOutcome()
    // 分片的 sha256(**先算哈希再发**,头里带的必须与字节一致)
    guard let fh = FileHandle(forReadingAtPath: zipPath) else {
        out.retryable = false
        out.error = L("读分片失败(文件打不开):") + zipPath
        return out
    }
    try? fh.seek(toOffset: UInt64(first))
    let chunk = fh.readData(ofLength: Int(len))
    try? fh.close()
    if Int64(chunk.count) != len {
        out.retryable = false
        out.error = L("读分片失败(读到的字节数与计划不一致)")
        return out
    }
    let chunkSha = SHA256.hash(data: chunk).map { String(format: "%02x", $0) }.joined()
    let e = cloudEndpoints()
    let path = partIndex > 0
        ? "/backups/\(id)/parts/\(partIndex)/content"
        : "/backups/\(id)/content"
    let url = cloudApiURL(e.transfer, path)   // ★ 字节路径一律 T 域
    let r = cloudPutFileSlice(url: url, token: token, file: zipPath, offset: first, length: len,
                              chunkSha: chunkSha, total: total,
                              timeoutSec: kCloudChunkSendTimeoutMs / 1000)
    _ = sliceNo
    if !r.transportOk {
        out.error = r.error
        out.cancelled = (cancel?() == true)
        out.retryable = !out.cancelled
        return out
    }
    if r.status == 200 || r.status == 201 || r.status == 204 {
        out.ok = true
        gCloudTestSlicePutCount += 1   // 仅自测计数(见声明处)
        return out
    }
    let info = cloudParseError(r)
    out.code = info.code
    out.retryAfterSec = r.retryAfterSec
    if r.status == 401 || r.status == 403 {
        out.unauthorized = true
        out.retryable = false
        out.error = cloudHttpErrorText(r)
    } else if r.status == 413 {
        out.quotaExceeded = true
        out.retryable = false
        out.error = cloudTooLargeText(r, partIndex: partIndex, declaredBytes: len)
    } else if r.status == 429 {
        out.rateLimited = true
        out.retryable = true
        out.error = cloudRateLimitText(r.retryAfterSec, waitedMs: 0, gaveUp: false)
    } else if r.status == 409 && info.code == "chunk_conflict" {
        out.chunkConflict = true
        out.retryable = false
        out.error = cloudConflictText(r, partIndex: partIndex)
    } else {
        out.error = cloudHttpErrorText(r)
    }
    return out
}

/// 单份上传(§8-B7..B12 / E5..E12):`POST /backups`(T)初始化 或 复用续传 id →
/// 逐片 `PUT …/content`(每片带 `Content-Range` + `X-Chunk-Sha256`)→ `POST …/complete`(T,sha256+md5)。
/// 续传:先 `GET /backups/{id}`(A 域)读 `uploadedBytes`;**已完成片 = 本地 meta ∪ 服务端水位**。
/// 返回:
///   · `UploadResult.ok`   —— 整份完成
///   · `UploadResult.resumeId`/`mode` 供多分卷路径复用
struct CloudUploadOutcome {
    var ok = false
    var id = ""
    var error = ""
    var uploadedBytes: Int64 = 0
    var mode = "proxy"
    var sliceSize: Int64 = 0
}

func cloudUploadBackupWithDigests(_ zipPath: String, serverName: String, displayName: String,
                                  sha256: String, md5: String,
                                  progress: ((String, Int, String) -> Void)?,
                                  cancel: (() -> Bool)?) -> CloudUploadOutcome {
    var res = CloudUploadOutcome()
    let e = cloudEndpoints()
    guard !e.account.isEmpty, !e.transfer.isEmpty else {
        res.error = L("云存档服务器地址未配置")
        return res
    }
    let token = cloudCurrentToken()
    guard !token.isEmpty else {
        res.error = L("未登录云存档账号")
        return res
    }
    let size = Int64((try? FileManager.default.attributesOfItem(atPath: zipPath))?[.size] as? Int64 ?? 0)
    guard size > 0 else {
        res.error = L("备份文件不存在或者是空的:")
        return res
    }
    var sha = sha256
    var md5Hex = md5
    if sha.isEmpty || md5Hex.isEmpty {
        progress?("hash", 0, "digests")
        let d = cloudFileSha256AndMd5(zipPath)
        if sha.isEmpty { sha = d.sha256 }
        if md5Hex.isEmpty { md5Hex = d.md5 }
        if sha.isEmpty {
            res.error = L("计算校验值失败")
            return res
        }
    }
    // 续传认领:本地 meta 里 path/size/sha 一致的那一条。
    var id = ""
    for cand in cloudListUploadMetaIds() {
        if let m = cloudReadUploadMeta(cand), cloudInt(m, "version") >= 2,
           cloudStr(m, "path") == zipPath || (cloudInt64(m, "sizeBytes") == size && cloudStr(m, "sha256") == sha) {
            id = cand
            break
        }
    }
    var mode = "proxy"
    var sliceSize = kCloudDefaultChunkBytes
    var uploaded: Int64 = 0
    var doneSlices: [Int] = []

    if !id.isEmpty {
        // 服务端的 uploadedBytes / uploadedSlices 是**唯一权威**(本地 meta 只用来认领同一个 id)。
        let g = cloudRequest(method: "GET", path: "/backups/" + id, base: .account, token: token)
        if g.transportOk && g.status == 200,
           let d = g.body.data(using: .utf8),
           let j = try? JSONSerialization.jsonObject(with: d) as? [String: Any] {
            mode = cloudStr(j, "mode").isEmpty ? "proxy" : cloudStr(j, "mode")
            uploaded = cloudInt64(j, "uploadedBytes")
            var sliceErr = ""
            let raw = cloudInt64(j, "sliceSize") > 0 ? cloudInt64(j, "sliceSize") : cloudInt64(j, "chunkSize")
            if !cloudResolveSliceBytes(raw, out: &sliceSize, err: &sliceErr) {
                res.error = sliceErr
                res.uploadedBytes = uploaded
                return res
            }
            doneSlices = cloudIntArray(j, "uploadedSlices")
            if uploaded < 0 || uploaded > size { uploaded = 0; doneSlices = [] }
            res.id = id
            ccgslLogLine("cloud upload resume id=\(id) mode=\(mode) offset=\(uploaded)/\(size)")
        } else {
            // 记录已不在(过期/被删):丢掉本地元数据,重新初始化。
            _ = cloudRemoveUploadMeta(id)
            id = ""
        }
    }
    if id.isEmpty {
        let initBody: [String: Any] = ["server": serverName, "name": displayName,
                                       "sizeBytes": size, "sha256": sha, "md5": md5Hex]
        guard let d = try? JSONSerialization.data(withJSONObject: initBody),
              let s = String(data: d, encoding: .utf8) else {
            res.error = L("请求体构造失败。")
            return res
        }
        // ★ 初始化会在平台侧建对象 ⇒ **T 域**(归属表 #10)
        let p = cloudRequest(method: "POST", path: "/backups", base: .transfer, token: token,
                             jsonBody: s, timeoutSec: 30)
        if !p.transportOk { res.error = L("初始化上传失败:") + p.error; return res }
        if p.status == 413 { res.error = cloudTooLargeText(p, partIndex: 0, declaredBytes: size); return res }
        if p.status != 200 && p.status != 201 { res.error = cloudHttpErrorText(p); return res }
        guard let pd = p.body.data(using: .utf8),
              let j = try? JSONSerialization.jsonObject(with: pd) as? [String: Any] else {
            res.error = L("初始化响应不是 JSON 对象"); return res
        }
        id = cloudStr(j, "id")
        guard cloudSafeId(id) else { res.error = L("服务端返回了非法的备份 id"); return res }
        mode = cloudStr(j, "mode").isEmpty ? "proxy" : cloudStr(j, "mode")
        uploaded = cloudInt64(j, "uploadedBytes")
        var sliceErr = ""
        let raw = cloudInt64(j, "sliceSize") > 0 ? cloudInt64(j, "sliceSize") : cloudInt64(j, "chunkSize")
        if !cloudResolveSliceBytes(raw, out: &sliceSize, err: &sliceErr) {
            res.error = sliceErr
            return res
        }
        doneSlices = cloudIntArray(j, "uploadedSlices")
        if uploaded < 0 || uploaded > size { uploaded = 0; doneSlices = [] }
        res.id = id
        // **v2 meta**(与桌面端 `CCGSLCloudUpload.cpp:1826-1842` 同形)
        var meta: [String: Any] = ["version": 2, "id": id, "path": zipPath, "server": serverName,
                                   "name": displayName, "sizeBytes": size, "sha256": sha,
                                   "md5": md5Hex, "mode": mode, "sliceSize": sliceSize,
                                   "uploadedBytes": uploaded, "doneSlices": doneSlices]
        meta["doneSlices"] = doneSlices
        _ = cloudWriteUploadMeta(id, meta)
    }

    let sliceCount = Int((size + sliceSize - 1) / sliceSize)
    // 本地 meta ∪ 服务端水位
    if let m = cloudReadUploadMeta(id) {
        doneSlices.append(contentsOf: cloudIntArray(m, "doneSlices"))
        doneSlices = Array(Set(doneSlices)).sorted()
    }
    if mode != "direct" {
        // proxy 用字节偏移反推已完成片(**唯一实现** `cloudSlicesFromWatermark`)
        doneSlices = cloudSlicesFromWatermark(uploaded, sliceSize, sliceCount)
    }
    var doneBytes = uploaded
    func report(_ done: Int64, _ phase: String) {
        let pct = size > 0 ? Int(done * 100 / size) : 0
        progress?(phase, pct, "bytes=\(done)/\(size)")
    }
    report(uploaded, "upload")

    for sliceNo in 1...max(1, sliceCount) {
        let first = Int64(sliceNo - 1) * sliceSize
        if first >= size { break }
        let len = min(sliceSize, size - first)
        if doneSlices.contains(sliceNo) {
            doneBytes = max(doneBytes, first + len)
            continue
        }
        if cancel?() == true {
            res.error = L("用户取消")
            res.uploadedBytes = doneBytes
            return res
        }
        var sliceOk = false
        var lastError = ""
        var waitedTotalMs = 0
        for attempt in 0..<kCloudChunkRetries {
            if cancel?() == true {
                res.error = L("用户取消")
                res.uploadedBytes = doneBytes
                return res
            }
            let oc = cloudUploadSliceProxy(zipPath, token: token, id: id, partIndex: 0, sliceNo,
                                           first, len, size, cancel)
            if oc.ok { sliceOk = true; break }
            lastError = oc.error
            if oc.cancelled { res.error = L("用户取消"); res.uploadedBytes = doneBytes; return res }
            if oc.unauthorized { res.error = lastError; res.uploadedBytes = doneBytes; return res }
            if oc.quotaExceeded { res.error = lastError.isEmpty ? "HTTP 413" : lastError
                res.uploadedBytes = doneBytes; return res }
            if oc.chunkConflict { res.error = lastError; res.uploadedBytes = doneBytes; return res }
            if !oc.retryable { break }
            let plan = cloudPlanRetryWait(attemptIndex: attempt, retryAfterSec: oc.retryAfterSec,
                                          jitterSeed: cloudRetryJitterSeed(attempt, sliceNo))
            if plan.giveUp {
                lastError = cloudRateLimitText(oc.retryAfterSec, waitedMs: waitedTotalMs, gaveUp: true)
                break
            }
            if attempt + 1 < kCloudChunkRetries, plan.waitMs > 0 {
                progress?("retry", size > 0 ? Int(doneBytes * 100 / size) : 0,
                          "bytes=\(doneBytes)/\(size) retryAfterSec=\(plan.waitMs / 1000)")
                if !cloudSleepInterruptible(plan.waitMs, cancel: cancel) {
                    res.error = L("用户取消"); res.uploadedBytes = doneBytes; return res
                }
                waitedTotalMs += plan.waitMs
            }
        }
        if !sliceOk {
            res.error = L("第 ") + "\(sliceNo)" + L(" 片上传失败:") + lastError
            res.uploadedBytes = doneBytes
            // **失败保留分片元数据**:下次从服务端水位续传。
            if var m = cloudReadUploadMeta(id) {
                m["uploadedBytes"] = doneBytes
                m["doneSlices"] = doneSlices
                m["mode"] = mode
                m["sliceSize"] = sliceSize
                _ = cloudWriteUploadMeta(id, m)
            }
            return res
        }
        doneSlices.append(sliceNo)
        doneSlices = Array(Set(doneSlices)).sorted()
        doneBytes = max(doneBytes, first + len)
        ccgslLogLine("cloud upload slice no=\(sliceNo) mode=\(mode) bytes=\(len)")
        if var m = cloudReadUploadMeta(id) {
            m["uploadedBytes"] = doneBytes
            m["doneSlices"] = doneSlices
            m["mode"] = mode
            m["sliceSize"] = sliceSize
            _ = cloudWriteUploadMeta(id, m)
        }
        report(doneBytes, "upload")
    }
    if cancel?() == true {
        res.error = L("用户取消")
        res.uploadedBytes = doneBytes
        return res
    }
    // ★ complete(**不声明 sizeBytes**;服务端校验整包 sha256)
    guard let cd = try? JSONSerialization.data(withJSONObject: ["sha256": sha, "md5": md5Hex]),
          let cs = String(data: cd, encoding: .utf8) else {
        res.error = L("请求体构造失败。")
        return res
    }
    let c = cloudRequest(method: "POST", path: "/backups/" + id + "/complete", base: .transfer,
                         token: token, jsonBody: cs, timeoutSec: 30)
    if !c.transportOk {
        res.error = L("收尾失败:") + c.error
        res.uploadedBytes = doneBytes
        return res
    }
    if c.status == 409 {
        res.error = cloudConflictText(c, partIndex: 0)
        res.uploadedBytes = doneBytes
        return res
    }
    if c.status != 200 {
        res.error = cloudHttpErrorText(c)
        res.uploadedBytes = doneBytes
        return res
    }
    if let d = c.body.data(using: .utf8),
       let j = try? JSONSerialization.jsonObject(with: d) as? [String: Any],
       j["ok"] != nil, !cloudBool(j, "ok") {
        res.error = L("服务端报告收尾失败")
        res.uploadedBytes = doneBytes
        return res
    }
    // **成功即删**
    _ = cloudRemoveUploadMeta(id)
    res.ok = true
    res.id = id
    res.mode = mode
    res.sliceSize = sliceSize
    res.uploadedBytes = doneBytes
    progress?("done", 100, "bytes=\(size)/\(size)")
    ccgslLogLine("cloud upload ok id=\(id) mode=\(mode) bytes=\(size)")
    return res
}

// ===========================================================================================
// MARK: - §8-E9 下载(Range 续传 + sha256 校验)
// ===========================================================================================

/// 下载一份备份到 `destZipPath`。
/// **续传点 = `destZipPath + ".partial"` 的已有字节数**(照 `.dlmeta` 语义);
/// 落盘后按 sha256 校验(**期望值取自本地历史;本地没有时取 `GET /backups/{id}`**)。
func cloudDownloadBackup(_ id: String, destZipPath: String,
                         progress: ((String, Int, String) -> Void)?,
                         cancel: (() -> Bool)?, error: inout String) -> Bool {
    error = ""
    guard cloudSafeId(id) else { error = L("非法备份 id"); return false }
    let token = cloudCurrentToken()
    guard !token.isEmpty else { error = L("未登录云存档账号"); return false }
    // 期望值:本地历史优先,其次 detail
    var expectSize: Int64 = 0
    var expectSha = ""
    if let rec = CloudBackupStore.shared.find(id) {
        expectSize = rec.sizeBytes
        expectSha = rec.sha256
    }
    if expectSize <= 0 || expectSha.isEmpty {
        let g = cloudRequest(method: "GET", path: "/backups/" + id, base: .account, token: token)
        if g.transportOk && g.status == 200,
           let d = g.body.data(using: .utf8),
           let j = try? JSONSerialization.jsonObject(with: d) as? [String: Any] {
            if expectSize <= 0 { expectSize = cloudInt64(j, "sizeBytes") }
            if expectSha.isEmpty { expectSha = cloudStr(j, "sha256") }
            if cloudInt(j, "partCount") > 1 || (j["multiPart"] as? NSNumber)?.boolValue == true {
                error = L("这份备份是多分卷的,不能整份下载(服务端会回 409):请逐卷下载。")
                return false
            }
        }
    }
    let partial = destZipPath + ".partial"
    let fm = FileManager.default
    // 续传起点 = 半截文件的既有字节数
    var resumeFrom: Int64 = 0
    if let a = try? fm.attributesOfItem(atPath: partial), let n = a[.size] as? Int64 { resumeFrom = n }
    if expectSize > 0, resumeFrom > expectSize {
        // 半截文件比期望值还大 ⇒ 现场不可信,从头来
        try? fm.removeItem(atPath: partial)
        resumeFrom = 0
    }
    let e = cloudEndpoints()
    let url = cloudApiURL(e.transfer, "/backups/\(id)/content")   // ★ 字节路径 = T 域(B14)
    if cancel?() == true { error = L("用户取消"); return false }
    progress?("download", expectSize > 0 ? Int(resumeFrom * 100 / expectSize) : 0,
              "bytes=\(resumeFrom)/\(expectSize)")
    let r = cloudGetToFile(url: url, token: token, file: partial, resumeFrom: resumeFrom)
    if !r.transportOk {
        error = L("下载失败:") + r.error
        return false
    }
    if r.status == 416 {
        // Range 不可满足(服务端回 `416 range_not_satisfiable` + `Content-Range: bytes */<总长>`)
        let cr = r.contentRange
        error = L("下载续传区间不被服务端接受(416)") + (cr.isEmpty ? "" : (";" + cr))
            + L(";已删除半截文件,请重试。")
        try? fm.removeItem(atPath: partial)
        return false
    }
    if r.status != 200 && r.status != 206 {
        let reply = CloudReply(transportOk: true, status: r.status, body: r.body, error: r.error,
                               retryAfterSec: r.retryAfterSec, path: r.path, base: .transfer,
                               contentRange: r.contentRange, allow: r.allow, bytes: r.bytes)
        error = cloudHttpErrorText(reply)
        return false
    }
    // 落盘核对
    guard let a = try? fm.attributesOfItem(atPath: partial), let got = a[.size] as? Int64 else {
        error = L("下载落盘失败:") + partial
        return false
    }
    if expectSize > 0, got != expectSize {
        error = L("下载的字节数与期望不一致(得到 ") + "\(got)" + L(",期望 ") + "\(expectSize)"
            + L(");半截文件已保留,可重试续传。")
        return false
    }
    progress?("verify", 90, "bytes=\(got)/\(got)")
    if !expectSha.isEmpty {
        let actual = cloudFileSha256Hex(partial)
        if actual.isEmpty {
            error = L("校验失败:读不出下载的文件")
            return false
        }
        if actual != expectSha {
            error = L("下载的备份校验失败(sha256 与本地记录不一致);半截文件已删除,请重试。")
            try? fm.removeItem(atPath: partial)
            return false
        }
    }
    do {
        if fm.fileExists(atPath: destZipPath) { try fm.removeItem(atPath: destZipPath) }
        try fm.moveItem(atPath: partial, toPath: destZipPath)
    } catch let moveError {
        error = L("改名落盘失败:") + moveError.localizedDescription
        return false
    }
    progress?("done", 100, "bytes=\(expectSize)/\(expectSize)")
    return true
}

// ===========================================================================================
// MARK: - §8-E4/E7 多分卷:计划 / planFingerprint / v3 meta / **逐卷驱动**(峰值约束)
// ===========================================================================================

struct CloudPlanEntry {
    var srcRoot = ""
    var rel = ""
    var size: Int64 = 0
    var tree = "server"
}

struct CloudPartPlan {
    var index = 1
    var files: [CloudPlanEntry] = []
    var rawBytes: Int64 = 0
    var plannedZipBytes: Int64 = 0
}

struct CloudBackupPlan {
    var ok = false
    var error = ""
    var totalBytes: Int64 = 0
    var targetPartBytes: Int64 = 0
    var partCount = 0
    var excludedCount: Int64 = 0
    var parts: [CloudPartPlan] = []
    var recipe: Data?
}

/// 规划分卷:按**文件**切(一卷一个自包含 zip),Σ 计划必须精确等于总量、每卷 > 0 且 ≤ partBytes。
func cloudPlanVolumes(serverName: String, serverDir: String, _ sel: CloudBackupSelection,
                      targetPartBytes: Int64, recipe: Data? = nil) -> CloudBackupPlan {
    var plan = CloudBackupPlan()
    let fm = FileManager.default
    var entries: [CloudPlanEntry] = []
    var excluded: Int64 = 0
    let worldDirs = backupSaveDirs(serverDir: serverDir)
    if let en = fm.enumerator(atPath: serverDir) {
        for case let rel as String in en {
            let full = (serverDir as NSString).appendingPathComponent(rel)
            var isDir: ObjCBool = false
            guard fm.fileExists(atPath: full, isDirectory: &isDir), !isDir.boolValue else { continue }
            if !cloudDecideEntry(rel, isDir: false, sel, worldDirs: worldDirs).include {
                excluded += 1
                continue
            }
            let sz = (try? fm.attributesOfItem(atPath: full))?[.size] as? Int64 ?? 0
            entries.append(CloudPlanEntry(srcRoot: serverDir, rel: rel, size: sz, tree: "server"))
        }
    }
    let scRoot = cloudDataPath("serverconfig/" + serverName)
    if let scFiles = try? fm.contentsOfDirectory(atPath: scRoot) {
        for f in scFiles.sorted() {
            let full = (scRoot as NSString).appendingPathComponent(f)
            var isDir: ObjCBool = false
            guard fm.fileExists(atPath: full, isDirectory: &isDir), !isDir.boolValue else { continue }
            let rel = "serverconfig/" + serverName + "/" + f
            if cloudBuiltinExclusionReason(rel, includeRunningData: sel.includeRunningData) != nil { continue }
            let sz = (try? fm.attributesOfItem(atPath: full))?[.size] as? Int64 ?? 0
            entries.append(CloudPlanEntry(srcRoot: scRoot, rel: f, size: sz, tree: "serverconfig"))
        }
    }
    entries.sort { $0.rel < $1.rel }
    if entries.isEmpty {
        plan.error = L("按当前勾选没有任何文件需要备份(请检查勾选项或服务器目录)。")
        return plan
    }
    plan.excludedCount = excluded
    plan.targetPartBytes = max(1, targetPartBytes)
    plan.recipe = recipe
    var current = CloudPartPlan()
    current.rawBytes = Int64(recipe?.count ?? 0)
    for en in entries {
        let projected = current.rawBytes + en.size
        if !current.files.isEmpty, projected > plan.targetPartBytes {
            current.plannedZipBytes = current.rawBytes
            plan.parts.append(current)
            current = CloudPartPlan()
        }
        current.files.append(en)
        current.rawBytes += en.size
    }
    if !current.files.isEmpty {
        current.plannedZipBytes = current.rawBytes
        plan.parts.append(current)
    }
    for (i, _) in plan.parts.enumerated() { plan.parts[i].index = i + 1 }
    plan.partCount = plan.parts.count
    plan.totalBytes = plan.parts.reduce(0) { $0 + $1.rawBytes }
    plan.ok = true
    return plan
}

/// `planFingerprint` = sha256(`serverName\n` + 每卷 `index|` + 每文件 `srcRoot/rel|size;` + `\n`)
/// (**逐字节复现**桌面端 `core/CCGSLCloudParts.cpp:355-372`,v3 meta 靠它认领)。
func cloudPlanFingerprint(serverName: String, _ plan: CloudBackupPlan) -> String {
    var canon = serverName
    canon += "\n"
    for part in plan.parts {
        canon += "\(part.index)|"
        for f in part.files {
            canon += f.srcRoot + "/" + f.rel + "|" + "\(f.size)" + ";"
        }
        canon += "\n"
    }
    if let recipe = plan.recipe { canon += "recipe|" + SHA256Hex(recipe) + "\n" }
    return SHA256.hash(data: Data(canon.utf8)).map { String(format: "%02x", $0) }.joined()
}

/// v3 meta(**唯一写点**;认领键 = planFingerprint)。
func cloudPartsMetaJSON(id: String, serverName: String, name: String,
                        _ plan: CloudBackupPlan,
                        serverId: String = "", source: String = "contract_defaults",
                        excludedCount: Int64 = 0,
                        effective: CloudBackupSelection = CloudBackupSelection()) -> [String: Any] {
    var meta: [String: Any] = [
        "version": plan.recipe == nil ? 3 : 4, "id": id, "server": serverName, "name": name,
        "planFingerprint": cloudPlanFingerprint(serverName: serverName, plan),
        "sizePlanned": plan.totalBytes, "partsPlanned": plan.partCount,
        "excludedCount": plan.excludedCount,
    ]
    var parts: [Any] = []
    for p in plan.parts {
        var pe: [String: Any] = ["index": p.index, "state": "pending",
                                 "sizePlanned": p.plannedZipBytes, "sizeBytes": 0,
                                 "uploadedBytes": 0, "doneSlices": [Int]()]
        var files: [Any] = []
        for f in p.files {
            files.append(["srcRoot": f.srcRoot, "rel": f.rel, "size": f.size, "tree": f.tree])
        }
        pe["files"] = files
        pe["srcRoot"] = p.files.first?.srcRoot ?? ""
        parts.append(pe)
    }
    meta["parts"] = parts
    if let recipe = plan.recipe {
        meta["cloudInitRecipe"] = String(decoding: recipe, as: UTF8.self)
        meta["uploadMode"] = effective.uploadMode.rawValue
    }
    // ★ H3:moto 端把"清单输入"一起写进 v3 meta(`core/CCGSLCloudParts.cpp:402-417` 的
    //   `manifest{}` 块),续传路径凭它**复现同一份清单**。少了它,续传补的卷会写成
    //   `part_count=1 / server_id="" / excluded_count=0` ⇒ 阶段一判 `partInconsistent`
    //   ⇒ 这份备份**永久无法恢复**(只能删掉重传)。
    meta["manifest"] = [
        "serverName": serverName, "serverId": serverId,
        "source": source, "excludedCount": excludedCount,
        "partCount": plan.partCount,
        "sizePlanned": plan.totalBytes,
        "selection": cloudSelectionToJSON(effective),
    ]
    return meta
}

func cloudFindPartsMetaByFingerprint(_ fingerprint: String) -> String {
    if fingerprint.isEmpty { return "" }
    for id in cloudListUploadMetaIds() {
        guard let m = cloudReadUploadMeta(id) else { continue }
        if cloudInt(m, "version") < 3 { continue }
        if cloudStr(m, "planFingerprint") == fingerprint { return id }
    }
    return ""
}

/// 打算一卷(**峰值 = S + 一个卷 zip**):staging 只放本卷的文件 → zip → 立刻可删。
/// 返回 (zip 路径, 该卷字节数, 错误)。staging 由调用方在**上传完立刻清理**(见驱动函数)。
func cloudPackOnePart(_ id: String, _ partIndex: Int, _ part: CloudPartPlan,
                      serverName: String, _ sel: CloudBackupSelection,
                      error: inout String,
                      partCount: Int = 1,
                      manifestSource: String = "contract_defaults",
                      serverId: String = "",
                      excludedCount: Int64 = 0, recipe: Data? = nil) -> (zip: String, count: Int64) {
    error = ""
    let fm = FileManager.default
    let dir = cloudBackupTempDir() + "/part_\(id)_\(partIndex)"
    try? fm.removeItem(atPath: dir)
    let staging = dir + "/payload"
    try? fm.createDirectory(atPath: staging, withIntermediateDirectories: true)
    for f in part.files {
        let src = (f.srcRoot as NSString).appendingPathComponent(f.rel)
        // ★ 每服务器配置在**卷内**也用带前缀的形状(`serverconfig/<源名>/<文件>`):
        //   单一来源 —— 与单卷路径同形,清单里的 path 与 zip 里的条目名逐字一致。
        //   (修复前:清单写 `serverconfig/<名>/…`、条目却是根级 `CCGSLServerConfig.json`
        //    ⇒ 恢复阶段一的"清单 ↔ 条目"核对必然判"对不上",续传后的备份无法恢复。)
        let zipRel = f.tree == "serverconfig"
            ? ("serverconfig/" + serverName + "/" + f.rel) : f.rel
        let dst = (staging as NSString).appendingPathComponent(zipRel)
        if cloudIsCredentialBearingFile(f.rel), !cloudCredentialStripDisabledForTest() {
            var text = (try? String(contentsOfFile: src, encoding: .utf8)) ?? ""
            var notes: [String] = []
            if !text.isEmpty, cloudRedactCredentialsInText(f.rel, &text, &notes) {
                try? fm.createDirectory(atPath: (dst as NSString).deletingLastPathComponent,
                                        withIntermediateDirectories: true)
                try? text.write(toFile: dst, atomically: true, encoding: .utf8)
                continue
            }
            cloudLinkOrCopy(src, dst)
        } else {
            cloudLinkOrCopy(src, dst)
        }
    }
    if partIndex == 1, let recipe, !cloudWriteStagedRecipe(recipe, to: staging) {
        error = L("运行环境清单未能写入首卷。")
        return ("", 0)
    }
    let zipPath = dir + "/part.zip"
    let pr = Process()
    pr.executableURL = URL(fileURLWithPath: "/usr/bin/zip")
    pr.arguments = ["-qr", zipPath, "."]
    pr.currentDirectoryURL = URL(fileURLWithPath: staging)
    pr.standardError = Pipe()
    do { try pr.run() } catch let spawnError {
        _ = spawnError
        error = L("备份失败:系统打包工具没能启动")
        return ("", 0)
    }
    pr.waitUntilExit()
    if pr.terminationStatus != 0 {
        error = L("备份失败(打包退出码 ") + "\(pr.terminationStatus))"
        return ("", 0)
    }
    // 该卷的清单(条目路径 + 字节数 + 树;part_index/part_count 逐卷不同)
    do {
        var ents: [(path: String, size: Int64, tree: String)] = []
        for f in part.files {
            let p = f.tree == "serverconfig" ? ("serverconfig/" + serverName + "/" + f.rel) : f.rel
            let staged = (staging as NSString).appendingPathComponent(p)
            let stagedSize = (try? fm.attributesOfItem(atPath: staged))?[.size] as? Int64 ?? f.size
            ents.append((path: p, size: stagedSize, tree: f.tree))
        }
        if partIndex == 1, let recipe {
            ents.append((path: kCloudRecipeEntryName, size: Int64(recipe.count), tree: "server"))
        }
        let mf = cloudBuildManifestJSON(serverName: serverName, serverId: serverId,
                                        partIndex: partIndex, partCount: partCount,
                                        excludedCount: excludedCount, source: manifestSource,
                                        effective: sel, entries: ents,
                                        explicitPaths: sel.extraIncludes)
        if mf.isEmpty {
            error = L("包内清单构造失败(含敏感形状或序列化失败),已中止")
            return ("", 0)
        }
        var mfErr = ""
        if !cloudAttachManifestToZip(zipPath, manifestJSON: mf, error: &mfErr) {
            error = mfErr
            return ("", 0)
        }
    }
    guard let a = try? FileManager.default.attributesOfItem(atPath: zipPath), let sz = a[.size] as? Int64, sz > 0 else {
        error = L("分卷没有落盘或者是空的")
        return ("", 0)
    }
    // ★ 凭据闸门(**与单卷路径共用同一份实现**;fail-closed:zip 读不开也拒)
    do {
        var hits: [CloudCredentialHit] = []
        var gateErr = ""
        if !cloudAssertNoCredentialsInPackage(zipPath, hits: &hits, error: &gateErr) {
            error = gateErr
            return ("", 0)
        }
    }
    _ = serverName
    _ = sel
    return (zipPath, sz)
}

/// 删除某一卷的临时目录(**打包一卷 → 上传一卷 → 删一卷**的第三拍)。
func cloudDropPartTemp(_ id: String, _ partIndex: Int) {
    let dir = cloudBackupTempDir() + "/part_\(id)_\(partIndex)"
    try? FileManager.default.removeItem(atPath: dir)
}

/// **一卷的字节上传**(初传与续传**共用这一份实现**):从 startFrom 片开始逐片 PUT,带重试与退避。
/// 返回 (是否全部成功, 本卷已传字节, 错误)。片号从 1 起;`startFrom` = 服务端已收到的连续前缀片数。
func cloudUploadPartBytes(id: String, partIndex: Int, zipPath: String, size: Int64,
                          sliceSize: Int64, token: String, startFrom: Int,
                          cancel: (() -> Bool)?,
                          progress: ((Int64) -> Void)?) -> (ok: Bool, uploaded: Int64, error: String) {
    let sliceCount = max(1, Int((size + sliceSize - 1) / sliceSize))
    var uploaded: Int64 = 0
    for sliceNo in 1...sliceCount {
        let first = Int64(sliceNo - 1) * sliceSize
        if first >= size { break }
        let len = min(sliceSize, size - first)
        if sliceNo <= startFrom { uploaded = first + len; continue }
        if cancel?() == true { return (false, uploaded, L("用户取消")) }
        var sliceOk = false
        var sliceErr = ""
        for attempt in 0..<kCloudChunkRetries {
            let oc = cloudUploadSliceProxy(zipPath, token: token, id: id, partIndex: partIndex,
                                           sliceNo, first, len, size, cancel)
            if oc.ok { sliceOk = true; break }
            sliceErr = oc.error
            if oc.cancelled { return (false, uploaded, L("用户取消")) }
            if oc.unauthorized || oc.quotaExceeded || oc.chunkConflict || !oc.retryable { break }
            let pl = cloudPlanRetryWait(attemptIndex: attempt, retryAfterSec: oc.retryAfterSec,
                                        jitterSeed: cloudRetryJitterSeed(attempt, sliceNo))
            if pl.giveUp { sliceErr = cloudRateLimitText(oc.retryAfterSec, waitedMs: 0, gaveUp: true); break }
            if attempt + 1 < kCloudChunkRetries, pl.waitMs > 0,
               !cloudSleepInterruptible(pl.waitMs, cancel: cancel) {
                return (false, uploaded, L("用户取消"))
            }
        }
        if !sliceOk { return (false, uploaded, sliceErr) }
        uploaded = first + len
        progress?(uploaded)
    }
    return (true, uploaded, "")
}

/// 多分卷上传的**逐卷驱动**(§8-E4 的峰值约束 + §8-E7 的 v3 认领)。
/// 返回 (是否全部完成, 错误)。整份收尾由 `completePartsUpload` 做(`POST /backups/{id}/complete`)。
func cloudDrivePartsUpload(serverName: String, displayName: String, serverDir: String,
                           _ sel: CloudBackupSelection, caps: CloudStorageCaps,
                           progress: ((String, Int, String) -> Void)?,
                           cancel: (() -> Bool)?, error: inout String,
                           manifestSource: String = "contract_defaults",
                           serverId: String = "", recipe: Data? = nil) -> Bool {
    error = ""
    let token = cloudCurrentToken()
    guard !token.isEmpty else { error = L("未登录云存档账号"); return false }
    guard caps.ok, caps.partBytes > 0 else {
        error = "storage_caps_unavailable: " + L("无法读取服务端容量能力,已中止")
        return false
    }
    let target = Int64(Double(caps.partBytes) * kCloudPartTargetRatio)
    let plan = cloudPlanVolumes(serverName: serverName, serverDir: serverDir, sel,
                                targetPartBytes: target, recipe: recipe)
    guard plan.ok else { error = plan.error; return false }
    if caps.maxParts > 0, plan.partCount > caps.maxParts {
        error = "parts_too_many: " + L("需要 ") + "\(plan.partCount)" + L(" 卷,超过服务端上限 ")
            + "\(caps.maxParts)" + L(" 卷。")
        return false
    }
    // ① 建立整份会话:POST /backups(**T 域**),body 里有 parts:[{index,sizeBytes}];
    //    **硬约束**:`sizeBytes` 必须精确等于 Σ parts 计划值(不等 ⇒ 内部错误,不发请求)。
    var sum: Int64 = 0
    var partsArr: [Any] = []
    for p in plan.parts {
        sum += p.plannedZipBytes
        partsArr.append(["index": p.index, "sizeBytes": p.plannedZipBytes])
    }
    if sum != plan.totalBytes {
        error = L("内部错误:Σ 分卷计划值 != 总量(已中止,未发任何上传请求)")
        return false
    }
    let initBody: [String: Any] = ["server": serverName, "name": displayName,
                                   "sizeBytes": plan.totalBytes, "parts": partsArr]
    guard let d = try? JSONSerialization.data(withJSONObject: initBody),
          let s = String(data: d, encoding: .utf8) else {
        error = L("请求体构造失败。"); return false
    }
    let p0 = cloudRequest(method: "POST", path: "/backups", base: .transfer, token: token,
                          jsonBody: s, timeoutSec: 30)
    if !p0.transportOk { error = L("初始化上传失败:") + p0.error; return false }
    if p0.status == 413 { error = cloudTooLargeText(p0, partIndex: 0, declaredBytes: plan.totalBytes); return false }
    if p0.status != 200 && p0.status != 201 { error = cloudHttpErrorText(p0); return false }
    guard let pd = p0.body.data(using: .utf8),
          let j = try? JSONSerialization.jsonObject(with: pd) as? [String: Any] else {
        error = L("初始化响应不是 JSON 对象"); return false
    }
    let id = cloudStr(j, "id")
    guard cloudSafeId(id) else { error = L("服务端返回了非法的备份 id"); return false }
    var sliceSize = kCloudDefaultChunkBytes
    var sliceErr = ""
    let rawSlice = cloudInt64(j, "sliceSize") > 0 ? cloudInt64(j, "sliceSize") : cloudInt64(j, "chunkSize")
    if !cloudResolveSliceBytes(rawSlice, out: &sliceSize, err: &sliceErr) {
        error = sliceErr; return false
    }
    var meta = cloudPartsMetaJSON(id: id, serverName: serverName, name: displayName, plan,
                                  serverId: serverId, source: manifestSource,
                                  excludedCount: plan.excludedCount, effective: sel)
    meta["sliceSize"] = sliceSize
    meta["mode"] = cloudStr(j, "mode")
    guard cloudWriteUploadMeta(id, meta) else {
        error = L("本机无法保存续传清单，未上传备份分卷。")
        return false
    }

    // ② 逐卷:**打包一卷 → 上传一卷 → 删一卷**(峰值 = S + 一个卷 zip)
    var doneTotalBefore: Int64 = 0
    var failedPart = 0
    var lastError = ""
    for (idx, part) in plan.parts.enumerated() {
        if cancel?() == true { failedPart = part.index; lastError = L("用户取消"); break }
        var packErr = ""
        let packed = cloudPackOnePart(id, part.index, part, serverName: serverName, sel,
                                      error: &packErr, partCount: plan.partCount,
                                      manifestSource: manifestSource, serverId: serverId,
                                      excludedCount: plan.excludedCount, recipe: plan.recipe)
        if packed.zip.isEmpty {
            failedPart = part.index; lastError = packErr; break
        }
        defer { cloudDropPartTemp(id, part.index) }   // ★ 上传完立刻删(失败路径也删)
        // 该卷 init(声明 sizeBytes/sha256/md5)
        let digests = cloudFileSha256AndMd5(packed.zip)
        let ib: [String: Any] = ["sizeBytes": packed.count, "sha256": digests.sha256,
                                 "md5": digests.md5]
        guard let ibd = try? JSONSerialization.data(withJSONObject: ib),
              let ibs = String(data: ibd, encoding: .utf8) else {
            failedPart = part.index; lastError = L("请求体构造失败。"); break
        }
        let rInit = cloudRequest(method: "POST",
                                 path: "/backups/\(id)/parts/\(part.index)/init",
                                 base: .transfer, token: token, jsonBody: ibs, timeoutSec: 30)
        if !rInit.transportOk { failedPart = part.index; lastError = rInit.error; break }
        if rInit.status == 413 {
            failedPart = part.index
            lastError = cloudTooLargeText(rInit, partIndex: part.index, declaredBytes: packed.count)
            break
        }
        if rInit.status == 409 {
            failedPart = part.index
            lastError = cloudConflictText(rInit, partIndex: part.index)
            break
        }
        if rInit.status != 200 && rInit.status != 201 {
            failedPart = part.index
            lastError = L("第 ") + "\(part.index)" + L(" 卷声明失败:") + cloudHttpErrorText(rInit)
            break
        }
        var reuse = false
        if let rd = rInit.body.data(using: .utf8),
           let rj = try? JSONSerialization.jsonObject(with: rd) as? [String: Any] {
            reuse = cloudBool(rj, "reuse")
        }
        var partUploaded: Int64 = 0
        if !reuse {
            let up = cloudUploadPartBytes(id: id, partIndex: part.index, zipPath: packed.zip,
                                          size: packed.count, sliceSize: sliceSize, token: token,
                                          startFrom: 0, cancel: cancel, progress: { done in
                partUploaded = done
                progress?("upload", plan.totalBytes > 0
                          ? Int((doneTotalBefore + done) * 100 / plan.totalBytes) : 0,
                          "bytes=\(doneTotalBefore + done)/\(plan.totalBytes) part=\(part.index)/\(plan.partCount)")
            })
            if !up.ok {
                failedPart = part.index
                lastError = up.error
                break
            }
            partUploaded = up.uploaded
        }
        // 该卷 complete
        let cBody = ["sha256": digests.sha256, "md5": digests.md5]
        guard let cbd = try? JSONSerialization.data(withJSONObject: cBody),
              let cbs = String(data: cbd, encoding: .utf8) else {
            failedPart = part.index; lastError = L("请求体构造失败。"); break
        }
        let rc = cloudRequest(method: "POST",
                              path: "/backups/\(id)/parts/\(part.index)/complete",
                              base: .transfer, token: token, jsonBody: cbs, timeoutSec: 30)
        if !rc.transportOk { failedPart = part.index; lastError = rc.error; break }
        if rc.status != 200 && rc.status != 204 {
            failedPart = part.index
            lastError = cloudConflictText(rc, partIndex: part.index)
            break
        }
        // v3 meta 记进度(失败路径也保留 ⇒ 下次可续传)
        if var m = cloudReadUploadMeta(id), var ps = m["parts"] as? [Any] {
            if idx < ps.count, var pe = ps[idx] as? [String: Any] {
                pe["state"] = "ready"
                pe["sizeBytes"] = packed.count
                pe["uploadedBytes"] = packed.count
                ps[idx] = pe
            }
            m["parts"] = ps
            _ = cloudWriteUploadMeta(id, m)
        }
        doneTotalBefore += packed.count
        progress?("upload", plan.totalBytes > 0 ? Int(doneTotalBefore * 100 / plan.totalBytes) : 0,
                  "bytes=\(doneTotalBefore)/\(plan.totalBytes) part=\(part.index)/\(plan.partCount)")
    }

    if failedPart != 0 {
        // ⚠ **取消 ≠ 放弃**:用户点「取消」时必须把现场留住(服务端记录 + v3 meta),
        //   否则「继续上传」永远没有可续的东西(H3 的自检第一次跑就撞到这条:
        //   中断后服务端 0 份记录 ⇒ 续传无从谈起)。
        //   只有**真失败**(闸门/冲突/413/校验)才走"整份放弃并删除"(§C-18(b))。
        let userCancelled = (cancel?() == true) || lastError == L("用户取消")
        if userCancelled {
            // 只清**本卷**的临时物(meta 与已完成的卷留着续传用)
            for p in plan.parts { cloudDropPartTemp(id, p.index) }
            error = lastError
            return false
        }
        // ---- 失败即"整份放弃并删除"(§C-18(b)):DELETE 该备份一次 + 清本机临时物 ----
        var delErr = ""
        let deleted = CloudBackupStore.shared.deleteOnServer(id, &delErr)
        _ = deleted
        for p in plan.parts { cloudDropPartTemp(id, p.index) }
        // 本卷的 stage_ 前缀临时物也已由 defer 清掉
        _ = cloudRemoveUploadMeta(id)
        error = lastError
        return false
    }

    // ③ 整份收尾:**不声明 sizeBytes**。桌面端 `completePartsUpload` 走同一条口径
    // (`core/CCGSLCloudUpload.cpp:2592`;整包 sha256 由服务端按各卷装配后自算)。
    let cs = "{}"
    let c = cloudRequest(method: "POST", path: "/backups/\(id)/complete", base: .transfer,
                         token: token, jsonBody: cs, timeoutSec: 60)
    if !c.transportOk { error = L("收尾失败:") + c.error; return false }
    if c.status == 409 { error = cloudConflictText(c, partIndex: 0); return false }
    if c.status != 200 { error = cloudHttpErrorText(c); return false }
    _ = cloudRemoveUploadMeta(id)
    progress?("done", 100, "bytes=\(plan.totalBytes)/\(plan.totalBytes)")
    return true
}

/// 续传入口(UI 可直接调用):按 id 读本地 **v3 meta**(含每卷 files[])与服务端水位,
/// 只重打/重传缺失的卷,然后整份 complete。
/// 裁决 §7-M3:本地没有清单/清单不符 ⇒ `ok=false` 且 error 以 `no_local_plan:` /
/// `bad_local_plan:` 开头(UI 只提供「放弃并删除」,**绝不假装续传**)。
func cloudResumeBackupUpload(_ backupId: String,
                             progress: ((String, Int, String) -> Void)?,
                             cancel: (() -> Bool)?) -> (ok: Bool, error: String, uploadedBytes: Int64,
                                                        partCount: Int, partsReady: Int) {
    guard cloudSafeId(backupId) else {
        return (false, "bad_local_plan: " + L("备份 id 非法。"), 0, 0, 0)
    }
    guard cloudCurrentToken() != "" else {
        return (false, L("请先登录云存档账号,再继续上传。"), 0, 0, 0)
    }
    guard let meta = cloudReadUploadMeta(backupId), cloudInt(meta, "version") >= 3 else {
        return (false, "no_local_plan: " + L("这台设备没有这次上传的分卷清单,无法续传;可放弃并删除后重新备份。"), 0, 0, 0)
    }
    // 与服务端 detail 比对:卷数/指纹必须一致
    let token = cloudCurrentToken()
    let g = cloudRequest(method: "GET", path: "/backups/" + backupId, base: .account, token: token)
    guard g.transportOk, g.status == 200,
          let d = g.body.data(using: .utf8),
          let j = try? JSONSerialization.jsonObject(with: d) as? [String: Any] else {
        return (false, "bad_local_plan: " + L("读不到服务端这次上传的状态,不能假装续传。"), 0, 0, 0)
    }
    let partsPlanned = cloudInt(meta, "partsPlanned")
    let serverPartCount = cloudInt(j, "partCount")
    if partsPlanned > 0, serverPartCount > 0, partsPlanned != serverPartCount {
        return (false, "bad_local_plan: " + L("本机清单的服务端卷数与云端记录不一致,不能假装续传。"),
                0, serverPartCount, cloudInt(j, "partsReady"))
    }
    if cloudStr(j, "sha256") != "" , cloudInt(j, "uploadedBytes") == 0, serverPartCount > 0 {
        // 已上传字节为 0 但服务端已有卷:继续走增补路径(幂等),不算坏
    }
    let parts = (meta["parts"] as? [Any]) ?? []
    var plan = CloudBackupPlan()
    plan.partCount = parts.count
    plan.targetPartBytes = cloudInt64(meta, "sizePlanned")
    var readyIndexes: [Int] = []
    for v in parts {
        guard let pe = v as? [String: Any] else { continue }
        var pp = CloudPartPlan()
        pp.index = cloudInt(pe, "index")
        pp.rawBytes = cloudInt64(pe, "sizePlanned")
        pp.plannedZipBytes = cloudInt64(pe, "sizePlanned")
        for fv in (pe["files"] as? [Any]) ?? [] {
            guard let fo = fv as? [String: Any] else { continue }
            pp.files.append(CloudPlanEntry(srcRoot: cloudStr(fo, "srcRoot"),
                                           rel: cloudStr(fo, "rel"),
                                           size: cloudInt64(fo, "size"),
                                           tree: cloudStr(fo, "tree")))
        }
        plan.parts.append(pp)
        if cloudStr(pe, "state") == "ready" { readyIndexes.append(pp.index) }
    }
    // 服务端水位里已 ready 的卷也算(以服务端为准)
    if let sp = j["parts"] as? [Any] {
        for v in sp {
            guard let o = v as? [String: Any] else { continue }
            if cloudStr(o, "state") == "ready" {
                let idx = cloudInt(o, "index")
                if idx > 0, !readyIndexes.contains(idx) { readyIndexes.append(idx) }
            }
        }
    }
    // ★ H3:重打包必须**逐字节复现同一份清单** ⇒ 清单输入从 v3 meta 的 `manifest{}` 读回来
    //   (与首传完全同一份输入);读不到就**不假装续传**(fail-closed)。
    let mBlock = (meta["manifest"] as? [String: Any]) ?? [:]
    let metaPartCount = cloudInt(mBlock, "partCount") > 0 ? cloudInt(mBlock, "partCount")
                                                          : cloudInt(meta, "partsPlanned")
    let metaServerId = cloudStr(mBlock, "serverId")
    let metaSource = cloudStr(mBlock, "source").isEmpty ? "contract_defaults"
                                                        : cloudStr(mBlock, "source")
    let metaExcluded = cloudInt64(mBlock, "excludedCount")
    var metaSelection = cloudSelectionFromJSON(mBlock["selection"]).sel
    if cloudInt(meta, "version") >= 4 {
        let data = Data(cloudStr(meta, "cloudInitRecipe").utf8)
        guard let frozen = cloudDecodeRecipe(data),
              let mode = CloudUploadMode(rawValue: cloudStr(meta, "uploadMode")),
              frozen.uploadMode == mode.rawValue else {
            return (false, "bad_local_plan: " + L("本机续传清单缺少原来的运行环境信息。"),
                    0, plan.partCount, readyIndexes.count)
        }
        metaSelection.uploadMode = mode
        plan.recipe = data
        guard cloudPlanFingerprint(serverName: cloudStr(meta, "server"), plan)
                == cloudStr(meta, "planFingerprint") else {
            return (false, "bad_local_plan: " + L("本机续传清单的运行环境信息已改变。"),
                    0, plan.partCount, readyIndexes.count)
        }
    }
    if mBlock.isEmpty {
        return (false, "bad_local_plan: " + L("本机清单里没有打包输入(这份 meta 是旧版写的),不能假装续传。"),
                0, plan.partCount, readyIndexes.count)
    }
    // `/parts/{i}/init` 可回 `reuse=true` ⇒ 秒传(跳过字节但仍走 complete,幂等)⇒
    // 这里对每一卷都重发 init,由服务端决定是否秒传 —— 与桌面端同一条路径。
    var doneTotal: Int64 = 0
    for part in plan.parts {
        if cancel?() == true { return (false, L("用户取消"), doneTotal, plan.partCount, readyIndexes.count) }
        let already = readyIndexes.contains(part.index)
        var digests: (sha256: String, md5: String) = ("", "")
        if !already {
            var packErr = ""
            let packed = cloudPackOnePart(backupId, part.index, part,
                                          serverName: cloudStr(meta, "server"),
                                          metaSelection,
                                          error: &packErr,
                                          partCount: metaPartCount,
                                          manifestSource: metaSource,
                                          serverId: metaServerId,
                                          excludedCount: metaExcluded, recipe: plan.recipe)
            if packed.zip.isEmpty {
                return (false, "bad_local_plan: " + packErr, doneTotal, plan.partCount, readyIndexes.count)
            }
            defer { cloudDropPartTemp(backupId, part.index) }
            digests = cloudFileSha256AndMd5(packed.zip)
            let ib: [String: Any] = ["sizeBytes": packed.count, "sha256": digests.sha256, "md5": digests.md5]
            guard let ibd = try? JSONSerialization.data(withJSONObject: ib),
                  let ibs = String(data: ibd, encoding: .utf8) else {
                return (false, L("请求体构造失败。"), doneTotal, plan.partCount, readyIndexes.count)
            }
            let rInit = cloudRequest(method: "POST", path: "/backups/\(backupId)/parts/\(part.index)/init",
                                     base: .transfer, token: token, jsonBody: ibs, timeoutSec: 30)
            if !rInit.transportOk { return (false, rInit.error, doneTotal, plan.partCount, readyIndexes.count) }
            if rInit.status == 413 { return (false, cloudTooLargeText(rInit, partIndex: part.index, declaredBytes: packed.count), doneTotal, plan.partCount, readyIndexes.count) }
            if rInit.status == 409 { return (false, cloudConflictText(rInit, partIndex: part.index), doneTotal, plan.partCount, readyIndexes.count) }
            if rInit.status != 200 && rInit.status != 201 {
                return (false, cloudHttpErrorText(rInit), doneTotal, plan.partCount, readyIndexes.count)
            }
            // ★ 续传**必须真的把缺的字节传上去**(审计 H3:旧实现只 re-init 不发字节 ⇒
            //   整份 complete 会以 `parts_incomplete: 第 2、3 卷` 失败)。
            //   服务端该卷已收到的连续前缀片数 = 该卷 uploadedBytes / sliceSize。
            var reuse = false
            var partAlready: Int64 = 0
            if let rd = rInit.body.data(using: .utf8),
               let rj = try? JSONSerialization.jsonObject(with: rd) as? [String: Any] {
                reuse = cloudBool(rj, "reuse")
                partAlready = cloudInt64(rj, "uploadedBytes")
            }
            if !reuse {
                let sliceSizeResume = cloudInt64(meta, "sliceSize") > 0 ? cloudInt64(meta, "sliceSize")
                                                                       : kCloudDefaultChunkBytes
                let startFrom = sliceSizeResume > 0 ? Int(partAlready / sliceSizeResume) : 0
                let up = cloudUploadPartBytes(id: backupId, partIndex: part.index, zipPath: packed.zip,
                                              size: packed.count, sliceSize: sliceSizeResume,
                                              token: token, startFrom: startFrom, cancel: cancel,
                                              progress: nil)
                if !up.ok {
                    return (false, up.error, doneTotal, plan.partCount, readyIndexes.count)
                }
            }
            // ★ 该卷收尾(`parts/{i}/complete`)—— 审计 H3 的第二个缺口:旧实现只 re-init、
            //   连字节都没传,更别提卷收尾;只补字节不 complete 同样会在整份 complete 时
            //   以 `parts_incomplete` 失败。
            let cBodyR: [String: Any] = ["sha256": digests.sha256, "md5": digests.md5]
            guard let cbdR = try? JSONSerialization.data(withJSONObject: cBodyR),
                  let cbsR = String(data: cbdR, encoding: .utf8) else {
                return (false, L("请求体构造失败。"), doneTotal, plan.partCount, readyIndexes.count)
            }
            let rc = cloudRequest(method: "POST",
                                  path: "/backups/\(backupId)/parts/\(part.index)/complete",
                                  base: .transfer, token: token, jsonBody: cbsR, timeoutSec: 30)
            if !rc.transportOk {
                return (false, rc.error, doneTotal, plan.partCount, readyIndexes.count)
            }
            if rc.status != 200 && rc.status != 204 {
                return (false, cloudConflictText(rc, partIndex: part.index), doneTotal,
                        plan.partCount, readyIndexes.count)
            }
            if var m = cloudReadUploadMeta(backupId), var ps = m["parts"] as? [Any],
               part.index - 1 < ps.count, var pe = ps[part.index - 1] as? [String: Any] {
                pe["state"] = "ready"
                pe["sizeBytes"] = packed.count
                pe["uploadedBytes"] = packed.count
                ps[part.index - 1] = pe
                m["parts"] = ps
                _ = cloudWriteUploadMeta(backupId, m)
            }
            readyIndexes.append(part.index)
        }
        doneTotal += part.plannedZipBytes
        progress?("upload", plan.totalBytes > 0 ? Int(doneTotal * 100 / max(1, plan.totalBytes)) : 0,
                  "bytes=\(doneTotal)/\(plan.totalBytes) part=\(part.index)/\(plan.partCount)")
    }
    let c = cloudRequest(method: "POST", path: "/backups/\(backupId)/complete", base: .transfer,
                         token: token, jsonBody: "{}", timeoutSec: 60)
    if !c.transportOk { return (false, L("收尾失败:") + c.error, doneTotal, plan.partCount, readyIndexes.count) }
    if c.status == 409 { return (false, cloudConflictText(c, partIndex: 0), doneTotal, plan.partCount, readyIndexes.count) }
    if c.status != 200 { return (false, cloudHttpErrorText(c), doneTotal, plan.partCount, readyIndexes.count) }
    _ = cloudRemoveUploadMeta(backupId)
    return (true, "", doneTotal, plan.partCount, readyIndexes.count)
}

/// v3 meta 里的勾选快照(没有就按配置)。
private func cloudBackupSelectionFromSnapshot(_ meta: [String: Any]) -> CloudBackupSelection {
    guard let sw = meta["switches"] as? [String: Any] else { return cloudSelectionFromConfig() }
    var s = CloudBackupSelection()
    s.includeWorlds = cloudBool(sw, "includeWorlds")
    s.includeMods = cloudBool(sw, "includeMods")
    s.includePlugins = cloudBool(sw, "includePlugins")
    s.includeConfig = cloudBool(sw, "includeConfig")
    s.includeLibraries = cloudBool(sw, "includeLibraries")
    s.includeVersions = cloudBool(sw, "includeVersions")
    s.includeCoreJar = cloudBool(sw, "includeCoreJar")
    s.includeRunningData = cloudBool(sw, "includeRunningData")
    return s
}

// ===========================================================================================
// MARK: - 全流程(单份 / 多分卷自动分派)+ 临时目录纪律
// ===========================================================================================

/// 临时目录清理(D7):**结束后必删(失败路径也删)**。
/// 只清本进程能确认的几种前缀(`stage_` / `part_` / `session_`),不认识的名字留着不碰。
func cloudSweepOwnTempDirs() {
    let fm = FileManager.default
    let root = cloudBackupTempDir()
    guard let names = try? fm.contentsOfDirectory(atPath: root) else { return }
    for n in names where n.hasPrefix("stage_") || n.hasPrefix("part_")
        || n.hasPrefix("session_") || n.hasPrefix("zip_") {
        try? fm.removeItem(atPath: (root as NSString).appendingPathComponent(n))
    }
}

struct CloudRunBackupResult {
    var ok = false
    var error = ""
    var id = ""
    var uploadedBytes: Int64 = 0
    var record: CloudBackupRecord?
    var multiPart = false
}

/// 全流程:预检(fail-closed)→ 单份打包上传 或 多分卷逐卷上传 → 历史落盘 → **清临时目录**。
func cloudRunBackup(serverName: String, displayName: String,
                    progress: ((String, Int, String) -> Void)?,
                    cancel: (() -> Bool)?,
                    selection: CloudBackupSelection? = nil,
                    recordEnvironment: Bool = false) -> CloudRunBackupResult {
    var res = CloudRunBackupResult()
    // ★ 项 3(复验的文档/实现不一致):**名字变成路径分量之前必须过闸** —— 这里同样挡一次。
    //   手动备份/概览页/调度器都会走到这里;名字虽然来自本地列表,但"这一类只在一处挡"
    //   在重构后很容易漏(H7b 就是这么来的)。
    let nameErr = cloudValidateServerName(serverName)
    if !nameErr.isEmpty {
        res.error = L("服务器名不合法: ") + nameErr
        return res
    }
    // ★ 选择来源(§B8.6 的权威排序,只有一份实现):
    //   卡片上那份(每服务器 backup_content)是权威;调用方显式传进来的优先;
    //   都没有才用全局配置的 8 开关。
    let resolved = cloudResolveSelectionForServerDetailed(
        serverName,
        worldDirs: cloudWorldDirsForServer(cloudServerDirPath(serverName)),
        coreJarName: cloudServerCoreJarName(serverName))
    let sel = selection ?? resolved.sel
    let manifestSource = selection == nil ? resolved.source : "caller"
    let serverId = cloudLocalServerIds()[serverName] ?? ""
    // 一次性迁移(§C-6):旧全局 auto.sel ⇒ 该服务器的 backup_content(只改那一项)
    if selection == nil, resolved.needsPersist, resolved.allowWriteBack {
        if !cloudPersistBackupContentForServer(serverName, resolved.content) {
            ccgslLogLine("cloud: backup_content migration write skipped (no-op or failed)")
        }
    }
    let serverDir = cloudServerDirPath(serverName)
    if serverDir.isEmpty || !FileManager.default.fileExists(atPath: serverDir) {
        res.error = L("找不到这台服务器的目录,无法备份。")
        return res
    }
    defer { cloudSweepOwnTempDirs() }   // ★ 失败路径也清
    // 登录态(§S4):**未登录 / 已过期**都在发请求之前挡住,并给出如实的原因
    // (过期与"真的没有备份"在服务端字段上长一样 ⇒ 只能靠本地到期时间先说清)。
    switch cloudAuthState() {
    case .notLoggedIn:
        res.error = L("未登录或登录已失效,请先登录云存档账号。")
        return res
    case .expired:
        res.error = L("登录已过期,请重新登录云存档账号。")
        return res
    case .ready:
        break
    }
    let recipe = (recordEnvironment || sel.uploadMode != .custom)
        ? cloudCaptureBackupRecipe(serverName: serverName, serverDir: serverDir, mode: sel.uploadMode)
        : nil
    if sel.uploadMode == .smart, recipe.flatMap(cloudDecodeRecipe)?.captureUsable != true {
        res.error = L("无法确认原核心版本和 Java 环境，请使用全量或自定义备份。")
        return res
    }
    // 服务端能力(fail-closed:拿不到 ⇒ 一个上传请求都不发)
    let caps = cloudFetchStorageCaps()
    let quota = cloudRefreshQuota()
    let pre = cloudPrecheckBackup(serverDir: serverDir, sel, caps: caps,
                                  quotaBytes: quota.ok ? quota.quotaBytes : 0,
                                  usedBytes: quota.ok ? quota.usedBytes : 0,
                                  recipeBytes: recipe?.count ?? 0)
    if !pre.ok {
        res.error = pre.error
        return res
    }
    progress?("pack", 0, "collect")
    if pre.partCount > 1 {
        // ---- 多分卷(E4:逐卷驱动,峰值 = S + 一个卷 zip)----
        res.multiPart = true
        var err = ""
        let ok = cloudDrivePartsUpload(serverName: serverName, displayName: displayName,
                                       serverDir: serverDir, sel, caps: caps,
                                       progress: progress, cancel: cancel, error: &err,
                                       manifestSource: manifestSource, serverId: serverId,
                                       recipe: recipe)
        if !ok { res.error = err; return res }
        // 历史:从服务端列表回读那一条(runBackup 成功后落本地缓存)
        var listErr = ""
        _ = CloudBackupStore.shared.refreshFromServer(&listErr)
        res.ok = true
        return res
    }
    // ---- 单份 ----
    let pkg = cloudPreparePackage(serverName: serverName, serverDir: serverDir, sel: sel,
                                  progress: progress, bypassFilter: false,
                                  maxBytes: caps.maxFileBytes,
                                  manifestSource: manifestSource, serverId: serverId,
                                  recipe: recipe)
    if !pkg.ok {
        res.error = pkg.error
        return res
    }
    if !pkg.redactNotes.isEmpty {
        ccgslLogLine("cloud: redacted \(pkg.redactedCount) credential entries")
    }
    let up = cloudUploadBackupWithDigests(pkg.zipPath, serverName: serverName,
                                          displayName: displayName, sha256: pkg.sha256,
                                          md5: pkg.md5, progress: progress, cancel: cancel)
    // 上传结束(无论成败)⇒ 立刻删掉这次打包的 zip 目录(峰值 = S + 一个 zip)
    try? FileManager.default.removeItem(atPath: (pkg.zipPath as NSString).deletingLastPathComponent)
    if !up.ok {
        res.error = up.error
        return res
    }
    res.ok = true
    res.id = up.id
    res.uploadedBytes = up.uploadedBytes
    // 本地历史落一条 ready(服务端列表刷新是权威,这里先落本地的即时可见)
    var rec = CloudBackupRecord()
    rec.id = up.id
    rec.name = displayName
    rec.server = serverName
    rec.state = "ready"
    rec.createdAt = ISO8601DateFormatter().string(from: Date())
    rec.sizeBytes = pkg.sizeBytes
    rec.sha256 = pkg.sha256
    rec.partCount = 1
    rec.partsReady = 1
    _ = CloudBackupStore.shared.upsertLocal(rec)
    res.record = rec
    // 服务端列表刷新(可能的权威字段:createdAt/state)
    var listErr = ""
    _ = CloudBackupStore.shared.refreshFromServer(&listErr)
    return res
}

/// 备份完成后的滚动删除(§E23 第 4 条):**只删服务端成功删掉的那些本地记录**。
func cloudPruneOldBackups(server: String, keepCount: Int) -> Int {
    if keepCount <= 0 { return 0 }
    let all = CloudBackupStore.shared.listByServer(server)
    if all.count <= keepCount { return 0 }
    var removed = 0
    for rec in all.dropFirst(keepCount) {   // list() 是新→旧
        var err = ""
        if CloudBackupStore.shared.deleteOnServer(rec.id, &err) { removed += 1 }
    }
    return removed
}
