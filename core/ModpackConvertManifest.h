#pragma once

// 整合包清单/TOML/zip 解析与 HTTP 请求小工具。
// 仅在 CCGSLModpackConverter 相关 cpp 的 namespace ccgsl 内按序包含。

namespace {
constexpr auto kUserAgent = L"CCGSL/1.0";
constexpr auto kModrinthBase = "https://api.modrinth.com/v2";


std::string toLowerCopy(std::string s)
{
    return toLower(s);
}

std::string fileStem(const std::string& path)
{
    std::string s = path;
    const size_t slash = s.find_last_of("/\\");
    if (slash != std::string::npos) {
        s = s.substr(slash + 1);
    }
    const size_t dot = s.find_last_of('.');
    if (dot != std::string::npos && dot != 0) {
        s = s.substr(0, dot);
    }
    return s;
}

// 目录名安全化:仅保留 ASCII 字母/数字/常用符号,其余替换为 '_'。
// 工作目录会经 removePath/copyPath(narrow path)操作,ASCII 化可规避编码问题。
std::string sanitizeDirName(const std::string& name)
{
    std::string out;
    for (const unsigned char c : name) {
        if (c >= 0x80) {
            continue; // 丢弃非 ASCII 字符
        }
        if (std::isalnum(c) || c == '-' || c == '_' || c == '.' || c == ' ') {
            out += static_cast<char>(c);
        } else {
            out += '_';
        }
    }
    // 折叠多余下划线,去首尾空白
    std::string collapsed;
    bool lastUnderscore = false;
    for (char c : trim(out)) {
        if (c == ' ') {
            c = '_';
        }
        if (c == '_') {
            if (!lastUnderscore) {
                collapsed += c;
            }
            lastUnderscore = true;
        } else {
            collapsed += c;
            lastUnderscore = false;
        }
    }
    while (!collapsed.empty() && (collapsed.front() == '_' || collapsed.front() == '.')) {
        collapsed.erase(0, 1);
    }
    while (!collapsed.empty() && collapsed.back() == '.') {
        collapsed.pop_back();
    }
    return collapsed.empty() ? "Modpack" : collapsed;
}

// SHA-1/fileSha1 统一实现见 core/CCGSLHttpDownload.h。


std::string unquoteToml(std::string s)
{
    s = trim(s);
    if (s.size() >= 2 && s.front() == '"' && s.back() == '"') {
        return s.substr(1, s.size() - 2);
    }
    if (s.size() >= 2 && s.front() == '\'' && s.back() == '\'') {
        return s.substr(1, s.size() - 2);
    }
    return s;
}

// map<section, map<key,string>>;数组 [a, b] 原样保存;同名键保留第一个值。
std::map<std::string, std::map<std::string, std::string>> parseTomlSubset(const std::string& text)
{
    std::map<std::string, std::map<std::string, std::string>> result;
    std::string section;
    std::istringstream iss(text);
    std::string line;
    while (std::getline(iss, line)) {
        const std::string t = trim(line);
        if (t.empty() || t[0] == '#') {
            continue;
        }
        if (t[0] == '[') {
            // [section] 或 [[section]]
            const size_t start = t.find_first_not_of('[');
            const size_t end = t.find_last_not_of(']');
            if (start == std::string::npos || end == std::string::npos || end < start) {
                continue;
            }
            section = trim(t.substr(start, end - start + 1));
            continue;
        }
        const size_t eq = t.find('=');
        if (eq == std::string::npos) {
            continue;
        }
        const std::string key = trim(t.substr(0, eq));
        const std::string value = unquoteToml(t.substr(eq + 1));
        if (!key.empty()) {
            result[section].emplace(key, value);
        }
    }
    return result;
}

std::string firstModIdFromToml(const std::string& text)
{
    const auto toml = parseTomlSubset(text);
    const auto it = toml.find("mods");
    if (it == toml.end()) {
        return std::string();
    }
    const auto k = it->second.find("modId");
    return k == it->second.end() ? std::string() : k->second;
}


bool safeRelativeName(const std::string& name)
{
    if (name.empty() || name.front() == '/' || name.find('\\') != std::string::npos) {
        return false;
    }
    size_t start = 0;
    for (;;) {
        const size_t pos = name.find('/', start);
        const std::string part = name.substr(start, pos == std::string::npos ? std::string::npos : pos - start);
        if (part == "..") {
            return false;
        }
        if (pos == std::string::npos) {
            break;
        }
        start = pos + 1;
    }
    return true;
}

// Only the eventual server owner can accept the root Minecraft EULA. Keep
// unrelated files named eula.txt in nested directories.
bool isRootEulaPath(const std::string& path)
{
    size_t start = 0;
    while (start < path.size()) {
        const size_t slash = path.find('/', start);
        const std::string part = path.substr(start, slash == std::string::npos
                                                        ? std::string::npos : slash - start);
        if (!part.empty() && part != ".") {
            return toLowerCopy(part) == "eula.txt";
        }
        if (slash == std::string::npos) {
            break;
        }
        start = slash + 1;
    }
    return false;
}

std::vector<std::string> listZipEntries(const std::string& zipPath)
{
    std::vector<std::string> out;
    // 宽路径 open:unzOpen64 内部 fopen 走 ANSI 代码页,中文/emoji 路径下
    // 整合包直接读不了(空列表 → 「清单缺失」)。
    unzFile zip = static_cast<unzFile>(openZipReadUtf8(zipPath));
    if (zip == nullptr) {
        return out;
    }
    if (unzGoToFirstFile(zip) != UNZ_OK) {
        unzClose(zip);
        return out;
    }
    std::string name(4096, '\0');
    do {
        unz_file_info64 info;
        if (unzGetCurrentFileInfo64(zip, &info, name.data(), static_cast<uLong>(name.size()),
                                    nullptr, 0, nullptr, 0) != UNZ_OK) {
            break;
        }
        out.push_back(zipEntryNameToUtf8(name.c_str(), info.flag));
    } while (unzGoToNextFile(zip) == UNZ_OK);
    unzClose(zip);
    return out;
}

// 只解压 prefix/ 前缀条目(去前缀后写入 destDir);跳过 prefix/ 目录条目本身。
// 返回解出的文件数;网络/压缩包错误返回 false 并填 error。
bool extractOverrides(const std::string& zipPath, const std::string& destDir,
                      const std::string& prefix, const std::atomic<bool>& cancel,
                      std::string& error, int& extracted)
{
    extracted = 0;
    unzFile zip = static_cast<unzFile>(openZipReadUtf8(zipPath));
    if (zip == nullptr) {
        error = "压缩包读取失败";
        return false;
    }
    if (unzGoToFirstFile(zip) != UNZ_OK) {
        unzClose(zip);
        error = "压缩包为空";
        return false;
    }
    const std::string want = prefix.empty() ? std::string("overrides") : prefix;
    std::string entryName(4096, '\0');
    std::string buffer(256 * 1024, '\0');
    bool ok = true;
    do {
        if (cancel) {
            ok = false;
            error = "用户取消";
            break;
        }
        unz_file_info64 info;
        if (unzGetCurrentFileInfo64(zip, &info, entryName.data(),
                                    static_cast<uLong>(entryName.size()),
                                    nullptr, 0, nullptr, 0) != UNZ_OK) {
            ok = false;
            error = "读取压缩包条目失败";
            break;
        }
        const std::string name = zipEntryNameToUtf8(entryName.c_str(), info.flag);
        if (!safeRelativeName(name)) {
            ok = false;
            error = "压缩包包含不安全路径: " + name;
            break;
        }
        // 只处理 prefix/ 前缀(不含目录条目本身)
        if (name.compare(0, want.size(), want) != 0 || name.size() <= want.size()
            || name[want.size()] != '/') {
            continue;
        }
        const std::string rel = name.substr(want.size() + 1);
        if (rel.empty() || isRootEulaPath(rel)) {
            continue;
        }
        const std::string targetPath = destDir + "/" + rel;
        const bool isDir = (info.external_fa & 0x10) != 0 || (!name.empty() && name.back() == '/');
        if (isDir) {
            std::error_code ec;
            std::filesystem::create_directories(std::filesystem::path(utf8ToWide(targetPath)), ec);
            continue;
        }
        std::error_code ec;
        std::filesystem::create_directories(
            std::filesystem::path(utf8ToWide(targetPath)).parent_path(), ec);
        if (unzOpenCurrentFile(zip) != UNZ_OK) {
            ok = false;
            error = "打开压缩包条目失败: " + name;
            break;
        }
        std::ofstream out(std::filesystem::path(utf8ToWide(targetPath)),
                          std::ios::binary | std::ios::trunc);
        if (!out.is_open()) {
            unzCloseCurrentFile(zip);
            ok = false;
            error = "写入文件失败: " + targetPath;
            break;
        }
        int n = 0;
        while ((n = unzReadCurrentFile(zip, buffer.data(),
                                       static_cast<unsigned>(buffer.size()))) > 0) {
            out.write(buffer.data(), n);
        }
        out.close();
        unzCloseCurrentFile(zip);
        ++extracted;
    } while (unzGoToNextFile(zip) == UNZ_OK);
    unzClose(zip);
    return ok;
}


// 通用请求的参数包。
struct HttpRequestSpec {
    std::string method;
    std::string url;
    std::map<std::string, std::string> headers;
    std::string body;
    const std::atomic<bool>& cancel;
    int& status;
    std::string& outBody;
    std::string& err;
};

// 通用请求;返回 false 表示网络层失败(此时 status 无意义)。
bool httpRequest(const HttpRequestSpec& s)
{
#if !defined(_WIN32)
    // [macOS] 与 core 其它网络调用共用同一份同步实现(libcurl)。
    // 这里只用到 GET / POST(JSON),与 winrt 分支的语义一致:
    // 成功填 outBody 返回 true;失败填 err 返回 false。
    std::string& outBody = s.outBody;
    std::string& err = s.err;
    const std::wstring method = s.method == "POST" ? L"POST" : L"GET";
    const std::wstring contentType = s.method == "POST" ? L"application/json" : L"";
    const std::wstring ua = L"CCGSL/1.0";
    const std::string body = syncHttpRequest(method, utf8ToWide(s.url), s.body,
                                                    contentType, 30, ua.c_str());
    if (body.empty()) {
        err = "请求失败或超时";
        return false;
    }
    outBody = body;
    (void)s.headers;
    return true;
}
#else
    const std::string& method = s.method;
    const std::string& url = s.url;
    const std::map<std::string, std::string>& headers = s.headers;
    const std::string& body = s.body;
    const std::atomic<bool>& cancel = s.cancel;
    int& status = s.status;
    std::string& outBody = s.outBody;
    std::string& err = s.err;
    try {
        winrt::Windows::Web::Http::HttpClient client;
        client.DefaultRequestHeaders().UserAgent().TryParseAdd(kUserAgent);
        winrt::Windows::Web::Http::HttpRequestMessage msg;
        msg.RequestUri(winrt::Windows::Foundation::Uri(utf8ToWide(url)));
        if (method == "POST") {
            msg.Method(winrt::Windows::Web::Http::HttpMethod::Post());
            msg.Content(winrt::Windows::Web::Http::HttpStringContent(
                utf8ToWide(body), winrt::Windows::Storage::Streams::UnicodeEncoding::Utf8,
                L"application/json"));
        } else {
            msg.Method(winrt::Windows::Web::Http::HttpMethod::Get());
        }
        for (const auto& h : headers) {
            msg.Headers().Append(utf8ToWide(h.first), utf8ToWide(h.second));
        }
        auto async = client.SendRequestAsync(msg);
        if (async.wait_for(std::chrono::seconds(30))
            != winrt::Windows::Foundation::AsyncStatus::Completed) {
            async.Cancel();
            err = "请求超时";
            return false;
        }
        const auto response = async.GetResults();
        status = static_cast<int>(response.StatusCode());
        auto bodyAsync = response.Content().ReadAsStringAsync();
        if (bodyAsync.wait_for(std::chrono::seconds(30))
            != winrt::Windows::Foundation::AsyncStatus::Completed) {
            bodyAsync.Cancel();
            err = "读取响应超时";
            return false;
        }
        outBody = winrt::to_string(bodyAsync.GetResults());
        return true;
    } catch (const std::exception& e) {
        err = e.what();
        return false;
    }
}

