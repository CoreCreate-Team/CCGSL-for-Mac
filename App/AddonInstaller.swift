import Foundation
import CryptoKit
import Darwin

struct AddonBatchItem {
    let requirement: AddonRequirement
    let directory: String
    let mc: String
    let loader: String
}

struct AddonInstallResult {
    var installed = [String]()
    var existing = [String]()
}

private struct AddonInstallError: LocalizedError {
    let errorDescription: String?
    init(_ message: String) { errorDescription = message }
}

private struct AddonFileStamp: Equatable {
    let device: dev_t
    let inode: ino_t
    let type: mode_t
    let bytes: off_t
    let modified: timespec
    let changed: timespec

    init(_ st: stat) {
        device = st.st_dev
        inode = st.st_ino
        type = st.st_mode & S_IFMT
        bytes = st.st_size
        modified = st.st_mtimespec
        changed = st.st_ctimespec
    }

    static func == (a: Self, b: Self) -> Bool {
        a.sameFile(b) && a.type == b.type && a.bytes == b.bytes
            && a.modified.tv_sec == b.modified.tv_sec && a.modified.tv_nsec == b.modified.tv_nsec
            && a.changed.tv_sec == b.changed.tv_sec && a.changed.tv_nsec == b.changed.tv_nsec
    }

    func sameFile(_ other: Self?) -> Bool { device == other?.device && inode == other?.inode }

    func stillPublished(_ other: Self?) -> Bool {
        sameFile(other) && bytes == other?.bytes && modified.tv_sec == other?.modified.tv_sec
            && modified.tv_nsec == other?.modified.tv_nsec
    }

    static func at(_ url: URL) throws -> Self? {
        var st = stat()
        if lstat(url.path, &st) == 0 { return Self(st) }
        if errno == ENOENT { return nil }
        throw POSIXError(POSIXErrorCode(rawValue: errno) ?? .EIO)
    }
}

private func addonSHA1(_ url: URL) throws -> String {
    let fd = open(url.path, O_RDONLY | O_NOFOLLOW | O_NONBLOCK)
    guard fd >= 0 else { throw POSIXError(POSIXErrorCode(rawValue: errno) ?? .EIO) }
    let handle = FileHandle(fileDescriptor: fd, closeOnDealloc: true)
    var st = stat()
    guard fstat(fd, &st) == 0, st.st_mode & S_IFMT == S_IFREG else {
        throw AddonInstallError(url.lastPathComponent + " · " + L("无法核对安装文件。"))
    }
    var hasher = Insecure.SHA1()
    while let part = try handle.read(upToCount: 1 << 20), !part.isEmpty { hasher.update(data: part) }
    return hasher.finalize().map { String(format: "%02x", $0) }.joined()
}

