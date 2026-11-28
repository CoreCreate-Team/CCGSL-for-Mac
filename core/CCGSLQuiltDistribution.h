#pragma once

#include "nlohmann/json.hpp"

#include <functional>
#include <string>

namespace ccgsl {

struct QuiltDistributionInfo {
    bool candidate = false;
    bool recognized = false;
    std::string minecraftVersion;
    std::string loaderVersion;
};

struct PreparedQuiltDistribution {
    std::string error;
    std::string directory;
    std::string stagingRoot;
    int requiredJavaMajor = 0;
    QuiltDistributionInfo identity;
    nlohmann::json serverExtraData = nlohmann::json::object();
};

QuiltDistributionInfo inspectQuiltDistribution(const std::string& zipPath);
PreparedQuiltDistribution prepareQuiltDistribution(const std::string& zipPath,
    const std::string& downloadsDirectory, const std::function<bool()>& cancelled = {});

} // namespace ccgsl
