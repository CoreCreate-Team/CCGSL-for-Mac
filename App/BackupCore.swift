import Foundation

enum ServerBackupScope {
    case saves
    case wholeServer
}

/// taskID == nil 表示没开始(原因写在 message 里)
struct BackupStart {
    var taskID: UUID? = nil
    var message: String = ""
}

enum BackupDirResolution: Equatable {
    case ok(String)        // 绝对路径(此刻不一定已存在)
    case error(String)     // 面向用户的原因(不静默兜底)
}

/// 纯函数:配置 + 数据根 → 期望路径。
/// 相对路径明确报错(不猜、不落到当前工作目录 —— 落下去用户就"找不到备份")。
func resolveBackupDirectory(configured: String, dataRoot: String) -> BackupDirResolution {
    let raw = configured.trimmingCharacters(in: .whitespacesAndNewlines)
    if raw.isEmpty {
        guard !dataRoot.trimmingCharacters(in: .whitespacesAndNewlines).isEmpty else {
            return .error(L("还没选备份目录,应用的默认位置也读不到,无法确定备份位置"))
        }
        return .ok((dataRoot as NSString).appendingPathComponent("Backups"))
    }
    let expanded = (raw as NSString).expandingTildeInPath
    guard expanded.hasPrefix("/") else {
        return .error(L("备份目录要填绝对路径(例如 /Users/你的名字/Backups)"))
    }
    return .ok(expanded)
}

/// 返回 nil = 可用;否则是面向用户的原因(三种失败都要说话,不静默失败)。
func ensureBackupDirectory(_ path: String) -> String? {
    let fm = FileManager.default
    var isDir: ObjCBool = false
    if fm.fileExists(atPath: path, isDirectory: &isDir) {
        guard isDir.boolValue else { return L("这个位置是一个文件,不是文件夹:") + path }
    } else {
        do {
            try fm.createDirectory(atPath: path, withIntermediateDirectories: true)
        } catch {
            return L("建不了备份目录:") + path + "(" + error.localizedDescription + ")"
        }
    }
    // 真写一个探针文件:只读挂载 / ACL 只读时 isWritableFile 会误报可写。
    let probe = (path as NSString).appendingPathComponent(".ccgsl-write-probe")
    do {
        try Data([0x30]).write(to: URL(fileURLWithPath: probe))
        try? fm.removeItem(atPath: probe)
    } catch {
        return L("备份目录写不进东西:") + path + "(" + error.localizedDescription + ")"
    }
    return nil
}

/// 备份位置是否落在服务器目录里(否则整目录备份会把自己一起打包进去)
func backupDirInsideServer(_ backupDir: String, serverDir: String) -> Bool {
    let b = URL(fileURLWithPath: backupDir).standardizedFileURL.path
    let s = URL(fileURLWithPath: serverDir).standardizedFileURL.path
    guard !b.isEmpty, !s.isEmpty else { return false }
    return b == s || b.hasPrefix(s.hasSuffix("/") ? s : s + "/")
}

/// 读 server.properties 的 level-name;缺键 / 空值 / 读不到 → "world"
func levelNameOfServer(_ serverDir: String) -> String {
    let path = (serverDir as NSString).appendingPathComponent("server.properties")
    guard let text = try? String(contentsOfFile: path, encoding: .utf8) else { return "world" }
    for line in text.split(separator: "\n") {
        let s = line.trimmingCharacters(in: .whitespaces)
        guard !s.hasPrefix("#"), let eq = s.firstIndex(of: "=") else { continue }
        let key = s[s.startIndex..<eq].trimmingCharacters(in: .whitespaces)
        guard key == "level-name" else { continue }
        let value = s[s.index(after: eq)...].trimmingCharacters(in: .whitespaces)
        return value.isEmpty ? "world" : value
    }
    return "world"
}

/// 该收进备份的存档目录(**纯判定**):level-name + 维度目录。
/// 只收真实存在的**目录**,顺序固定(主世界 → 下界 → 末地);同名文件不收。
func backupSaveDirs(serverDir: String, levelName: String? = nil) -> [String] {
    let inferred = levelName ?? levelNameOfServer(serverDir)
    let level = inferred.isEmpty ? "world" : inferred
    var out: [String] = []
    for sub in [level, level + "_nether", level + "_the_end"] {
        var isDir: ObjCBool = false
        let full = (serverDir as NSString).appendingPathComponent(sub)
        guard FileManager.default.fileExists(atPath: full, isDirectory: &isDir), isDir.boolValue else { continue }
        out.append(sub)
    }
    return out
}

/// 递归数文件个数(进度百分比用;软链接不跟随,否则存档里的链接会把进度算飞)
func countFilesRecursive(_ path: String) -> Int {
    let fm = FileManager.default
    guard let en = fm.enumerator(atPath: path) else { return 0 }
    var n = 0
    for case let item as String in en {
        let full = (path as NSString).appendingPathComponent(item)
        var isDir: ObjCBool = false
        if fm.fileExists(atPath: full, isDirectory: &isDir), !isDir.boolValue { n += 1 }
    }
    return n
}

