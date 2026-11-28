/*
 * CCGSL - CoreCreateGameServerLauncher
 * Download entry registry.
 * CCGSL/Downloads/download_entries.json = { "<fileName>": { ...meta, "md5": hex } },
 * MD5 computed over the downloaded core file, thread-safe, flushed on change.
 */
#pragma once

#include <mutex>
#include <string>

#include "nlohmann/json.hpp"

namespace ccgsl {

class CCGSLDownloadEntries
{
public:
    static CCGSLDownloadEntries& instance();

    // Adds/updates the entry for Downloads/<fileName>: computes the file MD5,
    // stores extraData with "md5" appended, flushes to disk.
    void addCoreEntry(const std::string& fileName, nlohmann::json extraData);

    // True when the file exists and its recomputed MD5 equals originMd5.
    // With autoDelete, stale/missing entries are removed from the registry.
    bool checkCoreEntry(const std::string& fileName, const std::string& originMd5,
                        bool autoDelete = false);

    // All entries as a list, each with a "name" key added.
    nlohmann::json entriesList() const;

    // MD5 hex digest of a file (empty string on failure).
    std::string fileMd5Hex(const std::string& path);

private:
    CCGSLDownloadEntries() = default;

    nlohmann::json readLocked() const;
    void flushLocked(const nlohmann::json& entries) const;

    mutable std::mutex m_mutex;
};

} // namespace ccgsl
