#pragma once

// 启动脚本生成与模组标识提取/过滤。
// 仅在 CCGSLModpackConverter 相关 cpp 的 namespace ccgsl 内按序包含。

namespace {
struct JarMeta {
    std::string path;
    std::string fileName;
    std::string modId;
    bool hasMixinConfig = false;
    bool mixinHasServer = false;
    bool mixinHasCommon = false;
    bool mixinHasClient = false;
    double mixinClientRatio = 0.0;
};

bool isClientNamespace(const std::string& className)
{
    std::string n = className;
    std::replace(n.begin(), n.end(), '.', '/');
    static const std::vector<std::string> namespaces = {
        "net/minecraft/client", "net/optifine", "shadersmod",
        "net/coderbot/iris", "net/irisshaders/iris", "me/jellysquid",
    };
    for (const auto& ns : namespaces) {
        if (startsWith(n, ns)) {
            return true;
        }
    }
    return false;
}

JarMeta extractJarMeta(const std::string& jarPath)
{
    JarMeta meta;
    meta.path = jarPath;
    meta.fileName = wideToUtf8(std::filesystem::path(utf8ToWide(jarPath)).filename().wstring());

    // fabric.mod.json → id
    const std::string fabricJson = readZipEntry(jarPath, "fabric.mod.json");
    if (!fabricJson.empty()) {
        try {
            const json fj = json::parse(fabricJson);
            meta.modId = jget(fj, "id", std::string());
        } catch (...) {
        }
    }
    // mods.toml / neoforge.mods.toml → [[mods]] 第一个 modId
    if (meta.modId.empty()) {
        std::string toml = readZipEntry(jarPath, "META-INF/mods.toml");
        if (toml.empty()) {
            toml = readZipEntry(jarPath, "META-INF/neoforge.mods.toml");
        }
        if (!toml.empty()) {
            meta.modId = firstModIdFromToml(toml);
        }
    }

    // Mixin 配置:META-INF/*.mixins.json
    std::vector<std::string> allClasses;
    for (const auto& entry : listZipEntries(jarPath)) {
        if (!startsWith(entry, "META-INF/") || !endsWith(toLowerCopy(entry), ".mixins.json")) {
            continue;
        }
        const std::string mxText = readZipEntry(jarPath, entry);
        if (mxText.empty()) {
            continue;
        }
        try {
            const json mx = json::parse(mxText);
            meta.hasMixinConfig = true;
            const json serverArr = subArr(mx, "server");
            const json commonArr = subArr(mx, "mixins");
            const json clientArr = subArr(mx, "client");
            if (serverArr.is_array() && !serverArr.empty()) {
                meta.mixinHasServer = true;
            }
            if (commonArr.is_array() && !commonArr.empty()) {
                meta.mixinHasCommon = true;
            }
            if (clientArr.is_array() && !clientArr.empty()) {
                meta.mixinHasClient = true;
            }
            for (const auto* arr : { &serverArr, &commonArr, &clientArr }) {
                for (const auto& c : *arr) {
                    if (c.is_string()) {
                        allClasses.push_back(c.get<std::string>());
                    }
                }
            }
        } catch (...) {
        }
    }
    if (!allClasses.empty()) {
        int clientCount = 0;
        for (const auto& c : allClasses) {
            if (isClientNamespace(c)) {
                ++clientCount;
            }
        }
        meta.mixinClientRatio =
            static_cast<double>(clientCount) / static_cast<double>(allClasses.size());
    }
    return meta;
}

// 哈希 + Modrinth(§6.2,默认开):1=客户端,2=服务端可用,0=未判定。
int verdictHashModrinth(const std::string& jarPath, const std::atomic<bool>& cancel,
                        const std::function<void(const std::string&)>& logCb)
{
    const std::string sha1 = fileSha1(jarPath);
    if (sha1.empty()) {
        return 0;
    }
    int status = 0;
    std::string body, e;
    if (!httpRequest({"GET", std::string(kModrinthBase) + "/version_file/" + sha1 + "?algorithm=sha1",
                     {}, "", cancel, status, body, e})) {
        return 0;
    }
    if (status == 404) {
        return 0; // 未收录
    }
    if (status != 200) {
        return 0;
    }
    std::string projectId;
    try {
        const json vf = json::parse(body);
        projectId = jget(vf, "project_id", std::string());
    } catch (...) {
        return 0;
    }
    if (projectId.empty()) {
        return 0;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(200)); // 限速
    if (!httpRequest({"GET", std::string(kModrinthBase) + "/project/" + projectId, {}, "", cancel,
                     status, body, e})
        || status != 200) {
        return 0;
    }
    try {
        const json project = json::parse(body);
        const std::string clientSide = jget(project, "client_side", std::string());
        const std::string serverSide = jget(project, "server_side", std::string());
        if (clientSide == "required" && serverSide == "unsupported") {
            return 1;
        }
        return 2;
    } catch (...) {
        return 0;
    }
}

// Mixin 分析(§6.4,默认开)
int verdictMixin(const JarMeta& meta)
{
    if (!meta.hasMixinConfig) {
        return 0; // 无 mixin 配置 → 未判定
    }
    if (meta.mixinHasServer || meta.mixinHasCommon) {
        return 2; // 服务端可用
    }
    if (meta.mixinHasClient) {
        return 1; // 仅存在 client 段 → 客户端
    }
    if (meta.mixinClientRatio >= 0.8) {
        return 1; // 类名 ≥80% 落在客户端命名空间
    }
    return 0;
}

// MCmod(§6.3,默认关):站内搜索 + 详情页"运行环境"解析;网络失败静默跳过。
int verdictMcmod(const std::string& modId, const std::atomic<bool>& cancel)
{
    if (modId.empty()) {
        return 0;
    }
    try {
        int status = 0;
        std::string body, e;
        // mcmod.cn 站内搜索
        if (!httpRequest({"GET", "https://search.mcmod.cn/s?key=" + modId, {}, "", cancel, status,
                         body, e})
            || status != 200) {
            return 0;
        }
        // 提取第一个详情链接(class/item)
        std::string detailUrl;
        const std::vector<std::string> markers = { "/class/", "/item/" };
        for (const auto& m : markers) {
            const size_t pos = body.find(m);
            if (pos != std::string::npos) {
                size_t start = pos;
                // 向前回溯到 href=" 或 url 起始
                const size_t href = body.rfind("href=\"", start);
                if (href != std::string::npos) {
                    start = href + 6;
                }
                size_t end = body.find('"', start);
                if (end != std::string::npos) {
                    detailUrl = body.substr(start, end - start);
                    if (!startsWith(detailUrl, "http")) {
                        detailUrl = "https://www.mcmod.cn" + detailUrl;
                    }
                }
                break;
            }
        }
        if (detailUrl.empty()) {
            return 0;
        }
        if (!httpRequest({"GET", detailUrl, {}, "", cancel, status, body, e}) || status != 200) {
            return 0;
        }
        // 在"运行环境"附近窗口内判断客户端/服务端
        const size_t envPos = body.find("运行环境");
        if (envPos == std::string::npos) {
            return 0;
        }
        const std::string window = body.substr(envPos, std::min<size_t>(2048, body.size() - envPos));
        const bool hasClient = window.find("客户端") != std::string::npos;
        const bool hasServer = window.find("服务端") != std::string::npos;
        if (hasClient && !hasServer) {
            return 1;
        }
        return 0;
    } catch (...) {
        return 0;
    }
}

// 社区客户端模组数据库(§6.1,默认关):批量 POST,静默失败。
std::map<std::string, bool> queryCommunityDb(const std::vector<std::string>& modIds,
                                             const std::atomic<bool>& cancel)
{
    std::map<std::string, bool> out;
    const std::string url =
        CCGSLConfigManager::instance().value("ModpackConverter", "CommunityDbUrl", "");
    if (url.empty() || modIds.empty()) {
        return out;
    }
    json req;
    req["modids"] = modIds;
    int status = 0;
    std::string body, e;
    if (!httpRequest({"POST", url, {}, req.dump(), cancel, status, body, e}) || status != 200) {
        return out;
    }
    try {
        const json resp = json::parse(body);
        for (const auto& id : modIds) {
            if (resp.is_object() && resp.contains(id) && resp[id].is_boolean()) {
                out[id] = resp[id].get<bool>();
            }
        }
    } catch (...) {
    }
    return out;
}

// §6 主流程:把判定为"客户端"的 jar 移入 client-mods,统计移出/保留数。
void filterClientMods(const std::string& workDir, const std::atomic<bool>& cancel,
                      const std::function<void(const std::string&)>& logCb, int& moved, int& kept)
{
    moved = 0;
    kept = 0;
    const std::string modsDir = workDir + "/mods";
    std::vector<std::string> jars;
    {
        std::error_code ec;
        const std::filesystem::path dir(std::filesystem::path(utf8ToWide(modsDir)));
        if (!std::filesystem::is_directory(dir, ec)) {
            return;
        }
        for (const auto& e : std::filesystem::directory_iterator(dir, ec)) {
            if (ec) {
                break;
            }
            if (e.is_regular_file(ec)) {
                const std::string fn = wideToUtf8(e.path().filename().wstring());
                if (endsWith(toLowerCopy(fn), ".jar")) {
                    jars.push_back(modsDir + "/" + fn);
                }
            }
        }
    }
    if (jars.empty()) {
        return;
    }

    std::vector<JarMeta> metas;
    metas.reserve(jars.size());
    for (const auto& j : jars) {
        metas.push_back(extractJarMeta(j));
    }
    std::vector<int> verdicts(jars.size(), 0);

    const bool filterHash =
        CCGSLConfigManager::instance().boolValue("ModpackConverter", "FilterHashModrinth", true);
    const bool filterMixin =
        CCGSLConfigManager::instance().boolValue("ModpackConverter", "FilterMixin", true);
    const bool filterMcmod =
        CCGSLConfigManager::instance().boolValue("ModpackConverter", "FilterMcmod", false);
    const bool filterCommunity =
        CCGSLConfigManager::instance().boolValue("ModpackConverter", "FilterCommunityDb", false);

    // 高优先 → 低优先:哈希+Modrinth > Mixin > MCmod > 社区库。
    if (filterHash) {
        // 并发 4 路哈希查询(网络等待为主,显著缩短耗时);每 10 个更新一次状态。
        const size_t n = jars.size();
        std::atomic<size_t> next{ 0 };
        std::atomic<size_t> doneCount{ 0 };
        auto worker = [&]() {
            for (;;) {
                if (cancel) {
                    return;
                }
                const size_t i = next.fetch_add(1);
                if (i >= n) {
                    return;
                }
                if (verdicts[i] == 0) {
                    verdicts[i] = verdictHashModrinth(jars[i], cancel, logCb);
                }
                const size_t dn = doneCount.fetch_add(1) + 1;
                if (dn % 10 == 0 || dn == n) {
                    logCb("过滤模组: " + std::to_string(dn) + "/" + std::to_string(n));
                }
            }
        };
        std::vector<std::thread> pool;
        const size_t threads = std::min<size_t>(4, n);
        for (size_t t = 0; t < threads; ++t) {
            pool.emplace_back(worker);
        }
        for (auto& t : pool) {
            t.join();
        }
        if (cancel) {
            return;
        }
    }
    if (filterMixin) {
        for (size_t i = 0; i < jars.size(); ++i) {
            if (verdicts[i] == 0) {
                verdicts[i] = verdictMixin(metas[i]);
            }
        }
    }
    if (filterMcmod) {
        for (size_t i = 0; i < jars.size(); ++i) {
            if (cancel) {
                return;
            }
            if (verdicts[i] == 0) {
                verdicts[i] = verdictMcmod(metas[i].modId, cancel);
            }
        }
    }
    if (filterCommunity) {
        std::vector<std::string> undecidedIds;
        for (size_t i = 0; i < jars.size(); ++i) {
            if (verdicts[i] == 0 && !metas[i].modId.empty()) {
                undecidedIds.push_back(metas[i].modId);
            }
        }
        const auto db = queryCommunityDb(undecidedIds, cancel);
        for (size_t i = 0; i < jars.size(); ++i) {
            if (verdicts[i] == 0) {
                const auto it = db.find(metas[i].modId);
                if (it != db.end() && it->second) {
                    verdicts[i] = 1;
                }
            }
        }
    }

    // 移出客户端模组
    for (size_t i = 0; i < jars.size(); ++i) {
        if (cancel) {
            return;
        }
        if (verdicts[i] == 1) {
            std::error_code ec;
            std::filesystem::create_directories(
                std::filesystem::path(utf8ToWide(workDir + "/client-mods")), ec);
            const std::string dest = workDir + "/client-mods/" + metas[i].fileName;
            ec.clear();
            std::filesystem::rename(std::filesystem::path(utf8ToWide(jars[i])),
                                    std::filesystem::path(utf8ToWide(dest)), ec);
            if (ec) {
                ec.clear();
                copyPath(jars[i], dest);
                std::filesystem::remove(std::filesystem::path(utf8ToWide(jars[i])), ec);
            }
            logCb("移出客户端模组: " + metas[i].fileName);
            ++moved;
        } else {
            ++kept;
        }
    }
}

} // namespace

