import SwiftUI

struct QueuedAddon: Identifiable {
    let hit: ModHit
    let directory: String
    let minecraft: String
    let loader: String
    var id: String { hit.id }

    var item: AddonBatchItem {
        AddonBatchItem(requirement: AddonRequirement(source: hit.source, projectID: hit.projectID),
                       directory: directory, mc: minecraft, loader: loader)
    }
}

/// The server directory is captured when an item is added. Changing pages or the server picker
/// cannot change the destination of queued or in-flight installs.
@Observable
final class AddonCart {
    private(set) var entries: [String: [QueuedAddon]] = [:]
    private(set) var installing: Set<String> = []
    private(set) var messages: [String: String] = [:]
    private(set) var failures: Set<String> = []
    private(set) var revisions: [String: Int] = [:]

    func add(_ entry: QueuedAddon, to root: String) {
        guard !root.isEmpty, !installing.contains(root) else { return }
        var items = entries[root] ?? []
        if let index = items.firstIndex(where: { $0.id == entry.id }) {
            items[index] = entry
        } else {
            items.append(entry)
        }
        entries[root] = items
        messages[root] = nil
        failures.remove(root)
    }

    func remove(_ id: String, from root: String) {
        guard !installing.contains(root) else { return }
        entries[root]?.removeAll { $0.id == id }
        messages[root] = nil
        failures.remove(root)
    }

    func install(root: String, preferMirror: Bool) {
        guard !root.isEmpty, let items = entries[root], !items.isEmpty,
              installing.insert(root).inserted else { return }
        failures.remove(root)
        messages[root] = L("正在检查必需前置…")
        DispatchQueue.global(qos: .userInitiated).async {
            let outcome = Result {
                try AddonBatchInstaller.install(items.map(\.item), serverRoot: URL(fileURLWithPath: root),
                                                preferMirror: preferMirror) { note in
                    DispatchQueue.main.async { self.messages[root] = note }
                }
            }
            DispatchQueue.main.async {
                self.installing.remove(root)
                switch outcome {
                case .success(let result):
                    self.entries[root] = nil
                    self.messages[root] = String(format: L("安装完成 · 新增 %d 个，已存在 %d 个"),
                                                 result.installed.count, result.existing.count)
                    self.revisions[root, default: 0] += 1
                case .failure(let error):
                    self.failures.insert(root)
                    self.messages[root] = error.localizedDescription
                }
            }
        }
    }
}

struct AddonCartSection: View {
    let cart: AddonCart
    let root: String
    let serverName: String
    let preferMirror: Bool
    let edit: (QueuedAddon) -> Void

    @State private var expanded = false

    var body: some View {
        let items = cart.entries[root] ?? []
        let busy = cart.installing.contains(root)
        Card {
            VStack(alignment: .leading, spacing: 8) {
                HStack {
                    Button {
                        expanded.toggle()
                    } label: {
                        HStack(spacing: 6) {
                            Image(systemName: expanded ? "chevron.down" : "chevron.right")
                            Label(L("待安装") + " (\(items.count))", systemImage: "cart")
                                .font(.headline)
                        }
                    }.buttonStyle(.plain)
                    Text(serverName).foregroundStyle(.secondary).lineLimit(1)
                    Spacer()
                    if busy { ProgressView().controlSize(.small) }
                    Button(L("安装队列")) { cart.install(root: root, preferMirror: preferMirror) }
                        .disabled(items.isEmpty || busy)
                }
                if expanded && !items.isEmpty {
                    ForEach(items) { entry in
                        HStack {
                            VStack(alignment: .leading) {
                                Text(entry.hit.title).lineLimit(1)
                                Text("\(entry.minecraft) · \(entry.loader) · \(entry.directory)")
                                    .font(.caption).foregroundStyle(.secondary)
                            }
                            Spacer()
                            Button(L("安装选项")) { edit(entry) }
                                .accessibilityLabel(L("安装选项") + " " + entry.hit.title)
                            Button(L("移出队列")) { cart.remove(entry.id, from: root) }
                                .accessibilityLabel(L("移出队列") + " " + entry.hit.title)
                        }
                        .controlSize(.small).disabled(busy)
                    }
                }
                if let message = cart.messages[root] {
                    Text(message).font(.caption)
                        .foregroundStyle(cart.failures.contains(root) ? Color.red : .secondary)
                        .textSelection(.enabled)
                } else if !items.isEmpty || expanded {
                    Text(L("安装时会自动补齐这台服务器缺少的必需前置。"))
                        .font(.caption).foregroundStyle(.secondary)
                }
            }
            .frame(maxWidth: .infinity, alignment: .leading)
        }
    }
}

let addonPluginLoaders = ["paper", "purpur", "spigot", "bukkit", "folia", "velocity", "waterfall", "bungeecord", "sponge"]
let addonModLoaders = ["fabric", "forge", "neoforge", "quilt"]

func addonLoaders(for server: ServerItem) -> [String] {
    let kind = [server.serverType, server.customKind, server.coreFile].joined(separator: " ").lowercased()
    guard server.containerKind.isEmpty else { return [] }
    var loaders: [String] = []
    if kind.contains("neoforge") || kind.contains("youer") { loaders.append("neoforge") }
    else if ["forge", "arclight", "mohist", "magma", "catserver"].contains(where: kind.contains) { loaders.append("forge") }
    else if kind.contains("quilt") { loaders.append("quilt") }
    else if kind.contains("fabric") { loaders.append("fabric") }

    if let plugin = ["folia", "purpur", "paper", "spigot", "velocity", "waterfall", "bungeecord", "sponge", "bukkit"]
        .first(where: kind.contains) { loaders.append(plugin) }
    else if ["leaves", "pluto", "leaf", "divinemc", "canvas"].contains(where: kind.contains) { loaders.append("paper") }
    else if ["arclight", "mohist", "magma", "catserver", "youer"].contains(where: kind.contains) { loaders.append("bukkit") }
    return loaders
}

func addonSearchLoaders(_ loaders: [String]) -> [String] {
    var result = loaders
    for loader in loaders {
        switch loader {
        case "paper", "purpur": result += ["paper", "spigot", "bukkit"]
        case "spigot": result.append("bukkit")
        case "waterfall": result.append("bungeecord")
        default: break
        }
    }
    var seen: Set<String> = []
    return result.filter { seen.insert($0).inserted }
}
