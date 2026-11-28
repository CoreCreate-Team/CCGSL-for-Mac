//
//  App/CloudSave.swift
//  CCGSL(macOS)· 云存档(Cloud Save)本地实现
//
//  账户和传输请求使用各自的服务端域名。上传前检查凭据泄漏，
//  无法读取的归档也拒绝上传。分卷打包每次只保留一个临时 ZIP。
//

import Foundation
import CryptoKit

// ===========================================================================================
// MARK: - §8-A 配置(桌面端 core/CCGSLCloudConfig.h + core/CCGSLConfigDefaults.cpp:104-143)
// ===========================================================================================

/// 部署级常量(**只在这里出现一次**,与桌面端 `core/CCGSLCloudConfig.h:49-50` 同字面量)。
/// 官方域名属"部署级常量"(与 `CCGSLLocalAgent.h` 的 `kOfficialAiBaseUrl` 同构)⇒ 不受
/// "源码里不出现第三方地址/Key"那条铁律约束;`appKey` 仍遵守铁律:**没有兜底,空 = 无**。
let kCloudAccountBaseUrlOfficial = "https://account.coreyun.net"
let kCloudTransferBaseUrlOfficial = "https://saves.coreyun.net"
/// 三方(站点 / 服务端绑定的授权码 / 客户端)共用的身份常量,与桌面端
/// `core/CCGSLCloudConfig.h:38` 的 `kCloudClientIdDefault` 逐字节同值。
let kCloudClientIdDefault = "ccgsl-desktop"

/// 地址形状不可信时写进日志的固定占位符(桌面端 `CCGSLCloudConfig.h:86`)。
let kCloudAddressRedactedForLog = "<无法解析的地址>"

/// **仅自测**:进程内把 account / transfer 域指向本地 mock 的唯一通道
/// (桌面端 `CCGSLCloudConfig.h:102-106` 的 `setTestEndpointOverride` 同口径)。
/// 生产路径**永不设置** ⇒ 两者恒 nil。
var gCloudTestAccountBase: String? = nil
var gCloudTestTransferBase: String? = nil

struct CloudEndpoints {
    var account = ""
    var transfer = ""
    var clientId = kCloudClientIdDefault
    var appKey = ""
}

/// 取值链:`Cloud.baseUrl`(运行期覆盖,只给联调/自检)→ 官方常量。
/// ⚠ 空 **不表示"未配置"**,而是"用官方默认" ⇒ `configured()` 恒真(A2)。
func cloudAccountBaseEffective() -> String {
    if let t = gCloudTestAccountBase, !t.isEmpty { return cloudTrimSlashes(t) }
    let v = cfgString("Cloud", "baseUrl", "").trimmingCharacters(in: .whitespacesAndNewlines)
    return v.isEmpty ? kCloudAccountBaseUrlOfficial : cloudTrimSlashes(v)
}

/// `transferBaseUrl` 的兜底链(**一次做完**,A3):运行期 → 自测覆盖 → 官方传输域常量
/// →(只有该常量本身为空才)回退 account 域。
func cloudTransferBaseEffective() -> String {
    if let t = gCloudTestTransferBase, !t.isEmpty { return cloudTrimSlashes(t) }
    let v = cfgString("Cloud", "transferBaseUrl", "").trimmingCharacters(in: .whitespacesAndNewlines)
    if !v.isEmpty { return cloudTrimSlashes(v) }
    if !kCloudTransferBaseUrlOfficial.isEmpty { return kCloudTransferBaseUrlOfficial }
    return cloudAccountBaseEffective()
}

func cloudEndpoints() -> CloudEndpoints {
    var e = CloudEndpoints()
    e.account = cloudAccountBaseEffective()
    e.transfer = cloudTransferBaseEffective()
    // clientId 空 ⇒ 回退默认,**绝不留空**(空值必然 invalid_grant 且会把短信白花掉,A4)。
    let cid = cfgString("Cloud", "clientId", "").trimmingCharacters(in: .whitespacesAndNewlines)
    e.clientId = cid.isEmpty ? kCloudClientIdDefault : cid
    e.appKey = cfgString("Cloud", "appKey", "")
    return e
}

/// `baseUrl` 非空。装上官方兜底之后**恒为真**(保留它:调用点的闸门语义没变,A2)。
func cloudConfigured() -> Bool { !cloudAccountBaseEffective().isEmpty }

func cloudTrimSlashes(_ s: String) -> String {
    var b = s.trimmingCharacters(in: .whitespacesAndNewlines)
    while b.hasSuffix("/") { b.removeLast() }
    return b
}

/// 日志脱敏(A6,纯函数,无 IO、不抛):把一条地址裁成 host。
/// 用户手填地址的实测形状可以是 `https://user:pass@host:8443/path?token=…#frag`
/// ⇒ 原样写日志等于把 userinfo / 查询串抄进日志。六步见桌面端 `CCGSLCloudConfig.h:88-100`。
func cloudAddressHostForLog(_ address: String) -> String {
    var s = address
    // 1) 丢 scheme
    if let r = s.range(of: "://") { s = String(s[r.upperBound...]) }
    // 2) 丢 userinfo(**按最后一个 '@' 切** —— 密码里可能含 '@')
    if let at = s.range(of: "@", options: .backwards) { s = String(s[at.upperBound...]) }
    // 3) 丢 path / query / fragment
    for ch in ["/", "?", "#"] {
        if let r = s.range(of: ch) { s = String(s[s.startIndex..<r.lowerBound]) }
    }
    // 4) 丢端口(IPv6 字面量 `[::1]:8080` ⇒ 留 `[::1]`;裸 IPv6 无端口可切 ⇒ 原样)
    if s.hasPrefix("[") {
        if let close = s.firstIndex(of: "]") {
            s = String(s[s.startIndex...close])
        }
    } else if s.filter({ $0 == ":" }).count == 1, let colon = s.firstIndex(of: ":") {
        s = String(s[s.startIndex..<colon])
    }
    // 5) 白名单校验(只允许字母/数字/'.'/'-'/'_'/':'/'['/']')
    let allowed = CharacterSet(charactersIn: "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789.-_:[]")
    if s.unicodeScalars.contains(where: { !allowed.contains($0) }) { return kCloudAddressRedactedForLog }
    // 6) 裁完为空 ⇒ 占位符
    return s.isEmpty ? kCloudAddressRedactedForLog : s
}

/// 存量地址一次性迁移(A5):非空且非官方域 ⇒ 改写为官方域并落盘。
/// 空值不动、幂等、**尽力而为**(失败只记日志、不影响启动)。返回是否真的改写过。
func cloudMigrateLegacyAddresses() -> Bool {
    var changed = false
    let cur = cfgString("Cloud", "baseUrl", "").trimmingCharacters(in: .whitespacesAndNewlines)
    if !cur.isEmpty, cloudTrimSlashes(cur) != kCloudAccountBaseUrlOfficial {
        ccgslLogLine("cloud: migrate legacy baseUrl host=" + cloudAddressHostForLog(cur))
        cfgSet("Cloud", "baseUrl", kCloudAccountBaseUrlOfficial)
        changed = true
    }
    let curT = cfgString("Cloud", "transferBaseUrl", "")
        .trimmingCharacters(in: .whitespacesAndNewlines)
    if !curT.isEmpty, cloudTrimSlashes(curT) != kCloudTransferBaseUrlOfficial {
        ccgslLogLine("cloud: migrate legacy transferBaseUrl host=" + cloudAddressHostForLog(curT))
        cfgSet("Cloud", "transferBaseUrl", kCloudTransferBaseUrlOfficial)
        changed = true
    }
    return changed
}

enum CloudUploadMode: String, CaseIterable, Identifiable {
    case smart, full, custom

    var id: Self { self }
}

