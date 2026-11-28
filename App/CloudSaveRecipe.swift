import Foundation

let kCloudRecipeEntryName = "CCGSL-CLOUD-INIT.json"
let kCloudRecipeLimit = 32 * 1024

func cloudIsRecipeEntry(_ entry: String) -> Bool {
    cloudNormalizeRelPath(entry)?.lowercased() == kCloudRecipeEntryName.lowercased()
}

struct CloudRestoreRecipe: Decodable {
    struct Runtime: Decodable {
        var minMemory: Int?
        var maxMemory: Int?
        var memoryUnit: String?
        var inputEncoding: String?
        var outputEncoding: String?
    }

    struct Launch: Decodable {
        var kind: String
        var jvmOptions: [String]
    }

    var version: Int
    var uploadMode: String
    var serverType: String
    var minecraftVersion: String
    var coreVersion: String
    var coreBuild: String
    var coreFileName: String
    var coreSha256: String
    var coreBytes: Int64
    var coreArtifactKind: String?
    var javaMajor: Int
    var javaVersion: String?
    var captureComplete: Bool?
    var runtime: Runtime?
    var launch: Launch?

    var captureUsable: Bool {
        (captureComplete ?? true) && coreSha256.count == 64 && coreBytes > 0
            && javaMajor > 0 && javaVersion?.isEmpty == false
    }

    var nativeSupported: Bool {
        let isVanilla = ["vanilla", "minecraft"].contains(serverType.lowercased())
        let knownVersion = minecraftVersion.range(of: #"^(?:1\.[0-9]+(?:\.[0-9]+)?|2[6-9]\.[0-9]+(?:\.[0-9]+)?)$"#,
                                                  options: .regularExpression) != nil
        return (captureComplete ?? true) && isVanilla && knownVersion
            && (coreArtifactKind ?? "runtime-jar") == "runtime-jar"
            && (launch?.kind ?? "jar") == "jar"
            && coreFileName.lowercased().hasSuffix(".jar")
            && coreSha256.count == 64 && coreBytes > 0 && coreBytes <= 512 * 1024 * 1024
            && (8...30).contains(javaMajor)
    }

    var unavailableReason: String {
        if captureComplete == false { return L("备份缺少完整的运行环境信息。") }
        if !nativeSupported { return L("macOS 暂无法补齐此核心，请使用手动恢复。") }
        return ""
    }
}

func cloudDecodeRecipe(_ data: Data) -> CloudRestoreRecipe? {
    guard !data.isEmpty, data.count <= kCloudRecipeLimit, !data.contains(0) else { return nil }
    let valid = data.withUnsafeBytes { buffer in
        String(cString: ccgsl_cloud_recipe_validate(
            buffer.baseAddress?.assumingMemoryBound(to: CChar.self), UInt(buffer.count))).isEmpty
    }
    guard valid else { return nil }
    return try? JSONDecoder().decode(CloudRestoreRecipe.self, from: data)
}

private func cloudJavaReleaseVersion(home: URL) -> String {
    let release = home.appendingPathComponent("release")
    guard let file = try? FileHandle(forReadingFrom: release) else { return "" }
    defer { try? file.close() }
    guard let data = try? file.read(upToCount: 32 * 1024),
          let text = String(data: data, encoding: .utf8),
          let line = text.split(whereSeparator: \.isNewline).first(where: { $0.hasPrefix("JAVA_VERSION=") }) else { return "" }
    return line.dropFirst("JAVA_VERSION=".count).trimmingCharacters(in: CharacterSet(charactersIn: "\""))
}

private func cloudJavaMajor(_ version: String) -> Int {
    let value = version.hasPrefix("1.") ? version.dropFirst(2) : version[...]
    return Int(value.prefix(while: \.isNumber)) ?? 0
}

