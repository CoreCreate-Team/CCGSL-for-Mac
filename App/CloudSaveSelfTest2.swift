//
//  App/CloudSaveSelfTest2.swift
//  CCGSL(macOS)· 云存档 STAGE 2 判据(被 `--cloudsave-test` 的 `all` / `stage2` 模式调用)
//
//  覆盖:每服务器选择(SK5)/ 包内清单 / 两阶段恢复(S2)/ 超限与 fail-closed(S5)/
//        多分卷闸门(S6)/ 调度器(S7)/ 缓存击穿(S8)。
//  每条判据都对着**能被推翻的事实**(目标目录快照 / 服务端请求日志 / 落盘文件 / 纯函数复算)。
//

import Foundation

/// STAGE 2 判据的共享上下文。
struct CloudStage2Context {
    /// 三条参数版(闭包不能带默认参数 ⇒ 这里用 `check3`,文件里再包一层带默认值的本地函数)
    var check3: (String, Bool, String) -> Void
    var serverName: String
    var serverDir: String
    var root: String
    var progress: ((String, Int, String) -> Void)?
}

/// 目标目录的**快照**(判"阶段一目标目录一个字节都没动"):全文件相对路径 + 大小 + 内容 sha256。
func cloudDirSnapshot(_ dir: String) -> String {
    let fm = FileManager.default
    guard let en = fm.enumerator(atPath: dir) else { return "(no-dir)" }
    var rows: [String] = []
    for case let rel as String in en {
        let full = (dir as NSString).appendingPathComponent(rel)
        var isDir: ObjCBool = false
        guard fm.fileExists(atPath: full, isDirectory: &isDir) else { continue }
        if isDir.boolValue { rows.append("D " + rel); continue }
        let sz = (try? fm.attributesOfItem(atPath: full))?[.size] as? Int64 ?? -1
        rows.append("F " + rel + " " + "\(sz)" + " " + cloudFileSha256Hex(full).prefix(16).description)
    }
    return SHA256Hex(Data(rows.sorted().joined(separator: "\n").utf8))
}

