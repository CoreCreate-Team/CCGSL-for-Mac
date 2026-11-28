/*
 * CCGSL - CoreCreateGameServerLauncher
 * Windows startup (HKCU Run key).
 */
#pragma once

#include <string>

namespace ccgsl {

class CCGSLStartupController
{
public:
    static bool isStartOnStartupEnabled();
    // Returns error text; empty = success.
    static std::string setStartOnStartup(bool enabled);
    static std::string buildLaunchCommand();
};

} // namespace ccgsl
