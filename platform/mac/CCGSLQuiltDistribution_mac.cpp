#include "core/CCGSLQuiltDistribution.h"

#include "core/CCGSLCommon.h"
#include "core/CCGSLFileUtils.h"
#include "core/CCGSLJavaArtifactRequirement.h"
#include "core/CCGSLJavaDetector.h"
#include "core/CCGSLQuiltDistributionPolicy.h"
#include "core/CCGSLZipUtils.h"

#include <CommonCrypto/CommonDigest.h>
#include <curl/curl.h>

#include <array>
#include <chrono>
#include <cstdlib>
#include <fstream>
#include <memory>
#include <utility>

namespace ccgsl {
namespace {

using Clock = std::chrono::steady_clock;
constexpr std::int64_t kMaxArchiveBytes = 256 * 1024 * 1024;

struct QuiltStage {
    std::filesystem::path root;
    ~QuiltStage() {
        if (!root.empty()) {
            std::error_code ec;
            std::filesystem::remove_all(root, ec);
        }
    }
};

struct HttpSink {
    std::string body;
    std::ofstream file;
    std::size_t remaining;
    const std::function<bool()>& cancelled;

    static std::size_t write(char* bytes, std::size_t size, std::size_t count, void* context)
    {
        auto& sink = *static_cast<HttpSink*>(context);
        if (size != 1 || count > sink.remaining) {
            return 0;
        }
        try {
            if (sink.file.is_open()) {
                if (!sink.file.write(bytes, static_cast<std::streamsize>(count))) {
                    return 0;
                }
            } else {
                sink.body.append(bytes, count);
            }
            sink.remaining -= count;
            return count;
        } catch (...) {
            return 0;
        }
    }