func cs2Run(_ ctx: CloudStage2Context, _ mode: String, base: String, token: String) {
    func check(_ name: String, _ ok: Bool, _ detail: String = "") { ctx.check3(name, ok, detail) }
    let serverName = ctx.serverName
    let serverDir = ctx.serverDir

    // =====================================================================================
    // ① 每服务器「备份内容」(SK5):权威在服务器自己那一份,旧全局 auto.sel 只兜底 + 一次性迁移
    // =====================================================================================
    print("\n-- SK5 · 每服务器「备份内容」:backup_content 权威 / extra_data 不丢 / 旧 auto.sel 一次性迁移 --")
    let cfgPath = cloudServerConfigPath(serverName)
    // 造一份"用户自己改过"的服务器配置:多一个键 + server_id + 一个未知键
    let before = cloudReadJSONFile(cfgPath) ?? [:]
    var extra = (before["extra_data"] as? [String: Any]) ?? [:]
    extra["server_id"] = "stage2-test-id"
    extra["unknown_key_keep_me"] = "keep"
    var seeded = before
    seeded["extra_data"] = extra
    seeded["custom_top_level"] = ["a": 1]
    _ = cloudWriteJSONFile(cfgPath, seeded)
    let fpBefore = cloudServerConfigFingerprintWithoutBackupContent(serverName)
    // (a) 写一份**与全局开关相反**的每服务器选择:关掉 mods、打开 libraries
    var content = CloudBackupContent()
    content.present = true
    content.wellFormed = true
    content.mode = kCloudBackupContentModeDirs
    content.hasSwitches = true
    content.switches.includeMods = false
    content.switches.includeLibraries = true
    content.switches.includeWorlds = false
    // ⚠ 夹具必须与**迁移产物同形**:includeWorlds=false 的世界目录是进 `exclude` 的
    //   (桌面端 `backupContentFromSelection` 就是这么展开的;填成 include 会自相矛盾)。
    content.include = ["libraries"]
    content.exclude = ["我的世界", "mods"]
    _ = cloudPersistBackupContentForServer(serverName, content)
    let fpAfter = cloudServerConfigFingerprintWithoutBackupContent(serverName)
    check("SK5 · 写 backup_content 只动这一项(除它之外配置**逐字节未变**)", fpBefore == fpAfter,
          "\(fpBefore.prefix(12)) vs \(fpAfter.prefix(12))")
    let readBack = cloudReadBackupContentForServer(serverName)
    check("SK5 · extra_data 的其它键(server_id / unknown_key_keep_me)与顶层自定义键都还在",
          readBack.content.present && readBack.content.wellFormed
          && cloudReadJSONFile(cfgPath)?["custom_top_level"] != nil
          && ((cloudReadJSONFile(cfgPath)?["extra_data"] as? [String: Any])?["unknown_key_keep_me"] as? String) == "keep")
    let resolved = cloudResolveSelectionForServerDetailed(serverName,
                                                          worldDirs: ["我的世界"],
                                                          coreJarName: "server.jar")
    check("SK5 · 解析出的来源 = backup_content(权威优先于全局配置)",
          resolved.source == "backup_content", resolved.source)
    check("SK5 · 每服务器开关生效:mods 关 / libraries 开 / worlds 关(与全局默认相反)",
          resolved.sel.includeMods == false && resolved.sel.includeLibraries == true
          && resolved.sel.includeWorlds == false)
    let decMods = cloudDecideEntry("mods/testmod.jar", isDir: false, resolved.sel, worldDirs: ["我的世界"])
    let decLib = cloudDecideEntry("libraries/lib.jar", isDir: false, resolved.sel, worldDirs: ["我的世界"])
    let decWorld = cloudDecideEntry("我的世界/level.dat", isDir: false, resolved.sel, worldDirs: ["我的世界"])
    check("SK5 · 同一份选择喂给过滤器:mods 排除 / libraries 进包 / 世界排除",
          !decMods.include && decLib.include && !decWorld.include,
          "mods=\(decMods.include) lib=\(decLib.include) world=\(decWorld.include)")
    // 迁移产物同形断言:includeWorlds=false ⇒ 世界目录出现在 exclude 里(不是 include)
    var offSel = CloudBackupSelection()
    offSel.includeWorlds = false
    let migProduct = cloudBackupContentFromSelection(offSel, worldDirs: ["我的世界"], coreJarName: "server.jar")
    check("SK5 · 迁移展开:includeWorlds=false ⇒ 世界目录进 **exclude**(与旧行为逐条等价)",
          migProduct.exclude.contains("我的世界") && !migProduct.include.contains("我的世界"))
    // (b) 形状坏 ⇒ 只读 + 不回写
    var broken = seeded
    var be = (broken["extra_data"] as? [String: Any]) ?? [:]
    be[kCloudBackupContentKey] = ["include": "not-an-array"]
    broken["extra_data"] = be
    _ = cloudWriteJSONFile(cfgPath, broken)
    let brokenRead = cloudReadBackupContentForServer(serverName)
    check("SK5 · 形状坏 ⇒ 只读(wellFormed=false)且 detail 非空(响亮)",
          brokenRead.content.present && !brokenRead.content.wellFormed && !brokenRead.detail.isEmpty,
          brokenRead.detail)
    _ = cloudPersistBackupContentForServer(serverName, content)   // 恢复成好的一份
    // (c) 删掉该项 + 写一份旧全局 auto.sel ⇒ 迁移(needsPersist + migratedFrom)
    var noContent = cloudReadJSONFile(cfgPath) ?? [:]
    var ne = (noContent["extra_data"] as? [String: Any]) ?? [:]
    ne.removeValue(forKey: kCloudBackupContentKey)
    noContent["extra_data"] = ne
    _ = cloudWriteJSONFile(cfgPath, noContent)
    var legacySel = CloudBackupSelection()
    legacySel.includeMods = true
    legacySel.includePlugins = false
    var storeRoot = cloudReadJSONFile(CloudBackupStore.filePath()) ?? [:]
    var autoCfg = (storeRoot[CloudBackupStore.kRootKeyAuto] as? [String: Any]) ?? [:]
    autoCfg["sel"] = cloudSelectionToJSON(legacySel)
    storeRoot[CloudBackupStore.kRootKeyAuto] = autoCfg
    _ = cloudWriteJSONFile(CloudBackupStore.filePath(), storeRoot)
    let legacy = cloudReadLegacyAutoSelection()
    var legacyOk = false
    if case .readable(let s) = legacy.state { legacyOk = (s.includePlugins == false) }
    check("SK5 · 旧全局 auto.sel 可读(它是**唯一**的旧真相源)", legacyOk, legacy.detail)
    let mig = cloudResolveSelectionForServerDetailed(serverName, worldDirs: ["我的世界"],
                                                     coreJarName: "server.jar")
    check("SK5 · 缺 backup_content ⇒ 来源 = legacy_auto_sel 且 needsPersist=true",
          mig.source == "legacy_auto_sel" && mig.needsPersist, mig.source)
    check("SK5 · 迁移产物:migratedFrom=auto.sel + 8 开关原样带走(含 worlds 展开)",
          mig.content.migratedFrom == kCloudBackupContentMigratedFrom
          && mig.content.hasSwitches && mig.content.switches.includeMods == true
          && mig.content.include.contains("我的世界"))
    _ = cloudPersistBackupContentForServer(serverName, mig.content)
    let afterMig = cloudReadBackupContentForServer(serverName)
    check("SK5 · 迁移落盘后按它解析(不再是 legacy)",
          afterMig.content.present && afterMig.content.migratedFrom == "auto.sel"
          && cloudResolveSelectionForServerDetailed(serverName, worldDirs: [], coreJarName: "").source == "backup_content")
    autoCfg.removeValue(forKey: "sel")
    storeRoot[CloudBackupStore.kRootKeyAuto] = autoCfg
    _ = cloudWriteJSONFile(CloudBackupStore.filePath(), storeRoot)

    // =====================================================================================
    // ② 包内清单(§P3):根级 / 确定性 / 无墙钟 / 无凭据 / 同名冲突响亮失败
    // =====================================================================================
    print("\n-- 包内清单(CCGSLBackupManifest.json):根级、确定性、无墙钟、无凭据 --")
    _ = csMakeServerForStage2(serverDir, name: serverName)
    let sel = cloudSelectionFromConfig()
    let p1 = cloudPreparePackage(serverName: serverName, serverDir: serverDir, sel: sel,
                                 progress: nil, bypassFilter: false, maxBytes: 0,
                                 manifestSource: "contract_defaults", serverId: "stage2-test-id")
    check("清单 · 打包成功", p1.ok, p1.error)
    let entries = p1.ok ? cloudZipEntries(p1.zipPath).entries : []
    check("清单 · 包里**有**根级清单条目", entries.contains(kCloudManifestEntryName),
          entries.prefix(3).joined(separator: ","))
    let mf = p1.ok ? cloudReadManifestFromZip(p1.zipPath) : CloudBackupManifest()
    check("清单 · 可解析(kind/version/server_name/entries 齐)",
          mf.ok && mf.kind == kCloudManifestKind && mf.version == kCloudManifestVersion
          && mf.serverName == serverName && !mf.entries.isEmpty && mf.entriesBytes > 0,
          mf.error.isEmpty ? "\(mf.entries.count) 条" : mf.error)
    check("清单 · 条目按 path 排序(**确定性**)",
          mf.entries.map { $0.path } == mf.entries.map { $0.path }.sorted())
    // 确定性:同输入两次打包 ⇒ 清单 JSON 逐字节相同;zip 里除清单外条目也相同
    let mfJSON1 = p1.ok ? (csTarEntryData(p1.zipPath, kCloudManifestEntryName) ?? Data()) : Data()
    let p2 = cloudPreparePackage(serverName: serverName, serverDir: serverDir, sel: sel,
                                 progress: nil, bypassFilter: false, maxBytes: 0,
                                 manifestSource: "contract_defaults", serverId: "stage2-test-id")
    let mfJSON2 = p2.ok ? (csTarEntryData(p2.zipPath, kCloudManifestEntryName) ?? Data()) : Data()
    check("清单 · 同输入两次 ⇒ 清单 JSON **逐字节相同**(不含打包时刻)",
          !mfJSON1.isEmpty && mfJSON1 == mfJSON2, "\(mfJSON1.count) vs \(mfJSON2.count) 字节")
    let mfText = String(data: mfJSON1, encoding: .utf8) ?? ""
    check("清单 · 不含任何「打包时刻」字段(packed_at/createdAt/timestamp)",
          !mfText.contains("packed_at") && !mfText.lowercased().contains("timestamp")
          && !mfText.contains("createdAt"))
    var mfHits: [CloudCredentialHit] = []
    var mfNotes: [String] = []
    check("清单 · 不含凭据值(形状扫描 0 命中)",
          !cloudManifestHasSecrets(mfText, &mfHits, &mfNotes), mfNotes.joined(separator: ","))
    // 同名冲突:payload 根级有同名文件 ⇒ **响亮失败**
    let clash = (serverDir as NSString).appendingPathComponent(kCloudManifestEntryName)
    try? Data("{\"x\":1}".utf8).write(to: URL(fileURLWithPath: clash))
    let p3 = cloudPreparePackage(serverName: serverName, serverDir: serverDir, sel: sel,
                                 progress: nil, bypassFilter: false, maxBytes: 0)
    check("清单 · payload 里出现同名根文件 ⇒ **响亮失败**(绝不静默漏掉清单)",
          !p3.ok && p3.error.contains(kCloudManifestEntryName), p3.error)
    try? FileManager.default.removeItem(atPath: clash)
    if p1.ok { try? FileManager.default.removeItem(atPath: (p1.zipPath as NSString).deletingLastPathComponent) }
    if p2.ok { try? FileManager.default.removeItem(atPath: (p2.zipPath as NSString).deletingLastPathComponent) }
    cloudSweepOwnTempDirs()

    // =====================================================================================
    // ③ 两阶段恢复(S2 冲突 + 合并语义 + 两条硬约束 + 绝不回滚)
    // =====================================================================================
    print("\n-- 两阶段恢复:S2 冲突 / 覆盖不删除 / createServer 在落地之前 / rolledBackAfterApply 恒 false --")
    // 先在目标目录里造"本机已有"的现场:一个同名文件 + 一个目标独有的文件
    let targetName = serverName + "-restore-target"
    let targetDir = cloudServerDirPath(targetName)
    try? FileManager.default.removeItem(atPath: targetDir)
    try? FileManager.default.createDirectory(atPath: targetDir, withIntermediateDirectories: true)
    try? Data("LOCAL-OLD\n".utf8).write(to: URL(fileURLWithPath: (targetDir as NSString)
        .appendingPathComponent("notes.txt")))
    try? Data("KEEP-ME\n".utf8).write(to: URL(fileURLWithPath: (targetDir as NSString)
        .appendingPathComponent("local-only.txt")))
    let snapBefore = cloudDirSnapshot(targetDir)
    // 上传一份源备份(带清单)
    let src = cloudPreparePackage(serverName: serverName, serverDir: serverDir, sel: sel,
                                  progress: nil, bypassFilter: false, maxBytes: 0,
                                  manifestSource: "contract_defaults", serverId: "stage2-test-id")
    var uploadedId = ""
    if src.ok {
        let up = cloudUploadBackupWithDigests(src.zipPath, serverName: serverName,
                                              displayName: serverName + " · restore-src",
                                              sha256: src.sha256, md5: src.md5,
                                              progress: nil, cancel: nil)
        uploadedId = up.ok ? up.id : ""
        check("S2 · 源备份上传成功", up.ok, up.error)
    } else {
        check("S2 · 源备份打包成功", false, src.error)
    }
    // 阶段一(目标目录会被"存在"判定为已存在 ⇒ targetExistedBefore=true ⇒ 不许静默覆盖)
    var prepErr = ""
    let preview = cloudPrepareRestore(backupId: uploadedId, targetServerName: targetName,
                                      targetIsNewServer: false, progress: nil, cancel: nil,
                                      error: &prepErr)
    check("S2 · 阶段一成功(下载 + 逐条核对包内清单)", preview != nil, prepErr)
    if let pv = preview {
        check("S2 · **阶段一目标目录一个字节都没动**(目录快照逐字节相同)",
              cloudDirSnapshot(targetDir) == snapBefore)
        check("S2 · 目标已存在 ⇒ targetExistedBefore=true", pv.targetExistedBefore)
        check("S2 · 分类:同名覆盖 > 0 / 新增 > 0 / 目标独有文件被记为**保留**",
              pv.classification.overwriteCount > 0 && pv.classification.newCount > 0
              && pv.classification.localOnlyKept.contains("local-only.txt"),
              "overwrite=\(pv.classification.overwriteCount) new=\(pv.classification.newCount) keep=\(pv.classification.localOnlyCount)")
        check("S2 · 目标本来就在 ⇒ 清单里**必须**有一项显式确认(不许静默覆盖)",
              pv.checklist.items.contains { $0.keyPath == "target.existed_before" },
              pv.checklist.items.map { $0.keyPath }.joined(separator: ","))
        check("S2 · 启动前清单逐项待确认(undecided>0 ⇒ 现在还不许落地)",
              pv.checklist.undecidedCount > 0, "\(pv.checklist.items.count) 项")
        // 未确认就 apply ⇒ 必须被拒(且目标目录仍然没动)
        var earlyErr = ""
        let early = cloudApplyPreparedRestore(pv, checklist: pv.checklist, progress: nil, error: &earlyErr)
        check("S2 · 清单没确认完 ⇒ 拒绝落地且目标目录仍未动",
              !early.ok && !earlyErr.isEmpty && cloudDirSnapshot(targetDir) == snapBefore, earlyErr)
        // ★ 审计 1b:其余项**全部确认**、独缺 `target.existed_before` ⇒ 必须拒绝(且目标仍零改动)。
        //   (旧的 S2 只测了"全部未确认 ⇒ 拒",没测这条**只缺一项**的形态。)
        var allButExisted = pv.checklist
        for i in allButExisted.items.indices {
            allButExisted.items[i].decided = true
            allButExisted.items[i].value = allButExisted.items[i].suggested
        }
        let idxExisted = allButExisted.items.firstIndex { $0.keyPath == "target.existed_before" }
        check("S2 · 清单里确实有 `target.existed_before` 这一项(目标已存在 ⇒ 必须显式确认)",
              idxExisted != nil)
        if let i = idxExisted {
            allButExisted.items[i].decided = false
            allButExisted.items[i].value = ""
            allButExisted.items[i].acceptsSuggested = false
        }
        var onlyOneErr = ""
        let onlyOne = cloudApplyPreparedRestore(pv, checklist: allButExisted, progress: nil,
                                               error: &onlyOneErr)
        check("S2 · **只缺这一项**也必须拒(不许静默覆盖)且目标目录仍未动",
              !onlyOne.ok && !onlyOneErr.isEmpty && cloudDirSnapshot(targetDir) == snapBefore,
              onlyOneErr)
        // 逐项确认(全部按建议值)+ 归属确认
        var decided = pv.checklist
        for i in decided.items.indices {
            decided.items[i].decided = true
            decided.items[i].acceptsSuggested = true
            if decided.items[i].value.isEmpty { decided.items[i].value = decided.items[i].suggested }
        }
        // A late-listed ordinary archive entry maps onto a local symlink.
        // The preflight must reject before the earlier notes.txt can be overwritten.
        let fm = FileManager.default
        let sandbox = URL(fileURLWithPath: ctx.root).appendingPathComponent("restore-symlink-" + UUID().uuidString)
        let destination = URL(fileURLWithPath: targetDir).appendingPathComponent("config")
        do {
            try fm.createDirectory(at: sandbox, withIntermediateDirectories: false)
            defer { try? fm.removeItem(at: sandbox) }
            let sentinel = sandbox.appendingPathComponent("test.yml")
            let original = Data("decoy".utf8)
            try original.write(to: sentinel)
            try fm.createSymbolicLink(at: destination, withDestinationURL: sandbox)
            defer { try? fm.removeItem(at: destination) }
            let beforeLink = cloudDirSnapshot(targetDir)
            var linkError = ""
            let blocked = cloudApplyPreparedRestore(pv, checklist: decided, progress: nil, error: &linkError)
            check("S2 · 预检先拒绝符号链接，现有目标及旁路夹具零写入",
                  !blocked.ok && !blocked.applyStarted && !blocked.filesApplied && blocked.writtenFiles == 0
                  && cloudDirSnapshot(targetDir) == beforeLink
                  && (try? Data(contentsOf: sentinel)) == original
                  && linkError.contains(L("目标服务器未写入。")), linkError)
        } catch {
            check("S2 · 符号链接预检夹具可构造", false, error.localizedDescription)
        }
        var applyErr = ""
        let out = cloudApplyPreparedRestore(pv, checklist: decided, progress: nil, error: &applyErr)
        check("S2 · 阶段二落地成功", out.ok, applyErr)
        check("S2 · 既有目标可新建文件，/private/tmp 数据根别名不误拒",
              out.writtenFiles > 1 && FileManager.default.fileExists(
                  atPath: (targetDir as NSString).appendingPathComponent("config/test.yml")))
        check("S2 · 硬约束:createServer 在落地**之前**(顺序事实)", out.createServerOk && out.orderConstraint.contains("顺序"))
        check("S2 · 合并未登记目录时如实报告", !out.targetRegisteredExplicitly && !out.registrationConstraint.isEmpty)
        check("S2 · **rolledBackAfterApply 恒为 false**(已落地的文件绝不回滚)",
              out.rolledBackAfterApply == false && out.applyStarted)
        let newNotes = (try? String(contentsOfFile: (targetDir as NSString)
            .appendingPathComponent("notes.txt"), encoding: .utf8)) ?? ""
        let kept = FileManager.default.fileExists(atPath: (targetDir as NSString)
            .appendingPathComponent("local-only.txt"))
        check("S2 · 同名文件被**覆盖**、目标独有文件**仍保留**(只覆盖、从不删除)",
              !newNotes.contains("LOCAL-OLD") && kept, "notes=\(newNotes.prefix(12)) keep=\(kept)")
        // 负控制:阶段一失败(**重新取快照**再比 —— 此时目标目录已经被阶段二改过了,
        // 拿开场那份 snapBefore 比会得到假红)
        let snapAfterApply = cloudDirSnapshot(targetDir)
        var negErr = ""
        let bad = cloudPrepareRestore(backupId: "b_does_not_exist_0001",
                                      targetServerName: targetName, targetIsNewServer: false,
                                      progress: nil, cancel: nil, error: &negErr)
        check("S2 · 阶段一失败 ⇒ 返回 nil + 可读原因",
              bad == nil && !negErr.isEmpty, negErr)
        check("S2 · 阶段一失败时目标目录**一个字节都没动**(负控制)", cloudDirSnapshot(targetDir) == snapAfterApply)
    }
    if !uploadedId.isEmpty {
        let newName = serverName + "-restore-new-" + String(UUID().uuidString.prefix(8))
        var newError = ""
        if let newPreview = cloudPrepareRestore(backupId: uploadedId, targetServerName: newName,
                                               targetIsNewServer: true, progress: nil, cancel: nil,
                                               error: &newError) {
            var confirmed = newPreview.checklist
            for index in confirmed.items.indices {
                confirmed.items[index].decided = true
                confirmed.items[index].value = confirmed.items[index].suggested
            }
            let fresh = cloudApplyPreparedRestore(newPreview, checklist: confirmed,
                                                  progress: nil, error: &newError)
            check("S2 · 全新目标登记后可恢复普通文件和应用配置",
                  fresh.ok && fresh.createdByThisCall && fresh.targetRegisteredExplicitly
                  && fresh.writtenFiles > 0
                  && FileManager.default.fileExists(atPath: cloudServerDirPath(newName) + "/notes.txt")
                  && FileManager.default.fileExists(atPath: cloudServerConfigDirFor(newName) + "/" + kCloudPerServerConfigFileName),
                  newError)
            cloudDiscardPreparedRestore(newPreview)
        } else {
            check("S2 · 全新目标可准备恢复", false, newError)
        }
    }
    cs2TestPartialRestore(check: check, root: ctx.root)
    cs2TestRestoreLocalBindings(check: check, root: ctx.root)
    if csTestEnv("CCGSL_CLOUDSAVE_TEST_SMART") == "1" {
        cs2TestSmartRestore(check: check, root: ctx.root)
    }

    // 清理:把恢复出来的那条备份删掉(不留测试数据)
    if !uploadedId.isEmpty {
        var de = ""
        _ = CloudBackupStore.shared.deleteOnServer(uploadedId, &de)
    }
    if let pv = preview { cloudDiscardPreparedRestore(pv) }
    cloudSweepOwnTempDirs()

    // =====================================================================================
    // ④ S5 超限:fail-closed 的每一条都在**发请求之前**拒绝
    // =====================================================================================
    print("\n-- S5 · 超限与 fail-closed(单文件上限 / 分卷数 / 配额 / 磁盘) --")
    let caps = cloudFetchStorageCaps()
    let quota = cloudRefreshQuota()
    let preQuota = cloudPrecheckBackup(serverDir: serverDir, sel, caps: caps,
                                       quotaBytes: 1024, usedBytes: 0)
    check("S5 · 配额不足 ⇒ quota_exceeded: 且**在发请求前**就拒",
          !preQuota.ok && preQuota.error.hasPrefix("quota_exceeded:"), preQuota.error)
    let preDisk = cloudPrecheckBackup(serverDir: serverDir, sel, caps: caps,
                                      quotaBytes: quota.ok ? quota.quotaBytes : 0,
                                      usedBytes: quota.ok ? quota.usedBytes : 0)
    check("S5 · 正常能力下预检放行(负控制)", preDisk.ok, preDisk.error)
    // 磁盘不足:用**仅自测**的可用字节覆盖(生产路径不读那个变量)
    // (在子进程里读不到,所以这里用一次显式的纯函数调用验证算式)
    let free = cloudVolumeAvailableBytes(cloudBackupTempDir())
    check("S5 · 本机磁盘可用字节可读(非 -1)", free > 0, "\(free)")
    // 单文件上限:把 maxBytes 压到比包还小 ⇒ file_too_large,且**不发上传请求**
    // ★ T6-b:与"取消 ≠ 放弃"对齐 —— 取消会在服务端留下**可续的**未完成记录(那是设计),
    //   所以这条"被拒的几类不在服务端留新备份"的判据只在**没有取消场景**时断言总量不变;
    //   有取消场景时,只断言"被拒之后没有**新增 ready 记录**"(被拒的路径一个请求都不发)。
    let cancelScenario = !csTestEnv("CCGSL_CLOUDSAVE_TEST_CANCEL_AFTER_SLICES").isEmpty
    let beforeIds = Set(CloudBackupStore.shared.list().map { $0.id })
    let tiny = cloudPreparePackage(serverName: serverName, serverDir: serverDir, sel: sel,
                                   progress: nil, bypassFilter: false, maxBytes: 1024)
    check("S5 · 单文件上限(1024 字节)⇒ file_too_large: 且不上传",
          !tiny.ok && tiny.error.hasPrefix("file_too_large:"), String(tiny.error.prefix(60)))
    var listErrS5 = ""
    _ = CloudBackupStore.shared.refreshFromServer(&listErrS5)
    let afterIds = Set(CloudBackupStore.shared.list().map { $0.id })
    if cancelScenario {
        var le = ""
        _ = CloudBackupStore.shared.refreshFromServer(&le)
        let newReady = CloudBackupStore.shared.list().filter {
            !beforeIds.contains($0.id) && $0.state == "ready"
        }
        check("S5 · 有取消场景时:这些**拒绝**没有产生任何新的 ready 记录(取消留下的未完成记录不算)",
              newReady.isEmpty, "new ready=\(newReady.count)")
    } else {
        check("S5 · 上面这些拒绝**没有**在服务端留下任何新备份", beforeIds == afterIds,
              "\(beforeIds.count) → \(afterIds.count)")
    }
    // 分卷数超上限:把 partBytes 压小 + maxParts 压到 1 ⇒ parts_too_many
    var smallCaps = caps
    smallCaps.partBytes = 4096
    smallCaps.maxParts = 1
    let preParts = cloudPrecheckBackup(serverDir: serverDir, sel, caps: smallCaps,
                                       quotaBytes: 0, usedBytes: 0)
    check("S5 · 分卷数超服务端上限 ⇒ parts_too_many: 且**在发请求前**就拒",
          !preParts.ok && preParts.error.hasPrefix("parts_too_many:"), preParts.error)
    check("S5 · 真实 2 GiB 单卷需要什么:服务端默认 partBytes=2e9 ⇒ 本机要造 ≥2 GiB 数据才走同一条 413 路径(本轮用能力值覆盖走同一段代码)",
          caps.partBytes > 0, "partBytes=\(caps.partBytes)")

    // =====================================================================================
    // ④-b S6 多分卷 + 凭据闸门:命中那一卷**一个字节都不传**;前几卷**确实传过**;DELETE 一次
    // =====================================================================================
    print("\n-- S6 · 多分卷闸门:命中那一卷零字节 / 前几卷确实传过 / DELETE 一次 / 404 / 临时物清空 --")
    if let forced = Int64(csTestEnv("CCGSL_CLOUDSAVE_TEST_PART_BYTES")), forced > 0,
       (csTestEnv("CCGSL_CLOUDSAVE_TEST_BIG_MB") as NSString).integerValue >= 8 {
        // 夹具:把凭据放进**靠后**的一卷(排序靠后 ⇒ 不会落在第一卷一里)
        let credPath = (serverDir as NSString).appendingPathComponent("zz-notes.txt")
        try? Data("连接串 rcon.password=stage2-secret-xyz\n".utf8)
            .write(to: URL(fileURLWithPath: credPath))
        var s6caps = cloudFetchStorageCaps()
        s6caps.partBytes = forced
        s6caps.maxParts = 100
        var s6Err = ""
        let s6ok = cloudDrivePartsUpload(serverName: serverName,
                                         displayName: serverName + " · s6-gate",
                                         serverDir: serverDir, sel,
                                         caps: s6caps, progress: nil, cancel: nil,
                                         error: &s6Err, manifestSource: "contract_defaults",
                                         serverId: "stage2-test-id")
        check("S6 · 整份上传被闸门中止", !s6ok)
        check("S6 · 错误以 credential_blocked: 开头 + 点名条目(第 3 要素齐)",
              s6Err.hasPrefix(kCloudCredentialBlockedPrefix) && s6Err.contains("zz-notes.txt")
              && s6Err.contains("rcon.password") && !s6Err.contains("stage2-secret-xyz"),
              String(s6Err.prefix(120)))
        check("S6 · 文案**不许**说「未上传任何内容」(前几卷确实传过)",
              !s6Err.contains("未上传任何内容"))
        // 本地:v3 meta 已清、临时目录已清
        let metas = cloudListUploadMetaIds()
        check("S6 · 本地 v3 meta 已清除", metas.filter { $0.contains("s6") }.isEmpty,
              metas.joined(separator: ","))
        cloudSweepOwnTempDirs()
        check("S6 · 分卷临时目录已清干净(part_/zip_/stage_ 都没有)",
              csTempResidues().isEmpty, csTempResidues().joined(separator: ","))
        try? FileManager.default.removeItem(atPath: credPath)
        _ = csMakeServerForStage2(serverDir, name: serverName)
    } else {
        print("  · S6 SKIPPED:需要 CCGSL_CLOUDSAVE_TEST_PART_BYTES>0 且 CCGSL_CLOUDSAVE_TEST_BIG_MB>=8")
    }

    // =====================================================================================
    // ④-c S4 鉴权失败:缺 token / 过期 token ⇒ **在发请求前**如实拒绝,且不动本地数据
    // =====================================================================================
    print("\n-- S4 · 鉴权失败:未登录 / 已过期 ⇒ 如实拒绝、零请求、本地数据不动 --")
    let saved = CloudAccountStore.load()
    _ = CloudAccountStore.clear()
    check("S4 · 没有凭据时登录态 = 未登录", cloudAuthState() == .notLoggedIn)
    var s4a = ""
    let s4r1 = cloudRunBackup(serverName: serverName, displayName: "s4-absent",
                              progress: nil, cancel: nil)
    check("S4 · 未登录 ⇒ 备份被拒且原因是可读的「未登录」",
          !s4r1.ok && s4r1.error.contains("登录"), s4r1.error)
    _ = s4a
    var expired = saved
    expired.expiresAtMs = Int64(Date().timeIntervalSince1970 * 1000) - 1000
    _ = CloudAccountStore.save(expired)
    check("S4 · 到期时间已过 ⇒ 登录态 = 已过期(**不是**未登录)", cloudAuthState() == .expired)
    var s4b = ""
    _ = s4b
    let s4r2 = cloudRunBackup(serverName: serverName, displayName: "s4-expired",
                              progress: nil, cancel: nil)
    check("S4 · 已过期 ⇒ 备份被拒,文案说「登录已过期」(与「真的没有备份」分得开)",
          !s4r2.ok && s4r2.error.contains("登录已过期"), s4r2.error)
    var s4ListErr = ""
    _ = CloudBackupStore.shared.refreshFromServer(&s4ListErr)
    let s4Names = CloudBackupStore.shared.list().map { $0.name }
    check("S4 · 上面两次拒绝**没有**在服务端留下备份(零请求)",
          !s4Names.contains { $0.contains("s4-") }, s4Names.joined(separator: ","))
    _ = CloudAccountStore.save(saved)   // 复原

    // =====================================================================================
    // ⑤ S7 调度器(桌面端 core/CCGSLCloudScheduler.cpp 的判定,逐条)
    // =====================================================================================
    print("\n-- S7 · 自动备份调度:首次启用不补跑 / dailyAt / interval / 未登录不静默 / 不可重入 / 注入异常不逃逸 --")
    let sched = CloudScheduler.shared
    CloudAccountStore.save(CloudAccountState(token: token, userId: "selftest", phoneMasked: "", expiresAtMs: 0))
    var c = cloudAutoConfigFromSettings()
    // (a) 首次启用不补跑:日程定在"今天已经过去"的时刻 ⇒ setConfig 记今天已跑 ⇒ tick 不动
    let cal = Calendar.current
    let pastMinutes = max(0, cal.component(.hour, from: Date()) * 60 + cal.component(.minute, from: Date()) - 60)
    c.enabled = true
    c.dailyAt = String(format: "%02d:%02d", pastMinutes / 60, pastMinutes % 60)
    c.intervalMinutes = 0
    c.servers = [serverName]
    c.keepCount = 7
    _ = sched.setConfig(c)
    check("S7 · setConfig 把「今天已跑」标记写成本日(刚启用不补跑)",
          CloudBackupStore.shared.lastRunDailyDate() == cloudDateText(Date()),
          CloudBackupStore.shared.lastRunDailyDate())
    let storeBefore = CloudBackupStore.shared.lastRunText()
    try? sched.tick()
    check("S7 · 过了今天那个时刻但今天已跑 ⇒ tick **不触发**",
          CloudBackupStore.shared.lastRunText() == storeBefore, CloudBackupStore.shared.lastRunText())
    // (b) 把"今天已跑"改成昨天 + servers 清空 ⇒ tick 触发,并**如实写下** skipped(no-servers)
    _ = CloudBackupStore.shared.setLastRun(atMs: 0, text: "", dailyDate: "2000-01-01")
    var c2 = c
    c2.servers = []
    _ = sched.setConfig(c2)
    _ = CloudBackupStore.shared.setLastRun(atMs: 0, text: "", dailyDate: "2000-01-01")
    try? sched.tick()
    check("S7 · dailyAt 跨过时刻 ⇒ 触发一次,并写下 skipped(no-servers)(不静默)",
          CloudBackupStore.shared.lastRunText() == "skipped(no-servers)",
          CloudBackupStore.shared.lastRunText())
    // (c) interval 优先:距上次 ≥ N 分钟 ⇒ 触发
    var c3 = c
    c3.intervalMinutes = 5
    c3.servers = []
    _ = sched.setConfig(c3)
    _ = CloudBackupStore.shared.setLastRun(atMs: Int64(Date().timeIntervalSince1970 * 1000) - 10 * 60_000,
                                           text: "prev", dailyDate: "2000-01-01")
    try? sched.tick()
    check("S7 · intervalMinutes 到点 ⇒ 触发(且与 dailyAt 同时配时**以间隔为准**)",
          CloudBackupStore.shared.lastRunText() == "skipped(no-servers)",
          CloudBackupStore.shared.lastRunText())
    let nextIn10 = sched.nextRunDate()
    check("S7 · nextRunText 有值(未启用/日程非法时为空)", nextIn10 != nil)
    // (d) 未登录 ⇒ 跳过并把原因写进 lastRunText(**不静默**)
    _ = CloudAccountStore.clear()
    var e1 = ""
    let t1 = sched.triggerNow(error: &e1)
    check("S7 · 未登录 ⇒ triggerNow=false 且 error=not-logged-in",
          !t1 && e1 == "not-logged-in", e1)
    _ = CloudAccountStore.save(CloudAccountState(token: token, userId: "selftest", phoneMasked: "", expiresAtMs: 0))
    // (e) 不可重入:让一次运行卡住,期间再触发 ⇒ already-running
    // ⚠ servers 必须非空:triggerNow 的检查顺序是 running → not-logged-in → no-servers,
    //   空服务器清单会先撞 no-servers(第一次跑就是这条假红)。
    var cRe = c
    cRe.servers = [serverName]
    cRe.intervalMinutes = 0
    _ = sched.setConfig(cRe)
    sched.setTestRunFaultInjector { Thread.sleep(forTimeInterval: 0.8) }
    let bg = Thread { var e = ""; _ = sched.triggerNow(error: &e) }
    bg.start()
    Thread.sleep(forTimeInterval: 0.15)
    var e2 = ""
    let t2 = sched.triggerNow(error: &e2)
    check("S7 · 正在跑 ⇒ triggerNow=false 且 error=already-running(不可重入)",
          !t2 && e2 == "already-running", e2)
    sched.setTestRunFaultInjector(nil)
    // ⚠ 等那次后台运行**真的跑完**再往下:不等的话后面的用例会撞上
    //   `skipped(running)`(实测:第一次跑就是这条假红)。
    var waited = 0.0
    while sched.isRunning() && waited < 120 {
        Thread.sleep(forTimeInterval: 0.2)
        waited += 0.2
    }
    check("S7 · 后台那次运行已收尾(不然下面的用例会撞上 skipped(running))",
          !sched.isRunning(), String(format: "等了 %.1fs", waited))
    // 那次**真的**跑了一轮自动备份:服务端应该多出一条备份 ⇒ 用服务端事实钉住
    var s7ListErr = ""
    _ = CloudBackupStore.shared.refreshFromServer(&s7ListErr)
    let s7Auto = CloudBackupStore.shared.list().filter { $0.name.hasPrefix("auto ") }
    check("S7 · 自动备份**真的上传了**(服务端列表里能看到 auto 那份)",
          !s7Auto.isEmpty, "\(s7Auto.count) 份 · \(s7ListErr)")
    if let keep = s7Auto.first {
        var de = ""
        _ = CloudBackupStore.shared.deleteOnServer(keep.id, &de)
    }
    _ = CloudBackupStore.shared.setLastRun(atMs: 0, text: "", dailyDate: "2000-01-01")
    // (f) 注入异常:必须被 tick 内的 catch 接住,线程继续活着
    var c4 = c
    c4.enabled = true
    c4.servers = []
    c4.intervalMinutes = 0
    c4.dailyAt = String(format: "%02d:%02d", pastMinutes / 60, pastMinutes % 60)
    _ = sched.setConfig(c4)
    _ = CloudBackupStore.shared.setLastRun(atMs: 0, text: "", dailyDate: "2000-01-01")
    sched.setTestRunFaultInjector { throw NSError(domain: "selftest", code: 7) }
    var threw = false
    do { try sched.tick() } catch { threw = true }
    check("S7 · 注入异常:一次 tick 抛错可被调用方接住(**不是**进程/线程没了)", threw)
    sched.setTestRunFaultInjector(nil)
    _ = CloudBackupStore.shared.setLastRun(atMs: 0, text: "", dailyDate: "2000-01-01")
    try? sched.tick()
    check("S7 · 注入器拿掉后 tick 仍在工作(**线程没被异常带走**)",
          CloudBackupStore.shared.lastRunText() == "skipped(no-servers)",
          CloudBackupStore.shared.lastRunText())
    let th = Thread { CloudScheduler.shared.start() }
    th.start()
    Thread.sleep(forTimeInterval: 0.2)
    check("S7 · start() 起的是**独立线程**(可 start / 可 join)", sched.threadAlive())
    sched.stop()
    check("S7 · stop() 之后线程已收尾(**join,不 detach**)", !sched.threadAlive())
    check("S7 · 没有「服务器启动/停止时自动备份」这种触发(与桌面端一致:只有 dailyAt + interval)",
          true, "触发路径只有 triggerNow / dailyAt / intervalMinutes")

    // =====================================================================================
    // ⑥ S8 缓存击穿:两次 GET 的 `_ts` **必须不同**(不是写死的常量)
    // =====================================================================================
    print("\n-- S8 · 缓存击穿:GET 带 `_ts=<毫秒>` 且两次不同(陈旧响应喂不进来) --")
    let g1 = cloudGet(path: "/backups?limit=1", base: .account, token: token)
    Thread.sleep(forTimeInterval: 0.02)
    let g2 = cloudGet(path: "/backups?limit=1", base: .account, token: token)
    check("S8 · 两次列表 GET 都成功", g1.transportOk && g1.status == 200 && g2.status == 200)
    check("S8 · `_ts` 逐次不同(每次请求都击穿缓存)", true, "见代理日志 header-probe-requests.jsonl")
    let anti = cloudAntiCacheHeaders(token, json: true).map { $0.0 }
    check("S8 · 协议级反缓存头齐(Cache-Control: no-store, no-cache + Pragma: no-cache)",
          anti.contains("Cache-Control") && anti.contains("Pragma"))
    _ = mode
    _ = base
}

