import Foundation

struct AddonRequirement: Hashable {
    let source: String
    let projectID: String
    let versionID: String?

    init(source: String, projectID: String, versionID: String? = nil) {
        self.source = source
        self.projectID = projectID
        self.versionID = versionID
    }
}

struct AddonArtifact {
    let requirement: AddonRequirement
    let name: String
    let url: URL
    let sha1: String
    let dependencies: [AddonRequirement]
    var fallbackURL: URL?
    var size: Int64?
}

private struct AddonCatalogError: LocalizedError {
    let message: String
    init(_ message: String) { self.message = message }
    var errorDescription: String? { message }
}

// One instance per server/loader during a checkout. Only immutable API responses are cached.
final class AddonCatalog {
    typealias Fetch = (String, [(String, String)]) throws -> Data
    let mc: String
    let loader: String
    let preferMirror: Bool
    private let fetch: Fetch
    private var responses = [String: Data]()
    private let decoder = JSONDecoder()

    init(mc: String, loader: String, preferMirror: Bool, fetch: @escaping Fetch = AddonCatalog.fetchJSON) {
        self.mc = mc.trimmingCharacters(in: .whitespacesAndNewlines)
        self.loader = loader.trimmingCharacters(in: .whitespacesAndNewlines).lowercased()
        self.preferMirror = preferMirror
        self.fetch = fetch
    }

    func resolve(_ requirement: AddonRequirement) throws -> AddonArtifact {
        guard let selected = try artifact(requirement, matching: nil) else {
            throw incompatible(requirement)
        }
        return selected
    }

    // Match bytes rather than names, including a renamed jar or an older compatible release.
    func installedArtifact(_ requirement: AddonRequirement, sha1s: Set<String>) throws -> AddonArtifact? {
        guard !sha1s.isEmpty else { return nil }
        return try artifact(requirement, matching: sha1s)
    }

    private func incompatible(_ req: AddonRequirement) -> AddonCatalogError {
        AddonCatalogError("\(req.source)/\(req.projectID) · \(mc)/\(loader) · " + L("没有兼容的服务端文件。"))
    }

    private var acceptedLoaders: [String] {
        switch loader {
        case "paper": return ["paper", "spigot", "bukkit"]
        case "purpur": return ["purpur", "paper", "spigot", "bukkit"]
        case "spigot": return ["spigot", "bukkit"]
        case "waterfall": return ["waterfall", "bungeecord"]
        case "forge", "neoforge", "fabric", "quilt", "bukkit", "folia", "velocity", "bungeecord", "sponge":
            return [loader]
        default: return []
        }
    }

    private func artifact(_ req: AddonRequirement, matching hashes: Set<String>?) throws -> AddonArtifact? {
        guard !mc.isEmpty, !acceptedLoaders.isEmpty else {
            throw AddonCatalogError(L("请选择 Minecraft 版本和服务端加载器。"))
        }
        switch req.source {
        case "modrinth": return try modrinthArtifact(req, hashes)
        case "curseforge": return try curseForgeArtifact(req, hashes)
        default: throw AddonCatalogError(L("无法识别发布平台。"))
        }
    }

    static func fetchJSON(_ address: String, _ headers: [(String, String)]) throws -> Data {
        let requestHeaders = headers + [("Accept", "application/json"), ("User-Agent", "CoreCreate-Team/CCGSL-for-Mac")]
        guard let raw = ccgsl_http_get_headers_status(address, cloudHeadersJSON(requestHeaders), 18, 6) else {
            throw AddonCatalogError(L("无法连接发布平台。"))
        }
        let reply = cloudParseReplyJSON(String(cString: raw))
        guard (reply["curl"] as? Int) == 0, let code = reply["http"] as? Int else {
            throw AddonCatalogError(L("无法连接发布平台。"))
        }
        guard (200..<300).contains(code) else { throw AddonCatalogError("HTTP \(code)") }
        guard let body = reply["body"] as? String else { throw AddonCatalogError(L("发布平台的文件信息无效。")) }
        return Data(body.utf8)
    }

    private func decode<T: Decodable>(_ type: T.Type, key: String, fetchData: () throws -> Data) throws -> T {
        let data = try responses[key] ?? fetchData()
        guard let result = try? decoder.decode(type, from: data) else {
            throw AddonCatalogError(L("发布平台的文件信息无效。"))
        }
        responses[key] = data
        return result
    }

