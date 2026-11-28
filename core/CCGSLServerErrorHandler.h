/*
 * CCGSL - CoreCreateGameServerLauncher
 * Server error interpreter. Feeds output line by line and returns
 * incremental human explanations.
 */
#pragma once

#include <string>

namespace ccgsl {

class CCGSLServerErrorHandler
{
public:
    // Feed one output line; returns the incremental explanation ("" if none).
    std::string detect(const std::string& errMsg);

    const std::string& message() const { return m_msg; }
    void reset() { m_msg.clear(); m_lineCount = 0; }

private:
    std::string m_msg;
    int m_lineCount = 0;
};

} // namespace ccgsl
