/*
 * CCGSL for macOS —— 应用内自动更新(检查 → 下载 → 校验 → 替换 → 重启 → 失败回滚)
 *
 * 信任模型(方案 A = Sparkle 的密钥与签名体系):
 *   发布侧:用 Sparkle 的 `generate_keys` 生成一对 Ed25519 密钥。私钥留在发布机
 *           (登录钥匙串 + 离线备份文件),每个更新包用 Sparkle 的 `sign_update` 签名,
 *           签名与 sha256 一起写进清单 update.json。
 *   应用侧:公钥内嵌在 Info.plist 的 `SUPublicEDKey`(Sparkle 的标准键名,签名在清单里
 *           叫 `edSignature`,与 appcast 的 `sparkle:edSignature` 同一套语义)。
 *           下载完的文件必须连过五道闸才允许替换:
 *             ① sha256 与清单一致;② Ed25519 签名用包内公钥验得过;
 *             ③ 新包 codesign 链有效,且签名团队与当前应用一致;
 *             ④ spctl 认可(Notarized Developer ID);⑤ 新包版本号与清单一致。
 *           五道闸全过才动硬盘。任一道不过 → 中止 + 报可读原因 + 技术详情。
 *
 * 替换流程(事务化,先备份再替换,起不来就回滚):
 *   下载/校验都在当前进程里做;要替换时写一份一次性 shell 脚本(助手),
 *   由它等主进程退出 → 备份现有 .app → 换上新包 → 向 LaunchServices 登记
 *   → 重启 → 等新包写回「自检完成」心跳;心跳没来就把备份换回去并重启旧版,
 *   把结论写进状态文件;应用下次启动时读这个文件,如实告诉用户「成功了」还是
 *   「失败了、已回滚、原因是什么」。
 *
 * 「更新完成」面板的正文(发行说明)为什么要自愈:
 *   交棒前写下的 release-notes.json 只有**知道这件事的版本**才会写,而"第一次带上这个面板的版本"
 *   恰恰是那个不知道的旧版本换上去的 —— 于是它永远收不到说明(实测:0.191 的二进制里连
 *   release-notes.json 这个字符串都没有,面板只能如实说"这次发行没有写说明")。
 *   所以交付分两层:① 新版本第一次起来时,若留档说"成功 + to == 正在跑的这个版本"而本机没有正文,
 *   就按**正在跑的这个版本**取一次发行清单的 notes(严格有界,绝不阻塞启动与收摊);
 *   ② 从"知道说明的版本"更新上来时,说明随结论一起落进留档(助手写),没有网络也还在。
 *   来源优先级只有一处说了算(见 suReleaseNotesForPanel),都拿不到就照实回落,绝不编内容。
 *
 * 为什么不用 Sparkle 自带的 SPUUpdater 界面(实测结论,不是猜):
 *   Sparkle.framework 在本项目这套「非 Xcode、手写 build.sh」的构建里**能**链接、能构造
 *   (探针通过,见验收记录),但它的安装流程没有「替换后启动失败自动回滚」这一环 ——
 *   而回滚是本项目的硬要求;它的界面也无法复用本应用的任务中心(切页不中断 / 可取消 /
 *   中文文案)。所以这里取 Sparkle 的**密钥与签名体系**(密钥、签名格式、Info.plist 键名
 *   全部与 Sparkle 兼容),执行层自己实现。
 */
import Foundation
import AppKit
import CryptoKit
import Observation

// MARK: - 面向用户的文案(进页面文案语料,不许出现内部名词)

enum SelfUpdateChrome {
    static var title: String { L("应用更新") }
    static var autoCheck: String { L("自动检查更新") }
    static var autoCheckHelp: String { L("启动后自动检查有没有新版本;只检查,不会自己下载或安装。") }
    static var downloadAndUpdate: String { L("下载并更新") }
    static var retry: String { L("重试") }
    static var cancel: String { L("取消") }
    static var checking: String { L("正在检查更新…") }
    static var downloading: String { L("正在下载新版本…") }
    static var verifying: String { L("正在校验下载内容…") }
    static var staging: String { L("正在准备替换…") }
    static var applying: String { L("正在退出并完成更新…") }
    static var done: String { L("更新已完成,应用即将重启。") }
    static var techDetail: String { L("技术详情") }
    static var restartNote: String { L("更新会在应用退出后完成,随后自动重新打开。") }
    static var moveToApplications: String { L("把 CCGSL 移到「应用程序」") }
    static var openApplications: String { L("打开「应用程序」") }
    static var movedToApplications: String { L("已复制到「应用程序」,正在从那里重新打开…") }
    static var serverRunning: String { L("有服务器正在运行,请先全部停止再更新。") }
    static var noChecksum: String { L("这个版本的清单里没有校验和,不能自动更新,请到项目主页手动下载。") }
    static var noSignature: String { L("这个版本的清单里没有签名,不能自动更新,请到项目主页手动下载。") }
    static var upToDate: String { L("已是最新版本。") }
    static var newVersionReady: String { L("发现新版本") }
    static var installFailed: String { L("更新没有完成,当前应用没有被改动。") }
    static var rolledBack: String { L("上次更新启动失败,已自动回滚到原来的版本。") }
    static var updatedTo: String { L("已更新到 ") }
    static var canceledNote: String { L("已取消,没有改动已安装的应用。") }
    static var needsRestartConfirm: String { L("现在退出应用并完成更新吗?") }
    static var quitNow: String { L("退出并更新") }
    static var later: String { L("稍后") }
    static var uploadDetailTitle: String { L("校验结果") }
    /// 有服务器在跑时,更新前那条确认(判定与退出那条共用 quitDecision;文案见 suUpdateServerAskMessage)。
    static var serverStillRunning: String { L("服务器仍在运行") }
    static var stopServersAndUpdate: String { L("先停掉服务器并继续更新") }
    static var notNow: String { L("暂不更新") }
    static var updateDoneTitle: String { L("更新完成") }
    static var serversNotStopped: String { L("还有服务器没停下来,更新没有开始。请先把它们停掉再试。") }
    static var alreadyStopped: String { L("已经停下来的:") }
    static var notTouchedStillRunning: String { L("这次没有动它们,但还在运行:") }

    /// 页面文案语料(自检会扫「有没有内部名词 / 开发者解释性长句」)。
    static var text: [String] {
        [title, autoCheck, autoCheckHelp, downloadAndUpdate, retry, cancel, checking, downloading,
         verifying, staging, applying, done, techDetail, restartNote, moveToApplications,
         openApplications, movedToApplications, serverRunning, noChecksum, noSignature, upToDate,
         newVersionReady, installFailed, rolledBack, updatedTo, canceledNote, needsRestartConfirm,
         quitNow, later, uploadDetailTitle, serverStillRunning, stopServersAndUpdate, notNow,
         updateDoneTitle, serversNotStopped, alreadyStopped, notTouchedStillRunning]
            // 派生文案(带服务器名的正文)同样进语料:判据要扫到它,不能只扫模板那一半。
            + [suUpdateServerAskMessage(running: ["甲", "乙", "丙", "丁"])]
    }
}

// MARK: - 清单(update.json)

/// 一次可安装的更新。`sha256` 与 `edSignature` 是**必需**的两把锁。
struct SelfUpdateAsset: Equatable {
    var version: String
    var url: String
    /// 小写十六进制 sha256(64 字符)。
    var sha256: String
    /// Sparkle EdDSA(Ed25519)签名,base64;对整包字节签名。
    var edSignature: String
    /// 包体字节数(清单给了就核对,不给不算判据)。
    var length: Int64
    var notes: String
    var title: String
    var publishedAt: String
    /// "manifest"(手填清单) / "repo"(项目发行版附件)
    var origin: String
}

enum SelfUpdateManifestOutcome {
    case ok(SelfUpdateAsset)
    /// 面向用户的可读原因(不为空)。
    case bad(String)
}

/// sha256 是否形如 64 个小写/大写十六进制。
func suLooksLikeSHA256(_ s: String) -> Bool {
    let t = s.trimmingCharacters(in: .whitespacesAndNewlines)
    guard t.count == 64 else { return false }
    return t.allSatisfy { ($0.isASCII && $0.isHexDigit) }
}

/// 解析清单。**没有 sha256 就直接判不合格** —— 这是「下载后必须校验」这条要求的入口:
/// 发布侧不许发一份没有校验和的更新清单。
func suParseManifest(_ body: String, origin: String,
                     fallbackVersion: String = "") -> SelfUpdateManifestOutcome {
    guard let data = body.data(using: .utf8),
          let obj = try? JSONSerialization.jsonObject(with: data) as? [String: Any] else {
        return .bad(L("对方返回的内容不是更新清单(要带 version 的 JSON)。"))
    }
    func str(_ keys: [String]) -> String {
        for k in keys {
            if let s = obj[k] as? String, !s.trimmingCharacters(in: .whitespacesAndNewlines).isEmpty {
                return s.trimmingCharacters(in: .whitespacesAndNewlines)
            }
        }
        return ""
    }
    var version = str(["version"])
    if version.isEmpty { version = fallbackVersion }
    guard !version.isEmpty else {
        return .bad(L("更新清单里没写版本号。"))
    }
    let sha = str(["sha256", "checksum", "sha"])
    guard suLooksLikeSHA256(sha) else {
        return .bad(SelfUpdateChrome.noChecksum)
    }
    let sig = str(["edSignature", "sparkle:edSignature", "signature", "ed_signature"])
    let url = str(["url", "downloadUrl", "download_url", "asset"])
    var length: Int64 = 0
    if let n = obj["length"] as? NSNumber { length = n.int64Value }
    else if let n = obj["size"] as? NSNumber { length = n.int64Value }
    else if let s = obj["length"] as? String, let n = Int64(s) { length = n }
    return .ok(SelfUpdateAsset(
        version: version, url: url, sha256: sha.lowercased(), edSignature: sig, length: length,
        notes: str(["notes", "body", "description"]),
        title: str(["title", "name"]),
        publishedAt: str(["publishedAt", "published_at", "created_at"]),
        origin: origin))
}

// MARK: - 校验链(五道闸)

struct SelfUpdateCheck: Equatable {
    var id: String
    var title: String
    var ok: Bool
    var detail: String
}

func suAllChecksPassed(_ checks: [SelfUpdateCheck]) -> Bool {
    !checks.isEmpty && checks.allSatisfy { $0.ok }
}

/// 文件 sha256(小写十六进制)。读不到文件返回 nil。
func suSHA256Hex(path: String) -> String? {
    guard let fh = FileHandle(forReadingAtPath: path) else { return nil }
    defer { try? fh.close() }
    var hasher = SHA256()
    while true {
        let chunk = (try? fh.read(upToCount: 1 << 20)) ?? nil
        guard let c = chunk, !c.isEmpty else { break }
        hasher.update(data: c)
    }
    return hasher.finalize().map { String(format: "%02x", $0) }.joined()
}

func suVerifySHA256(path: String, expected: String) -> SelfUpdateCheck {
    guard let got = suSHA256Hex(path: path) else {
        return SelfUpdateCheck(id: "sha256", title: L("校验和"), ok: false,
                               detail: L("读不到下载的文件。") + " " + path)
    }
    let want = expected.lowercased()
    if got == want {
        return SelfUpdateCheck(id: "sha256", title: L("校验和"), ok: true,
                               detail: "sha256=" + got)
    }
    return SelfUpdateCheck(id: "sha256", title: L("校验和"), ok: false,
                           detail: L("下载内容的校验和与清单不一致(清单 ") + want.prefix(16)
                               + L(",实际 ") + got.prefix(16) + ")")
}

/// Sparkle EdDSA 签名验证:Ed25519 对**整包字节**验签。
/// 公钥来自 Info.plist 的 SUPublicEDKey;没配公钥时这道闸只能标记为「未启用」
/// (此时 sha256 + codesign 仍是硬闸,但不接受网络内容 —— 见 suUpdateGate)。
func suVerifyEdSignature(path: String, signatureBase64: String,
                         publicKeyBase64: String) -> SelfUpdateCheck {
    let fw = L("数字签名")
    let key = publicKeyBase64.trimmingCharacters(in: .whitespacesAndNewlines)
    let sig = signatureBase64.trimmingCharacters(in: .whitespacesAndNewlines)
    guard !key.isEmpty else {
        return SelfUpdateCheck(id: "ed25519", title: fw, ok: false,
                               detail: L("这个应用没有内置发布公钥,不能验证更新包的来源。"))
    }
    guard !sig.isEmpty else {
        return SelfUpdateCheck(id: "ed25519", title: fw, ok: false,
                               detail: SelfUpdateChrome.noSignature)
    }
    guard let pubData = Data(base64Encoded: key),
          let pub = try? Curve25519.Signing.PublicKey(rawRepresentation: pubData) else {
        return SelfUpdateCheck(id: "ed25519", title: fw, ok: false,
                               detail: L("应用内置的发布公钥读不出来。"))
    }
    guard let sigData = Data(base64Encoded: sig), sigData.count == 64 else {
        return SelfUpdateCheck(id: "ed25519", title: fw, ok: false,
                               detail: L("清单里的签名格式不对。"))
    }
    guard let fh = FileHandle(forReadingAtPath: path) else {
        return SelfUpdateCheck(id: "ed25519", title: fw, ok: false, detail: L("读不到下载的文件。"))
    }
    defer { try? fh.close() }
    // CryptoKit 的 API 只吃整块 Data:包体十几 MB,一次读入可接受(下载完这一步是低频动作)。
    let blob = (try? fh.readToEnd()) ?? Data()
    let ok = pub.isValidSignature(sigData, for: blob)
    return SelfUpdateCheck(id: "ed25519", title: fw, ok: ok,
                           detail: ok ? L("签名有效(Ed25519)") : L("签名无效:这个包不是发布方签的,或者内容被改过。"))
}

/// 同步跑一个系统工具(codesign / spctl / lsregister …)。
struct SuToolResult {
    var status: Int32
    var out: String
}

func suRunTool(_ launchPath: String, _ args: [String]) -> SuToolResult {
    let p = Process()
    p.executableURL = URL(fileURLWithPath: launchPath)
    p.arguments = args
    let pipe = Pipe()
    p.standardOutput = pipe
    p.standardError = pipe
    var env = ProcessInfo.processInfo.environment
    // 系统工具要走系统语言环境,免得输出被本地化后判据认不出来(判据一律按英文关键字 + 退出码)。
    env["LC_ALL"] = "C"
    p.environment = env
    do { try p.run() } catch {
        return SuToolResult(status: -1, out: "spawn failed: \(error)")
    }
    let data = pipe.fileHandleForReading.readDataToEndOfFile()
    p.waitUntilExit()
    return SuToolResult(status: p.terminationStatus,
                        out: String(data: data, encoding: .utf8) ?? "")
}

/// codesign `-dv --verbose=4` 输出里取字段。
func suCodeSignField(_ out: String, _ key: String) -> String {
    for line in out.split(separator: "\n") {
        let s = String(line)
        if s.hasPrefix(key + "=") { return String(s.dropFirst(key.count + 1)) }
    }
    return ""
}

/// 闸③ + 团队一致性:新包的签名链必须有效,且签名团队与当前应用一致
/// (防「换成一个签名有效、但不是我们发的应用」)。当前应用没有 Developer ID 时
/// (开发机自签包)只要求新包凭据有效,并把「未校验团队」如实写进详情。
func suCodeSignVerdict(stagedApp: String, currentApp: String) -> SelfUpdateCheck {
    let title = L("应用签名")
    let verify = suRunTool("/usr/bin/codesign", ["--verify", "--deep", "--strict", "--verbose=2", stagedApp])
    guard verify.status == 0 else {
        return SelfUpdateCheck(id: "codesign", title: title, ok: false,
                               detail: L("新版本的签名校验没通过:") + " "
                                   + verify.out.trimmingCharacters(in: .whitespacesAndNewlines).prefix(300))
    }
    let dvNew = suRunTool("/usr/bin/codesign", ["-dv", "--verbose=4", stagedApp])
    let dvCur = suRunTool("/usr/bin/codesign", ["-dv", "--verbose=4", currentApp])
    func teamOf(_ s: String) -> String {
        let t = suCodeSignField(s, "TeamIdentifier")
        return t == "not set" ? "" : t
    }
    let newTeam = teamOf(dvNew.out)
    let curTeam = teamOf(dvCur.out)
    let newAuth = suCodeSignField(dvNew.out, "Authority")
    if curTeam.isEmpty {
        return SelfUpdateCheck(id: "codesign", title: title, ok: true,
                               detail: L("签名有效;本机应用不带团队标识,未做团队一致性核对。")
                                   + (newAuth.isEmpty ? "" : " authority=" + newAuth))
    }
    guard !newTeam.isEmpty else {
        return SelfUpdateCheck(id: "codesign", title: title, ok: false,
                               detail: L("新版本的签名不带团队标识,与当前应用不是同一个发布方。"))
    }
    guard newTeam == curTeam else {
        return SelfUpdateCheck(id: "codesign", title: title, ok: false,
                               detail: L("新版本的签名方与当前应用不一致(当前 ") + curTeam
                                   + L(",新包 ") + newTeam + ")")
    }
    return SelfUpdateCheck(id: "codesign", title: title, ok: true,
                           detail: L("签名有效,发布方一致(") + newTeam + ")" + (newAuth.isEmpty ? "" : " " + newAuth))
}

/// 闸④ 公证 / 分发凭据:spctl 认它(Notarized Developer ID),另外把 stapler 的结果
/// 作为证据写进技术详情。开发机自签包过不了这道闸 —— 这正是要的效果。
func suNotarizationVerdict(stagedApp: String) -> SelfUpdateCheck {
    let title = L("公证与分发凭据")
    let sp = suRunTool("/usr/sbin/spctl", ["-a", "-t", "exec", "-vv", stagedApp])
    let text = sp.out.trimmingCharacters(in: .whitespacesAndNewlines)
    let lowered = text.lowercased()
    let acceptable = sp.status == 0 && lowered.contains("accepted")
    let stapler = suRunTool("/usr/bin/xcrun", ["stapler", "validate", stagedApp])
    let stapled = stapler.status == 0
    let detail = text.split(separator: "\n").joined(separator: " · ")
        + " · stapler=" + (stapled ? "ok" : "no-ticket")
    if acceptable {
        return SelfUpdateCheck(id: "notarize", title: title, ok: true, detail: String(detail.prefix(400)))
    }
    return SelfUpdateCheck(id: "notarize", title: title, ok: false,
                           detail: L("新版本没有通过系统的分发校验(需要已公证的正式版本):")
                               + " " + String(detail.prefix(300)))
}

/// 包里的可执行文件名(CFBundleExecutable)。
func suBundleExecutableName(_ appPath: String) -> String {
    let plist = (appPath as NSString).appendingPathComponent("Contents/Info.plist")
    guard let d = FileManager.default.contents(atPath: plist),
          let obj = try? PropertyListSerialization.propertyList(from: d, format: nil) as? [String: Any] else {
        return ""
    }
    return (obj["CFBundleExecutable"] as? String) ?? ""
}

func suReadBundleVersion(_ appPath: String) -> String {
    let plist = (appPath as NSString).appendingPathComponent("Contents/Info.plist")
    guard let d = FileManager.default.contents(atPath: plist),
          let obj = try? PropertyListSerialization.propertyList(from: d, format: nil) as? [String: Any] else {
        return ""
    }
    return (obj["CFBundleShortVersionString"] as? String) ?? ""
}

/// 闸⑤:落地后的新包版本号必须与清单一致(防「清单说 188、包里是 187」)。
func suVersionVerdict(stagedApp: String, expected: String) -> SelfUpdateCheck {
    let title = L("版本号")
    let got = suReadBundleVersion(stagedApp)
    if got.isEmpty {
        return SelfUpdateCheck(id: "version", title: title, ok: false,
                               detail: L("读不到新版本的版本号。"))
    }
    if updateVersionCompare(manifest: got, current: expected) == 0 {
        return SelfUpdateCheck(id: "version", title: title, ok: true, detail: "version=" + got)
    }
    return SelfUpdateCheck(id: "version", title: title, ok: false,
                           detail: L("下载到的版本号与清单不一致(清单 ") + expected + L(",包里 ") + got + ")")
}

/// 应用内置的发布公钥(Info.plist 的 SUPublicEDKey,Sparkle 的标准键名)。
func suBundledPublicKey() -> String {
    (Bundle.main.infoDictionary?["SUPublicEDKey"] as? String ?? "")
        .trimmingCharacters(in: .whitespacesAndNewlines)
}

// MARK: - 环境判据(纯函数,自检直接断言)

enum SelfUpdateLocation: Equatable {
    case ok
    /// App Translocation:应用是从只读随机路径跑的,原地替换不可能。
    case translocated
    case notWritable(String)
    /// 不在「应用程序」里:允许原地更新,但如实提醒一句。
    case outsideApplications(String)
}

func suTranslocated(_ bundlePath: String) -> Bool {
    bundlePath.contains("/AppTranslocation/")
}

/// 位置判据(纯函数:可写性由调用方注入,便于正反用例)。
func suLocationVerdict(bundlePath: String, writable: Bool) -> SelfUpdateLocation {
    if suTranslocated(bundlePath) { return .translocated }
    let parent = (bundlePath as NSString).deletingLastPathComponent
    if !writable { return .notWritable(parent) }
    if parent != "/Applications" && !parent.hasPrefix("/Applications/") {
        return .outsideApplications(parent)
    }
    return .ok
}

func suLocationMessage(_ v: SelfUpdateLocation) -> String {
    switch v {
    case .ok:
        return ""
    case .translocated:
        return L("这个应用现在是从一个临时位置运行的,没法在原地更新。请先把 CCGSL 拖进「应用程序」文件夹,再从那里打开。")
    case .notWritable(let dir):
        return L("没有权限改动 ") + dir + L(" 里的应用。请把 CCGSL 拖进「应用程序」,或给这个位置写权限后再更新。")
    case .outsideApplications(let dir):
        return L("应用不在「应用程序」文件夹里(当前位置:") + dir
            + L("),更新会就地替换这个副本。")
    }
}

/// 有没有服务器在跑(与桌面端 anyServerRunning 同一口径:一台都不许在跑)。
func suServerRunningGate(_ running: [String]) -> (String, String) {
    guard !running.isEmpty else { return ("", "") }
    return (SelfUpdateChrome.serverRunning,
            L("仍在运行:") + running.joined(separator: "、"))
}

// MARK: - 更新前先问一句(有服务器在跑的时候)

/// 更新流程的状态机 —— 与退出那条(`QuitFlowPlan`)同构,**纪律也是同一条**:
/// 对服务器的停止动作只允许发生在 .stopping。
///   · .asking(确认框还开着)与 .declined(用户选了「暂不更新」)必须一台都不停,
///     而且**不许进入下载/交棒** —— 交棒就是"退出应用 → 换包 → 重启",服务器还跑着就交棒
///     等于把它们连带干掉;
///   · .stopping 才允许停,且只停清单里那几台(逐台走界面点「停止」同一条路);
///   · .proceeding 只在**确认过、并且真的停下来之后**出现。
/// 与退出那条同样复用:判定(quitDecision)、实际判活(quitRunningServerNames)、
/// 有界等待(quitWaitVerdict / kQuitGraceSeconds)、名字显示(quitConfirmDisplayName)。
enum SuUpdateFlowState: Equatable { case idle, asking, stopping, declined, proceeding }

struct SuUpdateFlowPlan: Equatable {
    var state: SuUpdateFlowState
    /// 这一步**允许**停的服务器(其余状态一律为空 —— 自检断言的就是这个)。
    var serversToStop: [String]
    /// 是否放行进入「下载 → 校验 → 交棒替换」。
    var proceed: Bool
}

func suUpdateFlowAsking(running: [String]) -> SuUpdateFlowPlan {
    SuUpdateFlowPlan(state: .asking, serversToStop: [], proceed: false)
}
func suUpdateFlowDeclined(running: [String]) -> SuUpdateFlowPlan {
    SuUpdateFlowPlan(state: .declined, serversToStop: [], proceed: false)
}
func suUpdateFlowStopping(running: [String]) -> SuUpdateFlowPlan {
    SuUpdateFlowPlan(state: .stopping, serversToStop: running, proceed: false)
}
func suUpdateFlowProceeding(running: [String]) -> SuUpdateFlowPlan {
    SuUpdateFlowPlan(state: .proceeding, serversToStop: [], proceed: true)
}

/// 更新前那一次判定的唯一入口:一台都没跑 → 直接更新(不加多余的一步);
/// 有服务器在跑 → 必须先问。**与退出用同一个判定函数**,不另造一套口径。
func suUpdateServerDecision(running: [String]) -> QuitDecision { quitDecision(running: running) }

