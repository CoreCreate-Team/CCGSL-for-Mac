#pragma once

// ForgeInstaller 内部小工具(解析/常量/安装器命令与 run.bat 解析)。
// 仅在 CCGSLForgeInstaller.cpp 的 namespace ccgsl 内包含。

#include "CCGSLCommon.h"
#include "CCGSLJsonSafe.h"
#include "CCGSLVersion.h"
#include "CCGSLZipUtils.h"

#include "nlohmann/json.hpp"

#include <cstdio>
#include <fstream>
#include <string>
#include <vector>
namespace ccgsl {
using json = nlohmann::json;



namespace {

constexpr auto kUserAgent =
    L"Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36 "
    L"(KHTML, like Gecko) Chrome/140.0.0.0 Safari/537.36 Edg/140.0.0.0";
constexpr auto kBmclapiRoot = "https://bmclapi2.bangbang93.com";
constexpr auto kMojangManifest = "https://launchermeta.mojang.com/mc/game/version_manifest.json";

std::vector<std::string> splitStr(const std::string &s, char sep)
{
    std::vector<std::string> parts;
    size_t start = 0;
    for (;;) {
        const size_t pos = s.find(sep, start);
        parts.push_back(s.substr(start, pos == std::string::npos ? std::string::npos : pos - start));
        if (pos == std::string::npos) {
            break;
        }
        start = pos + 1;
    }
    return parts;
}

void replaceAll(std::string &s, const std::string &from, const std::string &to)
{
    if (from.empty()) {
        return;
    }
    size_t pos = 0;
    while ((pos = s.find(from, pos)) != std::string::npos) {
        s.replace(pos, from.size(), to);
        pos += to.size();
    }
}

bool containsCI(const std::string &s, const std::string &sub)
{
    return toLower(s).find(toLower(sub)) != std::string::npos;
}

std::string removeAllCI(const std::string &s, const std::string &sub)
{
    if (sub.empty()) {
        return s;
    }
    const std::string ls = toLower(s);
    const std::string lsub = toLower(sub);
    std::string out;
    size_t pos = 0;
    size_t found = 0;
    while ((found = ls.find(lsub, pos)) != std::string::npos) {
        out += s.substr(pos, found - pos);
        pos = found + sub.size();
    }
    out += s.substr(pos);
    return out;
}

std::string joinLines(const std::vector<std::string> &v, const std::string &sep)
{
    std::string out;
    for (size_t i = 0; i < v.size(); ++i) {
        if (i) {
            out += sep;
        }
        out += v[i];
    }
    return out;
}

// Plan: -1 不支持, 0 PlanA(经典安装器), 1 PlanB(离线预下载)
int planForFlavor(bool isNeoForge, const std::string &mcVersion)
{
    if (isNeoForge) {
        return compareVersion(mcVersion, "1.20") >= 0 ? 1 : -1;
    }
    if (compareVersion(mcVersion, "1.17") >= 0) {
        return 1;
    }
    if (compareVersion(mcVersion, "1.8") >= 0) {
        return 0;
    }
    return -1;
}

// 把安装器内 version json 的 libraries 合并进清单。
void mergeVersionLibraries(json &libs, const std::string &installer, const std::string &versionJsonPath)
{
    if (versionJsonPath.empty()) {
        return;
    }
    const std::string vtext = readZipEntry(installer, versionJsonPath);
    try {
        const json vobj = json::parse(vtext);
        for (const auto &v : jsonArray(vobj, "libraries")) {
            libs.push_back(v);
        }
    } catch (...) {
    }
}

// 从 run.bat / run.sh 解析启动参数(@libraries/.../win_args.txt 或 unix_args.txt)。
//
// [macOS] 安装器在 macOS 上生成的是 **run.sh**(没有 run.bat),里面的 token 是
// @libraries/net/minecraftforge/forge/<ver>/unix_args.txt。原来只读 run.bat,
// 于是 macOS 上装完就报"无法从 run.bat 解析启动参数"(实测 Forge 1.20.1)。
// 这里两种脚本都试:先 run.bat(Windows),再 run.sh(非 Windows)。
std::string parseForgeArgFromScript(const std::string &target, const char* scriptName)
{
    const std::string path = target + "/" + scriptName;
    const std::string content = readFile(path);
    if (content.empty()) {
        return {};
    }
    for (const auto &line : splitStr(content, '\n')) {
        const std::string trimmed = trim(line);
        // run.sh 里可能是 `java @libraries/...` 或 `exec java @libraries/...`
        if (startsWith(trimmed, "java") || trimmed.find("java ") != std::string::npos) {
            const std::vector<std::string> parts = splitStr(trimmed, ' ');
            for (const auto &p : parts) {
                if (!p.empty() && startsWith(p, "@libraries")) {
                    return p;
                }
            }
        }
    }
    // [macOS] run.bat 不存在时改看 run.sh
    return parseForgeArgFromScript(target, "run.sh");
}

std::string parseForgeArgFromRunBat(const std::string &target)
{
    // 宽路径直读:std::ifstream 的窄路径按 CP_ACP 转窄,中文开服目录下
    // run.bat 打不开 → 解析不到 @libraries/.../win_args.txt → 启动参数缺失。
    FILE* runBatFile = nullptr;
    if (_wfopen_s(&runBatFile, fsPath(target + "/run.bat").c_str(), L"rb") != 0
        || runBatFile == nullptr) {
        return {};
    }
    std::string content;
    char buf[8192];
    size_t n = 0;
    while ((n = fread(buf, 1, sizeof(buf), runBatFile)) > 0) {
        content.append(buf, n);
    }
    fclose(runBatFile);
    if (content.empty()) {
        return {};
    }
    for (const auto &line : splitStr(content, '\n')) {
        const std::string trimmed = trim(line);
        if (startsWith(trimmed, "java")) {
            const std::vector<std::string> parts = splitStr(trimmed, ' ');
            for (const auto &p : parts) {
                if (!p.empty() && startsWith(p, "@libraries")) {
                    return p;
                }
            }
        }
    }
    return {};
}

// ---- Artifact 描述符(domain:name:version[:classifier][@ext]) ----
struct Artifact {
    std::string domain;
    std::string name;
    std::string version;
    std::string classifier;
    std::string ext = "jar";
    std::string path;
    std::string file;

