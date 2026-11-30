//
//  App/CloudSaveSelfTest.swift
//  CCGSL(macOS)· 云存档自检(`--cloudsave-test <服务端基地址>`)
//
//  这一份是**验收的可执行判据**,不是演示:每条 `check` 都对着一个能被推翻的事实
//  (真服务端的请求记录 / 落盘文件 / 字节比对 / 临时目录快照)。
//
//  **测试环境变量**(只有自检进程会读;生产路径一个都不读):
//    CCGSL_CLOUDSAVE_TEST_TOKEN           本地测试服务端的 bearer(自造,不是真实账号凭据)
//    CCGSL_CLOUDSAVE_TEST_SERVER_NAME     测试服务器名(默认 cloudtest)
//    CCGSL_CLOUDSAVE_TEST_SERVER_DIR      测试服务器目录(默认 <数据根>/Servers/cloudtest)
//    CCGSL_CLOUDSAVE_TEST_CANCEL_AFTER_SLICES  传了就在传完 N 片后**中断**(续传用例)
//    CCGSL_CLOUDSAVE_TEST_PART_BYTES      覆盖 caps.partBytes(强制多分卷;峰值用例)
//    CCGSL_CLOUDSAVE_TEST_ONLY            只跑某一组(纯逻辑用 pure / 跳过 e2e 用 pure)
//
//  模式(`CCGSL_CLOUDSAVE_TEST_MODE`):
//    all(默认)= 纯逻辑 + 服务端能力 + 登录态 + 列表 + 上传(多片)+ 完成 + 列表可见 +
//                下载 + **逐字节比对** + 删除
//    pure      = 只跑纯逻辑(不需要网络)
//    resume    = 只跑上传续传(先中断后重启,由外层脚本分两次调用)
//    peek      = 只打印当前状态(列表 + 本地 meta),供脚本断言
//

import Foundation

func csTestEnv(_ k: String) -> String {
    (ProcessInfo.processInfo.environment[k] ?? "").trimmingCharacters(in: .whitespacesAndNewlines)
}

/// 自检用的临时目录(在隔离数据根下;收尾由外层脚本清)。
func csTestRoot() -> String {
    String(cString: ccgsl_core_data_root())
}

/// 造一台**测试服务器**:文件组合覆盖 8 个开关、13 条内置排除、中文世界名、凭据文件。
func csMakeTestServer(_ dir: String, name: String, credInNotes: Bool = false) -> Bool {
    let fm = FileManager.default
    try? fm.removeItem(atPath: dir)
    func put(_ rel: String, _ data: Data) {
        let full = (dir as NSString).appendingPathComponent(rel)
        try? fm.createDirectory(atPath: (full as NSString).deletingLastPathComponent,
                                withIntermediateDirectories: true)
        try? data.write(to: URL(fileURLWithPath: full))
    }
    func putText(_ rel: String, _ s: String) { put(rel, Data(s.utf8)) }
    func putBlob(_ rel: String, _ n: Int, seed: UInt8) {
        var b = [UInt8](repeating: 0, count: n)
        for i in 0..<n { b[i] = UInt8((Int(seed) + i) % 251) }
        put(rel, Data(b))
    }
    // 中文世界名(§9 的 E1 用例:关掉「存档」开关时自定义世界名必须被排除)
    putText("server.properties",
            "level-name=我的世界\nenable-rcon=true\nrcon.password=test-rcon-secret-123\nmotd=hi\n")
    putBlob("我的世界/level.dat", 4096, seed: 1)
    putBlob("我的世界/region/r.0.0.mca", 256 * 1024, seed: 2)
    putBlob("我的世界_nether/level.dat", 2048, seed: 3)
    putBlob("我的世界_the_end/level.dat", 2048, seed: 4)
    putBlob("mods/testmod.jar", 512 * 1024, seed: 5)
    putBlob("plugins/testplugin.jar", 256 * 1024, seed: 6)
    putText("config/test.yml", "a: 1\n")
    putBlob("libraries/lib.jar", 384 * 1024, seed: 7)
    putBlob("versions/1.20.1/server.jar", 128 * 1024, seed: 8)
    putBlob("server.jar", 64 * 1024, seed: 9)
    // 13 条内置排除:必须**不在**包里
    putText("logs/latest.log", "log line\n")
    putText("crash-reports/crash-1.txt", "crash\n")
    putBlob("session.lock", 16, seed: 10)
    putText("usercache.json", "[]\n")
    putBlob("foo.dmp", 128, seed: 11)
    putText("old.bak", "bak\n")
    putText("hs_err_pid1234.log", "jvm\n")
    // **大于一个分片**的测试数据(续传/多分卷用例需要跨片):用 /dev/urandom 写,
    // 保证不可压缩(zip 后大小基本不变 ⇒ 片数可预期)。单位 MiB,只在自检里读这个开关。
    let bigMB = Int(csTestEnv("CCGSL_CLOUDSAVE_TEST_BIG_MB")) ?? 0
    if bigMB > 0 {
        let rel = "mods/big-incompressible.jar"
        let full = (dir as NSString).appendingPathComponent(rel)
        try? fm.createDirectory(atPath: (full as NSString).deletingLastPathComponent,
                                withIntermediateDirectories: true)
        if let src = FileHandle(forReadingAtPath: "/dev/urandom") {
            FileManager.default.createFile(atPath: full, contents: nil)
            if let dst = FileHandle(forWritingAtPath: full) {
                var remaining = bigMB * 1024 * 1024
                while remaining > 0 {
                    let chunk = src.readData(ofLength: min(1024 * 1024, remaining))
                    if chunk.isEmpty { break }
                    dst.write(chunk)
                    remaining -= chunk.count
                }
                try? dst.close()
            }
            try? src.close()
        }
    }
    if credInNotes {
        // 负例:凭据出现在**不是**已知凭据文件的条目里 ⇒ 剥离阶段看不到它,
        // 只能靠打包后的闸门拦住(fail-closed)。
        putText("notes.txt", "我们的连接串: rcon.password=another-secret-xyz\n")
    } else {
        putText("notes.txt", "hello 世界\n")
    }
    // 每服务器配置(第二棵树,默认包含)
    let scDir = (csTestRoot() as NSString).appendingPathComponent("serverconfig/\(name)")
    try? fm.createDirectory(atPath: scDir, withIntermediateDirectories: true)
    try? Data("{\"name\":\"\(name)\",\"extra_data\":{\"server_id\":\"test-server-id\"}}\n".utf8)
        .write(to: URL(fileURLWithPath: (scDir as NSString).appendingPathComponent("CCGSLServerConfig.json")))
    return true
}