    private func modrinth<T: Decodable>(_ type: T.Type, _ path: String, query: [(String, String)] = []) throws -> T {
        let first = modrinthURL(path: path, params: query, mcim: preferMirror)
        if let result = try? decode(type, key: first, fetchData: { try fetch(first, []) }) {
            // Some mirrors lag behind a new release. Confirm an empty list at the origin.
            if !preferMirror || (result as? [MRVersion])?.isEmpty != true { return result }
        }
        let other = modrinthURL(path: path, params: query, mcim: !preferMirror)
        return try decode(type, key: other) { try fetch(other, []) }
    }

    private struct MRProject: Decodable {
        let id: String, slug: String, project_type: String
        let server_side: String?
    }
    private struct MRVersion: Decodable {
        struct Dependency: Decodable {
            let dependency_type: String, project_id: String?, version_id: String?
        }
        struct File: Decodable {
            let url: String, filename: String, primary: Bool, hashes: [String: String]
            let size: Int64?, file_type: String?
        }
        let id: String, project_id: String, version_type: String, date_published: String
        let game_versions: [String], loaders: [String], dependencies: [Dependency], files: [File]
        let status: String?, environment: String?
    }

    private func validMRID(_ id: String) -> Bool {
        !id.isEmpty && id.utf8.allSatisfy { (48...57).contains($0) || (65...90).contains($0) || (97...122).contains($0) }
    }

    private func mrVersion(_ id: String) throws -> MRVersion {
        guard validMRID(id) else { throw AddonCatalogError(L("发布平台的文件信息无效。")) }
        let version = try modrinth(MRVersion.self, "/v2/version/" + id)
        guard version.id == id, validMRID(version.project_id) else {
            throw AddonCatalogError(L("发布平台的文件信息无效。"))
        }
        return version
    }

    private func modrinthArtifact(_ req: AddonRequirement, _ hashes: Set<String>?) throws -> AddonArtifact? {
        let pinned = try req.versionID.map(mrVersion)
        let projectID = !req.projectID.isEmpty ? req.projectID : pinned?.project_id ?? ""
        guard validMRID(projectID) else { throw AddonCatalogError(L("发布平台的文件信息无效。")) }
        let project = try modrinth(MRProject.self, "/v2/project/" + projectID)
        guard project.id == projectID, ["mod", "plugin"].contains(project.project_type),
              project.server_side != "unsupported" else { throw incompatible(req) }

        let versions: [MRVersion]
        if let pinned { versions = [pinned] }
        else {
            let query = [("loaders", jsonArrayLiteral(acceptedLoaders)), ("game_versions", jsonArrayLiteral([mc])),
                         ("include_changelog", "false")]
            versions = try modrinth([MRVersion].self, "/v2/project/" + projectID + "/version", query: query)
        }
        let ranked = versions.filter { version in
            version.project_id == project.id && version.game_versions.contains(mc)
                && !Set(acceptedLoaders).isDisjoint(with: version.loaders)
                && !["client_only", "singleplayer_only"].contains(version.environment ?? "")
                && !["draft", "scheduled"].contains(version.status ?? "")
                && validMRID(version.id)
        }.sorted { left, right in
            let channels = ["release": 0, "beta": 1, "alpha": 2]
            let a = channels[left.version_type, default: 3], b = channels[right.version_type, default: 3]
            return a == b ? left.date_published > right.date_published : a < b
        }
        for version in ranked {
            guard let file = version.files.first(where: { $0.primary }) ?? version.files.first,
                  file.file_type == nil || file.file_type == "unknown", safeJar(file.filename),
                  let sha = file.hashes["sha1"]?.lowercased(), validHash(sha),
                  hashes?.contains(sha) ?? true else { continue }
            let dependencies = try version.dependencies.filter { $0.dependency_type == "required" }.map { dep in
                var id = dep.project_id ?? ""
                if id.isEmpty, let versionID = dep.version_id { id = try mrVersion(versionID).project_id }
                guard validMRID(id), dep.version_id.map(validMRID) ?? true else {
                    throw AddonCatalogError(L("发布平台未提供可识别的必需前置。"))
                }
                return AddonRequirement(source: req.source, projectID: id, versionID: dep.version_id)
            }
            return try makeArtifact(AddonRequirement(source: req.source, projectID: project.id, versionID: version.id),
                                    file.filename, file.url, sha, file.size, dependencies)
        }
        return nil
    }