/// ISO8601 时间戳(冒号换短横,文件名在访达里安全)
func backupStamp(_ date: Date = Date()) -> String {
    ISO8601DateFormatter().string(from: date).replacingOccurrences(of: ":", with: "-")
}

func backupZipName(serverName: String, scope: ServerBackupScope, stamp: String) -> String {
    scope == .saves ? "\(serverName)-saves-\(stamp).zip" : "\(serverName)-\(stamp).zip"
}

struct ServerBackupResult {
    var ok = false
    var error = ""          // 失败原因(面向用户);成功为空
    var zipPath = ""
    var backupDir = ""
    var bytes: Int64 = 0
    var fileCount = 0
    var members: [String] = []
    var seconds: Double = 0
}

/// 跑一次备份:progress 回调是 (百分比, 正在打包的目录名)。
/// 返回前一定已落盘,或已给出失败原因。
func runServerBackup(serverName: String, serverDir: String, scope: ServerBackupScope,
                     configuredDir: String, dataRoot: String, stamp: String,
                     progress: ((Double, String) -> Void)? = nil) -> ServerBackupResult {
    var r = ServerBackupResult()
    let t0 = Date()

    switch resolveBackupDirectory(configured: configuredDir, dataRoot: dataRoot) {
    case .error(let why):
        r.error = why
        return r
    case .ok(let dir):
        if let why = ensureBackupDirectory(dir) {
            r.error = why
            return r
        }
        r.backupDir = dir
    }
    if backupDirInsideServer(r.backupDir, serverDir: serverDir) {
        r.error = L("备份目录不能放在这台服务器的目录里面(备份会连同自己一起打包):") + r.backupDir
        return r
    }

    switch scope {
    case .saves:
        let dirs = backupSaveDirs(serverDir: serverDir)
        guard !dirs.isEmpty else {
            r.error = L("没有找到存档目录(这台服务器可能还没生成过世界)")
            return r
        }
        r.members = dirs
    case .wholeServer:
        r.members = ["."]
    }

    // 打 zip:调用方负责放到后台线程(别占界面)
    let zipPath = (r.backupDir as NSString).appendingPathComponent(
        backupZipName(serverName: serverName, scope: scope, stamp: stamp))
    r.zipPath = zipPath
    if FileManager.default.fileExists(atPath: zipPath) {
        r.error = L("同一次备份已经存在,没有覆盖:") + zipPath
        return r
    }
    let total = max(1, r.members.reduce(0) { $0 + countFilesRecursive((serverDir as NSString).appendingPathComponent($1)) })
    var done = 0
    for member in r.members {
        let pr = Process()
        pr.executableURL = URL(fileURLWithPath: "/usr/bin/zip")
        pr.arguments = ["-qr", zipPath, member]
        pr.currentDirectoryURL = URL(fileURLWithPath: serverDir)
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
            let detail = raw.trimmingCharacters(in: .whitespacesAndNewlines)
            try? FileManager.default.removeItem(atPath: zipPath)
            r.error = L("备份失败(打包退出码 ") + "\(pr.terminationStatus))"
                + (detail.isEmpty ? "" : ":" + String(detail.prefix(160)))
            return r
        }
        done += countFilesRecursive((serverDir as NSString).appendingPathComponent(member))
        progress?(min(0.99, Double(done) / Double(total)), member)
    }

    // 落盘核对:文件真在、真不是 0 字节,才叫成功
    guard let attrs = try? FileManager.default.attributesOfItem(atPath: zipPath),
          let size = attrs[.size] as? Int64 else {
        r.error = L("备份文件没有落盘:") + zipPath
        return r
    }
    guard size > 0 else {
        r.error = L("备份文件是空的(0 字节),没有当成成功:") + zipPath
        return r
    }
    r.ok = true
    r.bytes = size
    r.fileCount = r.members.reduce(0) { $0 + countFilesRecursive((serverDir as NSString).appendingPathComponent($1)) }
    r.seconds = Date().timeIntervalSince(t0)
    progress?(1.0, "")
    return r
}

/// 列出 zip 里的条目(unzip -Z1;自检/取证用)
func zipEntries(_ zipPath: String) -> [String] {
    let pr = Process()
    pr.executableURL = URL(fileURLWithPath: "/usr/bin/unzip")
    pr.arguments = ["-Z1", zipPath]
    let out = Pipe()
    pr.standardOutput = out
    pr.standardError = Pipe()
    do { try pr.run() } catch { return [] }
    pr.waitUntilExit()
    let data = out.fileHandleForReading.readDataToEndOfFile()
    return (String(data: data, encoding: .utf8) ?? "").split(separator: "\n").map(String.init)
}
