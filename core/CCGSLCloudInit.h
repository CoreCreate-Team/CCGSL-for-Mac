/* Versioned, data-only recipe for rebuilding a cloud-restored server environment. */
#pragma once

#include <algorithm>
#include <cstddef>
#include <cctype>
#include <cmath>
#include <optional>
#include <regex>
#include <set>
#include <string>
#include <vector>
#include "CCGSLJsonSafe.h"
#include "nlohmann/json.hpp"

namespace ccgsl { namespace cloud {

inline constexpr auto kCloudInitEntryName = "CCGSL-CLOUD-INIT.json";
inline constexpr auto kCloudInitLegacyEntryName = "ccgsl-cloud-init.json";
inline constexpr auto kCloudInitKind = "ccgsl.cloud.init";
inline constexpr int kCloudInitVersion = 3;
inline constexpr int kCloudInitRuntimeVersion = 2;
inline constexpr int kCloudInitLegacyVersion = 1;
inline constexpr std::size_t kCloudInitMaxBytes = 32768;
inline constexpr int kCloudInitMaxMemoryMiB = 1024 * 1024;

// Optional, typed preferences only. Never contain JVM arguments, commands,
// environment variables, credentials or paths. Memory keeps its explicit unit.
struct CloudInitRuntimeSummary {
    std::optional<int> minMemory;
    std::optional<int> maxMemory;
    std::string memoryUnit;
    std::string inputEncoding;
    std::string outputEncoding;

    bool empty() const {
        return !minMemory && !maxMemory && memoryUnit.empty()
            && inputEncoding.empty() && outputEncoding.empty();
    }
};

// Declarative launch selection, never a command line. Relative loader argument
// paths are reconstructed by the trusted installer from the pinned identity.
struct CloudInitLaunchDescriptor {
    std::string kind;
    std::vector<std::string> jvmOptions;
    bool empty() const { return kind.empty() && jvmOptions.empty(); }
};

struct CloudInitPlan {
    bool present = false;
    int version = kCloudInitVersion;
    std::string uploadMode = "custom";
    std::string serverType;
    std::string minecraftVersion;
    std::string coreVersion;
    std::string coreBuild;
    std::string coreFileName;
    std::string coreArtifactKind = "runtime-jar";
    std::string sourceArtifactFileName;
    std::string sourceArtifactSha256;
    long long sourceArtifactBytes = 0;
    std::string coreSha256;
    long long coreBytes = 0;
    int javaMajor = 0;
    // Observed version is descriptive/preferred reuse, not an arbitrary download
    // request. Mirror preparation may still supply a compatible same-major JDK.
    std::string javaVersion;
    std::string createdByVersion;
    CloudInitRuntimeSummary runtime;
    CloudInitLaunchDescriptor launch;
    // Version 3 persists incomplete capture so Full/Custom backups remain
    // manual-only instead of claiming the omitted launch settings are complete.
    bool captureComplete = true;
};

inline std::string cloudInitFoldAscii(std::string name)
{
    for (char& c : name) if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    return name;
}

inline bool isCloudInitEntryName(const std::string& name)
{
    // Comparing the complete string also rejects subdirectories, drive prefixes,
    // traversal and trailing separators; only a root metadata basename matches.
    return cloudInitFoldAscii(name) == kCloudInitLegacyEntryName;
}

inline bool isCloudInitMetadataName(const std::string& name)
{
    return isCloudInitEntryName(name);
}

inline bool cloudInitIsReservedMetadataName(const std::string& name)
{
    return isCloudInitEntryName(name) || cloudInitFoldAscii(name) == "ccgslbackupmanifest.json";
}

inline bool cloudInitSafeToken(const std::string& value, std::size_t maxSize = 128)
{
    if (value.size() > maxSize || value == "." || value == "..") return false;
    for (unsigned char c : value) {
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z')
              || (c >= '0' && c <= '9') || c == '.' || c == '-' || c == '_' || c == '+'))
            return false;
    }
    return true;
}

inline bool cloudInitSafeHashBuild(const std::string& value)
{
    // Observed mirror labels: #168 and #26-bb10cf0d. The number is
    // mandatory; this is not a general #comment/URL fragment escape hatch.
    if (value.size() > 80) return false;
    static const std::regex label(R"(^#[0-9]{1,12}(?:-[A-Za-z0-9][A-Za-z0-9._+-]{0,63})?$)");
    return std::regex_match(value, label);
}

inline bool cloudInitSafeBuild(const std::string& value)
{
    return cloudInitSafeToken(value) || cloudInitSafeHashBuild(value);
}

inline bool cloudInitSafeFileName(const std::string& value)
{
    if (value.size() > 240 || value == "." || value == "..") return false;
    for (unsigned char c : value) {
        if (c < 32 || c == 127 || c == '/' || c == '\\' || c == ':' || c == '"'
            || c == '<' || c == '>' || c == '|' || c == '?' || c == '*') return false;
    }
    if (value.empty()) return true;
    if (value.back() == '.' || value.back() == ' ') return false;
    const std::string stem = cloudInitFoldAscii(value.substr(0, value.find('.')));
    if (stem == "con" || stem == "prn" || stem == "aux" || stem == "nul") return false;
    if (stem.size() == 4 && (stem.rfind("com", 0) == 0 || stem.rfind("lpt", 0) == 0)
        && stem[3] >= '1' && stem[3] <= '9') return false;
    return true;
}

inline int cloudInitJavaMajorOfVersion(const std::string& version)
{
    if (version.empty() || version.size() > 64) return 0;
    // Numeric Java release tokens with finite standard pre/build suffixes.
    // Free vendor text or captured `java -version` output is never exported.
    static const std::regex syntax(
        R"(^([0-9]{1,3})(?:\.([0-9]{1,5})){0,3}(?:_[0-9]{1,5})?(?:-(?:ea|internal))?(?:\+[0-9]{1,5}(?:\.[0-9]{1,5}){0,2})?(?:-(?:LTS|ea|internal|b[0-9]{1,5}|[0-9]{1,5}))?$)");
    if (!std::regex_match(version, syntax)) return 0;
    try {
        const auto dot = version.find('.');
        int major = std::stoi(version.substr(0, dot));
        if (major == 1) {
            if (dot == std::string::npos) return 0;
            major = std::stoi(version.substr(dot + 1));
        }
        return major > 1 && major <= 99 ? major : 0;
    } catch (...) { return 0; }
}

