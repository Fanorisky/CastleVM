#pragma once
#include "rook/runtime.hpp"
#include <atomic>
#include <mutex>

namespace rook::detail {
CvValue threadBuiltin(CvContext*, CvBuiltin, const CvValue*);
// Forget channels and workers whose handles are unmarked, after GC tracing.
void releaseThreads(CvContext*);
// Stop and join every worker this context started.
void stopThreads(CvContext&);
// Wait up to one millisecond for I/O, or less when a worker or channel changes.
void waitForEvent(CvContext&);
void sleepFor(CvContext&, int64_t milliseconds);
[[noreturn]] void throwStopped();
inline void checkStopped(const CvContext& ctx) {
    if (ctx.stopping && ctx.stopping->load(std::memory_order_relaxed)) [[unlikely]]
        throwStopped();
}
// A child process must not inherit the pipes another thread is setting up.
std::mutex& processLaunch();
} // namespace rook::detail