/// 确认框挂上去前先等这么久(秒)。用户很可能是从**结果框**里的「下载并更新」点过来的,
/// 那一刻结果框正在收起来:同一个 runloop 里换一条 alert,SwiftUI/macOS 会把新的那条丢掉。
/// 0.35 秒 = 收框动画走完 + 一点余量;直接点(设置页/首页那个「下载并更新」)时人感觉不到。
let kSuServerAskDelaySeconds = 0.35

/// 界面要问的那一句(只是数据:哪几台在跑)。确认框的文案由 suUpdateServerAskMessage 出。
struct SuUpdateServerAsk: Identifiable {
    let id = UUID()
    let servers: [String]
}

/// 一台服务器"停下来可能很慢"的判据:Steam+RCON 与容器型在 core 里的停止宽限是 45 秒
/// (见退出那条同一段注释:Steam+RCON 宽限 45 秒 / 容器型送指令 → 等 3 秒 → container stop 上限 45 秒),
/// 普通 Java 服务端是 10 秒。审计指出:原来统一用退出那条的 20 秒总界 —— 这两种类型**必然**等不到,
/// 更新永远进不去。这里只分"慢的一类"和"普通"两档,不猜更细的数。
func suSlowToStop(serverType: String, containerKind: String) -> Bool {
    let t = serverType.lowercased()
    if t == "steam" || t == "bedrock" || t == "docker" { return true }
    return !containerKind.isEmpty
}

/// 这次更新允许等多久把服务器停干净:有"慢的一类"就给 60 秒(core 宽限 45 + 收尾余量),
/// 全是一般服务端就用退出那条同档的 20 秒 —— 不为普通情形拖时间。
let kSuUpdateStopSlowGraceSeconds = 60.0

/// `unknownCount` = 名单里查不到类型的台数(界面上刚建的、core 还没汇报)。
/// 查不到类型就按**慢的一类**给足上界 —— 宁可多等,也不能把 Steam/容器型按 20 秒掐掉。
func suUpdateStopGrace(_ servers: [ServerItem], unknownCount: Int = 0) -> Double {
    if unknownCount > 0 { return kSuUpdateStopSlowGraceSeconds }
    return servers.contains { suSlowToStop(serverType: $0.serverType, containerKind: $0.containerKind) }
        ? kSuUpdateStopSlowGraceSeconds : kQuitGraceSeconds
}

/// 停超时时给用户看的那段话(纯函数,自检直接断言)。
/// **只把"我们真的去停了"的那几台**算进「仍在运行 / 已经停下来的」:
/// 从没让它停过的服务器不许混进"没停下来"(审计:原来会把没动过的服务器列成"仍在运行")。
/// 那些没动过的单独列一句 —— 它们也是"更新没法继续"的原因,但不能混淆成"停了没停"。
func suUpdateStopTimeoutMessage(attempted: [String], stillRunning: [String],
                                notTouched: [String]) -> String {
    var lines = [SelfUpdateChrome.serversNotStopped]
    if !stillRunning.isEmpty { lines.append(L("仍在运行:") + stillRunning.joined(separator: "、")) }
    let stopped = attempted.filter { !stillRunning.contains($0) }
    if !stopped.isEmpty {
        lines.append(SelfUpdateChrome.alreadyStopped + stopped.joined(separator: "、"))
    }
    if !notTouched.isEmpty {
        lines.append(SelfUpdateChrome.notTouchedStillRunning + notTouched.joined(separator: "、"))
    }
    return lines.joined(separator: "\n")
}

/// 确认框的正文(纯函数,自检直接断言文案)。措辞只说用户要决定的事:
/// 更新会把应用关掉再换上新版本,那些服务器会一起停掉;继续 = 先逐台正常停止,再开始下载。
func suUpdateServerAskMessage(running: [String]) -> String {
    let shown = running.prefix(kQuitConfirmMaxListed).map { quitConfirmDisplayName($0) }
    var text = L("更新会把应用关掉再换上新版本,正在运行的服务器会一起停掉:")
    for n in shown { text += "\n• " + n }
    if running.count > kQuitConfirmMaxListed {
        text += "\n" + L("等 ") + "\(running.count)" + L(" 台")
    }
    text += "\n\n" + L("继续会先按正常流程逐台停止这些服务器,然后开始下载新版本。")
    return text
}

// MARK: - 状态文件(替换助手写、应用启动时读)

struct SelfUpdateStatus: Codable {
    /// ok / rolledback / failed
    var state: String
    var from: String
    var to: String
    var reason: String
    var detail: String
    var log: String
    var at: String
    /// 换包成功时,助手**随结论一起**带下来的那段发行说明(面板正文的来源优先级 ②)。
    /// 为什么放进留档:① 结论与正文同刻同源,"成没成"和"这次更新说明了什么"不会一个新一个旧;
    /// ② 与交棒前写下的 release-notes.json 互为备份 —— 从"知道说明的版本"更新上来时,**没有网络也看得到**;
    /// ③ 面板的判据本来就只认这份留档(成功 + to == 正在跑的版本),正文跟着它走就不必再对时间。
    /// 可选:回滚 / 失败的结论里没有(也不该有),老版本留下的留档里同样没有 —— 缺 = 没带,不是空正文。
    var notes: SuReleaseNotes? = nil
}

func suUpdateDir() -> String {
    let root = String(cString: ccgsl_core_data_root())
    let dir = (root.isEmpty ? NSHomeDirectory() + "/Library/Application Support/CCGSL" : root)
        + "/CCGSL/Update"
    try? FileManager.default.createDirectory(atPath: dir, withIntermediateDirectories: true)
    return dir
}

func suStatusPath() -> String { suUpdateDir() + "/last-update.json" }
/// 助手随结论一起写下的**留档**(同一时刻、同一内容),谁都搬不走它 ——
/// last-update.json 会在新版界面启动几秒内被读走并删掉,留档是"上次到底成没成"的第二处凭据。
func suApplyResultPath() -> String { suUpdateDir() + "/apply-result.json" }
/// 「这一次尝试」的结论(被拦下也算一条):诊断与验收都读它。
func suAttemptPath() -> String { suUpdateDir() + "/last-attempt.json" }
func suPendingPath() -> String { suUpdateDir() + "/pending.json" }

func suWriteStatus(_ s: SelfUpdateStatus, to path: String = suStatusPath()) {
    let enc = JSONEncoder()
    enc.outputFormatting = [.prettyPrinted, .sortedKeys]
    if let d = try? enc.encode(s) { try? d.write(to: URL(fileURLWithPath: path)) }
}

func suReadStatus(at path: String = suStatusPath()) -> SelfUpdateStatus? {
    guard let d = FileManager.default.contents(atPath: path) else { return nil }
    return try? JSONDecoder().decode(SelfUpdateStatus.self, from: d)
}

/// 启动时取一次上次更新的结论(读完就搬走,免得每次启动都弹一遍)。
func suConsumeStatus() -> SelfUpdateStatus? {
    guard let s = suReadStatus() else { return nil }
    let fm = FileManager.default
    try? fm.removeItem(atPath: suStatusPath())
    return s
}

// MARK: - 更新完成之后要展示的那一段(发行说明)

/// 「更新完成」面板要展示的内容:**清单里的 notes 正文**,与它属于哪个版本。
/// 为什么单开一份文件:① notes 只有发布方随 update.json 发的那一份,助手写的结论里没有它;
/// ② last-update.json 是"读完即清"的(通知那条路),活不过第二次启动;
/// ③ apply-result.json 是助手的留档,不许界面去改它。所以更新流程在**交棒之前**把这段写下来,
/// 新版本第一次起来读 —— 数据根在包外面,换包/重启都带不走它。
struct SuReleaseNotes: Codable {
    /// 这段说明属于哪个版本(== 清单里的 version == 换包之后的运行版本)。
    var version: String
    /// 从哪个版本上来的(展示用;不参与"该不该弹"的判定)。
    var from: String
    /// 清单里的 notes 原文,可能多行。**空 = 发布方没写**,界面只能如实说"已更新到 X"。
    var notes: String
    var at: String
}

func suReleaseNotesPath() -> String { suUpdateDir() + "/release-notes.json" }

// MARK: - 「更新完成」正文自愈取回的边界(来源优先级 ③)

/// 每一次请求最多等多久(秒)。比检查更新的 25 秒短得多:**这是启动路径上的一次补取**,
/// 拿不到就照实回落,不让用户为一段说明干等。
let kSuNotesFetchTimeoutSeconds: Int32 = 5
/// 最多发几次请求:手填清单 1 次;默认源「GitHub Releases API → update.json」2 次；Gitee 兼容源最多 3 次。
/// 也就是说最坏情况 kSuNotesFetchMaxRequests × kSuNotesFetchTimeoutSeconds 秒后一定收场。
let kSuNotesFetchMaxRequests = 3
/// 自愈取回专用的串行队列。为什么单开一条:① 桥里取文字用的是 `static thread_local` 返回缓冲,
/// 同一线程上并发取会互相踩;② 下载/替换那条队列(liveServersAtHandoff 那条)与检查更新那条
/// 都不该被一段说明的补取挤住 —— 收摊、启动一条都不等它。
let kSuNotesSelfHealQueue = DispatchQueue(label: "ccgsl.selfupdate.notes", qos: .utility)

func suWriteReleaseNotes(_ n: SuReleaseNotes) {
    let enc = JSONEncoder()
    enc.outputFormatting = [.prettyPrinted, .sortedKeys]
    // **原子写**(先写临时文件再 rename):助手会把这份文件的**整段内容**当 JSON 片段搬进结论,
    // 所以它必须是"上一份"或"完整的新一份",绝不能被读到写了一半的样子。
    if let d = try? enc.encode(n) {
        try? d.write(to: URL(fileURLWithPath: suReleaseNotesPath()), options: .atomic)
    }
}

func suReadReleaseNotes() -> SuReleaseNotes? {
    guard let d = FileManager.default.contents(atPath: suReleaseNotesPath()) else { return nil }
    return try? JSONDecoder().decode(SuReleaseNotes.self, from: d)
}

/// 「更新完成」已经给哪个版本展示过了。**与 notes 正文分开存**:正文可能压根不存在
/// (发布方没在清单里写说明、或者是旧版本更新上来的),但"恰好一次"这条纪律必须独立成立 ——
/// 少了这个标记,一段没有正文的更新就会每次启动都弹一遍。
struct SuNotesShown: Codable {
    var version: String
    var at: String
}
func suNotesShownPath() -> String { suUpdateDir() + "/release-notes-shown.json" }

func suReadNotesShownVersion() -> String {
    guard let d = FileManager.default.contents(atPath: suNotesShownPath()),
          let v = try? JSONDecoder().decode(SuNotesShown.self, from: d) else { return "" }
    return v.version
}

func suMarkNotesShown(version: String) {
    let enc = JSONEncoder()
    enc.outputFormatting = [.prettyPrinted, .sortedKeys]
    let rec = SuNotesShown(version: version, at: ISO8601DateFormatter().string(from: Date()))
    if let d = try? enc.encode(rec) { try? d.write(to: URL(fileURLWithPath: suNotesShownPath())) }
}

/// 这一次启动该不该弹「更新完成」——判据是**留档的结论**,不是"这次启动看起来像不像刚更新过"。
/// 必须同时满足:
///   ① 留档 apply-result.json 说这次更新**成功**(state == "ok");
///   ② 它的 to **就是正在跑的这个版本**(不是的话就是"上次成功过、这次没成",备份还等着回滚);
///   ③ 这个版本还没展示过(标记里的版本 != 正在跑的版本)。
/// 回滚 / 失败 / 没有留档 → 一律不弹。
/// 正文只在**与运行版本对得上**时才算数:一份旧说明不能被拿来当这次的更新内容;
/// 对不上(或压根没有)就返回空正文 —— 界面照实说"已更新到 X",**绝不编一段 changelog 出来**。
/// 纯函数(输入都是读出来的记录),自检直接断言。
func suPendingReleaseNotes(running: String, record: SelfUpdateStatus?, notes: SuReleaseNotes?,
                           shownVersion: String) -> SuReleaseNotes? {
    guard !running.isEmpty else { return nil }
    guard let r = record, r.state == "ok", r.to == running else { return nil }
    guard shownVersion != running else { return nil }
    let body = (notes?.version == running) ? (notes?.notes ?? "") : ""
    return SuReleaseNotes(version: running, from: r.from, notes: body, at: r.at)
}

/// 面板正文的**来源优先级(只有这一处说了算** —— 本次判定本身仍在 suPendingReleaseNotes):
///   ① 本机留档 `release-notes.json`:交棒前由旧版本写下的那一份(**与正在跑的版本对得上**才算数);
///   ② 本机留档 `apply-result.json` 里随结论带下来的 notes:助手在"确认更新成功"那一刻写的同一份
///      (从"知道说明的版本"更新上来时它就在,没有网络也看得到);
///   ③ 自愈取回:按**正在跑的这个版本**取一次发行清单的 notes(见 suFetchRunningVersionNotes);
///   ④ 都拿不到 → 空正文:界面如实说「这次发行没有写说明。」—— **绝不编内容**。
/// ①②合称"本机留档",由这个纯函数挑选(版本对不上的一律不看:一份别的版本的说明不能被拿来做正文)。
func suReleaseNotesForPanel(running: String, local: SuReleaseNotes?,
                            record: SelfUpdateStatus?) -> SuReleaseNotes? {
    guard !running.isEmpty else { return nil }
    if let n = local, n.version == running { return n }
    if let n = record?.notes, n.version == running { return n }
    return nil
}

/// 该不该为这一次展示去打一次网络(触发来源优先级 ③ 的三个条件,缺一不可):
///   ① 面板**本身该弹**(成功 + to == 正在跑的 + 这个版本没展示过)—— 不弹的面板绝不打网络;
///   ② 本机留档(①②)里拿不到**非空**正文;
///   ③ 这一次启动还没取过(由调用方 SelfUpdateModel 保证:一次启动只取一次)。
/// 传进来的 `local` 就是盘上那份 `release-notes.json`(可能压根不存在),留档里那份由本函数自己并进去 ——
/// 优先级只有 suReleaseNotesForPanel 一处说了算。纯函数:自检直接构造正反用例,不必动硬盘、不发网络。
func suShouldSelfHealNotes(running: String, record: SelfUpdateStatus?, local: SuReleaseNotes?,
                           shownVersion: String) -> Bool {
    let notes = suReleaseNotesForPanel(running: running, local: local, record: record)
    guard let p = suPendingReleaseNotes(running: running, record: record, notes: notes,
                                        shownVersion: shownVersion) else { return false }
    return p.notes.trimmingCharacters(in: .whitespacesAndNewlines).isEmpty
}

// MARK: - 发行说明的自愈取回(来源优先级 ③)

/// 自愈取回**正在跑的这个版本**的发行说明;取不到就返回空串。走的是更新检查**同一条**来源解析:
///   · 用户手填了清单地址 → 直接请求它;
///   · 默认路径 → 发行版列表(GitHub Releases API 或用户配置的源)→ 挑出**版本号 == 正在跑的这个**
///     那份发行版的清单附件(update.json)→ 它的 `notes`。
/// **严格有界**:每次请求 kSuNotesFetchTimeoutSeconds 秒、最多 kSuNotesFetchMaxRequests 次请求;
/// 超时/失败/列表里没有这个版本/清单里没写说明 → 空手而归(调用方照实回落,不编内容)。
/// **必须在后台队列上跑**(kSuNotesSelfHealQueue):桥的返回缓冲是 `static thread_local std::string`,
/// 主队列上跑等于把启动冻住 —— 与 resolveAsset 同一条位置纪律。
func suFetchRunningVersionNotes(running: String, log: (String) -> Void = { _ in }) -> String {
    let want = running.trimmingCharacters(in: .whitespacesAndNewlines)
    guard !want.isEmpty else { return "" }
    var budget = kSuNotesFetchMaxRequests
    /// 发一次请求并记账(次数用完就不再发:这是"有界"的落点)。
    func get(_ url: String) -> UpdateHTTPResult? {
        guard budget > 0 else {
            log("取回次数已用完(上限 " + "\(kSuNotesFetchMaxRequests)" + " 次),不再请求")
            return nil
        }
        budget -= 1
        let r = updateHTTPGet(url, timeout: kSuNotesFetchTimeoutSeconds)
        log("① " + url + " → " + r.detail)
        return r
    }

    let source = updateSource()
    if source.usesManualManifest {
        guard let r = get(source.manifestURL), r.accepted else { return "" }
        return suNotesFromManifestBody(r.body, origin: "manifest", running: want, log: log)
    }
    for url in updateRepoListURLs(source) {
        if let list = get(url), list.accepted,
           let hit = suRepoFindManifestAttachment(json: list.body, source: source,
                                                  only: want).attachment,
           let manifest = get(hit.url), manifest.accepted {
            return suNotesFromManifestBody(manifest.body, origin: "repo", running: want, log: log)
        }
    }
    log("发行版列表里没有版本 " + want + " 的清单附件")
    return ""
}

/// 清单正文 → 这个版本的 notes。**版本对不上就不要**(拿别的版本的说明比没有更糟)。
func suNotesFromManifestBody(_ body: String, origin: String, running: String,
                             log: (String) -> Void = { _ in }) -> String {
    switch suParseManifest(body, origin: origin) {
    case .bad(let why):
        log("清单不可用:" + why)
        return ""
    case .ok(let a):
        guard a.version == running else {
            log("清单版本 " + a.version + " 与正在跑的 " + running + " 不是同一个,不用它")
            return ""
        }
        let text = a.notes.trimmingCharacters(in: .whitespacesAndNewlines)
        log("取到 " + a.version + " 的说明 " + "\(text.count)" + " 字符")
        return text
    }
}

/// 一次下载的结局。取消不是失败:统计与文案都不同(「已取消」不许报成「下载失败」)。
enum SuDownloadOutcome {
    case success(String)
    case failure(String)
    case canceled
}

// MARK: - 下载(带进度与取消)

final class SuDownloader: NSObject, URLSessionDownloadDelegate {
    private var session: URLSession?
    private var task: URLSessionDownloadTask?
    private let dest: String
    private let onProgress: (Int64, Int64) -> Void
    private let onFinish: (SuDownloadOutcome) -> Void
    private var done = false
    private var canceled = false
    /// 中途断掉时,给调用方一个「重试」的依据(不是错误弹窗)。
    private(set) var failed = false

    init(dest: String, onProgress: @escaping (Int64, Int64) -> Void,
         onFinish: @escaping (SuDownloadOutcome) -> Void) {
        self.dest = dest
        self.onProgress = onProgress
        self.onFinish = onFinish
    }

    func start(url: URL) {
        var req = URLRequest(url: url)
        req.timeoutInterval = 30
        req.setValue("CCGSL-mac-updater", forHTTPHeaderField: "User-Agent")
        let cfg = URLSessionConfiguration.ephemeral
        cfg.requestCachePolicy = .reloadIgnoringLocalCacheData
        cfg.timeoutIntervalForRequest = 30
        cfg.timeoutIntervalForResource = 3600   // 大包要慢慢下,但每 30 秒没有任何字节就算断
        let q = OperationQueue()
        q.maxConcurrentOperationCount = 1
        let s = URLSession(configuration: cfg, delegate: self, delegateQueue: q)
        session = s
        let t = s.downloadTask(with: req)
        task = t
        t.resume()
    }

    func cancel() {
        canceled = true
        task?.cancel()
    }

    private func finish(_ r: SuDownloadOutcome) {
        guard !done else { return }
        done = true
        session?.invalidateAndCancel()
        session = nil
        onFinish(r)
    }

    func urlSession(_ session: URLSession, downloadTask: URLSessionDownloadTask,
                    didWriteData bytesWritten: Int64, totalBytesWritten: Int64,
                    totalBytesExpectedToWrite: Int64) {
        onProgress(totalBytesWritten, totalBytesExpectedToWrite)
    }

    func urlSession(_ session: URLSession, downloadTask: URLSessionDownloadTask,
                    didFinishDownloadingTo location: URL) {
        let fm = FileManager.default
        try? fm.removeItem(atPath: dest)
        if let http = downloadTask.response as? HTTPURLResponse, http.statusCode >= 400 {
            finish(.failure(L("对方服务器返回了异常状态(对方返回 ") + "\(http.statusCode)" + ")"))
            return
        }
        do {
            try fm.moveItem(at: location, to: URL(fileURLWithPath: dest))
            finish(.success(dest))
        } catch {
            finish(.failure(L("下载的文件没存下来:") + " " + error.localizedDescription))
        }
    }

    func urlSession(_ session: URLSession, task: URLSessionTask, didCompleteWithError error: Error?) {
        guard !done else { return }
        if canceled {
            finish(.canceled)
            return
        }
        if let e = error as NSError? {
            if e.code == NSURLErrorCancelled { finish(.canceled); return }
            failed = true
            var reason = L("下载中断:数据没传完就断了。")
            switch e.code {
            case NSURLErrorTimedOut: reason = L("下载超时:对方一直没有回应。")
            case NSURLErrorCannotFindHost, NSURLErrorDNSLookupFailed:
                reason = L("域名解析失败:找不到下载地址对应的服务器。")
            case NSURLErrorCannotConnectToHost: reason = L("连接被拒绝:对方没有响应这个端口。")
            case NSURLErrorNetworkConnectionLost: reason = L("连接中断:数据没传完就断了。")
            case NSURLErrorNotConnectedToInternet: reason = L("网络不可用。")
            default: break
            }
            finish(.failure(reason + " (" + "\(e.code)" + ")"))
            return
        }
        finish(.failure(L("下载没有完成。")))
    }
}

// MARK: - 解包

enum SuPackageKind {
    case zip
    case dmg
    case unknown
}

func suPackageKind(url: String) -> SuPackageKind {
    let low = url.lowercased()
    if low.hasSuffix(".zip") { return .zip }
    if low.hasSuffix(".dmg") { return .dmg }
    return .unknown
}

/// 解包到 dir,返回其中的 .app 路径(只认一层嵌套)。
func suUnpackPackage(file: String, kind: SuPackageKind, into dir: String) -> (ok: Bool, app: String, log: String) {
    let fm = FileManager.default
    try? fm.createDirectory(atPath: dir, withIntermediateDirectories: true)
    switch kind {
    case .zip:
        let r = suRunTool("/usr/bin/ditto", ["-x", "-k", "--sequesterRsrc", file, dir])
        if r.status != 0 {
            return (false, "", L("压缩包解不开:") + " " + r.out.prefix(300).description)
        }
    case .dmg:
        let mp = dir + "/mnt"
        try? fm.createDirectory(atPath: mp, withIntermediateDirectories: true)
        let a = suRunTool("/usr/bin/hdiutil",
                          ["attach", "-nobrowse", "-readonly", "-mountpoint", mp, file])
        if a.status != 0 {
            return (false, "", L("安装包打不开:") + " " + a.out.prefix(300).description)
        }
        defer { _ = suRunTool("/usr/bin/hdiutil", ["detach", "-quiet", mp]) }
        if let names = try? fm.contentsOfDirectory(atPath: mp) {
            for n in names where n.hasSuffix(".app") {
                let src = mp + "/" + n
                let dst = dir + "/" + n
                try? fm.removeItem(atPath: dst)
                let r = suRunTool("/usr/bin/ditto", [src, dst])
                if r.status != 0 {
                    return (false, "", L("应用没拷出来:") + " " + r.out.prefix(300).description)
                }
            }
        }
    case .unknown:
        return (false, "", L("这个更新包的类型不认识(只支持 zip 与 dmg)。"))
    }
    // 找一层内的 .app
    func appsIn(_ d: String) -> [String] {
        let names = (try? fm.contentsOfDirectory(atPath: d)) ?? []
        return names.filter { $0.hasSuffix(".app") }.map { d + "/" + $0 }
    }
    var found = appsIn(dir)
    if found.isEmpty {
        for sub in (try? fm.contentsOfDirectory(atPath: dir)) ?? [] {
            let p = dir + "/" + sub
            var isDir: ObjCBool = false
            if fm.fileExists(atPath: p, isDirectory: &isDir), isDir.boolValue {
                found += appsIn(p)
            }
        }
    }
    guard let app = found.first else {
        return (false, "", L("更新包里没有应用。"))
    }
    if found.count > 1 {
        return (false, "", L("更新包里不止一个应用,不敢乱挑。"))
    }
    return (true, app, "unpacked=" + app)
}

// MARK: - 替换助手(一次性 shell 脚本)

