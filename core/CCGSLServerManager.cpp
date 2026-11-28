#include "pch.h"
#include "CCGSLServerManager.h"

#include "CCGSLCommon.h"
#include "CCGSLConfigManager.h"
#include "CCGSLFileUtils.h"
#include "CCGSLJsonSafe.h"
#include "CCGSLLogger.h"
#include "CCGSLServerManagerUtils.h"
#include "CCGSLZipUtils.h"

#include <filesystem>

namespace ccgsl {

using namespace serverManagerDetail;

json ServerConfig::toJson() const
{
    return json{
        {"name", name},
        {"core_file_name", coreFileName},
        {"java_path", javaPath},
        {"min_memory", minMemory},
        {"max_memory", maxMemory},
        {"memory_unit", memoryUnit},
        {"jvm_arg", jvmArgs},
        {"output_decoding", outputDecoding},
        {"input_encoding", inputEncoding},
        {"icon", icon},
        {"server_type", serverType},
        {"first_start_time", firstStartTime},
        {"extra_data", extraData},
    };
}

ServerConfig ServerConfig::fromJson(const json& obj)
{
    ServerConfig c;
    // Total reads: mismatched field types in real configs must never throw
    // (a throw here propagates into detached threads -> std::terminate).
    c.name = ccgsl::jget(obj, "name", std::string());
    c.coreFileName = ccgsl::jget(obj, "core_file_name", std::string());
    c.javaPath = ccgsl::jget(obj, "java_path", std::string());
    c.minMemory = static_cast<int>(ccgsl::jget(obj, "min_memory", 0LL));
    c.maxMemory = static_cast<int>(ccgsl::jget(obj, "max_memory", 0LL));
    c.memoryUnit = ccgsl::jget(obj, "memory_unit", std::string());
    if (obj.is_object() && obj.contains("jvm_arg") && obj["jvm_arg"].is_array()) {
        for (const auto& v : obj["jvm_arg"]) {
            if (v.is_string()) {
                c.jvmArgs.push_back(v.get<std::string>());
            }
        }
    }
    c.outputDecoding = ccgsl::jget(obj, "output_decoding", std::string());
    c.inputEncoding = ccgsl::jget(obj, "input_encoding", std::string());
    c.icon = ccgsl::jget(obj, "icon", std::string("Grass.png"));
    c.serverType = ccgsl::jget(obj, "server_type", std::string());
    c.firstStartTime = ccgsl::jget(obj, "first_start_time", 0LL);
    if (obj.is_object() && obj.contains("extra_data") && obj["extra_data"].is_object()) {
        c.extraData = obj["extra_data"];
    }
    return c;
}

CCGSLServerManager& CCGSLServerManager::instance()
{
    static CCGSLServerManager manager;
    return manager;
}

json CCGSLServerManager::readGlobalList() const
{
    const std::string content = readFile(kGlobalListPath);
    if (content.empty()) {
        return json::array();
    }
    try {
        auto root = json::parse(content);
        if (root.is_object() && root.contains(kGlobalListKey) && root[kGlobalListKey].is_array()) {
            return root[kGlobalListKey];
        }
    } catch (...) {
    }
    return json::array();
}

bool CCGSLServerManager::writeGlobalList(const json& list) const
{
    json root;
    root[kGlobalListKey] = list;
    return writeFile(kGlobalListPath, root.dump(2));
}

json CCGSLServerManager::serverList() const
{
    return readGlobalList();
}

bool CCGSLServerManager::serverExists(const std::string& name) const
{
    std::error_code ec;
    // A directory alone is NOT an existing server: the Fabric installer
    // pre-creates the server dir before createServer runs, and a half-made
    // dir must not block creation. Require the per-server config file.
    // 配置存于 serverconfig/<name>/(服务器目录保持纯净);兼容上一版
    // ServersConfig/<name>/ 与旧版服务器目录内的 CCGSLServerConfig.json。
    // 路径必须经 UTF-8 → 宽字符构造:窄字符串直转 filesystem::path 会按
    // ANSI 码页解码,中文服务器名可能直接抛 codepage 异常。
    const std::filesystem::path cfgPath = std::filesystem::path(
        ccgsl::utf8ToWide(ccgsl::perServerConfigPath(name)));
    if (std::filesystem::exists(cfgPath, ec)) {
        return true;
    }
    const std::filesystem::path legacyCfgPath = std::filesystem::path(
        ccgsl::utf8ToWide(ccgsl::legacyPerServerConfigPath(name)));
    if (std::filesystem::exists(legacyCfgPath, ec)) {
        return true;
    }
    const std::filesystem::path legacyPath = std::filesystem::path(
        ccgsl::utf8ToWide(ccgsl::serverRootDir() + "/" + name + "/" + kPerServerConfigName));
    if (std::filesystem::exists(legacyPath, ec)) {
        return true;
    }
    // Also treat a stale global-list entry as an existing server so the
    // list cannot accumulate duplicates.
    const json list = readGlobalList();
    if (list.is_array()) {
        for (const auto& entry : list) {
            if (entry.is_object() && jget(entry, "name", std::string()) == name) {
                return true;
            }
        }
    }
    return false;
}

std::string CCGSLServerManager::serverDir(const std::string& name) const
{
    // 外部控制器模式:配置里记录 external_dir 时,服务器目录 = 用户原文件夹
    // (CCGSL 不复制、不写入,仅负责启动/停止/终端转发)。
    // 注意:此处直接读元配置,不能经 readServerConfig(其旧版回退分支会
    // 反过来调 serverDir,形成递归)。
    const std::string metaContent = readFile(ccgsl::perServerConfigPath(name));
    if (!metaContent.empty()) {
        try {
            const auto cfg = json::parse(metaContent);
            if (cfg.is_object() && cfg.contains("extra_data") && cfg["extra_data"].is_object()) {
                const std::string ext = jget(cfg["extra_data"], "external_dir", std::string());
                if (!ext.empty()) {
                    return ext;
                }
            }
        } catch (...) {
        }
    }
    return ccgsl::serverRootDir() + "/" + name;
}

bool CCGSLServerManager::isExternalServer(const std::string& name) const
{
    const json cfg = readServerConfig(name);
    if (!cfg.is_object() || !cfg.contains("extra_data") || !cfg["extra_data"].is_object()) {
        return false;
    }
    return !jget(cfg["extra_data"], "external_dir", std::string()).empty();
}

json CCGSLServerManager::readServerConfig(const std::string& name) const
{
    // 新位置优先:serverconfig/<name>/CCGSLServerConfig.json(服务器目录纯净)。
    const std::string metaContent = readFile(ccgsl::perServerConfigPath(name));
    if (!metaContent.empty()) {
        try {
            auto parsed = json::parse(metaContent);
            if (parsed.is_object()) {
                return parsed;
            }
        } catch (...) {
        }
    }
    // 兼容上一版布局:上一版目录名 ServersConfig/(仅读取,不再写入)。
    const std::string legacyMetaContent = readFile(ccgsl::legacyPerServerConfigPath(name));
    if (!legacyMetaContent.empty()) {
        try {
            auto parsed = json::parse(legacyMetaContent);
            if (parsed.is_object()) {
                return parsed;
            }
        } catch (...) {
        }
    }
    // 兼容旧版:服务器目录内的 CCGSLServerConfig.json。
    const std::string content = readFile(serverDir(name) + "/" + kPerServerConfigName);
    if (!content.empty()) {
        try {
            auto parsed = json::parse(content);
            if (parsed.is_object()) {
                return parsed;
            }
        } catch (...) {
        }
    }
    // only-global mode / legacy data: fall back to the global list entry.
    const json list = readGlobalList();
    if (list.is_array()) {
        for (const auto& entry : list) {
            if (entry.is_object() && jget(entry, "name", std::string()) == name) {
                return entry;
            }
        }
    }
    return json::object();
}

bool CCGSLServerManager::writeServerConfig(const std::string& name, const json& cfgJson)
{
    // 全局列表读改写与 createServer/deleteServer/updateServer 串行化,
    // 防止并发写丢失条目(数据丢失根因修复)。
    std::lock_guard<std::mutex> lock(m_listMutex);
    // 1. global list entry (same name → replace in place)
    json globalList = readGlobalList();
    bool found = false;
    for (auto& entry : globalList) {
        if (entry.is_object() && jget(entry, "name", std::string()) == name) {
            entry = cfgJson;
            found = true;
            break;
        }
    }
    if (found && !writeGlobalList(globalList)) {
        return false;
    }
    // 2. per-server config(serverconfig/<name>/,服务器目录保持纯净;
    //    only-global 模式跳过)。
    const std::string singlePath = ccgsl::perServerConfigPath(name);
    if (!onlyGlobalConfig() && !writeFile(singlePath, cfgJson.dump(2))) {
        return false;
    }
    return true;
}

std::string CCGSLServerManager::validate(const json& input) const
{
    std::vector<std::string> errors;
    const bool isSteam = jget(input, "server_type", std::string()) == "steam";
    const bool isCustom = jget(input, "server_type", std::string()) == "custom";
    const bool skipJavaMem = isSteam || isCustom;
    const std::string javaPath = jget(input, "java_path", std::string());
    if (!skipJavaMem && javaPath.empty()) {
        errors.push_back("Java 检查: 出错，缺失");
    }
    const long long minV = jget(input, "min_memory", 0LL);
    const long long maxV = jget(input, "max_memory", 0LL);
    if (!skipJavaMem) {
        const bool hasMin = input.is_object() && input.contains("min_memory");
        const bool hasMax = input.is_object() && input.contains("max_memory");
        if (!hasMin || !hasMax) {
            errors.push_back("内存检查: 出错, 内容为空");
        } else if (minV > maxV) {
            errors.push_back("内存检查: 出错, 最小内存必须小于等于最大内存");
        }
    }
    if (!isSteam && jget(input, "core_file_name", std::string()).empty()) {
        errors.push_back("核心检查: 出错，缺失");
    }
    const std::string name = jget(input, "name", std::string());
    std::string nameError = "服务器名称检查: 出错";
    bool nameBad = false;
    if (name.empty()) {
        nameError += "，未填写";
        nameBad = true;
    } else if (std::find(kIllegalNames.begin(), kIllegalNames.end(), toLower(name)) != kIllegalNames.end()) {
        nameError += "，名称与操作系统冲突";
        nameBad = true;
    } else {
        for (const auto& ch : kIllegalChars) {
            if (name.find(ch) != std::string::npos) {
                nameError += "，名称含有不合法字符";
                nameBad = true;
                break;
            }
        }
    }
    if (nameBad) {
        errors.push_back(nameError);
    }
    std::string result;
    for (const auto& e : errors) {
        if (!result.empty()) {
            result += "\n";
        }
        result += e;
    }
    return result;
}

bool CCGSLServerManager::copyCore(const std::string& corePath, const std::string& coreFileName,
                                  const std::string& serverName, const std::string& fromZipDir)
{
    const std::string targetDir = ccgsl::serverRootDir() + "/" + serverName;
    // 宽路径:中文服务器名下窄字符串构造 path 会按 ANSI 码页解码而抛异常。
    const std::filesystem::path targetDirW = std::filesystem::path(ccgsl::utf8ToWide(targetDir));
    if (!fromZipDir.empty()) {
        // Modpack: recursively copy extracted directory content.
        std::error_code ec;
        std::filesystem::create_directories(targetDirW, ec);
        for (const auto& entry : std::filesystem::directory_iterator(ccgsl::fsPath(fromZipDir), ec)) {
            if (ec) {
                return false;
            }
            const std::string dst = targetDir + "/" + ccgsl::fsFileNameUtf8(entry.path());
            if (entry.is_directory()) {
                // UTF-8/宽路径步进:path::string() 是 ANSI 转换,emoji 等字符抛 1113。
                if (!copyDirRecursive(ccgsl::fsPathUtf8(entry.path()), dst)) {
                    return false;
                }
            } else {
                std::filesystem::copy_file(entry.path(),
                                           std::filesystem::path(ccgsl::utf8ToWide(dst)),
                                           std::filesystem::copy_options::overwrite_existing, ec);
                if (ec) {
                    return false;
                }
            }
        }
        return true;
    }
    // Single file copy.
    std::error_code ec;
    std::filesystem::create_directories(targetDirW, ec);
    const std::string dst = targetDir + "/" + coreFileName;
    std::filesystem::copy_file(ccgsl::utf8ToWide(corePath),
                               std::filesystem::path(ccgsl::utf8ToWide(dst)),
                               std::filesystem::copy_options::overwrite_existing, ec);
    return !ec;
}

std::string CCGSLServerManager::createServer(const json& input, const std::string& corePath,
                                             bool acceptEula)
{
    const std::string name = jget(input, "name", std::string());
    // 列表读改写串行化:基岩版创建跑在工作线程,与 UI 线程并发写
    // 全局列表会互相覆盖(丢服务器条目)。
    std::lock_guard<std::mutex> listLock(m_listMutex);
    if (serverExists(name)) {
        return "已存在同名服务器！请更改服务器名。";
    }
    // 外部控制器模式:服务器目录即用户原文件夹,不创建/不写入/不删除。
    const bool external =
        input.is_object() && input.contains("_external_dir") && input["_external_dir"].is_string()
        && !input["_external_dir"].get<std::string>().empty();
    const bool requireFresh = !external && jget(input, "_require_new_server_dir", false);
    const bool writeLocalConfig = !onlyGlobalConfig();
    const auto targetDir = fsPath(serverRootDir() + "/" + name);
    const std::string singlePath = ccgsl::perServerConfigPath(name);
    const auto configDir = fsPath(singlePath).parent_path();

    const auto removeFreshDirs = [&]() {
        std::error_code ignored;
        if (writeLocalConfig) {
            std::filesystem::remove_all(configDir, ignored);
        }
        std::filesystem::remove_all(targetDir, ignored);
    };

    // 失败回滚:从全局列表移除该条目;外部模式绝不触碰用户文件夹。
    const auto rollback = [&]() {
        std::error_code ec;
        json list = readGlobalList();
        if (list.is_array()) {
            for (size_t i = 0; i < list.size(); ++i) {
                if (jget(list[i], "name", std::string()) == name) {
                    list.erase(i);
                    break;
                }
            }
            writeGlobalList(list);
        }
        if (requireFresh) {
            removeFreshDirs();
        } else if (!external) {
            std::filesystem::remove_all(
                std::filesystem::path(ccgsl::utf8ToWide(serverDir(name))), ec);
        } else {
            const std::filesystem::path cfgPath(
                ccgsl::utf8ToWide(ccgsl::perServerConfigPath(name)));
            std::filesystem::remove(cfgPath, ec);
            std::filesystem::remove(cfgPath.parent_path(), ec);
            ec.clear();
        }
    };

    ServerConfig cfg = ServerConfig::fromJson(input);
    cfg.name = name;
    if (cfg.icon.empty()) {
        cfg.icon = "Grass.png";
    }
    if (cfg.memoryUnit.empty()) {
        cfg.memoryUnit = "M";
    }

    // 1. mkdir(宽路径:中文服务器名不能经窄字符串直转 path);外部模式跳过。
    std::error_code ec;
    if (requireFresh) {
        if (!std::filesystem::create_directory(targetDir, ec)) {
            return "服务器目录已存在或无法创建，请检查同名目录或更换服务器名。";
        }
        if (writeLocalConfig && !std::filesystem::create_directory(configDir, ec)) {
            std::filesystem::remove(targetDir, ec);
            return "服务器配置目录已存在或无法创建，请检查同名目录或更换服务器名。";
        }
    } else if (!external) {
        std::filesystem::create_directories(
            std::filesystem::path(ccgsl::utf8ToWide(ccgsl::serverRootDir() + "/" + name)), ec);
        if (ec) {
            return "创建服务器文件夹失败";
        }
    }

    // 2. global list (upsert: replace any stale same-name entry)
    json globalList = readGlobalList();
    if (globalList.is_array()) {
        for (size_t i = 0; i < globalList.size();) {
            if (globalList[i].is_object() && jget(globalList[i], "name", std::string()) == name) {
                globalList.erase(i);
            } else {
                ++i;
            }
        }
    } else {
        globalList = json::array();
    }
    globalList.push_back(cfg.toJson());
    if (!writeGlobalList(globalList)) {
        if (requireFresh) {
            removeFreshDirs();
        } else if (!external) {
            std::filesystem::remove_all(
                std::filesystem::path(ccgsl::utf8ToWide(ccgsl::serverRootDir() + "/" + name)), ec);
        }
        return "写入全局配置失败";
    }

    // 3. per-server config (skipped in only-global mode)
    if (writeLocalConfig && !writeFile(singlePath, cfg.toJson().dump(2))) {
        rollback();
        return "写入服务器配置失败";
    }

    // 4. copy core (skipped when the core already lives in the server dir,
    // e.g. after a Fabric vanilla-jar pre-download).
    // Guard: a 0-byte/partial core (failed download that looked successful)
    // would make the server die instantly on launch.
    const std::string fromZipDir = jget(input, "_from_zip_dir", std::string());
    if (!corePath.empty() && fromZipDir.empty() && fileSize(corePath) <= 0) {
        rollback();
        return "核心文件为空（下载不完整），请重新下载后再导入";
    }
    if (!corePath.empty() && !copyCore(corePath, cfg.coreFileName, name, fromZipDir)) {
        rollback();
        return "复制服务器核心失败";
    }

    // 5. auto-accept EULA(外部模式绝不写入用户文件夹)。
    if (acceptEula && !external) {
        writeFile(serverDir(name) + "/eula.txt", "eula=true\n");
    }

    CCGSL_LOG_INFO("服务器已创建: " + name);
    notifyChanged();
    return std::string();
}

std::string CCGSLServerManager::deleteServer(const std::string& name)
{
    std::lock_guard<std::mutex> listLock(m_listMutex);
    if (!serverExists(name)) {
        return "服务器不存在";
    }
    std::error_code ec;
    // 外部控制器模式绝不删除用户文件夹:仅移除 CCGSL 自己的记录。
    if (!isExternalServer(name)) {
        std::filesystem::remove_all(
            std::filesystem::path(ccgsl::utf8ToWide(serverDir(name))), ec);
    }
    // 每服务器配置存于 serverconfig/<name>/(受保护目录;旧位置在服务器目录内,随目录一并删除)。
    {
        const std::filesystem::path cfgPath(
            ccgsl::utf8ToWide(ccgsl::perServerConfigPath(name)));
        std::filesystem::remove(cfgPath, ec);
        ec.clear();
        // 配置删除后清理空的 serverconfig/<name>/ 目录(失败静默)。
        std::filesystem::remove(cfgPath.parent_path(), ec);
        ec.clear();
    }
    json globalList = readGlobalList();
    for (size_t i = 0; i < globalList.size(); ++i) {
        if (jget(globalList[i], "name", std::string()) == name) {
            globalList.erase(i);
            break;
        }
    }
    writeGlobalList(globalList);
    CCGSL_LOG_INFO("服务器已删除: " + name);
    notifyChanged();
    return std::string();
}

std::string CCGSLServerManager::updateServer(const std::string& oldName, const json& input,
                                             const std::string& newCorePath, bool deleteOldCore)
{
    std::lock_guard<std::mutex> listLock(m_listMutex);
    ServerConfig cfg = ServerConfig::fromJson(input);
    if (cfg.icon.empty()) {
        cfg.icon = "Grass.png";
    }
    if (cfg.memoryUnit.empty()) {
        cfg.memoryUnit = "M";
    }

    if (!serverExists(oldName)) {
        return "服务器不存在";
    }
    if (cfg.name != oldName && serverExists(cfg.name)) {
        return "已存在同名服务器！请更改服务器名。";
    }

    const json oldCfg = readServerConfig(oldName);
    const std::string oldCoreFileName = jget(oldCfg, "core_file_name", std::string());
    const bool external = isExternalServer(oldName);

    // 1. rename first(宽路径:中文服务器名不能经窄字符串直转 path)。
    // 外部控制器模式绝不重命名用户文件夹:仅改 CCGSL 记录名。
    std::error_code ec;
    if (cfg.name != oldName) {
        if (!external) {
            std::filesystem::rename(
                std::filesystem::path(ccgsl::utf8ToWide(serverDir(oldName))),
                std::filesystem::path(ccgsl::utf8ToWide(ccgsl::serverRootDir() + "/" + cfg.name)), ec);
            if (ec) {
                return "重命名服务器文件夹失败";
            }
        }
        // 元配置同步改名(serverconfig/<old>/ → serverconfig/<new>/)。
        const std::filesystem::path newCfgPath(
            ccgsl::utf8ToWide(ccgsl::perServerConfigPath(cfg.name)));
        std::filesystem::create_directories(newCfgPath.parent_path(), ec);
        ec.clear();
        std::filesystem::rename(
            std::filesystem::path(ccgsl::utf8ToWide(ccgsl::perServerConfigPath(oldName))),
            newCfgPath, ec);
        ec.clear();
    }

    // 2. core change copy. Forge/NeoForge 自动安装会把新核心(shim)直接
    // 写入服务器目录,此时 newCorePath 为空;目标文件已存在则无需复制。
    // 外部模式不改动核心文件(换核心走核心复制分支,但外部目录只读处理:
    // 与改名同理,保持用户文件夹原样)。
    if (!external && cfg.coreFileName != oldCoreFileName) {
        const std::string dst = serverDir(cfg.name) + "/" + cfg.coreFileName;
        if (!fileExists(dst)) {
            if (newCorePath.empty() || !fileExists(newCorePath)) {
                return "新的核心文件不存在";
            }
            std::filesystem::copy_file(std::filesystem::path(ccgsl::utf8ToWide(newCorePath)),
                                       std::filesystem::path(ccgsl::utf8ToWide(dst)),
                                       std::filesystem::copy_options::overwrite_existing, ec);
            if (ec) {
                return "复制新核心失败";
            }
        }
        if (deleteOldCore) {
            std::filesystem::remove(
                std::filesystem::path(ccgsl::utf8ToWide(serverDir(cfg.name) + "/" + oldCoreFileName)),
                ec);
        }
    }

    // 3. global list: remove old entry, prepend new config
    json globalList = readGlobalList();
    for (size_t i = 0; i < globalList.size(); ++i) {
        if (jget(globalList[i], "name", std::string()) == oldName) {
            globalList.erase(i);
            break;
        }
    }
    globalList.insert(globalList.begin(), cfg.toJson());
    if (!writeGlobalList(globalList)) {
        return "写入全局配置失败";
    }

    // 4. per-server config (skipped in only-global mode)
    const std::string singlePath = ccgsl::perServerConfigPath(cfg.name);
    if (!onlyGlobalConfig() && !writeFile(singlePath, cfg.toJson().dump(2))) {
        return "写入服务器配置失败";
    }

    CCGSL_LOG_INFO("服务器已更新: " + cfg.name);
    notifyChanged();
    return std::string();
}

void CCGSLServerManager::setChangeCallback(std::function<void()> cb)
{
    m_changeCb = std::move(cb);
}

void CCGSLServerManager::notifyChanged()
{
    if (m_changeCb) {
        m_changeCb();
    }
}

} // namespace ccgsl