/// 备份内容开关和本次手动上传采用的模式。
struct CloudBackupSelection {
    var uploadMode: CloudUploadMode = .custom
    var includeWorlds = true
    var includeMods = true
    var includePlugins = true
    var includeConfig = true
    var includeLibraries = false
    var includeVersions = false
    var includeCoreJar = false
    var includeRunningData = false
    /// 用户自定义的相对路径清单(SPEC 11:188):命中"该条目本身或它的后代",不做通配符。
    var extraIncludes: [String] = []
    var extraExcludes: [String] = []
}

/// 从 `Cloud` 配置组读勾选(**默认值 = 契约默认值**,与 §5.4 表逐格一致)。
func cloudSelectionFromConfig() -> CloudBackupSelection {
    var s = CloudBackupSelection()
    s.includeWorlds = cfgBool("Cloud", "includeWorlds", true)
    s.includeMods = cfgBool("Cloud", "includeMods", true)
    s.includePlugins = cfgBool("Cloud", "includePlugins", true)
    s.includeConfig = cfgBool("Cloud", "includeConfig", true)
    s.includeLibraries = cfgBool("Cloud", "includeLibraries", false)
    s.includeVersions = cfgBool("Cloud", "includeVersions", false)
    s.includeCoreJar = cfgBool("Cloud", "includeCoreJar", false)
    s.includeRunningData = cfgBool("Cloud", "includeRunningData", false)
    s.extraIncludes = cloudJsonStringArray(cfgString("Cloud", "extraIncludes", "[]"))
    s.extraExcludes = cloudJsonStringArray(cfgString("Cloud", "extraExcludes", "[]"))
    return s
}

/// JSON 数组字符串 ⇒ 字符串数组(失败 ⇒ 空数组,不抛)。
func cloudJsonStringArray(_ s: String) -> [String] {
    guard let d = s.data(using: .utf8),
          let a = try? JSONSerialization.jsonObject(with: d) as? [String] else { return [] }
    return a
}

/// 调度器配置(桌面端 `core/CCGSLCloudScheduler.h:36-43` 的 `AutoBackupConfig`)。
struct CloudAutoBackupConfig {
    var enabled = false
    var dailyAt = "04:00"
    var intervalMinutes = 0
    var keepCount = 7
    var servers: [String] = []
}

func cloudAutoConfigFromSettings() -> CloudAutoBackupConfig {
    var c = CloudAutoBackupConfig()
    c.enabled = cfgBool("Cloud", "autoBackupEnabled", false)
    let at = cfgString("Cloud", "dailyAt", "04:00")
    c.dailyAt = cloudValidDailyAt(at) ? at : "04:00"
    c.intervalMinutes = cfgInt("Cloud", "intervalMinutes", 0)
    c.keepCount = cfgInt("Cloud", "keepCount", 7)
    c.servers = cloudJsonStringArray(cfgString("Cloud", "servers", "[]"))
    return c
}

/// `HH:MM`(00:00..23:59)形状校验(桌面端 §5.5:`每日时间要写成 HH:MM(例如 04:00)`）。
func cloudValidDailyAt(_ s: String) -> Bool {
    let parts = s.split(separator: ":", omittingEmptySubsequences: false)
    guard parts.count == 2, parts[0].count == 2, parts[1].count == 2,
          let h = Int(parts[0]), let m = Int(parts[1]), h >= 0, h <= 23, m >= 0, m <= 59 else {
        return false
    }
    return true
}

// ===========================================================================================
// MARK: - §8-B 协议(基址归属 / 路径 / 头 / 错误码表)
// ===========================================================================================

/// 两个基址的**归属**:由调用点显式声明,不用任何 URL 形态启发式(B2)。
enum CloudBase {
    case account
    case transfer
}

/// 路径拼接:`base + "/api/v1" + path`(B1;API 版本硬编码)。
func cloudApiURL(_ base: String, _ path: String) -> String { base + "/api/v1" + path }

/// ⚠ **最容易写错的一条**(B4):`/health` 在 `base` 根上,**不是** `/api/v1/health`。
/// 写成 apiURL 会得到 `/api/v1/health` —— 实测无 token 401、带 token 404,能力探测必然失败。
func cloudHealthURL(_ base: String) -> String { base + "/health" }

/// 已知路径前缀表(桌面端 `CCGSLAuthClient.cpp` 的 `kKnownCloudPathPrefixes`,B17)。
/// 用途只有一个:对**已知路径**拿到 404 时说"配置错误",而不是"接口不存在"
/// (跨域 404 与路径不存在 404 在响应上不可区分:同包络、同 code、同 message)。
let kCloudKnownPathPrefixes: [String] = [
    "/api/v1/auth/token", "/api/v1/auth/refresh", "/api/v1/auth/logout",
    "/api/v1/me", "/api/v1/health/detail",
    "/api/v1/backups",
    "/health",
]

/// 去掉 scheme + authority 与 query/fragment,只留路径(B17)。
/// ⚠ **必须先剥 scheme+authority**:上传/下载层传进来的是完整 URL,不剥则已知路径判定恒为假
/// ⇒ 那条"配置错误"分支永远不可达(账号层传相对路径,所以只有上传层会踩)。
func cloudPathWithoutQuery(_ pathOrFullURL: String) -> String {
    var s = pathOrFullURL
    if let r = s.range(of: "://") {
        s = String(s[r.upperBound...])
        // authority 之后的第一处 '/' 才是路径起点;没有 '/' ⇒ 整个是 authority
        if let slash = s.firstIndex(of: "/") {
            s = String(s[slash...])
        } else {
            return "/"
        }
    }
    for ch in ["?", "#"] {
        if let r = s.range(of: ch) { s = String(s[s.startIndex..<r.lowerBound]) }
    }
    if s.isEmpty { return "/" }
    if !s.hasPrefix("/") { s = "/" + s }
    return s
}

func cloudIsKnownPath(_ pathNoQuery: String) -> Bool {
    for p in kCloudKnownPathPrefixes where pathNoQuery == p || pathNoQuery.hasPrefix(p + "/") {
        return true
    }
    return false
}

/// 已知路径上的 404 = **配置错误**(不是"接口不存在")。
func cloudNotFoundText(_ pathNoQuery: String, _ base: CloudBase) -> String {
    let who = (base == .account) ? "账号基址(account 域)" : "传输基址(transfer 域)"
    return L("配置错误:") + pathNoQuery + L("不在当前")
        + who + L("对应的域名上;请检查云存档的服务器地址设置(或让服务端把这条路径接上)。")
}

/// 一次请求的结果(B18;`status == 0` = 没拿到响应:超时/连不上/URL 非法)。
struct CloudReply {
    var transportOk = false
    var status = 0
    var body = ""
    var error = ""
    var retryAfterSec = 0
    var path = ""            // 去 query 的路径(404 归属判定用)
    var base: CloudBase = .account
    var contentRange = ""    // 仅下载/分片端点有值
    var allow = ""           // 405 的 Allow
    var bytes: Int64 = 0     // 落盘/上传的字节数
}

/// 服务端错误包络 `{"error":{"code":…,"message":…}}`(+ 各类 Details 键,有则用、无则 0)。
struct CloudErrorInfo {
    var code = ""
    var message = ""
    var freeBytes: Int64 = 0
    var requiredBytes: Int64 = 0
    var sizeBytes: Int64 = 0
    var partBytes: Int64 = 0
    var declaredBytes: Int64 = 0
    var actualBytes: Int64 = 0
    var maxParts = 0
    var usedBytes: Int64 = 0
    var reservedBytes: Int64 = 0
    var quotaBytes: Int64 = 0
    var maxBackupBytes: Int64 = 0
    var remedy = ""
    var partIndex = 0
    var requestedBytes: Int64 = 0
    var uploadedBytes: Int64 = 0
    var unfinishedParts: [Int] = []
}

