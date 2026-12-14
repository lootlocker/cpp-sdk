// The rate limiter (T11a, D25).
//
// Driven by a fake clock, so every timing assertion is exact and nothing sleeps. The
// algorithm is ported from the Unreal and Unity SDKs, so the tests are written against the
// behaviour those implementations have, not against a re-derivation of it.

#include <lootlocker/config.h>

#include "clock.h"
#include "rate_limiter.h"
#include "test_harness.h"

#include <cstdint>

using namespace lootlocker;
using namespace lootlocker::core;

namespace {

class FakeClock : public Clock {
public:
    std::int64_t NowMs() override { return m_now; }
    std::int64_t NowUtcSeconds() override { return m_now_utc; }
    void Advance(std::int64_t ms) { m_now += ms; }
    void AdvanceSeconds(int seconds) { m_now += static_cast<std::int64_t>(seconds) * 1000; }

    // Wall-clock time is advanced separately, because the two clocks answer different
    // questions and a test that wants to move one must not move the other.
    void AdvanceUtcSeconds(std::int64_t seconds) { m_now_utc += seconds; }

private:
    std::int64_t m_now     = 1000000;   // non-zero, so "not set" is distinguishable
    std::int64_t m_now_utc = 1764849600;   // 2026-12-04T10:00:00Z
};

// The limiter is told deltas and never reads the clock, so a test drives it by ticking.
//
// `Acquire` is the old `TryAcquire` shape - tick, check, commit - which is what the executor
// does across an `Update()`. Keeping it here rather than in the limiter is deliberate: the
// limiter has no business deciding when time passes.
bool Acquire(RateLimiter& limiter, FakeClock& clock, std::int64_t delta_ms = 0)
{
    clock.Advance(delta_ms);
    limiter.Tick(delta_ms);
    if (!limiter.CanAcquire()) {
        return false;
    }
    limiter.Commit();
    return true;
}

void Advance(RateLimiter& limiter, FakeClock& clock, int seconds)
{
    const std::int64_t delta_ms = static_cast<std::int64_t>(seconds) * 1000;
    clock.Advance(delta_ms);
    limiter.Tick(delta_ms);
}

RateLimitConfig Defaults()
{
    RateLimitConfig config;
    config.enabled = true;
    config.tripwire_window_seconds = 60;
    config.max_requests_per_tripwire = 280;
    config.seconds_per_bucket = 5;
    config.moving_average_fraction = 0.8;
    config.moving_average_time_frames = 3;
    return config;
}

// The derived values the defaults must produce, asserted once so a change to the derivation
// is visible rather than silently shifting every threshold.
void TestDerivedConstants()
{
    const RateLimitConfig config = Defaults();

    // 280 * 0.8 * 5 / 60 = 18.67, floored to 18.
    CHECK_EQ_INT(config.PerBucketLimit(), 18);
}

// --- The tripwire ----------------------------------------------------------------------

void TestBurstTripsTheTripwire()
{
    FakeClock clock;
    RateLimiter limiter(Defaults(), clock);

    // 280 requests in one bucket is allowed: the cap is "more than 280".
    int allowed = 0;
    for (int i = 0; i < 280; ++i) {
        if (Acquire(limiter, clock)) {
            ++allowed;
        }
    }
    CHECK_EQ_INT(allowed, 280);

    // `IsLimited()` reports whether the *next* request would be refused, so it is already
    // true here - the 281st is the one that trips.
    CHECK(limiter.IsLimited());

    // The 281st is refused.
    CHECK(!Acquire(limiter, clock));
    CHECK(limiter.IsLimited());
    CHECK_EQ_INT(limiter.TripwireCount(), 280);
}

void TestTripwireClearsWhenTheWindowSlides()
{
    FakeClock clock;
    RateLimiter limiter(Defaults(), clock);

    for (int i = 0; i < 280; ++i) {
        CHECK(Acquire(limiter, clock));
    }
    CHECK(!Acquire(limiter, clock));
    CHECK(limiter.IsLimited());

    // The tripwire window is 60 s, but the limiter does not clear when the tripwire window
    // slides - it clears when every counted request has aged out of the *moving-average*
    // window, which is 36 buckets of 5 s = 180 s. That is the reference behaviour in both
    // the Unreal and Unity SDKs, and it is deliberately conservative: a burst that tripped
    // the hard cap backs the client off for the full window rather than resuming the
    // instant the 60 s count drops.
    Advance(limiter, clock, 59);
    CHECK(!Acquire(limiter, clock));
    CHECK(limiter.IsLimited());

    Advance(limiter, clock, 60);
    CHECK(!Acquire(limiter, clock));
    CHECK(limiter.IsLimited());

    // Past the full window, the counted requests have aged out and the limiter clears.
    Advance(limiter, clock, 62);
    CHECK(limiter.CanAcquire());
    CHECK(!limiter.IsLimited());
}

// --- The moving average ----------------------------------------------------------------

void TestSustainedTrafficTripsTheMovingAverage()
{
    FakeClock clock;
    RateLimiter limiter(Defaults(), clock);

    // 18 requests per 5 s bucket is exactly the derived limit, so it must NOT trip: the
    // check is "average exceeds 18", not "reaches 18".
    //
    // 36 buckets of 5 s is the whole window, so this is 3 minutes of traffic at exactly the
    // soft cap.
    for (int bucket = 0; bucket < 36; ++bucket) {
        for (int i = 0; i < 18; ++i) {
            CHECK(Acquire(limiter, clock));
        }
        Advance(limiter, clock, 5);
    }
    CHECK(!limiter.IsLimited());

    // One more per bucket pushes the average over 18 and trips the soft cap, even though
    // the tripwire (280 per 60 s) is nowhere near.
    for (int bucket = 0; bucket < 36; ++bucket) {
        for (int i = 0; i < 19; ++i) {
            if (!Acquire(limiter, clock)) {
                // Tripped partway through, which is the expected outcome.
                CHECK(limiter.IsLimited());
                return;
            }
        }
        Advance(limiter, clock, 5);
    }

    // Reaching here means it never tripped, which is the failure.
    CHECK(limiter.IsLimited());
}

void TestMovingAverageTripsBelowTheTripwire()
{
    FakeClock clock;
    RateLimiter limiter(Defaults(), clock);

    // 19 per bucket is 228 per 60 s, comfortably under the 280 tripwire. The soft cap is
    // what catches it, which is the whole reason the soft cap exists.
    bool tripped = false;
    for (int bucket = 0; bucket < 36 && !tripped; ++bucket) {
        for (int i = 0; i < 19; ++i) {
            if (!Acquire(limiter, clock)) {
                tripped = true;
                break;
            }
        }
        Advance(limiter, clock, 5);
    }

    CHECK(tripped);
    CHECK(limiter.IsLimited());

    // And the tripwire count never reached its cap, so it was the average that caught it.
    CHECK(limiter.TripwireCount() < 280);
}

// --- A tripped request is held, not dropped --------------------------------------------

void TestHeldRequestsAreNotCounted()
{
    FakeClock clock;
    RateLimiter limiter(Defaults(), clock);

    for (int i = 0; i < 280; ++i) {
        CHECK(Acquire(limiter, clock));
    }
    CHECK(!Acquire(limiter, clock));
    CHECK_EQ_INT(limiter.TripwireCount(), 280);

    // A held request must not count against the window, or the limiter would keep itself
    // tripped by its own backlog and the window would never drain.
    for (int i = 0; i < 100; ++i) {
        CHECK(!Acquire(limiter, clock));
    }
    CHECK_EQ_INT(limiter.TripwireCount(), 280);

    // So it still clears on schedule - the full moving-average window, not the tripwire
    // window.
    Advance(limiter, clock, 181);
    CHECK(Acquire(limiter, clock));
}

void TestSecondsUntilClearIsAnEstimateThatExpires()
{
    FakeClock clock;
    RateLimiter limiter(Defaults(), clock);

    CHECK_EQ_INT(limiter.SecondsUntilClear(), 0);

    for (int i = 0; i < 280; ++i) {
        CHECK(Acquire(limiter, clock));
    }
    CHECK(!Acquire(limiter, clock));

    // The window is 3 minutes (36 buckets of 5 s), plus whatever is left of the current
    // bucket - so the estimate is bounded by 180 s plus one bucket.
    const int estimate = limiter.SecondsUntilClear();
    CHECK(estimate > 0);
    CHECK(estimate <= 185);

    // Waiting the estimate out clears it.
    Advance(limiter, clock, estimate);
    CHECK(Acquire(limiter, clock));
    CHECK_EQ_INT(limiter.SecondsUntilClear(), 0);
}

// --- Disabled, and the config edge cases -----------------------------------------------

void TestDisabledLimiterAlwaysAllows()
{
    RateLimitConfig config = Defaults();
    config.enabled = false;

    FakeClock clock;
    RateLimiter limiter(config, clock);

    // Far past every threshold, and still allowed.
    for (int i = 0; i < 10000; ++i) {
        CHECK(Acquire(limiter, clock));
    }
    CHECK(!limiter.IsLimited());
}

void TestResetClearsEverything()
{
    FakeClock clock;
    RateLimiter limiter(Defaults(), clock);

    for (int i = 0; i < 280; ++i) {
        CHECK(Acquire(limiter, clock));
    }
    CHECK(!Acquire(limiter, clock));
    CHECK(limiter.IsLimited());

    limiter.Reset();

    CHECK(!limiter.IsLimited());
    CHECK_EQ_INT(limiter.TripwireCount(), 0);
    CHECK_EQ_INT(limiter.WindowCount(), 0);
    CHECK(Acquire(limiter, clock));
}

void TestLongIdlePeriodClearsWithoutIterating()
{
    FakeClock clock;
    RateLimiter limiter(Defaults(), clock);

    for (int i = 0; i < 280; ++i) {
        CHECK(Acquire(limiter, clock));
    }
    CHECK(!Acquire(limiter, clock));

    // A day of idleness is far more buckets than exist. The limiter must clear rather than
    // loop over a window that is entirely stale.
    Advance(limiter, clock, 86400);
    CHECK(limiter.CanAcquire());
    CHECK(!limiter.IsLimited());
    CHECK_EQ_INT(limiter.TripwireCount(), 0);
}

void TestCustomConstantsAreHonoured()
{
    // The constants are policy, not a constexpr in a header, so a different policy must
    // work. 10 per 10 s, one bucket per 10 s, one frame.
    RateLimitConfig config;
    config.enabled = true;
    config.tripwire_window_seconds = 10;
    config.max_requests_per_tripwire = 10;
    config.seconds_per_bucket = 10;
    config.moving_average_fraction = 1.0;
    config.moving_average_time_frames = 1;
    FakeClock clock;
    RateLimiter limiter(config, clock);

    int allowed = 0;
    for (int i = 0; i < 10; ++i) {
        if (Acquire(limiter, clock)) {
            ++allowed;
        }
    }
    CHECK_EQ_INT(allowed, 10);
    CHECK(!Acquire(limiter, clock));

    Advance(limiter, clock, 11);
    CHECK(Acquire(limiter, clock));
}

void TestNonDivisiblePolicyIsRejected()
{
    // 60 s with 7 s buckets does not divide. Silently shortening it would give an effective
    // 56 s tripwire and a 168 s moving average while the config still advertises 60/180 -
    // a different rate limit than the adopter asked for, with nothing to say so.
    //
    // Rejected at validation, not just at construction: a `Client` built from this config
    // must fail rather than silently run unthrottled.
    RateLimitConfig config = Defaults();
    config.seconds_per_bucket = 7;

    Config full;
    full.domain_key = "1g9glch3";
    full.game_api_key = "prod_1c52468fc6e8420c955e3b6c303ea8cc";
    full.game_version = "1.2.1";
    full.rate_limit = config;

    const Error error = ValidateConfig(full);
    CHECK(!error.Ok());
    CHECK(error.code == ErrorCode::InvalidConfig);
    CHECK(error.message.find("multiple") != std::string::npos);
}

void TestOverflowingBucketCountIsRejected()
{
    // A large window with 1 s buckets asks for billions of buckets - gigabytes of atomics -
    // and in a no-exceptions build that terminates the client during construction. Rejected
    // at validation so it cannot reach the allocator.
    RateLimitConfig config = Defaults();
    config.tripwire_window_seconds = 2000000000;
    config.seconds_per_bucket = 1;
    config.moving_average_time_frames = 1;

    Config full;
    full.domain_key = "1g9glch3";
    full.game_api_key = "prod_1c52468fc6e8420c955e3b6c303ea8cc";
    full.game_version = "1.2.1";
    full.rate_limit = config;

    const Error error = ValidateConfig(full);
    CHECK(!error.Ok());
    CHECK(error.code == ErrorCode::InvalidConfig);
    CHECK(error.message.find("buckets") != std::string::npos);
}

void TestDisabledLimiterAllocatesNothing()
{
    // A disabled limiter must not derive or allocate a bucket array at all: the derivation
    // happens before the allocation guard, so a disabled policy with a huge window would
    // otherwise still try to allocate.
    RateLimitConfig config = Defaults();
    config.enabled = false;
    config.tripwire_window_seconds = 2000000000;
    config.seconds_per_bucket = 1;
    config.moving_average_time_frames = 1;

    FakeClock clock;
    RateLimiter limiter(config, clock);

    for (int i = 0; i < 1000; ++i) {
        CHECK(Acquire(limiter, clock));
    }
    CHECK(!limiter.IsLimited());
}
void TestCommitIsSeparateFromTheCheck()
{
    // The executor checks, starts the transfer, and only then commits - because a `Start`
    // that returned 0 sent nothing. This is the primitive that makes that possible.
    FakeClock clock;
    RateLimiter limiter(Defaults(), clock);

    // The first tick initialises bucket 0. Without it `Commit` has nowhere to write, which is
    // why the executor ticks before promoting anything.
    limiter.Tick(0);

    CHECK(limiter.CanAcquire());
    CHECK_EQ_INT(limiter.TripwireCount(), 0);   // checking alone records nothing

    limiter.Commit();
    CHECK_EQ_INT(limiter.TripwireCount(), 1);

    // A check that is never committed leaves the window untouched, so a failed start cannot
    // burn quota.
    for (int i = 0; i < 500; ++i) {
        CHECK(limiter.CanAcquire());
    }
    CHECK_EQ_INT(limiter.TripwireCount(), 1);
}

} // namespace

int main()
{
    TestDerivedConstants();
    TestBurstTripsTheTripwire();
    TestTripwireClearsWhenTheWindowSlides();
    TestSustainedTrafficTripsTheMovingAverage();
    TestMovingAverageTripsBelowTheTripwire();
    TestHeldRequestsAreNotCounted();
    TestSecondsUntilClearIsAnEstimateThatExpires();
    TestDisabledLimiterAlwaysAllows();
    TestResetClearsEverything();
    TestLongIdlePeriodClearsWithoutIterating();
    TestCustomConstantsAreHonoured();
    TestNonDivisiblePolicyIsRejected();
    TestOverflowingBucketCountIsRejected();
    TestDisabledLimiterAllocatesNothing();
    TestCommitIsSeparateFromTheCheck();

    return testing::Report();
}
