#pragma once

// The clock seam (D25, R26). Internal: `lootlocker::core::` is not on an adopter's include
// path (D18).
//
// The executor needs time for two things: back-off delays and request timeouts. Both are
// behaviour a test has to observe, and observing them against a wall clock means sleeping,
// which makes a suite slow and flaky. So time is read through this interface and a test
// advances a fake instead.
//
// This is deliberately NOT a `Config` seam. The four public seams exist because an adopter
// has to dock to their own ecosystem (challenge #5); nobody has asked to supply time, and
// `steady_clock` is monotonic on every platform we target. A seam with no consumer is a
// seam nobody maintains (D18). If a host with a fixed-timestep loop ever needs to drive
// time, that is a decision to take then.

#include <chrono>
#include <cstdint>

namespace lootlocker {
namespace core {

class Clock {
public:
    virtual ~Clock() = default;

    // Monotonic milliseconds. Never wall-clock: a system clock adjustment must not make a
    // back-off fire early or a timeout fire late.
    virtual std::int64_t NowMs() = 0;

    // Wall-clock seconds since the Unix epoch, in UTC.
    //
    // **A second method rather than reusing `NowMs()`**, because the two answer different
    // questions and only one of them may be monotonic. Back-off and timeouts need a clock
    // that cannot jump; session validity needs a clock that agrees with the server's, and
    // the server's `Date` header is wall-clock UTC. Using `NowMs()` for the second would
    // compare a monotonic count against a wall-clock timestamp, which is meaningless.
    //
    // **UTC, not local time.** The backend is in UTC, so `last_active_at` is UTC epoch
    // seconds; comparing it against a local-time value would be off by the machine's offset.
    // A machine whose clock is wrong still gets a wrong answer, which is why
    // `IsSessionTrustworthy` treats a `now` before `last_active_at` as untrustworthy rather
    // than trusting a value that cannot be right.
    virtual std::int64_t NowUtcSeconds() = 0;
};

class SteadyClock : public Clock {
public:
    std::int64_t NowMs() override
    {
        return std::chrono::duration_cast<std::chrono::milliseconds>(
                   std::chrono::steady_clock::now().time_since_epoch())
            .count();
    }

    std::int64_t NowUtcSeconds() override
    {
        return std::chrono::duration_cast<std::chrono::seconds>(
                   std::chrono::system_clock::now().time_since_epoch())
            .count();
    }
};

} // namespace core
} // namespace lootlocker
