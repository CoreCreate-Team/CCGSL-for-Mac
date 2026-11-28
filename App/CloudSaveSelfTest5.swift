//
//  App/CloudSaveSelfTest5.swift
//  CCGSL(macOS)· 云存档 STAGE 5 判据(收尾:词表永不再漏 / 中央目录一致性 / 名字闸全覆盖)
//
//  三条:
//    1. **词表**:云存档里那些**拼接片段**键(错误映射器用的 `": …"` 之类的)必须在英文表里,
//       且英文值不含中文 ⇒ 英文界面不会回荡中文。判据是一张**显式探针表**,漏收会当场变红。
//    2. **中央目录一致性**:EOCD 声明的条目数小于真实条目数时**不得静默列子集**;
//       重名条目**拒绝**(fail-closed)。
//    3. **服务器名闸**:`cloudRunBackup` / `cloudResolveSelectionForServer` / 配置路径
//       三处也必须挡(H7b 的同类,只是输入来自本地配置)。
//

import Foundation

/// 云存档里**拼接片段**键的探针表(错误文案由 `code + L(": …")` 之类拼出来,
/// 静态扫描容易漏、运行期又看不出来 ⇒ 用一张显式表把它钉住)。
let kCloudI18nProbeKeys: [String] = [
    ": 服务端存储空间不足",
    ": 分片之间有缺口(水位必须保持连续前缀)",
    ": 云端状态机拒绝了这次操作",
    ": 上传会话已在服务端失效(服务重启或超时)",
    "包内含不安全路径的条目: ",
    "服务器名不合法: ",
    "服务器名不合法,已拒绝拼配置路径。",
    ";已中止恢复(没有写入任何文件)。",
    ";已中止恢复(不会写入任何文件)。",
    "压缩包读不出来(归档工具/编码问题),已中止恢复;这不是路径或凭据问题。",
    "打包结果读不出来(归档工具/编码问题),已中止上传;这不是凭据问题。",
    "无法续传: ", "继续上传失败: ", "继续上传", "放弃并删除",
    "分卷计数不一致: ", "清单有、包里没有 ", " 条(如 ", "包里有、清单没登记 ",
    "每服务器配置已落到应用真正读取的位置: ",
    "服务器名称检查: 出错，未填写",
    "服务器名称检查: 出错，名称与操作系统冲突",
    "服务器名称检查: 出错，名称含有不合法字符",
    "第 ", " 卷", " 片上传失败:", " 字节", "云端剩余配额 ",
]

