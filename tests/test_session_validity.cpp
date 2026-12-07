// Session validity (T14a, D29).
//
// The verification the task asks for: a token that was last active recently is trusted
// without a round trip, and one that has been idle past the window is not. Plus the things
// that make that true rather than accidental - the window is a quarter of the backend TTL,
// the margin is smaller than the window, and a clock that disagrees is not trusted.

#include <lootlocker/client.h>
#include <lootlocker/config.h>
#include <lootlocker/fake_http_transport.h>
#include <lootlocker/result.h>
#include <lootlocker/session.h>
#include <lootlocker/state_writer.h>
#include <lootlocker/timezone.h>

#include "session_validity.h"
#include "test_harness.h"

#include <cstdio>
#include <memory>

#include <cstdint>

namespace {

using lootlocker::Client;
using lootlocker::Config;
using lootlocker::FakeHttpTransport;
using lootlocker::FileStateWriter;
using lootlocker::Session;
using lootlocker::core::IsSessionTrustworthy;
using lootlocker::core::kSessionDoubtMarginSeconds;
using lootlocker::core::kSessionTrustWindowSeconds;
using lootlocker::core::kSessionTtlSeconds;

// A scratch file that removes itself.
struct TempFile {
    std::string path;

    explicit TempFile(const char* name)
    {
        path = std::string("test-validity-") + name + ".txt";
        std::remove(path.c_str());
    }

    ~TempFile() { std::remove(path.c_str()); }
};

Config MakeConfig()
{
    Config config;
    config.domain_key   = "testdomain";
    config.game_key     = "testgamekey";
    config.game_version = "1.0.0";
    return config;
}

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

// A token inside the trust window is trusted without a ping.
//
// **This is the behaviour finding 5 was about.** `last_active_at` being written is not enough:
// something has to consult it, or the window is a value that is stored and never read. The
// fast path is what makes the 3-hour window worth having.
//
// **The assertion is on the wire, not on `IsSessionTrustworthy`.** Testing the predicate
// directly would pass whether or not `CheckSession` ever calls it - which is exactly the
// sabotage that got through the first version of this test.
void TestFreshTokenSkipsThePing()
{
    TempFile file("fast-path");

    std::shared_ptr<FileStateWriter> writer = std::make_shared<FileStateWriter>(file.path);
    std::shared_ptr<FakeHttpTransport> transport = std::make_shared<FakeHttpTransport>();

    Config config = MakeConfig();
    config.state_writer = writer;
    config.transport    = transport;

    Client client(config);

    Session session;
    session.session_token = "tok-1";
    session.player_ulid   = "ULID1";
    client.SetSession(session);

    // Last active one minute ago by the server's clock, which is well inside the 3-hour
    // window.
    const std::int64_t now = 1764849600;
    client.MarkPlayerActive("ULID1", now - 60);

    bool called = false;
    lootlocker::core::CheckSession(client, "ULID1", [&](lootlocker::Result<lootlocker::Empty> r) {
        called = true;
        CHECK(r.Ok());
    });
    client.Update();

    // Delivered, and nothing was sent: the fast path answered without a round trip.
    CHECK(called);
    CHECK(transport->Order().empty());
}

// A token past the trust window is not trusted, so the check pings.
void TestStaleTokenIsNotTrusted()
{
    const std::int64_t now = 1764849600;
    CHECK(!lootlocker::core::IsSessionTrustworthy(now - 4 * 60 * 60, now));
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
    TestFreshTokenSkipsThePing();
    TestStaleTokenIsNotTrusted();
    return testing::Report();
}
