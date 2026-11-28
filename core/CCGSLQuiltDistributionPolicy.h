#pragma once

#include "nlohmann/json.hpp"

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <map>
#include <regex>
#include <set>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

namespace ccgsl::quilt {

struct Entry { std::string path; std::int64_t bytes = 0; bool directory = false; };
struct Identity { bool ok = false; std::string minecraft, loader; };

inline bool version(const std::string& s)
{
    return s.size() <= 64 && std::regex_match(s,
        std::regex(R"([0-9]+\.[0-9]+(?:\.[0-9]+)?(?:[-+][0-9A-Za-z.]+)?)"));
}

inline bool relativePath(const std::string& s)
{
    if (s.empty() || s.size() > 512 || s.front() == '/' || s.back() == '/'
        || s.find_first_of("\\:%?#\r\n\t") != std::string::npos) return false;
    std::istringstream parts(s); std::string part;
    while (std::getline(parts, part, '/')) {
        if (part.empty() || part == "." || part == "..") return false;
        for (unsigned char c : part) if (c < 32 || c >= 127) return false;
    }
    return true;
}

inline Identity inspect(const std::vector<Entry>& entries, const std::string& properties)
{
    Identity out;
    if (entries.empty() || entries.size() > 512 || properties.size() > 4096
        || properties.find('\0') != std::string::npos) return out;
    std::map<std::string, std::int64_t> files;
    std::set<std::string> names;
    std::int64_t total = 0;
    for (const auto& e : entries) {
        auto path = e.path;
        if (e.directory && !path.empty() && path.back() == '/') path.pop_back();
        if (!relativePath(path)) return out;
        auto lower = path;
        std::transform(lower.begin(), lower.end(), lower.begin(),
            [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        if (!names.insert(lower).second) return out;
        if (e.directory) continue;
        if (e.bytes <= 0 || e.bytes > 128 * 1024 * 1024) return out;
        total += e.bytes;
        if (total > 256 * 1024 * 1024) return out;
        if (path != "server.jar" && path != "quilt-server-launcher.properties"
            && path != "minecraft.jar"
            && !(path.rfind("libraries/", 0) == 0 && path.size() > 4
                && path.substr(path.size() - 4) == ".jar")) return out;
        files.emplace(path, e.bytes);
    }
    if (!files.count("server.jar") || files["server.jar"] > 65536
        || !files.count("quilt-server-launcher.properties")) return out;
    std::istringstream lines(properties); std::string line; int serverKeys = 0;
    while (std::getline(lines, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.empty() || line.front() == '#' || line.front() == '!') continue;
        if (line != "serverJar=minecraft.jar") return out;
        ++serverKeys;
    }
    if (serverKeys != 1) return out;
    int loaderCount = 0, intermediaryCount = 0, hashedCount = 0;
    for (const auto& [path, size] : files) {
        (void)size; std::smatch m;
        if (std::regex_match(path, m, std::regex(
                R"(libraries/org/quiltmc/quilt-loader/([^/]+)/quilt-loader-([^/]+)\.jar)"))) {
            if (m[1] != m[2] || !version(m[1])) return {};
            out.loader = m[1]; ++loaderCount;
        }
        if (std::regex_match(path, m, std::regex(
                R"(libraries/net/fabricmc/intermediary/([^/]+)/intermediary-([^/]+)\.jar)"))) {
            if (m[1] != m[2] || !version(m[1])) return {};
            out.minecraft = m[1]; ++intermediaryCount;
        }
    }
    if (loaderCount != 1 || intermediaryCount != 1) return {};
    const auto hashed = "libraries/org/quiltmc/hashed/" + out.minecraft
        + "/hashed-" + out.minecraft + ".jar";
    for (const auto& [path, size] : files) if (path == hashed) ++hashedCount;
    if (hashedCount != 1) return {};
    out.ok = true;
    return out;
}

inline bool launcherManifest(const Identity& id, const std::string& raw,
                             const std::vector<Entry>& entries)
{
    if (!id.ok || raw.empty() || raw.size() > 65536 || raw.find('\0') != std::string::npos)
        return false;
    std::string unfolded;
    for (std::size_t i = 0; i < raw.size(); ++i) {
        if (raw[i] == '\r') continue;
        if (raw[i] == '\n' && i + 1 < raw.size() && raw[i + 1] == ' ') { ++i; continue; }
        unfolded += raw[i];
    }
    std::istringstream lines(unfolded); std::string line, main, cp;
    int mains = 0, paths = 0;
    while (std::getline(lines, line)) {
        if (line.rfind("Main-Class: ", 0) == 0) { main = line.substr(12); ++mains; }
        if (line.rfind("Class-Path: ", 0) == 0) { cp = line.substr(12); ++paths; }
    }
    if (mains != 1 || paths != 1
        || main != "org.quiltmc.loader.impl.launch.server.QuiltServerLauncher") return false;
    std::set<std::string> expected, actual;
    for (const auto& e : entries)
        if (!e.directory && e.path.rfind("libraries/", 0) == 0) expected.insert(e.path);
    std::istringstream tokens(cp); std::string token;
    while (tokens >> token)
        if (!relativePath(token) || !expected.count(token) || !actual.insert(token).second) return false;
    return !actual.empty() && actual == expected;
}

struct Artifact { std::string name, url, sha256; std::int64_t bytes = 0; };
struct Artifacts { bool ok = false; Artifact distribution, minecraft; };

inline Artifacts selectArtifacts(const Identity& id, const nlohmann::json& builds)
{
    Artifacts out;
    if (!id.ok || !builds.is_array() || builds.size() > 3000) return out;
    int matches = 0;
    const std::string zipName = "quilt-" + id.minecraft + "-" + id.loader + ".zip";
    for (const auto& b : builds) {
        if (!b.is_object()) continue;
        std::string label;
        if (b.contains("build")) {
            if (!b["build"].is_string()) return {};
            label = b["build"].get<std::string>();
        }
        if (label.empty() && b.contains("folder")) {
            if (!b["folder"].is_string()) return {};
            label = b["folder"].get<std::string>();
        }
        if (label != id.loader) continue;
        if (++matches != 1 || !b.contains("files") || !b["files"].is_array()) return {};
        for (const auto& f : b["files"]) {
            if (!f.is_object() || !f.contains("file") || !f["file"].is_string()) continue;
            const auto name = f["file"].get<std::string>();
            if (name != zipName && name != "minecraft.jar") continue;
            if (!f.contains("size") || !f["size"].is_number_integer()
                || !f.contains("sha256") || !f["sha256"].is_string()
                || !f.contains("url") || !f["url"].is_string()) return {};
            Artifact a{name, f["url"].get<std::string>(), f["sha256"].get<std::string>(),
                       f["size"].get<std::int64_t>()};
            if (a.bytes <= 0 || a.bytes > 256 * 1024 * 1024
                || !std::regex_match(a.sha256, std::regex("[a-f0-9]{64}"))
                || a.url != "https://www.coremirrors.com/dl/Quilt/" + id.minecraft
                    + "/" + id.loader + "/" + name) return {};
            auto& target = name == zipName ? out.distribution : out.minecraft;
            if (!target.name.empty()) return {};
            target = std::move(a);
        }
    }
    out.ok = matches == 1 && !out.distribution.name.empty() && !out.minecraft.name.empty();
    return out;
}

} // namespace ccgsl::quilt