private func cloudConfiguredJavaVersion(_ config: [String: Any]) -> String {
    guard let path = config["java_path"] as? String, path.hasPrefix("/") else { return "" }
    var home = URL(fileURLWithPath: path).standardizedFileURL
    if home.lastPathComponent == "java", home.deletingLastPathComponent().lastPathComponent == "bin" {
        home.deleteLastPathComponent()
        home.deleteLastPathComponent()
    }
    guard FileManager.default.isExecutableFile(atPath: home.appendingPathComponent("bin/java").path) else { return "" }
    return cloudJavaReleaseVersion(home: home)
}

private func cloudSafeRegularFileSize(_ url: URL) -> Int64? {
    guard let attrs = try? FileManager.default.attributesOfItem(atPath: url.path),
          attrs[.type] as? FileAttributeType == .typeRegular,
          let size = (attrs[.size] as? NSNumber)?.int64Value else { return nil }
    return size
}

func cloudSmartUploadUnavailableReason(serverName: String) -> String {
    let config = serverName.withCString { String(cString: ccgsl_server_config_json($0)) }
    guard let values = (try? JSONSerialization.jsonObject(with: Data(config.utf8))) as? [String: Any],
          let name = values["core_file_name"] as? String,
          name.lowercased().hasSuffix(".jar") else {
        return L("未找到可识别的 Minecraft 核心，请使用全量或自定义备份。")
    }
    let type = (values["server_type"] as? String ?? "").lowercased()
    if !["minecraft", "vanilla", "mojang", "paper", "purpur", "spigot", "pufferfish",
         "leaves", "leaf", "folia", "canvas", "mohist", "arclight", "aspaper",
         "java", "custom", ""].contains(type) {
        return L("此核心暂不支持智能备份，请使用全量或自定义备份。")
    }
    return ""
}

func cloudCaptureBackupRecipe(serverName: String, serverDir: String, mode: CloudUploadMode) -> Data? {
    let config = serverName.withCString { String(cString: ccgsl_server_config_json($0)) }
    guard let obj = (try? JSONSerialization.jsonObject(with: Data(config.utf8))) as? [String: Any] else { return nil }
    let fileName = obj["core_file_name"] as? String ?? ""
    let core = URL(fileURLWithPath: serverDir, isDirectory: true).appendingPathComponent(fileName)
    var digest = (sha256: "", md5: "")
    var size: Int64 = 0
    if !fileName.isEmpty, !fileName.hasPrefix("."), fileName == (fileName as NSString).lastPathComponent,
       !fileName.contains("\\"), let bytes = cloudSafeRegularFileSize(core), bytes > 0 {
        size = bytes
        digest = cloudFileSha256AndMd5(core.path)
    }
    let entries = String(cString: ccgsl_download_entries_json())
    let javaVersion = cloudConfiguredJavaVersion(obj)
    let recipe = config.withCString { cfg in entries.withCString { records in
        mode.rawValue.withCString { mode in digest.sha256.withCString { sha in
            digest.md5.withCString { md5 in javaVersion.withCString { java in
                String(cString: ccgsl_cloud_recipe_capture(cfg, records, mode, sha, md5, size, java))
            } }
        } }
    } }
    let data = Data(recipe.utf8)
    return cloudDecodeRecipe(data) == nil ? nil : data
}

/// Reads only locally installed Java homes. No probe executes a restored binary.
private func cloudInstalledJava(for recipe: CloudRestoreRecipe) -> URL? {
    let fm = FileManager.default
    let roots = [
        URL(fileURLWithPath: cloudDataPath("CCGSL/Java"), isDirectory: true),
        URL(fileURLWithPath: cloudDataPath("CCGSL/CloudRestoreJava"), isDirectory: true),
        URL(fileURLWithPath: "/Library/Java/JavaVirtualMachines", isDirectory: true),
        fm.homeDirectoryForCurrentUser.appendingPathComponent("Library/Java/JavaVirtualMachines", isDirectory: true),
    ]
    var matches: [(home: URL, exact: Bool)] = []
    for root in roots {
        let children = (try? fm.contentsOfDirectory(at: root, includingPropertiesForKeys: nil,
                                                    options: [.skipsHiddenFiles])) ?? []
        let homes = [root] + children.flatMap { [$0, $0.appendingPathComponent("Contents/Home")] }
        for home in homes {
            let version = cloudJavaReleaseVersion(home: home)
            guard cloudJavaMajor(version) == recipe.javaMajor,
                  cloudJavaMatchesArchitecture(home.appendingPathComponent("bin/java")) else { continue }
            matches.append((home, version == recipe.javaVersion))
        }
    }
    return matches.first(where: { $0.exact })?.home ?? matches.first?.home
}

