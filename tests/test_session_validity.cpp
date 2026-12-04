// Session validity (T14a, D29).
//
// The verification the task asks for: a token that was last active recently is trusted
// without a round trip, and one that has been idle past the window is not. Plus the things
// that make that true rather than accidental - the window is a quarter of the backend TTL,
// the margin is smaller than the window, and a clock that disagrees is not trusted.

#include <lootlocker/result.h>
#include <lootlocker/timezone.h>

#include "session_validity.h"
#include "test_harness.h"

#include <cstdint>

namespace {

using lootlocker::core::IsSessionTrustworthy;
using lootlocker::core::kSessionDoubtMarginSeconds;
using lootlocker::core::kSessionTrustWindowSeconds;
using lootlocker::core::kSessionTtlSeconds;

// The window is a quarter of the backend TTL, not the TTL itself.
//
// **The window is not "how long is a token good for"** - that is the backend's 12 hours and
// we do not change it. It is "how long can a player be idle before we stop believing the
// token", and in client land that is short: 3 hours is an eternity.
void TestWindowIsAQuarterOfTheTtl()
{
    CHECK_EQ_INT(kSessionTtlSeconds, 12 * 60 * 60);
    CHECK_EQ_INT(kSessionTrustWindowSeconds, 3 * 60 * 60);
    CHECK_EQ_INT(kSessionTrustWindowSeconds * 4, kSessionTtlSeconds);
}

// The margin must stay smaller than the window. A margin larger than the window would make
// every token doubtful, which is the same as having no window at all.
void TestMarginIsSmallerThanTheWindow()
{
    CHECK_EQ_INT(kSessionDoubtMarginSeconds, 10 * 60);
    CHECK(kSessionDoubtMarginSeconds < kSessionTrustWindowSeconds);
}

// A token last active just now is trusted.
void TestFreshTokenIsTrusted()
{
    const std::int64_t now = 1764849600;
    CHECK(IsSessionTrustworthy(now, now));
}

// A token idle for less than the window minus the margin is trusted.
void TestTokenInsideTheWindowIsTrusted()
{
    const std::int64_t now = 1764849600;

    // One second inside the boundary.
    const std::int64_t age = kSessionTrustWindowSeconds - kSessionDoubtMarginSeconds - 1;
    CHECK(IsSessionTrustworthy(now - age, now));
}

// A token idle for exactly the window minus the margin is not trusted: the boundary is
// exclusive, so a request cannot be sent on a token that is about to expire.
void TestTokenAtTheBoundaryIsNotTrusted()
{
    const std::int64_t now = 1764849600;
    const std::int64_t age = kSessionTrustWindowSeconds - kSessionDoubtMarginSeconds;
    CHECK(!IsSessionTrustworthy(now - age, now));
}

// A token idle past the window is not trusted, even though the backend would still accept it
// for another nine hours.
void TestTokenPastTheWindowIsNotTrusted()
{
    const std::int64_t now = 1764849600;
    CHECK(!IsSessionTrustworthy(now - kSessionTrustWindowSeconds, now));
    CHECK(!IsSessionTrustworthy(now - kSessionTtlSeconds + 1, now));
}

// Never active is not trustworthy: a restored player has an identity but no session, and a
// session with no recorded activity has no evidence behind it.
void TestNeverActiveIsNotTrusted()
{
    const std::int64_t now = 1764849600;
    CHECK(!IsSessionTrustworthy(0, now));
    CHECK(!IsSessionTrustworthy(-1, now));
}

// A `now` before `last_active_at` means the clocks disagree, so the token is not trusted.
//
// **This is the direction that matters.** A machine whose clock is behind would otherwise
// compute a negative age, which is less than the window, and trust a token that may be dead.
void TestClockDisagreementIsNotTrusted()
{
    const std::int64_t last_active_at = 1764849600;
    CHECK(!IsSessionTrustworthy(last_active_at, last_active_at - 1));
    CHECK(!IsSessionTrustworthy(last_active_at, last_active_at - kSessionTtlSeconds));
}

// The window is measured in UTC epoch seconds, so a value that is a valid UTC timestamp is
// trusted regardless of the machine's local offset.
//
// **The comparison is on the values, not on a local-time conversion.** `last_active_at` comes
// from the response's `Date` header, which is UTC; converting either side to local time would
// be off by the machine's offset.
void TestComparisonIsOnUtcValues()
{
    // 2026-12-04T10:00:00Z and one hour later.
    const std::int64_t last_active_at = 1764842400;
    const std::int64_t now            = last_active_at + 60 * 60;
    CHECK(IsSessionTrustworthy(last_active_at, now));
}

// An offset outside RFC3339's ranges is rejected.
//
// **Without this `+99:99` is accepted** and produces a nonsensical epoch - a malformed
// timestamp that looks valid, which is worse than a rejection because nothing downstream can
// tell.
void TestOutOfRangeOffsetIsRejected()
{
    std::int64_t out = 0;
    CHECK(!lootlocker::TryParseRfc3339("2026-01-01T00:00:00+99:99", out));
    CHECK(!lootlocker::TryParseRfc3339("2026-01-01T00:00:00+24:00", out));
    CHECK(!lootlocker::TryParseRfc3339("2026-01-01T00:00:00+00:60", out));

    // A legal offset still parses.
    CHECK(lootlocker::TryParseRfc3339("2026-01-01T00:00:00+02:00", out));
}

// A day that does not exist in its month is rejected.
//
// **`2026-02-31` would otherwise be accepted** and `DaysFromCivil` would silently roll it into
// March - turning a malformed server timestamp into a different valid epoch value.
void TestImpossibleDateIsRejected()
{
    std::int64_t out = 0;
    CHECK(!lootlocker::TryParseRfc3339("2026-02-31T00:00:00Z", out));
    CHECK(!lootlocker::TryParseRfc3339("2026-04-31T00:00:00Z", out));
    CHECK(!lootlocker::TryParseRfc3339("2025-02-29T00:00:00Z", out));   // not a leap year

    // A real leap day parses.
    CHECK(lootlocker::TryParseRfc3339("2024-02-29T00:00:00Z", out));
}

} // namespace

int main()
{
    TestWindowIsAQuarterOfTheTtl();
    TestMarginIsSmallerThanTheWindow();
    TestFreshTokenIsTrusted();
    TestTokenInsideTheWindowIsTrusted();
    TestTokenAtTheBoundaryIsNotTrusted();
    TestTokenPastTheWindowIsNotTrusted();
    TestNeverActiveIsNotTrusted();
    TestClockDisagreementIsNotTrusted();
    TestComparisonIsOnUtcValues();
    TestOutOfRangeOffsetIsRejected();
    TestImpossibleDateIsRejected();
    return testing::Report();
}