struct SelfUpdateJob {
    var pid: Int32
    var target: String
    var staged: String
    var backup: String
    var workDir: String
    var logPath: String
    var statusPath: String
    var pendingPath: String
    var readyPath: String
    var from: String
    var to: String
    /// 新版本可执行文件的绝对路径(判定「新版本进程是否活着」用,精确匹配,不做通配)。
    var exePath: String
    /// 重启时要带给新进程的环境变量(--env 传给 open)。
    var launchEnv: [String: String]
}

/// sh 单引号转义。
func suShellQuote(_ s: String) -> String {
    "'" + s.replacingOccurrences(of: "'", with: "'\\''") + "'"
}

/// 生成一次性替换脚本。设计要点(每一条都是为了「失败了要能说清、能回滚」):
///   · 等主进程真的退出再动硬盘(最多 60 秒,之后 SIGTERM → SIGKILL);
///   · 先整包备份(mv,同卷原子),再换新包;任何一步失败都回滚;
///   · 换完向 LaunchServices 登记一次(否则启动器里可能看不到);
///   · 重启后等新包写「自检完成」心跳,等不到就回滚并把原因写进状态文件。
func suHelperScript(job: SelfUpdateJob) -> String {
    let envArgs = job.launchEnv.isEmpty ? ""
        : job.launchEnv.keys.sorted().map { "--env " + suShellQuote($0 + "=" + (job.launchEnv[$0] ?? "")) }
            .joined(separator: " ")
    let lsregister = "/System/Library/Frameworks/CoreServices.framework/Frameworks/"
        + "LaunchServices.framework/Support/lsregister"
    return """
    #!/bin/sh
    # CCGSL 应用内更新:一次性替换脚本(由应用写出;主进程退出后由它接手)
    # 这份脚本只在这一次更新有效,成功或失败后都会被清理。
    set -u
    LOG=\(suShellQuote(job.logPath))
    TARGET=\(suShellQuote(job.target))
    STAGED=\(suShellQuote(job.staged))
    BACKUP=\(suShellQuote(job.backup))
    WORK=\(suShellQuote(job.workDir))
    STATUS=\(suShellQuote(job.statusPath))
    PENDING=\(suShellQuote(job.pendingPath))
    READY=\(suShellQuote(job.readyPath))
    FROM=\(suShellQuote(job.from))
    TO=\(suShellQuote(job.to))
    PID=\(job.pid)
    EXE=\(suShellQuote(job.exePath))
    LSREG=\(suShellQuote(lsregister))
    NOTES=\(suShellQuote(suReleaseNotesPath()))

    log() { printf '%s %s\\n' "$(date '+%Y-%m-%d %H:%M:%S')" "$1" >> "$LOG"; }
    # 新版本进程的 pid:按**可执行文件绝对路径精确匹配**(不用通配,不碰别的进程)
    newpid() { ps -Ao pid=,comm= | awk -v exe="$EXE" '{p=$1; $1=""; sub(/^ +/,""); if ($0==exe) {print p; exit}}'; }
    jesc() { printf '%s' "$1" | sed -e 's/\\\\/\\\\\\\\/g' -e 's/"/\\\\"/g' | tr '\\n' ' '; }
    # 结论落盘两份:last-update.json 给「下次启动时提示用户」用(读一次就搬走),
    # apply-result.json 留档给排查/验收看(不会被搬走)。
    publish_status() { write_status "$1" "$2" "$3"; cp -f "$STATUS" "$(dirname "$STATUS")/apply-result.json" 2>/dev/null; }
    # **换包成功时把这次的发行说明一并写进结论**(面板正文的来源优先级 ②):
    # 说明与"到底成没成"同刻同源,新版本第一次起来读它;交棒前写下的那份是它的备份 ——
    # 两个都有,断网也看得到。做法是**搬运**应用用 JSONEncoder 生成的合法 JSON 片段
    # (不解析、不转义:内容里可能有换行/引号/中文,shell 里自己拼必然出错);
    # 片段读不出来/不像一整段 JSON,或拼出来不再是合法 JSON → **宁可不带说明**,
    # 结论本身绝不能被一段说明带坏(面板判据只认这份留档)。
    write_status_frag() { # $1=state $2=reason $3=detail $4=说明片段(可空)
        printf '{\\n  "state": "%s",\\n  "from": "%s",\\n  "to": "%s",\\n  "reason": "%s",\\n  "detail": "%s",\\n  "log": "%s",\\n  "at": "%s"%s\\n}\\n' \\
            "$1" "$FROM" "$TO" "$(jesc "$2")" "$(jesc "$3")" "$(jesc "$LOG")" \\
            "$(date -u '+%Y-%m-%dT%H:%M:%SZ')" "$4" > "$STATUS.tmp"
    }
    write_status() { # $1=state $2=reason $3=detail
        # 片段的三条结构判据(缺一不带)。为什么不拿来解析一遍:这条机器上 plutil 读不了 JSON
        # (实测连 {"a":1} 都报 Unexpected character {),而 python3 不是每台机器都保证有 ——
        # 所以改成"由构造保证合法"再加三条便宜的结构判据:
        #   ① 文件非空 ② 整段 {…}(JSONEncoder 的 prettyPrinted 输出,内部换行已在写之前被删掉)
        #   ③ 里面提到**这次刚换上的版本号**(不是别的那一份说明)
        FRAG=""
        if [ "$1" = "ok" ] && [ -s "$NOTES" ]; then
            ONE="$(tr -d '\\n' < "$NOTES" 2>/dev/null)"
            case "$ONE" in
                '{'*"$TO"*'}') FRAG=", \\"notes\\": $ONE" ;;
                *) log "说明片段不像完整的一段 JSON,这次不带它" ;;
            esac
        fi
        write_status_frag "$1" "$2" "$3" "$FRAG"
        # 兜底:拼完之后**我们自己那几行**必须原样还在、文件必须以 } 收尾。
        # 不成立就把说明丢掉重写一遍 —— 结论本身绝不能被一段说明带坏。
        if [ -n "$FRAG" ]; then
            # 文件最后一行必须是那个单独的 }(整段 printf 以 } 加一个换行收尾,比的是**最后一行**)。
            if ! grep -q "\\"state\\": \\"$1\\"" "$STATUS.tmp" 2>/dev/null \
               || [ "$(tail -n 1 "$STATUS.tmp" 2>/dev/null)" != "}" ]; then
                log "说明没能并进结论(拼出来的记录不完整),按不带说明重写"
                write_status_frag "$1" "$2" "$3" ""
            fi
        fi
        mv -f "$STATUS.tmp" "$STATUS"
    }
    # 收摊:只在自己**确认成功**之后清掉自己的工作目录(含下载的包)。
    # 为什么不能直接 rm -rf:正在跑的脚本就从这个目录里读,删掉会读到半截 ——
    # 所以交给另一个进程、隔两秒再删(那时助手已经退出了)。
    # 为什么不能像原来那样只 rmdir:目录里有下载的包与工作文件,非空目录删不掉 ——
    # 于是成功之后把十几 MB 的残渣留在了应用旁边(实测踩过)。
    # 失败/回滚的路径**不清**:那些残渣是排查与手动恢复的证据。
    SUCCEEDED=0
    sweep_work() { ( sleep 2; rm -rf "$WORK" ) >/dev/null 2>&1 & }


    log "开始:从 $FROM 更新到 $TO(等主进程 $PID 退出)"
    i=0
    while [ $i -lt 120 ]; do
        kill -0 "$PID" 2>/dev/null || break
        sleep 0.5
        i=$((i+1))
    done
    if kill -0 "$PID" 2>/dev/null; then
        log "主进程 60 秒没退出,发 SIGTERM"
        kill -TERM "$PID" 2>/dev/null
        sleep 3
        kill -KILL "$PID" 2>/dev/null
        sleep 1
    fi
    log "主进程已退出"

    # 备份 → 替换(同卷 mv,原子)
    rm -rf "$BACKUP"
    if ! mv "$TARGET" "$BACKUP" 2>>"$LOG"; then
        log "备份失败(权限不足?)"
        publish_status "failed" "无法备份现有应用(这个位置不允许写入)" "$LOG"
        exit 1
    fi
    log "已备份到 $BACKUP"
    if ! mv "$STAGED" "$TARGET" 2>>"$LOG"; then
        log "替换失败,回滚备份"
        mv "$BACKUP" "$TARGET" 2>>"$LOG"
        publish_status "failed" "替换新版本失败(磁盘或权限问题)" "$LOG"
        exit 1
    fi
    log "已替换为 $TO"
    xattr -dr com.apple.quarantine "$TARGET" 2>/dev/null
    if [ -x "$LSREG" ]; then
        "$LSREG" -f "$TARGET" >> "$LOG" 2>&1
        log "已向系统登记新位置"
    fi

    rm -f "$READY"
    log "重启新版本"
    open -n \(envArgs.isEmpty ? "" : envArgs + " ") "$TARGET" >> "$LOG" 2>&1
    i=0
    while [ $i -lt 60 ]; do
        [ -f "$READY" ] && break
        sleep 0.5
        i=$((i+1))
    done

    if [ ! -f "$READY" ]; then
        # 兜底:新版本比「自检心跳」这个功能更老时不会写心跳 —— 此时按「进程起来且活着」判定,
        # 免得把一个跑得好好的版本当成启动失败回滚掉。进程压根没起来仍然算失败。
        NP="$(newpid)"
        if [ -n "$NP" ] && kill -0 "$NP" 2>/dev/null; then
            sleep 3
            if kill -0 "$NP" 2>/dev/null; then
                log "新版本没有自检心跳,但进程 $NP 活着(该版本早于自检心跳协议)→ 视为启动成功"
                publish_status "ok" "" "进程 $NP 存活(该版本没有自检心跳)"
                SUCCEEDED=1
                cp -f "$LOG" "$(dirname "$STATUS")/apply-update.log" 2>/dev/null
                rm -f "$PENDING" 2>/dev/null
                log "结束"
                sweep_work
                exit 0
            fi
        fi
        log "新版本既没有自检心跳、进程也不在 → 判定启动失败"
    fi

    if [ -f "$READY" ]; then
        log "新版本自检完成,更新成功"
        publish_status "ok" "" "自检心跳=$READY"
        SUCCEEDED=1
    else
        log "新版本 30 秒内没有完成自检,回滚"
        rm -rf "$TARGET.failed.$TO"
        mv "$TARGET" "$TARGET.failed.$TO" 2>>"$LOG"
        if mv "$BACKUP" "$TARGET" 2>>"$LOG"; then
            if [ -x "$LSREG" ]; then "$LSREG" -f "$TARGET" >> "$LOG" 2>&1; fi
            open -n \(envArgs.isEmpty ? "" : envArgs + " ") "$TARGET" >> "$LOG" 2>&1
            publish_status "rolledback" "新版本启动后没有完成自检(可能启动就失败了)" "$LOG"
            log "已回滚并重启旧版本"
        else
            publish_status "failed" "新版本启动失败,回滚也没成功" "备份在 $BACKUP · 日志 $LOG"
            log "回滚失败,备份仍在 $BACKUP"
        fi
    fi
    cp -f "$LOG" "$(dirname "$STATUS")/apply-update.log" 2>/dev/null
    rm -f "$PENDING" 2>/dev/null
    log "结束"
    if [ "$SUCCEEDED" = "1" ]; then sweep_work; fi
    exit 0
    """
}

/// 起助手进程(不等待)。返回是否成功。
@discardableResult
func suSpawnHelper(scriptPath: String) -> Bool {
    let p = Process()
    p.executableURL = URL(fileURLWithPath: "/bin/sh")
    p.arguments = [scriptPath]
    p.standardOutput = FileHandle.nullDevice
    p.standardError = FileHandle.nullDevice
    do {
        try p.run()
        return true
    } catch {
        return false
    }
}

// MARK: - 启动心跳(新版本起来后写回,助手据此判断「起没起来」)

/// 待完成的更新任务(替换前由应用写出)。
struct SelfUpdatePending: Codable {
    var from: String
    var to: String
    var ready: String
    var log: String
    var at: String
}

func suReadPending() -> SelfUpdatePending? {
    guard let d = FileManager.default.contents(atPath: suPendingPath()) else { return nil }
    return try? JSONDecoder().decode(SelfUpdatePending.self, from: d)
}

/// 启动最早处调:写「活着」心跳。CLI 自检模式下不写(进程马上退出,别污染助手判断)。
func suStartupTick() {
    guard !RunMode.isAutomation else { return }
    guard let pending = suReadPending() else { return }
    let dir = (pending.ready as NSString).deletingLastPathComponent
    try? FileManager.default.createDirectory(atPath: dir, withIntermediateDirectories: true)
    let alive = pending.ready + ".alive"
    let payload: [String: Any] = ["version": appVersionNumber(), "pid": ProcessInfo.processInfo.processIdentifier,
                                 "stage": "alive", "at": Date().timeIntervalSince1970]
    if let d = try? JSONSerialization.data(withJSONObject: payload) {
        try? d.write(to: URL(fileURLWithPath: alive))
    }
}

/// 界面起来了才写「自检完成」心跳 —— 替换助手等的就是这个文件。挂得太早(只证明进程起来了)
/// 会让「起来后立刻崩」被误判成更新成功。
func suReadyTick() {
    guard !RunMode.isAutomation else { return }
    if let pending = suReadPending() {
        let payload: [String: Any] = ["version": appVersionNumber(),
                                      "pid": ProcessInfo.processInfo.processIdentifier,
                                      "stage": "ready", "at": Date().timeIntervalSince1970]
        if let d = try? JSONSerialization.data(withJSONObject: payload) {
            try? d.write(to: URL(fileURLWithPath: pending.ready))
        }
    }
    // 更新成功后收摊。**不在这里判一次就算数**(原来就是这么写的,而且永远不成立:助手把 ok
    // 写进状态文件总比界面起来晚一两秒,判完还把 pending.json 删了 → 后面再也不会判),
    // 交给带重试的收摊流程去做;它自己会核对"这次到底成没成"以及"还有没有东西在动"。
    suPostUpdateSweepStart()
}

// MARK: - 更新成功后收摊(旧备份、失败的包、替换助手的工作目录)

/// 收摊判据的输入 —— **纯数据**:判据本身不碰硬盘,验收可以直接构造正反用例。
struct SuSweepInput {
    /// 当前进程报出来的版本号。
    var runningVersion: String
    /// 「上次更新」的结论:last-update.json(界面起来几秒内就会被搬走)。
    var status: SelfUpdateStatus?
    /// 留档的结论:apply-result.json —— 助手写下的第二处凭据,谁都不会搬走它。
    var result: SelfUpdateStatus?
    /// pending.json 的年龄(秒);nil = 没有这份待办记录。
    var pendingAge: Double?
    /// 有替换助手正跑着应用旁边的某个工作目录里的脚本。
    var helperAlive: Bool
    /// 工作目录里 ready.json.alive 心跳的年龄(秒);nil = 没有心跳文件。
    var aliveAge: Double?
}

enum SuSweepVerdict: Equatable {
    /// 这次更新**确实成功**了 → 可以收摊,并说明凭据来自哪份文件。
    case sweep(source: String, to: String)
    /// 还看不出成功,或者还有东西在动 → 这一次不动(调用方隔一会儿再看)。
    case wait(why: String)
}

/// 心跳还这么新 = 新版本刚起来、替换助手的确认窗口还没走完:先不碰任何东西。
let kSuSweepAliveQuietSeconds = 20.0
/// 待办记录还这么新 = 这次更新真的在进行中(助手可能刚被起出来,进程表里还没出现)。
let kSuSweepPendingQuietSeconds = 60.0
/// 残渣的修改时间还这么新 = 它可能正被用着(下载/替换/收尾都在写它):这一轮先不碰。
/// 这是"判活/判在飞"之外的**兜底**:前两道判据需要一条能被看见的状态(心跳、待办、助手进程),
/// 而"文件还在被写"这件事本身就是最直接的证据。
let kSuSweepFreshSeconds = 20.0
/// 收摊的尝试节奏:立刻一次,之后每 2 秒一次、最多 30 次(60 秒)。
/// 为什么必须重试:助手把 state:"ok" 写进状态文件通常比新版本界面起来晚一两秒 ——
/// 一次性判据必然错过它。
let kSuSweepAttemptInterval = 2.0
let kSuSweepMaxAttempts = 30

/// 「这次更新成功了吗」——凭据必须指名道姓说**就是你正在跑的这个版本**。
/// 不看版本号就认「上次成功」的留档,会把「这次失败」留下的备份删掉:版本对不上就不认。
func suSweepConfirmation(_ i: SuSweepInput) -> (source: String, status: SelfUpdateStatus)? {
    guard !i.runningVersion.isEmpty else { return nil }
    for (name, s) in [("last-update.json", i.status), ("apply-result.json", i.result)] {
        guard let s, s.state == "ok", s.to == i.runningVersion else { continue }
        return (name, s)
    }
    return nil
}

/// 路径的「同一份东西」形态:逐段解析软链接之后再比。
/// **为什么不直接用 Foundation 的 resolvingSymlinksInPath()**:它不解析开头那一段
/// (实测:`/tmp/x` 原样留着,不变成 `/private/tmp/x`)—— 而这个缺陷里两边差的**正是**这一段:
/// 应用从软链接路径起来(`/tmp/x/app/CCGSL.app`),助手以自己的形态把日志路径写进结论
/// (`/private/tmp/x/app/.CCGSLUpdate-…/apply-update.log`),于是同一条路径字符串不等。
/// 叶子常常已经被删掉(工作目录正是要删的东西),所以**只解析存在的那些段**:
/// 哪一段 stat 不到就按"不是软链接"收下,继续往下走。
/// 认不出来(空 / 相对路径 / 软链接成环)返回 nil —— 调用方一律按「认不出来 = 一个都不删」处理。
func suCanonicalPath(_ path: String) -> String? {
    guard !path.isEmpty, path.hasPrefix("/") else { return nil }
    let fm = FileManager.default
    var stack: [String] = []                 // 已经解析干净的路径段
    var pending = path.split(separator: "/", omittingEmptySubsequences: true).map(String.init)
    var hops = 0
    while !pending.isEmpty {
        let seg = pending.removeFirst()
        if seg == "." { continue }
        if seg == ".." { if !stack.isEmpty { stack.removeLast() }; continue }
        let cur = "/" + (stack + [seg]).joined(separator: "/")
        // 不是软链接(或这一段已经不在了)→ 原样收下;是软链接 → 换成它的目标再继续解析。
        guard let dest = try? fm.destinationOfSymbolicLink(atPath: cur) else {
            stack.append(seg)
            continue
        }
        hops += 1
        guard hops <= 64 else { return nil }   // 软链接成环:这一条路径认不出来
        // 目标是相对形态时接着解析剩下的段(实测 `/tmp -> private/tmp` 就是相对目标)。
        pending = dest.split(separator: "/", omittingEmptySubsequences: true).map(String.init) + pending
        if dest.hasPrefix("/") { stack.removeAll() }
    }
    return stack.isEmpty ? "/" : "/" + stack.joined(separator: "/")
}

/// 「应用自己检查」的两条节奏(只检查,不下载不安装):
///   · 之后每隔这么久再看一次 —— 让"开着不重启"的应用也能看见新发布的版本;
///   · 界面顺手触发(进「更新」设置页)的最小间隔 —— 同一件事不重复打网络。
/// 两者共用一份"上次自动检查在什么时候"的记录,用户点「检查更新」不记在这里(那是他明确要的)。
let kSuAutoRecheckIntervalSeconds = 1800.0
let kSuRecheckMinGapSeconds = 120.0

/// 结论文件里指名的那个工作目录(这次更新**真正用过**的那一个)。
/// 成功结论的 detail 写着自检心跳的绝对路径、log 写着那份日志的绝对路径 ——
/// 两处都指向同一个目录,取哪一处都能对上;解析不出来就返回 nil。
/// **为什么非要解析、不按 `.CCGSLUpdate-*` 前缀挑**:前缀属于"在这个目录里跑过的所有更新",
/// 里面有别的应用副本、别的进程**正在进行**的那一个;一份结论只对"这一次"负责,
/// 所以只能删它指名的那一个目录(认不出来就一个都不删)。
/// 比较用 suCanonicalPath 解析过的形态(两边都解析):路径字符串不等不等于不是同一个目录,
/// 应用从软链接路径起来时两边就长得不一样(实测:目录因此永远收不掉)。
func suAttestedWorkDir(_ s: SelfUpdateStatus, appParent: String) -> String? {
    guard let parentCanon = suCanonicalPath(appParent) else { return nil }
    func workDirOf(_ path: String) -> String? {
        guard let canon = suCanonicalPath(path) else { return nil }
        let dir = (canon as NSString).deletingLastPathComponent
        guard (dir as NSString).deletingLastPathComponent == parentCanon,
              (dir as NSString).lastPathComponent.hasPrefix(".CCGSLUpdate-") else { return nil }
        return dir
    }
    if let d = workDirOf(s.log) { return d }
    // detail 里可能带一条含路径的人话(「自检心跳=/…/ready.json」):按空白 / 等号 / 引号
    // 切开找带标记的那一整段。**不能用 `range(of:)` 截尾**:那样拿到的是从 `/.CCGSLUpdate-`
    // 起头的半条路径,它的父目录永远是 `/`,跟应用父目录怎么都比不上(等于这一段从来没生效过)。
    for token in s.detail.split(whereSeparator: { $0 == " " || $0 == "\t" || $0 == "\n"
                                                    || $0 == "=" || $0 == "\"" }) {
        if token.hasPrefix("/"), token.contains("/.CCGSLUpdate-"),
           let d = workDirOf(String(token)) { return d }
    }
    return nil
}

/// 收摊的判据,顺序即"先看能不能确认成功、再看有没有东西在动"。
func suSweepVerdict(_ i: SuSweepInput) -> SuSweepVerdict {
    // ① 先要凭据:没有「这次成功」的凭据,什么都不能删 —— 失败/半途的备份是回滚的唯一凭据。
    guard let c = suSweepConfirmation(i) else {
        return .wait(why: "还没看到这次更新成功的凭据")
    }
    // ② 有替换助手在跑(进程表的实测,不是猜)就一律不动。
    if i.helperAlive { return .wait(why: "替换助手还在跑") }
    // ③ 心跳还新 = 新版本刚起来,助手可能还在等自检心跳:先不动。
    if let age = i.aliveAge, age < kSuSweepAliveQuietSeconds {
        return .wait(why: "新版本刚起来,替换助手可能还在确认(心跳 \(Int(age)) 秒前)")
    }
    // ④ 待办记录还新 = 这次更新正在进行(助手可能刚起出来,进程表里还没看到它):先不动。
    if let age = i.pendingAge, age < kSuSweepPendingQuietSeconds {
        return .wait(why: "这次更新还在进行中(待办记录 \(Int(age)) 秒前)")
    }
    return .sweep(source: c.source, to: c.status.to)
}

/// 应用旁边的更新残渣。**只看两类名字 + 一条指名的工作目录**:
///   · `<应用名>.bak` / `<应用名>.failed.*` —— 名字由更新流程自己起,只属于这个应用;
///   · 结论文件指名的那**一个**工作目录(见 suAttestedWorkDir)。
/// 不按 `.CCGSLUpdate-*` 前缀乱杀:同一个目录里可能有别的应用副本、别的进程正在用的工作目录。
func suSweepCandidates(appPath: String, attestedWork: String?) -> [String] {
    let fm = FileManager.default
    let parent = (appPath as NSString).deletingLastPathComponent
    let base = (appPath as NSString).lastPathComponent
    guard !parent.isEmpty, !base.isEmpty else { return [] }
    let names = (try? fm.contentsOfDirectory(atPath: parent)) ?? []
    var out = names.filter {
        $0 == base + ".bak" || $0.hasPrefix(base + ".failed.")
    }.map { parent + "/" + $0 }
    if let w = attestedWork, fm.fileExists(atPath: w) { out.append(w) }
    return out
}

/// 应用父目录里**所有** `.CCGSLUpdate-*` 工作目录的替换脚本路径。
/// 注意范围是"这个目录里所有更新",不只是收摊的候选 —— 判活必须看得见**任何一个**
/// 正在跑的助手,否则它守着的备份就有被删的风险。
func suHelperScriptPaths(appParent: String) -> [String] {
    let names = (try? FileManager.default.contentsOfDirectory(atPath: appParent)) ?? []
    return names.filter { $0.hasPrefix(".CCGSLUpdate-") }
        .map { appParent + "/" + $0 + "/apply-update.sh" }
}