inline bool cloudInitCreatedByVersionValid(const std::string& value)
{
    static const std::regex version(R"(^[0-9]{1,4}\.[0-9]{1,4}\.[0-9]{1,4}\.[0-9]{1,4}$)");
    return value.empty() || (value.size() <= 19 && std::regex_match(value, version));
}

inline std::string cloudInitCanonicalEncoding(const std::string& value, bool input)
{
    const std::string lower = cloudInitFoldAscii(value);
    if (input && lower == "follow") return "follow";
    for (const char* encoding : {"utf-8", "GB18030", "ansi", "utf-16le", "utf-16be"})
        if (lower == cloudInitFoldAscii(encoding)) return encoding;
    return {};
}

inline bool validateCloudInitRuntimeSummary(const CloudInitRuntimeSummary& in, std::string& error)
{
    error.clear();
    const bool memory = in.minMemory.has_value() || in.maxMemory.has_value();
    if ((!in.memoryUnit.empty() && in.memoryUnit != "M" && in.memoryUnit != "G")
        || (memory && in.memoryUnit.empty())) {
        error = "初始化清单内存单位无效"; return false;
    }
    const int limit = in.memoryUnit == "G" ? kCloudInitMaxMemoryMiB / 1024 : kCloudInitMaxMemoryMiB;
    for (const auto& amount : {in.minMemory, in.maxMemory}) {
        if (amount && (*amount < 0 || *amount > limit)) {
            error = "初始化清单内存大小无效"; return false;
        }
    }
    if (in.minMemory && in.maxMemory && *in.minMemory > *in.maxMemory) {
        error = "初始化清单内存范围无效"; return false;
    }
    if ((!in.inputEncoding.empty() && cloudInitCanonicalEncoding(in.inputEncoding, true) != in.inputEncoding)
        || (!in.outputEncoding.empty() && cloudInitCanonicalEncoding(in.outputEncoding, false) != in.outputEncoding)) {
        error = "初始化清单编码无效"; return false;
    }
    return true;
}

// Local configuration is projected, never copied. Unsupported or fractional
// memory observations are omitted rather than truncated into a new preference.
inline CloudInitRuntimeSummary deriveCloudInitRuntimeSummary(const nlohmann::json& cfg)
{
    CloudInitRuntimeSummary out;
    if (!cfg.is_object()) return out;
    if (cfg.contains("memory_unit") && cfg["memory_unit"].is_string()) {
        const auto unit = cloudInitFoldAscii(cfg["memory_unit"].get<std::string>());
        if (unit == "m" || unit == "g") out.memoryUnit = unit == "m" ? "M" : "G";
    }
    const int limit = out.memoryUnit == "G" ? kCloudInitMaxMemoryMiB / 1024 : kCloudInitMaxMemoryMiB;
    const auto takeMemory = [&](const char* key) -> std::optional<int> {
        if (out.memoryUnit.empty() || !cfg.contains(key) || !cfg[key].is_number()) return {};
        const double number = cfg[key].get<double>();
        if (!std::isfinite(number) || number < 0 || number > limit || std::floor(number) != number) return {};
        return static_cast<int>(number);
    };
    out.minMemory = takeMemory("min_memory");
    out.maxMemory = takeMemory("max_memory");
    if (out.minMemory && out.maxMemory && *out.minMemory > *out.maxMemory) {
        out.minMemory.reset(); out.maxMemory.reset();
    }
    if (cfg.contains("input_encoding") && cfg["input_encoding"].is_string())
        out.inputEncoding = cloudInitCanonicalEncoding(cfg["input_encoding"].get<std::string>(), true);
    if (cfg.contains("output_decoding") && cfg["output_decoding"].is_string())
        out.outputEncoding = cloudInitCanonicalEncoding(cfg["output_decoding"].get<std::string>(), false);
    return out;
}

inline std::string cloudInitLaunchKind(const std::string& serverType)
{
    const auto type = cloudInitFoldAscii(serverType);
    if (type == "forge" || type == "neoforge") return "forge-args";
    if (type == "fabric") return "fabric";
    return "jar";
}

inline bool cloudInitSafeJvmOption(const std::string& value)
{
    // No -D free text, agents, classpaths, modules, files, URLs, or shell syntax.
    // Finite, commonly used VM switches only; values cannot encode credentials.
    static const std::set<std::string> switches{
        "-XX:+UseG1GC", "-XX:+UseZGC", "-XX:+UseParallelGC", "-XX:+UseSerialGC",
        "-XX:+UnlockExperimentalVMOptions", "-XX:+UnlockDiagnosticVMOptions",
        "-XX:+AlwaysPreTouch", "-XX:+DisableExplicitGC", "-XX:+ParallelRefProcEnabled",
        "-XX:+UseStringDeduplication", "-XX:+PerfDisableSharedMem", "-XX:-UseBiasedLocking",
        "-XX:+ExplicitGCInvokesConcurrent", "-XX:+UseNUMA", "-XX:+ZGenerational",
        "-XX:+UseLargePages", "-XX:+UseTransparentHugePages",
        "-Dfile.encoding=UTF-8", "-Dfile.encoding=GB18030", "-Dsun.jnu.encoding=UTF-8",
        "-Dterminal.jline=false", "-Dterminal.ansi=true",
        "-Daikars.new.flags=true"
    };
    if (switches.count(value)) return true;
    if (value.empty() || value.size() > 96) return false;
    static const std::regex memory(R"(^-Xss([0-9]{1,7})([mMgGkK])$)");
    static const std::regex numeric(R"(^-XX:(?:MaxGCPauseMillis|ParallelGCThreads|ConcGCThreads|G1NewSizePercent|G1MaxNewSizePercent|G1ReservePercent|G1HeapWastePercent|G1MixedGCCountTarget|InitiatingHeapOccupancyPercent|G1MixedGCLiveThresholdPercent|G1RSetUpdatingPauseTimePercent|SurvivorRatio|MaxTenuringThreshold|G1ConcRefinementThreads|G1HeapRegionSize|ReservedCodeCacheSize|NonNMethodCodeHeapSize|ProfiledCodeHeapSize|NonProfiledCodeHeapSize)=([0-9]{1,7})([mMkK]?)$)");
    std::smatch match;
    try {
        if (std::regex_match(value, match, memory)) {
            long long amount = std::stoll(match[1].str());
            const char unit = static_cast<char>(std::tolower(match[2].str()[0]));
            if (unit == 'g') amount *= 1024;
            if (unit == 'k') amount = (amount + 1023) / 1024;
            return amount > 0 && amount <= kCloudInitMaxMemoryMiB;
        }
        if (std::regex_match(value, match, numeric))
            return std::stoll(match[1].str()) <= kCloudInitMaxMemoryMiB;
    } catch (...) {}
    return false;
}