#endif  // _WIN32(httpRequest)

// 阻塞下载到文件;可选 sha1 校验;失败重试;进度经 progressCb 回报。
// 统一实现见 core/CCGSLHttpDownload.h(与 ForgeInstaller/deployDirect 共用)。
bool httpGetFile(const std::string& url, const std::string& target, const std::string& sha1,
                 const std::atomic<bool>& cancel, std::string& err,
                 const std::function<void(int64_t, int64_t)>& progressCb, int retries = 2)
{
    ccgsl::HttpFileSpec spec;
    spec.url = url;
    spec.target = target;
    spec.sha1 = sha1;
    spec.displayName = url;
    spec.retries = retries;
    spec.requestTimeout = std::chrono::seconds(60);
    spec.readTimeout = std::chrono::seconds(180);
    // 慢启动检测:60s 内不足 1MB 判定该源过慢,中止并交由上层回退镜像。
    spec.slowStartSeconds = 60;
    spec.slowStartBytes = 1024 * 1024;
    spec.cancel = [&cancel] { return cancel.load(); };
    spec.progress = progressCb;
    spec.log = [](const std::string& line) { CCGSL_LOG_INFO("[转换] " + line); };
    return ccgsl::httpDownloadFile(spec, &err);
}


json subObj(const json& o, const char* key)
{
    if (o.is_object() && o.contains(key) && o[key].is_object()) {
        return o[key];
    }
    return json::object();
}