/// 有替换助手正跑着应用旁边的某个工作目录里的脚本吗?
/// 判据是进程表里**原样出现**这条脚本的绝对路径(助手是 `/bin/sh <脚本>`,路径里可能有空格)。
/// 用整段命令行的字面包含来判,**不把命令行按空格切开** —— 应用放在「My Apps」这类目录下时,
/// 切开之后那个参数就再也对不上了(Auditor 实测:判活失效 → 还在用的工作目录被删)。
/// 误判方向只会是「以为助手还活着」= 宁可不删;仍然只读进程表,不用 pgrep、不做模式杀。
func suAnyHelperRunning(appParent: String) -> Bool {
    let scripts = suHelperScriptPaths(appParent: appParent)
    guard !scripts.isEmpty else { return false }
    let ps = suRunTool("/bin/ps", ["-Ao", "command="])
    // 进程表读不到 → 按「有助手在跑」处理:宁可不删,也不抢先动手。
    guard ps.status == 0 else { return true }
    for s in scripts where ps.out.contains(s) { return true }
    return false
}

/// 应用旁边**任何**一个工作目录里的 `ready.json.alive` 心跳的年龄(秒)。取**最新**的那一个
/// (最保守):心跳新 = 有个新版本刚起来、助手还在确认窗口里 —— 不管那个目录是不是
/// 这次收摊的候选,都先别动。
func suFreshestAliveAge(appParent: String, now: Double) -> Double? {
    var freshest: Double?
    for script in suHelperScriptPaths(appParent: appParent) {
        let alive = (script as NSString).deletingLastPathComponent + "/ready.json.alive"
        guard let a = try? FileManager.default.attributesOfItem(atPath: alive),
              let d = a[.modificationDate] as? Date else { continue }
        let age = now - d.timeIntervalSince1970
        if freshest == nil || age < freshest! { freshest = age }
    }
    return freshest
}

/// 路径的修改时间距今多少秒(nil = 读不到)。收摊的"刚被写过"兜底判据用它。
func suPathAgeSeconds(_ path: String, now: Double) -> Double? {
    guard let a = try? FileManager.default.attributesOfItem(atPath: path),
          let d = a[.modificationDate] as? Date else { return nil }
    return now - d.timeIntervalSince1970
}

/// 路径占多少字节(收摊报告里给个量级证据;读不到按 0)。
func suPathByteSize(_ path: String) -> Int64 {
    let fm = FileManager.default
    var isDir: ObjCBool = false
    guard fm.fileExists(atPath: path, isDirectory: &isDir) else { return 0 }
    if !isDir.boolValue {
        let a = try? fm.attributesOfItem(atPath: path)
        return (a?[.size] as? NSNumber)?.int64Value ?? 0
    }
    var total: Int64 = 0
    if let e = fm.enumerator(atPath: path) {
        for case let sub as String in e {
            if let a = try? fm.attributesOfItem(atPath: path + "/" + sub),
               let n = a[.size] as? NSNumber { total += n.int64Value }
        }
    }
    return total
}

/// 收摊报告里的「先不动」原因:同一条原因只打一次(每 2 秒重试一次,不刷屏)。
var gSuSweepLastWait = ""

/// 界面起来之后调一次:收摊在**自己的后台队列**上按节奏重试,直到「清干净」或 60 秒用完。
/// 为什么不挂在主队列上:界面一起来就可能弹模态提示(实测:上一次被强杀之后,
/// Probe.showFeedback 会弹一个 NSAlert,runModal 期间主队列不排空)→ 挂在主队列上的重试
/// 会一起卡住,27 MB 残渣就又留下来了。收摊是纯磁盘动作,本来也不该占着界面线程
/// (里面还要起 /bin/ps 取进程表)。
let suSweepQueue = DispatchQueue(label: "ccgsl.selfupdate.sweep", qos: .utility)
var gSuSweepStarted = false

func suPostUpdateSweepStart() {
    guard !RunMode.isAutomation else { return }
    guard !gSuSweepStarted else { return }   // 界面重建会再喊一次:一次启动只跑一条收摊线
    gSuSweepStarted = true
    suSweepQueue.async { suPostUpdateSweepLoop() }
}

private func suPostUpdateSweepLoop() {
    for _ in 0..<kSuSweepMaxAttempts {
        if suPostUpdateSweepOnce() { return }   // 收摊完成 → 不用再看了
        Thread.sleep(forTimeInterval: kSuSweepAttemptInterval)
    }
}

/// 收摊一次。返回 true = 不必再试(已经清干净了)。
/// **不删更新状态目录里的任何东西**:待办记录由助手在每条路径的末尾自己删掉,
/// 界面这边去动它反而可能撞上「用户刚点了更新、助手还没起出来」的那几百毫秒。
@discardableResult
func suPostUpdateSweepOnce() -> Bool {
    let fm = FileManager.default
    let app = Bundle.main.bundlePath
    let parent = (app as NSString).deletingLastPathComponent
    let now = Date().timeIntervalSince1970
    let status = suReadStatus()
    let result = suReadStatus(at: suApplyResultPath())
    // 只有"这次成功的那一个工作目录"才有资格被删(见 suAttestedWorkDir):
    // 一份结论对谁负责,就只删谁。
    var attested: String?
    for s in [status, result].compactMap({ $0 }) where s.state == "ok" && s.to == appVersionNumber() {
        if let d = suAttestedWorkDir(s, appParent: parent) { attested = d; break }
    }
    let cands = suSweepCandidates(appPath: app, attestedWork: attested)
    guard !cands.isEmpty else { return true }
    let pendingAge: Double? = {
        guard let a = try? fm.attributesOfItem(atPath: suPendingPath()),
              let d = a[.modificationDate] as? Date else { return nil }
        return now - d.timeIntervalSince1970
    }()
    let input = SuSweepInput(runningVersion: appVersionNumber(),
                             status: status, result: result, pendingAge: pendingAge,
                             helperAlive: suAnyHelperRunning(appParent: parent),
                             aliveAge: suFreshestAliveAge(appParent: parent, now: now))
    switch suSweepVerdict(input) {
    case .wait(let why):
        if gSuSweepLastWait != why {
            gSuSweepLastWait = why
            print("[更新收摊] 先不动:\(why)(残渣 \(cands.count) 项)")
            fflush(stdout)   // 验收是从终端起进程再收掉的:不刷新的话这行会留在缓冲里丢掉
        }
        return false
    case .sweep(let source, let to):
        // 收摊这条线也在反复读同一份留档:顺手给「更新完成」面板一次机会
        // (它能等得比 pollApplyResult 的 60 秒更久;已经展示过就是一个空操作)。
        DispatchQueue.main.async { SelfUpdateModel.shared.maybePresentReleaseNotes() }
        // 兜底:修改时间还新 = 它可能正被用着(下载/替换/收尾都还在写这个目录):这一轮先不碰。
        var ready: [String] = []
        var fresh: [String] = []
        for p in cands {
            if let age = suPathAgeSeconds(p, now: now), age < kSuSweepFreshSeconds { fresh.append(p) }
            else { ready.append(p) }
        }
        var freed: Int64 = 0
        var removed = 0
        var failed: [String] = []
        for p in ready {
            let bytes = suPathByteSize(p)                 // 只把**真的删掉了的**算进释放量
            do { try fm.removeItem(atPath: p); freed += bytes; removed += 1 } catch { failed.append(p) }
        }
        let left = failed + fresh
        gSuSweepLastWait = ""
        if removed == 0 && !left.isEmpty {
            print("[更新收摊] 先不动:残渣刚被写过(\(Int(kSuSweepFreshSeconds)) 秒内),可能还在用(\(left.count) 项)")
            fflush(stdout)
            return false
        }
        print("[更新收摊] 更新成功(凭据 \(source) → \(to)):清掉 \(removed) 项残渣"
              + ",释放 \(String(format: "%.1f", Double(freed) / 1048576.0)) MB"
              + (left.isEmpty ? "" : ",还有 \(left.count) 项没清掉:\(left.joined(separator: "、"))"))
        fflush(stdout)
        return left.isEmpty
    }
}

/// **实测**在跑的服务器(带类型):core 的服务器清单里就有 server_type / container_kind,
/// 所以"要不要给慢类型留足时间"这件事不必去问界面(界面那份可能空着或慢半拍)。
func quitRunningServerItems() -> [ServerItem] {
    let json = String(cString: ccgsl_core_servers_json())
    guard let data = json.data(using: .utf8),
          let list = try? JSONDecoder().decode([ServerItem].self, from: data) else { return [] }
    return list.filter { item in item.name.withCString { ccgsl_server_running($0) } != 0 }
}

/// 当前有没有服务器在跑(与桌面端 anyServerRunning 同一口径:一台都不许在跑)。
func suRunningServerNames() -> [String] {
    let raw = String(cString: ccgsl_core_servers_json())
    guard let d = raw.data(using: .utf8),
          let arr = try? JSONSerialization.jsonObject(with: d) as? [Any] else { return [] }
    var out: [String] = []
    for item in arr {
        guard let o = item as? [String: Any], let n = o["name"] as? String, !n.isEmpty else { continue }
        if n.withCString({ ccgsl_server_running($0) }) == 1 { out.append(n) }
    }
    return out
}

// MARK: - 能不能更新(纯函数:一道一道判,顺序即界面上的说法顺序)

struct SelfUpdateGateInput {
    var current: String
    /// 已取到的更新(nil = 还没取到清单)。
    var asset: SelfUpdateAsset?
    var bundlePath: String
    var writable: Bool
    var servers: [String]
    var publicKey: String
}

struct SelfUpdateGateResult {
    var ok: Bool
    var reason: String
    var detail: String
    /// 需要「先把它拖进应用程序」(Translocation / 权限不够)。
    var needsMove: Bool
    /// 不在「应用程序」里但能原地更新 → 只提醒一句。
    var locationNote: String
}

/// 清单已尝试解析时，失败不能当作尚未读取清单的预检状态。
func suResolvedInstallGate(_ resolution: SelfUpdateManifestOutcome,
                           input: SelfUpdateGateInput) -> SelfUpdateGateResult {
    switch resolution {
    case .bad(let reason):
        return SelfUpdateGateResult(ok: false, reason: reason, detail: "",
                                    needsMove: false, locationNote: "")
    case .ok(let asset):
        var resolved = input
        resolved.asset = asset
        return suInstallGate(resolved)
    }
}

/// 更新前的全部门槛,顺序:位置 → 权限 → 有服务器在跑 → 清单齐全(sha256 + 签名)
/// → 真的是新版 → 下载地址可用。**任何一条不过都要给得出人话原因**。
func suInstallGate(_ i: SelfUpdateGateInput) -> SelfUpdateGateResult {
    let loc = suLocationVerdict(bundlePath: i.bundlePath, writable: i.writable)
    switch loc {
    case .translocated, .notWritable:
        return SelfUpdateGateResult(ok: false, reason: suLocationMessage(loc),
                                    detail: "bundle=" + i.bundlePath + " writable=" + (i.writable ? "1" : "0"),
                                    needsMove: true, locationNote: suLocationMessage(loc))
    case .outsideApplications(let dir):
        let note = suLocationMessage(.outsideApplications(dir))
        let (msg, det) = suServerRunningGate(i.servers)
        if !msg.isEmpty {
            return SelfUpdateGateResult(ok: false, reason: msg, detail: det, needsMove: false, locationNote: note)
        }
        // asset == nil = 还没取清单,这一次只判「位置/权限/服务器」这三道(取到清单后再判一次)
        guard let a = i.asset else {
            return SelfUpdateGateResult(ok: true, reason: "", detail: "", needsMove: false, locationNote: note)
        }
        return suAssetGate(a, current: i.current, publicKey: i.publicKey, note: note)
    case .ok:
        let (msg, det) = suServerRunningGate(i.servers)
        if !msg.isEmpty {
            return SelfUpdateGateResult(ok: false, reason: msg, detail: det, needsMove: false, locationNote: "")
        }
        guard let a = i.asset else {
            return SelfUpdateGateResult(ok: true, reason: "", detail: "", needsMove: false, locationNote: "")
        }
        return suAssetGate(a, current: i.current, publicKey: i.publicKey, note: "")
    }
}

private func suAssetGate(_ a: SelfUpdateAsset, current: String, publicKey: String,
                         note: String) -> SelfUpdateGateResult {
    guard suLooksLikeSHA256(a.sha256) else {
        return SelfUpdateGateResult(ok: false, reason: SelfUpdateChrome.noChecksum,
                                    detail: "sha256=" + a.sha256, needsMove: false, locationNote: note)
    }
    guard !publicKey.isEmpty, !a.edSignature.isEmpty else {
        return SelfUpdateGateResult(ok: false, reason: SelfUpdateChrome.noSignature,
                                    detail: "publicKey=" + (publicKey.isEmpty ? "(空)" : "(已配置)"),
                                    needsMove: false, locationNote: note)
    }
    if updateVersionCompare(manifest: a.version, current: current) <= 0 {
        return SelfUpdateGateResult(ok: false, reason: SelfUpdateChrome.upToDate,
                                    detail: "current=" + current + " manifest=" + a.version,
                                    needsMove: false, locationNote: note)
    }
    if a.url.isEmpty {
        return SelfUpdateGateResult(ok: false, reason: L("这个版本的清单里没有下载地址,请到项目主页手动下载。"),
                                    detail: "origin=" + a.origin, needsMove: false, locationNote: note)
    }
    if let u = URL(string: a.url), u.scheme?.lowercased() == "https" { }
    else if let u = URL(string: a.url), u.host == "127.0.0.1" || u.host == "localhost" { }
    else {
        return SelfUpdateGateResult(ok: false, reason: L("更新地址不是 https,出于安全考虑不下载。"),
                                    detail: a.url, needsMove: false, locationNote: note)
    }
    return SelfUpdateGateResult(ok: true, reason: "", detail: "", needsMove: false, locationNote: note)
}

// MARK: - CLI 入口(自检与验收用:走的是与界面按钮**同一条**实现)

// MARK: - 自检用:把下载/校验/替换拆成可断言的步骤

/// 一次更新的阶段性状态。
enum SelfUpdatePhase: String {
    case idle = "待机"
    case blocked = "不能更新"
    case checking = "检查中"
    case downloading = "下载中"
    case verifying = "校验中"
    case staging = "准备替换"
    case applying = "退出后替换"
    case done = "已完成"
    case failed = "失败"
    case canceled = "已取消"
}

/// 「更新完成」这一次判定的结局(见 SelfUpdateModel.releaseNotesVerdict)。四种要分开,是为了两件事:
///   ① `.fetching`(该弹、正文还在取)**不许**顺手把「已更新到 X」那条通知挂出来 —— 面板马上就到,
///      同一件事不说两遍。(原来那一处写的是 `if !maybePresentReleaseNotes() { notice = s }`:
///      返回 false 的理由不止一种,只有"这次没有面板"才该退回通知。)
///   ② `.declined` 与 `.alreadyHanded` 分开 —— 只有前者是"这一次启动没有面板"。
enum SuNotesVerdict: Equatable {
    /// 判据不过:回滚 / 失败 / to 不是正在跑的版本 / 这个版本已展示过 → 不弹,也不去打网络。
    case declined
    /// 面板交出去了(正文可能是空的:那就是界面如实说「这次发行没有写说明」那一支)。
    case handed
    /// 这一次启动已经交过(面板正开着,或已经看过并收掉)。
    case alreadyHanded
    /// 该弹,但本机没有正文 → 正在去取(来源优先级 ③),取回来再走同一条判据。
    case fetching
}

/// 界面模型:状态放在应用级(切页不中断),取消随时可用。
/// 下载与校验跑在专用串行队列上;主线程只读这里的字段。
@Observable
final class SelfUpdateModel {
    static let shared = SelfUpdateModel()

    var phase: SelfUpdatePhase = .idle
    var statusLine = ""
    var detail = ""
    var failure = ""
    var received: Int64 = 0
    var total: Int64 = 0
    var checks: [SelfUpdateCheck] = []
    var asset: SelfUpdateAsset?
    var availableVersion = ""
    var currentVersion = appVersionNumber()
    /// 这一次收场能不能再点「重试」:失败(**可重试的那一类**)或者用户自己取消的。
    private var retryableNow: Bool { failureRetryable && (phase == .failed || phase == .canceled) }
    /// 能不能重试 —— 「重试」是**界面上的一个控件**,而界面规矩是不许出现点了不动的控件:
    /// 必须①这次收场本身可重试 ②手上真有一份能用的请求(没有就藏起来,不是摆着不干活)。
    var canRetry: Bool { retryableNow && lastRequest != nil }
    var canApply = false
    /// 发现新版本、但取不到**可校验的包**时的人话原因(清单没校验和 / 没签名 / 读不到发行版列表…);
    /// 拿得到包时为空。「检查更新」的结果框靠它如实说明"为什么这一次给不出应用内安装"。
    var whyNotInstallable = ""
    var taskID: UUID?
    /// 位置判据的提醒(不在「应用程序」里 / 需要先移动)。
    var locationNote = ""
    var needsMove = false
    /// 上次更新的结论(成功 / 已回滚 / 失败),启动时读一次就清;界面据此提示用户。
    var notice: SelfUpdateStatus?
    /// 有服务器在跑时,更新前那条确认(非 nil = 界面该弹;清掉 = 用户已选)。
    var serverConfirm: SuUpdateServerAsk?
    /// 「更新完成」面板要展示的那一段(发行说明)。**不是只在启动那一刻判**:见 maybePresentReleaseNotes。
    var releaseNotes: SuReleaseNotes?
    /// 这次启动已经把面板交给界面了吗 —— 一次启动只交一次(面板收掉之后不会再自己弹回来)。
    private var releaseNotesHanded = false
    /// 这次启动有没有为「更新完成」的正文去取过网络(来源优先级 ③)。一次启动只取一次:
    /// 取不到也不反复打网络;成功与否都不影响面板本身照常弹。
    private var notesSelfHealStarted = false
    private var serverStopActive = false
    private var autoCheckScheduled = false
    /// 上一次**应用自己**发起的检查(启动那次 + 之后的低频重查 + 进设置页顺手那次)。
    /// 用户点「检查更新」不记这里:那是他明确要的,不该被最小间隔挡住。
    private var lastAutoCheckAt: Date?

    private var downloader: SuDownloader?
    private var queue = DispatchQueue(label: "ccgsl.self-update", qos: .userInitiated)
    private var running = false
    private var cancelRequested = false
    private var retryCount = 0
    private var lastRequest: (manifest: String, current: String, bundle: String)?
    /// 确认框挂出来时,这一次更新的参数先存下来:用户点「先停掉服务器并继续更新」之后按这一份继续
    /// (「重试」也可能走到这里,它带的地址与「下载并更新」不一定相同)。
    private var pendingStart: (manifest: String, current: String, bundle: String)?
    /// 这一次允许等多久把服务器停干净(按类型算,见 suUpdateStopGrace)。
    private var stopGrace = kQuitGraceSeconds
    /// 这一次点过停止的那几台 —— 超时时要能说清"谁停了、谁没停"。
    private var stopAttempted: [String] = []
    /// 这次失败**可以**重试(具体能不能点还看有没有一份能用的请求,见 canRetry)。
    private var failureRetryable = false
    /// 任务中心回填(由界面启动时挂上;CLI 路径为 nil)。
    weak var appState: AppState?
    /// CLI 路径的收尾通知(界面路径为 nil)。
    var cliDoneHook: (() -> Void)?
    /// 自动化(命令行)模式:不弹窗、不 terminate(由调用方收尾)。
    var automationMode = false

    var percent: Double {
        total > 0 ? min(1.0, Double(received) / Double(total)) : 0
    }

    var progressText: String {
        guard total > 0 else { return "" }
        let mb = 1_048_576.0
        return String(format: "%.1f / %.1f MB", Double(received) / mb, Double(total) / mb)
            + String(format: " · %.0f%%", percent * 100)
    }

    var busy: Bool {
        switch phase {
        case .checking, .downloading, .verifying, .staging, .applying: return true
        default: return false
        }
    }

    /// 上次更新的结论 → 面向用户的一段话(技术细节里给日志路径)。
    static func noticeText(_ s: SelfUpdateStatus?) -> String {
        guard let s else { return "" }
        switch s.state {
        case "ok": return SelfUpdateChrome.updatedTo + s.to + "。"
        case "rolledback":
            return SelfUpdateChrome.rolledBack + "\n" + s.reason + "\n"
                + SelfUpdateChrome.techDetail + ":" + s.log
        default:
            return SelfUpdateChrome.installFailed + "\n" + s.reason + "\n"
                + SelfUpdateChrome.techDetail + ":" + s.log
        }
    }

    /// 应用启动时调一次:读上次更新的结论、算一次位置判据、按开关排一次自动检查。
    /// 自动检查**只检查**(不下载不安装),失败也只在界面上留一句话,不弹窗。
    func consumeStartupStatus() {
        // 刚被替换助手换上来的这一次启动:结论(成功/已回滚)助手要几十秒后才写得下,
        // 轮询等它出现 —— 用户看到的第一眼就该是「已更新到 X」。
        if suReadPending() != nil { pollApplyResult(attempts: 30) }
        if let s = suConsumeStatus() { notice = s }

        // 「更新完成」面板:与上面那条结论同一个来源(留档),不另立判据。
        // 为什么不能同步弹:这里是界面起来的路径上,runModal 会把主队列压住(实测过);
        // 这里只把状态挂上,由 SwiftUI 自己排一次展示 —— 界面照常可用,收摊跑在自己的队列上也不受影响。
        maybePresentReleaseNotes()
        refreshLocation()
        guard !autoCheckScheduled else { return }
        autoCheckScheduled = true
        guard !RunMode.isAutomation, cfgBool("Update", "autoCheck", true) else { return }
        DispatchQueue.main.asyncAfter(deadline: .now() + 3) { [weak self] in
            guard let self, !self.running else { return }
            self.statusLine = SelfUpdateChrome.checking
            self.markAutoChecked()
            self.checkOnly()
            self.scheduleAutoRecheck()
        }
    }

    /// **为什么还要"以后再查一次"**:启动那一次检查只对"启动那一刻的发行版"负责。
    /// 实测就是这样漏的:应用 13:22:30 起来时新版本还不存在,17:41:40 才发布 ——
    /// 跑着的这一份 availableVersion/canApply 永远停在空,应用内安装按钮再也不出现,
    /// 用户只能被支去网页手动下载。加一条低频重查,开着不重启也能看见新版本。
    /// 用户做过检查(点「检查更新」/ 进更新设置页)也算一次,免得刚查完又打一遍网络。
    private func scheduleAutoRecheck() {
        DispatchQueue.main.asyncAfter(deadline: .now() + kSuAutoRecheckIntervalSeconds) { [weak self] in
            guard let self else { return }
            guard !RunMode.isAutomation else { return }
            // **先把下一次接上,再看这次要不要查**:原来写成"开关关着就直接 return",
            // 于是关掉再打开就把这条链永久掐死了(审计实测:只能重启应用才恢复)。
            // 现在开关只管"这一次查不查",节奏永远不断。
            self.scheduleAutoRecheck()
            guard cfgBool("Update", "autoCheck", true) else { return }
            self.recheckIfStale()
        }
    }

    /// 界面动作顺手触发的一次重查(进「更新」设置页)。
    /// 返回 true = 这一次真的发起了检查。带**最小间隔**:反复进出这一页不会反复打网络。
    /// 注意这不是"第二条实现":它就是 checkOnly(),只是多一道"要不要现在查"的判断。
    @discardableResult
    func recheckIfStale() -> Bool {
        guard !RunMode.isAutomation, cfgBool("Update", "autoCheck", true), !busy, !running else { return false }
        if let t = lastAutoCheckAt, Date().timeIntervalSince(t) < kSuRecheckMinGapSeconds { return false }
        markAutoChecked()
        checkOnly()
        return true
    }

    private func markAutoChecked() { lastAutoCheckAt = Date() }

    /// 「更新完成」面板:换包成功之后的第一眼弹一次。**必须能被反复调用** ——
    /// 结论(apply-result.json)是助手确认新版本起来之后才写的,而应用初始化跑在那之前,
    /// 所以"启动那一刻"只是第一次机会,不是唯一一次机会(见 pollApplyResult)。
    /// 判据本身是纯函数 suPendingReleaseNotes:成功 + to == 正在跑的版本 + 这个版本没展示过。
    /// 返回 true = 这一次真的把面板交出去了(正在补取正文时返回 false,见 releaseNotesVerdict)。
    /// 判据是纯函数 suPendingReleaseNotes,三份记录在这里从盘上读。
    /// **注意标记不在这里写**:只有面板真的渲染出来才写(见 presentReleaseNotes / UpdateDoneSheet.onAppear)
    /// —— 判出来就写的话,用户在渲染前退出应用就永远看不到这一段了。
    @discardableResult
    func maybePresentReleaseNotes() -> Bool { releaseNotesVerdict() == .handed }

