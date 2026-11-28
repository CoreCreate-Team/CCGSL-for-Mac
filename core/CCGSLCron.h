/*
 * CCGSL - CoreCreateGameServerLauncher
 * 5-field cron subset (minute hour day-of-month month day-of-week with
 * `* , - /` steps).
 */
#pragma once

#include <chrono>
#include <string>

namespace ccgsl {

class CCGSLCron
{
public:
    static bool validate(const std::string& expr, std::string* error);

    // Standard cron semantics: when both day-of-month and day-of-week are
    // restricted, a match on either fires.
    static bool matches(const std::string& expr, const std::tm& time);

    // Next match strictly after `base`, scanned minute by minute (4y limit).
    // Returns {} when there is no match.
    static std::chrono::system_clock::time_point nextRun(const std::string& expr,
                                                         const std::chrono::system_clock::time_point& base);
};

} // namespace ccgsl