    static int progress(void* context, curl_off_t, curl_off_t, curl_off_t, curl_off_t)
    {
        const auto& sink = *static_cast<HttpSink*>(context);
        try {
            return sink.cancelled && sink.cancelled();
        } catch (...) {
            return 1;
        }
    }
};

bool fetch(const std::string& url, long timeoutMs, HttpSink& sink)
{
    std::unique_ptr<CURL, decltype(&curl_easy_cleanup)> curl(curl_easy_init(), curl_easy_cleanup);
    if (!curl || timeoutMs <= 0 || (sink.cancelled && sink.cancelled())) {
        return false;
    }
    curl_easy_setopt(curl.get(), CURLOPT_URL, url.c_str());
    curl_easy_setopt(curl.get(), CURLOPT_USERAGENT, "CCGSL/macOS");
    curl_easy_setopt(curl.get(), CURLOPT_FOLLOWLOCATION, 0L);
    curl_easy_setopt(curl.get(), CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(curl.get(), CURLOPT_CONNECTTIMEOUT_MS, std::min(15000L, timeoutMs));
    curl_easy_setopt(curl.get(), CURLOPT_TIMEOUT_MS, timeoutMs);
    curl_easy_setopt(curl.get(), CURLOPT_WRITEFUNCTION, &HttpSink::write);
    curl_easy_setopt(curl.get(), CURLOPT_WRITEDATA, &sink);
    curl_easy_setopt(curl.get(), CURLOPT_NOPROGRESS, 0L);
    curl_easy_setopt(curl.get(), CURLOPT_XFERINFOFUNCTION, &HttpSink::progress);
    curl_easy_setopt(curl.get(), CURLOPT_XFERINFODATA, &sink);
    const auto result = curl_easy_perform(curl.get());
    long status = 0;
    curl_easy_getinfo(curl.get(), CURLINFO_RESPONSE_CODE, &status);
    return result == CURLE_OK && status == 200;
}

std::string sha256File(const std::filesystem::path& path)
{
    std::ifstream in(path, std::ios::binary);
    if (!in) {
        return {};
    }
    CC_SHA256_CTX ctx{};
    CC_SHA256_Init(&ctx);
    std::array<char, 65536> buffer;
    while (in.read(buffer.data(), buffer.size()) || in.gcount() > 0) {
        CC_SHA256_Update(&ctx, buffer.data(), static_cast<CC_LONG>(in.gcount()));
    }
    if (!in.eof() || in.bad()) {
        return {};
    }
    unsigned char hash[CC_SHA256_DIGEST_LENGTH];
    CC_SHA256_Final(hash, &ctx);
    constexpr char hex[] = "0123456789abcdef";
    std::string result;
    for (const unsigned char byte : hash) {
        result += hex[byte >> 4];
        result += hex[byte & 0x0f];
    }
    return result;
}

bool copyExact(const std::string& from, const std::filesystem::path& to, std::int64_t bytes)
{
    std::ifstream input(fsPath(from), std::ios::binary);
    std::ofstream output(to, std::ios::binary);
    if (!input || !output) {
        return false;
    }
    std::array<char, 65536> buffer;
    while (input.read(buffer.data(), buffer.size()) || input.gcount() > 0) {
        const auto count = input.gcount();
        if (count > bytes || !output.write(buffer.data(), count)) {
            return false;
        }
        bytes -= count;
    }
    output.close();
    return input.eof() && !input.bad() && output && bytes == 0;
}

std::vector<quilt::Entry> entriesFor(const std::string& path)
{
    std::vector<quilt::Entry> entries;
    for (const auto& entry : listZipEntriesBounded(path, 512)) {
        entries.push_back({entry.name, entry.sizeBytes, entry.isDirectory});
    }
    return entries;
}

quilt::Artifacts resolve(const quilt::Identity& id, const std::function<bool()>& cancelled)
{
    auto builds = nlohmann::json::array();
    const auto deadline = Clock::now() + std::chrono::seconds(60);
    int offset = 0;
    for (int page = 0; page < 32; ++page) {
        const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(
            deadline - Clock::now()).count();
        HttpSink sink{{}, {}, 1024 * 1024, cancelled};
        if (!fetch("https://www.coremirrors.com/api/v1/types/QUILT/versions/" + id.minecraft
                   + "?limit=25&offset=" + std::to_string(offset), remaining, sink)) {
            return {};
        }
        const auto data = nlohmann::json::parse(sink.body, nullptr, false);
        if (!data.is_object() || !data.contains("builds") || !data["builds"].is_array()
            || data["builds"].size() > 25) {
            return {};
        }
        const auto& pageBuilds = data["builds"];
        for (const auto& build : pageBuilds) {
            if (!build.is_object()) {
                return {};
            }
            builds.push_back(build);
        }
        offset += static_cast<int>(pageBuilds.size());
        if (pageBuilds.empty() || (data.contains("count") && data["count"].is_number_integer()
                                  && offset >= data["count"].get<std::int64_t>())) {
            return quilt::selectArtifacts(id, builds);
        }
    }
    return {};
}

} // namespace

QuiltDistributionInfo inspectQuiltDistribution(const std::string& path)
{
    const auto name = toLower(fsFileNameUtf8(fsPath(path)));
    const bool named = name.starts_with("quilt-") && name.ends_with(".zip");
    const auto bytes = fileSize(path);
    if (bytes <= 0 || bytes > kMaxArchiveBytes) {
        return {named, false, {}, {}};
    }
    const auto entries = entriesFor(path);
    const bool marker = std::any_of(entries.begin(), entries.end(), [](const auto& entry) {
        return entry.path == "quilt-server-launcher.properties"
            || entry.path.starts_with("libraries/org/quiltmc/quilt-loader/");
    });
    if (!named && !marker) {
        return {};
    }
    const auto id = quilt::inspect(entries,
        readZipEntryBounded(path, "quilt-server-launcher.properties", 4096));
    return {true, id.ok, id.minecraft, id.loader};
}

PreparedQuiltDistribution prepareQuiltDistribution(const std::string& zipPath,
    const std::string& downloadsDirectory, const std::function<bool()>& cancelled)
{
    PreparedQuiltDistribution out;
    const auto fail = [&](const char* message) {
        out.error = message;
        return out;
    };
    out.identity = inspectQuiltDistribution(zipPath);
    if (!out.identity.recognized) {
        return fail("Quilt 核心包不完整，请重新下载。");
    }
    const quilt::Identity id{true, out.identity.minecraftVersion, out.identity.loaderVersion};
    const auto artifacts = resolve(id, cancelled);
    if (!artifacts.ok) {
        return fail("无法核对该 Quilt 与 Minecraft 版本的镜像信息。");
    }
    if (fileSize(zipPath) != artifacts.distribution.bytes) {
        return fail("Quilt 核心包大小与镜像不符，请重新下载。");
    }

    auto pattern = (fsPath(downloadsDirectory) / ".quilt-XXXXXX").string();
    QuiltStage stage;
    if (auto* directory = ::mkdtemp(pattern.data())) {
        stage.root = fsPath(directory);
    } else {
        return fail("无法创建 Quilt 安装目录，请检查磁盘权限和空间。");
    }
    const auto archive = stage.root / "distribution.zip";
    if (!copyExact(zipPath, archive, artifacts.distribution.bytes)
        || sha256File(archive) != artifacts.distribution.sha256) {
        return fail("Quilt 核心包校验失败，请重新下载。");
    }
    const auto runtime = stage.root / "server";
    const auto runtimePath = fsPathUtf8(runtime);
    if ((cancelled && cancelled()) || !extractZip(fsPathUtf8(archive), runtimePath).ok) {
        return fail("Quilt 核心包解压失败或已取消。");
    }
    const auto launcher = runtime / "server.jar";
    const auto entries = entriesFor(fsPathUtf8(archive));
    for (const auto& entry : entries) {
        if (!entry.directory && fileSize(runtimePath + "/" + entry.path) != entry.bytes) {
            return fail("Quilt 文件未完整解压，请检查磁盘空间。");
        }
    }
    const auto launcherManifest = readZipEntryBounded(fsPathUtf8(launcher), "META-INF/MANIFEST.MF", 65536);
    if (!quilt::launcherManifest(id, launcherManifest, entries)) {
        return fail("Quilt 启动文件不完整，请重新下载。");
    }
    const auto loader = runtimePath + "/libraries/org/quiltmc/quilt-loader/"
        + id.loader + "/quilt-loader-" + id.loader + ".jar";
    const int loaderJava = java_artifact::classJavaMajor(readZipEntryBounded(loader,
        "org/quiltmc/loader/impl/launch/server/QuiltServerLauncher.class", 1024 * 1024));
    if (loaderJava == 0) {
        return fail("Quilt 加载器不完整，请重新下载。");
    }
    const auto vanilla = runtime / "minecraft.jar";
    if (!fileExists(fsPathUtf8(vanilla))) {
        HttpSink sink{{}, std::ofstream(vanilla, std::ios::binary),
                      static_cast<std::size_t>(artifacts.minecraft.bytes), cancelled};
        if (!sink.file || !fetch(artifacts.minecraft.url, 480000, sink) || sink.remaining != 0) {
            return fail("下载 Minecraft 服务端失败或已取消。");
        }
        sink.file.close();
        if (!sink.file) {
            return fail("写入 Minecraft 服务端失败，请检查磁盘空间。");
        }
    }
    if (fileSize(fsPathUtf8(vanilla)) != artifacts.minecraft.bytes
        || sha256File(vanilla) != artifacts.minecraft.sha256) {
        return fail("Minecraft 服务端校验失败。");
    }
    if (cancelled && cancelled()) {
        return fail("已取消 Quilt 安装。");
    }
    const auto launcherHash = sha256File(launcher);
    if (launcherHash.empty()) {
        return fail("无法校验 Quilt 启动文件。");
    }
    out.requiredJavaMajor = std::max(loaderJava,
        CCGSLJavaDetector::minJavaMajorForCoreJar(id.minecraft, fsPathUtf8(vanilla)));
    out.serverExtraData = {
        {"mc_version", id.minecraft}, {"core_version", id.loader}, {"build", id.loader},
        {"cloud_environment_source", {
            {"artifactKind", "preinstalled"},
            {"sourceArtifactFileName", artifacts.distribution.name},
            {"sourceArtifactSha256", artifacts.distribution.sha256},
            {"sourceArtifactBytes", artifacts.distribution.bytes},
            {"runtimeCoreFileName", "server.jar"},
            {"runtimeCoreSha256", launcherHash},
            {"minecraftVersion", id.minecraft}, {"coreVersion", id.loader},
            {"coreBuild", id.loader}}}
    };
    out.stagingRoot = fsPathUtf8(stage.root);
    out.directory = runtimePath;
    stage.root.clear();
    return out;
}

} // namespace ccgsl
