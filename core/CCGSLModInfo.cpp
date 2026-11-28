#include "pch.h"
#include "CCGSLModInfo.h"

#include "CCGSLCommon.h"
#include "CCGSLZipUtils.h"

#include "nlohmann/json.hpp"

#include <filesystem>
#include <regex>

namespace ccgsl {

using json = nlohmann::json;

namespace {

// 提取 "key: value" 行首匹配的值(去引号)。避免 "api-version:" 之类的子串误匹配。
std::string yamlValue(const std::string& text, const std::string& key)
{
    const std::string needle = key + ":";
    size_t pos = 0;
    while ((pos = text.find(needle, pos)) != std::string::npos) {
        const bool atLineStart = pos == 0 || text[pos - 1] == '\n' || text[pos - 1] == '\r';
        if (atLineStart) {
            size_t lineEnd = text.find('\n', pos);
            if (lineEnd == std::string::npos) {
                lineEnd = text.size();
            }
            std::string line = text.substr(pos + needle.size(), lineEnd - pos - needle.size());
            const size_t b = line.find_first_not_of(" \t\r\"'");
            if (b == std::string::npos) {
                return std::string();
            }
            const size_t e = line.find_last_not_of(" \t\r\"'");
            return line.substr(b, e - b + 1);
        }
        pos += needle.size();
    }
    return std::string();
}

// TOML key="value"(Forge/NeoForge mods.toml)。
std::string tomlValue(const std::string& text, const std::string& key)
{
    const std::regex re(key + "\\s*=\\s*\"([^\"]*)\"");
    std::smatch m;
    if (std::regex_search(text, m, re)) {
        return m[1].str();
    }
    return std::string();
}

ModInfoEntry parseJar(const std::filesystem::path& jar, bool isMod)
{
    ModInfoEntry e;
    e.fileName = jar.filename().wstring();
    e.isMod = isMod;
    // jar.string() 是 ANSI(CP_ACP)窄化:中文/emoji 文件名会抛 1113 或变成
    // '?' 乱码,readZipEntry 随即读不到 mods.toml / fabric.mod.json。
    const std::string jarPath = fsPathUtf8(jar);
    std::string name;
    std::string version;
    if (isMod) {
        // Fabric: fabric.mod.json
        const std::string fabric = readZipEntry(jarPath, "fabric.mod.json");
        if (!fabric.empty()) {
            try {
                const json j = json::parse(fabric);
                if (j.is_object()) {
                    if (j.contains("name") && j["name"].is_string()) {
                        name = j["name"].get<std::string>();
                    }
                    if (j.contains("version") && j["version"].is_string()) {
                        version = j["version"].get<std::string>();
                    }
                }
            } catch (...) {
            }
        }
        // Forge/NeoForge: META-INF/mods.toml(缺省补读其余字段)
        if (name.empty() || version.empty()) {
            std::string toml = readZipEntry(jarPath, "META-INF/mods.toml");
            if (toml.empty()) {
                toml = readZipEntry(jarPath, "META-INF/neoforge.mods.toml");
            }
            if (!toml.empty()) {
                const std::string modId = tomlValue(toml, "modId");
                const std::string display = tomlValue(toml, "displayName");
                const std::string ver = tomlValue(toml, "version");
                if (name.empty()) {
                    name = display.empty() ? modId : display;
                }
                if (version.empty()) {
                    version = ver;
                }
            }
        }
    } else {
        // Bukkit/Spigot/Paper/BungeeCord 插件
        std::string yml = readZipEntry(jarPath, "plugin.yml");
        if (yml.empty()) {
            yml = readZipEntry(jarPath, "bungee.yml");
        }
        if (yml.empty()) {
            yml = readZipEntry(jarPath, "paper-plugin.yml");
        }
        if (!yml.empty()) {
            name = yamlValue(yml, "name");
            version = yamlValue(yml, "version");
        }
    }
    if (name.empty()) {
        name = wideToUtf8(jar.stem().wstring());
    }
    e.name = utf8ToWide(name);
    e.version = utf8ToWide(version);
    return e;
}

} // namespace

std::vector<ModInfoEntry> enumerateServerResources(const std::string& serverDir)
{
    std::vector<ModInfoEntry> out;
    const std::filesystem::path base(utf8ToWide(serverDir));
    const std::pair<const wchar_t*, bool> kinds[] = {
        { L"mods", true },
        { L"plugins", false },
    };
    for (const auto& kind : kinds) {
        std::error_code ec;
        const std::filesystem::path dir = base / kind.first;
        if (!std::filesystem::exists(dir, ec)) {
            continue;
        }
        for (const auto& entry : std::filesystem::directory_iterator(dir, ec)) {
            if (ec) {
                break;
            }
            if (!entry.is_regular_file()) {
                continue;
            }
            const std::wstring ext = entry.path().extension().wstring();
            if (ext != L".jar" && ext != L".zip") {
                continue;
            }
            out.push_back(parseJar(entry.path(), kind.second));
        }
    }
    return out;
}

} // namespace ccgsl