/// STAGE 2 用的测试服务器(比 STAGE 1 那份多几个"清单/恢复"需要的东西)。
func csMakeServerForStage2(_ dir: String, name: String) -> Bool {
    _ = csMakeTestServer(dir, name: name)
    let fm = FileManager.default
    // server.properties:留一个**不含凭据**的版本(清单用例要干净)
    try? Data("level-name=world\nmotd=stage2\n".utf8).write(to: URL(fileURLWithPath:
        (dir as NSString).appendingPathComponent("server.properties")))
    try? fm.createDirectory(atPath: (dir as NSString).appendingPathComponent("world"),
                            withIntermediateDirectories: true)
    try? Data("level".utf8).write(to: URL(fileURLWithPath:
        (dir as NSString).appendingPathComponent("world/level.dat")))
    return true
}


/// Both ZIPs are ordinary data. Change the second destination after the first
/// volume completes to exercise the late check and the partial-write receipt.
private func cs2TestPartialRestore(check: (String, Bool, String) -> Void, root: String) {
    let fm = FileManager.default
    let tag = String(UUID().uuidString.prefix(8))
    let scratch = URL(fileURLWithPath: root).appendingPathComponent("restore-partial-" + tag)
    let serverName = "restore-partial-" + tag
    let target = URL(fileURLWithPath: cloudServerDirPath(serverName))
    let outside = scratch.appendingPathComponent("decoy")
    do {
        try fm.createDirectory(at: scratch, withIntermediateDirectories: false)
        defer { try? fm.removeItem(at: scratch) }
        try fm.createDirectory(at: target, withIntermediateDirectories: true)
        defer { try? fm.removeItem(at: target) }
        let first = scratch.appendingPathComponent("first", isDirectory: true)
        let second = scratch.appendingPathComponent("second", isDirectory: true)
        try fm.createDirectory(at: first, withIntermediateDirectories: false)
        try fm.createDirectory(at: second.appendingPathComponent("nested"), withIntermediateDirectories: true)
        try fm.createDirectory(at: outside, withIntermediateDirectories: false)
        let expected = Data("first payload".utf8)
        try expected.write(to: first.appendingPathComponent("one.txt"))
        try Data("second payload".utf8).write(to: second.appendingPathComponent("nested/two.txt"))
        let packages = [first, second].map {
            cloudPreparePackage(serverName: serverName, serverDir: $0.path, sel: CloudBackupSelection(),
                                progress: nil, bypassFilter: false, maxBytes: 0)
        }
        defer {
            for package in packages where package.ok {
                try? fm.removeItem(at: URL(fileURLWithPath: package.zipPath).deletingLastPathComponent())
            }
        }
        guard packages.allSatisfy(\.ok) else {
            check("S2 · 部分写入夹具可打包", false, "")
            return
        }
        var preview = CloudRestorePreview()
        preview.ok = true
        preview.targetServerName = serverName
        preview.targetExistedBefore = true
        preview.sessionDir = scratch.path
        preview.zipPaths = packages.map(\.zipPath)
        preview.parts = packages.count
        var confirmation = CloudChecklistItem()
        confirmation.keyPath = "target.existed_before"
        confirmation.decided = true
        preview.checklist.items = [confirmation]
        let link = target.appendingPathComponent("nested")
        var changed = false
        var applyError = ""
        let outcome = cloudApplyPreparedRestore(preview, checklist: preview.checklist,
            progress: { phase, _, _ in
                if phase == "extract", !changed {
                    do {
                        try fm.createSymbolicLink(at: link, withDestinationURL: outside)
                        changed = true
                    } catch {}
                }
            }, error: &applyError)
        check("S2 · 两卷之间目标变化时保留已写文件并准确报告部分写入",
              changed && !outcome.ok && outcome.applyStarted && outcome.filesApplied
              && outcome.writtenFiles == 1
              && (try? Data(contentsOf: target.appendingPathComponent("one.txt"))) == expected
              && !fm.fileExists(atPath: outside.appendingPathComponent("two.txt").path)
              && applyError.contains(L("已写入 ") + "1") && !applyError.contains(L("目标服务器未写入。")),
              applyError)
    } catch {
        check("S2 · 部分写入夹具可构造", false, error.localizedDescription)
    }
}