func cloudParseError(_ r: CloudReply) -> CloudErrorInfo {
    var info = CloudErrorInfo()
    guard let d = r.body.data(using: .utf8),
          let root = try? JSONSerialization.jsonObject(with: d) as? [String: Any] else { return info }
    var e: [String: Any]? = nil
    if let nested = root["error"] as? [String: Any] {
        e = nested
    } else if root["code"] != nil || root["freeBytes"] != nil {
        e = root // 兼容"平铺在顶层"的形态
    }
    guard let x = e else { return info }
    info.code = cloudStr(x, "code")
    info.message = cloudStr(x, "message")
    info.freeBytes = cloudInt64(x, "freeBytes")
    info.requiredBytes = cloudInt64(x, "requiredBytes")
    info.sizeBytes = cloudInt64(x, "sizeBytes")
    info.partBytes = cloudInt64(x, "partBytes")
    info.declaredBytes = cloudInt64(x, "declaredBytes")
    info.actualBytes = cloudInt64(x, "actualBytes")
    info.maxParts = cloudInt(x, "maxParts")
    info.usedBytes = cloudInt64(x, "usedBytes")
    info.reservedBytes = cloudInt64(x, "reservedBytes")
    info.quotaBytes = cloudInt64(x, "quotaBytes")
    info.maxBackupBytes = cloudInt64(x, "maxBackupBytes")
    info.remedy = cloudStr(x, "remedy")
    info.partIndex = cloudInt(x, "partIndex")
    info.requestedBytes = cloudInt64(x, "requestedBytes")
    info.uploadedBytes = cloudInt64(x, "uploadedBytes")
    if let arr = x["parts"] as? [Any] {
        for v in arr {
            if let n = v as? NSNumber { info.unfinishedParts.append(n.intValue) }
            else if let o = v as? [String: Any], cloudInt(o, "index") > 0 {
                info.unfinishedParts.append(cloudInt(o, "index"))
            }
        }
    }
    return info
}

/// 非 2xx 的可读文案:HTTP 状态 + `[code]` + 服务端原话;**404 且已知路径 ⇒ 配置错误**。
func cloudHttpErrorText(_ r: CloudReply) -> String {
    if !r.transportOk {
        return r.error.isEmpty ? L("网络错误") : r.error
    }
    if r.status == 404, !r.path.isEmpty, cloudIsKnownPath(r.path) {
        return cloudNotFoundText(r.path, r.base)
    }
    var s = "HTTP \(r.status)"
    let info = cloudParseError(r)
    if !info.code.isEmpty { s += " [\(info.code)]" }
    if !info.message.isEmpty { s += " " + info.message }
    return s
}

private func cloudSubjectText(_ partIndex: Int) -> String {
    partIndex > 0 ? L("第 ") + "\(partIndex)" + L(" 卷") : L("这份备份")
}

private func cloudLimitsSuffix(_ info: CloudErrorInfo) -> String {
    var s = ""
    if info.maxParts > 0 { s += L("最多 ") + "\(info.maxParts)" + L(" 卷") }
    if info.maxBackupBytes > 0 {
        if !s.isEmpty { s += "、" }
        s += L("单份上限 ") + "\(info.maxBackupBytes)" + L(" 字节")
    }
    return s.isEmpty ? "" : (L("服务端允许:") + s + "。")
}

/// 413 按**服务端 `code`** 分派(B16)。**不许**硬编码英文 `"quota exceeded (413)"`。
func cloudTooLargeText(_ r: CloudReply, partIndex: Int, declaredBytes: Int64) -> String {
    let info = cloudParseError(r)
    let who = cloudSubjectText(partIndex)
    let declared = declaredBytes > 0 ? declaredBytes : info.sizeBytes
    let sizeText = declared > 0 ? (" \(declared)" + L(" 字节")) : ""
    if info.code == "part_too_large" {
        var s = "part_too_large: " + who + sizeText + L("超过单卷上限 ")
        s += info.partBytes > 0 ? ("\(info.partBytes)" + L(" 字节"))
                                : L("(服务端未给出具体值)")
        s += L(";这一卷/这一份需要缩小勾选范围或拆成多卷:请取消勾选「依赖库/版本/核心 jar」,或改用「仅存档」模式后重试。")
        let lim = cloudLimitsSuffix(info)
        if !lim.isEmpty { s += " " + lim }
        return s
    }
    if info.code == "parts_too_many" {
        var s = "parts_too_many: " + L("需要拆成更多分卷,超过服务端上限")
        if info.maxParts > 0 { s += " \(info.maxParts)" + L(" 卷") }
        s += L(";请增大单卷大小(取消勾选「依赖库/版本/核心 jar」)后重试。")
        let lim = cloudLimitsSuffix(info)
        if !lim.isEmpty { s += " " + lim }
        return s
    }
    if info.code == "file_too_large" {
        return "file_too_large: " + who + sizeText
            + L("超过服务端单文件上限;请缩小勾选范围或改用「仅存档」模式后重试。")
            + (info.message.isEmpty ? "" : (L(" 服务端说明:") + info.message))
    }
    if info.code == "quota_exceeded" {
        var s = "quota_exceeded: " + L("云端配额不足")
        if info.requiredBytes > 0 { s += L(",本次需要 ") + "\(info.requiredBytes)" + L(" 字节") }
        if info.usedBytes > 0 { s += L(",已用 ") + "\(info.usedBytes)" + L(" 字节") }
        if info.reservedBytes > 0 { s += L(",其它未完成上传已预留 ") + "\(info.reservedBytes)" + L(" 字节") }
        if info.quotaBytes > 0 { s += L(",上限 ") + "\(info.quotaBytes)" + L(" 字节") }
        s += L(";请先删除旧备份或清理未完成的备份后重试。")
        return s
    }
    if info.code == "storage_quota_exceeded" || info.code == "storage_low_space" {
        // ⚠ 服务端**存储后端**侧的空间不足 —— 与"你的配额"是两回事,别混说。
        var s = info.code + L(": 服务端存储空间不足")
        if info.freeBytes > 0 || info.requiredBytes > 0 {
            s += L("(可用 ") + "\(info.freeBytes)" + L(" 字节,需要 ") + "\(info.requiredBytes)" + L(" 字节)")
        }
        s += L(";已中止(请稍后重试或联系管理员)。")
        return s
    }
    if info.code == "part_bytes_unconfigured" {
        return "part_bytes_unconfigured: " + L("服务端未配置单卷上限,拒绝在未知上限下接收数据;请联系服务端管理员(这是配置问题,不是你的备份太大)。")
            + (info.message.isEmpty ? "" : (L(" 服务端说明:") + info.message))
    }
    var s = "HTTP \(info.code.isEmpty && r.status == 0 ? r.status : r.status)"
    if !info.code.isEmpty { s += " [\(info.code)]" }
    if !info.message.isEmpty { s += " " + info.message }
    s += " " + L("这一步没有写入任何数据;可稍后重试,或联系服务端管理员核对上限配置。")
    return s
}

