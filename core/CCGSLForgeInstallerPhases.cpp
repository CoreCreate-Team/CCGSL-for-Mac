#include "pch.h"
#include "CCGSLForgeInstaller.h"

#include "CCGSLCommon.h"
#include "CCGSLFileUtils.h"
#include "CCGSLHttpDownload.h"
#include "CCGSLForgeInstallerDetail.h"
#include "CCGSLJsonSafe.h"
#include "CCGSLZipUtils.h"

#include <filesystem>

namespace ccgsl {

bool CCGSLForgeInstaller::readProfile(json &profile, const FailFn &fail)
{
    std::string profileText = readZipEntry(m_installer, "install_profile.json");
    if (profileText.empty()) {
        profileText = readZipEntry(m_installer, "version.json");
    }
    try {
        const json doc = json::parse(profileText);
        if (!doc.is_object()) {
            fail("无法读取安装器配置(install_profile.json/version.json)");
            return false;
        }
        profile = doc;
        return true;
    } catch (...) {
        fail("无法读取安装器配置(install_profile.json/version.json)");
        return false;
    }
}

// 2. 类型/版本识别:NeoForge / Forge 与 MC、加载器版本号。
bool CCGSLForgeInstaller::identifyFlavor(const json &profile, bool &isNeoForge,
                                         std::string &mcVersion, std::string &forgeVersion,
                                         const FailFn &fail)
{
    isNeoForge = false;
    const std::string version = jsonString(profile, "version");
    const std::string versionInfoId = jsonString(jsonObject(profile, "versionInfo"), "id");
    const std::string id = jsonString(profile, "id");

    if (containsCI(version, "neoforge")) {
        isNeoForge = true;
        mcVersion = jsonString(profile, "minecraft");
        forgeVersion = removeAllCI(version, "neoforge-");
    } else if (containsCI(versionInfoId, "forge") || containsCI(version, "forge")
               || containsCI(id, "forge")) {
        const std::string vId = !versionInfoId.empty()
            ? versionInfoId : (!version.empty() ? version : id);
        const size_t dash = vId.find('-');
        mcVersion = dash == std::string::npos ? vId : vId.substr(0, dash);
        forgeVersion = vId.substr(mcVersion.size());
        forgeVersion.erase(std::remove(forgeVersion.begin(), forgeVersion.end(), '-'),
                           forgeVersion.end());
    } else {
        fail("无法识别的安装器(非 Forge/NeoForge)");
        return false;
    }
    if (mcVersion.empty()) {
        fail("无法识别 Minecraft 版本");
        return false;
    }
    return true;
}

// PlanA: 经典安装器(Forge 1.8–1.16)直接 --installServer。
void CCGSLForgeInstaller::runPlanAClassic(const json &profile, const std::string &mcVersion,
                                          const std::string &forgeVersion, const FailFn &fail)
{
    log("Running classic Forge installer (--installServer)...");
    const int rc = runJava({"-jar", m_installer, "--installServer"}, true);
    if (rc != 0) {
        fail("Forge 安装器执行失败,返回码: " + std::to_string(rc));
        return;
    }
    std::string coreFile;
    const json libs = jsonArray(profile, "libraries");
    for (const auto &v : libs) {
        if (!v.is_object()) {
            continue;
        }
        if (startsWith(jsonString(v, "name"), "net.minecraftforge:forge:")) {
            std::string p = jsonString(jsonObject(jsonObject(v, "downloads"), "artifact"), "path");
            replaceAll(p, "-universal", "");
            coreFile = fsFileNameUtf8(fsPath(p));
            break;
        }
    }
    if (coreFile.empty() || !fileExists(m_target + "/" + coreFile)) {
        fail("安装完成但未找到 universal 核心文件");
        return;
    }
    json result{
        {"core_file", coreFile},
        {"jvm_args", json::array({"-jar", coreFile})},
        {"server_type", "forge"},
        {"mc_version", mcVersion},
        {"forge_version", forgeVersion},
        {"icon", "Anvil.png"},
    };
    finish(true, "安装成功", result);
}

// PlanB 3. 从安装器内提取主 jar(旧安装器可能没有 path 描述,跳过)。
bool CCGSLForgeInstaller::extractMainJar(const json &profile, std::string &mainArtFile,
                                         const FailFn &fail)
{
    mainArtFile.clear();
    Artifact mainArt;
    if (!Artifact::parse(jsonString(profile, "path"), &mainArt)) {
        return true;
    }
    log("Extracting main jar: " + mainArt.file);
    const std::string data = readZipEntry(m_installer, "maven/" + mainArt.path);
    if (data.empty()) {
        fail("无法从安装器中提取主 jar: maven/" + mainArt.path);
        return false;
    }
    if (!writeBytesFile(m_target + "/" + mainArt.file, data)) {
        fail("写入主 jar 失败");
        return false;
    }
    mainArtFile = mainArt.file;
    return true;
}

// PlanB 4. 原版服务端 jar(缺失时下载)。
bool CCGSLForgeInstaller::prepareServerJar(const json &profile, const std::string &mcVersion,
                                           const FailFn &fail)
{
    std::string serverJarPath = jsonString(profile, "serverJarPath");
    if (serverJarPath.empty()) {
        serverJarPath = "{ROOT}/minecraft_server.{MINECRAFT_VERSION}.jar";
    }
    // {ROOT}/{LIBRARY_DIR} 必须按 UTF-8 求绝对值:absolute(std::string) 会先按
    // CP_ACP 把 UTF-8 路径解释成乱码(中文开服目录下 {ROOT} 与实际目录对不上,
    // 已存在的原版 jar 被判为不存在、反复重下)。
    std::error_code absEc;
    const std::string rootAbs = fsPathUtf8(std::filesystem::absolute(fsPath(m_target), absEc));
    const std::string libAbs = fsPathUtf8(
        std::filesystem::absolute(fsPath(m_target + "/libraries"), absEc));
    const std::map<std::string, std::string> tokens{
        {"ROOT", rootAbs},
        {"MINECRAFT_VERSION", mcVersion},
        {"LIBRARY_DIR", libAbs},
    };
    serverJarPath = replaceTokens(tokens, serverJarPath);
    if (serverJarPath.empty()) {
        fail("解析 serverJarPath 失败");
        return false;
    }
    if (!fileExists(serverJarPath)) {
        log("Considering minecraft server jar");
        std::string err;
        if (!downloadVanilla(mcVersion, serverJarPath, &err)) {
            fail("无法下载原版服务端 jar: " + err);
            return false;
        }
    }
    return true;
}

// PlanB 5. 依赖库(profile.libraries + 安装器内 version json 的 libraries)。
bool CCGSLForgeInstaller::downloadLibraries(const json &profile, const FailFn &fail)
{
    json libs = jsonArray(profile, "libraries");
    mergeVersionLibraries(libs, m_installer, jsonString(profile, "json"));
    log("Downloading libraries");
    std::vector<std::string> failed;
    for (const auto &v : libs) {
        if (m_cancelled) {
            fail("用户取消");
            return false;
        }
        if (!v.is_object()) {
            continue;
        }
        Artifact art;
        if (!Artifact::parse(jsonString(v, "name"), &art)) {
            log("  Invalid library name, skipped");
            continue;
        }
        // Server installs never need client-classified artifacts; newer
        // Forge versions don't even publish them (the client jar was merged
        // into the main jar) and downloading it 404s.
        if (containsCI(art.classifier, "client")) {
            log("  Skipping client artifact: " + art.path);
            continue;
        }
        const json dlArt = jsonObject(jsonObject(v, "downloads"), "artifact");
        std::string url = jsonString(dlArt, "url");
        if (url.empty()) {
            url = (m_useBmclapi ? std::string(kBmclapiRoot) + "/maven/"
                                : std::string("https://libraries.minecraft.net/"))
                + art.path;
        }
        const LibFetch fetch{ art.path, url, jsonString(dlArt, "sha1"),
                              m_target + "/libraries/" + art.path };
        std::string err;
        if (!downloadOneLibrary(fetch, err)) {
            failed.push_back(art.path);
            log("  Library failed: " + art.path + " (" + err + ")");
        }
    }
    if (!failed.empty()) {
        fail("依赖库下载失败: " + joinLines(failed, "\n"));
        return false;
    }
    log("All libraries downloaded successfully");
    return true;
}

// 单个依赖库:已存在且 sha1 匹配直接通过;否则依次尝试 安装器内
// maven/ 提取、镜像源、原始源。
bool CCGSLForgeInstaller::downloadOneLibrary(const LibFetch &fetch, std::string &err)
{
    if (fileExists(fetch.target)) {
        if (fetch.sha1.empty() || fileSha1(fetch.target) == fetch.sha1) {
            return true;
        }
        std::error_code e2;
        std::filesystem::remove(fsPath(fetch.target), e2);
    }
    std::error_code e3;
    std::filesystem::create_directories(fsPath(fetch.target).parent_path(), e3);

    const std::string data = readZipEntry(m_installer, "maven/" + fetch.path);
    if (!data.empty()) {
        writeBytesFile(fetch.target, data);
        if (fetch.sha1.empty() || fileSha1(fetch.target) == fetch.sha1) {
            return true;
        }
        std::error_code e4;
        std::filesystem::remove(fsPath(fetch.target), e4);
    }

    const std::string mirror = mirrorUrl(fetch.url);
    if (mirror != fetch.url) {
        if (downloadLibrary(mirror, fetch.target, fetch.sha1, &err)) {
            return true;
        }
        log("    Mirror source failed, falling back to original source...");
    }
    return downloadLibrary(fetch.url, fetch.target, fetch.sha1, &err);
}

// PlanB 6-7. 安装器在线运行(依赖已预下载,只补缺并完成安装登记),
// 再从 run.bat 解析启动参数(@libraries/.../win_args.txt)。
void CCGSLForgeInstaller::finishPlanB(bool isNeoForge, const std::string &mcVersion,
                                      const std::string &forgeVersion,
                                      const std::string &mainArtFile, const FailFn &fail)
{
    log("Installing server, please wait ...");
    const int rc = runJava({"-jar", m_installer, "--installServer"}, true);
    if (rc != 0) {
        fail("安装器执行失败,返回码: " + std::to_string(rc));
        return;
    }
    std::string forgeArg;
#if defined(_WIN32)
    forgeArg = parseForgeArgFromRunBat(m_target);
#else
    // [macOS] 顺序很重要:必须先找 unix_args.txt,脚本解析只作兜底。
    // 反过来会拿到 run.bat 里的 **win_args.txt**(Windows 参数) —— 实测 Forge 1.20.1
    // 装完后配置里 jvm_arg 是 win_args、core_file 是 unix_args,两边打架起不来。
    if (forgeArg.empty()) {
        // [macOS] PlanB 是离线安装:它**不生成** run.bat / run.sh(那两个脚本是
        // Windows 安装器写的),所以这里不能只靠解析脚本。直接在 libraries/ 下找
        // unix_args.txt —— 那才是 macOS 上真正的启动参数文件(实测 Forge 1.20.1:
        // 库都装好了,却因为找不到 run.bat 而报"无法解析启动参数")。
        std::error_code ec;
        const std::filesystem::path libs(fsPath(m_target + "/libraries"));
        if (std::filesystem::exists(libs, ec)) {
            for (auto it = std::filesystem::recursive_directory_iterator(libs, ec);
                 !ec && it != std::filesystem::recursive_directory_iterator(); ++it) {
                const std::string name = it->path().filename().string();
                if (name == "unix_args.txt") {
                    const std::string rel = std::filesystem::relative(it->path(), fsPath(m_target), ec).string();
                    if (!ec && !rel.empty()) {
                        forgeArg = "@" + rel;
                        log("找到启动参数文件: " + rel);
                        break;
                    }
                }
            }
        }
    }
#endif
    if (forgeArg.empty()) {
        forgeArg = parseForgeArgFromRunBat(m_target);
    }
    if (forgeArg.empty()) {
        fail("安装完成但找不到启动参数文件(run.bat / libraries 下的 unix_args.txt)");
        return;
    }
    json result{
        {"core_file", mainArtFile},
        {"jvm_args", json::array({forgeArg})},
        {"server_type", isNeoForge ? "neoforge" : "forge"},
        {"mc_version", mcVersion},
        {"forge_version", forgeVersion},
        {"icon", "Anvil.png"},
    };
    finish(true, "安装成功", result);
}

} // namespace ccgsl