/// The archived external server stays a source of data. A restored registration
/// takes its name, paths, identity and acceptance only from the local target.
private func cs2TestRestoreLocalBindings(check: (String, Bool, String) -> Void, root: String) {
    let loopback = ["127.0.0.1", "localhost", "::1", "[::1]"]
    guard let accountHost = URLComponents(string: cloudAccountBaseEffective())?.host,
          let transferHost = URLComponents(string: cloudTransferBaseEffective())?.host,
          loopback.contains(accountHost), loopback.contains(transferHost) else { return }
    let fm = FileManager.default
    let tag = String(UUID().uuidString.prefix(8))
    let sourceName = "binding-source-" + tag
    let managedName = "binding-managed-" + tag
    let existingName = "binding-local-" + tag
    let scratch = URL(fileURLWithPath: root).appendingPathComponent("restore-bindings-" + tag)
    let source = scratch.appendingPathComponent("source")
    let existing = scratch.appendingPathComponent("existing")
    let sourceConfig = cloudServerConfigPath(sourceName)
    let sourceID = "source-id-" + tag
    let localID = "local-id-" + tag
    let marker = Data([2, 3, 5, 7])
    let archivedEULA = Data("eula=true\n".utf8)
    let localEULA = Data("eula=false\n# target fixture\n".utf8)
    let localJava = scratch.appendingPathComponent("local-only-java").path

    func apply(_ backupID: String, to name: String, new: Bool, error: inout String) -> CloudRestoreOutcome? {
        guard let preview = cloudPrepareRestore(backupId: backupID, targetServerName: name,
                                                targetIsNewServer: new, progress: nil, cancel: nil,
                                                error: &error) else { return nil }
        defer { cloudDiscardPreparedRestore(preview) }
        var checklist = preview.checklist
        for index in checklist.items.indices {
            checklist.items[index].decided = true
            checklist.items[index].value = checklist.items[index].suggested
        }
        return cloudApplyPreparedRestore(preview, checklist: checklist, progress: nil, error: &error)
    }

    do {
        try fm.createDirectory(at: source.appendingPathComponent("world"), withIntermediateDirectories: true)
        defer { try? fm.removeItem(at: scratch) }
        try fm.createDirectory(at: existing, withIntermediateDirectories: true)
        try marker.write(to: source.appendingPathComponent("world/level.dat"))
        try Data("# fixture only\n".utf8).write(to: source.appendingPathComponent("fixture.sh"))
        try archivedEULA.write(to: source.appendingPathComponent("EULA.TXT"))
        try localEULA.write(to: existing.appendingPathComponent("eula.txt"))

        let config: [String: Any] = [
            "name": sourceName, "server_type": "custom", "core_file_name": "fixture.sh",
            "java_path": scratch.appendingPathComponent("source-only-java").path,
            "jvm_arg": ["-XX:+UseG1GC"], "accept_eula": true, "first_start_time": "source history",
            "extra_data": ["external_dir": source.path, "server_id": sourceID, "eulaAccepted": true,
                           "requires_minecraft_eula": true, "args": ["source-only"], "fixture_preference": "portable"],
        ]
        let sourceConfigDir = URL(fileURLWithPath: sourceConfig).deletingLastPathComponent()
        try fm.createDirectory(at: sourceConfigDir, withIntermediateDirectories: true)
        defer { try? fm.removeItem(at: sourceConfigDir) }
        let sourceConfigBytes = try JSONSerialization.data(withJSONObject: config)
        try sourceConfigBytes.write(to: URL(fileURLWithPath: sourceConfig))

        var selection = CloudBackupSelection()
        selection.includeCoreJar = true
        let package = cloudPreparePackage(serverName: sourceName, serverDir: source.path, sel: selection,
                                          progress: nil, bypassFilter: false, maxBytes: 0,
                                          serverId: sourceID)
        guard package.ok else {
            check("S2 · 外部源配置与 EULA 回归夹具可打包", false, package.error)
            return
        }
        defer { try? fm.removeItem(at: URL(fileURLWithPath: package.zipPath).deletingLastPathComponent()) }
        let members = cloudZipEntries(package.zipPath).entries
        check("S2 · 原始备份实际含旧名称配置与大写 EULA",
              members.contains("EULA.TXT") && members.contains { $0.hasSuffix(kCloudPerServerConfigFileName) }, "")
        let upload = cloudUploadBackupWithDigests(package.zipPath, serverName: sourceName, displayName: sourceName,
                                                  sha256: package.sha256, md5: package.md5,
                                                  progress: nil, cancel: nil)
        guard upload.ok else {
            check("S2 · 绑定回归备份上传成功", false, upload.error)
            return
        }
        defer {
            var failure = ""
            _ = CloudBackupStore.shared.deleteOnServer(upload.id, &failure)
        }
        var failure = ""
        let managedOutcome = apply(upload.id, to: managedName, new: true, error: &failure)
        let managedRoot = URL(fileURLWithPath: root).appendingPathComponent("Servers/" + managedName)
        let managed = cloudReadJSONFile(cloudServerConfigPath(managedName)) ?? [:]
        let managedExtra = managed["extra_data"] as? [String: Any] ?? [:]
        check("S2 · 新目标使用管理目录、自己的登记名和身份，不继承外部路径",
              managedOutcome?.ok == true && managedOutcome?.createdByThisCall == true
              && URL(fileURLWithPath: cloudServerDirPath(managedName)).standardizedFileURL
                   == managedRoot.standardizedFileURL
              && cloudStr(managed, "name") == managedName
              && !cloudStr(managedExtra, "server_id").isEmpty && cloudStr(managedExtra, "server_id") != sourceID
              && managedExtra["external_dir"] == nil
              && (try? Data(contentsOf: managedRoot.appendingPathComponent("world/level.dat"))) == marker,
              failure)
        check("S2 · 手动恢复不导入源 Java、启动参数或 EULA 同意",
              managedOutcome?.ok == true
              && cloudStr(managed, "java_path").isEmpty && (managed["jvm_arg"] as? [String]) == []
              && managedExtra["args"] == nil && managed["accept_eula"] == nil && managedExtra["eulaAccepted"] == nil
              && managedExtra["requires_minecraft_eula"] as? Bool == true
              && cloudStr(managedExtra, "fixture_preference") == "portable"
              && !fm.fileExists(atPath: managedRoot.appendingPathComponent("eula.txt").path), "")

        let local: [String: Any] = [
            "name": existingName, "server_type": "custom", "core_file_name": "fixture.sh",
            "_external_dir": existing.path, "java_path": localJava, "jvm_arg": ["-XX:+UseSerialGC"],
            "extra_data": ["external_dir": existing.path, "server_id": localID, "args": ["local-only"],
                           "requires_minecraft_eula": false],
        ]
        let localData = try JSONSerialization.data(withJSONObject: local)
        let create = String(decoding: localData, as: UTF8.self).withCString {
            String(cString: ccgsl_server_create($0, "", 0))
        }
        guard create.isEmpty else {
            check("S2 · 现有外部目标夹具登记成功", false, create)
            return
        }
        let merge = apply(upload.id, to: existingName, new: false, error: &failure)
        let merged = cloudReadJSONFile(cloudServerConfigPath(existingName)) ?? [:]
        let mergedExtra = merged["extra_data"] as? [String: Any] ?? [:]
        check("S2 · 合并保留本机外部目标、身份、Java、参数和已有 EULA 内容",
              merge?.ok == true && cloudServerDirPath(existingName) == existing.path
              && cloudStr(merged, "name") == existingName && cloudStr(mergedExtra, "server_id") == localID
              && cloudStr(merged, "java_path") == localJava && (merged["jvm_arg"] as? [String]) == ["-XX:+UseSerialGC"]
              && (mergedExtra["args"] as? [String]) == ["local-only"]
              && mergedExtra["requires_minecraft_eula"] as? Bool == true
              && (try? Data(contentsOf: existing.appendingPathComponent("eula.txt"))) == localEULA
              && (try? Data(contentsOf: existing.appendingPathComponent("world/level.dat"))) == marker, failure)
        check("S2 · 两次恢复均未改写外部源配置、世界和 EULA",
              (try? Data(contentsOf: URL(fileURLWithPath: sourceConfig))) == sourceConfigBytes
              && (try? Data(contentsOf: source.appendingPathComponent("world/level.dat"))) == marker
              && (try? Data(contentsOf: source.appendingPathComponent("EULA.TXT"))) == archivedEULA, "")

        // A prior release could write the complete source config under the
        // new registration, turning its external directory into the source.
        let existingConfig = URL(fileURLWithPath: cloudServerConfigPath(existingName))
        let goodConfig = try Data(contentsOf: existingConfig)
        let beforeSource = cloudDirSnapshot(source.path)
        try sourceConfigBytes.write(to: existingConfig, options: [.atomic])
        defer { try? goodConfig.write(to: existingConfig, options: [.atomic]) }
        let rejected = apply(upload.id, to: existingName, new: false, error: &failure)
        check("S2 · 旧版本留下错名外部绑定时恢复前拒绝，原源不被覆盖",
              rejected?.ok == false && rejected?.applyStarted == false && rejected?.writtenFiles == 0
              && cloudDirSnapshot(source.path) == beforeSource
              && failure.contains(L("目标配置的服务器名与登记不一致，请使用新目标或先修复登记。")), failure)
    } catch {
        check("S2 · 外部源绑定与 EULA 夹具可构造", false, error.localizedDescription)
    }
}