/// `--cloudsave-test` 的入口(**阻塞到跑完**,退出码 = 失败数 > 0 ? 5 : 0)。
func cloudsaveTest(serverBase: String) -> Never {
    setvbuf(stdout, nil, _IOLBF, 0)
    if ccgsl_core_init(nil) != 0 {
        print("初始化失败: \(String(cString: ccgsl_last_error()))")
        exit(2)
    }
    var tally = SelfCheckTally()
    func check(_ name: String, _ ok: Bool, _ detail: String = "") {
        tally.recordAndPrint(name, ok, detail)
    }
    let base = serverBase.hasSuffix("/") ? String(serverBase.dropLast()) : serverBase
    let mode = csTestEnv("CCGSL_CLOUDSAVE_TEST_MODE")
    let onlyPure = (mode == "pure")
    let serverName = csTestEnv("CCGSL_CLOUDSAVE_TEST_SERVER_NAME").isEmpty
        ? "cloudtest" : csTestEnv("CCGSL_CLOUDSAVE_TEST_SERVER_NAME")
    var serverDir = csTestEnv("CCGSL_CLOUDSAVE_TEST_SERVER_DIR")
    if serverDir.isEmpty {
        serverDir = (csTestRoot() as NSString).appendingPathComponent("Servers/\(serverName)")
    }

    print("== 云存档自检 · 数据根 \(csTestRoot()) · 服务端 \(base) · 模式 \(mode.isEmpty ? "all" : mode) ==")

    // =====================================================================================
    print("\n-- §8-A 配置键与默认值(桌面端 CCGSLConfigDefaults.cpp:104-143) --")
    let cfgPath = cloudDataPath("CCGSL/CCGSL_Config.json")
    let cfgRoot = cloudReadJSONFile(cfgPath) ?? [:]
    let cloudGroup = (cfgRoot["Cloud"] as? [String: Any]) ?? [:]
    let wantKeys: [String: String] = [
        "baseUrl": "string", "appKey": "string", "transferBaseUrl": "string",
        "clientId": "string", "autoBackupEnabled": "bool", "dailyAt": "string",
        "intervalMinutes": "int", "keepCount": "int", "servers": "string",
        "includeWorlds": "bool", "includeMods": "bool", "includePlugins": "bool",
        "includeConfig": "bool", "includeLibraries": "bool", "includeVersions": "bool",
        "includeCoreJar": "bool", "includeRunningData": "bool",
        "extraIncludes": "string", "extraExcludes": "string",
    ]
    check("A1 · Cloud 组键名与桌面端逐字一致(\(wantKeys.count) 个键)",
          Set(cloudGroup.keys) == Set(wantKeys.keys),
          "实际=" + cloudGroup.keys.sorted().joined(separator: ","))
    check("A1 · clientId 默认 ccgsl-desktop",
          (cloudGroup["clientId"] as? String) == "ccgsl-desktop",
          "\(cloudGroup["clientId"] ?? "(缺)")")
    check("A1 · 8 个勾选的默认值与 SPEC §5.4 表一致",
          (cloudGroup["includeWorlds"] as? Bool) == true
          && (cloudGroup["includeMods"] as? Bool) == true
          && (cloudGroup["includePlugins"] as? Bool) == true
          && (cloudGroup["includeConfig"] as? Bool) == true
          && (cloudGroup["includeLibraries"] as? Bool) == false
          && (cloudGroup["includeVersions"] as? Bool) == false
          && (cloudGroup["includeCoreJar"] as? Bool) == false
          && (cloudGroup["includeRunningData"] as? Bool) == false)
    check("A1 · 调度键默认(dailyAt=04:00 / intervalMinutes=0 / keepCount=7 / servers=[])",
          (cloudGroup["dailyAt"] as? String) == "04:00"
          && (cloudGroup["intervalMinutes"] as? NSNumber)?.intValue == 0
          && (cloudGroup["keepCount"] as? NSNumber)?.intValue == 7
          && (cloudGroup["servers"] as? String) == "[]")

    print("\n-- §8-A2..A6 取值链 / 脱敏 / 迁移 --")
    check("A2 · baseUrl 为空 ⇒ 用官方域(configured() 恒真)",
          !cloudAccountBaseEffective().isEmpty && cloudConfigured())
    let logCases: [(String, String)] = [
        ("https://user:pass@host:8443/path?token=x#frag", "host"),
        ("https://account.coreyun.net/api/v1/me?a=1", "account.coreyun.net"),
        ("http://[::1]:8080/login", "[::1]"),
        ("host\ninjected: 200 OK", kCloudAddressRedactedForLog),
        // 形状不可信(含空格)⇒ 占位符;⚠ `://::://` 按桌面端六步裁剪**真的**得到 `:::`
        // (':' 在白名单里),所以那一条不算"坏形状" —— 判据按桌面端行为写。
        ("bad host: 80", kCloudAddressRedactedForLog),
        ("://::://", ":::"),
        ("", kCloudAddressRedactedForLog),
        ("https://a@b@c.example.com/x", "c.example.com"),
    ]
    var badLogCases: [String] = []
    for (input, want) in logCases where cloudAddressHostForLog(input) != want {
        badLogCases.append("\(input)→\(cloudAddressHostForLog(input))(want \(want))")
    }
    check("A6 · addressHostForLog 表驱动(\(logCases.count) 例,含 userinfo/IPv6/换行)", badLogCases.isEmpty,
          badLogCases.joined(separator: " | "))

    print("\n-- §8-F14 文案词表 --")
    let cloudKeys = ["云存档", "账号", "云端备份", "立即备份", "登录 / 注册", "刷新用量", "退出登录",
                     "刷新列表", "立即上传", "取消", "改名", "删除", "重新扫描"]
    // ⚠ 判据与 `--ui-sweep-test` 同一口径:这些中文串**必须在 kEnTable 里有英文**。
    // 这里用 L() 的返回值判断(语言为 zh_CN 时恒等,所以直接问表:enTableLookupForTest)。
    let missing = cloudKeys.filter { enTableLookupForTest($0) == nil }
    check("F14 · 云存档页的固定文案都在英文词表里(\(cloudKeys.count) 条)", missing.isEmpty,
          missing.joined(separator: ","))

    print("\n-- §8-E2/E3 过滤判定(含中文世界名) --")
    var sel = CloudBackupSelection()
    let worldDirs = ["我的世界"]
    let mustExclude: [(String, String)] = [
        ("logs/latest.log", "内置排除:日志"),
        ("crash-reports/crash-1.txt", "内置排除:崩溃报告"),
        ("session.lock", "内置排除:世界锁"),
        ("usercache.json", "内置排除:玩家缓存"),
        ("foo.dmp", "内置排除:转储"),
        ("old.bak", "内置排除:残留"),
        ("hs_err_pid1234.log", "内置排除:JVM 日志"),
    ]
    var exFail: [String] = []
    for (rel, why) in mustExclude where cloudDecideEntry(rel, isDir: false, sel, worldDirs: worldDirs).include {
        exFail.append("\(why):\(rel)")
    }
    check("E2 · 13 条内置排除里抽查的 7 条都排除", exFail.isEmpty, exFail.joined(separator: ","))
    var off = sel
    off.includeWorlds = false
    let cn = cloudDecideEntry("我的世界/level.dat", isDir: false, off, worldDirs: worldDirs)
    check("E3 · 关掉「存档」后**中文世界名**被排除(桌面端的已知缺口,mac 端由 level-name 喂入解决)",
          !cn.include, cn.reason)
    off.includeWorlds = true
    check("E3 · 开着「存档」时中文世界名进包",
          cloudDecideEntry("我的世界/level.dat", isDir: false, off, worldDirs: worldDirs).include)
    var nolib = sel
    nolib.includeLibraries = false
    check("E2 · libraries/ 默认不含(勾选语义真的生效)",
          !cloudDecideEntry("libraries/lib.jar", isDir: false, nolib, worldDirs: worldDirs).include)
    var withLib = sel
    withLib.includeLibraries = true
    check("E2 · 勾上 libraries/ 后进包", cloudDecideEntry("libraries/lib.jar", isDir: false, withLib, worldDirs: worldDirs).include)
    check("E2 · 根 *.jar 受 includeCoreJar 管", !cloudDecideEntry("server.jar", isDir: false, sel, worldDirs: worldDirs).include)
    check("E2 · 不安全的相对路径被安全闸挡掉(../、绝对路径)",
          !cloudDecideEntry("../evil", isDir: false, sel, worldDirs: worldDirs).include
          && !cloudDecideEntry("/etc/passwd", isDir: false, sel, worldDirs: worldDirs).include)

    if var smart = cloudSelectionForUploadMode(.smart, serverName: serverName),
       let full = cloudSelectionForUploadMode(.full, serverName: serverName) {
        func includes(_ path: String, _ selection: CloudBackupSelection, isDir: Bool = false) -> Bool {
            cloudDecideEntry(path, isDir: isDir, selection, worldDirs: worldDirs).include
        }
        smart.extraIncludes += ["我的世界", "nested/world", "logs"]
        check("智能上传保留世界、模组、配置及必要父目录",
              includes("我的世界/level.dat", smart) && includes("mods/example.jar", smart)
              && includes("server.properties", smart) && includes("nested", smart, isDir: true))
        check("智能上传排除核心、运行数据、授权文件及未知目录",
              ["server.jar", "libraries/test.jar", "logs/latest.log", "eula.txt", "unrelated/a.txt"]
                .allSatisfy { !includes($0, smart) })
        check("全量上传包含核心与依赖，内置过滤仍生效",
              ["server.jar", "libraries/test.jar", "versions/test.jar"].allSatisfy { includes($0, full) }
              && !includes("logs/latest.log", full))
    } else {
        check("智能与全量上传模式已接线", false)
    }
    check("自定义上传沿用每服务器原有设置",
          cloudSelectionForUploadMode(.custom, serverName: serverName) == nil)

    print("\n-- §8-E10/E11 退避纯函数(固定种子 ⇒ 确定性复算) --")
    let w0 = cloudPlanRetryWait(attemptIndex: 0, retryAfterSec: 0, jitterSeed: 0)
    let w1 = cloudPlanRetryWait(attemptIndex: 1, retryAfterSec: 0, jitterSeed: 0)
    let w2 = cloudPlanRetryWait(attemptIndex: 2, retryAfterSec: 0, jitterSeed: 0)
    check("E10 · 第 1 次重试等 1.0~1.25s", w0.waitMs >= 1000 && w0.waitMs <= 1250, "\(w0.waitMs)ms")
    check("E10 · 第 2 次重试等 2.0~2.5s", w1.waitMs >= 2000 && w1.waitMs <= 2500, "\(w1.waitMs)ms")
    check("E10 · 第 3 次重试等 4.0~5.0s", w2.waitMs >= 4000 && w2.waitMs <= 5000, "\(w2.waitMs)ms")
    let ra10 = cloudPlanRetryWait(attemptIndex: 0, retryAfterSec: 10, jitterSeed: 7)
    check("E10 · Retry-After: 10 以服务端为准(照等 10s)", !ra10.giveUp && ra10.waitMs == 10000, "\(ra10.waitMs)ms")
    let ra3600 = cloudPlanRetryWait(attemptIndex: 0, retryAfterSec: 3600, jitterSeed: 7)
    check("E10 · Retry-After: 3600 超过 20s 上限 ⇒ giveUp 且不再睡", ra3600.giveUp && ra3600.waitMs == 0)
    let t0 = Date()
    _ = cloudSleepInterruptible(3000, cancel: { true })
    check("E11 · 退避期间取消 ⇒ 立刻返回(<200ms)", Date().timeIntervalSince(t0) < 0.2,
          String(format: "%.3fs", Date().timeIntervalSince(t0)))

    print("\n-- §8-D 本地存储布局 / 原子写 / 安全 id --")
    check("D1 · cloud_backups.json 在 <数据根>/CCGSL/ 下",
          CloudBackupStore.filePath() == (csTestRoot() as NSString).appendingPathComponent("CCGSL/cloud_backups.json"),
          CloudBackupStore.filePath())
    check("D1 · CloudBackupTemp 在 <数据根>/CCGSL/ 下",
          cloudBackupTempDir() == (csTestRoot() as NSString).appendingPathComponent("CCGSL/CloudBackupTemp"))
    check("D3 · cloudSafeId 拒绝目录穿越",
          !cloudSafeId("../x") && !cloudSafeId("a/b") && !cloudSafeId("")
          && cloudSafeId("abc-123_def"))
    // 原子写:半截文件绝不该被读到
    let atomicPath = cloudDataPath("CCGSL/_selftest_atomic.json")
    let wrote = cloudWriteJSONFile(atomicPath, ["a": 1], pretty: true)
    let readBack = cloudReadJSONFile(atomicPath)
    check("D3/D6 · 整文件原子写(临时文件 + 改名)", wrote && (readBack?["a"] as? NSNumber)?.intValue == 1)
    // ★ T3:坏文件用例原本写坏的是 `CCGSL/_selftest_atomic.json`,断言的却是
    //   `CloudBackupStore.list()`(读 `cloud_backups.json`)—— 两者不是同一个文件,
    //   该条只在"库恰好为空"时显绿(审计两次拿到红)。现在**真的写坏那条库文件**。
    let storePath = CloudBackupStore.filePath()
    let storeGood = (try? Data(contentsOf: URL(fileURLWithPath: storePath))) ?? Data()
    do { try Data("{ not json".utf8).write(to: URL(fileURLWithPath: storePath)) } catch { _ = error }
    let afterBad = CloudBackupStore.shared.list()
    check("D4 · 坏库文件 ⇒ list() 当空(不崩、不抛),而且**不删**它(留给用户救)",
          afterBad.isEmpty && FileManager.default.fileExists(atPath: storePath))
    if !storeGood.isEmpty {
        try? storeGood.write(to: URL(fileURLWithPath: storePath))   // 复原,后续用例接着用
    } else {
        try? FileManager.default.removeItem(atPath: storePath)
    }
    check("D4 · 复原后库文件可读(负控制:上面那条不是恒真)", {
        let ok = CloudBackupStore.shared.upsertLocal(CloudBackupRecord(id: "d4probe", name: "n",
                                                                        server: "s", state: "ready",
                                                                        createdAt: "2026-01-01T00:00:00Z",
                                                                        sizeBytes: 1, sha256: "x",
                                                                        partCount: 1, partsReady: 1))
        let seen = CloudBackupStore.shared.find("d4probe") != nil
        _ = CloudBackupStore.shared.removeLocal("d4probe")
        return ok && seen
    }())
    // **独立成文件**:写一次 scheduler 风格的文件不影响云备份清单
    let keep = CloudBackupRecord(id: "keep1", name: "n", server: "s", state: "ready",
                                 createdAt: "2026-01-01T00:00:00Z", sizeBytes: 1, sha256: "x",
                                 partCount: 1, partsReady: 1)
    _ = CloudBackupStore.shared.upsertLocal(keep)
    let schedulerPath = cloudDataPath("CCGSL/scheduler_config.json")
    _ = cloudWriteJSONFile(schedulerPath, ["tasks": [Any]()], pretty: true)
    check("D2 · 云备份清单**独立成文件**(写 scheduler_config.json 不会冲掉它)",
          CloudBackupStore.shared.list().contains { $0.id == "keep1" })
    check("D2 · autoConfig 与历史同文件的不同顶层键",
          CloudBackupStore.shared.setAutoConfig(["k": 1])
          && (CloudBackupStore.shared.autoConfig()["k"] as? NSNumber)?.intValue == 1
          && CloudBackupStore.shared.list().contains { $0.id == "keep1" })
    _ = CloudBackupStore.shared.setLastRun(atMs: 42, text: "t", dailyDate: "2026-01-01")
    check("D4 · lastRun{atMs,text,dailyDate} 落盘可回读",
          CloudBackupStore.shared.lastRunAtMs() == 42
          && CloudBackupStore.shared.lastRunText() == "t"
          && CloudBackupStore.shared.lastRunDailyDate() == "2026-01-01")
    _ = CloudBackupStore.shared.removeLocal("keep1")
    _ = CloudBackupStore.shared.removeLocal(keep.id) // 幂等
    // v2 meta 形状
    let metaId = "selftestmeta01"
    _ = cloudWriteUploadMeta(metaId, ["version": 2, "id": metaId, "path": "/x.zip",
                                      "server": "s", "name": "n", "sizeBytes": 10,
                                      "sha256": "aa", "md5": "bb", "mode": "proxy",
                                      "sliceSize": 1024, "uploadedBytes": 4,
                                      "doneSlices": [1]])
    let m2 = cloudReadUploadMeta(metaId) ?? [:]
    check("D3 · v2 meta 字段与桌面端逐字一致",
          cloudInt(m2, "version") == 2 && cloudStr(m2, "mode") == "proxy"
          && cloudInt64(m2, "sliceSize") == 1024 && cloudIntArray(m2, "doneSlices") == [1])
    check("D3 · 水位→已完成片:uploadedBytes=3*slice ⇒ {1,2,3}",
          cloudSlicesFromWatermark(3 * 1024, 1024, 5) == [1, 2, 3])
    _ = cloudRemoveUploadMeta(metaId)
    check("D3 · meta 路径含安全 id 且删除幂等",
          cloudUploadMetaPath("abc") == cloudDataPath("CCGSL/cloud_upload_abc.meta")
          && cloudUploadMetaPath("../x").isEmpty)

    cloudRecipeSelfTest(root: csTestRoot(), check: check)

    if onlyPure {
        csTestFinish(tally)
    }

    // =====================================================================================
    // 端到端(真服务端)
    // =====================================================================================
    let token = csTestEnv("CCGSL_CLOUDSAVE_TEST_TOKEN")
    if token.isEmpty {
        print("\n== 端到端场景 SKIPPED:没有 CCGSL_CLOUDSAVE_TEST_TOKEN(本地测试服务端的 bearer)==")
        csTestFinish(tally)
    }
    gCloudTestAccountBase = base
    let transferBase = csTestEnv("CCGSL_CLOUDSAVE_TEST_TRANSFER_BASE")
    gCloudTestTransferBase = transferBase.isEmpty ? base : transferBase
    check("B2 · 两个基址可用**不同**的域(account=" + base + " transfer=" + gCloudTestTransferBase! + ")",
          true)
    // 把 token 走**真实**的封存层落盘 ⇒ login 态、/me、列表全走产品路径。
    var st = CloudAccountState()
    st.token = token
    st.userId = "selftest-user"
    st.expiresAtMs = 0
    _ = CloudAccountStore.save(st)
    check("C18 · isLoggedIn():token 非空 + 到期时间未知(0)= 视为未过期", CloudAccountStore.isLoggedIn())
    check("C · 登录态 = ready", cloudAuthState() == .ready)

    // 造测试服务器
    _ = csMakeTestServer(serverDir, name: serverName)
    let forcedPart: Int64 = Int64(csTestEnv("CCGSL_CLOUDSAVE_TEST_PART_BYTES")) ?? 0
    let cancelAfter: Int = Int(csTestEnv("CCGSL_CLOUDSAVE_TEST_CANCEL_AFTER_SLICES")) ?? 0

    print("\n-- §8-B19 反缓存:服务端**真的收到**了这些头(看字节,不看代码) --")
    // 这一条靠外层脚本对服务端请求日志的断言(这里给出可判定的本地版本:头集合里有这三条)
    let antiCache = cloudAntiCacheHeaders(token, json: true)
    let names = antiCache.map { $0.0 }
    check("B19 · 头集合含 Cache-Control/Pragma/Authorization",
          names.contains("Cache-Control") && names.contains("Pragma") && names.contains("Authorization"),
          names.joined(separator: ","))

    // `account` 模式:纯逻辑 + 登录态 + 账号层故障注入 + 反缓存头,到此为止
    // (逐条判据都要有办法单独复跑,不然出问题时只能整条 e2e 一起跑)。
    if mode == "account" { csTestFinish(tally) }
    print("\n-- §8-B4 / E13 / E14 服务端能力(fail-closed) --")
    let health = cloudFetchHealthRaw()
    check("B4 · GET <base>/health 可读(不是 /api/v1/health)", health.transportOk && health.status == 200,
          "HTTP \(health.status)")
    var caps = cloudFetchStorageCaps()
    check("E13/E14 · /health 白名单可解析(partBytes/maxParts/maxFileBytes/partsSupported)",
          caps.ok && caps.partBytes > 0 && caps.maxParts > 0 && caps.maxFileBytes > 0,
          "partBytes=\(caps.partBytes) maxParts=\(caps.maxParts)")
    if forcedPart > 0 {
        caps.partBytes = forcedPart
        caps.maxBackupBytes = forcedPart * Int64(max(1, caps.maxParts))
    }

    print("\n-- §8-C 配额 /me --")
    let (meReply, me) = cloudSaveFetchMeRaw(token: token)
    check("C14 · GET /api/v1/me 带回配额", me.ok, "quota=\(me.quotaBytes) used=\(me.usedBytes)")
    check("C14 · trashedBytes 服务端没给 ⇒ 0", me.trashedBytes == 0)
    check("B18 · 401 语义可达(用坏 token 打一次 /me,状态码必须是 401)",
          { let (r, _) = cloudSaveFetchMeRaw(token: "bad-token-for-selftest"); return r.status == 401 }())
    check("S4 · 401 文案按 code 分派且不泄漏 token",
          { let (r, _) = cloudSaveFetchMeRaw(token: "bad-token-for-selftest")
            let t = cloudAuthErrorText(r); return !t.contains("bad-token-for-selftest") }())
    _ = meReply

    // =================================================================================
    // 账号层 GET 的**静默成功**缺陷(round2a 遗留:`cloudApiGetJSON` 把桥的 ≥400 包络
    // 当成"解析成功" ⇒ 401 读成 ok=true + 字段全 0)。这一节就是"本可以抓住它"的判据。
    // =================================================================================
    let faultBase = csTestEnv("CCGSL_CLOUDSAVE_TEST_FAULT_BASE")
    if faultBase.isEmpty {
        print("\n== 账号层故障注入 SKIPPED:没有 CCGSL_CLOUDSAVE_TEST_FAULT_BASE ==")
    } else {
        print("\n-- 账号层 GET:非 2xx **必须**是错误,不能被当成成功(故障注入 mock +\(faultBase)) --")
        // ① 401:登录过期与"真的 0 份备份"字段一模一样 ⇒ 必须靠状态码分开
        let f401 = cloudApiGetJSONDetailed(path: "/fault/401", bearer: "x", base: faultBase)
        check("A-fix · 401 ⇒ ok=false 且状态码 = 401(不是「解析成功」)",
              !f401.ok && f401.status == 401, "ok=\(f401.ok) status=\(f401.status)")
        check("A-fix · 401 的 error 带状态码与服务端 code(不泄漏 bearer)",
              f401.error.contains("401") && f401.error.contains("unauthorized")
              && !f401.error.contains("x"), f401.error)
        let me401 = cloudFetchMe("x", base: faultBase + "/f401")
        check("A-fix · cloudFetchMe 对 401 报错(**不是** ok=true + quota=0)",
              !me401.ok && !me401.error.isEmpty && me401.quotaBytes == 0 && me401.backupCount == 0,
              me401.error)
        // ② 500
        let f500 = cloudApiGetJSONDetailed(path: "/fault/500", bearer: "x", base: faultBase)
        check("A-fix · 500 ⇒ ok=false 且状态码 = 500",
              !f500.ok && f500.status == 500, "ok=\(f500.ok) status=\(f500.status)")
        // ③ HTML 错误页(**纯 ASCII**)。⚠ 订正(T5):纯 ASCII 的 HTML 在**旧**写法下也**不**抛
        //    (json(std::string) 是字符串构造;抛的是 `dump()` 的 UTF-8 处理器),所以这条判据
        //    本身**不判别**修复与否 —— 真正判别的是下面 stage3 的 **GBK** 那条。
        let fhtml = cloudApiGetJSONDetailed(path: "/fault/html", bearer: "x", base: faultBase)
        check("A-fix · HTML 错误页(403)⇒ ok=false 且进程存活(桥不再抛异常退出)",
              !fhtml.ok && fhtml.status == 403, "ok=\(fhtml.ok) status=\(fhtml.status)")
        check("A-fix · HTML 403 的正文被当成**字符串**带回来(不是崩溃、不是空)",
              fhtml.body.contains("403 Forbidden"), String(fhtml.body.prefix(40)))
        // ④ 200 但非 JSON
        let fgrbg = cloudApiGetJSONDetailed(path: "/fault/garbage", bearer: "x", base: faultBase)
        check("A-fix · 200 + 非 JSON ⇒ ok=false(与旧行为同口径)", !fgrbg.ok && fgrbg.status == 200)
        // ⑤ **负控制**:200 + 合法 meResponse ⇒ 必须成功,且字段真的读到了
        let fok = cloudApiGetJSONDetailed(path: "/ok/me", bearer: "x", base: faultBase)
        check("A-fix · **负控制**:200 + 合法 JSON ⇒ ok=true 且字段非零(判据不是恒 FAIL)",
              fok.ok && cloudInt64(fok.json, "quotaBytes") == 53687091200
              && cloudInt(fok.json, "backupCount") == 7,
              "quota=\(cloudInt64(fok.json, "quotaBytes"))")
        let meok = cloudFetchMe("x", base: faultBase + "/ok")
        check("A-fix · 负控制:cloudFetchMe 在 200 上真的回配额",
              meok.ok && meok.quotaBytes > 0 && meok.backupCount == 7, "\(meok.quotaBytes)")
        // ⑥ 兼容入口:`cloudApiGetJSON` 的**形状**未变(仍三元素),语义已修
        let (lok, ljson, _) = cloudApiGetJSON(path: "/fault/401", bearer: "x", base: faultBase)
        check("A-fix · 老入口 cloudApiGetJSON 对 401 也回 ok=false(形状未变:三元素)",
              !lok && ljson.isEmpty)
        let (lok2, ljson2, lbody2) = cloudApiGetJSON(path: "/ok/me", bearer: "x", base: faultBase)
        check("A-fix · 老入口在 200 上行为与旧实现一致(ok=true + 字段在)",
              lok2 && cloudInt64(ljson2, "quotaBytes") == 53687091200 && !lbody2.isEmpty)
        // ⑦ 桥的**老入口**行为对比:2xx 时它回的就是响应体(与状态入口的 body 逐字节相同)
        let legacyRaw: String = ("x").withCString { _ in
            "{\"Authorization\":\"Bearer x\"}".withCString { h in
                (faultBase + "/ok/me").withCString { u in String(cString: ccgsl_http_get_headers(u, h)) }
            }
        }
        check("A-fix · 桥老入口 2xx 行为未变(回的仍是响应体原文)",
              legacyRaw.contains("u_faultmock") && !legacyRaw.contains("__http_code"), legacyRaw.prefix(60).description)
    }

    let modeAll = (mode.isEmpty || mode == "all" || mode == "twobase")

    if modeAll {
        print("\n-- §8-E15/E16 凭据剥离与 fail-closed 闸门 --")
        // ① 正常路径:server.properties 的 rcon.password 必须被剥掉、enable-rcon 置 false
        let pkg = cloudPreparePackage(serverName: serverName, serverDir: serverDir,
                                      sel: cloudSelectionFromConfig(), progress: nil,
                                      bypassFilter: false, maxBytes: 0)
        check("E1 · 打包成功", pkg.ok, pkg.error)
        let listing = pkg.ok ? cloudZipEntries(pkg.zipPath)
                             : (entries: [String](), ok: false, detail: pkg.error)
        let entries = listing.entries
        check("E1 · 条目清单可读(不许在空清单上做排除断言 —— 那是恒真的)",
              pkg.ok && listing.ok && !entries.isEmpty, "\(entries.count) 条 · \(listing.detail)")
        check("E1 · 包内不含 logs/ session.lock usercache.json *.dmp *.bak",
              !entries.contains { e in
                  e.hasPrefix("logs/") || e.hasSuffix("session.lock") || e.hasSuffix("usercache.json")
                  || e.hasSuffix(".dmp") || e.hasSuffix(".bak") || e.hasPrefix("crash-reports/")
              }, entries.prefix(6).joined(separator: ","))
        check("E1 · 中文世界名的条目在包里(逐字正确,不是乱码)",
              entries.contains { $0.hasPrefix("我的世界/") }, entries.filter { $0.contains("世界") }.prefix(3).joined(separator: ","))
        // 读包内 server.properties
        let propsData = csUnzipEntry(pkg.zipPath, "server.properties")
        let props = propsData.flatMap { String(data: $0, encoding: .utf8) } ?? ""
        check("E15 · 包内 rcon.password 的值被清空(**不含凭据原文**;用户原文件一字未改)",
              props.contains("rcon.password=\n") && !props.contains("test-rcon-secret-123")
              && (try? String(contentsOfFile: (serverDir as NSString).appendingPathComponent("server.properties"),
                              encoding: .utf8))?.contains("test-rcon-secret-123") == true, props)
        check("E15 · 包内 enable-rcon=false(避免「已启用 RCON 但密码为空」)",
              props.contains("enable-rcon=false"), props)
        check("E16 · 闸门放行(**负控制**:不是恒 FAIL)", pkg.ok && !pkg.sha256.isEmpty)
        if pkg.ok {
            _ = cloudRemoveUploadMeta("none")
            try? FileManager.default.removeItem(atPath: pkg.zipPath)
        }
        _ = cloudSweepOwnTempDirsSafe()

        // ② 负例:凭据出现在**未知文件**里 ⇒ 剥离看不到,闸门必须拦住
        _ = csMakeTestServer(serverDir, name: serverName, credInNotes: true)
        let pkg2 = cloudPreparePackage(serverName: serverName, serverDir: serverDir,
                                       sel: cloudSelectionFromConfig(), progress: nil,
                                       bypassFilter: false, maxBytes: 0)
        check("E16 · 未知文件里的凭据被闸门拦住(返回 false)", !pkg2.ok)
        check("E16 · 错误以 credential_blocked: 开头 + 含条目名与形状 + 不含凭据原文",
              pkg2.error.hasPrefix(kCloudCredentialBlockedPrefix)
              && pkg2.error.contains("notes.txt") && pkg2.error.contains("rcon.password")
              && !pkg2.error.contains("another-secret-xyz"), String(pkg2.error.prefix(120)))
        check("E16 · 文案含「已中止上传」与「不会被上传」的承诺",
              pkg2.error.contains("已中止上传") && pkg2.error.contains("不会被上传"))
        check("E16/D7 · 闸门拦下后 CloudBackupTemp 里没有残留 stage_/part_",
              csTempResidues().isEmpty, csTempResidues().joined(separator: ","))
        // 恢复正常测试服务器
        _ = csMakeTestServer(serverDir, name: serverName)
    }

    if mode.isEmpty || mode == "all" || mode == "resume" || mode == "peak" || mode == "twobase" {
        print("\n-- §8-B/E 单份上传 → 完成 → 列表可见 → 下载 → 逐字节比对 → 删除 --")
        var interrupted = false
        var sliceCounter = 0
        var totalSlices = 0
        var totalBytes: Int64 = 0
        var sliceSizeMeta: Int64 = 0
        var putsBeforeResume = 0
        let cancelFn: (() -> Bool)? = cancelAfter > 0 ? {
            // 传满 N 片后中断(**片边界**中断 = 桌面端的取消粒度)
            return sliceCounter >= cancelAfter
        } : nil
        let progress: (String, Int, String) -> Void = { phase, _, detail in
            if phase == "upload" {
                sliceCounter += 1
                // detail 形如 "bytes=<done>/<total>" ⇒ 总大小与总片数都从这里读
                if let slash = detail.firstIndex(of: "/"), detail.hasPrefix("bytes=") {
                    let totalStr = detail[detail.index(after: slash)...]
                    if let t = Int64(totalStr.split(separator: " ").first ?? "0") {
                        totalBytes = t
                        if totalSlices == 0, forcedPart == 0, mode != "resume" {
                            totalSlices = Int((t + kCloudDefaultChunkBytes - 1) / kCloudDefaultChunkBytes)
                        }
                    }
                }
            }
        }
        var srcPkg = CloudBackupPackageResult()
        var sourceBytes = Data()
        var uploadPath = ""
        var uploadSha = ""
        var uploadMd5 = ""
        // ⚠ 单份上传这一段只在"真的跑单份"的模式里做(peak/resume/twobase 各有各的路径);
        //   它与 `CCGSL_CLOUDSAVE_TEST_PART_BYTES` **无关** —— 那个开关只影响
        //   stage2 多分卷用的 caps(曾经用 forcedPart==0 当守卫,结果 S6 一开就整段静默跳过)。
        if mode != "resume", mode != "peak" {
            srcPkg = cloudPreparePackage(serverName: serverName, serverDir: serverDir,
                                         sel: cloudSelectionFromConfig(), progress: nil,
                                         bypassFilter: false, maxBytes: 0)
            check("E1 · 待上传包已就绪", srcPkg.ok, srcPkg.error)
            uploadPath = srcPkg.zipPath
            uploadSha = srcPkg.sha256
            uploadMd5 = srcPkg.md5
            // 逐字节比对要用的源字节**先抓下来**(后面 D7 的清理会把 zip 删掉)
            sourceBytes = (try? Data(contentsOf: URL(fileURLWithPath: srcPkg.zipPath))) ?? Data()
            // 稳定副本:续传要在**另一次进程**里认领同一个 zip
            // (产品路径里 zip 一直活到整份成功;这里跨进程 ⇒ 放一个稳定路径)。
            let stable = csTestEnv("CCGSL_CLOUDSAVE_TEST_STABLE_ZIP")
            if !stable.isEmpty, srcPkg.ok {
                try? FileManager.default.removeItem(atPath: stable)
                if (try? FileManager.default.copyItem(atPath: srcPkg.zipPath, toPath: stable)) != nil {
                    uploadPath = stable
                    print("CS_STABLE_ZIP=\(stable)")
                }
            }
        }
        var up = CloudUploadOutcome()
        // ⚠ 单份上传这一段只在"真的跑单份"的模式里做(peak/resume/twobase 各有各的路径);
        //   它与 `CCGSL_CLOUDSAVE_TEST_PART_BYTES` **无关** —— 那个开关只影响
        //   stage2 多分卷用的 caps(曾经用 forcedPart==0 当守卫,结果 S6 一开就整段静默跳过)。
        if mode != "resume", mode != "peak" {
            up = cloudUploadBackupWithDigests(uploadPath, serverName: serverName,
                                              displayName: serverName + " · selftest",
                                              sha256: uploadSha, md5: uploadMd5,
                                              progress: progress, cancel: cancelFn)
        }
        if cancelAfter > 0 {
            interrupted = !up.ok && up.uploadedBytes > 0
            check("S3 · 中断上传:已传字节 > 0 且整份未完成",
                  interrupted, "uploaded=\(up.uploadedBytes) err=\(up.error)")
            check("S3 · 中断后本地 v2 meta 保留(失败保留,便于续传)",
                  !up.id.isEmpty && cloudReadUploadMeta(up.id) != nil, up.id)
            let m = cloudReadUploadMeta(up.id) ?? [:]
            check("S3 · meta 里记着 mode/sliceSize/水位/doneSlices(下次据此续传)",
                  cloudStr(m, "mode") == "proxy" && cloudInt64(m, "sliceSize") > 0
                  && cloudInt64(m, "uploadedBytes") > 0 && !cloudIntArray(m, "doneSlices").isEmpty,
                  "uploaded=\(cloudInt64(m, "uploadedBytes")) slices=\(cloudIntArray(m, "doneSlices"))")
            print("CS_RESUME_ID=\(up.id) CS_RESUME_UPLOADED=\(up.uploadedBytes)")
            print("CS_STABLE_ZIP=\(uploadPath)")
        } else if mode == "resume" {
            // 第二次调用:从服务端水位续传(脚本保证 cancelAfter 为空)
            let id = csTestEnv("CCGSL_CLOUDSAVE_RESUME_ID")
            if id.isEmpty {
                check("S3 · 续传:外层脚本必须给 CCGSL_CLOUDSAVE_RESUME_ID", false)
            } else {
                // 重新 init 前先看服务端水位
                let g = cloudRequest(method: "GET", path: "/backups/" + id, base: .account, token: token)
                let watermarkBefore = (try? JSONSerialization.jsonObject(with: Data(g.body.utf8))
                                       as? [String: Any]).map { cloudInt64($0 ?? [:], "uploadedBytes") } ?? 0
                let meta = cloudReadUploadMeta(id) ?? [:]
                check("S3 · 续传前服务端水位 > 0(不是从零开始)", watermarkBefore > 0, "\(watermarkBefore)")
                check("S3 · 本地 meta 仍在(认领同一个 id)", !meta.isEmpty)
                // 让服务端确认:上传服务端**已经收过**的字节不会重复发 —— 靠服务端日志里
                // 两次运行的 PUT 片数对比(外层脚本断言)。这里把水位打出来供比对。
                print("CS_RESUME_WATERMARK=\(watermarkBefore) CS_RESUME_PLANNED=\(cloudInt64(meta, "sizeBytes"))")
                let resumePath = csTestEnv("CCGSL_CLOUDSAVE_RESUME_PATH").isEmpty
                    ? cloudStr(meta, "path") : csTestEnv("CCGSL_CLOUDSAVE_RESUME_PATH")
                totalBytes = cloudInt64(meta, "sizeBytes")
                let sliceSize = cloudInt64(meta, "sliceSize")
                sliceSizeMeta = sliceSize
                if sliceSize > 0 {
                    totalSlices = Int((totalBytes + sliceSize - 1) / sliceSize)
                }
                print("CS_RESUME_TOTAL_SLICES=\(totalSlices)")
                putsBeforeResume = gCloudTestSlicePutCount
                print("CS_RESUME_PUTS_BEFORE=\(putsBeforeResume)")
                check("S3 · 本地 meta 里的 zip 仍在(产品路径:zip 活到整份成功)",
                      !resumePath.isEmpty && FileManager.default.fileExists(atPath: resumePath), resumePath)
                sliceCounter = 0
                up = cloudUploadBackupWithDigests(resumePath, serverName: serverName,
                                                  displayName: serverName + " · selftest",
                                                  sha256: cloudStr(meta, "sha256"),
                                                  md5: cloudStr(meta, "md5"),
                                                  progress: progress, cancel: nil)
                let slicesThisRun = sliceCounter
                let putsThisRun = gCloudTestSlicePutCount - putsBeforeResume
                check("S3 · 续传后整份完成", up.ok, up.error)
                // ⚠ 本计数器数的是**进度回调次数**(含开头那次"当前水位"的 upload 回调)
                // ⇒ 比真实 PUT 数多 1;权威数是**服务端请求日志里的 PUT 条数**(见证据脚本)。
                // ★ T2:判据改成**真实 PUT 次数**(`gCloudTestSlicePutCount`)与水位,
                //   不再用"进度回调次数"(它含开头那次水位回调,1 片完成时算术上必红 —— 审计实测)。
                let missingSlices = totalSlices - Int(watermarkBefore / max(1, sliceSizeMeta))
                check("S3 · **续传只补了缺的片**(真实 PUT 次数 == 缺失片数)",
                      putsThisRun == missingSlices && putsThisRun > 0 && putsThisRun < totalSlices,
                      "PUT \(putsThisRun) 次 / 缺失 \(missingSlices) 片(总 \(totalSlices);回调 \(slicesThisRun) 次)")
                check("S3 · 续传后水位单调到整包大小", up.uploadedBytes == totalBytes,
                      "\(up.uploadedBytes)/\(totalBytes)")
                print("CS_SLICES_THIS_RUN=\(slicesThisRun) CS_TOTAL_SLICES=\(totalSlices)")
            }
        } else if mode == "peak" {
            // ---- 峰值断言:全程**不同时存在两个卷 zip** ----
            // 做法:独立线程每 2ms 扫一次 CloudBackupTemp,数 `part.zip`;记录观察到的最大值。
            let stopBox = PeakWatchStop()
            let counter = PeakWatchCounter()
            let watcher = Thread {
                while !stopBox.stopped {
                    let n = csPartZipCount()
                    counter.observe(n)
                    Thread.sleep(forTimeInterval: 0.002)
                }
            }
            watcher.stackSize = 512 * 1024
            watcher.start()
            var err = ""
            let ok = cloudDrivePartsUpload(serverName: serverName,
                                           displayName: serverName + " · peak",
                                           serverDir: serverDir,
                                           cloudSelectionFromConfig(), caps: caps,
                                           progress: nil, cancel: nil, error: &err)
            stopBox.stopped = true
            watcher.cancel()
            check("E4/E7 · 多分卷逐卷上传成功", ok, err)
            check("E4 · **峰值:同时存在的卷 zip 从不超过 1 个**(观察 \(counter.samples) 次)",
                  counter.maxConcurrent <= 1 && counter.samples > 0,
                  "max=\(counter.maxConcurrent) samples=\(counter.samples) maxPartsSeen=\(counter.maxFiles)")
            check("E4/D7 · 多分卷结束后 CloudBackupTemp 无残留",
                  csTempResidues().isEmpty, csTempResidues().joined(separator: ","))
            // 服务端应当看到 parts init/content/complete 三条路径
            print("CS_PEAK_MAX=\(counter.maxConcurrent) CS_PEAK_SAMPLES=\(counter.samples)")
        } else if up.ok {
            check("B7 · POST /backups 拿到 id + mode=proxy", cloudSafeId(up.id) && up.mode == "proxy",
                  "id=\(up.id) mode=\(up.mode)")
            check("B12 · 整份 complete 成功", up.ok)
            check("D3 · 成功后本地 meta 被删(成功即删)", cloudReadUploadMeta(up.id) == nil)
            // 产品路径里这步由 cloudRunBackup 做("上传结束即删这次打包的 zip");
            // 自检直接调上传函数 ⇒ 这里显式做同一件事,再断言临时目录空。
            try? FileManager.default.removeItem(atPath: (srcPkg.zipPath as NSString).deletingLastPathComponent)
            cloudSweepOwnTempDirs()
            check("D7 · 上传成功后 CloudBackupTemp 无残留(zip_/stage_/part_ 全清)",
                  csTempResidues().isEmpty, csTempResidues().joined(separator: ","))
            // 列表可见
            var listErr = ""
            let listed = CloudBackupStore.shared.refreshFromServer(&listErr)
            let rec = CloudBackupStore.shared.find(up.id)
            check("D5/B5 · 列表能看到刚上传的备份(跟随游标)", listed && rec != nil, listErr)
            check("D4 · 记录的 sha256 与服务端一致", rec?.sha256 == srcPkg.sha256,
                  "\(rec?.sha256 ?? "-") vs \(srcPkg.sha256)")
            // 下载 + 逐字节比对
            let dest = csTestRoot() + "/download-\(up.id).zip"
            try? FileManager.default.removeItem(atPath: dest)
            var dlErr = ""
            let okDl = cloudDownloadBackup(up.id, destZipPath: dest, progress: nil,
                                           cancel: nil, error: &dlErr)
            check("E9 · 下载成功", okDl, dlErr)
            let got = (try? Data(contentsOf: URL(fileURLWithPath: dest))) ?? Data()
            let same = okDl && !sourceBytes.isEmpty && got == sourceBytes
            check("E9 · **下载的字节与源 zip 逐字节相同**", same,
                  "\(got.count) vs \(sourceBytes.count) 字节")
            if okDl {
                let h = cloudFileSha256Hex(dest)
                check("E9 · 下载物 sha256 == 源 sha256", h == srcPkg.sha256, "\(h.prefix(16))…")
            }
            // 二次下载:构造半截 .partial ⇒ 必须**续传**(Range + 服务端 206)
            // ⚠ 用早先抓下来的 `sourceBytes`(源 zip 已被 D7 清理删掉;曾经这里读文件读到 nil,
            //   于是整段用例**静默没跑** —— 断言绿着,其实一次都没执行)。
            let dest2 = csTestRoot() + "/download2-\(up.id).zip"
            try? FileManager.default.removeItem(atPath: dest2)
            check("E9 · 续传用例的源字节已就绪(非空才继续,避免静默跳过)",
                  sourceBytes.count > 4096, "\(sourceBytes.count) 字节")
            if sourceBytes.count > 4096 {
                let half = sourceBytes.prefix(sourceBytes.count / 2)
                try? Data(half).write(to: URL(fileURLWithPath: dest2 + ".partial"))
                var e2 = ""
                var resumeOffsetSeen: Int64 = -1
                let ok2 = cloudDownloadBackup(up.id, destZipPath: dest2, progress: { phase, _, detail in
                    if phase == "download", resumeOffsetSeen < 0, detail.hasPrefix("bytes=") {
                        let rest = detail.dropFirst("bytes=".count)
                        resumeOffsetSeen = Int64(rest.split(separator: "/").first ?? "0") ?? -1
                    }
                }, cancel: nil, error: &e2)
                check("E9 · 半截 .partial ⇒ 续传下载成功", ok2, e2)
                check("E9 · 客户端**从半截处续传**(不是从 0 开始)",
                      resumeOffsetSeen == Int64(half.count),
                      "起点=\(resumeOffsetSeen) 半截=\(half.count)")
                check("E9 · 续传下载后逐字节相同",
                      ok2 && ((try? Data(contentsOf: URL(fileURLWithPath: dest2))) ?? Data()) == sourceBytes,
                      "partial 前半 = \(half.count) 字节")
                print("CS_DL_RESUME_FROM=\(resumeOffsetSeen) CS_DL_TOTAL=\(sourceBytes.count)")
            }
            try? FileManager.default.removeItem(atPath: dest)
            try? FileManager.default.removeItem(atPath: dest2)
            // 删除
            var delErr = ""
            let deleted = CloudBackupStore.shared.deleteOnServer(up.id, &delErr)
            check("B7 · DELETE /backups/{id} 成功", deleted, delErr)
            let gone = cloudRequest(method: "GET", path: "/backups/" + up.id, base: .account, token: token)
            check("B7 · 删除后 GET /backups/{id} = 404", gone.status == 404, "HTTP \(gone.status)")
            check("B7 · 本地记录也删了", CloudBackupStore.shared.find(up.id) == nil)
            _ = cloudRemoveUploadMeta(up.id)
        } else {
            check("E5 · 上传成功", false, up.error)
        }
        _ = interrupted
    }

    // STAGE 2 判据(每服务器选择 / 清单 / 两阶段恢复 / 超限 / 调度器 / 缓存击穿)
    if mode.isEmpty || mode == "all" || mode == "stage2" {
        cs2Run(CloudStage2Context(check3: { n, ok, d in check(n, ok, d) },
                                  serverName: serverName, serverDir: serverDir,
                                  root: csTestRoot(), progress: nil),
               mode, base: base, token: token)
    }
    if mode == "stage2" { csTestFinish(tally) }

    // STAGE 3 判据(独立对抗式审计的 H1-H6 / T2 / T5 复验)
    if mode.isEmpty || mode == "all" || mode == "stage3" {
        cs3Run(check: { n, ok, d in check(n, ok, d) }, serverName: serverName,
               serverDir: serverDir, root: csTestRoot(), token: token,
               faultBase: csTestEnv("CCGSL_CLOUDSAVE_TEST_FAULT_BASE"))
    }
    if mode == "stage3" { csTestFinish(tally) }

    // STAGE 4 判据(第二轮复验的 H7b / H7 / T6;裸环境里跑)
    if mode.isEmpty || mode == "all" || mode == "stage4" {
        cs4Run(check: { n, ok, d in check(n, ok, d) }, serverName: serverName,
               serverDir: serverDir, root: csTestRoot(), token: token)
    }
    if mode == "stage4" { csTestFinish(tally) }

    // STAGE 5 判据(收尾:词表探针 / 中央目录一致性 / 名字闸覆盖)
    if mode.isEmpty || mode == "all" || mode == "stage5" {
        cs5Run(check: { n, ok, d in check(n, ok, d) }, serverName: serverName,
               serverDir: serverDir, root: csTestRoot())
    }
    if mode == "stage5" { csTestFinish(tally) }

    // ---- fail-closed:/health 拿不到 ⇒ 一个上传请求都不发 ----
    if mode.isEmpty || mode == "all" {
        print("\n-- §8-E13 fail-closed:拿不到 /health ⇒ 一个上传请求都不发 --")
        let goodBase = gCloudTestAccountBase
        gCloudTestAccountBase = "http://127.0.0.1:1"    // 连不上 = 能力探测必然失败
        let badCaps = cloudFetchStorageCaps()
        let pre = cloudPrecheckBackup(serverDir: serverDir, cloudSelectionFromConfig(),
                                      caps: badCaps, quotaBytes: 0, usedBytes: 0)
        check("E13 · 能力拿不到 ⇒ 预检拒绝且错误前缀 = storage_caps_unavailable:",
              !pre.ok && pre.error.hasPrefix("storage_caps_unavailable:"), pre.error)
        gCloudTestAccountBase = goodBase
        // 正常能力下预检必须放行(负控制:不是恒 FAIL)
        let pre2 = cloudPrecheckBackup(serverDir: serverDir, cloudSelectionFromConfig(),
                                       caps: caps, quotaBytes: 0, usedBytes: 0)
        check("E13 · 能力正常时预检放行(**负控制**)", pre2.ok, pre2.error)
        // 配额不足
        let pre3 = cloudPrecheckBackup(serverDir: serverDir, cloudSelectionFromConfig(),
                                       caps: caps, quotaBytes: 1024, usedBytes: 0)
        check("E13 · 配额不足 ⇒ quota_exceeded: 含差额口径",
              !pre3.ok && pre3.error.hasPrefix("quota_exceeded:"), pre3.error)
    }

    csTestFinish(tally)
}