    // Search and checkout share the same route. MCIM's public adapter never receives an API key.
    static func curseForgeData(path: String, preferMirror: Bool, fetch: Fetch = fetchJSON) throws -> Data {
        guard path.hasPrefix("/v1/"), !path.contains("#"),
              path.rangeOfCharacter(from: .controlCharacters) == nil else {
            throw AddonCatalogError(L("发布平台的文件信息无效。"))
        }
        let official = "https://api.curseforge.com"
        var base = cfgString("ModpackConverter", "CurseForgeBaseUrl", official)
        while base.hasSuffix("/") { base.removeLast() }
        guard let api = URLComponents(string: base), let host = api.host?.lowercased(),
              api.user == nil, api.password == nil, api.query == nil, api.fragment == nil,
              api.scheme == "https" || (api.scheme == "http" && ["127.0.0.1", "::1", "[::1]", "localhost"].contains(host))
        else { throw AddonCatalogError(L("发布平台的文件信息无效。")) }
        let key = curseForgeKey()
        let isMirrorHost = host == "mod.mcimirror.top"
        let privateHeaders = key.isEmpty || isMirrorHost ? [] : [("x-api-key", key)]
        var routes: [(String, [(String, String)])] = []
        if base != official {
            // An explicitly configured gateway or test server is authoritative.
            routes = [(base, privateHeaders)]
        } else {
            if !key.isEmpty { routes.append((base, privateHeaders)) }
            if preferMirror { routes.insert((kMcimCurseForge, []), at: 0) }
            else { routes.append((kMcimCurseForge, [])) }
        }
        var failure: Error = AddonCatalogError(L("无法连接发布平台。"))
        for (root, headers) in routes {
            do {
                let data = try fetch(root + path, headers)
                guard let json = try? JSONSerialization.jsonObject(with: data) as? [String: Any],
                      let payload = json["data"], !(payload is NSNull) else {
                    throw AddonCatalogError(L("发布平台的文件信息无效。"))
                }
                return data
            } catch { failure = error }
        }
        throw failure
    }

    private func cfGet<T: Decodable>(_ type: T.Type, path: String) throws -> CFResponse<T> {
        try decode(CFResponse<T>.self, key: path) {
            try Self.curseForgeData(path: path, preferMirror: preferMirror, fetch: fetch)
        }
    }

    private struct CFResponse<T: Decodable>: Decodable {
        struct Page: Decodable { let index: Int, resultCount: Int, totalCount: Int }
        let data: T
        let pagination: Page?
    }
    private struct CFProject: Decodable {
        let id: Int, gameId: Int, classId: Int
    }
    private struct CFFile: Decodable {
        struct Dependency: Decodable { let modId: Int, relationType: Int }
        struct Hash: Decodable { let value: String, algo: Int }
        let id: Int, modId: Int, gameId: Int, releaseType: Int
        let fileName: String, gameVersions: [String], fileDate: String
        let hashes: [Hash], dependencies: [Dependency], downloadUrl: String?
        let fileLength: Int64?, isAvailable: Bool?, exposeAsAlternative: Bool?
    }
    private var cfLoader: Int? { ["forge": 1, "fabric": 4, "quilt": 5, "neoforge": 6][loader] }

    private func cfFileMatches(_ file: CFFile, project: Int) -> Bool {
        let tags = Set(file.gameVersions.map { $0.lowercased() })
        guard file.gameId == 432, file.modId == project, file.isAvailable != false, file.exposeAsAlternative != true,
              file.gameVersions.contains(mc), !(tags.contains("client") && !tags.contains("server")) else { return false }
        if cfLoader != nil { return tags.contains(loader) }
        let pluginTags = tags.intersection(["bukkit", "paper", "spigot", "purpur", "folia", "bungeecord", "waterfall", "velocity", "sponge"])
        if !pluginTags.isEmpty { return !pluginTags.isDisjoint(with: acceptedLoaders) }
        // The Bukkit class often only declares game versions. It cannot establish Folia or proxy support.
        return acceptedLoaders.contains("bukkit")
    }