    static bool parse(const std::string &descriptor, Artifact *out)
    {
        const std::vector<std::string> pts = splitStr(descriptor, ':');
        if (pts.size() < 3) {
            return false;
        }
        out->domain = pts[0];
        out->name = pts[1];
        std::string last = pts.back();
        const size_t atIdx = last.find('@');
        if (atIdx != std::string::npos) {
            out->ext = last.substr(atIdx + 1);
            last = last.substr(0, atIdx);
        } else {
            out->ext = "jar";
        }
        out->version = pts[2];
        out->classifier = pts.size() > 3 ? pts[3] : std::string();
        out->file = out->name + "-" + out->version;
        if (!out->classifier.empty()) {
            out->file += "-" + out->classifier;
        }
        out->file += "." + out->ext;
        std::string domainPath = out->domain;
        replaceAll(domainPath, ".", "/");
        out->path = domainPath + "/" + out->name + "/" + out->version + "/" + out->file;
        return true;
    }
};

// ---- 版本比较统一实现见 core/CCGSLVersion.h(compareVersion) ----
// ---- SHA-1/fileSha1 统一实现见 core/CCGSLHttpDownload.h ----

std::string replaceTokens(const std::map<std::string, std::string> &tokens, const std::string &value)
{
    std::string buf;
    for (size_t x = 0; x < value.size(); ++x) {
        const char c = value[x];
        if (c == '\\') {
            if (x == value.size() - 1) {
                return std::string();
            }
            buf += value[x + 1];
            ++x;
        } else if (c == '{' || c == '\'') {
            std::string key;
            size_t y = x + 1;
            bool closed = false;
            for (; y < value.size(); ++y) {
                const char d = value[y];
                if (d == '\\') {
                    if (y == value.size() - 1) {
                        return std::string();
                    }
                    key += value[y + 1];
                    ++y;
                } else if ((c == '{' && d == '}') || (c == '\'' && d == '\'')) {
                    x = y;
                    closed = true;
                    break;
                } else {
                    key += d;
                }
            }
            if (!closed) {
                return std::string();
            }
            if (c == '\'') {
                buf += key;
            } else {
                const auto it = tokens.find(key);
                if (it == tokens.end()) {
                    return std::string();
                }
                buf += it->second;
            }
        } else {
            buf += c;
        }
    }
    return buf;
}

} // namespace

} // namespace ccgsl