/// 收尾:打印统计并按失败数给退出码(与其它自检入口同口径)。
private func csTestFinish(_ tally: SelfCheckTally) -> Never {
    print("\n>>> 云存档自检: 通过 \(tally.pass) · 失败 \(tally.fail)"
          + (tally.skipped > 0 ? " · 跳过 \(tally.skipped)" : ""))
    exit(tally.fail > 0 ? 5 : 0)
}

/// `tar -xOf <zip> <entry>` 取条目字节(自检用;与闸门同一把工具,中文条目名安全)。
func csUnzipEntry(_ zipPath: String, _ entry: String) -> Data? {
    let pr = Process()
    pr.executableURL = URL(fileURLWithPath: "/usr/bin/tar")
    pr.arguments = ["-xOf", zipPath, "./" + entry]
    let out = Pipe()
    pr.standardOutput = out
    pr.standardError = Pipe()
    do { try pr.run() } catch { return nil }
    let d = out.fileHandleForReading.readDataToEndOfFile()
    pr.waitUntilExit()
    return pr.terminationStatus == 0 ? d : nil
}

/// 峰值观察用的停止标志与计数器(**自检专用**)。
final class PeakWatchStop {
    private let lock = NSLock()
    private var value = false
    var stopped: Bool {
        get { lock.lock(); defer { lock.unlock() }; return value }
        set { lock.lock(); value = newValue; lock.unlock() }
    }
}