/// 409 家族按 `code` 分派,且**必须保留 HTTP 状态码**(用户与支持要在文案里直接引述)。
func cloudConflictText(_ r: CloudReply, partIndex: Int) -> String {
    let info = cloudParseError(r)
    let who = cloudSubjectText(partIndex)
    let scope = partIndex > 0 ? L("该卷") : L("整份")
    let deleteAdvice = L("请在备份列表里对这份备份点「放弃并删除」,然后重新上传(云端已落的区间不可覆盖,继续重传同一个区间只会重复被拒)。")
    var out = ""
    switch info.code {
    case "chunk_conflict":
        out = "chunk_conflict: " + who + L("的某个区间在云端已用别的字节落盘 —— 同一区间不能覆盖(通常是因为本地内容在上次上传后变过,重打包后同一区间的字节不同)。") + deleteAdvice
    case "parts_incomplete":
        var extra = ""
        for i in info.unfinishedParts { extra += (extra.isEmpty ? L("第 ") : "、") + "\(i)" }
        if !extra.isEmpty { extra += L(" 卷") }
        out = "parts_incomplete: " + L("还有分卷未完成") + (extra.isEmpty ? "" : (":" + extra))
            + L(";请把这些分卷传完(或点「继续上传」)后再试整份完成。")
    case "completed_size_mismatch":
        out = "completed_size_mismatch: " + L("声明的总量 ") + "\(info.declaredBytes)"
            + L(" 字节与各分卷权威大小之和 ") + "\(info.actualBytes)"
            + L(" 字节不一致;这是客户端账目问题,请更新客户端后重试(或联系管理员)。") + deleteAdvice
    case "incomplete":
        out = "incomplete: " + who + L("还没传完")
            + (info.message.isEmpty ? "" : ("(" + info.message + ")"))
            + L(";请继续上传后重试(本地分片元数据已保留,下次从服务端水位续传)。")
    case "sha_mismatch", "sha256_mismatch", "storage_verify_failed":
        out = info.code + ": " + scope + L("校验与云端按实际收到字节算出的不一致")
            + (info.message.isEmpty ? "" : (L("(服务端:") + info.message + ")")) + "。" + deleteAdvice
    case "chunk_out_of_order", "gap":
        out = info.code + L(": 分片之间有缺口(水位必须保持连续前缀)")
            + (info.message.isEmpty ? "" : ("(" + info.message + ")"))
            + L(";请从服务端 uploadedBytes 水位继续上传(点「继续上传」)。")
    case "chunk_sha_mismatch":
        out = "chunk_sha_mismatch: " + L("某个分片的 sha256 与请求头声明不一致(客户端算错或传输被改);已中止本次上传,本地分片元数据保留,可重试。")
    case "part_state", "invalid_state", "not_ready":
        out = info.code + L(": 云端状态机拒绝了这次操作")
            + (info.message.isEmpty ? "" : ("(" + info.message + ")"))
            + L(";请刷新备份详情后重试;若这份备份已「就绪」说明它已经完成,不需要再传。")
    case "session_lost", "session_expired":
        out = info.code + L(": 上传会话已在服务端失效(服务重启或超时)")
            + (info.message.isEmpty ? "" : ("(" + info.message + ")")) + ";" + deleteAdvice
    case "part_size_conflict":
        out = "part_size_conflict: " + who + L("在服务端已按另一个大小落过字节,这次声明的大小与它不同")
            + L("(声明 ") + "\(info.declaredBytes)" + L(" 字节,本次 ") + "\(info.requestedBytes)"
            + L(" 字节);这一卷不能续传,请放弃并重新上传。") + deleteAdvice
    case "quota_exceeded":
        out = cloudTooLargeText(r, partIndex: partIndex, declaredBytes: 0)
    default:
        out = "HTTP \(r.status)"
        if !info.code.isEmpty { out += " [\(info.code)]" }
        if !info.message.isEmpty { out += " " + info.message }
        out += " " + L("云端拒绝了这次完成;可稍后重试,或对该备份点「放弃并删除」后重新上传。")
    }
    if r.status > 0, !out.contains("HTTP \(r.status)") {
        out += L("(服务端 ") + "\(r.status)" + ")"
    }
    return out
}

/// 429 文案(E10):`waitedMs` = 已经等过多少毫秒;`gaveUp` = 超过 `kRetryAfterSleepCapSec` 不再睡。
let kCloudRetryAfterSleepCapSec = 20
func cloudRateLimitText(_ retryAfterSec: Int, waitedMs: Int, gaveUp: Bool) -> String {
    var s = L("服务端在限流(429)")
    if retryAfterSec > 0 { s += L(",服务端要求等 ") + "\(retryAfterSec)" + L(" 秒") }
    if waitedMs > 0 { s += L(";已经等过 ") + String(format: "%.1f", Double(waitedMs) / 1000.0) + L(" 秒") }
    if gaveUp {
        s += L(";等待时间超过本次允许的上限,已中止(稍后重试即可,已传分片不会丢)。")
    } else {
        s += L(";正在等待后重试。")
    }
    return s
}

/// 重试等待计划(E10,**纯函数**:种子由调用方显式给 ⇒ 可确定性复算)。
/// 形状:1s 起步、每次 ×2、单次盖上 8s、再加 [0, 25%] 抖动;`Retry-After` 以服务端为准。
func cloudPlanRetryWait(attemptIndex: Int, retryAfterSec: Int, jitterSeed: UInt32) -> (giveUp: Bool, waitMs: Int) {
    if retryAfterSec > 0 {
        if retryAfterSec > kCloudRetryAfterSleepCapSec { return (true, 0) }
        return (false, retryAfterSec * 1000)
    }
    var base = 1000
    for _ in 0..<max(0, attemptIndex) { base *= 2 }
    if base > 8000 { base = 8000 }
    let span = base * 25 / 100
    let jitter = span > 0 ? Int(jitterSeed % UInt32(span + 1)) : 0
    return (false, base + jitter)
}

/// 可中断等待(E11):**100ms 步进**,取消 ⇒ 立刻返回 false。
func cloudSleepInterruptible(_ ms: Int, cancel: (() -> Bool)?) -> Bool {
    if ms <= 0 { return !(cancel?() ?? false) }
    let steps = (ms + 99) / 100
    for _ in 0..<steps {
        if cancel?() == true { return false }
        Thread.sleep(forTimeInterval: 0.1)
    }
    return !(cancel?() == true)
}

// ---- 桥的调用口(4 个新入口的 Swift 包装;返回一律**立刻深拷贝**走)-------------------------

func cloudParseReplyJSON(_ raw: String) -> [String: Any] {
    guard let d = raw.data(using: .utf8),
          let o = try? JSONSerialization.jsonObject(with: d) as? [String: Any] else { return [:] }
    return o
}

func cloudHeadersJSON(_ h: [(String, String)]) -> String {
    var o: [String: String] = [:]
    for (k, v) in h { o[k] = v }
    guard let d = try? JSONSerialization.data(withJSONObject: o),
          let s = String(data: d, encoding: .utf8) else { return "{}" }
    return s
}

/// 反缓存(B19,②+③ 两层):`Cache-Control: no-store, no-cache` + `Pragma: no-cache`;
/// GET 另加 `_ts=<毫秒>` 缓存击穿。⚠ Windows 的机制级 ①(HttpBaseProtocolFilter)在 mac 无等价物,
/// 而服务端现在也没有第三方签名 URL ⇒ 只做这两层。归属开关保留(`CloudBase`)。
func cloudAntiCacheHeaders(_ token: String, json: Bool) -> [(String, String)] {
    var h: [(String, String)] = []
    if !token.isEmpty { h.append(("Authorization", "Bearer " + token)) }
    if json { h.append(("Accept", "application/json")) }
    h.append(("Cache-Control", "no-store, no-cache"))
    h.append(("Pragma", "no-cache"))
    return h
}

private func cloudReplyFromRaw(_ raw: String, path: String, base: CloudBase) -> CloudReply {
    var r = CloudReply()
    let o = cloudParseReplyJSON(raw)
    let curl = cloudInt(o, "curl")
    r.status = cloudInt(o, "http")
    r.body = cloudStr(o, "body")
    r.bytes = cloudInt64(o, "bytes")
    if let h = o["headers"] as? [String: Any] {
        r.retryAfterSec = Int(cloudStr(h, "retry-after")) ?? 0
        r.contentRange = cloudStr(h, "content-range")
        r.allow = cloudStr(h, "allow")
    }
    r.transportOk = (curl == 0)
    if curl != 0 {
        r.error = L("网络请求失败:") + cloudStr(o, "curlText") + "(curl \(curl))"
    }
    r.path = cloudPathWithoutQuery(path)
    r.base = base
    return r
}