/// Ephemeral, bounded HTTPS downloads. The provider controls redirects only
/// within the caller's origin allowlist. Responses are streamed to disk.
private final class CloudRecipeDownload: NSObject, URLSessionDownloadDelegate, @unchecked Sendable {
    private let destination: URL
    private let maximumBytes: Int64
    private let redirectHosts: Set<String>
    private let done = DispatchSemaphore(value: 0)
    private let lock = NSLock()
    private var saved = false
    private var redirects = 0

    init(destination: URL, maximumBytes: Int64, redirectHosts: Set<String>) {
        self.destination = destination
        self.maximumBytes = maximumBytes
        self.redirectHosts = redirectHosts
    }

    func run(_ url: URL, timeout: TimeInterval) -> Bool {
        let config = URLSessionConfiguration.ephemeral
        config.httpCookieStorage = nil
        config.urlCredentialStorage = nil
        config.urlCache = nil
        config.timeoutIntervalForRequest = 15
        config.timeoutIntervalForResource = timeout
        let session = URLSession(configuration: config, delegate: self, delegateQueue: nil)
        let task = session.downloadTask(with: url)
        task.resume()
        defer { session.finishTasksAndInvalidate() }
        if done.wait(timeout: .now() + timeout + 1) != .success {
            task.cancel()
            return false
        }
        lock.lock()
        defer { lock.unlock() }
        return saved
    }

    func urlSession(_ session: URLSession, task: URLSessionTask,
                    willPerformHTTPRedirection response: HTTPURLResponse,
                    newRequest request: URLRequest, completionHandler: @escaping (URLRequest?) -> Void) {
        redirects += 1
        guard redirects <= 3, let url = request.url, cloudRecipeHTTPS(url),
              let host = url.host, redirectHosts.contains(host.lowercased()) else {
            completionHandler(nil)
            return
        }
        completionHandler(request)
    }

    func urlSession(_ session: URLSession, downloadTask: URLSessionDownloadTask,
                    didWriteData bytesWritten: Int64, totalBytesWritten: Int64,
                    totalBytesExpectedToWrite: Int64) {
        if totalBytesWritten > maximumBytes || totalBytesExpectedToWrite > maximumBytes {
            downloadTask.cancel()
        }
    }

    func urlSession(_ session: URLSession, downloadTask: URLSessionDownloadTask,
                    didFinishDownloadingTo location: URL) {
        guard (downloadTask.response as? HTTPURLResponse)?.statusCode == 200,
              let size = cloudSafeRegularFileSize(location), size > 0, size <= maximumBytes else { return }
        do {
            try FileManager.default.moveItem(at: location, to: destination)
            lock.lock()
            saved = true
            lock.unlock()
        } catch {}
    }

    func urlSession(_ session: URLSession, task: URLSessionTask, didCompleteWithError error: Error?) {
        if error != nil {
            lock.lock()
            saved = false
            lock.unlock()
        }
        done.signal()
    }
}

private func cloudRecipeHTTPS(_ url: URL) -> Bool {
    url.scheme == "https" && url.user == nil && url.password == nil && url.port == nil && url.fragment == nil
}

private func cloudRecipeDownload(_ url: URL, to destination: URL, maximumBytes: Int64,
                                 timeout: TimeInterval, redirectHosts: Set<String> = []) -> Bool {
    guard cloudRecipeHTTPS(url), maximumBytes > 0 else { return false }
    // A retry has its own temporary file, so a previous partial result cannot
    // be mistaken for a successful download.
    let temporary = destination.deletingLastPathComponent().appendingPathComponent(UUID().uuidString)
    let downloader = CloudRecipeDownload(destination: temporary, maximumBytes: maximumBytes,
                                         redirectHosts: redirectHosts)
    defer { try? FileManager.default.removeItem(at: temporary) }
    guard downloader.run(url, timeout: timeout) else { return false }
    do {
        let fm = FileManager.default
        if fm.fileExists(atPath: destination.path) {
            _ = try fm.replaceItemAt(destination, withItemAt: temporary)
        } else {
            try fm.moveItem(at: temporary, to: destination)
        }
        return true
    } catch { return false }
}