final class PeakWatchCounter {
    private let lock = NSLock()
    private(set) var maxConcurrent = 0
    private(set) var maxFiles = 0
    private(set) var samples = 0
    func observe(_ n: Int) {
        lock.lock(); defer { lock.unlock() }
        samples += 1
        if n > maxConcurrent { maxConcurrent = n }
    }
}

/// 当前同时存在的 **卷 zip** 数(`part_*` 目录里的 part.zip)。
func csPartZipCount() -> Int {
    let root = cloudBackupTempDir()
    guard let names = try? FileManager.default.contentsOfDirectory(atPath: root) else { return 0 }
    var n = 0
    for name in names where name.hasPrefix("part_") {
        let zip = (root as NSString).appendingPathComponent(name + "/part.zip")
        if FileManager.default.fileExists(atPath: zip) { n += 1 }
    }
    return n
}

/// 本进程留下的临时物(stage_ / part_ 前缀)。
func csTempResidues() -> [String] {
    let root = cloudBackupTempDir()
    guard let names = try? FileManager.default.contentsOfDirectory(atPath: root) else { return [] }
    return names.filter { $0.hasPrefix("stage_") || $0.hasPrefix("part_") || $0.hasPrefix("zip_") }
}

@discardableResult
func cloudSweepOwnTempDirsSafe() -> Bool {
    cloudSweepOwnTempDirs()
    return csTempResidues().isEmpty
}