/// 任意方法 + 任意头的请求(桥 `ccgsl_http_request_status`)。
func cloudSend(method: String, url: String, headers: [(String, String)], bodyJSON: String?,
               timeoutSec: Int, base: CloudBase) -> CloudReply {
    let hj = cloudHeadersJSON(headers)
    let raw: String = url.withCString { u in
        method.withCString { m in
            hj.withCString { h in
                if let b = bodyJSON {
                    return b.withCString { bb in
                        String(cString: ccgsl_http_request_status(m, u, h, bb,
                                                                  Int32(timeoutSec),
                                                                  Int32(kCloudConnectTimeoutSec)))
                    }
                }
                return String(cString: ccgsl_http_request_status(m, u, h, nil,
                                                                 Int32(timeoutSec),
                                                                 Int32(kCloudConnectTimeoutSec)))
            }
        }
    }
    return cloudReplyFromRaw(raw, path: url, base: base)
}

/// 一次**元数据**请求:路径以 "/" 开头 ⇒ 拼在该 base 对应的域之后(B1/B2)。
func cloudRequest(method: String, path: String, base: CloudBase, token: String,
                  jsonBody: String? = nil, extraHeaders: [(String, String)] = [],
                  timeoutSec: Int = 30, antiCache: Bool = true,
                  jsonHeaders: Bool = true) -> CloudReply {
    let e = cloudEndpoints()
    let root = (base == .account) ? e.account : e.transfer
    let url = cloudApiURL(root, path)
    var h: [(String, String)] = []
    if antiCache { h = cloudAntiCacheHeaders(token, json: jsonHeaders) }
    else if !token.isEmpty { h.append(("Authorization", "Bearer " + token)) }
    if jsonBody != nil { h.append(("Content-Type", "application/json; charset=utf-8")) }
    h.append(contentsOf: extraHeaders)
    return cloudSend(method: method, url: url, headers: h, bodyJSON: jsonBody,
                     timeoutSec: timeoutSec, base: base)
}

/// 带 `_ts` 缓存击穿的 GET(B19 ③)。`path` 里已有 "?" 时用 "&"。
func cloudGet(path: String, base: CloudBase, token: String, timeoutSec: Int = 30) -> CloudReply {
    let e = cloudEndpoints()
    let root = (base == .account) ? e.account : e.transfer
    let ts = Int64(Date().timeIntervalSince1970 * 1000)
    let sep = path.contains("?") ? "&" : "?"
    let url = cloudApiURL(root, path) + sep + "_ts=\(ts)"
    let h = cloudAntiCacheHeaders(token, json: true)
    return cloudSend(method: "GET", url: url, headers: h, bodyJSON: nil,
                     timeoutSec: timeoutSec, base: base)
}

/// `GET /health`(**根路径**,B4)。免鉴权 ⇒ 不带 Authorization。
func cloudFetchHealthRaw() -> CloudReply {
    let e = cloudEndpoints()
    let url = cloudHealthURL(e.account)
    return cloudSend(method: "GET", url: url, headers: [("Accept", "application/json")],
                     bodyJSON: nil, timeoutSec: 15, base: .account)
}

/// 分片上传的一整片(桥 `ccgsl_http_put_file_slice_status`)。
/// 头集合照 B11:`Content-Range: bytes A-B/T` + `X-Chunk-Sha256` + `Content-Type: application/octet-stream`。
func cloudPutFileSlice(url: String, token: String, file: String, offset: Int64, length: Int64,
                       chunkSha: String, total: Int64, timeoutSec: Int) -> CloudReply {
    var h: [(String, String)] = []
    if !token.isEmpty { h.append(("Authorization", "Bearer " + token)) }
    h.append(("Accept", "application/json"))
    h.append(("Content-Type", "application/octet-stream"))
    h.append(("Content-Range", "bytes \(offset)-\(offset + length - 1)/\(total)"))
    h.append(("X-Chunk-Sha256", chunkSha))
    let hj = cloudHeadersJSON(h)
    let raw: String = url.withCString { u in
        hj.withCString { hh in
            file.withCString { f in
                String(cString: ccgsl_http_put_file_slice_status(u, hh, f, offset, length,
                                                                  Int32(timeoutSec),
                                                                  Int32(kCloudConnectTimeoutSec)))
            }
        }
    }
    return cloudReplyFromRaw(raw, path: url, base: .transfer)
}

/// 下载一段字节到文件(桥 `ccgsl_http_get_to_file_status`)。
/// `resumeFrom > 0` ⇒ 带 `Range: bytes=N-`,服务端回 206 就续写(回 200 由桥**截断重写**)。
func cloudGetToFile(url: String, token: String, file: String, resumeFrom: Int64,
                    timeoutSec: Int = 120) -> CloudReply {
    var h: [(String, String)] = []
    if !token.isEmpty { h.append(("Authorization", "Bearer " + token)) }
    h.append(("Cache-Control", "no-store, no-cache"))
    h.append(("Pragma", "no-cache"))
    let hj = cloudHeadersJSON(h)
    let raw: String = url.withCString { u in
        hj.withCString { hh in
            file.withCString { f in
                String(cString: ccgsl_http_get_to_file_status(u, hh, f, resumeFrom,
                                                              Int32(timeoutSec),
                                                              Int32(kCloudConnectTimeoutSec)))
            }
        }
    }
    return cloudReplyFromRaw(raw, path: url, base: .transfer)
}

/// 分片大小(E5):**以服务端 `sliceSize` 为准**,只做下界保护;
/// 超过 `kMaxSliceBytesHardLimit`(256 MiB)视为荒谬值 ⇒ **报可执行错误,不回退 8 MiB**。
let kCloudDefaultChunkBytes: Int64 = 8 * 1024 * 1024
let kCloudMinChunkBytes: Int64 = 64 * 1024
let kCloudMaxChunkBytes: Int64 = 64 * 1024 * 1024
let kCloudMaxSliceBytesHardLimit: Int64 = 256 * 1024 * 1024

func cloudResolveSliceBytes(_ raw: Int64, out: inout Int64, err: inout String) -> Bool {
    if raw <= 0 {
        out = kCloudDefaultChunkBytes
        return true
    }
    if raw > kCloudMaxSliceBytesHardLimit {
        err = L("服务端给出的分片大小是荒谬值(") + "\(raw)" + L(" 字节,超过 256 MiB 硬上限);已中止,请检查服务端配置。")
        return false
    }
    out = max(raw, kCloudMinChunkBytes)
    return true
}

/// 续传水位 → 已完成片(桌面端 `cloudSlicesFromWatermark`,**唯一实现**)。
/// proxy 模式用字节偏移反推;`n` 从 1 起,第 n 片 = `[(n-1)*slice, min(n*slice,total))`。
func cloudSlicesFromWatermark(_ uploadedBytes: Int64, _ sliceSize: Int64, _ sliceCount: Int) -> [Int] {
    guard sliceSize > 0 else { return [] }
    var out: [Int] = []
    let done = uploadedBytes / sliceSize
    var n = 1
    while Int64(n) <= done && n <= sliceCount {
        out.append(n)
        n += 1
    }
    return out
}

// ===========================================================================================
// MARK: - §8-C 鉴权:接线到 round2a 的共享账号层(不写第二份登录流程)
// ===========================================================================================

/// 登录态(UI 三态 + `sessionLost`)。`expired` 只在**本地到期时间**已过时给出;
/// 服务端说 token 无效(401)由请求路径单独映射(见 `cloudAuthErrorText`)。
enum CloudAuthState {
    case notLoggedIn
    case expired
    case ready
}

func cloudAuthState() -> CloudAuthState {
    let s = CloudAccountStore.load()
    if s.token.isEmpty { return .notLoggedIn }
    if s.expiresAtMs != 0 && aiNowMs() >= s.expiresAtMs { return .expired }
    return .ready
}

func cloudCurrentToken() -> String { CloudAccountStore.load().token }