namespace ccgsl {

WorldBackupResult backupWorldSaves(const std::string& serverDir,
                                   const std::string& serverName,
                                   const std::string& destZip,
                                   const ZipProgress& progress)
{
    WorldBackupResult r;
    // 存档目录:server.properties 的 level-name + 地狱/末地。
    std::string level = "world";
    {
        const auto props =
            ccgsl::parseKeyValueLines(readFile(serverDir + "/server.properties"));
        const auto it = props.find("level-name");
        if (it != props.end() && !it->second.empty()) {
            level = it->second;
        }
    }
    r.level = level;

    const std::string tempDir = dataPath("CCGSL/BackupTemp_" + serverName);
    removePath(tempDir);
    std::error_code ec;
    std::filesystem::create_directories(std::filesystem::path(utf8ToWide(tempDir)), ec);
    bool copied = true;
    for (const auto& sub : {level, level + "_nether", level + "_the_end"}) {
        const std::string from = serverDir + "/" + sub;
        if (fileExists(from) && !copyPath(from, tempDir + "/" + sub)) {
            copied = false;
            break;
        }
    }
    if (!copied) {
        removePath(tempDir);
        r.error = "复制存档目录失败";
        return r;
    }
    std::filesystem::create_directories(
        std::filesystem::path(utf8ToWide(destZip)).parent_path(), ec);
    if (!zipDirectoryEx(tempDir, destZip, progress)) {
        removePath(tempDir);
        r.error = "压缩存档失败";
        return r;
    }
    removePath(tempDir);
    r.ok = true;
    return r;
}

} // namespace ccgsl
