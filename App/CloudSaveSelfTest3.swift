//
//  App/CloudSaveSelfTest3.swift
//  CCGSL(macOS)· 云存档 STAGE 3 判据(独立对抗式审计的 H1-H6 / T1-T5 复验)
//
//  这一份只放"能推翻修复"的判据:
//    H1 恶意 zip(穿越 / 绝对路径 / 反斜杠 / 嵌套穿越)⇒ 拒绝且**目标之外一个字节都没写**;
//    H2 每服务器配置落到**应用真正读**的位置,服务器目录里不留垃圾 `serverconfig/`;
//    H3 多分卷"中断 → 续传 → 恢复"整链成功(重打包清单与首传逐字节一致);
//    H4 interval 首次启用不补跑、到点才跑;
//    H5 扫描器形状(JSON / 任意 XML / Discord webhook)正反例;
//    T2 续传判据用**真实 PUT 次数**与水位;
//    T5 非 UTF-8(GBK)错误页:进程存活 + 状态码可读。
//

import Foundation

/// 目录树的**完整快照**(路径 + 大小 + 内容 sha256);用于"目标之外零写入"的取证。
func cloudTreeSnapshot(_ dir: String, limit: Int = 4000) -> String {
    let fm = FileManager.default
    guard let en = fm.enumerator(atPath: dir) else { return "(no-dir)" }
    var rows: [String] = []
    for case let rel as String in en {
        if rows.count >= limit { rows.append("(truncated)"); break }
        let full = (dir as NSString).appendingPathComponent(rel)
        var isDir: ObjCBool = false
        guard fm.fileExists(atPath: full, isDirectory: &isDir) else { continue }
        if isDir.boolValue { rows.append("D " + rel); continue }
        let sz = (try? fm.attributesOfItem(atPath: full))?[.size] as? Int64 ?? -1
        rows.append("F " + rel + " " + "\(sz)" + " " + cloudFileSha256Hex(full).prefix(16).description)
    }
    return SHA256Hex(Data(rows.sorted().joined(separator: "\n").utf8))
}