private func coreMirrorsVanillaFiles(_ catalog: Data) -> [[String: Any]] {
    guard let json = (try? JSONSerialization.jsonObject(with: catalog)) as? [String: Any],
          let builds = json["builds"] as? [[String: Any]] else { return [] }
    return builds.flatMap { $0["files"] as? [[String: Any]] ?? [] }
}

private func coreMirrorsVanillaJarURL(_ file: [String: Any], version: String) -> URL? {
    guard let path = file["url"] as? String,
          let mirror = URL(string: "https://www.coremirrors.com"),
          let url = URL(string: path, relativeTo: mirror)?.absoluteURL,
          cloudRecipeHTTPS(url), url.host == mirror.host, url.query == nil,
          url.path.hasPrefix("/dl/Vanilla/\(version)/"),
          !url.path.split(separator: "/").contains(where: { $0 == "." || $0 == ".." }),
          !url.path.contains("\\"),
          url.pathExtension.lowercased() == "jar" else { return nil }
    return url
}

func coreMirrorsVanillaCatalogURL(_ version: String) -> URL? {
    guard version.range(of: #"\A[0-9][A-Za-z0-9._+-]*\z"#, options: .regularExpression) != nil else { return nil }
    return URL(string: "https://www.coremirrors.com/api/v1/types/vanilla/versions/\(version)?offset=0&limit=25")
}

/// Selects a single exact catalog artifact by its size and checksum. No URL
/// from the backup recipe ever enters the network layer.
func cloudNativeCoreURL(_ recipe: CloudRestoreRecipe, catalog: Data) -> URL? {
    guard recipe.nativeSupported else { return nil }
    let matching = coreMirrorsVanillaFiles(catalog).filter {
        ($0["size"] as? NSNumber)?.int64Value == recipe.coreBytes
            && ($0["sha256"] as? String)?.lowercased() == recipe.coreSha256
    }
    guard matching.count == 1, let file = matching.first else { return nil }
    return coreMirrorsVanillaJarURL(file, version: recipe.minecraftVersion)
}

func coreMirrorsVanillaArtifact(_ catalog: Data, version: String) -> (url: URL, size: Int64, sha256: String)? {
    for file in coreMirrorsVanillaFiles(catalog) {
        guard let url = coreMirrorsVanillaJarURL(file, version: version),
              let size = (file["size"] as? NSNumber)?.int64Value, size > 0, size <= 512 * 1024 * 1024,
              let checksum = (file["sha256"] as? String)?.lowercased(),
              checksum.range(of: #"\A[0-9a-f]{64}\z"#, options: .regularExpression) != nil else { continue }
        return (url, size, checksum)
    }
    return nil
}

func cloudPrepareNativeCore(_ recipe: CloudRestoreRecipe, session: String) -> URL? {
    guard recipe.nativeSupported,
          let catalogURL = coreMirrorsVanillaCatalogURL(recipe.minecraftVersion) else { return nil }
    let directory = URL(fileURLWithPath: session)
    let catalog = directory.appendingPathComponent("native-core-catalog.json")
    let destination = directory.appendingPathComponent("native-core.jar")
    guard cloudRecipeDownload(catalogURL, to: catalog, maximumBytes: 1024 * 1024, timeout: 20),
          let data = try? Data(contentsOf: catalog),
          let url = cloudNativeCoreURL(recipe, catalog: data),
          cloudRecipeDownload(url, to: destination, maximumBytes: recipe.coreBytes, timeout: 180),
          cloudSafeRegularFileSize(destination) == recipe.coreBytes,
          cloudFileSha256Hex(destination.path) == recipe.coreSha256 else { return nil }
    return destination
}

private func cloudJavaMatchesArchitecture(_ executable: URL) -> Bool {
    let fm = FileManager.default
    guard fm.isExecutableFile(atPath: executable.path),
          let handle = try? FileHandle(forReadingFrom: executable) else { return false }
    defer { try? handle.close() }
    guard let head = try? handle.read(upToCount: 512), head.count >= 8 else { return false }
    let bytes = [UInt8](head)
    #if arch(arm64)
    let native: UInt32 = 0x0100000c
    #else
    let native: UInt32 = 0x01000007
    #endif
    func read32(_ offset: Int, littleEndian: Bool = false) -> UInt32 {
        let parts = bytes[offset..<(offset + 4)].map(UInt32.init)
        let ordered = littleEndian ? Array(parts.reversed()) : parts
        return ordered.reduce(0) { ($0 << 8) | $1 }
    }
    switch read32(0) {
    case 0xcffaedfe:
        return read32(4, littleEndian: true) == native
    case 0xfeedfacf:
        return read32(4) == native
    case 0xcafebabe, 0xcafebabf:
        let count = Int(read32(4))
        let width = read32(0) == 0xcafebabf ? 32 : 20
        guard count > 0, count <= 15, 8 + count * width <= bytes.count else { return false }
        return (0..<count).contains { read32(8 + $0 * width) == native }
    default:
        return false
    }
}

enum CloudPreparedJava {
    case installed(home: URL)
    case staged(bundle: URL)
}

func cloudPrepareNativeJava(_ recipe: CloudRestoreRecipe, session: String,
                            progress: ((String, Int, String) -> Void)?) -> CloudPreparedJava? {
    if let home = cloudInstalledJava(for: recipe) { return .installed(home: home) }
    progress?("java_environment", 70, "")
    let fm = FileManager.default
    let directory = URL(fileURLWithPath: session)
    let asset = resolveJDKAsset(major: recipe.javaMajor, source: "temurin", arch: aiJavaInstallArch())
    let checksum = asset.sha256.lowercased()
    guard asset.error.isEmpty, asset.size > 0, asset.size <= 512 * 1024 * 1024,
          checksum.count == 64, checksum.allSatisfy({ "0123456789abcdef".contains($0) }),
          let url = URL(string: asset.url), cloudRecipeHTTPS(url), url.host == "github.com", url.query == nil,
          url.path.hasPrefix("/adoptium/temurin\(recipe.javaMajor)-binaries/releases/download/"),
          url.path.hasSuffix(".tar.gz") else { return nil }
    let archive = directory.appendingPathComponent("native-java.tar.gz")
    guard cloudRecipeDownload(url, to: archive, maximumBytes: asset.size, timeout: 300,
                              redirectHosts: ["release-assets.githubusercontent.com", "objects.githubusercontent.com"]),
          cloudSafeRegularFileSize(archive) == asset.size,
          cloudFileSha256Hex(archive.path) == checksum else { return nil }
    defer { try? fm.removeItem(at: archive) }

    let unpack = directory.appendingPathComponent("java-" + UUID().uuidString, isDirectory: true)
    guard (try? fm.createDirectory(at: unpack, withIntermediateDirectories: false,
                                   attributes: [.posixPermissions: 0o700])) != nil else { return nil }
    let process = Process()
    process.executableURL = URL(fileURLWithPath: "/usr/bin/tar")
    // Keep bsdtar's default absolute-path and symlink containment guards.
    process.arguments = ["-xzf", archive.path, "-C", unpack.path, "--no-same-owner", "--safe-writes"]
    process.standardOutput = FileHandle.nullDevice
    process.standardError = FileHandle.nullDevice
    do { try process.run() } catch { return nil }
    process.waitUntilExit()
    guard process.terminationStatus == 0,
          let bundles = try? fm.contentsOfDirectory(at: unpack, includingPropertiesForKeys: nil,
                                                    options: [.skipsHiddenFiles]) else { return nil }
    let matching = bundles.filter { bundle in
        let home = bundle.appendingPathComponent("Contents/Home")
        let java = home.appendingPathComponent("bin/java")
        let version = cloudJavaReleaseVersion(home: home)
        return cloudJavaMajor(version) == recipe.javaMajor
            && java.resolvingSymlinksInPath().path.hasPrefix(unpack.resolvingSymlinksInPath().path + "/")
            && cloudJavaMatchesArchitecture(java)
    }
    guard matching.count == 1, let bundle = matching.first else { return nil }
    return .staged(bundle: bundle)
}

func cloudCommitPreparedJava(_ prepared: CloudPreparedJava) -> URL? {
    switch prepared {
    case .installed(let home):
        return home
    case .staged(let bundle):
        let appDir = cloudDataPath("CCGSL")
        guard cloudRestoreDestinationIsSafe(root: appDir, relative: "CloudRestoreJava") else { return nil }
        let directory = URL(fileURLWithPath: appDir).appendingPathComponent("CloudRestoreJava", isDirectory: true)
        let destination = directory.appendingPathComponent(UUID().uuidString + ".jdk", isDirectory: true)
        do {
            let fm = FileManager.default
            try fm.createDirectory(at: directory, withIntermediateDirectories: true,
                                   attributes: [.posixPermissions: 0o700])
            try fm.moveItem(at: bundle, to: destination)
            return destination.appendingPathComponent("Contents/Home")
        } catch { return nil }
    }
}

func cloudApplyNativeCore(_ recipe: CloudRestoreRecipe, stagedCore: URL, java: URL,
                          target: String, serverName: String) -> Bool {
    let fm = FileManager.default
    let root = URL(fileURLWithPath: target, isDirectory: true)
    let dest = root.appendingPathComponent(recipe.coreFileName)
    let temporary = root.appendingPathComponent(".ccgsl-core-" + UUID().uuidString)
    do {
        try fm.copyItem(at: stagedCore, to: temporary)
        defer { try? fm.removeItem(at: temporary) }
        if fm.fileExists(atPath: dest.path) {
            _ = try fm.replaceItemAt(dest, withItemAt: temporary)
        } else {
            try fm.moveItem(at: temporary, to: dest)
        }
    } catch { return false }

    let existing = serverName.withCString { String(cString: ccgsl_server_config_json($0)) }
    guard var config = (try? JSONSerialization.jsonObject(with: Data(existing.utf8))) as? [String: Any] else { return false }
    config["server_type"] = "vanilla"
    config["core_file_name"] = recipe.coreFileName
    config["java_path"] = java.appendingPathComponent("bin/java").path
    config["jvm_arg"] = recipe.launch?.jvmOptions ?? []
    if let runtime = recipe.runtime {
        if let minMemory = runtime.minMemory, let maxMemory = runtime.maxMemory, let unit = runtime.memoryUnit {
            config["min_memory"] = minMemory
            config["max_memory"] = maxMemory
            config["memory_unit"] = unit
        }
        if let inputEncoding = runtime.inputEncoding { config["input_encoding"] = inputEncoding }
        if let outputEncoding = runtime.outputEncoding { config["output_decoding"] = outputEncoding }
    }
    var extra = config["extra_data"] as? [String: Any] ?? [:]
    extra["mc_version"] = recipe.minecraftVersion
    config["extra_data"] = extra
    guard let data = try? JSONSerialization.data(withJSONObject: config),
          let body = String(data: data, encoding: .utf8) else { return false }
    return serverName.withCString { name in body.withCString { value in
        String(cString: ccgsl_server_write_config(name, value)).isEmpty
    } }
}

func cloudWriteStagedRecipe(_ data: Data, to staging: String) -> Bool {
    guard cloudDecodeRecipe(data) != nil else { return false }
    let path = URL(fileURLWithPath: staging, isDirectory: true).appendingPathComponent(kCloudRecipeEntryName)
    do {
        try data.write(to: path, options: [.withoutOverwriting])
        return true
    } catch {
        return false
    }
}

func cloudRecipeSelfTest(root: String, check: (String, Bool, String) -> Void) {
    print("\n-- 跨平台运行环境清单 --")
    let base: [String: Any] = [
        "kind": "ccgsl.cloud.init", "version": 1, "uploadMode": "smart", "serverType": "vanilla",
        "minecraftVersion": "1.20.1", "coreVersion": "", "coreBuild": "", "coreFileName": "server.jar",
        "coreSha256": String(repeating: "a", count: 64), "coreBytes": 1024, "javaMajor": 17,
    ]
    var current = base
    current["version"] = 3
    current["javaVersion"] = "17.0.19"
    current["captureComplete"] = true
    current["launch"] = ["kind": "jar", "jvmOptions": [String]()]
    var second = base
    second["version"] = 2
    second["javaVersion"] = "17.0.19"
    func json(_ object: [String: Any]) -> Data {
        (try? JSONSerialization.data(withJSONObject: object, options: [.sortedKeys])) ?? Data()
    }
    let recipeBytes = json(current)
    check("运行环境清单 · 读取 Windows schema 3",
          cloudDecodeRecipe(recipeBytes)?.nativeSupported == true, "")
    if let recipe = cloudDecodeRecipe(recipeBytes) {
        let expectedURL = "/dl/Vanilla/1.20.1/%231/vanilla-1.20.1-%231.jar"
        let catalogFile: [String: Any] = ["url": expectedURL, "size": recipe.coreBytes,
                                         "sha256": recipe.coreSha256]
        let catalog = json(["builds": [["build": "#1", "files": [catalogFile]]]])
        let duplicateCatalog = json(["builds": [["files": [catalogFile, catalogFile]]]])
        var absoluteFile = catalogFile
        absoluteFile["url"] = "https://www.coremirrors.com" + expectedURL
        let absoluteCatalog = json(["builds": [["files": [absoluteFile]]]])
        var externalFile = catalogFile
        externalFile["url"] = "https://example.invalid" + expectedURL
        let externalCatalog = json(["builds": [["files": [externalFile]]]])
        check("智能恢复 · 精确选择同源核心，拒绝不明来源和重复候选",
              cloudNativeCoreURL(recipe, catalog: catalog)?.absoluteString
                  == "https://www.coremirrors.com" + expectedURL
              && cloudNativeCoreURL(recipe, catalog: absoluteCatalog)?.absoluteString
                  == "https://www.coremirrors.com" + expectedURL
              && cloudNativeCoreURL(recipe, catalog: duplicateCatalog) == nil
              && cloudNativeCoreURL(recipe, catalog: externalCatalog) == nil, "")
    } else {
        check("智能恢复 · 精确选择同源核心，拒绝不明来源和重复候选", false, "")
    }
    check("运行环境清单 · 读取 schema 1 和 2",
          cloudDecodeRecipe(json(base))?.version == 1 && cloudDecodeRecipe(json(second))?.version == 2, "")
    let duplicate = String(decoding: recipeBytes, as: UTF8.self).dropLast() + ",\"version\":3}"
    var unsafe = current
    unsafe["launch"] = ["kind": "jar", "jvmOptions": ["-javaagent:unsafe.jar"]]
    check("运行环境清单 · 拒绝重复字段和任意 JVM 参数",
          cloudDecodeRecipe(Data(duplicate.utf8)) == nil && cloudDecodeRecipe(json(unsafe)) == nil, "")
    check("运行环境清单 · 识别旧名称且绝不落地",
          cloudIsRecipeEntry("ccgsl-cloud-init.json")
          && !cloudIsRecipeEntry("world/ccgsl-cloud-init.json")
          && cloudRestoreLanding(kCloudRecipeEntryName) == nil, "")
    let fixture = URL(fileURLWithPath: root).appendingPathComponent("cloud-recipe-" + UUID().uuidString)
    do {
        let fm = FileManager.default
        try fm.createDirectory(at: fixture, withIntermediateDirectories: false)
        defer { try? fm.removeItem(at: fixture) }
        try Data(repeating: 0x41, count: 1024).write(to: fixture.appendingPathComponent("world.dat"))
        try Data(repeating: 0x42, count: 1024).write(to: fixture.appendingPathComponent("world2.dat"))
        let link = fixture.appendingPathComponent("outside")
        try fm.createSymbolicLink(at: link, withDestinationURL: fm.temporaryDirectory)
        check("恢复落盘 · 拒绝经过符号链接写入",
              cloudRestoreDestinationIsSafe(root: fixture.path, relative: "world.dat")
              && !cloudRestoreDestinationIsSafe(root: fixture.path, relative: "outside/other"), "")
        try fm.removeItem(at: link)
        let executable = fixture.appendingPathComponent("probe-java")
        #if arch(arm64)
        let nativeCPU: UInt8 = 0x0c
        let otherCPU: UInt8 = 0x07
        #else
        let nativeCPU: UInt8 = 0x07
        let otherCPU: UInt8 = 0x0c
        #endif
        try Data([0xcf, 0xfa, 0xed, 0xfe, nativeCPU, 0, 0, 1]).write(to: executable)
        try fm.setAttributes([.posixPermissions: 0o700], ofItemAtPath: executable.path)
        let nativeAccepted = cloudJavaMatchesArchitecture(executable)
        try Data([0xcf, 0xfa, 0xed, 0xfe, otherCPU, 0, 0, 1]).write(to: executable)
        check("智能恢复 · 验证 Java 架构，无需运行 Java",
              nativeAccepted && !cloudJavaMatchesArchitecture(executable), "")
        try fm.removeItem(at: executable)
        let fixtureName = fixture.lastPathComponent
        let selection = CloudBackupSelection()
        let packed = cloudPreparePackage(serverName: fixtureName, serverDir: fixture.path,
                                         sel: selection, progress: nil, bypassFilter: false,
                                         maxBytes: 0, recipe: recipeBytes)
        if packed.ok {
            let zipDir = URL(fileURLWithPath: packed.zipPath).deletingLastPathComponent()
            defer { try? fm.removeItem(at: zipDir) }
            let manifest = cloudReadManifestFromZip(packed.zipPath)
            let entry = manifest.entries.first { $0.path == kCloudRecipeEntryName }
            check("运行环境清单 · 单包 ZIP 和清单精确回读",
                  manifest.ok && entry?.size == Int64(recipeBytes.count)
                  && cloudZipCentralDirectory(packed.zipPath)?.recipeSizes[kCloudRecipeEntryName]
                        == Int64(recipeBytes.count)
                  && csTarEntryData(packed.zipPath, kCloudRecipeEntryName, maximumBytes: kCloudRecipeLimit)
                        == recipeBytes, manifest.error)
        } else {
            check("运行环境清单 · 单包 ZIP 和清单精确回读", false, packed.error)
        }
        let plan = cloudPlanVolumes(serverName: fixtureName, serverDir: fixture.path, selection,
                                    targetPartBytes: Int64(recipeBytes.count + 1024), recipe: recipeBytes)
        let id = "recipetest" + UUID().uuidString.lowercased()
        var recipePartIndices: [Int] = []
        var partsOK = plan.ok && plan.parts.count == 2
        for part in plan.parts {
            var packingError = ""
            let volume = cloudPackOnePart(id, part.index, part, serverName: fixtureName, selection,
                                          error: &packingError, partCount: plan.partCount, recipe: plan.recipe)
            partsOK = partsOK && !volume.zip.isEmpty
            if !volume.zip.isEmpty, cloudZipEntries(volume.zip).entries.contains(kCloudRecipeEntryName) {
                recipePartIndices.append(part.index)
            }
            cloudDropPartTemp(id, part.index)
        }
        check("运行环境清单 · 多卷仅首卷包含环境信息", partsOK && recipePartIndices == [1], "")
        let frozen = cloudPartsMetaJSON(id: id, serverName: fixtureName, name: fixtureName, plan)
        check("运行环境清单 · 续传冻结字节并使用 v4",
              cloudInt(frozen, "version") == 4 && Data(cloudStr(frozen, "cloudInitRecipe").utf8) == recipeBytes, "")
    } catch {
        check("运行环境清单 · 构造 ZIP 自检夹具", false, error.localizedDescription)
    }
}
