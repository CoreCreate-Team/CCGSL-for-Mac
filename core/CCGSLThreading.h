/*
 * CCGSL - CoreCreateGameServerLauncher
 * Detached-thread guard: fire-and-forget worker bodies must never let an
 * exception escape (an uncaught throw in a detached std::thread calls
 * std::terminate and kills the whole app). runDetached wraps the body,
 * logs every failure and keeps the process alive.
 */
#pragma once

#include "CCGSLLogger.h"

#include <exception>
#include <string>
#include <thread>
#include <utility>

namespace ccgsl {

template <typename Fn>
void runDetached(Fn fn)
{
    std::thread([fn = std::move(fn)]() {
        try {
            fn();
        } catch (const std::exception& e) {
            CCGSLLogger::instance().error("detached worker exception: " + std::string(e.what()));
        } catch (...) {
            CCGSLLogger::instance().error("detached worker unknown exception");
        }
    }).detach();
}

} // namespace ccgsl