json subArr(const json& o, const char* key)
{
    if (o.is_object() && o.contains(key) && o[key].is_array()) {
        return o[key];
    }
    return json::array();
}

bool parseManifest(const std::string& kind, const std::string& text, const std::string& zipPath,
                   ModpackMeta& meta, json& cfFiles, json& mrFiles, std::string& error)
{
    meta.kind = kind;
    meta.overridesDir = "overrides";
    json obj;
    try {
        obj = json::parse(text);
    } catch (...) {
        error = "清单不是合法 JSON";
        return false;
    }
    if (!obj.is_object()) {
        error = "清单结构无效";
        return false;
    }

    meta.packName = jget(obj, "name", std::string());
    if (meta.packName.empty()) {
        meta.packName = fileStem(zipPath);
    }

    if (kind == "curseforge") {
        const json minecraft = subObj(obj, "minecraft");
        meta.mcVersion = jget(minecraft, "version", std::string());
        const json loaders = subArr(minecraft, "modLoaders");
        if (loaders.is_array() && !loaders.empty() && loaders[0].is_object()) {
            const std::string id = jget(loaders[0], "id", std::string());
            const size_t dash = id.find('-');
            if (dash != std::string::npos) {
                meta.loaderType = id.substr(0, dash);
                meta.loaderVersion = id.substr(dash + 1);
            }
        }
        meta.overridesDir = jget(obj, "overrides", std::string("overrides"));
        cfFiles = subArr(obj, "files");
    } else {
        // Modrinth
        const json deps = subObj(obj, "dependencies");
        meta.mcVersion = jget(deps, "minecraft", std::string());
        if (meta.mcVersion.empty()) {
            meta.mcVersion = jget(obj, "versionId", std::string());
        }
        if (deps.contains("fabric-loader")) {
            meta.loaderType = "fabric";
            meta.loaderVersion = jget(deps, "fabric-loader", std::string());
        } else if (deps.contains("neoforge")) {
            meta.loaderType = "neoforge";
            meta.loaderVersion = jget(deps, "neoforge", std::string());
        } else if (deps.contains("forge")) {
            meta.loaderType = "forge";
            meta.loaderVersion = jget(deps, "forge", std::string());
        }
        mrFiles = subArr(obj, "files");
    }

    if (meta.mcVersion.empty()) {
        error = "无法解析 Minecraft 版本";
        return false;
    }
    if (meta.loaderType != "forge" && meta.loaderType != "neoforge" && meta.loaderType != "fabric") {
        error = "无法解析加载器类型(仅支持 forge / neoforge / fabric)";
        return false;
    }
    if (meta.loaderVersion.empty()) {
        error = "无法解析加载器版本";
        return false;
    }
    return true;
}



} // namespace