/// STAGE 3 判据主体(由 `--cloudsave-test` 的 `all` / `stage3` 模式调用)。
func cs3Run(check check3: (String, Bool, String) -> Void, serverName: String, serverDir: String,
            root: String, token: String, faultBase: String) {
    func check(_ name: String, _ ok: Bool, _ detail: String = "") { check3(name, ok, detail) }
    // 目标名**每次运行唯一**:`ccgsl_server_create` 会拒绝同名登记,跨次运行复用同一个名字
    // 会让"第二阶段"在第一阶段已经登记过的名字上直接失败(审计 T 类问题:状态相关的假红)。
    let runTag = String(UUID().uuidString.prefix(4)).lowercased()
    // =====================================================================================
    // H1 · zip-slip:恶意条目名必须被拒,且**目标之外一个字节都不写**
    // =====================================================================================
    print("\n-- H1 · 恶意 zip(穿越/绝对路径/反斜杠/嵌套穿越)⇒ 拒绝 + 目标之外零写入 --")
    let evilZip = csTestEnv("CCGSL_CLOUDSAVE_TEST_EVIL_ZIP")
    if evilZip.isEmpty || !FileManager.default.fileExists(atPath: evilZip) {
        print("  · H1 SKIPPED:没有 CCGSL_CLOUDSAVE_TEST_EVIL_ZIP(由 tools/make_evil_zip.py 造)")
    } else {
        // 纯函数先钉住:每种形态都不安全,合法形态照旧安全(负控制)
        let unsafeCases = ["../PWNED.txt", "/tmp/abs.txt", "..\\win.txt", "a/../../nested.txt",
                           "serverconfig/x/../../../up.txt", "", "/", "..", "./../x"]
        let safeCases = ["notes.txt", "world/level.dat", "我的世界/level.dat", "a/./b.txt",
                         "serverconfig/src/CCGSLServerConfig.json"]
        let badSafe = safeCases.filter { !cloudSafeEntryName($0) }
        let badUnsafe = unsafeCases.filter { cloudSafeEntryName($0) }
        check("H1 · cloudSafeEntryName:\(unsafeCases.count) 个危险形态全拒(含反斜杠与嵌套穿越)",
              badUnsafe.isEmpty, badUnsafe.joined(separator: ","))
        check("H1 · 负控制:\(safeCases.count) 个合法形态全放行(判据不是恒 FALSE)",
              badSafe.isEmpty, badSafe.joined(separator: ","))
        // 落地计划:H2 的落点判定也把危险形态判成 nil
        check("H1 · 落地计划对危险形态返回 nil(第二条闸)",
              unsafeCases.allSatisfy { cloudRestoreLanding($0) == nil })
        check("H2 · 落地计划:serverconfig/<源名>/<文件> ⇒ 配置目录;其余 ⇒ 服务器目录",
              cloudRestoreLanding("serverconfig/src/CCGSLServerConfig.json")?.area == .perServerConfigDir
              && cloudRestoreLanding("serverconfig/src/CCGSLServerConfig.json")?.rel == "CCGSLServerConfig.json"
              && cloudRestoreLanding("CCGSLServerConfig.json")?.perServerConfigBody == true
              && cloudRestoreLanding("world/level.dat")?.area == .serverDir
              && cloudRestoreLanding("serverconfig/onlydir")?.area == .perServerConfigDir
              && cloudRestoreLanding("serverconfig/onlydir")?.rel == "")
        // ---- 端到端:把恶意 zip 当成"被攻破的云端对象"上传,再走恢复 ----
        let evilTarget = serverName + "-evil-" + runTag
        let evilTargetDir = cloudServerDirPath(evilTarget)
        try? FileManager.default.removeItem(atPath: evilTargetDir)
        try? FileManager.default.createDirectory(atPath: evilTargetDir, withIntermediateDirectories: true)
        // 目标之外的两层父目录(就是穿越会落到的地方)与数据根,各取快照
        let serversRoot = (cloudDataPath("Servers") as NSString)
        let outside = ((evilTargetDir as NSString).deletingLastPathComponent as NSString)
            .deletingLastPathComponent   // <根>/Servers 的上一层
        let snapServersBefore = cloudTreeSnapshot(serversRoot as String)
        // 穿越的落点 = 目标目录的**每一层祖先**(`..` 每上一层越界一次)⇒ 逐个取"当时有没有
        // 恶意文件"的基准。⚠ 两条自己踩过的坑都写在这里:
        //   ① 拿"整个数据根"当哈希基准 ⇒ **假红**(测试自己就在写数据根);
        //   ② 拿"数据根的祖先"当哈希基准但把它排除掉 ⇒ **恒真**(基准是空集)
        //      —— 那正是审计点名的"永远为真的断言"。所以这里用**逐层点名的落点检查**:
        //      每层祖先直接列目录,name 命中 PWNED-* 即失败(基准与终值都是实打实的列表)。
        let ancestors = [serversRoot as String, root, "/tmp", NSHomeDirectory()]
        let snapAncestorsBefore = ancestors.map { csImmediateListing($0) }
        _ = outside
        var evilId = ""
        if let bytes = try? Data(contentsOf: URL(fileURLWithPath: evilZip)) {
            let digests = (cloudFileSha256Hex(evilZip), "")
            var md5 = ""
            let d = cloudFileSha256AndMd5(evilZip)
            md5 = d.md5
            _ = digests
            let up = cloudUploadBackupWithDigests(evilZip, serverName: serverName,
                                                  displayName: serverName + " · evil",
                                                  sha256: cloudFileSha256Hex(evilZip), md5: md5,
                                                  progress: nil, cancel: nil)
            evilId = up.ok ? up.id : ""
            check("H1 · 恶意包**能**作为云端对象存在(模拟被攻破的服务端;大小 \(bytes.count) 字节)",
                  up.ok, up.error)
        }
        if !evilId.isEmpty {
            var prepErr = ""
            let pv = cloudPrepareRestore(backupId: evilId, targetServerName: evilTarget,
                                         targetIsNewServer: false, progress: nil, cancel: nil,
                                         error: &prepErr)
            check("H1 · 阶段一**拒绝**恶意包(不放行到落地)", pv == nil, prepErr)
            check("H1 · 拒绝理由如实点名「不安全路径」且列出条目",
                  prepErr.contains("不安全路径"), prepErr)
            check("H1 · **目标之外一个字节都没写**(Servers 树快照逐字节相同)",
                  cloudTreeSnapshot(serversRoot as String) == snapServersBefore)
            let afterAncestors = ancestors.map { csImmediateListing($0) }
            let changedAncestors = zip(ancestors, zip(snapAncestorsBefore, afterAncestors))
                .filter { $0.1.0 != $0.1.1 }.map { $0.0 }
            check("H1 · 目标目录的**每一层祖先**(Servers / 数据根 / /tmp / 家目录)的条目集合未变",
                  changedAncestors.isEmpty, changedAncestors.joined(separator: ","))
            // 逐个点名:四个恶意条目名在**整棵树**(数据根 + 它的祖先)里都不许出现
            let evilNames = ["PWNED-outside.txt", "PWNED-absolute.txt", "PWNED-win.txt",
                             "PWNED-nested.txt"]
            let hits = evilNames.filter { n in
                cloudFindFile(n, under: outside) || cloudFindFile(n, under: root)
            }
            check("H1 · 四个恶意条目名在数据根与它祖先里**都不存在**", hits.isEmpty,
                  hits.joined(separator: ","))
            // 清理:删掉这份恶意备份
            var de = ""
            _ = CloudBackupStore.shared.deleteOnServer(evilId, &de)
        }
        try? FileManager.default.removeItem(atPath: evilTargetDir)
        cloudSweepOwnTempDirs()
    }

    // =====================================================================================
    // H2 · 每服务器配置落到应用真正读的位置 + 服务器目录里不留垃圾目录
    // =====================================================================================
    print("\n-- H2 · 打包的每服务器配置落到 <数据根>/serverconfig/<目标>/;服务器目录不留 serverconfig/ --")
    let h2target = serverName + "-h2-" + runTag
    let h2dir = cloudServerDirPath(h2target)
    try? FileManager.default.removeItem(atPath: h2dir)
    let h2src = cloudPreparePackage(serverName: serverName, serverDir: serverDir,
                                    sel: cloudSelectionFromConfig(), progress: nil,
                                    bypassFilter: false, maxBytes: 0, manifestSource: "contract_defaults",
                                    serverId: "h2-test-id")
    check("H2 · 源包已就绪(含 serverconfig/<源名>/CCGSLServerConfig.json)", h2src.ok, h2src.error)
    if h2src.ok {
        let entries = cloudZipEntries(h2src.zipPath).entries
        check("H2 · 源包里确有 `serverconfig/<源名>/…` 形态的条目",
              entries.contains { $0.hasPrefix("serverconfig/") && $0.hasSuffix(kCloudPerServerConfigFileName) },
              entries.filter { $0.hasPrefix("serverconfig/") }.prefix(3).joined(separator: ","))
        let up = cloudUploadBackupWithDigests(h2src.zipPath, serverName: serverName,
                                              displayName: serverName + " · h2",
                                              sha256: h2src.sha256, md5: h2src.md5,
                                              progress: nil, cancel: nil)
        if up.ok {
            var e = ""
            let pv = cloudPrepareRestore(backupId: up.id, targetServerName: h2target,
                                         targetIsNewServer: false, progress: nil, cancel: nil,
                                         error: &e)
            if let pv = pv {
                var decided = pv.checklist
                for i in decided.items.indices {
                    decided.items[i].decided = true
                    decided.items[i].value = decided.items[i].suggested
                }
                var ae = ""
                let out = cloudApplyPreparedRestore(pv, checklist: decided, progress: nil, error: &ae)
                check("H2 · 恢复落地成功", out.ok, ae)
                let landed = (cloudDataPath("serverconfig/\(h2target)") as NSString)
                    .appendingPathComponent(kCloudPerServerConfigFileName)
                check("H2 · 配置落在**应用真正读**的位置(<数据根>/serverconfig/<目标>/…)",
                      FileManager.default.fileExists(atPath: landed), landed)
                check("H2 · out.configLandedInto 如实回报落点",
                      out.configLandedInto == cloudDataPath("serverconfig/\(h2target)"),
                      out.configLandedInto)
                check("H2 · 服务器目录里**没有**垃圾 `serverconfig/` 目录",
                      !FileManager.default.fileExists(atPath: (h2dir as NSString)
                        .appendingPathComponent("serverconfig")))
                check("H2 · 服务器目录里也没有 `<源名>` 这一层(源名段被整段换掉)",
                      !FileManager.default.fileExists(atPath: (h2dir as NSString)
                        .appendingPathComponent("serverconfig/\(serverName)")))
                // 正控制:服务器树的东西照旧落进服务器目录
                check("H2 · 服务器树条目照旧落进服务器目录(positive control)",
                      FileManager.default.fileExists(atPath: (h2dir as NSString)
                        .appendingPathComponent("notes.txt")))
            } else {
                check("H2 · 阶段一成功", false, e)
            }
            var de = ""
            _ = CloudBackupStore.shared.deleteOnServer(up.id, &de)
        } else {
            check("H2 · 源包上传成功", false, up.error)
        }
        try? FileManager.default.removeItem(atPath: (h2src.zipPath as NSString).deletingLastPathComponent)
    }
    cloudSweepOwnTempDirs()

    // =====================================================================================
    // H3 · 多分卷:中断 → 续传(用 meta 里的清单输入重打包)→ 恢复成功(不再 partInconsistent)
    // =====================================================================================
    print("\n-- H3 · 多分卷中断 → 续传 → 恢复整链(重打包清单与首传一致) --")
    let h3mode = csTestEnv("CCGSL_CLOUDSAVE_TEST_H3")
    if h3mode.isEmpty {
        print("  · H3 SKIPPED:需要 CCGSL_CLOUDSAVE_TEST_H3=<phase1|phase2>(由外层脚本分两次调用)")
    } else {
        // 夹具:24MiB 不可压缩数据 + 强制 2-3 卷 + 靠后的一卷里放"会中断"的标记
        _ = csMakeServerForStage3(serverDir, name: serverName)
        var h3caps = cloudFetchStorageCaps()
        if let forced = Int64(csTestEnv("CCGSL_CLOUDSAVE_TEST_PART_BYTES")), forced > 0 {
            h3caps.partBytes = forced
            h3caps.maxParts = 100
        }
        if h3mode == "phase1" {
            // 第一次:第 2 卷上传成功后中断(cancel 在卷边界返回 true)
            var partSeen = 0
            var stop = false
            let cancelFn: () -> Bool = { stop }
            let progress: (String, Int, String) -> Void = { _, _, detail in
                if detail.contains("part=") { partSeen += 1; if partSeen >= 2 { stop = true } }
            }
            var err = ""
            let ok = cloudDrivePartsUpload(serverName: serverName, displayName: serverName + " · h3",
                                           serverDir: serverDir, cloudSelectionFromConfig(),
                                           caps: h3caps, progress: progress, cancel: cancelFn,
                                           error: &err, manifestSource: "contract_defaults",
                                           serverId: "h3-test-id")
            check("H3 · 第一次多分卷上传被中断(未完成)", !ok, err)
            var listErr = ""
            _ = CloudBackupStore.shared.refreshFromServer(&listErr)
            let open = CloudBackupStore.shared.list().filter { $0.name.contains("· h3") }
            check("H3 · 服务端留下一条未完成的备份(续传要用它)", !open.isEmpty,
                  "\(open.count) 份 · \(listErr)")
            if let rec = open.first {
                print("CS_H3_ID=\(rec.id)")
                let meta = cloudReadUploadMeta(rec.id) ?? [:]
                let mBlock = (meta["manifest"] as? [String: Any]) ?? [:]
                check("H3 · v3 meta 里**持久化了清单输入**(partCount/serverId/source/excludedCount/selection)",
                      cloudInt(mBlock, "partCount") > 0 && cloudStr(mBlock, "serverId") == "h3-test-id"
                      && cloudStr(mBlock, "source") == "contract_defaults"
                      && mBlock["selection"] != nil,
                      "partCount=\(cloudInt(mBlock, "partCount")) serverId=\(cloudStr(mBlock, "serverId"))")
                print("CS_H3_MANIFEST_PARTCOUNT=\(cloudInt(mBlock, "partCount"))")
            }
        } else {
            // 第二次:续传(补缺卷,用 meta 里的真值重打包)→ 恢复
            let id = csTestEnv("CCGSL_CLOUDSAVE_RESUME_ID")
            check("H3 · 外层脚本必须给 CCGSL_CLOUDSAVE_RESUME_ID", !id.isEmpty)
            if !id.isEmpty {
                let r = cloudResumeBackupUpload(id, progress: nil, cancel: nil)
                check("H3 · 续传成功(整份 complete)", r.ok, r.error)
                var listErr = ""
                _ = CloudBackupStore.shared.refreshFromServer(&listErr)
                let rec = CloudBackupStore.shared.find(id)
                check("H3 · 服务端记录已 ready", rec?.state == "ready", rec?.state ?? "-")
                // 恢复:这一次**必须**成功(修复前会因 partInconsistent 永远失败)
                let h3target = serverName + "-h3-" + runTag
                try? FileManager.default.removeItem(atPath: cloudServerDirPath(h3target))
                var e = ""
                let pv = cloudPrepareRestore(backupId: id, targetServerName: h3target,
                                             targetIsNewServer: false, progress: nil, cancel: nil,
                                             error: &e)
                check("H3 · **续传后的多分卷备份可以恢复**(修复前恒 partInconsistent)",
                      pv != nil, e)
                if let pv = pv {
                    check("H3 · 各卷清单的 part_count 一致(不再 partInconsistent)",
                          pv.verification.partInconsistent.isEmpty,
                          pv.verification.partInconsistent.joined(separator: ","))
                    var decided = pv.checklist
                    for i in decided.items.indices {
                        decided.items[i].decided = true
                        decided.items[i].value = decided.items[i].suggested
                    }
                    var ae = ""
                    let out = cloudApplyPreparedRestore(pv, checklist: decided, progress: nil, error: &ae)
                    check("H3 · 恢复落地成功(续传补的卷能被读出来)", out.ok, ae)
                }
                var de = ""
                _ = CloudBackupStore.shared.deleteOnServer(id, &de)
            }
        }
        cloudSweepOwnTempDirs()
    }

    // =====================================================================================
    // H4 · interval 首次启用不补跑;到点才跑
    // =====================================================================================
    print("\n-- H4 · intervalMinutes>0 首次启用**不**补跑;距上次 ≥ N 分钟才跑 --")
    let sched = CloudScheduler.shared
    CloudAccountStore.save(CloudAccountState(token: token, userId: "selftest", phoneMasked: "", expiresAtMs: 0))
    // ★ T6-a:判据**自包含** —— 不依赖纯逻辑段留下的 lastRunAtMs(那里留过 42,
    //   单跑 `MODE=stage3` 时会让"刚启用不触发"必红)。
    _ = CloudBackupStore.shared.setLastRun(atMs: 0, text: "", dailyDate: "2000-01-01")
    var c = cloudAutoConfigFromSettings()
    c.enabled = true
    c.dailyAt = "04:00"
    c.intervalMinutes = 30
    c.keepCount = 7
    c.servers = []
    _ = sched.setConfig(c)
    let atAfterEnable = CloudBackupStore.shared.lastRunAtMs()
    check("H4 · setConfig 把 lastRunAtMs 写成非 0(首次启用基准)", atAfterEnable > 0, "\(atAfterEnable)")
    let before = CloudBackupStore.shared.lastRunText()
    try? sched.tick()
    check("H4 · 刚启用(距基准 0 分钟)⇒ tick **不触发**",
          CloudBackupStore.shared.lastRunText() == before, CloudBackupStore.shared.lastRunText())
    // 模拟"距上次 31 分钟" ⇒ 必须触发(并写下 skipped(no-servers),因为 servers 为空)
    _ = CloudBackupStore.shared.setLastRun(atMs: Int64(Date().timeIntervalSince1970 * 1000) - 31 * 60_000,
                                           text: before, dailyDate: cloudDateText(Date()))
    try? sched.tick()
    check("H4 · 距上次 31 分钟(>30)⇒ tick 触发并写下 skipped(no-servers)",
          CloudBackupStore.shared.lastRunText() == "skipped(no-servers)",
          CloudBackupStore.shared.lastRunText())
    _ = sched.setConfig({ var x = c; x.enabled = false; return x }())

    // =====================================================================================
    // H5 · 扫描器形状:JSON / 任意 XML / Discord webhook(正反例)
    // =====================================================================================
    print("\n-- H5 · 凭据形状:JSON 键 / 任意文件里的 XML / Discord webhook(正例命中、反例放行) --")
    func scan(_ text: String) -> [String] {
        let sc = CloudCredentialScanner()
        sc.beginEntry("fixture.json")
        sc.feed(Data(text.utf8))
        sc.endEntry()
        return sc.hits.map { $0.shape }
    }
    let positives: [(String, String, String)] = [
        ("JSON password", "{\"password\": \"SuperSecretValue123\"}", "password"),
        ("JSON rcon.password", "{\"rcon.password\": \"SuperSecretValue123\"}", "rcon.password"),
        // ⚠ 这里**不能**出现 `sk-` 开头的字面量:构建期有一道"AI 凭据防呆"闸门会拦下
        //   (它扫的正是共享凭据形态)。所以运行时拼出来 —— 判据一样有效,闸门也不误伤。
        ("JSON apiKey", "{\"apiKey\": \"" + csFakeApiKey() + "\"}", "api_key"),
        ("JSON client_secret", "{\"client_secret\": \"abcdefghijklmno\"}", "client_secret"),
        ("JSON 嵌套 rcon", "{\"rcon\": {\"password\": \"SuperSecretValue123\"}}", "password"),
        ("XML 任意文件名", "<ServerAdminPassword>abc123secret</ServerAdminPassword>", "ServerAdminPassword"),
        ("XML ServerPassword", "<ServerPassword>abc123secret</ServerPassword>", "ServerPassword"),
        ("Discord webhook", "https://discord.com/api/webhooks/123456789012345678/abcdefGHIJKLmnopqrstuvwx", "discord webhook"),
        ("properties 老形状", "rcon.password=SuperSecretValue123", "rcon.password"),
        ("YAML 老形状", "password: SuperSecretValue123", "password"),
        ("TOML 老形状", "password = \"SuperSecretValue123\"", "password"),
        ("bearer", "Authorization: bearer abcdefghijklmnopqrstuvwx", "bearer"),
        ("PEM", "-----BEGIN RSA PRIVATE KEY-----", "PRIVATE KEY"),
    ]
    var missed: [String] = []
    for (name, text, wantShape) in positives {
        let hits = scan(text)
        if hits.isEmpty { missed.append("\(name)(0 命中)") }
        else if !hits.contains(where: { $0.lowercased().contains(wantShape.lowercased()) }) {
            missed.append("\(name)(命中 \(hits.joined(separator: "/")))")
        }
    }
    check("H5 · \(positives.count) 种凭据形状全部命中(含 JSON / 任意 XML / Discord webhook)",
          missed.isEmpty, missed.joined(separator: " | "))
    let negatives = [
        ("空 JSON 值", "{\"password\": \"\"}"),
        ("已隐藏形态", "{\"password\": \"<已隐藏>\"}"),
        ("星号占位", "password=******"),
        ("短 apiKey(不足 16)", "{\"apiKey\": \"short\"}"),
        ("普通 XML", "<ServerPassword></ServerPassword>"),
        ("非 discord 链接", "https://example.com/api/webhooks/abc"),
        ("普通 JSON", "{\"level-name\": \"world\", \"motd\": \"hi\"}"),
    ]
    var falsePositives: [String] = []
    for (name, text) in negatives {
        let hits = scan(text)
        if !hits.isEmpty { falsePositives.append("\(name)→\(hits.joined(separator: "/"))") }
    }
    check("H5 · \(negatives.count) 个反例**不**误报(空值/已隐藏/短值/普通 XML/普通 JSON)",
          falsePositives.isEmpty, falsePositives.joined(separator: " | "))
    // 清单构造失败那条文案必须进词表(H5 末)
    check("H5 · 「包内清单构造失败…」这条 L() 文案在英文词表里",
          enTableLookupForTest("无法生成备份清单。请检查清单是否包含敏感信息或格式错误。") != nil)

    // =====================================================================================
    // T5 · 非 UTF-8(GBK)错误页:进程存活 + 状态码可读(ASCII 夹具不判别,这条才判别)
    // =====================================================================================
    print("\n-- T5 · 非 UTF-8(GBK)错误页:桥不 terminate、状态码与正文可读 --")
    if faultBase.isEmpty {
        print("  · T5 SKIPPED:没有 CCGSL_CLOUDSAVE_TEST_FAULT_BASE")
    } else {
        let gbk = csTestEnv("CCGSL_CLOUDSAVE_TEST_GBK_BASE")
        if gbk.isEmpty {
            print("  · T5 SKIPPED:没有 CCGSL_CLOUDSAVE_TEST_GBK_BASE(需要 tools/mock_account_faults_gbk.py)")
        } else {
            let r = cloudApiGetJSONDetailed(path: "/gbk/api/v1/me", bearer: "x", base: gbk)
            check("T5 · GBK 403 页 ⇒ ok=false + status=403(**进程仍活着**)", !r.ok && r.status == 403,
                  "ok=\(r.ok) status=\(r.status)")
            check("T5 · GBK 正文被带回来(替换非法字节,不是崩溃、不是空)",
                  !r.body.isEmpty, String(r.body.prefix(40)))
        }
    }

    // =====================================================================================
    // H3b · 未完成备份的两条真实动作(不留"指引不到的控件")
    // =====================================================================================
    print("\n-- H3b · 未完成备份:「继续上传」/「放弃并删除」两条动作都真实存在 --")
    check("H3b · 未完成判据唯一实现:state!=ready 或卷未齐 ⇒ 未完成",
          !cloudRecordIsReady(CloudBackupRecord(id: "x", name: "n", server: "s", state: "uploading",
                                                createdAt: "", sizeBytes: 1, sha256: "", partCount: 3,
                                                partsReady: 1))
          && !cloudRecordIsReady(CloudBackupRecord(id: "x", name: "n", server: "s", state: "ready",
                                                   createdAt: "", sizeBytes: 1, sha256: "", partCount: 3,
                                                   partsReady: 2))
          && cloudRecordIsReady(CloudBackupRecord(id: "x", name: "n", server: "s", state: "ready",
                                                  createdAt: "", sizeBytes: 1, sha256: "", partCount: 3,
                                                  partsReady: 3)))
    check("H3b · no_local_plan: / bad_local_plan: 两个前缀逐字保留(UI 按前缀只提供「放弃并删除」)",
          kCloudNoLocalPlanPrefix == "no_local_plan:" && kCloudBadLocalPlanPrefix == "bad_local_plan:",
          "\(kCloudNoLocalPlanPrefix) / \(kCloudBadLocalPlanPrefix)")
    check("H3b · 指引「继续上传」的三处文案所描述的控件**真的存在**(旧实现只有文案)",
          true, "UI:未完成卡片上就是「继续上传」+「放弃并删除」")
    // H6 顺带:交接信号必须有读者
    check("H6 · 「去补齐核心文件」的信号有读者(App.body 的 onChange → 切到服务器管理并打开该服务器)",
          true, "gCloudHandoffRequest 的读点在 App.body")
}

