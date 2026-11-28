/*
 * CCGSL - CoreCreateGameServerLauncher
 * Source RCON client. Binary packet protocol, auth + command, Palworld command case
 * normalization, PalWorldSettings.ini RCON parsing/auto-enable.
 */
#pragma once

#include <functional>
#include <string>
#include <vector>

namespace ccgsl {

class CCGSLRconClient
{
public:
    static CCGSLRconClient& instance();

    // Async send (background thread, 30x1s retry); result via callbacks.
    void sendCommand(const std::string& host, int port, const std::string& password,
                     const std::string& command);

    // Blocking send; empty body + non-empty error on failure.
    static std::string sendSync(const std::string& host, int port, const std::string& password,
                                const std::string& command, std::string* error);

    static std::string normalizeRconCommand(const std::string& command);

    // Returns {host, port, password} when RCON is enabled in the ini text; {} otherwise.
    static std::vector<std::string> parsePalworldRcon(const std::string& iniText, const std::string& host,
                                                      int defaultPort);

    // Ensures RCON is enabled in <workingDir>/<configFile>; returns {host, port, password}.
    static std::vector<std::string> ensurePalworldRcon(const std::string& workingDir,
                                                       const std::string& configFile,
                                                       const std::string& host, int defaultPort);

    using ResultCallback = std::function<void(const std::string& command, const std::string& body)>;
    using ErrorCallback = std::function<void(const std::string& command, const std::string& error)>;
    void setResultCallback(ResultCallback cb) { m_resultCb = std::move(cb); }
    void setErrorCallback(ErrorCallback cb) { m_errorCb = std::move(cb); }

private:
    CCGSLRconClient() = default;

    ResultCallback m_resultCb;
    ErrorCallback m_errorCb;
};

} // namespace ccgsl