/// 会话过期/无效的文案(B18/S4):401 ⇒ 按服务端 code 分派,且**不泄漏 token**。
func cloudAuthErrorText(_ r: CloudReply) -> String {
    let info = cloudParseError(r)
    switch info.code {
    case "token_expired": return L("登录已过期,请重新登录云存档账号。")
    case "token_revoked": return L("登录已在服务端失效(可能已在别处登出),请重新登录。")
    case "unauthorized", "":
        return L("未登录或登录已失效,请先登录云存档账号。")
    default:
        return L("鉴权失败:") + info.code
    }
}

/// `GET /api/v1/me`(带状态码)。返回 (reply, 配额)。**这是唯一一处 /me 调用**。
/// ⚠ 路径参数是**相对 `/api/v1` 的**(B1 的拼接规则是 `base + "/api/v1" + path`);
/// main.swift 里那份 `kCloudMePath = "/api/v1/me"` 是给"base + path"那套用的,不能混。
func cloudSaveFetchMeRaw(token: String) -> (CloudReply, CloudQuotaInfo) {
    var q = CloudQuotaInfo()
    let r = cloudGet(path: "/me", base: .account, token: token)
    guard r.transportOk, r.status == 200 else {
        q.error = r.transportOk ? cloudHttpErrorText(r) : r.error
        return (r, q)
    }
    guard let d = r.body.data(using: .utf8),
          let o = try? JSONSerialization.jsonObject(with: d) as? [String: Any] else {
        q.error = L("配额接口没有返回可解析的 JSON。")
        return (r, q)
    }
    q.ok = true
    q.quotaBytes = cloudInt64(o, "quotaBytes")
    q.usedBytes = cloudInt64(o, "usedBytes")
    // 服务端没给这个字段时**必须是 0**(不是随机值、也不是解析失败;C14)。
    q.trashedBytes = cloudInt64(o, "trashedBytes")
    q.backupCount = cloudInt(o, "backupCount")
    q.phoneMasked = cloudStr(o, "phoneMasked")
    return (r, q)
}

/// 滑动续期:复用 round2a 的 `cloudRefreshToken`(**不重写登录/续期实现**)。
/// 只有"拿不到可用会话"时由调用方显式调用一次。
func cloudSaveRefreshSession() -> Bool {
    let s = CloudAccountStore.load()
    guard !s.token.isEmpty else { return false }
    let r = cloudRefreshToken(s.token, base: cloudAccountBaseEffective())
    guard r.ok else { return false }
    var next = CloudAccountState()
    next.token = r.token
    next.userId = r.userId.isEmpty ? s.userId : r.userId
    next.phoneMasked = s.phoneMasked
    next.expiresAtMs = r.expiresAtMs
    return CloudAccountStore.save(next)
}

/// 登出:复用 round2a 的 `cloudLogout`(**登出即删**,C13)。
func cloudSaveLogout() -> Bool {
    let s = CloudAccountStore.load()
    let confirmed = cloudLogout(s.token, base: cloudAccountBaseEffective())
    gCloudQuotaCache = CloudQuotaInfo()
    return confirmed
}

/// 配额缓存(UI 用;**唯一写点**在 `cloudRefreshQuota`)。
var gCloudQuotaCache = CloudQuotaInfo()

func cloudRefreshQuota() -> CloudQuotaInfo {
    let (_, q) = cloudSaveFetchMeRaw(token: cloudCurrentToken())
    gCloudQuotaCache = q
    return q
}

// ===========================================================================================
// MARK: - §8-D 本地存储(布局 / 安全 id / 原子写 / cloud_backups.json)
// ===========================================================================================

/// 全部落在数据根的 **`CCGSL/`** 子目录下(D1):`$CCGSL_DATA_ROOT/CCGSL/…`。
func cloudDataPath(_ rel: String) -> String {
    let root = String(cString: ccgsl_core_data_root())
    guard !root.isEmpty else { return rel }
    return (root as NSString).appendingPathComponent(rel)
}

func cloudBackupsJSONPath() -> String { cloudDataPath("CCGSL/cloud_backups.json") }
func cloudBackupTempDir() -> String { cloudDataPath("CCGSL/CloudBackupTemp") }

/// 安全 id 校验(D3):只允许 `[A-Za-z0-9._-]` 且长度 1..128、不含 ".."
/// ⇒ 挡住目录穿越("不拼路径"是**唯一**正确做法)。
func cloudSafeId(_ id: String) -> Bool {
    if id.isEmpty || id.count > 128 { return false }
    if id.contains("..") { return false }
    for c in id.unicodeScalars {
        let ok = (c.value >= 48 && c.value <= 57) || (c.value >= 65 && c.value <= 90)
            || (c.value >= 97 && c.value <= 122) || c.value == 46 || c.value == 95 || c.value == 45
        if !ok { return false }
    }
    return true
}

func cloudUploadMetaPath(_ id: String) -> String {
    guard cloudSafeId(id) else { return "" }
    return cloudDataPath("CCGSL/cloud_upload_\(id).meta")
}

/// 原子写(同目录临时文件 + 改名;**同一卷内**)。
/// 桌面端理由原文:「半截 JSON 会让续传读到一个假的 offset,比分片丢失更糟。」
func cloudAtomicWrite(_ path: String, _ data: Data) -> Bool {
    if path.isEmpty { return false }
    let fm = FileManager.default
    let dir = (path as NSString).deletingLastPathComponent
    if !dir.isEmpty {
        try? fm.createDirectory(atPath: dir, withIntermediateDirectories: true)
    }
    let tmp = path + ".tmp"
    do {
        try data.write(to: URL(fileURLWithPath: tmp))
    } catch {
        return false
    }
    do {
        if fm.fileExists(atPath: path) {
            _ = try fm.replaceItemAt(URL(fileURLWithPath: path), withItemAt: URL(fileURLWithPath: tmp))
        } else {
            try fm.moveItem(atPath: tmp, toPath: path)
        }
    } catch {
        try? fm.removeItem(atPath: tmp)
        return false
    }
    return true
}

func cloudWriteJSONFile(_ path: String, _ o: [String: Any], pretty: Bool = false) -> Bool {
    let opts: JSONSerialization.WritingOptions = pretty ? [.prettyPrinted, .sortedKeys] : []
    guard let d = try? JSONSerialization.data(withJSONObject: o, options: opts) else { return false }
    return cloudAtomicWrite(path, d)
}

func cloudReadJSONFile(_ path: String) -> [String: Any]? {
    guard let d = try? Data(contentsOf: URL(fileURLWithPath: path)),
          let o = try? JSONSerialization.jsonObject(with: d) as? [String: Any] else { return nil }
    return o
}

// ---- 续传水位 `cloud_upload_<id>.meta`(v1/v2 单份 + v3 多分卷)----------------------------

func cloudReadUploadMeta(_ id: String) -> [String: Any]? {
    let p = cloudUploadMetaPath(id)
    if p.isEmpty { return nil }
    return cloudReadJSONFile(p)
}

func cloudWriteUploadMeta(_ id: String, _ o: [String: Any]) -> Bool {
    let p = cloudUploadMetaPath(id)
    if p.isEmpty { return false }
    return cloudWriteJSONFile(p, o)
}

/// **成功即删、失败保留**(照 `.dlmeta` 的语义)。
@discardableResult
func cloudRemoveUploadMeta(_ id: String) -> Bool {
    let p = cloudUploadMetaPath(id)
    if p.isEmpty { return false }
    do {
        try FileManager.default.removeItem(atPath: p)
        return true
    } catch { return false }
}

/// 本机现有的全部 `cloud_upload_<id>.meta` 的 id(按 planFingerprint 认领时扫它)。
func cloudListUploadMetaIds() -> [String] {
    let dir = cloudDataPath("CCGSL")
    guard let names = try? FileManager.default.contentsOfDirectory(atPath: dir) else { return [] }
    var out: [String] = []
    for n in names {
        guard n.hasPrefix("cloud_upload_"), n.hasSuffix(".meta") else { continue }
        let id = String(n.dropFirst("cloud_upload".count + 1).dropLast(".meta".count))
        if cloudSafeId(id) { out.append(id) }
    }
    return out
}