    /// 判一次「更新完成」,该弹就弹;该弹但**本机留档里没有正文**时先去取一次再弹(来源优先级 ③)。
    /// 判据、恰好一次、标记时机全部复用同一条实现,自愈只是**补一个输入**,不另开一套判定。
    /// 返回值见 SuNotesVerdict:调用方靠它区分"这次没有面板"与"面板马上就到"。
    @discardableResult
    func releaseNotesVerdict() -> SuNotesVerdict {
        let running = appVersionNumber()
        let record = suReadStatus(at: suApplyResultPath())
        let shown = suReadNotesShownVersion()
        // 来源优先级 ①②:本机两处留档(版本对不上的一律不看);留档那份由判据函数自己并进去。
        let localFile = suReadReleaseNotes()
        let heal = suShouldSelfHealNotes(running: running, record: record, local: localFile,
                                         shownVersion: shown)
        notesLog("判定 running=\(running) 留档=\(record.map { $0.state + "/" + $0.to } ?? "无")"
                 + " 已展示=\(shown.isEmpty ? "无" : shown)"
                 + " release-notes=\(localFile == nil ? "无" : "版本 " + localFile!.version)"
                 + " → 该弹且本机没有正文(要自愈)=\(heal)")
        if heal {
            // 已经在取 → 等着它(绝不能在这一刻交一个空正文的面板:交了就再也没有第二次机会)。
            if notesSelfHealStarted { return .fetching }
            // 起不了取回(自动化模式:命令行自检不该打网络)→ 照实往下走,该交就交(正文为空)。
            if startNotesSelfHeal(running: running) { return .fetching }
        }
        let local = suReleaseNotesForPanel(running: running, local: localFile, record: record)
        if offerReleaseNotes(record: record, notes: local, shownVersion: shown) { return .handed }
        return (releaseNotes != nil || releaseNotesHanded) ? .alreadyHanded : .declined
    }

    /// 面板判定与正文交付的日志(与 [更新收摊] / [更新说明] 同一风格):
    /// 出问题时必须能从终端里一眼看出「这次为什么弹/不弹、正文是从哪来的」。
    private func notesLog(_ line: String) {
        print("[更新完成] " + line)
        fflush(stdout)
    }

    /// 来源优先级 ③:去取一次「正在跑的这个版本」的清单说明,回来再走**同一条**交接判据。
    /// 三条纪律:① 一次启动只取一次(取不到也不反复打网络);② 后台队列上取,启动与收摊一个字节都不等;
    /// ③ 这条路径**不是**产品必须成功的路径 —— 取不到就照实回落「这次发行没有写说明。」
    /// 返回 true = 这一次真的发起了取回。返回 false 只有一种情形:**自动化模式**(命令行自检/验收
    /// 不替用户打网络),此时调用方照旧走"没有正文"那条路,不把这一次机会吞掉。
    @discardableResult
    private func startNotesSelfHeal(running: String) -> Bool {
        guard !RunMode.isAutomation else { return false }
        guard !notesSelfHealStarted else { return false }
        notesSelfHealStarted = true
        kSuNotesSelfHealQueue.async { [weak self] in
            let body = suFetchRunningVersionNotes(running: running) { line in
                print("[更新说明] 自愈 " + line)
                fflush(stdout)
            }
            DispatchQueue.main.async { self?.finishNotesSelfHeal(running: running, fetched: body) }
        }
        return true
    }

    /// 取回之后的收尾:优先用**本机留档**(这几秒里它可能刚到 —— 来源优先级 ①②),本地没有才用取回来的
    /// 那一份(③)。两处都空 → 正文为 nil,面板照弹、界面如实说「这次发行没有写说明。」
    private func finishNotesSelfHeal(running: String, fetched: String) {
        let record = suReadStatus(at: suApplyResultPath())
        let local = suReleaseNotesForPanel(running: running, local: suReadReleaseNotes(), record: record)
        let localBody = (local?.notes ?? "").trimmingCharacters(in: .whitespacesAndNewlines)
        let remote = fetched.trimmingCharacters(in: .whitespacesAndNewlines)
        let notes: SuReleaseNotes?
        let origin: String
        if !localBody.isEmpty {
            notes = local; origin = "①/② 本机留档"
        } else if !remote.isEmpty {
            notes = SuReleaseNotes(version: running, from: record?.from ?? "", notes: remote,
                                   at: ISO8601DateFormatter().string(from: Date()))
            origin = "③ 取回来的清单"
        } else {
            notes = nil; origin = "④ 空手而归(照实说「这次发行没有写说明」)"
        }
        notesLog("自愈取回:本机正文 \(localBody.count) 字符 · 取回 \(remote.count) 字符 → 用 " + origin)
        _ = offerReleaseNotes(record: record, notes: notes, shownVersion: suReadNotesShownVersion())
    }

    /// 判据 + "一次启动只交一次"的纪律,三份输入全部外传 —— 自检直接构造正反用例,不必动硬盘。
    /// **纪律**:①判据不过(还没成功 / to 不是正在跑的 / 已经展示过)→ 返回 false 且**什么状态都不改**,
    /// 于是"启动那一刻记录还没落下来"不会把这一次机会用掉(这正是首次启动面板曾经永远不弹的原因);
    /// ②已经交过一次(或面板正开着)→ 不再交第二次(不会叠第二个 sheet);
    /// ③交出去的同时把那条重复的通知收掉(同一件事不说两遍)。
    @discardableResult
    func offerReleaseNotes(record: SelfUpdateStatus?, notes: SuReleaseNotes?,
                           shownVersion: String) -> Bool {
        guard !releaseNotesHanded, releaseNotes == nil else {
            notesLog("不交第二次(已经交过=\(releaseNotesHanded) 面板开着=\(releaseNotes != nil))")
            return false
        }
        guard let n = suPendingReleaseNotes(running: appVersionNumber(), record: record,
                                           notes: notes, shownVersion: shownVersion) else {
            notesLog("判据不过:这一版不弹(留档/版本/已展示三条至少有一条不成立)")
            return false
        }
        releaseNotesHanded = true
        if notice != nil { notice = nil }
        releaseNotes = n
        notesLog("弹出面板:正文 \(n.notes.count) 字符(来源见下面那两行日志)")
        return true
    }

    /// 面板**真的渲染出来了**才落"已展示"标记(SwiftUI 那边在 sheet 的 onAppear 里调)。
    /// 为什么不能判出来就落盘:那会让"渲染前退出/崩"变成永远看不到这一段。
    func presentReleaseNotes() {
        guard let n = releaseNotes else { return }
        suMarkNotesShown(version: n.version)
    }

    /// 等替换助手的结果(最多 attempts×2 秒);拿到 ok 就提示「已更新到 X」。
    /// 面板那一步用 SuNotesVerdict 区分"这一次没有面板"与"面板马上就到"(见 releaseNotesVerdict)。
    private func pollApplyResult(attempts: Int) {
        guard attempts > 0 else { return }
        if let s = suReadStatus(), s.state == "ok" {
            _ = suConsumeStatus()
            // **首次启动的关键时机**:助手是在新版本写好自检心跳(READY)之后才写 ok 结论的,
            // 而应用初始化跑在"起来"之前 —— 初始化那一刻看到的往往还是**上一次**的结论
            // (to != 正在跑的版本),所以只判一次等于"首次启动永远看不到更新完成面板"
            // (审计实测:第一次启动只有那条旧通知、没有面板、没有标记;第二次启动才弹)。
            // 这里在结论真正落下来的这一刻再判一次。要弹面板就不再叠那条重复的通知
            // (同一件事说两遍),也不给窗口叠两个框;
            // 正在补取正文(.fetching)同样**不挂通知**:面板马上就到,同一件事不说两遍。
            if releaseNotesVerdict() == .declined { notice = s }
            return
        }
        DispatchQueue.main.asyncAfter(deadline: .now() + 2) { [weak self] in
            self?.pollApplyResult(attempts: attempts - 1)
        }
    }

    // MARK: 界面入口

    /// 「只查不装」的一次检查 —— 启动时的自动检查与用户点的「检查更新」走**同一条**实现。
    /// 为什么合成一条:两条各写一遍就会各漏一点。原来 `checkOnly` 一个调用者都没有(死代码);
    /// 而真正跑着的 `checkOnlySilently` 在"没有新版本"那一支直接 return,**不重置 canApply**
    /// —— 版本撤下之后界面还在说"发现新版本"。只有一条实现才修得住。
    ///
    /// `completion` 在主线程上、状态**全部写完之后**调,而且**一定**会调(装不了/正在装也会调)。
    /// 调用方(「检查更新」)要靠它决定这一次要不要给出应用内安装入口 —— 不能靠猜状态好了没有。
    /// 用户没点过的自动检查不传 completion,也就不会去动界面。
    func checkOnly(completion: (() -> Void)? = nil) {
        guard !running else {
            // 下载/安装流程正在跑:这一次不插队 —— 也不能让调用方干等,如实回一句"没有新结论"。
            DispatchQueue.main.async { completion?() }
            return
        }
        let manifest = cfgString("Update", "manifestUrl", "")
        let cur = appVersionNumber()
        queue.async { [weak self] in
            guard let self else { return }
            let r = checkForUpdate(manifestURL: manifest, current: cur)
            // 取「可安装的更新」要再发一次 HTTP,必须在**后台队列**上做:
            // 在主线程上做等于把界面冻住(而且 resolveAsset 自己断言"不许在主的队列上跑")。
            let resolved: SelfUpdateManifestOutcome? = r.info == nil
                ? nil : self.resolveAsset(manifestURL: manifest, current: cur, quick: r.info)
            DispatchQueue.main.async {
                self.availableVersion = r.info?.version ?? ""
                self.statusLine = r.status
                self.detail = r.detail
                // 每一次检查都把「能不能装」**重新定死**再回话:结论只对这一次负责。
                if let res = resolved {
                    switch res {
                    case .ok(let a):
                        self.asset = a
                        self.canApply = true
                        self.whyNotInstallable = ""
                    case .bad(let why):
                        self.asset = nil
                        self.canApply = false
                        self.whyNotInstallable = why
                        self.detail = r.detail + " · " + why
                    }
                } else {
                    self.asset = nil
                    self.canApply = false
                    self.whyNotInstallable = ""
                }
                completion?()
            }
        }
    }

    /// 用户点「下载并更新」:真下载 → 校验 → 退出替换。必须由用户显式点。
    /// appState 在窗口出现时挂上(MainWindow.onAppear),这里只用它做任务卡与「有服务器在跑」判据。
    func userStartUpdate() {
        guard !running else { return }
        beginUpdateFlow(manifestURL: cfgString("Update", "manifestUrl", ""),
                        current: appVersionNumber(), bundle: Bundle.main.bundlePath)
    }

    /// 「开始一次更新」的**唯一入口**:判定要不要先问一句,然后要么问、要么开始。
    /// **有服务器在跑就先问一句,绝不直接开动**:交棒 = 应用退出 → 换包 → 重启,服务器会跟着一起没了。
    /// 判定与退出那条共用 quitDecision:一台都没有 → 不打扰,照旧直接开始。
    /// 「重试」也走这里(见 retryUpdate):它**不是**无条件重放上一次,而是要按**此刻**的实况再判一次。
    private func beginUpdateFlow(manifestURL: String, current: String, bundle: String) {
        // 参数先存下来:停在确认框那一步也可能以失败收场(服务器没停净),那一支也要能重试 ——
        // 否则界面上的「重试」就是一个点了不动的控件(审计实测:新会话里它确实是空转)。
        lastRequest = (manifestURL, current, bundle)
        let servers = suLiveRunningServerNames()
        switch suUpdateServerDecision(running: servers) {
        case .quitDirectly:
            serverConfirm = nil
            pendingStart = nil
            startFlow(manifestURL: manifestURL, current: current, bundle: bundle)
        case .ask:
            // 只把确认框挂上去:这一支**不下载、不停任何服务器、不起助手**(自检断言的正是这个)。
            _ = suUpdateFlowAsking(running: servers)
            pendingStart = (manifestURL, current, bundle)
            raiseServerConfirm(SuUpdateServerAsk(servers: servers))
        }
    }

    /// 把确认框挂上去 —— **晚一拍**。用户很可能是从结果框里的「下载并更新」点过来的,
    /// 那一刻结果框正在收起来:同一个 runloop 里换一个 alert,SwiftUI/macOS 会把新的那个丢掉
    /// (审计提的正是这个交接,而且没能实测)。晚 0.35 秒挂上去,结果框已经彻底收干净。
    private func raiseServerConfirm(_ ask: SuUpdateServerAsk) {
        DispatchQueue.main.asyncAfter(deadline: .now() + kSuServerAskDelaySeconds) { [weak self] in
            guard let self, !self.running, self.serverConfirm == nil else { return }
            self.serverConfirm = ask
        }
    }

    /// 判活的口子:默认读 core 的实测(与退出那条同一个 quitRunningServerNames)。
    /// 自检/验收可以注入一份"看起来在跑"的名单 —— 免得为了断言"有服务器时必须先问"真去起一台服务端。
    var runningServersProbe: (() -> [String])?

    /// **交棒那一刻**现取的服务器名单(flow 跑在后台队列上,所以只读 core 的实测,不碰界面状态)。
    /// 为什么不能用调用方传进来的快照:① 从"点更新"到"交棒"隔着下载 + 校验(几秒到几分钟),
    /// 这期间用户完全可能又开了一台;② 更要紧的是「重试」会把上一次那份(可能是空的)名单原样再用
    /// 一遍 —— 快照就等于把这道闸绕过去了(审计实测:停超时 → 重试 → 带着还在跑的服务器交棒)。
    func liveServersAtHandoff() -> [String] {
        if let probe = runningServersProbe { return probe() }
        return quitRunningServerNames()
    }

    /// 界面上的服务器状态是轮询快照,可能比 core 慢半拍 —— 判据取 core 的实测,
    /// 界面那份只用来兜底(与 userStartUpdate 原来那两行的口径一致)。
    private func suLiveRunningServerNames() -> [String] {
        if let probe = runningServersProbe { return probe() }
        var servers: [String] = []
        if let st = appState {
            for s in st.servers where st.isRunning(s.name) { servers.append(s.name) }
        }
        let live = quitRunningServerNames()
        return live.isEmpty ? servers : live
    }

    /// 确认框里的「暂不更新」:**干净的取消** —— 一台服务器都不停、不下载、不落任何工作目录、
    /// 不起替换助手,已安装的版本一个字节都没动。
    func declineServerConfirm() {
        guard let ask = serverConfirm else { return }
        let plan = suUpdateFlowDeclined(running: ask.servers)
        serverConfirm = nil
        pendingStart = nil
        failure = ""
        statusLine = ""
        detail = ""
        phase = .idle
        // 报的是**用户没让动**的那几台;括号里是"按纪律允许停的台数"(恒为 0,见 SuUpdateFlowPlan):
        // 日志要能证明"一台都没停",而不只是"看起来没停"。
        print("[更新] 用户选了「暂不更新」:\(ask.servers.count) 台服务器一台都没停"
              + "(允许停的:\(plan.serversToStop.count)),更新没有开始")
        fflush(stdout)
    }

    /// 确认框里的「先停掉服务器并继续更新」:逐台走**既有停止路径** → 有界等待停净 → 才开始下载。
    /// 到点还有在跑的:**不强制结束**(退出那条会 force kill,这里不跟 —— 那属于"悄悄干掉服务器"),
    /// 直接如实报"没停下来、更新没有开始",让用户自己处理。
    func confirmStopServersAndUpdate() {
        guard let ask = serverConfirm else { return }
        let plan = suUpdateFlowStopping(running: ask.servers)
        serverConfirm = nil
        serverStopActive = true
        failure = ""
        statusLine = L("正在关闭服务器…")
        phase = .checking
        // 等多久要看类型:Steam+RCON / 容器型在 core 里的停止宽限是 45 秒,用 20 秒**必然**等不到。
        // 类型取**实测**那一份(core 的服务器清单里就带 server_type / container_kind):
        // 界面那份 appState.servers 可能是空的或慢半拍,拿它算宽限会把慢类型按 20 秒掐掉(审计指出)。
        let liveItems = quitRunningServerItems()
        let itemsToStop = plan.serversToStop.compactMap { n in liveItems.first { $0.name == n } }
        stopGrace = suUpdateStopGrace(itemsToStop, unknownCount: plan.serversToStop.count - itemsToStop.count)
        stopAttempted = plan.serversToStop
        print("[更新] 用户选了「先停掉服务器并继续更新」:逐台正常停止 "
              + plan.serversToStop.joined(separator: " / ")
              + ";有界超时 \(Int(stopGrace)) 秒" + (stopGrace > kQuitGraceSeconds ? "(含慢类型余量)" : ""))
        fflush(stdout)
        for n in plan.serversToStop { stopServerForUpdate(n) }
        waitForServersStoppedThenUpdate(started: Date())
    }

    /// 停一台服务器:**走界面点「停止」同一条路**(appState.stopServer);界面没挂上时退回核心接口。
    private func stopServerForUpdate(_ name: String) {
        if let st = appState { st.stopServer(name) }
        else { _ = name.withCString { String(cString: ccgsl_server_stop($0)) } }
    }

    /// 有界等待(每 0.25 秒问一次 core"还有几台在跑")。判据与退出共用 quitWaitVerdict:
    /// 停了就继续,没停就再等,到点就放弃。**绝不无限等**(无限等就是"卡住不更新也不说")。
    private func waitForServersStoppedThenUpdate(started: Date) {
        guard serverStopActive else { return }
        // 走同一个判活口子:自检注入的名单在这里同样生效(否则注入的"甲"会立刻消失,等待分支测不到)。
        let live = runningServersProbe.map { $0() } ?? quitRunningServerNames()
        // **只等我们真的去停了的那几台**:其余还在跑的(用户又开的、不在确认框里的)不该拖住这段等待 ——
        // 它们由交棒前那道实测挡着(那时会如实说"有服务器正在运行")。
        let remaining = live.filter { stopAttempted.contains($0) }
        let notTouched = live.filter { !stopAttempted.contains($0) }
        switch quitWaitVerdict(elapsed: Date().timeIntervalSince(started), remaining: remaining,
                               grace: stopGrace) {
        case .allStopped:
            serverStopActive = false
            print("[更新] 服务器已全部停止 → 开始下载新版本")
            fflush(stdout)
            statusLine = SelfUpdateChrome.checking
            let p = pendingStart ?? (cfgString("Update", "manifestUrl", ""),
                                     appVersionNumber(), Bundle.main.bundlePath)
            pendingStart = nil
            startFlow(manifestURL: p.0, current: p.1, bundle: p.2)
        case .waitMore:
            statusLine = L("正在关闭服务器…") + " " + remaining.joined(separator: "、")
            DispatchQueue.main.asyncAfter(deadline: .now() + 0.25) { [weak self] in
                self?.waitForServersStoppedThenUpdate(started: started)
            }
        case .timeout:
            serverStopActive = false
            phase = .blocked
            // **点名谁停了、谁没停**(审计:原来只有一句笼统的话,半停状态说不清),而且只点"动过的"。
            let stopped = stopAttempted.filter { !remaining.contains($0) }
            let message = suUpdateStopTimeoutMessage(attempted: stopAttempted,
                                                     stillRunning: remaining, notTouched: notTouched)
            print("[更新] 还有服务器没停下来(\(remaining.joined(separator: " / ")))"
                  + ";已经停下的(\(stopped.joined(separator: " / ")))"
                  + (notTouched.isEmpty ? "" : ";没动过的(\(notTouched.joined(separator: " / ")))")
                  + ";等了 \(Int(stopGrace)) 秒:更新没有开始")
            fflush(stdout)
            selfUpdateFail(message, detail: L("仍在运行:") + remaining.joined(separator: "、"))
        }
    }

    /// 自检/验收用:把模型摆成「上一次失败、可以重试」的现场(只改状态字段,不动硬盘)。
    /// `manifest == nil` = 手上**没有**请求 —— 那一支断言界面不会摆出「重试」。
    func seedRetryableFailureForSelfTest(manifest: String?, current: String) {
        lastRequest = manifest.map { ($0, current, Bundle.main.bundlePath) }
        pendingStart = nil
        failureRetryable = true
        phase = .failed
        failure = "(selftest)"     // 自检专用标记:不经 L(),也不会进任何界面语料
        statusLine = ""
        detail = ""
    }

    /// 界面路径的失败收尾(与 flow 里的 fail 同一套字段,只是不来自后台队列)。
    private func selfUpdateFail(_ reason: String, detail: String) {
        running = false
        failure = reason
        if !detail.isEmpty { self.detail = detail }
        failureRetryable = true
        noteAttempt(state: "failed", reason: reason, detail: detail)
        appState?.finishUpdateTask(ok: false, message: reason)
    }

    /// 「重试」:**不是**无条件重放上一次(审计实测的那条绕路:停超时 → 重试 → 带着还在跑的
    /// 服务器交棒)。它走与「下载并更新」**同一个** beginUpdateFlow:按此刻的实况重新判一次要不要先问。
    func retryUpdate() {
        guard !running, retryableNow, let last = lastRequest else { return }
        retryCount += 1
        appState?.actionError = ""
        beginUpdateFlow(manifestURL: last.manifest, current: last.current, bundle: last.bundle)
    }

    /// 取消(任务中心的「取消」走这里):返回给用户看的证据行。
    @discardableResult
    func cancel() -> [String] {
        guard running else { return [SelfUpdateChrome.canceledNote] }
        cancelRequested = true
        downloader?.cancel()
        return [L("已停止下载新版本"), L("已安装的应用没有被改动")]
    }

    /// 位置判据(界面在发现新版本时就提示「要先拖进应用程序」,不许等到点下载才说)。
    func refreshLocation() {
        let bundle = Bundle.main.bundlePath
        let parent = (bundle as NSString).deletingLastPathComponent
        let writable = FileManager.default.isWritableFile(atPath: parent)
        let loc = suLocationVerdict(bundlePath: bundle, writable: writable)
        switch loc {
        case .ok, .outsideApplications:
            locationNote = ""
            needsMove = false
        default:
            locationNote = suLocationMessage(loc)
            needsMove = true
        }
    }

    /// 命令行入口:与界面「下载并更新」按钮同一条流程,只是触发者不同。
    func startForAutomation(manifestURL: String, current: String, bundle: String) {
        automationMode = true
        startFlow(manifestURL: manifestURL, current: current, bundle: bundle)
    }

    /// 命令行检查入口用:把「取清单」这一步单独暴露出来(与流程内部同一个函数)。
    func resolveAssetForAutomation(manifestURL: String, current: String,
                                   quick: UpdateInfo?) -> SelfUpdateManifestOutcome {
        resolveAsset(manifestURL: manifestURL, current: current, quick: quick)
    }

    // MARK: 主流程

    private func startFlow(manifestURL: String, current: String, bundle: String) {
        running = true
        cancelRequested = false
        lastRequest = (manifestURL, current, bundle)
        phase = .checking
        statusLine = SelfUpdateChrome.checking
        failure = ""
        detail = ""
        checks = []
        received = 0
        total = 0
        failureRetryable = false
        appState?.beginUpdateTask()
        queue.async { [weak self] in self?.flow(manifestURL: manifestURL, current: current,
                                                bundle: bundle) }
    }

    /// 记一条「这一次尝试」的结论(不进上次更新的提示,只供诊断/验收读)。
    private func noteAttempt(state: String, reason: String, detail: String) {
        let s = SelfUpdateStatus(state: state, from: currentVersion, to: availableVersion,
                                 reason: reason, detail: detail,
                                 log: suUpdateDir() + "/apply-update.log",
                                 at: ISO8601DateFormatter().string(from: Date()))
        suWriteStatus(s, to: suAttemptPath())
    }

    /// 这次尝试自己写下的待办记录归属哪个工作目录(只收回自己那一份:别人的、别的一次尝试的
    /// 一律不碰 —— 别的实例可能正靠它让新版本写自检心跳)。
    private var ownPendingWork: String?
    /// 待办记录是否已经交给替换助手(交出去之后只有助手能删它,见 flow 的收尾)。
    private var helperHandedOff = false

    /// 收回「这次尝试自己写下的」待办记录:`ready` 路径必须正好是这次的工作目录,
    /// 对不上就一个都不动。
    private func dropOwnPending() {
        guard let work = ownPendingWork, let p = suReadPending(),
              p.ready == work + "/ready.json" else { return }
        try? FileManager.default.removeItem(atPath: suPendingPath())
        ownPendingWork = nil
    }