private func addonManifestIDs(_ jar: URL, directory: String) -> Set<String> {
    func text(_ entry: String) -> String {
        String(cString: ccgsl_addon_manifest(jar.path, entry))
    }
    func json(_ entry: String) -> [String: Any] {
        (try? JSONSerialization.jsonObject(with: Data(text(entry).utf8)) as? [String: Any]) ?? [:]
    }
    func capture(_ pattern: String, _ input: String) -> Set<String> {
        guard let regex = try? NSRegularExpression(pattern: pattern) else { return [] }
        let string = input as NSString
        return Set(regex.matches(in: input, range: NSRange(location: 0, length: string.length)).map {
            string.substring(with: $0.range(at: 1)).lowercased()
        })
    }
    if directory == "plugins" {
        for entry in ["plugin.yml", "paper-plugin.yml", "bungee.yml"] {
            let ids = capture(#"(?im)^name[ \t]*:[ \t]*["']?([\w.-]+)"#, text(entry))
            if !ids.isEmpty { return ids }
        }
        if let id = json("velocity-plugin.json")["id"] as? String { return [id.lowercased()] }
    } else {
        if let id = json("fabric.mod.json")["id"] as? String { return [id.lowercased()] }
        if let quilt = json("quilt.mod.json")["quilt_loader"] as? [String: Any],
           let id = quilt["id"] as? String { return [id.lowercased()] }
        for entry in ["META-INF/neoforge.mods.toml", "META-INF/mods.toml"] {
            // Only declarations in [[mods]] describe the jar. Other modId keys refer to dependencies.
            var declaring = false
            var ids = Set<String>()
            for line in text(entry).components(separatedBy: .newlines) {
                let stripped = line.trimmingCharacters(in: .whitespaces)
                if stripped.hasPrefix("[") {
                    declaring = stripped.range(of: #"^\[\[\s*mods\s*\]\](?:\s*#.*)?$"#, options: .regularExpression) != nil
                } else if declaring, stripped.hasPrefix("modId") {
                    ids.formUnion(capture(#"^modId\s*=\s*["']([A-Za-z0-9_.-]+)["']"#, stripped))
                }
            }
            if !ids.isEmpty { return ids }
        }
        if let legacy = try? JSONSerialization.jsonObject(with: Data(text("mcmod.info").utf8)) {
            let mods = (legacy as? [[String: Any]]) ?? ((legacy as? [String: Any])?["modList"] as? [[String: Any]])
            return Set((mods ?? []).compactMap { ($0["modid"] as? String)?.lowercased() })
        }
    }
    return []
}

private struct AddonDirectory {
    let url: URL
    let stamp: AddonFileStamp?
    let files: [String: AddonFileStamp]

    init(_ url: URL) throws {
        self.url = url
        stamp = try AddonFileStamp.at(url)
        guard let stamp else { files = [:]; return }
        guard stamp.type == S_IFDIR else { throw AddonInstallError(L("模组或插件目录不是普通目录。")) }
        let names = try FileManager.default.contentsOfDirectory(atPath: url.path)
        var found = [String: AddonFileStamp]()
        for name in names where name.lowercased().hasSuffix(".jar") || name.lowercased().hasSuffix(".jar.disabled") {
            found[name] = try AddonFileStamp.at(url.appendingPathComponent(name))
        }
        files = found
    }

    func unchanged() throws -> Bool {
        let now = try AddonDirectory(url)
        return stamp?.inode == now.stamp?.inode && stamp?.device == now.stamp?.device && files == now.files
    }
}

private struct AddonInventory {
    let directory: AddonDirectory
    var active = [String: String]()
    var disabled = [String: String]()
    var ids = [String: String]()

    init(_ dir: AddonDirectory) throws {
        directory = dir
        for (name, stamp) in dir.files.sorted(by: { $0.key < $1.key }) where stamp.type == S_IFREG {
            let url = dir.url.appendingPathComponent(name)
            let sha = try addonSHA1(url)
            if name.lowercased().hasSuffix(".disabled") { disabled[sha] = name }
            else { active[sha] = name }
            for id in addonManifestIDs(url, directory: dir.url.lastPathComponent) { ids[id] = name }
        }
    }
}

private struct AddonChoice {
    let directory: String
    let artifact: AddonArtifact
}

private struct AddonProject: Hashable {
    let directory: String
    let source: String
    let project: String
}

private struct AddonEnvironment: Hashable {
    let directory: String
    let mc: String
    let loader: String
}

private struct AddonVisit: Hashable {
    let env: AddonEnvironment
    let requirement: AddonRequirement
}

private enum AddonPlanStep {
    case visit(AddonVisit)
    case finish(AddonChoice)
}

private struct AddonGraph {
    let inventory: [String: AddonInventory]
    let preferMirror: Bool
    var catalogs = [AddonEnvironment: AddonCatalog]()

    mutating func plan(_ items: [AddonBatchItem]) throws -> [AddonChoice] {
        // A later root can pin an earlier shared dependency. Recalculate its whole subtree;
        // otherwise an old release's dependencies can leak into the final installation.
        typealias Pins = [AddonProject: Set<String>]
        var pins = Pins()
        var attempted = Set<Pins>()
        let activeHashes = inventory.mapValues { Set($0.active.keys) }
        let roots: [AddonPlanStep] = items.reversed().map { item in
            let env = AddonEnvironment(directory: item.directory, mc: item.mc, loader: item.loader)
            return .visit(AddonVisit(env: env, requirement: item.requirement))
        }
        while attempted.insert(pins).inserted {
            var required = Pins()
            var selected = [AddonProject: AddonArtifact]()
            var visited = Set<AddonVisit>()
            var ordered = [AddonChoice]()
            var conflict: String?
            var firstError: Error?
            var steps = roots
            // A platform can return a deep chain; traverse it without consuming the call stack.
            while let step = steps.popLast() {
                if case let .finish(choice) = step { ordered.append(choice); continue }
                guard case let .visit(visit) = step, visited.insert(visit).inserted else { continue }
                let (req, env) = (visit.requirement, visit.env)
                let catalog = catalogs[env] ?? AddonCatalog(mc: env.mc, loader: env.loader, preferMirror: preferMirror)
                catalogs[env] = catalog
                let key = AddonProject(directory: env.directory, source: req.source, project: req.projectID)
                let effective = AddonRequirement(source: req.source, projectID: req.projectID,
                                                 versionID: req.versionID ?? pins[key]?.sorted().first)
                let active = activeHashes[env.directory] ?? []
                let artifact: AddonArtifact
                do {
                    artifact = try catalog.installedArtifact(effective, sha1s: active) ?? catalog.resolve(effective)
                } catch {
                    // Keep looking for exact pins in siblings before rejecting a provisional subtree.
                    if firstError == nil { firstError = error }
                    continue
                }
                let canonical = AddonProject(directory: env.directory, source: artifact.requirement.source,
                                             project: artifact.requirement.projectID)
                if let pin = req.versionID { required[canonical, default: []].insert(pin) }
                let previous = selected.updateValue(artifact, forKey: canonical)
                if let previous, previous.sha1 != artifact.sha1 { conflict = artifact.name }
                if previous == nil { steps.append(.finish(AddonChoice(directory: env.directory, artifact: artifact))) }
                for dependency in artifact.dependencies.reversed() {
                    steps.append(.visit(AddonVisit(env: env, requirement: dependency)))
                }
            }
            if pins != required { pins = required; continue }
            if let conflict { throw AddonInstallError(L("队列中有相互冲突的版本要求。") + " " + conflict) }
            if let multiple = required.first(where: { $0.value.count > 1 }) {
                throw AddonInstallError(L("队列中有相互冲突的版本要求。") + " " + multiple.key.project)
            }
            if let firstError { throw firstError }
            return ordered
        }
        throw AddonInstallError(L("队列中有相互冲突的版本要求。"))
    }
}

enum AddonBatchInstaller {
    static func install(_ items: [AddonBatchItem], serverRoot: URL, preferMirror: Bool,
                        progress: @escaping (String) -> Void) throws -> AddonInstallResult {
        guard !items.isEmpty else { return AddonInstallResult() }
        let dirs = Set(items.map(\.directory))
        guard dirs.isSubset(of: ["mods", "plugins"]), serverRoot.isFileURL,
              !serverRoot.path.isEmpty, serverRoot.path != "/" else {
            throw AddonInstallError(L("找不到服务器目录"))
        }
        let root = serverRoot.resolvingSymlinksInPath().standardizedFileURL
        guard let original = try AddonFileStamp.at(root), original.type == S_IFDIR else {
            throw AddonInstallError(L("找不到服务器目录"))
        }
        let fd = open(root.path, O_RDONLY | O_DIRECTORY | O_NOFOLLOW)
        guard fd >= 0 else { throw AddonInstallError(L("无法准备安装目录。")) }
        defer { close(fd) }
        guard flock(fd, LOCK_EX | LOCK_NB) == 0 else { throw AddonInstallError(L("该服务器正在安装模组或插件。")) }

        progress(L("正在检查已安装的文件和所需依赖…"))
        var inventory = [String: AddonInventory]()
        for dir in dirs {
            inventory[dir] = try AddonInventory(AddonDirectory(root.appendingPathComponent(dir)))
        }
        var graph = AddonGraph(inventory: inventory, preferMirror: preferMirror)
        let choices = try graph.plan(items)
        let stage = root.appendingPathComponent(".ccgsl-addons-" + UUID().uuidString, isDirectory: true)
        let fm = FileManager.default
        try fm.createDirectory(at: stage, withIntermediateDirectories: false, attributes: [.posixPermissions: 0o700])
        defer { try? fm.removeItem(at: stage) }
        var staged = [(temporary: URL, destination: URL, stamp: AddonFileStamp)]()
        var result = AddonInstallResult()
        for choice in choices {
            let file = choice.artifact
            let name = file.name
            guard var local = inventory[choice.directory], name.lowercased().hasSuffix(".jar"),
                  !name.hasPrefix("."), !name.contains("/"), !name.contains("\\"), !name.contains(":"),
                  name.rangeOfCharacter(from: .controlCharacters) == nil, name.utf8.count <= Int(NAME_MAX) else {
                throw AddonInstallError(L("发布平台的文件信息无效。"))
            }
            if let existing = local.active[file.sha1] {
                if !staged.contains(where: { $0.destination == local.directory.url.appendingPathComponent(existing) }) {
                    let path = choice.directory + "/" + existing
                    if !result.existing.contains(path) { result.existing.append(path) }
                }
                continue
            }
            if let disabled = local.disabled[file.sha1] {
                throw AddonInstallError(L("请先启用以下文件，再重新安装。") + " " + disabled)
            }
            let dest = local.directory.url.appendingPathComponent(name)
            let disabledDest = local.directory.url.appendingPathComponent(name + ".disabled")
            if try AddonFileStamp.at(dest) != nil || AddonFileStamp.at(disabledDest) != nil
                || staged.contains(where: { $0.destination.path.caseInsensitiveCompare(dest.path) == .orderedSame }) {
                throw AddonInstallError(L("服务器上已有同名文件，但内容不同。") + " " + name)
            }
            progress(L("正在下载 ") + name)
            let temp = stage.appendingPathComponent(UUID().uuidString + ".jar")
            try download(file, to: temp)
            let ids = addonManifestIDs(temp, directory: choice.directory)
            for id in ids {
                if let other = local.ids[id] {
                    throw AddonInstallError(L("服务器上已有同一项目的其他文件。") + " " + other + " / " + name)
                }
                local.ids[id] = name
            }
            guard let stamp = try AddonFileStamp.at(temp), stamp.type == S_IFREG else {
                throw AddonInstallError(L("无法核对安装文件。"))
            }
            staged.append((temp, dest, stamp))
            local.active[file.sha1] = name
            inventory[choice.directory] = local
            result.installed.append(choice.directory + "/" + name)
        }

        guard original.sameFile(try AddonFileStamp.at(serverRoot.resolvingSymlinksInPath())),
              try inventory.values.allSatisfy({ try $0.directory.unchanged() }) else {
            throw AddonInstallError(L("安装期间服务器文件已更改，请重新开始安装。"))
        }
        var published = [(URL, AddonFileStamp)]()
        do {
            for (temp, dest, stamp) in staged {
                let folder = dest.deletingLastPathComponent()
                if try AddonFileStamp.at(folder) == nil { try fm.createDirectory(at: folder, withIntermediateDirectories: false) }
                guard try AddonFileStamp.at(folder)?.type == S_IFDIR,
                      try AddonFileStamp.at(dest.appendingPathExtension("disabled")) == nil else {
                    throw AddonInstallError(L("安装期间服务器文件已更改，请重新开始安装。"))
                }
                // Atomic no-replace on the same volume, even if another process creates the destination.
                guard renamex_np(temp.path, dest.path, UInt32(RENAME_EXCL)) == 0 else {
                    throw POSIXError(POSIXErrorCode(rawValue: errno) ?? .EIO)
                }
                published.append((dest, stamp))
            }
        } catch {
            let publicationError = error
            var rollbackError: Error?
            for (dest, ours) in published.reversed() where ours.stillPublished(try? AddonFileStamp.at(dest)) {
                do { try fm.removeItem(at: dest) } catch { rollbackError = error }
            }
            if let rollbackError {
                throw AddonInstallError(publicationError.localizedDescription + " · " + rollbackError.localizedDescription)
            }
            throw publicationError
        }
        return result
    }

    private static func download(_ file: AddonArtifact, to temp: URL) throws {
        for url in [file.url, file.fallbackURL].compactMap({ $0 }) {
            var redirectHosts = Set([url.host, file.url.host, file.fallbackURL?.host].compactMap { $0?.lowercased() })
            if file.requirement.source == "curseforge" {
                redirectHosts.formUnion(["edge.forgecdn.net", "mediafilez.forgecdn.net", "media.forgecdn.net"])
            }
            if cloudRecipeDownload(url, to: temp, maximumBytes: file.size ?? Int64.max,
                                   timeout: 300, redirectHosts: redirectHosts),
               let size = try AddonFileStamp.at(temp)?.bytes, size > 0, file.size == nil || file.size == size,
               try addonSHA1(temp) == file.sha1, let h = FileHandle(forReadingAtPath: temp.path) {
                defer { try? h.close() }
                if try h.read(upToCount: 4) == Data([0x50, 0x4b, 0x03, 0x04]) { return }
            }
            if try AddonFileStamp.at(temp) != nil { try FileManager.default.removeItem(at: temp) }
        }
        throw AddonInstallError(L("下载或校验失败。") + " " + file.name)
    }
}