/// 云备份历史的一条记录(D4;9 个字段,与桌面端 `CloudBackupRecord` 逐字同构)。
struct CloudBackupRecord {
    var id = ""
    var name = ""
    var server = ""
    var state = ""
    var createdAt = ""
    var sizeBytes: Int64 = 0
    var sha256 = ""
    var partCount = 0
    var partsReady = 0

    func toJSON() -> [String: Any] {
        ["id": id, "name": name, "server": server, "state": state, "createdAt": createdAt,
         "sizeBytes": sizeBytes, "sha256": sha256, "partCount": partCount, "partsReady": partsReady]
    }

    static func fromJSON(_ v: Any) -> CloudBackupRecord {
        var r = CloudBackupRecord()
        guard let o = v as? [String: Any] else { return r }
        r.id = cloudStr(o, "id")
        r.name = cloudStr(o, "name")
        r.server = cloudStr(o, "server")
        r.state = cloudStr(o, "state")
        r.createdAt = cloudStr(o, "createdAt")
        r.sizeBytes = cloudInt64(o, "sizeBytes")
        r.sha256 = cloudStr(o, "sha256")
        r.partCount = cloudInt(o, "partCount")
        r.partsReady = cloudInt(o, "partsReady")
        // 兼容"顶层 parts 是数字(卷数)"与"顶层 parts 是数组(详情)"两种形态。
        if let p = o["parts"] {
            if let n = p as? NSNumber, r.partCount == 0 { r.partCount = n.intValue }
            if let arr = p as? [Any], r.partCount == 0 { r.partCount = arr.count
                if r.partsReady == 0 {
                    r.partsReady = arr.filter { cloudStr($0 as? [String: Any] ?? [:], "state") == "ready" }.count
                }
            }
        }
        return r
    }
}

/// 本地云备份清单库(桌面端 `CCGSLCloudBackupStore` 的 mac 等价物)。
/// 落点 = `CCGSL/cloud_backups.json`:**独立成文件**(D2 的三条理由照搬 ——
/// ① 不许进 `scheduler_config.json`(整文件重写会把第二个顶层键静默冲掉,而且它的 tick
/// 会把云备份记录当计划任务执行);② 云备份历史是**全局一份**,不是每服务器文件;
/// ③ `CCGSL/` 本就是"应用自己的状态"所在)。
/// 写盘纪律(D6):**整文件原子写**;UI 线程读、tick 线程与上传线程写,**全部走同一把锁**。
final class CloudBackupStore {
    static let shared = CloudBackupStore()
    private let lock = NSRecursiveLock()
    private var lastNote = ""
    private init() {}

    static let kFileVersion = 1
    static let kRootKeyBackups = "backups"
    static let kRootKeyAuto = "auto"
    static let kMaxRenameChars = 80

    static func filePath() -> String { cloudBackupsJSONPath() }

    private func loadLocked() -> [String: Any] {
        var root: [String: Any] = ["version": CloudBackupStore.kFileVersion,
                                   CloudBackupStore.kRootKeyBackups: [Any](),
                                   CloudBackupStore.kRootKeyAuto: [String: Any]()]
        guard let o = cloudReadJSONFile(CloudBackupStore.filePath()) else { return root }
        if let v = o["version"] { root["version"] = v }
        if let a = o[CloudBackupStore.kRootKeyBackups] as? [Any] {
            root[CloudBackupStore.kRootKeyBackups] = a
        }
        if let c = o[CloudBackupStore.kRootKeyAuto] as? [String: Any] {
            root[CloudBackupStore.kRootKeyAuto] = c
        }
        // 坏文件:当作空,但**不删**(用户可能想手工救回来);下一次写会覆盖。
        return root
    }

    private func saveLocked(_ root: [String: Any]) -> Bool {
        cloudWriteJSONFile(CloudBackupStore.filePath(), root, pretty: true)
    }

    /// 新→旧按 `createdAt` 字段**字符串**倒序,缺时间戳的排最后(同 createdAt 按 id 倒序)。
    static func newerFirst(_ a: CloudBackupRecord, _ b: CloudBackupRecord) -> Bool {
        if a.createdAt != b.createdAt {
            if a.createdAt.isEmpty { return false }
            if b.createdAt.isEmpty { return true }
            return a.createdAt > b.createdAt
        }
        return a.id > b.id
    }

    func list() -> [CloudBackupRecord] {
        lock.lock(); defer { lock.unlock() }
        let root = loadLocked()
        var out: [CloudBackupRecord] = []
        for v in (root[CloudBackupStore.kRootKeyBackups] as? [Any]) ?? [] {
            let r = CloudBackupRecord.fromJSON(v)
            if !r.id.isEmpty { out.append(r) }
        }
        out.sort { CloudBackupStore.newerFirst($0, $1) }
        return out
    }

    func listByServer(_ server: String) -> [CloudBackupRecord] {
        list().filter { $0.server == server }
    }

    func find(_ id: String) -> CloudBackupRecord? { list().first { $0.id == id } }

    func upsertLocal(_ rec: CloudBackupRecord) -> Bool {
        if rec.id.isEmpty { return false }
        lock.lock(); defer { lock.unlock() }
        var root = loadLocked()
        var arr: [Any] = []
        var replaced = false
        for v in (root[CloudBackupStore.kRootKeyBackups] as? [Any]) ?? [] {
            let existing = CloudBackupRecord.fromJSON(v)
            if existing.id == rec.id { arr.append(rec.toJSON()); replaced = true }
            else { arr.append(v) }
        }
        if !replaced { arr.append(rec.toJSON()) }
        root[CloudBackupStore.kRootKeyBackups] = arr
        root["version"] = CloudBackupStore.kFileVersion
        return saveLocked(root)
    }

    func removeLocal(_ id: String) -> Bool {
        if id.isEmpty { return false }
        lock.lock(); defer { lock.unlock() }
        var root = loadLocked()
        var arr: [Any] = []
        var removed = false
        for v in (root[CloudBackupStore.kRootKeyBackups] as? [Any]) ?? [] {
            if CloudBackupRecord.fromJSON(v).id == id { removed = true; continue }
            arr.append(v)
        }
        if !removed { return false }
        root[CloudBackupStore.kRootKeyBackups] = arr
        return saveLocked(root)
    }

    /// `GET /backups?limit=200` → **覆盖本地缓存并落盘**(D5)。
    /// 跟随服务端 `next` 游标(上限保护 50 页);**缺 `items` ⇒ 当错误**,绝不清空本地历史。
    @discardableResult
    func refreshFromServer(_ error: inout String) -> Bool {
        error = ""
        let base = cloudAccountBaseEffective()
        let token = cloudCurrentToken()
        if base.isEmpty { error = L("云存档服务器地址未配置"); return false }
        if token.isEmpty { error = L("未登录云存档账号"); return false }
        let kPageSize = 200
        let kMaxPages = 50
        var items: [Any] = []
        var cursor = ""
        for page in 0..<kMaxPages {
            var path = "/backups?limit=\(kPageSize)"
            if !cursor.isEmpty { path += "&cursor=" + cursor }
            let r = cloudGet(path: path, base: .account, token: token)
            if !r.transportOk { error = r.error; return false }
            if r.status != 200 { error = cloudHttpErrorText(r); return false }
            guard let d = r.body.data(using: .utf8),
                  let o = try? JSONSerialization.jsonObject(with: d) as? [String: Any] else {
                error = L("备份列表响应不是 JSON 对象(不会清空本地历史)"); return false
            }
            guard let arr = o["items"] as? [Any] else {
                error = L("备份列表响应缺少 items 数组(不会清空本地历史)"); return false
            }
            items.append(contentsOf: arr)
            cursor = cloudStr(o, "next")
            if cursor.isEmpty { break }
            if page + 1 == kMaxPages {
                error = L("备份列表分页超过 ") + "\(kMaxPages)" + L(" 页;已中止(不静默截断)")
                return false
            }
        }
        lock.lock(); defer { lock.unlock() }
        var root = loadLocked()
        var arr: [Any] = []
        for v in items {
            let rec = CloudBackupRecord.fromJSON(v)
            if !rec.id.isEmpty { arr.append(rec.toJSON()) }
        }
        root[CloudBackupStore.kRootKeyBackups] = arr
        root["version"] = CloudBackupStore.kFileVersion
        if !saveLocked(root) { error = L("本地云备份清单写不进去"); return false }
        return true
    }