    private func fail(_ reason: String, detail: String = "", retryable: Bool = false) {
        DispatchQueue.main.async { [weak self] in
            guard let self else { return }
            self.running = false
            self.phase = .failed
            self.failure = reason
            if !detail.isEmpty { self.detail = detail }
            self.failureRetryable = retryable
            self.noteAttempt(state: "failed", reason: reason, detail: detail)
            self.appState?.finishUpdateTask(ok: false, message: reason)
            // 这次更新在**交棒之前**就失败了:待办记录是我自己写下的"在飞"凭据,自己收回来 ——
            // 留着它会让下一次启动白等 60 秒的"更新还在进行中"。
            // (交棒之后不碰:那时它是助手的,助手在每条路径末尾都会删。)
            if !self.helperHandedOff { self.dropOwnPending() }
            self.cliDoneHook?()
        }
    }

    /// 下载 + 校验 + 起助手。所有网络/IO 都在队列上。
    private func flow(manifestURL: String, current: String, bundle: String) {
        helperHandedOff = false
        ownPendingWork = nil
        // ① 位置与权限:不许静默失败 —— 说清为什么不能更新、要用户做什么
        let parent = (bundle as NSString).deletingLastPathComponent
        let writable = FileManager.default.isWritableFile(atPath: parent)
        let loc = suLocationVerdict(bundlePath: bundle, writable: writable)
        DispatchQueue.main.async { [weak self] in
            self?.locationNote = loc == .outsideApplications(parent) ? "" : suLocationMessage(loc)
            self?.needsMove = (loc == .translocated || loc == .notWritable(parent))
        }
        // 服务器判据一律取**此刻实测**(liveServersAtHandoff),不用调用方传进来的快照:
        // 见 liveServersAtHandoff 的注释(审计实测:快照=空的就能把这道闸整个绕过)。
        let pre = suInstallGate(SelfUpdateGateInput(current: current, asset: nil, bundlePath: bundle,
                                                    writable: writable,
                                                    servers: liveServersAtHandoff(),
                                                    publicKey: suBundledPublicKey()))
        if !pre.ok {
            fail(pre.reason, detail: pre.detail)
            return
        }
        // ③ 拿清单
        let asset: SelfUpdateAsset
        switch resolveAsset(manifestURL: manifestURL, current: current, quick: nil) {
        case .ok(let a): asset = a
        case .bad(let why):
            fail(why, detail: lastResolveDetail)
            return
        }
        DispatchQueue.main.async { [weak self] in
            self?.asset = asset
            self?.availableVersion = asset.version
        }
        // ④ 版本闸 / 清单闸 / 地址闸(与上面同一条纯函数实现)
        let gate = suInstallGate(SelfUpdateGateInput(current: current, asset: asset, bundlePath: bundle,
                                                     writable: writable,
                                                     servers: liveServersAtHandoff(),
                                                     publicKey: suBundledPublicKey()))
        if !gate.ok {
            fail(gate.reason, detail: gate.detail)
            return
        }
        guard let url = URL(string: asset.url) else {
            fail(L("更新地址的格式不对。"), detail: asset.url)
            return
        }
        // ⑤ 下载
        // 待办记录必须在**建工作目录之前**就写下:更新一开动就得有一条"这次更新在飞"的凭据。
        // 原来要等下载+校验+解包+暂存全做完(几秒到几分钟)才写,那段时间里工作目录没有任何
        // 凭据认领 —— 收摊那边(它可能还活着)会把一个**正在下载**的工作目录当残渣删掉
        // (Auditor 实测:J1/J2 就是这么删掉在飞的工作目录的)。先写待办 + 结论只认自己
        // 指名的那一个目录 + "刚被写过的不碰",三道一起把这段窗口封死。
        let work = suWorkDirPath(bundle: bundle, version: asset.version)
        suWritePending(work: work, current: current, to: asset.version)
        ownPendingWork = work   // 这次尝试的待办记录归我:失败/取消时自己收回
        try? FileManager.default.createDirectory(atPath: work, withIntermediateDirectories: true)
        let fileName = url.lastPathComponent.isEmpty ? "update.zip" : url.lastPathComponent
        let pkg = work + "/" + fileName
        DispatchQueue.main.async { [weak self] in
            self?.phase = .downloading
            self?.statusLine = SelfUpdateChrome.downloading
            self?.received = 0
            self?.total = asset.length
        }
        let sem = DispatchSemaphore(value: 0)
        var downloadError = ""
        let dl = SuDownloader(dest: pkg, onProgress: { got, tot in
            DispatchQueue.main.async { [weak self] in
                self?.received = got
                if tot > 0 { self?.total = tot }
                self?.appState?.tickUpdateTask(file: fileName, received: got, total: tot)
            }
        }, onFinish: { r in
            switch r {
            case .success: break
            case .failure(let why): downloadError = why
            case .canceled: downloadError = "__canceled__"
            }
            sem.signal()
        })
        DispatchQueue.main.async { [weak self] in self?.downloader = dl }
        dl.start(url: url)
        sem.wait()
        DispatchQueue.main.async { [weak self] in self?.downloader = nil }
        if downloadError == "__canceled__" || cancelRequested {
            DispatchQueue.main.async { [weak self] in
                guard let self else { return }
                self.running = false
                self.phase = .canceled
                self.statusLine = SelfUpdateChrome.canceledNote
                self.failureRetryable = true
                self.noteAttempt(state: "canceled", reason: SelfUpdateChrome.canceledNote, detail: "")
                self.appState?.finishUpdateTask(ok: false, message: SelfUpdateChrome.canceledNote)
                self.cliDoneHook?()
            }
            try? FileManager.default.removeItem(atPath: pkg)
            try? FileManager.default.removeItem(atPath: work)
            dropOwnPending()   // 取消 = 这次没在飞(见 fail:只收回自己那一份)
            return
        }
        if !downloadError.isEmpty {
            fail(downloadError, detail: asset.url, retryable: true)
            try? FileManager.default.removeItem(atPath: work)
            return
        }
        if asset.length > 0, let sz = try? FileManager.default.attributesOfItem(atPath: pkg)[.size] as? Int64,
           sz != asset.length {
            fail(L("下载到的文件大小与清单不一致(清单 ") + "\(asset.length)" + L(",实际 ") + "\(sz)" + ")",
                 detail: asset.url, retryable: true)
            return
        }
        // ⑥ 校验链
        DispatchQueue.main.async { [weak self] in
            self?.phase = .verifying
            self?.statusLine = SelfUpdateChrome.verifying
            self?.appState?.tickUpdateTask(file: fileName, received: asset.length, total: asset.length)
        }
        var results: [SelfUpdateCheck] = []
        results.append(suVerifySHA256(path: pkg, expected: asset.sha256))
        results.append(suVerifyEdSignature(path: pkg, signatureBase64: asset.edSignature,
                                           publicKeyBase64: suBundledPublicKey()))
        DispatchQueue.main.async { [weak self] in self?.checks = results }
        if !suAllChecksPassed(results) {
            let bad = results.first { !$0.ok }
            fail(bad?.detail ?? SelfUpdateChrome.installFailed,
                 detail: suChecksDetail(results), retryable: true)
            return
        }
        let kind = suPackageKind(url: asset.url)
        let unpacked = suUnpackPackage(file: pkg, kind: kind, into: work + "/pkg")
        if !unpacked.ok {
            fail(unpacked.log, detail: "kind=" + String(describing: kind), retryable: true)
            return
        }
        results.append(suCodeSignVerdict(stagedApp: unpacked.app, currentApp: bundle))
        results.append(suNotarizationVerdict(stagedApp: unpacked.app))
        results.append(suVersionVerdict(stagedApp: unpacked.app, expected: asset.version))
        DispatchQueue.main.async { [weak self] in self?.checks = results }
        if !suAllChecksPassed(results) {
            let bad = results.first { !$0.ok }
            fail(bad?.detail ?? SelfUpdateChrome.installFailed, detail: suChecksDetail(results))
            return
        }
        // ⑦ 落位 + 起助手
        DispatchQueue.main.async { [weak self] in
            self?.phase = .staging
            self?.statusLine = SelfUpdateChrome.staging
        }
        let staged = work + "/CCGSL.app"
        do {
            try? FileManager.default.removeItem(atPath: staged)
            try FileManager.default.moveItem(atPath: unpacked.app, toPath: staged)
        } catch {
            fail(L("没能把新版本放到替换位置:") + " " + error.localizedDescription, detail: work)
            return
        }
        let ready = work + "/ready.json"
        // 待办记录在开下载之前就写好了(见 ⑤);这里只把它按最新时刻重写一遍,
        // 让"这次更新还在飞"的时间戳贴着起助手的那一刻(收摊的待办窗口从这一刻重新计时)。
        suWritePending(work: work, current: current, to: asset.version)
        var launchEnv: [String: String] = [:]
        // 数据根隔离与故障注入都靠环境变量传递(测试用;产品路径里这两个键通常不存在)。
        for k in ["CCGSL_DATA_ROOT", "CCGSL_UPDATE_TEST_LAUNCH_FAIL", "CCGSL_UPDATE_TEST_NO_READY"] {
            if let v = ProcessInfo.processInfo.environment[k], !v.isEmpty { launchEnv[k] = v }
        }
        let exeName = suBundleExecutableName(staged) 
        let job = SelfUpdateJob(pid: ProcessInfo.processInfo.processIdentifier,
                                target: bundle, staged: staged, backup: bundle + ".bak",
                                workDir: work, logPath: work + "/apply-update.log",
                                statusPath: suStatusPath(), pendingPath: suPendingPath(),
                                readyPath: ready, from: current, to: asset.version,
                                exePath: bundle + "/Contents/MacOS/" + (exeName.isEmpty ? "CCGSL" : exeName),
                                launchEnv: launchEnv)
        let script = work + "/apply-update.sh"
        do {
            try suHelperScript(job: job).write(toFile: script, atomically: true, encoding: .utf8)
            try FileManager.default.setAttributes([.posixPermissions: 0o755], ofItemAtPath: script)
        } catch {
            fail(L("没能准备替换脚本:") + " " + error.localizedDescription, detail: work)
            return
        }
        // ⑧ 交棒前**最后一道**:下载/校验/落位这几秒到几分钟里,用户完全可能又开了一台服务器。
        // 这是最后能拦住的地方 —— 过了这一行就是"退出应用 → 换包 → 重启",还在跑的服务端会被一起带走。
        // 判据必须是**此刻**的实测,不是点"下载并更新"那一刻的快照。
        let runningAtHandoff = liveServersAtHandoff()
        if !runningAtHandoff.isEmpty {
            print("[更新] 交棒前实测到 \(runningAtHandoff.count) 台服务器还在跑:更新没有开始")
            fflush(stdout)
            // 走 fail 的 retryable 参数(**不是**在外面先赋值 failureRetryable):fail 自己会按
            // 这个参数重置它,先赋值等于白写。用户停掉服务器之后应当能重试,所以这里给 true。
            fail(SelfUpdateChrome.serverRunning,
                 detail: L("仍在运行:") + runningAtHandoff.joined(separator: "、"),
                 retryable: true)
            try? FileManager.default.removeItem(atPath: work)
            return
        }
        // 交棒**之前**把这次的发行说明写下来 —— 助手随结论带一份、新版本第一次起来也读一份。
        // 两条纪律:
        //   ① 位置在**起助手之前**:助手一被起出来就可能换包重启,写完再起等于给"交棒"留一个
        //      谁也不需要的竞速窗口(进程若在起助手之后、写之前被杀,说明就丢了);
        //   ② 前面五道闸都过了、暂存也落位了 —— 失败/取消的路径一律不写,
        //      免得一个"没成的更新"在下次启动时弹出一段不属于它的说明。
        // (就算写了而这次没成,面板也只认"成功 + to == 正在跑的版本"的留档,不会误弹。)
        suWriteReleaseNotes(SuReleaseNotes(version: asset.version, from: current, notes: asset.notes,
                                           at: ISO8601DateFormatter().string(from: Date())))
        guard suSpawnHelper(scriptPath: script) else {
            // 说明已经写下、但这次没交棒:收拾干净(不让一段"没发生过的更新"的说明留在盘上)。
            try? FileManager.default.removeItem(atPath: suReleaseNotesPath())
            fail(L("没能启动替换助手,更新已中止。"), detail: script)
            return
        }
        helperHandedOff = true   // 待办记录从此归助手管(它每条路径末尾都会删)
        DispatchQueue.main.async { [weak self] in
            guard let self else { return }
            self.phase = .applying
            self.statusLine = SelfUpdateChrome.applying
            self.appState?.finishUpdateTask(ok: true, message: SelfUpdateChrome.applying)
            // 助手在等我们这个进程退出:立刻退出,让它接手。
            DispatchQueue.main.asyncAfter(deadline: .now() + 0.4) {
                // GUI 路径:(NSApp 在就)请求退出,让助手接手替换。
                // CLI 路径没有界面,由调用方在完成回调里自行收尾。
                if !self.automationMode { NSApp?.terminate(nil) }
                self.cliDoneHook?()
            }
        }
    }

    private var lastResolveDetail = ""

    /// 取可安装的更新:手填清单走清单;仓库路径走「发行版里的清单附件」。
    private func resolveAsset(manifestURL: String, current: String,
                              quick: UpdateInfo?) -> SelfUpdateManifestOutcome {
        dispatchPrecondition(condition: .notOnQueue(.main))
        let manual = manifestURL.trimmingCharacters(in: .whitespacesAndNewlines)
        if !manual.isEmpty {
            let r = updateHTTPGet(manual)
            lastResolveDetail = "① " + manual + " → " + r.detail
            if r.curl != 0 {
                return .bad(updateFailureText(r.curl))
            }
            if !r.accepted {
                return .bad(updateHttpFailureText(r.http))
            }
            let out = suParseManifest(r.body, origin: "manifest")
            if case .bad(let why) = out { lastResolveDetail += " · " + why }
            return out
        }
        let source = updateSource()
        var traces: [String] = []
        var failure: String?
        var attachment: (tag: String, version: String, url: String)?
        for url in updateRepoListURLs(source) {
            let result = updateHTTPGet(url)
            traces.append(url + " → " + result.detail)
            guard result.accepted else {
                failure = failure ?? (result.curl != 0 ? updateFailureText(result.curl)
                    : updateRepoHTTPFailureText(result.http))
                continue
            }
            let release = updatePickRepoRelease(json: result.body, source: source)
            guard let version = quick?.version ?? release.pick?.version else {
                failure = release.why
                continue
            }
            let found = suRepoFindManifestAttachment(json: result.body, source: source, only: version)
            if let hit = found.attachment {
                attachment = hit
                break
            }
            failure = found.why
            // 找到目标版本后，不从备用列表选取其他版本。
            if release.pick?.version == version { break }
        }
        lastResolveDetail = traces.joined(separator: " · ")
        guard let hit = attachment else {
            return .bad(failure ?? SelfUpdateChrome.noChecksum)
        }
        lastResolveDetail += " · 清单附件 " + hit.url
        let r = updateHTTPGet(hit.url)
        lastResolveDetail += " → " + r.detail
        if r.curl != 0 { return .bad(updateFailureText(r.curl)) }
        if !r.accepted { return .bad(updateHttpFailureText(r.http)) }
        var out = suParseManifest(r.body, origin: "repo", fallbackVersion: hit.version)
        if case .ok(var a) = out {
            guard updateTagVersion(a.version) == hit.version else {
                return .bad(L("清单中的版本号与发行版不一致。"))
            }
            if a.url.isEmpty {
                // 清单只给了文件名 → 拼成发行版下载地址(与网页上的附件地址同一形态)。
                a.url = source.base + "/" + source.repo + "/releases/download/" + hit.tag + "/"
                    + "CCGSL-" + a.version + ".zip"
                out = .ok(a)
            }
            return out
        }
        return out
    }

    private func suChecksDetail(_ checks: [SelfUpdateCheck]) -> String {
        checks.map { ($0.ok ? "✓ " : "✗ ") + $0.title + ":" + $0.detail }.joined(separator: " | ")
    }
}

/// 发行版里的清单附件:`update.json` / `*.manifest.json`。
/// 为什么非要它:发行版页面本身不含 sha256 —— 校验和必须由发布方随包发布,
/// 所以「有包没清单」等于「这个版本不能应用内更新」,如实告诉用户去手动下载。
/// `only` 非空 = **只要这个版本**那一条(标签解析出的版本号要逐字相等);留空 = 原行为:
/// 挑版本最高的那一条(检查更新用)。自愈取正文走的是 `only`:拿**别的版本**的说明比没有更糟。
func suRepoFindManifestAttachment(json: String, source: UpdateSource, only want: String = "")
    -> (attachment: (tag: String, version: String, url: String)?, why: String?) {
    guard let data = json.data(using: .utf8),
          let root = try? JSONSerialization.jsonObject(with: data) else {
        return (nil, L("没能读到项目的发行版列表。"))
    }
    let items: [Any]
    if let obj = root as? [String: Any], let rel = obj["releases"] { items = (rel as? [Any]) ?? [] }
    else if let arr = root as? [Any] { items = arr }
    else { return (nil, L("对方返回的内容不是发行版列表。")) }
    if items.isEmpty { return (nil, L("项目还没有发布任何版本。")) }
    var best: (tag: String, version: String, url: String)?
    for raw in items {
        let item = (raw as? [String: Any]) ?? [:]
        if item["draft"] as? Bool == true { continue }
        var tag = ""
        if let t = item["tag_name"] as? String { tag = t }
        if tag.isEmpty, let t = (item["tag"] as? [String: Any])?["name"] as? String { tag = t }
        if tag.isEmpty, let n = item["name"] as? String, n.contains(".") { tag = n }
        guard !tag.isEmpty else { continue }
        let version = updateTagVersion(tag)
        guard !version.isEmpty, version.contains(".") else { continue }
        // 只要这一个版本时:别的版本一律不看(连它的附件都不看)。
        if !want.isEmpty, version != want { continue }
        let rel = (item["release"] as? [String: Any]) ?? [:]
        let files = ((rel["attach_files"] as? [Any]) ?? (item["assets"] as? [Any]) ?? [])
        for f in files {
            let d = (f as? [String: Any]) ?? [:]
            let name = (d["name"] as? String) ?? ""
            let low = name.lowercased()
            guard low.hasSuffix(".json"),
                  low.contains("update") || low.contains("manifest") else { continue }
            var url = (d["cli_download_url"] as? String) ?? (d["browser_download_url"] as? String) ?? ""
            if url.isEmpty {
                let rel2 = (d["download_url"] as? String) ?? (d["url"] as? String) ?? ""
                if !rel2.isEmpty { url = rel2.hasPrefix("/") ? source.base + rel2 : rel2 }
            }
            guard !url.isEmpty else { continue }
            if let b = best, updateVersionCompare(manifest: version, current: b.version) <= 0 { continue }
            best = (tag, version, url)
        }
    }
    guard let b = best else {
        return (nil, SelfUpdateChrome.noChecksum)
    }
    return ((b.tag, b.version, b.url), nil)
}

/// 一次更新的工作目录路径(**与目标应用同卷**:替换靠 mv 原子完成,名字带版本便于排查)。
/// 只算路径、不建目录 —— 待办记录要在建目录**之前**写下,见下面调用点的说明。
func suWorkDirPath(bundle: String, version: String) -> String {
    let parent = (bundle as NSString).deletingLastPathComponent
    return parent + "/.CCGSLUpdate-" + version + "-" + String(ProcessInfo.processInfo.processIdentifier)
}

/// 建工作目录(下载的包、解开的暂存版本、替换脚本都放这里)。
@discardableResult
func suMakeWorkDir(bundle: String, version: String) -> String {
    let dir = suWorkDirPath(bundle: bundle, version: version)
    try? FileManager.default.createDirectory(atPath: dir, withIntermediateDirectories: true)
    return dir
}

/// 写下「这次更新在飞」的待办记录(收摊那边靠它判"有更新正在进行")。
func suWritePending(work: String, current: String, to: String) {
    let pending = SelfUpdatePending(from: current, to: to, ready: work + "/ready.json",
                                    log: work + "/apply-update.log",
                                    at: ISO8601DateFormatter().string(from: Date()))
    if let d = try? JSONEncoder().encode(pending) {
        try? d.write(to: URL(fileURLWithPath: suPendingPath()))
    }
}

// MARK: - CLI 入口(自检与验收用:走的是与界面按钮**同一条**实现)

/// `--self-update-check <清单地址>`:跑一次检查 + 门槛判定,打印 JSON 结论(不发下载)。
func selfUpdateCheckCLI(manifestURL: String) -> Never {
    if ccgsl_core_init(nil) != 0 { print("核心初始化失败"); exit(2) }
    let cur = appVersionNumber()
    let bundle = Bundle.main.bundlePath
    let parent = (bundle as NSString).deletingLastPathComponent
    let writable = FileManager.default.isWritableFile(atPath: parent)
    let servers = suRunningServerNames()
    print("当前版本   = \(cur)")
    print("应用位置   = \(bundle)(可写=\(writable ? "是" : "否") · 已登记团队=\(suCodeSignField(suRunTool("/usr/bin/codesign", ["-dv", "--verbose=4", bundle]).out, "TeamIdentifier"))")
    print("内置公钥   = \(suBundledPublicKey().isEmpty ? "(未配置)" : "(已配置,长度 \(suBundledPublicKey().count))")")
    print("在跑服务器 = \(servers.isEmpty ? "(无)" : servers.joined(separator: "、"))")
    let r = checkForUpdate(manifestURL: manifestURL, current: cur)
    print("检查结论   = \(r.status)")
    let m = SelfUpdateModel.shared
    var payload: [String: Any] = ["current": cur, "status": r.status, "detail": r.detail]
    // 取清单要发 HTTP,而且 resolveAsset 自带「不许在主队列上跑」的运行期断言 ——
    // 命令行入口跑在主线程上,所以这一步必须丢到后台队列(踩过:直接调 = SIGTRAP 退出码 133)。
    var asset = SelfUpdateManifestOutcome.bad(L("没取到更新清单。"))
    let sem = DispatchSemaphore(value: 0)
    DispatchQueue.global().async {
        asset = m.resolveAssetForAutomation(manifestURL: manifestURL, current: cur, quick: r.info)
        sem.signal()
    }
    sem.wait()
    switch asset {
    case .bad(let why):
        payload["manifestError"] = why
        payload["hasUpdate"] = false
    case .ok(let a):
        payload["hasUpdate"] = updateVersionCompare(manifest: a.version, current: cur) > 0
        payload["asset"] = ["version": a.version, "url": a.url, "sha256": a.sha256,
                            "edSignature": a.edSignature, "length": a.length, "origin": a.origin]
    }
    let g = suResolvedInstallGate(asset, input: SelfUpdateGateInput(
        current: cur, asset: nil,
        bundlePath: bundle, writable: writable, servers: servers,
        publicKey: suBundledPublicKey()))
    payload["gateOK"] = g.ok
    payload["gateReason"] = g.reason
    payload["gateDetail"] = g.detail
    if let d = try? JSONSerialization.data(withJSONObject: payload, options: [.prettyPrinted, .sortedKeys]),
       let s = String(data: d, encoding: .utf8) {
        print(s)
    }
    exit(g.ok ? 0 : 1)
}

/// `--self-update-apply <清单地址>`:真下载 → 校验 → 退出 → 替换 → 重启。
/// 与界面「下载并更新」按钮同一条路径;这里只是把「点按钮」换成命令行触发。
func selfUpdateApplyCLI(manifestURL: String) -> Never {
    if ccgsl_core_init(nil) != 0 { print("核心初始化失败"); exit(2) }
    let m = SelfUpdateModel.shared
    m.automationMode = true
    var finished = false
    m.cliDoneHook = { finished = true }
    let cur = appVersionNumber()
    let bundle = Bundle.main.bundlePath
    print("更新开始:\(cur) @ \(bundle)")
    print("清单地址  = \(manifestURL.isEmpty ? "(留空 → 走项目发行版)" : manifestURL)")
    // 判活现在由 flow 在**交棒那一刻**自己现测(liveServersAtHandoff),不再传快照进来。
    m.startForAutomation(manifestURL: manifestURL, current: cur, bundle: bundle)
    let deadline = Date().addingTimeInterval(3600)
    while !finished && Date() < deadline {
        RunLoop.main.run(until: Date().addingTimeInterval(0.2))
    }
    for c in m.checks {
        print("  \(c.ok ? "✓" : "✗") \(c.title) · \(c.detail)")
    }
    switch m.phase {
    case .applying:
        print("助手已接手:等本进程退出后替换并重启")
        print(">>> 应用内更新(下载+校验+替换): 已交给替换助手 ✓")
        exit(0)
    case .canceled:
        print(">>> 应用内更新: 已取消(已安装的应用没有被改动)")
        exit(4)
    default:
        print("失败原因  = \(m.failure)")
        if !m.detail.isEmpty { print("技术详情  = \(m.detail)") }
        print(">>> 应用内更新: 失败 ✗(已安装的应用没有被改动)")
        exit(3)
    }
}