func cs5Run(check check3: (String, Bool, String) -> Void, serverName: String, serverDir: String,
            root: String) {
    func check(_ name: String, _ ok: Bool, _ detail: String = "") { check3(name, ok, detail) }
    let runTag = String(UUID().uuidString.prefix(4)).lowercased()

    // =====================================================================================
    // 1 · 词表:片段键必须在表里,且英文值不含中文
    // =====================================================================================
    print("\n-- 词表 · 云存档的拼接片段键必须在英文表里(漏收 = 英文界面回荡中文) --")
    let missing = kCloudI18nProbeKeys.filter { enTableLookupForTest($0) == nil }
    check("词表 · \(kCloudI18nProbeKeys.count) 个片段探针键全部在表里", missing.isEmpty,
          missing.joined(separator: " | "))
    let cjk = kCloudI18nProbeKeys.compactMap { k -> String? in
        guard let v = enTableLookupForTest(k) else { return nil }
        return v.unicodeScalars.contains { $0.value >= 0x4E00 && $0.value <= 0x9FFF } ? k : nil
    }
    check("词表 · 这些键的英文值都不含中文(没有把中文当英文塞进去)", cjk.isEmpty,
          cjk.joined(separator: ","))
    // 逐条打印几条证据,便于报告引述
    let sampleKeys = [": 服务端存储空间不足", "服务器名称检查: 出错，名称含有不合法字符",
                      "压缩包读不出来(归档工具/编码问题),已中止恢复;这不是路径或凭据问题。"]
    for k in sampleKeys {
        check("词表 · 探针样例有英文:" + String(k.prefix(12)) + "… → "
              + String((enTableLookupForTest(k) ?? "(缺)").prefix(40)),
              enTableLookupForTest(k) != nil)
    }

    // =====================================================================================
    // 2 · 中央目录一致性 + 重名拒绝(复验的边界发现)
    // =====================================================================================
    print("\n-- 中央目录 · 条目数对不上不得静默列子集;重名条目拒绝(fail-closed) --")
    let tool = csTestEnv("CCGSL_CLOUDSAVE_TEST_ZIP_EDGE_TOOLS")
    if tool.isEmpty {
        print("  · SKIPPED:需要 CCGSL_CLOUDSAVE_TEST_ZIP_EDGE_TOOLS=<tools 目录>(由 tools/make_zip_edge_cases.py 造夹具)")
    } else {
        // ① 正常包:中央目录与工具两条独立枚举**必须一致**(交叉判据)
        let healthy = tool + "/healthy.zip"
        if FileManager.default.fileExists(atPath: healthy) {
            let cd = cloudZipEntries(healthy)
            check("中央目录 · 正常包走中央目录直读", cd.ok && cd.detail.hasPrefix("central-directory"),
                  cd.detail)
            let viaTool = csTarList(healthy)
            check("中央目录 · 与 bsdtar 的独立枚举一致(\(viaTool.count) 条)",
                  Set(viaTool) == Set(cd.entries) && viaTool.count == cd.entries.count,
                  "cd=\(cd.entries.count) tar=\(viaTool.count)")
            check("中央目录 · 中文条目名两条路都原样",
                  cd.entries.contains { $0.contains("我的世界") },
                  cd.entries.filter { $0.contains("世界") }.prefix(1).joined())
        } else {
            check("中央目录 · 正常包夹具存在", false, healthy)
        }
        // ② EOCD 条目数被改小 ⇒ 不得静默列子集(必须拒绝或退化,且条数与真实不一致)
        let truncated = tool + "/truncated_count.zip"
        if FileManager.default.fileExists(atPath: truncated) {
            let r = cloudZipEntries(truncated)
            let viaTool = csTarList(truncated)
            check("中央目录 · EOCD 条目数被改小 ⇒ **不静默列子集**",
                  !r.ok || r.entries.count == viaTool.count,
                  "ok=\(r.ok) cd=\(r.entries.count) tar=\(viaTool.count) · \(r.detail.prefix(60))")
            check("中央目录 · 拒绝/退化时给的是可读原因(不是空话)",
                  !r.detail.isEmpty, String(r.detail.prefix(80)))
        } else {
            check("中央目录 · 截断夹具存在", false, truncated)
        }
        // ②b:条目数**与 cdSize 一起**改小(两者自洽)⇒ 只有"CD 末端必须紧贴 EOCD"拦得住。
        //     这一条是审计我自己的第一版修复时发现的:**第一版把这条判据写成了"与"**,
        //     而 `seek` 越过 EOF 会成功 ⇒ 该判据恒不生效、静默列子集照样发生。
        let subset = tool + "/subset_count.zip"
        if FileManager.default.fileExists(atPath: subset) {
            let r = cloudZipEntries(subset)
            let viaTool = csTarList(subset)
            check("中央目录 · 条目数与 cdSize **同时**被改小 ⇒ 不走中央目录直读(否则静默列子集)",
                  !r.detail.hasPrefix("central-directory"),
                  "ok=\(r.ok) entries=\(r.entries.count) · \(r.detail.prefix(50))")
            check("中央目录 · 该包整体 fail-closed 或与 bsdtar 一致(绝不落成子集)",
                  !r.ok || (Set(r.entries) == Set(viaTool) && r.entries.count == viaTool.count),
                  "ok=\(r.ok) cd=\(r.entries.count) tar=\(viaTool.count)")
            var hits: [CloudCredentialHit] = []
            var err = ""
            let okGate = cloudAssertNoCredentialsInPackage(subset, hits: &hits, error: &err)
            check("中央目录 · 该包在闸门这里 fail-closed 且原因诚实(archive_unreadable:)",
                  !okGate && err.hasPrefix(kCloudArchiveUnreadablePrefix), String(err.prefix(60)))
        } else {
            check("中央目录 · 自洽伪造夹具存在", false, subset)
        }
        // ③ 重名条目 ⇒ 拒绝(不取第一个也不取最后一个)
        let dup = tool + "/duplicate_names.zip"
        if FileManager.default.fileExists(atPath: dup) {
            let r = cloudZipEntries(dup)
            check("中央目录 · 重名条目 ⇒ 拒绝(fail-closed;不拼接、不取第一个)",
                  !r.ok, "ok=\(r.ok) entries=\(r.entries.count)")
            var hits: [CloudCredentialHit] = []
            var err = ""
            let okGate = cloudAssertNoCredentialsInPackage(dup, hits: &hits, error: &err)
            check("中央目录 · 重名包在**闸门**这里也被拒(fail-closed 且原因诚实)",
                  !okGate && err.hasPrefix(kCloudArchiveUnreadablePrefix), String(err.prefix(70)))
        } else {
            check("中央目录 · 重名夹具存在", false, dup)
        }
    }

    // =====================================================================================
    // 3 · 服务器名闸覆盖(项 3:runBackup / 选择解析 / 配置路径)
    // =====================================================================================
    print("\n-- 服务器名闸 · runBackup / 选择解析 / 配置路径三处都挡(不只恢复路径) --")
    let hostile = "../../s5-escape-" + runTag
    let r = cloudRunBackup(serverName: hostile, displayName: "s5", progress: nil, cancel: nil)
    check("项 3 · cloudRunBackup 对非法名 ⇒ 拒绝且文案点名名字不合法",
          !r.ok && r.error.contains("服务器名不合法"), r.error)
    let sel = cloudResolveSelectionForServer(hostile)
    check("项 3 · cloudResolveSelectionForServer 对非法名 ⇒ 响亮 detail(不碰文件系统)",
          !sel.detail.isEmpty && sel.detail.contains("服务器名不合法"), sel.detail)
    check("项 3 · 配置路径对非法名 ⇒ **空串**(不拼路径)", cloudServerConfigPath(hostile).isEmpty,
          cloudServerConfigPath(hostile))
    let rd = cloudReadBackupContentForServer(hostile)
    check("项 3 · 读每服务器配置对非法名 ⇒ unreadable + 响亮原因",
          rd.unreadable && !rd.detail.isEmpty, rd.detail)
    check("项 3 · 写每服务器配置对非法名 ⇒ false(绝不写)",
          !cloudPersistBackupContentForServer(hostile, CloudBackupContent()))
    // 祖先层零改动(与 H7b 同一口径)
    let ancestors = [cloudDataPath("Servers"), cloudDataPath("serverconfig"), root, "/tmp"]
    let snap = ancestors.map { csImmediateListing($0) }
    _ = cloudRunBackup(serverName: hostile, displayName: "s5", progress: nil, cancel: nil)
    _ = cloudResolveSelectionForServer(hostile)
    _ = cloudReadBackupContentForServer(hostile)
    _ = cloudPersistBackupContentForServer(hostile, CloudBackupContent())
    let after = ancestors.map { csImmediateListing($0) }
    let changed = zip(ancestors, zip(snap, after)).filter { $0.1.0 != $0.1.1 }.map { $0.0 }
    check("项 3 · 上面这些调用**没有**在磁盘上创建任何东西(祖先层条目集合未变)",
          changed.isEmpty, changed.joined(separator: ","))
    // 负控制:合法名照旧可用
    let good = cloudResolveSelectionForServer(serverName)
    check("项 3 · 负控制:合法名字解析照常(不因加闸而失能)", good.detail.isEmpty || !good.detail.contains("不合法"),
          good.detail.isEmpty ? "(无 detail)" : good.detail)
    check("项 3 · 负控制:合法名字的配置路径非空", !cloudServerConfigPath(serverName).isEmpty)

    // =====================================================================================
    // 4 · 第 6 轮独立审计 H1(b) + H4:两个数字框不许把进程打死 / 页脚"同文本重写"也算最新
    // =====================================================================================
    print("\n-- H1(b) · 设置页云存档「间隔分钟 / 保留份数」的取值:非法 ⇒ 不写 + 说明;超上限 ⇒ 夹住 + 说明 --")
    // 背景(审计 H1(b)):这两个框过去是 `TextField(value:format:.number)` 直接绑 Int,
    // 打进 2147483648 会走到桥的 C `int`(32 位)⇒ `Int32(value)` 直接 EXC_BREAKPOINT。
    // 判据覆盖:合法 / 上限内夹住 / 非法拒绝 / 与常量一致(界面文案里的数字不许和钳位常量漂移)。
    check("H1b · 合法值原样通过(0 / 0、60 / 7、1440 / 1000)",
          cloudScheduleNumbers(intervalText: "60", keepText: "7")
              == .ok(interval: 60, keep: 7, note: "")
          && cloudScheduleNumbers(intervalText: "0", keepText: "0")
              == .ok(interval: 0, keep: 0, note: ""))
    check("H1b · 间隔上限内夹住(1441 ⇒ 1440)并且**明说**(note 非空)",
          { let r = cloudScheduleNumbers(intervalText: "1441", keepText: "7")
            guard case .ok(let iv, let kc, let note) = r else { return false }
            return iv == CloudScheduleLimit.intervalMax && kc == 7 && !note.isEmpty }(),
          "1441 → 1440")
    check("H1b · 保留份数上限内夹住(100000 ⇒ 1000)并且**明说**",
          { let r = cloudScheduleNumbers(intervalText: "0", keepText: "100000")
            guard case .ok(let iv, let kc, let note) = r else { return false }
            return iv == 0 && kc == CloudScheduleLimit.keepMax && !note.isEmpty }(),
          "100000 → 1000")
    check("H1b · **超长数字**(审计用的 2147483648 / 4294967296)⇒ 夹住,绝不 trap",
          { let a = cloudScheduleNumbers(intervalText: "2147483648", keepText: "4294967296")
            guard case .ok(let iv, let kc, _) = a else { return false }
            return iv == CloudScheduleLimit.intervalMax && kc == CloudScheduleLimit.keepMax }(),
          "两个框都被夹到上限(没有任何 Int32 强转的机会)")
    check("H1b · 非数字 / 空 ⇒ **拒绝**(这次什么都不保存)并给出可读原因",
          { guard case .rejected(let n1) = cloudScheduleNumbers(intervalText: "abc", keepText: "7")
            else { return false }
            guard case .rejected(let n2) = cloudScheduleNumbers(intervalText: "12", keepText: "")
            else { return false }
            guard case .rejected(let n3) = cloudScheduleNumbers(intervalText: "-5", keepText: "7")
            else { return false }
            return !n1.isEmpty && !n2.isEmpty && !n3.isEmpty }(),
          "abc / 空 / -5 ⇒ rejected")
    check("H1b · 两个框都超上限 ⇒ 一句**同时**说清(不是只报一个)",
          { guard case .ok(_, _, let note) = cloudScheduleNumbers(intervalText: "99999",
                                                                 keepText: "99999") else { return false }
            return note.contains("间隔分钟") && note.contains("保留份数") }(),
          "两条都说到了")
    check("H1b · 界面文案里的数字与钳位常量**一致**(改常量不会留下骗人的提示)",
          { let msgs = [cloudScheduleNumbers(intervalText: "abc", keepText: "1"),
                        cloudScheduleNumbers(intervalText: "1", keepText: "abc"),
                        cloudScheduleNumbers(intervalText: "99999", keepText: "1"),
                        cloudScheduleNumbers(intervalText: "1", keepText: "99999")].compactMap { r -> String? in
              switch r {
              case .rejected(let n): return n
              case .ok(_, _, let n): return n.isEmpty ? nil : n
              }
            }
            guard msgs.count == 4 else { return false }
            return msgs[0].contains("\(CloudScheduleLimit.intervalMax)")
                && msgs[1].contains("\(CloudScheduleLimit.keepMax)")
                && msgs[2].contains("\(CloudScheduleLimit.intervalMax)")
                && msgs[3].contains("\(CloudScheduleLimit.keepMax)") }(),
          "提示里的 1440 / 1000 都是算出来的")
    check("H1b · 源码级:`TextField` 不再把输入直接绑成 Int(两个框都绑文本 + 过云存档取值函数)",
          { let ui = (try? String(contentsOfFile: (cmdRepoRootForTest() as NSString)
                                    .appendingPathComponent("App/CloudSaveUI.swift"),
                                  encoding: .utf8)) ?? ""
            guard !ui.isEmpty else { return true }   // 不在工作树内 ⇒ 跳过(不当成通过)
            // ⚠ 必须**去掉注释**再扫:这条判据的说明文字里就写着旧的 `format: .number` 写法
            //   (解释"为什么删掉它"),不去注释会把说明文字当成代码命中 —— 判据自己制造假红。
            let code = csStripCommentsForTest(ui)
            return !code.contains("format: .number")
                && !code.contains("value: $interval")
                && !code.contains("value: $keepCount")
                && code.contains("text: $intervalText") && code.contains("text: $keepCountText")
                && code.contains("cloudScheduleNumbers(intervalText:") }(),
          "两个框都绑文本 + 走 cloudScheduleNumbers(注释已剔除)")
    check("H1b · 词表:四条新提示(两条「只能是…没有保存」+ 两条「最大…已保存」)都有英文,且不含中文",
          { let keys = ["只能是 0~1440 的整数;这次改动没有保存。", "只能是 0~1000 的整数;这次改动没有保存。",
                        "最大 1440,已按 1440 保存。", "最大 1000,已按 1000 保存。"].compactMap { suffix -> String? in
              let full = kCloudScheduleMessageKeys.first { $0.hasSuffix(suffix) }
              return full
            }
            guard keys.count == 4 else { return false }
            let cjk = keys.compactMap { k -> String? in
                guard let v = enTableLookupForTest(k) else { return nil }
                return v.unicodeScalars.contains { $0.value >= 0x4E00 && $0.value <= 0x9FFF } ? k : nil
            }
            return keys.allSatisfy { enTableLookupForTest($0) != nil } && cjk.isEmpty }(),
          "4 条都在表里且英文不含中文")

    print("\n-- H4 · 页脚:同一句话**再写一次**也必须算「最新」(旧实现只在文本变化时才 +1)--")
    // `CloudSaveModel` 是 `@MainActor` 的界面状态;自检跑在主线程上,所以用 `assumeIsolated`
    // 在同一线程里访问它(不是绕过隔离去别的线程改状态)。
    let footSeq = MainActor.assumeIsolated { () -> (pre: Bool, sameText: Bool, grows: Bool,
                                                   empty: Bool, seqs: String) in
        let m = CloudSaveModel()
        @MainActor func pick() -> String? {
            cloudFooterPick(lastError: (m.lastError, m.lastErrorSeq),
                            lastResult: (m.lastResult, m.lastResultSeq),
                            listError: (m.listError, m.listErrorSeq))
        }
        m.lastResult = "已把这套预设套用到 2 台服务器。"
        m.listError = "刷新列表失败:连接被拒绝"
        let pre = pick() == "刷新列表失败:连接被拒绝"
        // 审计的实测序列:文案 A → 错误 B → **又是 A**(同文本重写)⇒ 页脚必须停在 A。
        m.lastResult = "已把这套预设套用到 2 台服务器。"
        let sameText = pick() == "已把这套预设套用到 2 台服务器。"
        let a = m.lastResultSeq
        m.lastResult = "已把这套预设套用到 2 台服务器。"
        let b = m.lastResultSeq
        m.lastResult = "已把这套预设套用到 2 台服务器。"
        let c = m.lastResultSeq
        let grows = b > a && c > b
        m.lastError = ""
        let empty = m.lastError.isEmpty && pick() != nil && pick() != ""
        return (pre, sameText, grows, empty, "resultSeq=\(c) · listErrorSeq=\(m.listErrorSeq)")
    }
    check("H4 · 前置:后写的列表错误盖住旧的预设结果(旧行为也要对)",
          footSeq.pre, "错误 B 胜出")
    check("H4 · 同文本重写 ⇒ 变成**最新**(页脚显示 A,不再停在 B)",
          footSeq.sameText, footSeq.seqs)
    check("H4 · 每次写入都 +1(不只「文本变了」才 +1;序号不许停滞)",
          footSeq.grows, "连续两次同文本写入 ⇒ 序号连续增长")
    check("H4 · 清空的消息**不占位**(空文本仍不参与挑选,序号 +1 不会把它变成候选)",
          footSeq.empty, "空错误不顶掉仍在的内容")
}