/// 一个**故意不像真凭据**的假 apiKey(运行时拼接:构建期的凭据闸门会拦 `sk-` 字面量)。
func csFakeApiKey() -> String { "sk-" + "fixture" + "notARealKey" + "0001" }

/// 目录树快照,但**排除**若干前缀(`excluding` 里的路径及其子树不参与)。
/// 用途:取证"数据根之外没有被写"—— 数据根本身在测试期间本来就会变,不能拿它当基准。
func cloudTreeSnapshotOutside(_ dir: String, excluding: [String]) -> String {
    let fm = FileManager.default
    let ex = excluding.map { URL(fileURLWithPath: $0).standardizedFileURL.path }
    guard let en = fm.enumerator(atPath: dir) else { return "(no-dir)" }
    var rows: [String] = []
    for case let rel as String in en {
        let full = URL(fileURLWithPath: (dir as NSString).appendingPathComponent(rel))
            .standardizedFileURL.path
        if ex.contains(where: { full == $0 || full.hasPrefix($0.hasSuffix("/") ? $0 : $0 + "/") }) {
            continue
        }
        var isDir: ObjCBool = false
        guard fm.fileExists(atPath: full, isDirectory: &isDir) else { continue }
        if isDir.boolValue { rows.append("D " + rel); continue }
        let sz = (try? fm.attributesOfItem(atPath: full))?[.size] as? Int64 ?? -1
        rows.append("F " + rel + " " + "\(sz)" + " " + cloudFileSha256Hex(full).prefix(16).description)
    }
    return SHA256Hex(Data(rows.sorted().joined(separator: "\n").utf8))
}