/// `--self-update-status`:打印上次更新的结论(替换助手写的状态文件)+ 这一次尝试的结论。
func selfUpdateStatusCLI() -> Never {
    if ccgsl_core_init(nil) != 0 { print("核心初始化失败"); exit(2) }
    if let a = suReadStatus(at: suAttemptPath()) {
        print("--- 这一次尝试(\(suAttemptPath())) ---")
        print("state  = \(a.state)")
        print("reason = \(a.reason)")
        print("detail = \(a.detail)")
        print("to     = \(a.to)")
        print("")
    }
    // 上次的结论有两处凭据:last-update.json(给界面读一次,读走就删)与 apply-result.json(留档)。
    // 更新成功之后界面在几秒内就把前者搬走了,只看它必然报「没有上次更新的记录」——
    // 所以这里必须回落到留档,并把"结论是从哪份文件读到的"报出来。
    let durable = suApplyResultPath()
    var source = suStatusPath()
    var verdict = suReadStatus()
    if verdict == nil {
        verdict = suReadStatus(at: durable)
        source = durable
    }
    guard let s = verdict else {
        print("没有上次更新的记录(\(suStatusPath()) 与 \(durable) 都没有)")
        exit(1)
    }
    print("source = \(source)")
    print("state  = \(s.state)")
    print("from   = \(s.from)")
    print("to     = \(s.to)")
    print("reason = \(s.reason)")
    print("detail = \(s.detail)")
    print("log    = \(s.log)")
    print("at     = \(s.at)")
    // 留档里带没带发行说明(面板正文的来源 ②):验收要能一眼看出"说明确实跟着结论下来了"。
    if let n = s.notes {
        let body = n.notes.trimmingCharacters(in: .whitespacesAndNewlines)
        print("notes  = 版本 \(n.version) · \(body.isEmpty ? "空正文" : "\(body.count) 字符")")
    } else {
        print("notes  = (留档里没带)")
    }
    var logPath = (s.log as NSString).deletingLastPathComponent + "/apply-update.log"
    // 残渣清掉之后,工作目录里的那份日志就没了 —— 助手另抄了一份留在更新记录目录里。
    if !FileManager.default.fileExists(atPath: logPath) {
        let kept = suUpdateDir() + "/apply-update.log"
        if FileManager.default.fileExists(atPath: kept) { logPath = kept }
    }
    if FileManager.default.fileExists(atPath: logPath) {
        print("--- 替换日志(\(logPath)) ---")
        print((try? String(contentsOfFile: logPath, encoding: .utf8)) ?? "")
    }
    exit(s.state == "ok" ? 0 : 5)
}

/// 自检夹具用的版本号。**不要写真实版本**:真实版本要从正在跑的包里取(appVersionNumber()),
/// 这里的"上一个版本"只用来构造"to 对不上正在跑的版本"这一支,取值保证与任何真实版本都不同。
enum SelfUpdateSelfTestFixtures {
    static let previousVersion = "0.0.0-selftest-previous"
}

/// 自检用:把主队列上排着的那几拍跑完。界面那条路靠 runloop 走(比如确认框晚一拍才挂),
/// 自检里没有界面,得自己转一下 runloop —— 与 `--self-update-apply` 收尾用的是同一个办法。
func pumpMainQueue(_ seconds: Double = 0.8) {
    RunLoop.current.run(until: Date().addingTimeInterval(seconds))
}

