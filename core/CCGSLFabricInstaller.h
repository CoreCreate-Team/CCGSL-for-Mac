/*
 * CCGSL - CoreCreateGameServerLauncher
 * Fabric server installer. Runs the official Fabric installer jar:
 *   java -jar <installer> server
 * with the working directory set to the server dir, which produces a real
 * Fabric server (libraries + .fabric + versions). The installer jar is then
 * copied into the server dir as the launch core: the server is started via
 *   java -jar fabric-installer.jar server nogui
 * (the jar contains Fabric's ServerLauncher).
 */
#pragma once

#include <functional>
#include <string>

namespace ccgsl {

struct FabricInstallerInfo {
    std::string mcVersion;
    std::string loaderVersion;
};

// True when the zip contains install.properties with a non-empty game-version.
bool isPossibleFabricInstaller(const std::string& zipPath);

// Extracts the installer metadata; returns false when not a Fabric installer.
bool inspectFabricInstaller(const std::string& zipPath, FabricInstallerInfo& info);

// Runs the Fabric installer into serverDir; returns the launch jar file name
// ("fabric-installer.jar"), empty on failure (error filled). logCb receives
// installer output lines (worker thread) for progress display.
// Must be called from a background thread (blocks on the installer process).
std::string installFabricServer(const std::string& zipPath, const std::string& serverDir,
                                const std::string& javaPath,
                                const std::function<void(const std::string&)>& logCb,
                                std::string& error);

} // namespace ccgsl