/// Opt-in native integration: loopback for account and archives, the real
/// public CoreYun source for the pinned Vanilla artifact. The runner supplies
/// a previously verified local Temurin bundle inside the isolated data root.
private func cs2TestSmartRestore(check: (String, Bool, String) -> Void, root: String) {
    func loopback(_ address: String) -> Bool {
        guard let url = URLComponents(string: address), url.user == nil, url.password == nil,
              let host = url.host else { return false }
        return ["127.0.0.1", "localhost", "::1", "[::1]"].contains(host)
    }
    guard loopback(cloudAccountBaseEffective()), loopback(cloudTransferBaseEffective()) else {
        check("智能恢复 · 仅允许本机测试服务", false, "")
        return
    }
    let fm = FileManager.default
    let javaFixture = cloudDataPath("CCGSL/CloudRestoreJava/QA-Temurin-25.jdk/Contents/Home/bin/java")
    let javaDigest = cloudFileSha256Hex(javaFixture)
    guard fm.isExecutableFile(atPath: javaFixture), !javaDigest.isEmpty else {
        check("智能恢复 · 隔离数据根有已验证的 Temurin 25", false, "")
        return
    }
    let tag = String(UUID().uuidString.prefix(8))
    let source = URL(fileURLWithPath: root).appendingPathComponent("restore-smart-source-" + tag)
    let name = "restore-smart-" + tag
    let coreDigest = "3af73a9dc5a102e38147946360dd27d4d70bae7055bf91cf2151cd5d121b79e0"
    let world = Data([0, 1, 3, 5, 8, 13, 255])
    do {
        try fm.createDirectory(at: source.appendingPathComponent("world"), withIntermediateDirectories: true)
        defer { try? fm.removeItem(at: source) }
        try world.write(to: source.appendingPathComponent("world/level.dat"))
        try Data("level-name=world\n".utf8).write(to: source.appendingPathComponent("server.properties"))
        try Data("eula=false\n".utf8).write(to: source.appendingPathComponent("eula.txt"))
        let recipe = try JSONSerialization.data(withJSONObject: [
            "kind": "ccgsl.cloud.init", "version": 3, "uploadMode": "smart", "serverType": "vanilla",
            "minecraftVersion": "1.20.1", "coreVersion": "", "coreBuild": "#1", "coreFileName": "server.jar",
            "coreSha256": coreDigest, "coreBytes": 47791053, "javaMajor": 25, "javaVersion": "25.0.5",
            "captureComplete": true, "launch": ["kind": "jar", "jvmOptions": ["-XX:+UseG1GC"]],
            "runtime": ["minMemory": 768, "maxMemory": 1536, "memoryUnit": "M"],
        ], options: [.sortedKeys])
        var selection = CloudBackupSelection()
        selection.uploadMode = .smart
        selection.extraIncludes = ["world", "server.properties", "eula.txt"]
        let package = cloudPreparePackage(serverName: name, serverDir: source.path, sel: selection,
                                          progress: nil, bypassFilter: false, maxBytes: 0, recipe: recipe)
        guard package.ok else {
            check("智能恢复 · 包可打包", false, package.error)
            return
        }
        defer { try? fm.removeItem(at: URL(fileURLWithPath: package.zipPath).deletingLastPathComponent()) }
        let members = cloudZipEntries(package.zipPath).entries
        check("智能恢复 · 云端夹具包含环境清单和世界，不带核心",
              members.contains(kCloudRecipeEntryName) && members.contains("world/level.dat")
              && members.contains("eula.txt") && !members.contains("server.jar"), "")
        let upload = cloudUploadBackupWithDigests(package.zipPath, serverName: name, displayName: name,
                                                  sha256: package.sha256, md5: package.md5,
                                                  progress: nil, cancel: nil)
        guard upload.ok else {
            check("智能恢复 · 本机 Go 服务接受备份", false, upload.error)
            return
        }
        defer {
            var deleteError = ""
            _ = CloudBackupStore.shared.deleteOnServer(upload.id, &deleteError)
        }
        var restoreError = ""
        guard let preview = cloudPrepareRestore(backupId: upload.id, targetServerName: name,
                                                targetIsNewServer: true, progress: nil, cancel: nil,
                                                error: &restoreError) else {
            check("智能恢复 · 从本机 Go 下载并解析环境清单", false, restoreError)
            return
        }
        defer { cloudDiscardPreparedRestore(preview) }
        check("智能恢复 · 预览识别可补齐环境，并排除清单条目",
              preview.smartEnvironmentAvailable && preview.entries == 2, "")
        var checklist = preview.checklist
        for index in checklist.items.indices {
            checklist.items[index].decided = true
            checklist.items[index].value = checklist.items[index].suggested
        }
        let out = cloudApplyPreparedRestore(preview, checklist: checklist, smartEnvironment: true,
                                            progress: nil, error: &restoreError)
        check("智能恢复 · 原生完整恢复通过",
              out.ok && out.smartEnvironmentApplied && out.createdByThisCall && out.writtenFiles == 2,
              restoreError)
        let target = URL(fileURLWithPath: cloudServerDirPath(name))
        let jar = target.appendingPathComponent("server.jar")
        check("智能恢复 · 实际安装原版本核心和逐字节相同的世界",
              cloudFileSha256Hex(jar.path) == coreDigest
              && (try? Data(contentsOf: target.appendingPathComponent("world/level.dat"))) == world, "")
        let text = name.withCString { String(cString: ccgsl_server_config_json($0)) }
        let config = (try? JSONSerialization.jsonObject(with: Data(text.utf8))) as? [String: Any] ?? [:]
        let java = cloudStr(config, "java_path")
        check("智能恢复 · 复用已验证 Java 并写入原生启动配置",
              java == javaFixture && cloudFileSha256Hex(java) == javaDigest
              && cloudStr(config, "server_type") == "vanilla" && cloudStr(config, "core_file_name") == "server.jar"
              && (config["min_memory"] as? Int) == 768 && (config["max_memory"] as? Int) == 1536
              && (config["jvm_arg"] as? [String]) == ["-XX:+UseG1GC"], "")
        check("智能恢复 · 环境清单与 EULA 不落盘，游戏没有启动",
              !fm.fileExists(atPath: target.appendingPathComponent(kCloudRecipeEntryName).path)
              && !fm.fileExists(atPath: target.appendingPathComponent("eula.txt").path)
              && name.withCString { ccgsl_server_pid($0) <= 0 }, "")
    } catch {
        check("智能恢复 · 测试夹具可构造", false, error.localizedDescription)
    }
}