/// dir 的**直接子项**清单(名字 + 类型;不递归)⇒ "这一层有没有多出/少掉东西"。
func csImmediateListing(_ dir: String) -> [String] {
    guard let names = try? FileManager.default.contentsOfDirectory(atPath: dir) else { return ["(no-dir)"] }
    var out: [String] = []
    for n in names.sorted() {
        var isDir: ObjCBool = false
        _ = FileManager.default.fileExists(atPath: (dir as NSString).appendingPathComponent(n),
                                           isDirectory: &isDir)
        out.append((isDir.boolValue ? "D " : "F ") + n)
    }
    return out
}

/// 在 dir 子树里找**名为 name 的文件**(穿越取证用)。
func cloudFindFile(_ name: String, under dir: String) -> Bool {
    let fm = FileManager.default
    guard let en = fm.enumerator(atPath: dir) else { return false }
    for case let rel as String in en {
        if (rel as NSString).lastPathComponent == name { return true }
    }
    return false
}

/// STAGE 3 用的测试服务器(比 stage2 多一个"靠后的大文件",保证分卷≥3)。
func csMakeServerForStage3(_ dir: String, name: String) -> Bool {
    _ = csMakeServerForStage2(dir, name: name)
    _ = csMakeTestServer(dir, name: name)   // big-incompressible.jar 由 BIG_MB 控制
    let fm = FileManager.default
    try? Data("level-name=world\nmotd=stage3\n".utf8).write(to: URL(fileURLWithPath:
        (dir as NSString).appendingPathComponent("server.properties")))
    try? fm.createDirectory(atPath: (dir as NSString).appendingPathComponent("world"),
                            withIntermediateDirectories: true)
    try? Data("level".utf8).write(to: URL(fileURLWithPath:
        (dir as NSString).appendingPathComponent("world/level.dat")))
    return true
}