    /// 改名(B6):1..80 字符、去控制字符,**只改显示名**。校验先在客户端做。
    @discardableResult
    func renameOnServer(_ id: String, _ newName: String, _ error: inout String) -> Bool {
        error = ""
        let name = CloudBackupStore.sanitizeName(newName)
        if name.isEmpty { error = L("名字长度必须在 1..80 个字符之间。"); return false }
        let token = cloudCurrentToken()
        if token.isEmpty { error = L("未登录云存档账号"); return false }
        guard let d = try? JSONSerialization.data(withJSONObject: ["name": name]) else {
            error = L("请求体构造失败。"); return false
        }
        let r = cloudRequest(method: "PATCH", path: "/backups/" + id, base: .account,
                             token: token, jsonBody: String(data: d, encoding: .utf8))
        if !r.transportOk { error = r.error; return false }
        if r.status != 200 && r.status != 204 { error = cloudHttpErrorText(r); return false }
        lock.lock(); defer { lock.unlock() }
        var root = loadLocked()
        var arr: [Any] = []
        var found = false
        for v in (root[CloudBackupStore.kRootKeyBackups] as? [Any]) ?? [] {
            var rec = CloudBackupRecord.fromJSON(v)
            if rec.id == id { rec.name = name; found = true }
            arr.append(rec.toJSON())
        }
        if !found {
            var rec = CloudBackupRecord()
            rec.id = id
            rec.name = name
            arr.append(rec.toJSON())
        }
        root[CloudBackupStore.kRootKeyBackups] = arr
        _ = saveLocked(root)
        return true
    }

    /// 删除(B7):`404` 也算成功(幂等);回执里的 **`note` 原话**存起来给 UI 显示。
    @discardableResult
    func deleteOnServer(_ id: String, _ error: inout String) -> Bool {
        error = ""
        let token = cloudCurrentToken()
        if token.isEmpty { error = L("未登录云存档账号"); return false }
        let r = cloudRequest(method: "DELETE", path: "/backups/" + id, base: .account, token: token)
        if !r.transportOk { error = r.error; return false }
        if r.status != 200 && r.status != 202 && r.status != 204 && r.status != 404 {
            error = cloudHttpErrorText(r); return false
        }
        var note = ""
        if let d = r.body.data(using: .utf8),
           let o = try? JSONSerialization.jsonObject(with: d) as? [String: Any] {
            // ⚠ 只认 `note`(**不要**把 `remoteDelete` 这个机器令牌当文案回退)。
            note = cloudStr(o, "note")
        }
        lock.lock()
        lastNote = note
        lock.unlock()
        _ = removeLocal(id)
        return true
    }

    func lastDeleteNote() -> String { lock.lock(); defer { lock.unlock() }; return lastNote }

    static func sanitizeName(_ raw: String) -> String {
        var out = ""
        for scalar in raw.unicodeScalars {
            if scalar.value < 0x20 || scalar.value == 0x7F { continue }
            out.unicodeScalars.append(scalar)
        }
        out = out.trimmingCharacters(in: .whitespacesAndNewlines)
        if out.count > CloudBackupStore.kMaxRenameChars {
            out = String(out.prefix(CloudBackupStore.kMaxRenameChars))
        }
        return out
    }

    // ---- 自动备份配置(**与历史同文件的不同顶层键**)----

    func autoConfig() -> [String: Any] {
        lock.lock(); defer { lock.unlock() }
        return (loadLocked()[CloudBackupStore.kRootKeyAuto] as? [String: Any]) ?? [:]
    }

    @discardableResult
    func setAutoConfig(_ cfg: [String: Any]) -> Bool {
        lock.lock(); defer { lock.unlock() }
        var root = loadLocked()
        root[CloudBackupStore.kRootKeyAuto] = cfg
        return saveLocked(root)
    }

    @discardableResult
    func setLastRun(atMs: Int64, text: String, dailyDate: String) -> Bool {
        lock.lock(); defer { lock.unlock() }
        var root = loadLocked()
        var cfg = (root[CloudBackupStore.kRootKeyAuto] as? [String: Any]) ?? [:]
        cfg["lastRunAtMs"] = atMs
        cfg["lastRunText"] = text
        cfg["lastRunDailyDate"] = dailyDate
        root[CloudBackupStore.kRootKeyAuto] = cfg
        return saveLocked(root)
    }

    func lastRunText() -> String { cloudStr(autoConfig(), "lastRunText") }
    func lastRunAtMs() -> Int64 { cloudInt64(autoConfig(), "lastRunAtMs") }
    func lastRunDailyDate() -> String { cloudStr(autoConfig(), "lastRunDailyDate") }
}

// ===========================================================================================
// MARK: - 小的 JSON 取值助手(类型不匹配永不抛)
// ===========================================================================================

func cloudStr(_ o: [String: Any], _ k: String) -> String { (o[k] as? String) ?? "" }
func cloudInt(_ o: [String: Any], _ k: String) -> Int { (o[k] as? NSNumber)?.intValue ?? 0 }
func cloudInt64(_ o: [String: Any], _ k: String) -> Int64 { (o[k] as? NSNumber)?.int64Value ?? 0 }
func cloudBool(_ o: [String: Any], _ k: String) -> Bool {
    if let b = o[k] as? Bool { return b }
    if let n = o[k] as? NSNumber { return n.boolValue }
    return false
}
func cloudIntArray(_ o: [String: Any], _ k: String) -> [Int] {
    guard let a = o[k] as? [Any] else { return [] }
    var out: [Int] = []
    for v in a { if let n = v as? NSNumber { out.append(n.intValue) } }
    return out
}

/// 一段字节的 sha256(小写 hex)。**唯一实现**(闸门/指纹/清单都用它)。
func SHA256Hex(_ d: Data) -> String {
    SHA256.hash(data: d).map { String(format: "%02x", $0) }.joined()
}

/// 日志一行:直写 `<数据根>/CCGSL/Logs/cloud.log`(追加、尽力而为 —— 日志失败绝不影响主流程)。
/// 为什么不用 core 的日志器:桥没有导出写日志的入口(已有的都是"取 core 的日志文本"),
/// 而用户排障时要的正是"云存档这一步到底做了什么"。**不写任何凭据/令牌**。
func ccgslLogLine(_ s: String) {
    let path = cloudDataPath("CCGSL/Logs/cloud.log")
    let dir = (path as NSString).deletingLastPathComponent
    let fm = FileManager.default
    if !fm.fileExists(atPath: dir) {
        try? fm.createDirectory(atPath: dir, withIntermediateDirectories: true)
    }
    let stamp = ISO8601DateFormatter().string(from: Date())
    let line = stamp + " " + s + "\n"
    guard let data = line.data(using: .utf8) else { return }
    if let fh = FileHandle(forWritingAtPath: path) {
        fh.seekToEndOfFile()
        fh.write(data)
        try? fh.close()
    } else {
        try? data.write(to: URL(fileURLWithPath: path))
    }
}

let kCloudConnectTimeoutSec = 20