    private func curseForgeArtifact(_ req: AddonRequirement, _ hashes: Set<String>?) throws -> AddonArtifact? {
        guard let projectID = Int(req.projectID), projectID > 0, String(projectID) == req.projectID else {
            throw AddonCatalogError(L("发布平台的文件信息无效。"))
        }
        let projectPath = "/v1/mods/" + String(projectID)
        let project = try cfGet(CFProject.self, path: projectPath).data
        guard project.gameId == 432, project.id == projectID, project.classId == (cfLoader == nil ? 5 : 6) else {
            throw incompatible(req)
        }
        let path = projectPath + "/files"
        var files: [CFFile] = []
        if let pin = req.versionID {
            guard let id = Int(pin), id > 0, String(id) == pin else { throw incompatible(req) }
            let file = try cfGet(CFFile.self, path: path + "/" + pin).data
            guard file.id == id else { throw incompatible(req) }
            files = [file]
        } else {
            var index = 0
            while true {
                var query = URLComponents(string: path)!
                var items = [URLQueryItem(name: "gameVersion", value: mc), URLQueryItem(name: "pageSize", value: "50"),
                             URLQueryItem(name: "index", value: String(index))]
                if let cfLoader { items.append(URLQueryItem(name: "modLoaderType", value: String(cfLoader))) }
                query.queryItems = items
                let page = try cfGet([CFFile].self, path: query.string!)
                files.append(contentsOf: page.data)
                guard let pagination = page.pagination else { break }
                guard pagination.index == index, pagination.resultCount == page.data.count else {
                    throw AddonCatalogError(L("发布平台的文件信息无效。"))
                }
                index += page.data.count
                if index >= pagination.totalCount || page.data.isEmpty { break }
            }
        }
        let ranked = files.filter { cfFileMatches($0, project: projectID) }.sorted { a, b in
            a.releaseType == b.releaseType ? a.fileDate > b.fileDate : a.releaseType < b.releaseType
        }
        for file in ranked {
            guard safeJar(file.fileName), let sha = file.hashes.first(where: { $0.algo == 1 })?.value.lowercased(),
                  validHash(sha), hashes?.contains(sha) ?? true else { continue }
            let deps = try file.dependencies.filter { $0.relationType == 3 }.map { dep in
                guard dep.modId > 0 else { throw AddonCatalogError(L("发布平台未提供可识别的必需前置。")) }
                return AddonRequirement(source: req.source, projectID: String(dep.modId))
            }
            var address = file.downloadUrl ?? ""
            if address.isEmpty {
                address = try cfGet(String.self, path: path + "/\(file.id)/download-url").data
            }
            return try makeArtifact(AddonRequirement(source: req.source, projectID: req.projectID, versionID: String(file.id)),
                                    file.fileName, address, sha, file.fileLength, deps)
        }
        return nil
    }

    private func safeJar(_ name: String) -> Bool {
        let unsafe = CharacterSet(charactersIn: "/\\:").union(.controlCharacters)
        let lower = name.lowercased()
        return !name.hasPrefix(".") && name.utf8.count <= 255 && name.rangeOfCharacter(from: unsafe) == nil
            && lower.hasSuffix(".jar") && !["-sources.jar", "-javadoc.jar", "-dev.jar"].contains(where: lower.hasSuffix)
    }

    private func validHash(_ hash: String) -> Bool {
        hash.utf8.count == 40 && hash.utf8.allSatisfy { (48...57).contains($0) || (97...102).contains($0) }
    }

    private func makeArtifact(_ req: AddonRequirement, _ name: String, _ rawURL: String, _ sha1: String,
                              _ size: Int64?, _ deps: [AddonRequirement]) throws -> AddonArtifact {
        guard let url = URL(string: rawURL), url.scheme?.lowercased() == "https", let host = url.host?.lowercased(),
              !host.isEmpty, url.user == nil, url.password == nil, size.map({ $0 > 0 }) ?? true else {
            throw AddonCatalogError(L("发布平台的文件信息无效。"))
        }
        let knownCDN = ["cdn.modrinth.com", "edge.forgecdn.net", "mediafilez.forgecdn.net"].contains(host)
        let address = mirrorFileURL(rawURL, useMcim: preferMirror && knownCDN)
        let primary = URL(string: address) ?? url
        return AddonArtifact(requirement: req, name: name, url: primary, sha1: sha1, dependencies: deps,
                             fallbackURL: primary == url ? nil : url, size: size)
    }
}