inline bool validateCloudInitLaunch(const CloudInitPlan& plan, std::string& error)
{
    if (!plan.launch.kind.empty() && plan.launch.kind != cloudInitLaunchKind(plan.serverType)) {
        error = "初始化清单启动类型与核心不一致"; return false;
    }
    if (plan.launch.jvmOptions.size() > 64) { error = "初始化清单启动选项过多"; return false; }
    for (const auto& option : plan.launch.jvmOptions) {
        if (!cloudInitSafeJvmOption(option)) { error = "初始化清单包含不安全启动选项"; return false; }
    }
    return true;
}

inline bool validateCloudInitPlan(const CloudInitPlan& in, std::string& error)
{
    error.clear();
    if (in.version != kCloudInitVersion && in.version != kCloudInitRuntimeVersion
        && in.version != kCloudInitLegacyVersion) {
        error = "初始化清单版本不支持"; return false;
    }
    if (in.uploadMode != "smart" && in.uploadMode != "full" && in.uploadMode != "custom") {
        error = "初始化清单上传模式无效"; return false;
    }
    if (!cloudInitSafeToken(in.serverType, 48) || !cloudInitSafeToken(in.minecraftVersion)
        || !cloudInitSafeToken(in.coreVersion) || !cloudInitSafeBuild(in.coreBuild)
        || !cloudInitSafeFileName(in.coreFileName)) {
        error = "初始化清单版本或文件名无效"; return false;
    }
    for (std::string version : { in.minecraftVersion, in.coreVersion, in.coreBuild }) {
        version = cloudInitFoldAscii(version);
        if (version == "latest" || version == "recommended" || version == "stable" || version == "current") {
            error = "初始化清单需要精确版本"; return false;
        }
    }
    if (in.coreArtifactKind != "runtime-jar" && in.coreArtifactKind != "installer"
        && in.coreArtifactKind != "generated-launcher" && in.coreArtifactKind != "preinstalled") {
        error = "初始化清单核心来源类型无效"; return false;
    }
    if (!cloudInitSafeFileName(in.sourceArtifactFileName)) {
        error = "初始化清单来源文件名无效"; return false;
    }
    const auto validHash = [](const std::string& value) {
        return value.empty() || (value.size() == 64 && std::all_of(value.begin(), value.end(),
            [](unsigned char c) { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'); }));
    };
    if (!validHash(in.sourceArtifactSha256) || !validHash(in.coreSha256)) {
        error = "初始化清单校验值无效"; return false;
    }
    if (in.sourceArtifactBytes < 0 || in.sourceArtifactBytes > 64LL * 1024 * 1024 * 1024
        || in.coreBytes < 0 || in.coreBytes > 64LL * 1024 * 1024 * 1024
        || in.javaMajor < 0 || in.javaMajor > 99) {
        error = "初始化清单大小或Java版本无效"; return false;
    }
    if (!in.javaVersion.empty() && (in.javaMajor == 0
        || cloudInitJavaMajorOfVersion(in.javaVersion) != in.javaMajor)) {
        error = "初始化清单Java版本不一致"; return false;
    }
    if (!cloudInitCreatedByVersionValid(in.createdByVersion)) {
        error = "初始化清单客户端版本无效"; return false;
    }
    return validateCloudInitRuntimeSummary(in.runtime, error) && validateCloudInitLaunch(in, error);
}

inline std::string buildCloudInitJson(const CloudInitPlan& plan)
{
    std::string error;
    if (!validateCloudInitPlan(plan, error)) return {};
    try {
        nlohmann::json j = {
            {"kind", kCloudInitKind}, {"version", kCloudInitVersion}, {"uploadMode", plan.uploadMode},
            {"serverType", plan.serverType}, {"minecraftVersion", plan.minecraftVersion},
            {"coreVersion", plan.coreVersion}, {"coreBuild", plan.coreBuild},
            {"coreFileName", plan.coreFileName}, {"coreSha256", plan.coreSha256},
            {"coreArtifactKind", plan.coreArtifactKind}, {"sourceArtifactFileName", plan.sourceArtifactFileName},
            {"sourceArtifactSha256", plan.sourceArtifactSha256}, {"sourceArtifactBytes", plan.sourceArtifactBytes},
            {"coreBytes", plan.coreBytes}, {"javaMajor", plan.javaMajor},
            {"captureComplete", plan.captureComplete}
        };
        if (!plan.javaVersion.empty()) j["javaVersion"] = plan.javaVersion;
        if (!plan.createdByVersion.empty()) j["createdByVersion"] = plan.createdByVersion;
        if (!plan.runtime.empty()) {
            auto& runtime = j["runtime"] = nlohmann::json::object();
            if (plan.runtime.minMemory) runtime["minMemory"] = *plan.runtime.minMemory;
            if (plan.runtime.maxMemory) runtime["maxMemory"] = *plan.runtime.maxMemory;
            if (!plan.runtime.memoryUnit.empty()) runtime["memoryUnit"] = plan.runtime.memoryUnit;
            if (!plan.runtime.inputEncoding.empty()) runtime["inputEncoding"] = plan.runtime.inputEncoding;
            if (!plan.runtime.outputEncoding.empty()) runtime["outputEncoding"] = plan.runtime.outputEncoding;
        }
        j["launch"] = {{"kind", plan.launch.kind.empty() ? cloudInitLaunchKind(plan.serverType) : plan.launch.kind},
                       {"jvmOptions", plan.launch.jvmOptions}};
        const std::string text = j.dump(2) + "\n";
        return text.size() <= kCloudInitMaxBytes ? text : std::string();
    } catch (...) { return {}; }
}

inline bool parseCloudInitJson(const std::string& text, CloudInitPlan& out, std::string& error)
{
    out = CloudInitPlan{}; error.clear();
    if (text.empty() || text.size() > kCloudInitMaxBytes) {
        error = "初始化清单为空或过大"; return false;
    }
    bool duplicate = false;
    std::vector<std::set<std::string>> objectKeys;
    const auto callback = [&](int, nlohmann::json::parse_event_t event, nlohmann::json& value) {
        if (event == nlohmann::json::parse_event_t::object_start) objectKeys.emplace_back();
        else if (event == nlohmann::json::parse_event_t::object_end) objectKeys.pop_back();
        else if (event == nlohmann::json::parse_event_t::key
                 && !objectKeys.back().insert(value.get<std::string>()).second) duplicate = true;
        return true;
    };
    const auto j = nlohmann::json::parse(text, callback, false);
    if (!j.is_object()) { error = "初始化清单不是有效JSON"; return false; }
    if (duplicate) { error = "初始化清单包含重复字段"; return false; }
    const std::set<std::string> keys = {"kind", "version", "uploadMode", "serverType",
        "minecraftVersion", "coreVersion", "coreBuild", "coreFileName", "coreSha256",
        "coreBytes", "javaMajor", "coreArtifactKind", "sourceArtifactFileName",
        "sourceArtifactSha256", "sourceArtifactBytes", "javaVersion", "createdByVersion", "runtime", "launch", "captureComplete"};
    for (auto it = j.begin(); it != j.end(); ++it) {
        if (keys.count(it.key()) == 0) { error = "初始化清单包含不支持的字段"; return false; }
    }
    if (!j.contains("kind") || !j["kind"].is_string() || j["kind"].get<std::string>() != kCloudInitKind
        || !j.contains("version") || !j["version"].is_number_integer()
        || (j["version"] != kCloudInitLegacyVersion && j["version"] != kCloudInitRuntimeVersion
            && j["version"] != kCloudInitVersion)) {
        error = "初始化清单格式或版本不支持"; return false;
    }
    if (j["version"] == kCloudInitLegacyVersion
        && (j.contains("javaVersion") || j.contains("createdByVersion") || j.contains("runtime"))) {
        error = "旧版初始化清单包含新版字段"; return false;
    }
    if (j["version"] != kCloudInitVersion && (j.contains("launch") || j.contains("captureComplete"))) {
        error = "旧版初始化清单包含新版启动字段"; return false;
    }
    if (j["version"] == kCloudInitVersion) {
        if (!j.contains("captureComplete") || !j["captureComplete"].is_boolean()) {
            error = "初始化清单捕获状态无效"; return false;
        }
        if (!j.contains("launch") || !j["launch"].is_object()
            || j["launch"].size() != 2 || !j["launch"].contains("kind")
            || !j["launch"]["kind"].is_string() || j["launch"]["kind"].get<std::string>().empty()
            || !j["launch"].contains("jvmOptions") || !j["launch"]["jvmOptions"].is_array()) {
            error = "初始化清单启动字段无效"; return false;
        }
        for (const auto& option : j["launch"]["jvmOptions"])
            if (!option.is_string()) { error = "初始化清单启动选项类型无效"; return false; }
    }
    for (const char* key : {"uploadMode", "serverType", "minecraftVersion", "coreVersion",
                            "coreBuild", "coreFileName", "coreSha256"}) {
        if (!j.contains(key) || !j[key].is_string()) { error = "初始化清单字段类型无效"; return false; }
    }
    if (!j.contains("coreBytes") || !j["coreBytes"].is_number_integer()
        || !j.contains("javaMajor") || !j["javaMajor"].is_number_integer()) {
        error = "初始化清单字段类型无效"; return false;
    }
    for (const char* key : {"coreArtifactKind", "sourceArtifactFileName", "sourceArtifactSha256", "javaVersion", "createdByVersion"}) {
        if (j.contains(key) && !j[key].is_string()) {
            error = "初始化清单字段类型无效"; return false;
        }
    }
    if (j.contains("sourceArtifactBytes") && (!j["sourceArtifactBytes"].is_number_integer()
        || j["sourceArtifactBytes"] < 0 || j["sourceArtifactBytes"] > 64LL * 1024 * 1024 * 1024)) {
        error = "初始化清单来源大小无效"; return false;
    }
    if (j["javaMajor"] < 0 || j["javaMajor"] > 99
        || j["coreBytes"] < 0 || j["coreBytes"] > 64LL * 1024 * 1024 * 1024) {
        error = "初始化清单数值无效"; return false;
    }
    if (j.contains("runtime")) {
        if (!j["runtime"].is_object()) { error = "初始化清单运行配置类型无效"; return false; }
        const auto& runtime = j["runtime"];
        const std::set<std::string> runtimeKeys{"minMemory", "maxMemory", "memoryUnit", "inputEncoding", "outputEncoding"};
        for (auto it = runtime.begin(); it != runtime.end(); ++it) {
            if (!runtimeKeys.count(it.key())) { error = "初始化清单运行配置包含不支持的字段"; return false; }
            if (it.key() == "minMemory" || it.key() == "maxMemory") {
                if (!it->is_number_integer() || *it < 0 || *it > kCloudInitMaxMemoryMiB) {
                    error = "初始化清单内存大小无效"; return false;
                }
            } else if (!it->is_string() || it->get<std::string>().empty()) {
                error = "初始化清单运行配置字段类型无效"; return false;
            }
        }
    }
    try {
        CloudInitPlan plan;
        plan.version = j["version"].get<int>();
        plan.captureComplete = plan.version == kCloudInitVersion ? j["captureComplete"].get<bool>() : true;
        plan.uploadMode = j["uploadMode"].get<std::string>();
        plan.serverType = j["serverType"].get<std::string>();
        plan.minecraftVersion = j["minecraftVersion"].get<std::string>();
        plan.coreVersion = j["coreVersion"].get<std::string>();
        plan.coreBuild = j["coreBuild"].get<std::string>();
        plan.coreFileName = j["coreFileName"].get<std::string>();
        plan.coreArtifactKind = ccgsl::jget(j, "coreArtifactKind", std::string("runtime-jar"));
        plan.sourceArtifactFileName = ccgsl::jget(j, "sourceArtifactFileName", std::string());
        plan.sourceArtifactSha256 = ccgsl::jget(j, "sourceArtifactSha256", std::string());
        plan.sourceArtifactBytes = ccgsl::jget(j, "sourceArtifactBytes", 0LL);
        plan.coreSha256 = j["coreSha256"].get<std::string>();
        plan.coreBytes = j["coreBytes"].get<long long>();
        plan.javaMajor = j["javaMajor"].get<int>();
        plan.javaVersion = ccgsl::jget(j, "javaVersion", std::string());
        plan.createdByVersion = ccgsl::jget(j, "createdByVersion", std::string());
        if (j.contains("runtime")) {
            const auto& runtime = j["runtime"];
            if (runtime.contains("minMemory")) plan.runtime.minMemory = runtime["minMemory"].get<int>();
            if (runtime.contains("maxMemory")) plan.runtime.maxMemory = runtime["maxMemory"].get<int>();
            plan.runtime.memoryUnit = ccgsl::jget(runtime, "memoryUnit", std::string());
            plan.runtime.inputEncoding = ccgsl::jget(runtime, "inputEncoding", std::string());
            plan.runtime.outputEncoding = ccgsl::jget(runtime, "outputEncoding", std::string());
        }
        if (j.contains("launch")) {
            plan.launch.kind = j["launch"]["kind"].get<std::string>();
            plan.launch.jvmOptions = j["launch"]["jvmOptions"].get<std::vector<std::string>>();
        }
        if (!validateCloudInitPlan(plan, error)) return false;
        plan.present = true;
        out = std::move(plan);
        return true;
    } catch (...) { error = "初始化清单数值无效"; return false; }
}

inline int cloudInitJavaMajorForMinecraft(const std::string& mc)
{
    std::smatch m;
    static const std::regex ver(R"(^(\d+)\.(\d+)(?:\.(\d+))?$)");
    if (!std::regex_match(mc, m, ver)) return 0;
    try {
        const int major = std::stoi(m[1].str());
        const int minor = std::stoi(m[2].str());
        const int patch = m[3].matched ? std::stoi(m[3].str()) : 0;
        if (major >= 26) return 25;
        if (major != 1) return 0;
        if (minor >= 21 || (minor == 20 && patch >= 5)) return 21;
        if (minor >= 18) return 17;
        if (minor == 17) return 16;
        return 8;
    } catch (...) { return 0; }
}

// A current, successfully probed Java version is a user choice, not a minimum.
// Saved recipes are only a fallback when that current version is unavailable.
inline int selectCloudInitJavaMajor(int currentProbedMajor, int savedMajor, int inferredMajor)
{
    const auto usable = [](int major) { return major > 0 && major <= 99; };
    if (usable(currentProbedMajor)) return currentProbedMajor;
    if (usable(savedMajor)) return savedMajor;
    return usable(inferredMajor) ? inferredMajor : 0;
}

struct CloudInitMavenIdentity {
    bool present = false;
    bool rejected = false;
    std::string serverType;
    std::string minecraftVersion;
    std::string coreVersion;
};

// Only the loader's exact, portable Maven arg-file path is an identity fact.
// Arbitrary JVM flags and paths are never copied into the reconstruction recipe.
inline CloudInitMavenIdentity cloudInitMavenIdentity(const nlohmann::json& args)
{
    CloudInitMavenIdentity out;
    if (!args.is_array()) return out;
    static const std::regex forge(
        R"(^@libraries/net/(minecraftforge|neoforged)/forge/(1\.[0-9]+(?:\.[0-9]+)?|2[6-9]\.[0-9]+(?:\.[0-9]+)?)-([0-9]+(?:\.[0-9]+){1,3}(?:-beta)?)/win_args\.txt$)",
        std::regex::icase);
    static const std::regex neo(
        R"(^@libraries/net/neoforged/neoforge/([0-9]+(?:\.[0-9]+){1,3}(?:-beta)?)/win_args\.txt$)",
        std::regex::icase);
    for (const auto& item : args) {
        if (!item.is_string()) continue;
        const std::string text = item.get<std::string>();
        if (text.empty() || text.front() != '@') continue;
        std::string low = text;
        std::transform(low.begin(), low.end(), low.begin(),
                       [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        if (low.find("minecraftforge") == std::string::npos
            && low.find("neoforged") == std::string::npos) continue;
        CloudInitMavenIdentity found;
        std::smatch m;
        if (std::regex_match(text, m, forge)) {
            found.present = true;
            found.serverType = m[1].str();
            std::transform(found.serverType.begin(), found.serverType.end(), found.serverType.begin(),
                           [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
            found.serverType = found.serverType == "minecraftforge" ? "forge" : "neoforge";
            found.minecraftVersion = m[2].str();
            found.coreVersion = m[3].str();
        } else if (std::regex_match(text, m, neo)) {
            found.present = true;
            found.serverType = "neoforge";
            found.coreVersion = m[1].str();
            // Neo's loader numbering alone is not proof of its MC version.
        } else { out.rejected = true; continue; }
        if (out.present && (out.serverType != found.serverType
            || out.minecraftVersion != found.minecraftVersion || out.coreVersion != found.coreVersion)) {
            out.rejected = true;
            continue;
        }
        const bool rejected = out.rejected;
        out = std::move(found);
        out.rejected = rejected;
    }
    return out;
}

inline void captureCloudInitLaunch(const nlohmann::json& cfg, CloudInitPlan& plan)
{
    plan.launch.kind = cloudInitLaunchKind(plan.serverType);
    plan.launch.jvmOptions.clear();
    if (!cfg.is_object() || !cfg.contains("jvm_arg")) return;
    if (!cfg["jvm_arg"].is_array()) { plan.captureComplete = false; return; }
    bool coreAfterJar = false;
    for (const auto& item : cfg["jvm_arg"]) {
        if (!item.is_string()) { plan.captureComplete = false; continue; }
        const auto value = item.get<std::string>();
        const auto maven = cloudInitMavenIdentity(nlohmann::json::array({value}));
        if (coreAfterJar) {
            coreAfterJar = false;
            if (value != plan.coreFileName) plan.captureComplete = false;
        } else if (value == "-jar" && cloudInitLaunchKind(plan.serverType) == "forge-args") {
            coreAfterJar = true;
        } else if (value.rfind("-Xms", 0) == 0 || value.rfind("-Xmx", 0) == 0) {
            static const std::regex memory(R"(^-Xm([sx])([0-9]{1,7})([mMgG])$)");
            std::smatch match;
            if (!std::regex_match(value, match, memory)) { plan.captureComplete = false; continue; }
            const std::string optionUnit = cloudInitFoldAscii(match[3].str()) == "g" ? "G" : "M";
            long long amount = std::stoll(match[2].str());
            const long long mib = optionUnit == "G" ? amount * 1024 : amount;
            if (mib <= 0 || mib > kCloudInitMaxMemoryMiB) { plan.captureComplete = false; continue; }
            if (plan.runtime.memoryUnit.empty()) plan.runtime.memoryUnit = optionUnit;
            if (plan.runtime.memoryUnit != optionUnit) {
                if (plan.runtime.memoryUnit == "G") {
                    if (plan.runtime.minMemory) *plan.runtime.minMemory *= 1024;
                    if (plan.runtime.maxMemory) *plan.runtime.maxMemory *= 1024;
                }
                plan.runtime.memoryUnit = "M";
                amount = mib;
            }
            if (match[1].str() == "s") plan.runtime.minMemory = static_cast<int>(amount);
            else plan.runtime.maxMemory = static_cast<int>(amount);
        } else if (cloudInitSafeJvmOption(value)) {
            if (plan.launch.jvmOptions.size() < 64) plan.launch.jvmOptions.push_back(value);
            else plan.captureComplete = false;
        } else if (!value.empty() && value.front() == '@' && maven.present && !maven.rejected
                   && maven.serverType == cloudInitFoldAscii(plan.serverType)) {
            // Exact loader identity was checked by deriveCloudInitPlan. Its
            // local path is deliberately not serialized as an executable input.
        } else if (!value.empty()) plan.captureComplete = false;
    }
    if (coreAfterJar) plan.captureComplete = false;
    if (plan.runtime.minMemory && plan.runtime.maxMemory
        && *plan.runtime.minMemory > *plan.runtime.maxMemory) {
        plan.captureComplete = false;
        // Invalid launch memory blocks Smart, while Full/Custom can still save
        // data with an omitted unusable preference instead of losing the backup.
        plan.runtime.minMemory.reset(); plan.runtime.maxMemory.reset();
    }
}

// Read only whitelisted reconstruction facts; never copy the original config wholesale.
inline CloudInitPlan deriveCloudInitPlan(const nlohmann::json& cfg,
                                         const nlohmann::json& downloadRecord,
                                         const std::string& mode)
{
    CloudInitPlan p;
    p.present = true;
    p.uploadMode = mode;
    const auto extra = cfg.is_object() && cfg.contains("extra_data") && cfg["extra_data"].is_object()
        ? cfg["extra_data"] : nlohmann::json::object();
    const auto take = [](const nlohmann::json& j, const char* key) {
        std::string s = ccgsl::jget(j, key, std::string());
        if (s.empty() && j.is_object() && j.contains(key) && j[key].is_number_integer())
            s = j[key].dump();
        const bool isBuild = std::string(key) == "build" || std::string(key) == "core_build";
        return (isBuild ? cloudInitSafeBuild(s) : cloudInitSafeToken(s)) ? s : std::string();
    };
    p.coreFileName = ccgsl::jget(cfg, "core_file_name", std::string());
    if (!cloudInitSafeFileName(p.coreFileName)) p.coreFileName.clear();
    p.serverType = take(cfg, "server_type");
    if (p.serverType.empty()) p.serverType = take(extra, "loader");
    p.minecraftVersion = take(extra, "mc_version");
    p.coreVersion = take(extra, "loader_version");
    if (p.coreVersion.empty()) p.coreVersion = take(extra, "core_version");
    p.coreBuild = take(extra, "build");
    if (p.coreBuild.empty()) p.coreBuild = take(extra, "core_build");
    if (downloadRecord.is_object()) {
        const auto core = take(downloadRecord, "core_type");
        const auto mc = take(downloadRecord, "mc_version");
        const auto build = take(downloadRecord, "build");
        if (!core.empty()) p.serverType = core;
        if (!mc.empty()) p.minecraftVersion = mc;
        if (!build.empty()) p.coreBuild = build;
    }
    std::string lower = p.coreFileName;
    std::transform(lower.begin(), lower.end(), lower.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    // Exact product grammars precede contained loader words (Arclight's
    // neoforge/forge variant is not the server product). Do not generally URL
    // decode filenames; only Mohist's observed numeric %23 build marker.
    std::smatch product;
    static const std::regex mohistName(R"(^mohist-(1\.[0-9]+(?:\.[0-9]+)?|2[6-9]\.[0-9]+(?:\.[0-9]+)?)-(%23|#)([0-9]{1,12})\.jar$)", std::regex::icase);
    static const std::regex arclightName(R"(^arclight-(forge|neoforge|fabric)-(1\.[0-9]+(?:\.[0-9]+)?|2[6-9]\.[0-9]+(?:\.[0-9]+)?)-([0-9]+(?:\.[0-9]+){1,3}(?:-[A-Za-z0-9][A-Za-z0-9._+-]{0,95})?)\.jar$)", std::regex::icase);
    const auto productFacts = [&](const std::string& type, const std::string& mc, const std::string& build) {
        p.serverType = type;
        if (p.minecraftVersion.empty()) p.minecraftVersion = mc;
        else if (p.minecraftVersion != mc) p.captureComplete = false;
        if (p.coreBuild.empty()) p.coreBuild = build;
        else if (p.coreBuild != build) p.captureComplete = false;
    };
    if (std::regex_match(p.coreFileName, product, mohistName))
        productFacts("mohist", product[1].str(), "#" + product[3].str());
    else if (std::regex_match(p.coreFileName, product, arclightName))
        productFacts("arclight", product[2].str(), product[3].str() + "-" + cloudInitFoldAscii(product[1].str()));
    if (p.serverType.empty()) {
        for (const char* type : {"neoforge", "forge", "fabric", "quilt", "purpur", "folia", "paper",
                                 "spigot", "vanilla", "velocity", "bungeecord"}) {
            if (lower.find(type) != std::string::npos) { p.serverType = type; break; }
        }
    }
    if (p.minecraftVersion.empty()) {
        std::smatch m;
        static const std::regex mc(R"((?:^|[^0-9])(1\.[0-9]+(?:\.[0-9]+)?|2[6-9]\.[0-9]+(?:\.[0-9]+)?)(?:[^0-9]|$))");
        if (std::regex_search(lower, m, mc)) p.minecraftVersion = m[1].str();
    }
    if (p.coreBuild.empty() && !p.minecraftVersion.empty()) {
        std::smatch m;
        static const std::regex numbered(R"(^(?:paper|purpur|folia|leaves|leaf)-([0-9.]+)-([0-9]+)\.jar$)");
        if (std::regex_match(lower, m, numbered) && m[1].str() == p.minecraftVersion)
            p.coreBuild = m[2].str();
    }
    if (p.coreVersion.empty() && p.serverType == "forge") {
        std::smatch m;
        static const std::regex forge(R"(^forge-([0-9.]+)-([0-9.]+)(?:-installer)?\.jar$)");
        if (std::regex_match(lower, m, forge) && m[1].str() == p.minecraftVersion)
            p.coreVersion = m[2].str();
    }
    if (p.coreVersion.empty() && (p.serverType == "fabric" || p.serverType == "quilt")) {
        std::smatch m;
        static const std::regex loader(R"(loader[.-]([0-9]+\.[0-9]+(?:\.[0-9]+)?))");
        if (std::regex_search(lower, m, loader)) p.coreVersion = m[1].str();
    }
    if (p.coreBuild.empty() && !p.coreVersion.empty()) p.coreBuild = p.coreVersion;
    if (p.coreVersion.empty() && (p.serverType == "forge" || p.serverType == "neoforge"
                                  || p.serverType == "fabric" || p.serverType == "quilt"))
        if (cloudInitSafeToken(p.coreBuild)) p.coreVersion = p.coreBuild;
    for (std::string* version : { &p.minecraftVersion, &p.coreVersion, &p.coreBuild }) {
        std::string lowerVersion = *version;
        std::transform(lowerVersion.begin(), lowerVersion.end(), lowerVersion.begin(),
                       [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        if (lowerVersion == "latest" || lowerVersion == "recommended" || lowerVersion == "stable"
            || lowerVersion == "current") version->clear();
    }
    std::transform(p.serverType.begin(), p.serverType.end(), p.serverType.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    if ((p.serverType == "forge" || p.serverType == "neoforge")
        && lower.find("installer") != std::string::npos) p.coreArtifactKind = "installer";
    if ((p.serverType == "fabric" || p.serverType == "quilt")
        && (lower.find("launch") != std::string::npos)) p.coreArtifactKind = "generated-launcher";
    const CloudInitMavenIdentity maven = cloudInitMavenIdentity(
        cfg.is_object() && cfg.contains("jvm_arg") ? cfg["jvm_arg"] : nlohmann::json::array());
    bool conflictingIdentity = maven.rejected;
    if (maven.present) {
        const auto loaderIdentity = [](std::string value, const std::string& mc) {
            const std::string prefix = mc + "-";
            if (!mc.empty() && value.rfind(prefix, 0) == 0) value.erase(0, prefix.size());
            return value;
        };
        conflictingIdentity = conflictingIdentity
            || (!p.serverType.empty() && p.serverType != maven.serverType)
            || (!maven.minecraftVersion.empty() && !p.minecraftVersion.empty()
                && p.minecraftVersion != maven.minecraftVersion)
            || (!p.coreVersion.empty()
                && loaderIdentity(p.coreVersion, p.minecraftVersion) != maven.coreVersion)
            || (!p.coreBuild.empty()
                && loaderIdentity(p.coreBuild, p.minecraftVersion) != maven.coreVersion);
        if (!conflictingIdentity) {
            p.serverType = maven.serverType;
            if (p.minecraftVersion.empty()) p.minecraftVersion = maven.minecraftVersion;
            p.coreVersion = maven.coreVersion;
            if (p.coreBuild.empty()) p.coreBuild = maven.coreVersion;
            p.coreArtifactKind = "preinstalled";
        }
    }
    if (conflictingIdentity) {
        // Keep the data backup possible, but never guess an automatic environment
        // from conflicting/unsafe arg files. The unknown type remains blocked
        // even if a later safe version.json supplies some version facts.
        p.serverType = "unknown";
        p.minecraftVersion.clear(); p.coreVersion.clear(); p.coreBuild.clear();
        p.coreArtifactKind = "preinstalled";
    }
    if (!cloudInitSafeToken(p.serverType, 48)) p.serverType.clear();
    p.javaMajor = cloudInitJavaMajorForMinecraft(p.minecraftVersion);
    p.runtime = deriveCloudInitRuntimeSummary(cfg);
    captureCloudInitLaunch(cfg, p);
    return p;
}


// Old download records are useful only when tied to the configured jar's
// actual digest. Renaming a jar is harmless; reusing its filename is not proof.
inline nlohmann::json cloudInitDownloadRecordForDigest(const nlohmann::json& entries,
                                                       const std::string& actualDigest)
{
    nlohmann::json record = nlohmann::json::object();
    if (actualDigest.size() != 32 || !entries.is_array()) return record;
    for (const auto& entry : entries) {
        if (cloudInitFoldAscii(ccgsl::jget(entry, "md5", std::string())) != cloudInitFoldAscii(actualDigest)) continue;
        if (record.empty()) record = entry;
        else for (const char* key : {"core_type", "mc_version", "build"}) {
            const auto normalized = [&](const nlohmann::json& value) {
                if (value.is_object() && value.contains(key)) {
                    if (value[key].is_string()) return value[key].get<std::string>();
                    if (value[key].is_number_integer()) return value[key].dump();
                }
                return std::string();
            };
            if (normalized(record) != normalized(entry)) return nlohmann::json::object();
        }
    }
    return record;
}

// Read bounded, inert metadata from the configured jar. Only recognized exact
// version shapes are exported; prose, URLs and arbitrary attributes are ignored.
inline void enrichCloudInitJarMetadata(CloudInitPlan& plan,
                                       const nlohmann::json& versionJson,
                                       const nlohmann::json& installerJson,
                                       const std::string& manifest,
                                       const std::string& fabricProperties)
{
    if (plan.serverType == "unknown") return; // Do not heal conflicting identities.
    const auto assign = [&](std::string& field, const std::string& value) {
        if (value.empty()) return;
        if (field.empty()) field = value;
        else if (field != value) plan.captureComplete = false;
    };
    const auto minecraft = [&](const std::string& value) {
        if (cloudInitSafeToken(value) && cloudInitJavaMajorForMinecraft(value) > 0)
            assign(plan.minecraftVersion, value);
    };
    for (const auto& metadata : {versionJson, installerJson}) {
        if (!metadata.is_object()) continue;
        for (const char* key : {"minecraft", "inheritsFrom", "minecraftVersion"})
            minecraft(ccgsl::jget(metadata, key, std::string()));
        for (const char* key : {"id", "version"}) {
            const auto value = ccgsl::jget(metadata, key, std::string());
            minecraft(value);
            std::smatch match;
            static const std::regex forge(R"(^(1\.[0-9]+(?:\.[0-9]+)?)-forge-([0-9]+(?:\.[0-9]+){1,3})$)");
            static const std::regex fabric(R"(^fabric-loader-([0-9]+(?:\.[0-9]+){1,3})-(1\.[0-9]+(?:\.[0-9]+)?)$)");
            if (std::regex_match(value, match, forge)) {
                assign(plan.serverType, "forge"); minecraft(match[1].str());
                assign(plan.coreVersion, match[2].str());
            } else if (std::regex_match(value, match, fabric)) {
                assign(plan.serverType, "fabric"); minecraft(match[2].str());
                assign(plan.coreVersion, match[1].str());
            }
        }
    }
    const auto fields = [](const std::string& text, char separator) {
        std::vector<std::pair<std::string,std::string>> values;
        if (text.size() > 256 * 1024) return values;
        std::size_t start = 0;
        while (start < text.size()) {
            const auto end = text.find('\n', start);
            auto line = text.substr(start, end == std::string::npos ? end : end - start);
            if (!line.empty() && line.back() == '\r') line.pop_back();
            const auto sep = line.find(separator);
            if (sep != std::string::npos && sep < 80 && line.size() <= 1024) {
                auto value = line.substr(sep + 1);
                while (!value.empty() && value.front() == ' ') value.erase(0,1);
                values.emplace_back(cloudInitFoldAscii(line.substr(0,sep)), value);
            }
            if (end == std::string::npos) break;
            start = end + 1;
        }
        return values;
    };
    const auto manifestFields = fields(manifest, ':');
    for (const auto& field : manifestFields) if (field.first == "main-class") {
        if (field.second == "com.mohistmc.MohistMCStart") assign(plan.serverType, "mohist");
        if (field.second == "io.izzel.arclight.server.Launcher") assign(plan.serverType, "arclight");
    }
    for (const auto& field : manifestFields) {
        const auto& key = field.first; const auto& value = field.second;
        if (key == "specification-version" && plan.serverType == "mohist") minecraft(value);
        if (key == "main-class") {
            if (value == "net.minecraft.server.Main" || value == "net.minecraft.bundler.Main")
                assign(plan.serverType, "vanilla");
            else if (value == "net.fabricmc.loader.impl.launch.server.FabricServerLauncher"
                     || value == "net.fabricmc.loader.launch.server.FabricServerLauncher") {
                assign(plan.serverType, "fabric");
                plan.coreArtifactKind = "generated-launcher";
            }
            else if (value == "io.papermc.paperclip.Main" || value == "io.papermc.paperclip.Paperclip") {
                if (plan.serverType.empty()) plan.serverType = "paper";
            }
        }
        if (key == "minecraft-version" || key == "fabric-game-version") minecraft(value);
        if ((key == "fabric-loader-version") && cloudInitSafeToken(value) && !value.empty()) {
            assign(plan.serverType, "fabric"); assign(plan.coreVersion, value);
        }
        if (key != "implementation-version") continue;
        std::smatch match;
        static const std::regex git(R"(^git-(Paper|Purpur|Folia|Leaves|Pufferfish)-([0-9]{1,10})(?: .*)?$)", std::regex::icase);
        static const std::regex mcInText(R"(\(MC: (1\.[0-9]+(?:\.[0-9]+)?)\))");
        static const std::regex paper(R"(^(1\.[0-9]+(?:\.[0-9]+)?)-([0-9]{1,10})(?:-[A-Za-z0-9.]+)*$)");
        if (std::regex_match(value, match, git)) {
            assign(plan.serverType, cloudInitFoldAscii(match[1].str()));
            assign(plan.coreBuild, match[2].str());
            if (std::regex_search(value, match, mcInText)) minecraft(match[1].str());
        } else if ((plan.serverType == "paper" || plan.serverType == "purpur" || plan.serverType == "folia"
                    || plan.serverType == "leaves" || plan.serverType == "pufferfish")
                   && std::regex_match(value, match, paper)) {
            minecraft(match[1].str()); assign(plan.coreBuild, match[2].str());
        } else if (plan.serverType == "vanilla") minecraft(value);
    }
    for (const auto& field : fields(fabricProperties, '=')) {
        if (field.first == "game-version" || field.first == "minecraft-version") minecraft(field.second);
        // Same key as inspectFabricInstaller()/parseProperties(), while keeping
        // the old supported alias. Conflicting aliases remain incomplete.
        if ((field.first == "fabric-loader-version" || field.first == "loader-version")
            && cloudInitSafeToken(field.second) && !field.second.empty()) {
            assign(plan.serverType, "fabric"); assign(plan.coreVersion, field.second);
        }
    }
    if (plan.coreBuild.empty() && !plan.coreVersion.empty()) plan.coreBuild = plan.coreVersion;
    plan.launch.kind = cloudInitLaunchKind(plan.serverType);
}

} } // namespace ccgsl::cloud
