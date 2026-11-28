/*
 * CCGSL - CoreCreateGameServerLauncher
 * Type-safe JSON accessors. nlohmann's value(key, default) throws
 * type_error.302 when the stored value's type differs from the default's
 * type; real-world config files (imports, hand edits, older versions)
 * frequently contain such mismatches. These helpers never throw and make
 * every config read total.
 */
#pragma once

#include "nlohmann/json.hpp"

#include <string>
#include <type_traits>

namespace ccgsl {

using json = nlohmann::json;

inline std::string jget(const json& obj, const char* key, const std::string& def)
{
    if (!obj.is_object() || !obj.contains(key)) {
        return def;
    }
    const auto& v = obj[key];
    if (v.is_string()) {
        return v.get<std::string>();
    }
    if (v.is_number()) {
        return v.dump();
    }
    return def;
}

inline int jget(const json& obj, const char* key, int def)
{
    if (!obj.is_object() || !obj.contains(key)) {
        return def;
    }
    const auto& v = obj[key];
    if (v.is_number_integer()) {
        return v.get<int>();
    }
    if (v.is_number_unsigned()) {
        const auto u = v.get<uint64_t>();
        return u > static_cast<uint64_t>(INT32_MAX) ? def : static_cast<int>(u);
    }
    if (v.is_string()) {
        try {
            return std::stoi(v.get<std::string>());
        } catch (...) {
            return def;
        }
    }
    return def;
}

inline long long jget(const json& obj, const char* key, long long def)
{
    if (!obj.is_object() || !obj.contains(key)) {
        return def;
    }
    const auto& v = obj[key];
    if (v.is_number_integer()) {
        return v.get<long long>();
    }
    if (v.is_number_unsigned()) {
        const auto u = v.get<uint64_t>();
        return u > static_cast<uint64_t>(INT64_MAX) ? def : static_cast<long long>(u);
    }
    if (v.is_string()) {
        try {
            return std::stoll(v.get<std::string>());
        } catch (...) {
            return def;
        }
    }
    return def;
}

inline double jget(const json& obj, const char* key, double def)
{
    if (!obj.is_object() || !obj.contains(key)) {
        return def;
    }
    const auto& v = obj[key];
    if (v.is_number()) {
        return v.get<double>();
    }
    if (v.is_string()) {
        try {
            return std::stod(v.get<std::string>());
        } catch (...) {
            return def;
        }
    }
    return def;
}

inline json jget(const json& obj, const char* key, const json& def)
{
    if (!obj.is_object() || !obj.contains(key)) {
        return def;
    }
    return obj[key];
}

inline bool jget(const json& obj, const char* key, bool def)
{
    if (!obj.is_object() || !obj.contains(key)) {
        return def;
    }
    const auto& v = obj[key];
    if (v.is_boolean()) {
        return v.get<bool>();
    }
    if (v.is_string()) {
        const std::string s = v.get<std::string>();
        if (s == "true" || s == "1") {
            return true;
        }
        if (s == "false" || s == "0") {
            return false;
        }
    }
    if (v.is_number()) {
        return v.get<int>() != 0;
    }
    return def;
}

inline std::string jsonString(const json& obj, const std::string& key)
{
    if (!obj.is_object()) {
        return std::string();
    }
    auto it = obj.find(key);
    if (it == obj.end() || !it->is_string()) {
        return std::string();
    }
    return it->get<std::string>();
}

inline json jsonObject(const json& obj, const std::string& key)
{
    if (!obj.is_object()) {
        return json::object();
    }
    auto it = obj.find(key);
    if (it == obj.end() || !it->is_object()) {
        return json::object();
    }
    return *it;
}

inline json jsonArray(const json& obj, const std::string& key)
{
    if (!obj.is_object()) {
        return json::array();
    }
    auto it = obj.find(key);
    if (it == obj.end() || !it->is_array()) {
        return json::array();
    }
    return *it;
}

inline std::string jsonValueToString(const json& v)
{
    if (v.is_string()) {
        return v.get<std::string>();
    }
    if (v.is_null()) {
        return std::string();
    }
    return v.dump();
}

// 服务器配置输入 JSON 构造(单一实现):所有创建入口(新建/基岩/导入/
// 整合包/自测)共用同一键集合与默认值;新增键只改这一处。
inline json buildServerInputJson(
    const std::string& name, const std::string& javaPath,
    long long minMemory, long long maxMemory, const std::string& memoryUnit,
    const json& jvmArgs, const std::string& outputDecoding,
    const std::string& inputEncoding, const std::string& icon,
    const std::string& serverType, const std::string& coreFileName,
    const json& extraData)
{
    return json{
        {"name", name},
        {"java_path", javaPath},
        {"min_memory", minMemory},
        {"max_memory", maxMemory},
        {"memory_unit", memoryUnit},
        {"jvm_arg", jvmArgs},
        {"output_decoding", outputDecoding},
        {"input_encoding", inputEncoding},
        {"icon", icon},
        {"server_type", serverType},
        {"core_file_name", coreFileName},
        {"extra_data", extraData},
    };
}

} // namespace ccgsl
