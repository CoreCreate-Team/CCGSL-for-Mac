#include "pch.h"
#include "CCGSLFolderImport.h"

#include "CCGSLCommon.h"
#include "CCGSLFileUtils.h"
#include "CCGSLJavaDetector.h"
#include "CCGSLJsonSafe.h"
#include "CCGSLLogger.h"
#include "CCGSLServerManager.h"
#include "CCGSLServerManagerUtils.h"

#include <algorithm>
#include <filesystem>
#include <vector>

namespace ccgsl {

namespace {

// 核心 jar 挑选优先级:按文件名特征识别,再退回到 jar 元数据/大小。
const std::vector<std::string> kCoreNamePriority = {
    "server.jar", "paper", "purpur", "folia", "spigot", "bukkit",
    "forge", "neoforge", "fabric", "quilt", "vanilla",
    "minecraft_server", "mohist", "arclight", "catserver",
};

std::string pickRootCoreJar(const std::string& dir)
{
    std::error_code ec;
    std::vector<std::string> jars;
    for (const auto& entry : std::filesystem::directory_iterator(fsPath(dir), ec)) {
        if (ec || !entry.is_regular_file(ec)) {
            continue;
        }
        const std::string name = fsFileNameUtf8(entry.path());
        if (endsWith(toLower(name), ".jar")) {
            jars.push_back(name);
        }
    }
    if (jars.empty()) {
        return std::string();
    }
    // 1. 文件名优先级。
    for (const auto& prio : kCoreNamePriority) {
        for (const auto& j : jars) {
            if (toLower(j).find(prio) != std::string::npos) {
                return j;
            }
        }
    }
    // 2. 元数据识别,失败则取最大的 jar。
    std::string largest;
    long long largestSize = -1;
    for (const auto& j : jars) {
        const std::string full = dir + "/" + j;
        // 单个 jar 的元数据探测失败(含路径编码异常)不得中断整体识别,
        // 退回"按体积取最大 jar"的兜底策略继续。
        std::string probed;
        try {
            probed = detectCoreType(full);
        } catch (const std::exception& e) {
            CCGSL_LOG_WARNING("import: jar 元数据识别异常,按体积兜底: " + std::string(e.what()));
        } catch (...) {
            CCGSL_LOG_WARNING("import: jar 元数据识别异常(未知),按体积兜底");
        }
        if (!probed.empty()) {
            return j;
        }
        const long long sz = fileSize(full);
        if (sz > largestSize) {
            largestSize = sz;
            largest = j;
        }
    }
    return largest;
}

} // namespace

bool isMcServerDetect(const nlohmann::json& det)
{
    if (!det.is_object()) {
        return false;
    }
    // 刻意不看 ok:ok=false 只说明"根目录里没有可识别的核心 jar",不等于
    // "这不是 MC 服务端"。脚本启动方式(整合包 / 服主自带 start.bat)的文件夹
    // 常见核心放在子目录、或名字不在核心名单里,但 server.properties / mods /
    // plugins 这些 MC 专有痕迹依然在。判定规则与 Linux 版 server.IsMcServerFolder
    // 完全一致(那边同样不看核心是否存在),两端必须给出同一个结论。
    const std::string coreType = toLower(jget(det, "core_type", std::string()));
    if (!coreType.empty() && coreType != "custom") {
        return true;
    }
    if (!jget(det, "mc_version", std::string()).empty()) {
        return true;
    }
    if (jget(det, "has_properties", false)) {
        return true;
    }
    if (jget(det, "mods", 0) > 0 || jget(det, "plugins", 0) > 0) {
        return true;
    }
    return false;
}

bool serverConfigHasMcFeatures(const nlohmann::json& cfg)
{
    if (!cfg.is_object()) {
        return true; // 配置读不到时不误伤:按完整功能显示
    }
    const std::string type = toLower(jget(cfg, "server_type", std::string()));
    if (type != "custom") {
        return true; // java/forge/paper/bedrock/steam 等本来就有各自的功能页
    }
    const nlohmann::json extra = jget(cfg, "extra_data", nlohmann::json::object());
    if (extra.is_object() && extra.contains("mc_server") && extra["mc_server"].is_boolean()) {
        return extra["mc_server"].get<bool>();
    }
    // 兼容导入时还没有该标记的旧记录:按外部目录里的 MC 痕迹兜底判断。
    const std::string dir = jget(extra, "external_dir", std::string());
    if (dir.empty()) {
        return false; // 没有目录的纯自定义脚本:保持「概览 + 快捷终端」
    }
    if (fileExists(dir + "/server.properties") || fileExists(dir + "/eula.txt")) {
        return true;
    }
    const char* kSubDirs[] = {"mods", "plugins"};
    for (const char* sub : kSubDirs) {
        std::error_code ec;
        const std::filesystem::path p = fsPath(dir + "/" + sub);
        if (!std::filesystem::is_directory(p, ec)) {
            ec.clear();
            continue;
        }
        for (const auto& e : std::filesystem::directory_iterator(p, ec)) {
            if (ec) {
                break;
            }
            if (e.is_regular_file(ec) && endsWith(toLower(fsFileNameUtf8(e.path())), ".jar")) {
                return true;
            }
        }
        ec.clear();
    }
    // 根目录核心 jar:文件名命中已知核心关键字(复用 detectServerFolder 的同一份名单)。
    std::error_code ec;
    const std::filesystem::path root = fsPath(dir);
    if (std::filesystem::is_directory(root, ec)) {
        for (const auto& e : std::filesystem::directory_iterator(root, ec)) {
            if (ec) {
                break;
            }
            if (!e.is_regular_file(ec)) {
                continue;
            }
            const std::string n = toLower(fsFileNameUtf8(e.path()));
            if (!endsWith(n, ".jar")) {
                continue;
            }
            for (const auto& k : kCoreNamePriority) {
                if (n.find(k) != std::string::npos) {
                    return true;
                }
            }
        }
    }
    return false;
}

// 根目录里的**启动脚本**(按名称排序)。
// 单独抽出来是因为"没有核心 jar"的文件夹同样需要这份清单:非 MC 的服务端/程序
// 只能按「脚本启动方式」导入,下拉框里必须有内容可选,否则功能上就走不通。
//
// 扩展名按**平台**给:Windows 认 .bat/.cmd;macOS 上用户写的是 .sh / .command
// —— 原来只认 .bat/.cmd,于是 mac 上「放一个 run.sh 的目录」清单恒为空,
// 「用文件夹内的脚本」这一项选不出任何脚本,整条导入路径直接走不通(实测:
// /tmp/mi-srv/scriptonly 有 run.sh,detectServerFolder 仍返回 bats=[])。
nlohmann::json listLaunchScripts(const std::filesystem::path& dirW)
{
    nlohmann::json bats = nlohmann::json::array();
    std::error_code ec;
    for (const auto& entry : std::filesystem::directory_iterator(dirW, ec)) {
        if (ec || !entry.is_regular_file(ec)) {
            continue;
        }
        const std::string name = fsFileNameUtf8(entry.path());
        const std::string low = toLower(name);
        bool hit = endsWith(low, ".bat") || endsWith(low, ".cmd");
#if defined(__APPLE__)
        hit = hit || endsWith(low, ".sh") || endsWith(low, ".command");
#endif
        if (hit) {
            bats.push_back(name);
        }
    }
    std::sort(bats.begin(), bats.end(), [](const nlohmann::json& a, const nlohmann::json& b) {
        return a.get<std::string>() < b.get<std::string>();
    });
    return bats;
}

nlohmann::json detectServerFolder(const std::string& dir)
{
    nlohmann::json out = nlohmann::json::object();
    try {
        std::error_code ec;
        // 路径一律 UTF-8 → 宽:不能用 path(std::string)(按 CP_ACP 解释 UTF-8 字节)。
        const std::filesystem::path dirW = fsPath(dir);
        if (!std::filesystem::is_directory(dirW, ec)) {
            // exists=false 是给 UI 的机器可读判据:「文件夹不存在」无解,必须报错;
            // 而 ok=false 只代表"没识别到核心",两者绝不能混为一谈。
            return nlohmann::json{{"ok", false}, {"exists", false}, {"error", "文件夹不存在"}};
        }
        std::string folderName = fsFileNameUtf8(dirW);
        if (folderName.empty()) {
            folderName = "imported";
        }
        out["folder_name"] = folderName;
        out["exists"] = true;

        const std::string coreFile = pickRootCoreJar(dir);
        if (coreFile.empty()) {
            // 没有核心 jar 的文件夹也要能用:它就是"非 MC 的服务端/程序",
            // 只能用文件夹内的脚本启动。这里把能确定的信息一并带回去
            // (exists / folder_name / 启动脚本清单 / server.properties),
            // UI 才能像 Linux 版那样允许它按精简功能(概览 + 快捷终端)导入;
            // 少了 bats,前端连"选哪个脚本"都无从选起。
            return nlohmann::json{
                {"ok", false},
                {"exists", true},
                {"folder_name", folderName},
                {"core_file", ""},
                {"scripts", listLaunchScripts(dirW)},
                {"bats", listLaunchScripts(dirW)},
                {"has_properties", fileExists(dir + "/server.properties")},
                {"error", "未在文件夹根目录找到服务端核心 jar(server.jar / paper / forge / fabric 等)"}};
        }
        out["core_file"] = coreFile;
        std::string coreType = detectCoreType(dir + "/" + coreFile);
        if (coreType.empty()) {
            coreType = detectCoreTypeByName(coreFile);
        }
        out["core_type"] = coreType;
        const std::string mc = parseCoreMcVersion(coreFile);
        out["mc_version"] = mc;

        // 模组/插件计数。
        const auto countJars = [&](const std::string& sub) {
            int n = 0;
            std::filesystem::path subW = fsPath(dir + "/" + sub);
            if (!std::filesystem::is_directory(subW, ec)) {
                ec.clear();
                return 0;
            }
            for (const auto& entry : std::filesystem::directory_iterator(subW, ec)) {
                if (ec) {
                    break;
                }
                if (entry.is_regular_file(ec)
                    && endsWith(toLower(fsFileNameUtf8(entry.path())), ".jar")) {
                    ++n;
                }
            }
            ec.clear();
            return n;
        };
        out["mods"] = countJars("mods");
        out["plugins"] = countJars("plugins");
        out["has_properties"] = fileExists(dir + "/server.properties");

        // Java 版本需求与最佳匹配。Java 探测会扫描全盘与注册表,属于"增强信息":
        // 它失败(含编码转换异常)绝不能让核心识别失败,否则 UI 只会看到
        // "检测失败"而永远等不到识别结果。
        const int javaNeed = CCGSLJavaDetector::minJavaMajorForCoreJar(mc, dir + "/" + coreFile);
        out["java_need"] = javaNeed;
        int maxMajor = 0;
        try {
            out["java_path"] = CCGSLJavaDetector::pickJavaExeForMajor(javaNeed, "", maxMajor);
        } catch (const std::exception& e) {
            out["java_path"] = std::string();
            out["java_error"] = std::string(e.what());
            CCGSL_LOG_WARNING("import: Java 匹配失败,已降级为未匹配: " + std::string(e.what()));
        } catch (...) {
            out["java_path"] = std::string();
            out["java_error"] = "Java 匹配失败(未知异常)";
        }
        out["java_max_major"] = maxMajor;

        // 根目录里的启动脚本。**两个键都给**:`scripts` 是界面与自检读的那个名,
        // `bats` 是历史名(Windows 时代)。只发 bats 时界面拿不到清单 ——
        // 「用文件夹内的脚本」下拉框恒为空(实测),这正是"看着有、点不动"的空档。
        out["scripts"] = listLaunchScripts(dirW);
        out["bats"] = listLaunchScripts(dirW);
        out["ok"] = true;
    } catch (const std::exception& e) {
        // 失败也必须返回结构化的 ok=false 结果(由 UI 回显原因),绝不静默。
        return nlohmann::json{
            {"ok", false},
            {"error", std::string("检测失败: ") + e.what()
                          + "(可重新选择文件夹再试;若路径含特殊字符,可先移动到纯中文/英文路径)"}};
    } catch (...) {
        return nlohmann::json{{"ok", false}, {"error", "检测失败(未知异常,可重新选择文件夹再试)"}};
    }
    return out;
}

std::string folderImportGate(const nlohmann::json& det, const std::string& batFile)
{
    if (!det.is_object() || !jget(det, "exists", false)) {
        return "no-folder";
    }
    // 有核心:两种启动方式都能导入。
    if (jget(det, "ok", false) && !jget(det, "core_file", std::string()).empty()) {
        return std::string();
    }
    // 没有核心:「CCGSL 启动命令」没有可跑的目标,只能用文件夹内的脚本
    // (非 MC 的服务端/程序就走这条路,导入后精简为 概览 + 快捷终端)。
    if (batFile.empty()) {
        return "no-core";
    }
    return std::string();
}

std::string importServerFolder(const std::string& srcDir, const std::string& name,
                               const nlohmann::json& input)
{
    if (srcDir.empty() || !fileExists(srcDir)) {
        return "服务端文件夹不存在";
    }
    if (name.empty()) {
        return "服务器名称不能为空";
    }
    if (CCGSLServerManager::instance().serverExists(name)) {
        return "已存在同名服务器";
    }
    // 外部控制器模式(统一):不复制、不写入用户文件夹。把原目录路径
    // 记录进配置,启动/停止/终端全部指向该目录;CCGSL 只保存自己的元数据。
    // bat 模式(custom_kind=bat)与 CCGSL 命令模式的区别仅在启动方式。
    nlohmann::json effective = input;
    if (!effective.is_object() || !effective.contains("extra_data")
        || !effective["extra_data"].is_object()) {
        return "导入参数无效";
    }
    effective["extra_data"]["external_dir"] = srcDir;
    effective["_external_dir"] = srcDir;
    return CCGSLServerManager::instance().createServer(effective, "", false);
}

} // namespace ccgsl