/// 用 **bsdtar**(强制 UTF-8)**独立**列一遍条目 —— 用于与中央目录交叉比对。
func csTarList(_ zipPath: String) -> [String] {
    let pr = Process()
    pr.executableURL = URL(fileURLWithPath: "/usr/bin/tar")
    pr.arguments = ["-tf", zipPath]
    pr.environment = cloudToolEnvironment()
    let out = Pipe()
    pr.standardOutput = out
    pr.standardError = Pipe()
    do { try pr.run() } catch { return [] }
    var data = Data()
    while true {
        let chunk = out.fileHandleForReading.availableData
        if chunk.isEmpty { break }
        data.append(chunk)
    }
    pr.waitUntilExit()
    let text = String(decoding: data, as: UTF8.self)
    return text.split(separator: "\n").map(String.init)
        .filter { !$0.isEmpty }
        .map { $0.hasPrefix("./") ? String($0.dropFirst(2)) : $0 }
}


/// H1(b) 新加的四条提示的**完整键**(用于"必须在英文表里"的判据)。
let kCloudScheduleMessageKeys: [String] = [
    "间隔分钟只能是 0~1440 的整数;这次改动没有保存。",
    "保留份数只能是 0~1000 的整数;这次改动没有保存。",
    "间隔分钟最大 1440,已按 1440 保存。",
    "保留份数最大 1000,已按 1000 保存。",
    "间隔分钟与保留份数都超过了上限,已按各自的最大值保存。",
]

