#pragma once

#include <cstddef>
#include <string>
#include <string_view>

namespace ccgsl::java_artifact {

// This is a lower bound from the executable main class, not a promise that
// every dependency supports this Java. Never execute a JAR to inspect it.
inline std::string mainClassEntry(std::string_view manifest)
{
    if (manifest.empty() || manifest.size() > 64 * 1024) return {};
    std::string name, value, mainClass;
    bool seen = false;
    const auto finish = [&]() {
        std::string key = name;
        for (auto& c : key)
            if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
        if (key == "main-class") {
            if (seen) return false;
            seen = true;
            mainClass = value;
        }
        return true;
    };
    std::size_t at = 0;
    while (at < manifest.size()) {
        const auto end = manifest.find('\n', at);
        auto line = manifest.substr(at, end == std::string_view::npos
                                               ? manifest.size() - at : end - at);
        at = end == std::string_view::npos ? manifest.size() : end + 1;
        if (!line.empty() && line.back() == '\r') line.remove_suffix(1);
        if (line.empty()) { if (!finish()) return {}; name.clear(); break; }
        if (line.front() == ' ') {
            if (name.empty()) return {};
            value.append(line.data() + 1, line.size() - 1);
        } else {
            if (!finish()) return {};
            const auto colon = line.find(": ");
            if (colon == std::string_view::npos || colon == 0) return {};
            name.assign(line.data(), colon);
            value.assign(line.data() + colon + 2, line.size() - colon - 2);
        }
    }
    if (!name.empty() && !finish()) return {};
    if (!seen || mainClass.empty() || mainClass.size() > 512) return {};
    bool segmentStart = true;
    for (auto& c : mainClass) {
        const bool letter = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z')
                            || c == '_' || c == '$';
        if (c == '.') {
            if (segmentStart) return {};
            c = '/';
            segmentStart = true;
        } else {
            if (!letter && (segmentStart || c < '0' || c > '9')) return {};
            segmentStart = false;
        }
    }
    if (segmentStart) return {};
    return mainClass + ".class";
}

inline int classJavaMajor(std::string_view bytes)
{
    if (bytes.size() < 8 || bytes.size() > 1024 * 1024) return 0;
    const auto byte = [&](std::size_t n) {
        return static_cast<unsigned char>(bytes[n]);
    };
    if (byte(0) != 0xca || byte(1) != 0xfe || byte(2) != 0xba || byte(3) != 0xbe)
        return 0;
    const int major = byte(6) * 256 + byte(7);
    return major >= 45 && major <= 100 ? major - 44 : 0;
}

template <class BoundedEntryReader>
inline int requiredMajor(int minecraftMinimum, std::string_view manifest,
                         const BoundedEntryReader& readEntry)
{
    const auto entry = mainClassEntry(manifest);
    const int artifactMinimum = entry.empty() ? 0 : classJavaMajor(readEntry(entry));
    return artifactMinimum > minecraftMinimum ? artifactMinimum : minecraftMinimum;
}

} // namespace ccgsl::java_artifact