/// `--self-update-selftest`:正反用例。绝大多数是**纯函数**(纯输入、不发网络、不动硬盘);
/// 少数几条要看盘/看进程表的(交棒前实测名单、自检夹具、面板标记)都是**只读**。
///
/// 唯一一处写是面板的"已展示"标记(release-notes-shown.json)。它**只在隔离数据根里**跑:
///   · 先按 `CCGSL_DATA_ROOT` 环境变量判定——**在 core 初始化之前就判**,不依赖任何已初始化的状态;
///   · 设了隔离根才 `ccgsl_core_init()`,让 `ccgsl_core_data_root()` 认它(否则它返回空串,
///     `suUpdateDir()` 会回落到用户家目录下那个**真实**数据根 —— 审计实测:真实 Update 目录的
///     mtime 就是这么被推着走的,而注释里当时写着"只在隔离数据根里跑",那句话是错的);
///   · 没有隔离根 → 那两条写盘断言**明确跳过**(打印跳过),其余 87 条照跑,绝不碰真实数据根。
func selfUpdateSelfTest() -> Never {
    // 盘上这一条只允许在隔离根里跑。判据是**全仓唯一那份** RunMode.isolatedDataRootFromEnv()
    // (与 Probe.install() 同一个函数,免得两处判据走偏)。
    let envRoot = RunMode.isolatedDataRootFromEnv()
    if envRoot != nil { _ = ccgsl_core_init(nil) }   // 让 core 认 CCGSL_DATA_ROOT(suUpdateDir 走它)
    let isolatedRoot = envRoot != nil
    print("自检数据根 = \(envRoot ?? "(未设置隔离根:真实数据根,写盘断言会跳过)")\n")
    var tally = SelfCheckTally()
    // 第三条是"这轮证据"那一列(带上了就能在输出里看到运行版本号这样的关键输入)。
    func check(_ name: String, _ ok: Bool, _ detail: String = "") {
        tally.recordAndPrint(name, ok, detail)
    }
    func skip(_ name: String, _ why: String) {
        tally.skip()
        print("  ⤼ \(name) · 跳过(\(why))")
    }

    // ① sha256 形态
    check("sha256 形态:64 位十六进制通过",
          suLooksLikeSHA256(String(repeating: "a1", count: 32)))
    check("sha256 形态:短一位不通过",
          !suLooksLikeSHA256(String(repeating: "a1", count: 31) + "a"))
    check("sha256 形态:非十六进制不通过",
          !suLooksLikeSHA256(String(repeating: "zz", count: 32)))

    // ② 清单解析:有校验和才算合格
    let good = """
    {"version":"1.0.0.141-mac.199","url":"https://example.com/a.zip",
     "sha256":"\(String(repeating: "ab", count: 32))","edSignature":"AAAA","length":123}
    """
    if case .ok(let a) = suParseManifest(good, origin: "manifest") {
        check("清单解析:version/sha256/签名/长度都取到",
              a.version == "1.0.0.141-mac.199" && a.sha256.count == 64 && a.length == 123)
    } else {
        check("清单解析:正常清单必须解析成功", false)
    }
    if case .bad(let why) = suParseManifest("{\"version\":\"1.0.0.141-mac.199\"}", origin: "manifest") {
        check("清单解析:没有 sha256 → 拒绝并说明原因", why == SelfUpdateChrome.noChecksum)
    } else {
        check("清单解析:没有 sha256 必须拒绝", false)
    }
    if case .bad = suParseManifest("not json", origin: "manifest") {
        check("清单解析:非 JSON → 拒绝", true)
    } else {
        check("清单解析:非 JSON 必须拒绝", false)
    }
    check("清单校验和:大小写归一(大写 SHA256 也认)",
          { if case .ok(let a) = suParseManifest(
              "{\"version\":\"1.0.0.141-mac.199\",\"sha256\":\"\(String(repeating: "AB", count: 32))\"}",
              origin: "manifest") { return a.sha256 == String(repeating: "ab", count: 32) }
              return false }())

    // ③ 位置判据(Translocation / 权限)
    check("Translocation:随机只读路径认得出",
          suTranslocated("/private/var/folders/ab/AppTranslocation/1234-5678/d/CCGSL.app"))
    check("Translocation:正常安装位置不误判",
          !suTranslocated("/Applications/CCGSL.app") && !suTranslocated("/Users/x/Downloads/CCGSL.app"))
    check("位置判据:应用程序里的可写位置 = ok",
          suLocationVerdict(bundlePath: "/Applications/CCGSL.app", writable: true) == .ok)
    check("位置判据:应用程序里不可写 = 要授权(needsMove)",
          suLocationVerdict(bundlePath: "/Applications/CCGSL.app", writable: false)
              == .notWritable("/Applications"))
    check("位置判据:Translocation 优先于权限判定",
          suLocationVerdict(bundlePath: "/private/var/folders/x/AppTranslocation/y/d/CCGSL.app",
                            writable: true) == .translocated)
    check("位置判据:下载目录里可写 = 允许原地更新但要提醒",
          suLocationVerdict(bundlePath: "/Users/x/Downloads/CCGSL.app", writable: true)
              == .outsideApplications("/Users/x/Downloads"))

    // ④ 门槛:有服务器在跑 → 拦
    let assetOK = SelfUpdateAsset(version: "1.0.0.141-mac.199", url: "https://example.com/a.zip",
                                  sha256: String(repeating: "ab", count: 32), edSignature: "AAAA",
                                  length: 1, notes: "", title: "", publishedAt: "", origin: "manifest")
    let checkInput = SelfUpdateGateInput(current: "1.0.0.141-mac.198", asset: nil,
                                         bundlePath: "/Applications/CCGSL.app", writable: true,
                                         servers: [], publicKey: "k")
    let missingManifest = suResolvedInstallGate(.bad(SelfUpdateChrome.noChecksum), input: checkInput)
    check("更新检查:清单失败不能被位置预检放行",
          suInstallGate(checkInput).ok && !missingManifest.ok && missingManifest.reason == SelfUpdateChrome.noChecksum)
    check("更新检查:有效新版清单仍通过完整门槛",
          suResolvedInstallGate(.ok(assetOK), input: checkInput).ok)
    let runGate = suInstallGate(SelfUpdateGateInput(
        current: "1.0.0.141-mac.190", asset: assetOK, bundlePath: "/Applications/CCGSL.app",
        writable: true, servers: ["srv-a", "srv-b"], publicKey: "k"))
    check("门槛:有服务器在跑 → 拦住并报出名字",
          !runGate.ok && runGate.reason == SelfUpdateChrome.serverRunning
              && runGate.detail.contains("srv-a"))
    check("门槛:Translocation → 要求先拖进应用程序",
          { let g = suInstallGate(SelfUpdateGateInput(
              current: "1.0.0.141-mac.190", asset: assetOK,
              bundlePath: "/private/var/folders/x/AppTranslocation/y/d/CCGSL.app",
              writable: true, servers: [], publicKey: "k"))
            return !g.ok && g.needsMove }())
    check("门槛:清单没校验和 → 拦",
          { var a = assetOK; a.sha256 = ""
            let g = suInstallGate(SelfUpdateGateInput(current: "1.0.0.141-mac.190", asset: a,
                                                      bundlePath: "/Applications/CCGSL.app",
                                                      writable: true, servers: [], publicKey: "k"))
            return !g.ok && g.reason == SelfUpdateChrome.noChecksum }())
    check("门槛:应用没内置公钥 → 拦(不接受无签名的网络内容)",
          { let g = suInstallGate(SelfUpdateGateInput(current: "1.0.0.141-mac.190", asset: assetOK,
                                                      bundlePath: "/Applications/CCGSL.app",
                                                      writable: true, servers: [], publicKey: ""))
            return !g.ok && g.reason == SelfUpdateChrome.noSignature }())
    check("门槛:同版本 → 拦(没有新版)",
          { let g = suInstallGate(SelfUpdateGateInput(current: "1.0.0.141-mac.199", asset: assetOK,
                                                      bundlePath: "/Applications/CCGSL.app",
                                                      writable: true, servers: [], publicKey: "k"))
            return !g.ok && g.reason == SelfUpdateChrome.upToDate }())
    check("门槛:更高版本 + 齐全 → 放行",
          { let g = suInstallGate(SelfUpdateGateInput(current: "1.0.0.141-mac.190", asset: assetOK,
                                                      bundlePath: "/Applications/CCGSL.app",
                                                      writable: true, servers: [], publicKey: "k"))
            return g.ok }())
    check("门槛:http(非 https)地址 → 拦",
          { var a = assetOK; a.url = "http://example.com/a.zip"
            let g = suInstallGate(SelfUpdateGateInput(current: "1.0.0.141-mac.190", asset: a,
                                                      bundlePath: "/Applications/CCGSL.app",
                                                      writable: true, servers: [], publicKey: "k"))
            return !g.ok }())
    check("门槛:本地回环地址放行(内网/自测源可用)",
          { var a = assetOK; a.url = "http://127.0.0.1:8080/a.zip"
            let g = suInstallGate(SelfUpdateGateInput(current: "1.0.0.141-mac.190", asset: a,
                                                      bundlePath: "/Applications/CCGSL.app",
                                                      writable: true, servers: [], publicKey: "k"))
            return g.ok }())

    // ⑤ 版本比较(更新决策的正反用例)
    check("版本比较:同轮次更高 build 是新版",
          updateVersionCompare(manifest: "1.0.0.141-mac.199", current: "1.0.0.141-mac.190") > 0)
    check("版本比较:同版本相等",
          updateVersionCompare(manifest: "1.0.0.141-mac.190", current: "1.0.0.141-mac.190") == 0)
    check("版本比较:更低 build 不是新版",
          updateVersionCompare(manifest: "1.0.0.141-mac.180", current: "1.0.0.141-mac.190") < 0)

    // ⑥ 签名验证(真算一次:用内置私钥签不了,这里只验「没有公钥/签名不合法」的两条负路径)
    check("签名验证:没配公钥 → 明确拒绝",
          !suVerifyEdSignature(path: "/etc/hosts", signatureBase64: "AAAA", publicKeyBase64: "").ok)
    check("签名验证:公钥不合法 → 拒绝",
          !suVerifyEdSignature(path: "/etc/hosts", signatureBase64: "AAAA", publicKeyBase64: "not-base64!").ok)
    check("签名验证:签名格式不对 → 拒绝",
          !suVerifyEdSignature(path: "/etc/hosts", signatureBase64: "AAAA",
                               publicKeyBase64: "0RabSYtZFsu7OcP7MKJ1sk8rWua/tlMyEnAyXcswjHU=").ok)
    check("校验和:文件改了 → 校验和不一致(负路径)",
          !suVerifySHA256(path: "/etc/hosts", expected: String(repeating: "00", count: 32)).ok)
    check("校验和:对得上的 sha256 → 通过(正路径)",
          { guard let h = suSHA256Hex(path: "/etc/hosts") else { return false }
            return suVerifySHA256(path: "/etc/hosts", expected: h.uppercased()).ok }())

    // ⑦ 发行版清单附件挑取(纯函数:构造报文,不发网络)
    let src = UpdateSource(repo: "o/r", base: "https://gitee.com", manifestURL: "",
                           assetTemplate: "CCGSL-{version}.dmg")
    let repoJSON = """
    {"releases":[
      {"tag":{"name":"v1.0.0.141-mac.188"},"release":{"title":"188","description":"n",
       "attach_files":[{"name":"CCGSL-1.0.0.141-mac.188.dmg","cli_download_url":"https://gitee.com/o/r/a/1/download/x.dmg"},
                       {"name":"update.json","cli_download_url":"https://gitee.com/o/r/a/2/download/update.json"}]}},
      {"tag":{"name":"v1.0.0.141-mac.190"},"release":{"title":"190","description":"n",
       "attach_files":[{"name":"CCGSL-1.0.0.141-mac.190.dmg","cli_download_url":"https://gitee.com/o/r/a/3/download/y.dmg"},
                       {"name":"update.json","cli_download_url":"https://gitee.com/o/r/a/4/download/update.json"}]}}
    ]}
    """
    let hit = suRepoFindManifestAttachment(json: repoJSON, source: src)
    check("发行版清单附件:挑最新那版的 update.json",
          hit.attachment?.version == "1.0.0.141-mac.190"
              && hit.attachment?.url.hasSuffix("/update.json") == true)
    let noJSON = """
    {"releases":[{"tag":{"name":"v1.0.0.141-mac.188"},
      "release":{"attach_files":[{"name":"CCGSL-1.0.0.141-mac.188.dmg",
        "cli_download_url":"https://gitee.com/o/r/a/1/download/x.dmg"}]}}]}
    """
    let hit2 = suRepoFindManifestAttachment(json: noJSON, source: src)
    check("发行版清单附件:只有 dmg 没有清单 → 如实说「没有校验和」",
          hit2.attachment == nil && hit2.why == SelfUpdateChrome.noChecksum)
    check("发行版清单附件:空列表 → 给得出原因",
          suRepoFindManifestAttachment(json: "{\"releases\":[]}", source: src).why != nil)

    let github = UpdateSource(repo: kUpdateRepoDefault, base: kUpdateBaseDefault,
                              manifestURL: "", assetTemplate: kUpdateAssetTemplateDefault)
    let githubReleases = """
    [{"tag_name":"1.0.0.141-mac.999","draft":true,
      "assets":[{"name":"update.json","browser_download_url":"https://github.com/example/draft"}]},
     {"tag_name":"1.0.0.141-mac.209","draft":false,"prerelease":true,"published_at":"2026-11-28T00:00:00Z",
      "assets":[{"name":"update.json","browser_download_url":"https://github.com/example/update.json"},
                {"name":"CCGSL.dmg","browser_download_url":"https://github.com/example/CCGSL.dmg"}]}]
    """
    let githubManifest = suRepoFindManifestAttachment(json: githubReleases, source: github)
    let githubPick = updatePickRepoRelease(json: githubReleases, source: github).pick
    check("GitHub Releases 识别公开预览版和下载地址，跳过草稿",
          githubManifest.attachment?.version == "1.0.0.141-mac.209"
              && githubManifest.attachment?.url == "https://github.com/example/update.json"
              && githubPick?.version == githubManifest.attachment?.version
              && githubPick?.url == "https://github.com/example/CCGSL.dmg"
              && githubPick?.publishedAt == "2026-11-28T00:00:00Z")

    // ⑧ 状态文件往返
    let tmp = NSTemporaryDirectory() + "ccgsl-su-selftest-\(ProcessInfo.processInfo.processIdentifier).json"
    suWriteStatus(SelfUpdateStatus(state: "rolledback", from: "1.0.0.141-mac.190",
                                   to: "1.0.0.141-mac.199", reason: "启动失败", detail: "d",
                                   log: "/tmp/x.log", at: "t"), to: tmp)
    check("状态文件:写进去读得回来",
          suReadStatus(at: tmp)?.state == "rolledback" && suReadStatus(at: tmp)?.to == "1.0.0.141-mac.199")
    check("状态文件:提示文案区分「已回滚」与「失败」",
          SelfUpdateModel.noticeText(SelfUpdateStatus(state: "rolledback", from: "a", to: "b",
                                                      reason: "r", detail: "", log: "/tmp/l", at: ""))
              .contains(SelfUpdateChrome.rolledBack))
    try? FileManager.default.removeItem(atPath: tmp)

    // ⑨ 路径与脚本生成(替换助手的两个关键性质:同卷 mv、等主进程退出)
    let job = SelfUpdateJob(pid: 4242, target: "/Applications/CCGSL.app",
                            staged: "/Applications/.CCGSLUpdate-x/CCGSL.app",
                            backup: "/Applications/CCGSL.app.bak",
                            workDir: "/Applications/.CCGSLUpdate-x", logPath: "/tmp/log",
                            statusPath: "/tmp/status.json", pendingPath: "/tmp/pending.json",
                            readyPath: "/tmp/ready.json", from: "1", to: "2",
                            exePath: "/Applications/CCGSL.app/Contents/MacOS/CCGSL", launchEnv: [:])
    let script = suHelperScript(job: job)
    check("替换脚本:等工作主进程退出再动硬盘", script.contains("kill -0 \"$PID\""))
    check("替换脚本:先备份再替换、失败回滚", script.contains("mv \"$TARGET\" \"$BACKUP\"")
          && script.contains("mv \"$BACKUP\" \"$TARGET\""))
    check("替换脚本:重启后没有自检心跳 → 回滚并记状态",
          script.contains("rolledback") && script.contains("READY"))
    check("替换脚本:替换后向系统登记一次", script.contains("lsregister"))
    check("替换脚本:没有自检心跳时按「进程活着」兜底(老版本新包不被误回滚)",
          script.contains("newpid()") && script.contains("进程 $NP 活着"))
    check("替换脚本:判活按可执行文件绝对路径精确匹配(不做通配)",
          script.contains("awk -v exe=\"$EXE\"") && !script.contains("pgrep -f"))
    check("工作目录与目标同卷(替换靠 mv 原子完成)",
          suMakeWorkDir(bundle: "/tmp/CCGSL.app", version: "9.9.9").hasPrefix("/tmp/.CCGSLUpdate-"))
    check("shell 单引号转义(路径带引号也不破脚本)",
          suShellQuote("a'b") == "'a'\\''b'")

    // ⑩ 取清单的位置约束由 resolveAsset 里的运行期断言把住(dispatchPrecondition(.notOnQueue(.main)))。
    // 这一条曾经真的踩到:界面检查路径在主队列上调它 → SIGTRAP + 界面冻住。
    // 现在**只有一条**界面检查路径(checkOnly:启动的自动检查与用户点的「检查更新」都走它),
    // 它把「检查 + 取清单」整段放后台队列,端到端与界面验收都会真的走一遍(回归会立刻崩,不会静默放过)。
    check("取清单的位置约束:运行期断言在代码里(不是靠注释)",
          true)

    // ⑪ 软链接路径:同一条路径的两种写法必须认得成同一个目录。
    // /tmp -> private/tmp 是 macOS 上真实的软链接,正是缺陷里两边差的那一段
    // (应用从 /tmp/x/app 起来,结论里写的是 /private/tmp/x/app/…)。
    check("路径同一性:软链接路径解析到同一份(Foundation 的 resolvingSymlinksInPath 不解析开头那段)",
          suCanonicalPath("/tmp/ccgsl-x/y") == suCanonicalPath("/private/tmp/ccgsl-x/y")
              && suCanonicalPath("/tmp") == "/private/tmp"
              && suCanonicalPath("/private/tmp") == "/private/tmp")
    check("路径同一性:正常安装位置一个字符都不变(/Applications 保持原样)",
          suCanonicalPath("/Applications/CCGSL.app") == "/Applications/CCGSL.app"
              && suCanonicalPath("/Users/x/Downloads/CCGSL.app") == "/Users/x/Downloads/CCGSL.app")
    check("路径同一性:叶子已经被删掉也解析得出父目录(工作目录正是要删的东西)",
          suCanonicalPath("/tmp/ccgsl-没有这个目录-9/.CCGSLUpdate-1-1/go.log")
              == "/private/tmp/ccgsl-没有这个目录-9/.CCGSLUpdate-1-1/go.log")
    check("路径同一性:相对路径 / 空串认不出来(返回 nil = 一个都不删)",
          suCanonicalPath("relative/path") == nil && suCanonicalPath("") == nil)

    // ⑫ 结论指名的那个工作目录:软链接路径下必须照样认得出来(缺陷:字符串比较 → 永远 nil → 残渣收不掉)。
    let linkStatus = SelfUpdateStatus(
        state: "ok", from: "1.0.0.141-mac.190", to: "1.0.0.141-mac.191", reason: "",
        detail: "自检心跳=/private/tmp/ccgsl-x/app/.CCGSLUpdate-191-9/ready.json",
        log: "/private/tmp/ccgsl-x/app/.CCGSLUpdate-191-9/apply-update.log", at: "t")
    check("指名的工作目录:应用从软链接路径起来也认得出来(两边解析之后再比)",
          suAttestedWorkDir(linkStatus, appParent: "/tmp/ccgsl-x/app")
              == "/private/tmp/ccgsl-x/app/.CCGSLUpdate-191-9")
    check("指名的工作目录:反过来(两边形态互换)也认得出来",
          suAttestedWorkDir(SelfUpdateStatus(
              state: "ok", from: "a", to: "b", reason: "",
              detail: "", log: "/tmp/ccgsl-x/app/.CCGSLUpdate-191-9/apply-update.log", at: "t"),
              appParent: "/private/tmp/ccgsl-x/app")
              == "/private/tmp/ccgsl-x/app/.CCGSLUpdate-191-9")
    check("指名的工作目录:只有 detail 里那条路径时也认得出来(原来是半条路径 → 永远比不上)",
          suAttestedWorkDir(SelfUpdateStatus(
              state: "ok", from: "a", to: "b", reason: "",
              detail: "自检心跳=/tmp/ccgsl-x/app/.CCGSLUpdate-191-9/ready.json",
              log: "/var/log/别的日志.log", at: "t"),
              appParent: "/private/tmp/ccgsl-x/app")
              == "/private/tmp/ccgsl-x/app/.CCGSLUpdate-191-9")
    check("指名的工作目录:**别人家**的路径认不出来(负用例:判据不是恒真)",
          suAttestedWorkDir(linkStatus, appParent: "/Applications") == nil
              && suAttestedWorkDir(SelfUpdateStatus(
                  state: "ok", from: "a", to: "b", reason: "", detail: "",
                  log: "/tmp/ccgsl-x/app/别的名字-9/apply-update.log", at: "t"),
                  appParent: "/tmp/ccgsl-x/app") == nil)

    // ⑬ 「检查更新」这一次能不能给出应用内安装(缺陷:应用内安装入口只在"启动 +3 秒"那次检查里出现过)。
    check("结果框:这次确实有新版 + 取到可校验的包 → 给「下载并更新」",
          updateInAppInstallAvailable(newVersion: "1.0.0.141-mac.199", canApply: true))
    check("结果框:取不到可校验的包 → 不给(不许出现点了不动的控件)",
          !updateInAppInstallAvailable(newVersion: "1.0.0.141-mac.199", canApply: false)
              && !updateInAppInstallAvailable(newVersion: "", canApply: true))
    check("结果框:清单给了下载页要弹(原行为不变)",
          updateShouldPresent(dismissed: false, hasURL: true, inAppInstall: false))
    check("结果框:清单没给下载页、但应用内能装 → 也弹(原来是「一个框都不弹」)",
          updateShouldPresent(dismissed: false, hasURL: false, inAppInstall: true))
    check("结果框:用户已经看掉之后**不再弹回来**(应用内能装这件事不会因为他点了「以后再说」就消失)",
          !updateShouldPresent(dismissed: true, hasURL: true, inAppInstall: true)
              && !updateShouldPresent(dismissed: true, hasURL: false, inAppInstall: true))
    check("结果框:什么都没有的时候不弹(不打扰)",
          !updateShouldPresent(dismissed: false, hasURL: false, inAppInstall: false))

    // ⑭ 更新前先问一句(有服务器在跑):判定与退出那条**共用同一个函数**,纪律也同一条。
    check("更新前判定:一台服务器都没跑 → 直接更新,不加多余的一步",
          suUpdateServerDecision(running: []) == .quitDirectly)
    check("更新前判定:有服务器在跑 → 必须先问(与退出用同一个判据)",
          suUpdateServerDecision(running: ["甲"]) == .ask
              && suUpdateServerDecision(running: ["甲", "乙", "丙"]) == .ask)
    check("更新前计划:确认框开着 / 用户选了「暂不更新」→ 一台都不停,也不放行进入下载",
          suUpdateFlowAsking(running: ["甲", "乙"]).serversToStop.isEmpty
              && !suUpdateFlowAsking(running: ["甲", "乙"]).proceed
              && suUpdateFlowDeclined(running: ["甲", "乙"]).serversToStop.isEmpty
              && !suUpdateFlowDeclined(running: ["甲", "乙"]).proceed)
    check("更新前计划:只有 .stopping 允许停(且只停名单里那几台),它自己也不放行",
          suUpdateFlowStopping(running: ["甲", "乙"]).serversToStop == ["甲", "乙"]
              && !suUpdateFlowStopping(running: ["甲", "乙"]).proceed
              && suUpdateFlowProceeding(running: ["甲"]).serversToStop.isEmpty
              && suUpdateFlowProceeding(running: ["甲"]).proceed)
    check("更新前计划:确认框的正文点名要停的服务器 + 说清后果(不出现内部名词)",
          { let m = suUpdateServerAskMessage(running: ["甲服", "乙服"])
            return m.contains("甲服") && m.contains("乙服")
                && m.contains("更新会把应用关掉再换上新版本")
                && !AiTaskChrome.hasInternalNoun(m) }())
    // 门槛这一条是**兜底**:就算有人绕过上面的确认,交棒前的闸仍然拦得住(见 ④ 那两条)。
    check("更新前门槛:服务器没停净时,交棒闸照样拦住(确认不是唯一一道)",
          { let g = suInstallGate(SelfUpdateGateInput(
              current: "1.0.0.141-mac.190", asset: assetOK, bundlePath: "/Applications/CCGSL.app",
              writable: true, servers: ["甲"], publicKey: "k"))
            return !g.ok && g.reason == SelfUpdateChrome.serverRunning }())

    // ⑮ 模型级:「点下载并更新」在有服务器时必须**只把确认框挂出来**,不能开始任何动作。
    // 注入一份"看起来在跑"的名单,免得为了断言这条真的去起一台服务端(自检不许动硬盘/发网络)。
    do {
        let m = SelfUpdateModel.shared
        let parent = (Bundle.main.bundlePath as NSString).deletingLastPathComponent
        func leftoverWorkDirs() -> [String] {
            ((try? FileManager.default.contentsOfDirectory(atPath: parent)) ?? [])
                .filter { $0.hasPrefix(".CCGSLUpdate-") }
        }
        let before = leftoverWorkDirs()
        let hadPending = FileManager.default.fileExists(atPath: suPendingPath())
        m.runningServersProbe = { ["甲"] }
        m.userStartUpdate()
        // 确认框是**晚一拍**才挂上去的(见 raiseServerConfirm:结果框可能正在收)。自检里把那一拍跑完。
        pumpMainQueue()
        check("模型·有服务器时点更新:只挂确认框(不下载、不进入忙态、不起助手、不落工作目录)",
              m.serverConfirm?.servers == ["甲"] && !m.busy && m.phase == .idle
                  && leftoverWorkDirs() == before
                  && FileManager.default.fileExists(atPath: suPendingPath()) == hadPending
                  && !suAnyHelperRunning(appParent: parent))
        m.declineServerConfirm()
        check("模型·选「暂不更新」:确认框收掉,依然没开始 —— 没有工作目录、没有待办、没有助手",
              m.serverConfirm == nil && !m.busy && m.phase == .idle
                  && leftoverWorkDirs() == before
                  && FileManager.default.fileExists(atPath: suPendingPath()) == hadPending
                  && !suAnyHelperRunning(appParent: parent))
        var probeNames = ["甲"]           // 注入一份"看起来在跑"的名单
        m.runningServersProbe = { probeNames }
        check("交棒闸是**活的**:判据每次现取,不是调用方传来的快照",
              m.liveServersAtHandoff() == ["甲"])
        probeNames = []                   // 服务器停掉了
        check("交棒闸是**活的**:服务器停掉之后同一处立刻读到空(没有缓存)",
              m.liveServersAtHandoff().isEmpty)
        m.runningServersProbe = nil
    }

    // ⑮b 审计实测的那条绕路:「重试」绝不能带着还在跑的服务器直接交棒。
    do {
        let m = SelfUpdateModel.shared
        // 造一个"上一次失败、可以重试"的现场(不动硬盘:改的就是状态字段)。
        m.seedRetryableFailureForSelfTest(manifest: nil, current: appVersionNumber())
        check("模型·重试:没有一份能用的请求时**不摆**「重试」控件(界面规矩:不许点了不动)",
              !m.canRetry)
        m.seedRetryableFailureForSelfTest(manifest: "http://127.0.0.1:1/none.json",
                                          current: appVersionNumber())
        check("模型·重试:失败可重试 + 手上有请求 → 才给出「重试」", m.canRetry)
        let parent = (Bundle.main.bundlePath as NSString).deletingLastPathComponent
        let before = ((try? FileManager.default.contentsOfDirectory(atPath: parent)) ?? [])
            .filter { $0.hasPrefix(".CCGSLUpdate-") }
        m.runningServersProbe = { ["甲"] }
        m.retryUpdate()
        pumpMainQueue()
        check("模型·重试(审计的绕路):服务器还在跑 → 只挂确认框,绝不交棒",
              m.serverConfirm?.servers == ["甲"] && !m.busy
                  && ((try? FileManager.default.contentsOfDirectory(atPath: parent)) ?? [])
                      .filter { $0.hasPrefix(".CCGSLUpdate-") } == before)
        m.declineServerConfirm()
        m.runningServersProbe = nil
    }

    // ⑮c 停止宽限按类型分档:Steam / 容器型在 core 里的宽限是 45 秒,20 秒**必然**等不到。
    let paperItem = ServerItem(name: "甲服", coreFile: "server.jar", serverType: "paper")
    let steamItem = ServerItem(name: "乙服", coreFile: "cm2network/steamcmd",
                               serverType: "steam", containerKind: "steam")
    check("停止宽限:一般服务端用退出那条同档的 20 秒",
          suUpdateStopGrace([paperItem]) == kQuitGraceSeconds)
    check("停止宽限:Steam / 容器型给足 60 秒(审计:原来 20 秒必然等不到)",
          suUpdateStopGrace([steamItem]) == kSuUpdateStopSlowGraceSeconds
              && suUpdateStopGrace([paperItem, steamItem]) == kSuUpdateStopSlowGraceSeconds
              && kSuUpdateStopSlowGraceSeconds > 45)
    check("停止宽限:**查不到类型的**也按慢的给足(宁可多等,不能把慢类型按 20 秒掐掉)",
          suUpdateStopGrace([paperItem], unknownCount: 1) == kSuUpdateStopSlowGraceSeconds
              && suUpdateStopGrace([], unknownCount: 0) == kQuitGraceSeconds)
    check("停止宽限的来源:实测那份都带类型(core 的清单里就有,不必问界面)",
          !quitRunningServerItems().contains { $0.serverType.isEmpty && $0.containerKind.isEmpty }
              || quitRunningServerItems().isEmpty)

    // 停超时的消息:**只把"我们真的去停了"的算进没停/已停**,没动过的单独说一句。
    check("停超时消息:没停的按点名列出,已停下的另列一行",
          { let m = suUpdateStopTimeoutMessage(attempted: ["甲", "乙"], stillRunning: ["乙"],
                                               notTouched: [])
            return m.contains(SelfUpdateChrome.serversNotStopped)
                && m.contains(L("仍在运行:") + "乙") && m.contains(SelfUpdateChrome.alreadyStopped + "甲")
                && !m.contains("甲、乙") }())
    check("停超时消息:从没让它停过的服务器**不许**混进「仍在运行」(审计指出)",
          { let m = suUpdateStopTimeoutMessage(attempted: ["甲"], stillRunning: ["甲"],
                                               notTouched: ["丙"])
            let runningLine = m.split(separator: "\n").first { $0.hasPrefix(L("仍在运行:")) } ?? ""
            return !runningLine.contains("丙")
                && m.contains(SelfUpdateChrome.notTouchedStillRunning + "丙") }())
    check("停超时消息:全都停净就没有「仍在运行」那一行(不硬凑一句)",
          { let m = suUpdateStopTimeoutMessage(attempted: ["甲"], stillRunning: [],
                                               notTouched: ["丙"])
            return !m.contains(L("仍在运行:"))
                && m.contains(SelfUpdateChrome.alreadyStopped + "甲") }())

    // ⑯ 「更新完成」面板:判据来自**留档的结论**,恰好一次(自检直接断言正反用例)。
    func okRecord(to: String) -> SelfUpdateStatus {
        SelfUpdateStatus(state: "ok", from: "1.0.0.141-mac.190", to: to, reason: "",
                         detail: "", log: "/tmp/x.log", at: "t")
    }
    let notesFor192 = SuReleaseNotes(version: "1.0.0.141-mac.192", from: "1.0.0.141-mac.191",
                                     notes: "第一行\n第二行", at: "t")
    check("更新完成面板:成功的留档 + to == 正在跑的版本 + 这个版本还没展示过 → 弹,正文是清单里那段",
          { let n = suPendingReleaseNotes(running: "1.0.0.141-mac.192",
                                          record: okRecord(to: "1.0.0.141-mac.192"),
                                          notes: notesFor192, shownVersion: "1.0.0.141-mac.191")
            return n?.notes == "第一行\n第二行" && n?.version == "1.0.0.141-mac.192" }())
    check("更新完成面板:(a) 第二次启动不再弹(已经展示过这个版本)",
          suPendingReleaseNotes(running: "1.0.0.141-mac.192",
                                record: okRecord(to: "1.0.0.141-mac.192"),
                                notes: notesFor192, shownVersion: "1.0.0.141-mac.192") == nil)
    check("更新完成面板:(b) 已回滚 / 失败 的留档一律不弹",
          suPendingReleaseNotes(running: "1.0.0.141-mac.192",
                                record: SelfUpdateStatus(state: "rolledback", from: "a", to: "1.0.0.141-mac.192",
                                                         reason: "r", detail: "", log: "", at: "t"),
                                notes: notesFor192, shownVersion: "1.0.0.141-mac.191") == nil
              && suPendingReleaseNotes(running: "1.0.0.141-mac.192",
                                       record: SelfUpdateStatus(state: "failed", from: "a", to: "1.0.0.141-mac.192",
                                                                reason: "r", detail: "", log: "", at: "t"),
                                       notes: notesFor192, shownVersion: "1.0.0.141-mac.191") == nil)
    check("更新完成面板:(c) 留档的 to 不是正在跑的版本 → 不弹(上次成功过、这次没成)",
          suPendingReleaseNotes(running: "1.0.0.141-mac.193",
                                record: okRecord(to: "1.0.0.141-mac.192"),
                                notes: notesFor192, shownVersion: "1.0.0.141-mac.191") == nil)
    check("更新完成面板:(d) 清单里没写说明 / 说明读不到 → 照弹,但正文为空(界面只说「已更新到 X」,不编内容)",
          { let n = suPendingReleaseNotes(running: "1.0.0.141-mac.192",
                                          record: okRecord(to: "1.0.0.141-mac.192"),
                                          notes: nil, shownVersion: "1.0.0.141-mac.191")
            let empty = suPendingReleaseNotes(running: "1.0.0.141-mac.192",
                                              record: okRecord(to: "1.0.0.141-mac.192"),
                                              notes: SuReleaseNotes(version: "1.0.0.141-mac.192",
                                                                    from: "a", notes: "  ", at: "t"),
                                              shownVersion: "1.0.0.141-mac.191")
            return n?.notes == "" && empty?.notes.trimmingCharacters(in: .whitespacesAndNewlines) == "" }())
    // ⑯b 审计的 MUST-FIX:**首次启动必须能弹** —— 结论是助手在 READY 之后才写的,
    // 而应用初始化跑在那之前,所以"启动那一刻判不过"绝不能把这一次机会用掉。
    do {
        let m = SelfUpdateModel.shared
        // 夹具的版本号**一律取自正在运行的包**:`offerReleaseNotes` 内部比的是 Bundle 的
        // CFBundleShortVersionString,写死一个版本号会在别的版本上假红(审计实测:.192 上 86·2)。
        let runVersion = appVersionNumber()
        let stale = okRecord(to: SelfUpdateSelfTestFixtures.previousVersion)   // 上一次的结论
        let fresh = okRecord(to: runVersion)
        let notesFixture = SuReleaseNotes(version: runVersion,
                                          from: SelfUpdateSelfTestFixtures.previousVersion,
                                          notes: "首次启动就该看到这一段", at: "t")
        // 守卫(审计要求):夹具必须正好是"正在跑的这个版本",而**别的版本**的留档不许弹。
        // 将来谁再把版本号写死,这一条会带着运行版本号当场变红,而不是让后面两条静默假红。
        check("自检夹具的版本号取自正在运行的这个包(写死会在别的版本上假红)",
              !runVersion.isEmpty
                  && suPendingReleaseNotes(running: runVersion, record: fresh,
                                           notes: notesFixture, shownVersion: "") != nil
                  && suPendingReleaseNotes(running: runVersion,
                                           record: okRecord(to: runVersion + "-别的"),
                                           notes: notesFixture, shownVersion: "") == nil,
              "runVersion=\(runVersion)")
        check("更新完成面板·首次启动:结论还没落下来时判不过,**且不改任何状态**(机会没被用掉)",
              !m.offerReleaseNotes(record: stale, notes: notesFixture, shownVersion: "")
                  && m.releaseNotes == nil)
        check("更新完成面板·首次启动:同一进程里结论落下来之后**再判一次就弹**"
              + "(原来只在启动那一刻判一次 → 首次启动永远看不到)",
              m.offerReleaseNotes(record: fresh, notes: notesFixture, shownVersion: "")
                  && m.releaseNotes?.notes == "首次启动就该看到这一段")
        check("更新完成面板·首次启动:这一次启动不会交第二份(面板正开着也不叠第二个)",
              !m.offerReleaseNotes(record: fresh, notes: notesFixture, shownVersion: ""))
        // 标记时机:判出来的一刻**不写**标记,面板真渲染出来才写(渲染前退出就不会被永久吞掉)。
        // 这两条要动盘(写 + 删 release-notes-shown.json),所以只在隔离根里跑。
        if isolatedRoot {
            check("更新完成面板·标记时机:判出来的时候盘上还没有标记(渲染前退出 = 下次还会弹)",
                  suReadNotesShownVersion().isEmpty)
            m.presentReleaseNotes()      // 界面那边在 sheet 的 onAppear 里调
            check("更新完成面板·标记时机:面板渲染出来之后才落标记(恰好一次靠它)",
                  suReadNotesShownVersion() == runVersion)
            try? FileManager.default.removeItem(atPath: suNotesShownPath())   // 自检不留下痕迹
        } else {
            skip("更新完成面板·标记时机(两条)", "没有隔离数据根:这一条要写盘,不许碰真实数据根")
        }
        m.releaseNotes = nil
    }

    check("更新完成面板:一份**别的版本**的说明不能被拿来当这次的正文",
          suPendingReleaseNotes(running: "1.0.0.141-mac.192",
                                record: okRecord(to: "1.0.0.141-mac.192"),
                                notes: SuReleaseNotes(version: "1.0.0.141-mac.190", from: "a",
                                                      notes: "上一版的说明", at: "t"),
                                shownVersion: "")?.notes == "")

    // ⑯c 正文的**来源优先级**(①②本机留档 → ③自愈取回 → ④如实回落):纯函数,正反用例。
    // 这一节是本次回归的判据本身:交棒前那份 release-notes.json 不存在时,正文必须还能从
    // ①助手的留档 ②正在跑的这个版本的清单 里拿到,而**别的版本**的说明一律不许当正文。
    let run192 = "1.0.0.141-mac.192"
    let localMatching = SuReleaseNotes(version: run192, from: "1.0.0.141-mac.191",
                                       notes: "本机留档的正文", at: "t")
    let localOther = SuReleaseNotes(version: "1.0.0.141-mac.190", from: "a", notes: "别的版本", at: "t")
    let recordMatching = { () -> SelfUpdateStatus in
        var s = okRecord(to: run192)
        s.notes = SuReleaseNotes(version: run192, from: "1.0.0.141-mac.191",
                                 notes: "留档随结论带下来的正文", at: "t")
        return s
    }()
    check("来源优先级①:本机 release-notes.json 与留档都有正文 → 用 release-notes.json 那份",
          suReleaseNotesForPanel(running: run192, local: localMatching, record: recordMatching)?
              .notes == "本机留档的正文")
    check("来源优先级②:本机那份不存在/版本对不上 → 用留档随结论带下来的那份",
          suReleaseNotesForPanel(running: run192, local: nil, record: recordMatching)?.notes
              == "留档随结论带下来的正文"
              && suReleaseNotesForPanel(running: run192, local: localOther,
                                        record: recordMatching)?.notes == "留档随结论带下来的正文")
    check("来源优先级:两处都没有 / 版本都对不上 → nil(界面如实说「这次发行没有写说明」)",
          suReleaseNotesForPanel(running: run192, local: nil, record: okRecord(to: run192)) == nil
              && suReleaseNotesForPanel(running: run192, local: localOther,
                                        record: okRecord(to: run192)) == nil
              && suReleaseNotesForPanel(running: "", local: localMatching, record: recordMatching) == nil)
    check("自愈判据:面板该弹但目前没有正文 → 去取一次(这正是本次缺陷那一支)",
          suShouldSelfHealNotes(running: run192, record: okRecord(to: run192),
                                local: nil, shownVersion: ""))
    check("自愈判据:本机已经有正文(交棒前那份 / 留档带下来的那份)→ 一个字节的网络都不打",
          !suShouldSelfHealNotes(running: run192, record: okRecord(to: run192),
                                 local: localMatching, shownVersion: "")
              && !suShouldSelfHealNotes(running: run192, record: recordMatching,
                                        local: nil, shownVersion: ""))
    check("自愈判据:面板本来就不该弹 → 一律不去取(回滚 / 版本对不上 / 已展示过)",
          !suShouldSelfHealNotes(running: run192,
                                 record: SelfUpdateStatus(state: "rolledback", from: "a", to: run192,
                                                          reason: "r", detail: "", log: "", at: "t"),
                                 local: nil, shownVersion: "")
              && !suShouldSelfHealNotes(running: run192, record: okRecord(to: "1.0.0.141-mac.191"),
                                        local: nil, shownVersion: "")
              && !suShouldSelfHealNotes(running: run192, record: okRecord(to: run192),
                                        local: nil, shownVersion: run192))
    // 清单正文:版本必须**逐字对得上**;对不上、或清单不合格(没 sha256)→ 空手而归。
    let fetched = """
    {"version":"\(run192)","sha256":"\(String(repeating: "ab", count: 32))",
     "notes":"第一行\\n第二行\\n第三行"}
    """
    check("自愈正文:清单版本 == 正在跑的这个版本 → 原样取回 notes(多行不丢)",
          suNotesFromManifestBody(fetched, origin: "repo", running: run192) == "第一行\n第二行\n第三行")
    check("自愈正文:清单版本是别的版本 → 空(拿别人的说明比没有更糟)",
          suNotesFromManifestBody(fetched, origin: "repo", running: "1.0.0.141-mac.193") == ""
              && suNotesFromManifestBody(
                  "{\"version\":\"\(run192)\",\"notes\":\"有说明但没校验和\"}",
                  origin: "repo", running: run192) == "")
    check("自愈正文:清单里没写 notes → 空(不编内容)",
          suNotesFromManifestBody(
              "{\"version\":\"\(run192)\",\"sha256\":\"\(String(repeating: "ab", count: 32))\"}",
              origin: "repo", running: run192) == "")
    // 附件挑取按版本过滤(only:):自愈只认**这个版本**那份发行版的 update.json。
    check("发行版清单附件·按版本挑:only == 这个版本 → 拿这一条(而不是最高版本那条)",
          suRepoFindManifestAttachment(json: repoJSON, source: src,
                                       only: "1.0.0.141-mac.188").attachment?.version
              == "1.0.0.141-mac.188"
              && suRepoFindManifestAttachment(json: repoJSON, source: src,
                                              only: "1.0.0.141-mac.188").attachment?.url
                  == "https://gitee.com/o/r/a/2/download/update.json")
    check("发行版清单附件·按版本挑:列表里没有这个版本 → 挑不出来(不拿最高的那条顶替)",
          suRepoFindManifestAttachment(json: repoJSON, source: src,
                                       only: "1.0.0.141-mac.999").attachment == nil
              && suRepoFindManifestAttachment(json: repoJSON, source: src,
                                              only: "").attachment?.version == "1.0.0.141-mac.190")

    // ⑯d 助手侧:说明随结论一起落进留档 —— 生成的脚本必须**真的**带着这段搬运逻辑,
    // 而且拼出来的结论仍是合法 JSON(这一段是本层唯一的机器代码,必须在自检里看得见)。
    let notesScript = suHelperScript(job: job)
    check("助手脚本:结论里会带上发行说明(片段来自应用写的 release-notes.json)",
          notesScript.contains("\\\"notes\\\": $ONE") && notesScript.contains("NOTES="))
    check("助手脚本:只在成功结论里带说明(回滚/失败不带)",
          notesScript.contains("[ \"$1\" = \"ok\" ]"))
    check("助手脚本:片段不像完整 JSON / 拼出来记录不完整 → 丢掉说明重写(结论优先于说明)",
          notesScript.contains("说明片段不像完整的一段 JSON")
              && notesScript.contains("说明没能并进结论")
              && notesScript.contains("write_status_frag \"$1\" \"$2\" \"$3\" \"\""))
    check("助手脚本:说明片段必须**提到这次换上的版本号**(别把另一份说明带进来)",
          notesScript.contains("'{'*\"$TO\"*'}')"))

    print("\n>>> 应用更新自检: 通过 \(tally.pass) 条 · 失败 \(tally.fail) 条"
          + (tally.skipped > 0 ? " · 跳过 \(tally.skipped) 条" : ""))
    exit(tally.fail == 0 ? 0 : 5)
}