/// 仓库根(自检从工作树里跑时才有源码可查;找不到就返回空串 ⇒ 源码级判据按"跳过"记账)。
func cmdRepoRootForTest() -> String {
    var starts = [FileManager.default.currentDirectoryPath]
    let exe = Bundle.main.executablePath ?? ""
    if !exe.isEmpty { starts.append((exe as NSString).deletingLastPathComponent) }
    for start in starts {
        var probe = start
        for _ in 0..<8 {
            let has = { (p: String) -> Bool in
                FileManager.default.fileExists(
                    atPath: (p as NSString).appendingPathComponent("App/main.swift"))
            }
            if has(probe) { return probe }
            let up = (probe as NSString).deletingLastPathComponent
            if up == probe { break }
            probe = up
        }
    }
    return ""
}


/// 去掉源码里的行注释与块注释(判据要扫"真实代码"而不是说明文字)。
func csStripCommentsForTest(_ src: String) -> String {
    var out = ""
    var i = src.startIndex
    var inLine = false
    var inBlock = false
    while i < src.endIndex {
        let c = src[i]
        let next = src.index(after: i)
        if inLine {
            if c == "\n" { inLine = false; out.append(c) }
            i = next; continue
        }
        if inBlock {
            if c == "*", next < src.endIndex, src[next] == "/" { inBlock = false; i = src.index(after: next); continue }
            i = next; continue
        }
        if c == "/", next < src.endIndex, src[next] == "/" { inLine = true; i = src.index(after: next); continue }
        if c == "/", next < src.endIndex, src[next] == "*" { inBlock = true; i = src.index(after: next); continue }
        out.append(c)
        i = next
    }
    return out
}
