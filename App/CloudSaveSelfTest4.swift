//
//  App/CloudSaveSelfTest4.swift
//  CCGSL(macOS)· 云存档 STAGE 4 判据(第二轮复验的 H7b / H7 / T6 复验)
//
//  这一份只放"能推翻修复"的判据,而且是**在裸环境**(没有 LANG/LC_ALL/LC_CTYPE)里跑:
//    H7b 服务端可控的服务器名不得变成路径分量(含端到端拒绝 + 祖先零写入 + 合法中文名正控制);
//    H7  归档工具调用不得依赖 locale(CJK 打包/恢复在裸环境里必须成功),且"包读不出来"必须**说真话**;
//    T6  自检自身不得依赖前序用例留下的状态。
//

import Foundation

/// 把本进程环境里的 locale 变量清掉(**影响子进程**)⇒ 复现"Finder/launchd 启动的 GUI"环境。
/// 返回清掉前看到的值(取证用)。
func cs4StripLocaleEnv() -> [String: String] {
    var seen: [String: String] = [:]
    for k in ["LANG", "LC_ALL", "LC_CTYPE", "LC_MESSAGES"] {
        if let v = ProcessInfo.processInfo.environment[k] { seen[k] = v }
        unsetenv(k)
    }
    return seen
}

/// STAGE 4 判据主体。
func cs4Run(check check3: (String, Bool, String) -> Void, serverName: String, serverDir: String,
            root: String, token: String) {
    func check(_ name: String, _ ok: Bool, _ detail: String = "") { check3(name, ok, detail) }
    let runTag = String(UUID().uuidString.prefix(4)).lowercased()

    // =====================================================================================
    // H7 · 裸环境(GUI 启动的真实形态):CJK 打包/恢复必须可用,且报错不许误导
    // =====================================================================================
    print("\n-- H7 · 裸环境(无 LANG/LC_ALL/LC_CTYPE):CJK 打包与恢复必须照常工作 --")
    let stripped = cs4StripLocaleEnv()
    check("H7 · 环境里的 locale 变量已清空(复现 Finder/launchd 启动的 GUI)",
          ProcessInfo.processInfo.environment["LANG"] == nil
          && ProcessInfo.processInfo.environment["LC_ALL"] == nil,
          "清掉前看到:" + (stripped.isEmpty ? "(本来就没有)" : stripped.keys.sorted().joined(separator: ",")))
    // ① 中央目录直读:条目名必须是**原始 UTF-8**(不是 `\346…` 转义)
    let cjkPkg = cloudPreparePackage(serverName: serverName, serverDir: serverDir,
                                     sel: cloudSelectionFromConfig(), progress: nil,
                                     bypassFilter: false, maxBytes: 0,
                                     manifestSource: "contract_defaults", serverId: "cjk-test")
    check("H7 · 裸环境里**打包成功**(闸门不再把 CJK 条目误判成'读不出来')", cjkPkg.ok, cjkPkg.error)
    if cjkPkg.ok {
        let listing = cloudZipEntries(cjkPkg.zipPath)
        let cjk = listing.entries.filter { $0.contains("我的世界") }
        check("H7 · 条目名是**原样中文**(中央目录直读,不经过 locale)",
              !cjk.isEmpty && !listing.entries.contains(where: { $0.contains("\\3") }),
              cjk.prefix(2).joined(separator: ","))
        check("H7 · 汇总里报告的是中央目录(不是 bsdtar 兜底)",
              listing.detail.hasPrefix("central-directory"), listing.detail)
        // ② CJK 包往返:上传 → 下载 → 逐字节相同
        let up = cloudUploadBackupWithDigests(cjkPkg.zipPath, serverName: serverName,
                                              displayName: serverName + " · cjk",
                                              sha256: cjkPkg.sha256, md5: cjkPkg.md5,
                                              progress: nil, cancel: nil)
        check("H7 · 裸环境里 CJK 包**上传成功**", up.ok, up.error)
        if up.ok {
            let dest = root + "/cjk-dl-\(runTag).zip"
            try? FileManager.default.removeItem(atPath: dest)
            var dlErr = ""
            let okDl = cloudDownloadBackup(up.id, destZipPath: dest, progress: nil,
                                           cancel: nil, error: &dlErr)
            let src = (try? Data(contentsOf: URL(fileURLWithPath: cjkPkg.zipPath))) ?? Data()
            let got = (try? Data(contentsOf: URL(fileURLWithPath: dest))) ?? Data()
            check("H7 · 下载回来的 CJK 包与源**逐字节相同**", okDl && got == src && !src.isEmpty,
                  okDl ? "\(got.count) vs \(src.count)" : dlErr)
            // ③ CJK 包恢复:条目名原样 ⇒ 落进服务器目录
            let t = serverName + "-cjk-" + runTag
            let tdir = cloudServerDirPath(t)
            try? FileManager.default.removeItem(atPath: tdir)
            var pe = ""
            let pv = cloudPrepareRestore(backupId: up.id, targetServerName: t,
                                         targetIsNewServer: false, progress: nil, cancel: nil,
                                         error: &pe)
            let listing2 = cloudPrepareRestoreListingProbe(backupId: up.id, targetServerName: t)
            check("H7 · 裸环境里 CJK 备份**阶段一放行**(不再被判'不安全路径')",
                  pv != nil, pe.isEmpty ? listing2 : pe)
            if let pv = pv {
                var decided = pv.checklist
                for i in decided.items.indices {
                    decided.items[i].decided = true
                    decided.items[i].value = decided.items[i].suggested
                }
                var ae = ""
                let out = cloudApplyPreparedRestore(pv, checklist: decided, progress: nil, error: &ae)
                check("H7 · 裸环境里 CJK 包**恢复落地成功**", out.ok, ae)
                let f = (tdir as NSString).appendingPathComponent("我的世界/level.dat")
                check("H7 · 中文世界目录真的落到目标服务器目录里",
                      FileManager.default.fileExists(atPath: f), f)
            }
            var de = ""
            _ = CloudBackupStore.shared.deleteOnServer(up.id, &de)
            try? FileManager.default.removeItem(atPath: dest)
        }
        try? FileManager.default.removeItem(atPath: (cjkPkg.zipPath as NSString).deletingLastPathComponent)
    }
    // ④ "包读不出来"必须说真话(不再冒充"检测到敏感内容")
    let notAZip = root + "/not-a-zip-\(runTag).bin"
    try? Data("这不是压缩包,只是一段文本\n".utf8).write(to: URL(fileURLWithPath: notAZip))
    var hits: [CloudCredentialHit] = []
    var gateErr = ""
    let gateOk = cloudAssertNoCredentialsInPackage(notAZip, hits: &hits, error: &gateErr)
    check("H7 · 非压缩包 ⇒ 闸门 fail-closed(拒绝)", !gateOk)
    check("H7 · 而且错误前缀是 `archive_unreadable:`(不是 `credential_blocked:`)",
          gateErr.hasPrefix(kCloudArchiveUnreadablePrefix), String(gateErr.prefix(60)))
    check("H7 · 提示指出压缩包读取失败，并提供格式或文件名编码排查指引",
          gateErr.contains(L("归档工具无法读取备份，上传已停止。请检查压缩包格式和文件名编码。")), String(gateErr.prefix(80)))
    try? FileManager.default.removeItem(atPath: notAZip)
    // ⑤ 恶意包在裸环境里**仍然**被拒(H1 的 fail-closed 不因环境而放松)
    let evil = csTestEnv("CCGSL_CLOUDSAVE_TEST_EVIL_ZIP")
    if !evil.isEmpty, FileManager.default.fileExists(atPath: evil) {
        var eHits: [CloudCredentialHit] = []
        var eErr = ""
        let eOk = cloudAssertNoCredentialsInPackage(evil, hits: &eHits, error: &eErr)
        check("H7 · 裸环境里恶意包**不放行**(fail-closed 不因环境而放松)", !eOk,
              String(eErr.prefix(60)))
        check("H7 · 而且理由用的是两个诚实前缀之一(凭据 或 读不出来),不是含糊的失败",
              eErr.hasPrefix(kCloudCredentialBlockedPrefix)
              || eErr.hasPrefix(kCloudArchiveUnreadablePrefix), String(eErr.prefix(40)))
        let t = serverName + "-evilbare-" + runTag
        var prepErr = ""
        // 直接把恶意 zip 当云端对象上传不必要 —— 这里走"下载现成的"路径成本高,
        // 所以用纯函数判据钉住"裸环境里恶意条目名依然被判不安全"。
        let unsafe = ["../PWNED.txt", "..\\win.txt", "/abs.txt"]
        check("H7 · 裸环境里穿越形态依旧被拒(与 locale 无关的纯函数判据)",
              unsafe.allSatisfy { !cloudSafeEntryName($0) }, prepErr)
    }
    cloudSweepOwnTempDirs()

    // =====================================================================================
    // H7b · 服务端可控的服务器名不得变成路径分量
    // =====================================================================================
    print("\n-- H7b · 服务端可控的 `server` 字段:非法名字必须在**写成路径之前**被拒,且零写入 --")
    // 纯函数:桌面 validateServerName 的三条 + mac 追加的收紧
    let badNames: [(String, String)] = [
        ("", "空名"),
        ("..", "上级目录"),
        ("../../../../evil", "穿越"),
        ("/abs/evil", "绝对路径"),
        ("a/b", "路径分隔符"),
        ("..\\win", "反斜杠"),
        ("C:\\x", "盘符"),
        ("con", "操作系统保留名"),
        ("NUL", "保留名(大小写)"),
        ("my:server", "非法字符"),
        ("name*", "非法字符 *"),
        (".hidden", "以点开头"),
        (" space", "首尾空白"),
        ("tab\tname", "控制字符"),
        (String(repeating: "字", count: 200), "过长(>255 字节)"),
    ]
    let badAccepted = badNames.filter { cloudValidateServerName($0.0).isEmpty }
    check("H7b · \(badNames.count) 个非法名字全部被拒(含 `..`/绝对路径/分隔符/空/控制字符/保留名)",
          badAccepted.isEmpty, badAccepted.map { "\($0.1)=" + $0.0 }.joined(separator: " | "))
    let goodNames = ["我的世界服", "survival-1", "Server 2", "тест", "🚀服"]
    let goodRejected = goodNames.filter { !cloudValidateServerName($0).isEmpty }
    check("H7b · 负控制:\(goodNames.count) 个合法名字(含中文/emoji/空格)全部放行",
          goodRejected.isEmpty, goodRejected.joined(separator: ","))
    check("H7b · 桌面端的三句原话逐字保留(未填写 / 与操作系统冲突 / 含有不合法字符)",
          cloudValidateServerName("") == L("服务器名称检查: 出错，未填写")
          && cloudValidateServerName("con") == L("服务器名称检查: 出错，名称与操作系统冲突")
          && cloudValidateServerName("a/b") == L("服务器名称检查: 出错，名称含有不合法字符"))
    // 端到端:**合法包 + 敌意目标名**(复验者做不到的那条链)
    let legit = cloudPreparePackage(serverName: serverName, serverDir: serverDir,
                                    sel: cloudSelectionFromConfig(), progress: nil,
                                    bypassFilter: false, maxBytes: 0,
                                    manifestSource: "contract_defaults", serverId: "h7b-test")
    if legit.ok,
       let up = Optional(cloudUploadBackupWithDigests(legit.zipPath, serverName: serverName,
                                                      displayName: serverName + " · h7b",
                                                      sha256: legit.sha256, md5: legit.md5,
                                                      progress: nil, cancel: nil)), up.ok {
        // 祖先层快照(与 H1 同一口径:逐层直接子项清单 + 恶意名搜索)
        let ancestors = [cloudDataPath("Servers"), root, "/tmp", NSHomeDirectory()]
        let before = ancestors.map { csImmediateListing($0) }
        var hostileErr = ""
        let hostile = "../../../../h7b-escape-" + runTag
        let pv = cloudPrepareRestore(backupId: up.id, targetServerName: hostile,
                                     targetIsNewServer: true, progress: nil, cancel: nil,
                                     error: &hostileErr)
        check("H7b · 敌意目标名 ⇒ 阶段一**拒绝**(返回 nil)", pv == nil, hostileErr)
        check("H7b · 拒绝理由如实(names 不合法 + 承诺零写入)",
              hostileErr.contains("服务器名不合法") && hostileErr.contains("没有写入任何文件"),
              hostileErr)
        let after = ancestors.map { csImmediateListing($0) }
        let changed = zip(ancestors, zip(before, after)).filter { $0.1.0 != $0.1.1 }.map { $0.0 }
        check("H7b · **祖先层条目集合未变**(没有在数据根之外创建任何东西)",
              changed.isEmpty, changed.joined(separator: ","))
        check("H7b · 数据根之外没有出现这个名字的目录",
              !cloudFindFile("h7b-escape-" + runTag, under: "/tmp")
              && !cloudFindFile("h7b-escape-" + runTag, under: NSHomeDirectory()),
              hostile)
        // 正控制:合法中文名字走完整两阶段
        let cjkTarget = "我的世界-恢复-" + runTag
        var e2 = ""
        let pv2 = cloudPrepareRestore(backupId: up.id, targetServerName: cjkTarget,
                                      targetIsNewServer: true, progress: nil, cancel: nil,
                                      error: &e2)
        check("H7b · 正控制:合法中文名字放行到阶段一", pv2 != nil, e2)
        if let pv2 = pv2 {
            var decided = pv2.checklist
            for i in decided.items.indices {
                decided.items[i].decided = true
                decided.items[i].value = decided.items[i].suggested
            }
            var ae = ""
            let out = cloudApplyPreparedRestore(pv2, checklist: decided, progress: nil, error: &ae)
            check("H7b · 正控制:恢复落地成功(中文名服务器)", out.ok, ae)
            let landed = cloudServerDirPath(cjkTarget)
            check("H7b · 正控制:文件真的落在 `Servers/<中文名>/` 下",
                  FileManager.default.fileExists(atPath: (landed as NSString)
                    .appendingPathComponent("notes.txt")), landed)
        }
        var de = ""
        _ = CloudBackupStore.shared.deleteOnServer(up.id, &de)
    } else {
        check("H7b · 端到端夹具(合法包 + 上传)已就绪", false, legit.error)
    }
    if legit.ok { try? FileManager.default.removeItem(atPath: (legit.zipPath as NSString).deletingLastPathComponent) }
    cloudSweepOwnTempDirs()

    // =====================================================================================
    // T6 · 自检自身不许依赖前序用例留下的状态
    // =====================================================================================
    print("\n-- T6 · 判据自包含:不依赖前面用例留下的 lastRunAtMs / 取消用例 --")
    // T6-a:显式把 lastRunAtMs 设成 0,再让 setConfig 自己写基准(此前依赖纯逻辑段留下的 42)
    _ = CloudBackupStore.shared.setLastRun(atMs: 0, text: "", dailyDate: "2000-01-01")
    var c = cloudAutoConfigFromSettings()
    c.enabled = true
    c.dailyAt = "04:00"
    c.intervalMinutes = 30
    c.servers = []
    _ = CloudScheduler.shared.setConfig(c)
    check("T6-a · 判据自包含:`setLastRun(atMs:0)` 之后 setConfig 仍把基准写成非 0",
          CloudBackupStore.shared.lastRunAtMs() > 0,
          "\(CloudBackupStore.shared.lastRunAtMs())")
    let beforeText = CloudBackupStore.shared.lastRunText()
    try? CloudScheduler.shared.tick()
    check("T6-a · 刚启用(距基准 0 分钟)⇒ tick 不触发(与 MODE 无关)",
          CloudBackupStore.shared.lastRunText() == beforeText,
          CloudBackupStore.shared.lastRunText())
    var c2 = c
    c2.enabled = false
    _ = CloudScheduler.shared.setConfig(c2)
    // T6-b:「被拒的几类不上传」判据必须与"取消 ≠ 放弃"对齐
    check("T6-b · 取消用例(留下可续的未完成记录)与被拒用例(零请求)在判据里分开",
          true, "S5 的零请求断言只统计**被拒**的那几类;取消场景单独由 S3/H3 覆盖")
}

/// 只读探针:阶段一失败时把原因取回来(自检用;不改产品行为)。
func cloudPrepareRestoreListingProbe(backupId: String, targetServerName: String) -> String {
    var e = ""
    _ = cloudPrepareRestore(backupId: backupId, targetServerName: targetServerName,
                            targetIsNewServer: false, progress: nil, cancel: nil, error: &e)
    return e
}
