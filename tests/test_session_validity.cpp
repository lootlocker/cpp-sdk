// Session validity (T14a, D29).
//
// The verification the task asks for: a token that was last active recently is trusted
// without a round trip, and one that has been idle past the window is not. Plus the things
// that make that true rather than accidental - the window is a quarter of the backend TTL,
// the margin is smaller than the window, and a clock that disagrees is not trusted.

#include <lootlocker/client.h>
#include <lootlocker/config.h>
#include <lootlocker/fake_http_transport.h>
#include <lootlocker/player.h>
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
    config.game_api_key     = "testgamekey";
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

// A small clock disagreement is tolerated, because the two values come from different clocks.
//
// **The server's `Date` header and the local UTC clock will not agree exactly**, and rejecting
// any negative age made the check flaky on a machine whose clock was a few seconds ahead -
// which is most of them. The doubt margin is the tolerance.
void TestSmallClockSkewIsTolerated()
{
    const std::int64_t last_active_at = 1764849600;

    // The local clock is a few seconds ahead of the server's.
    CHECK(IsSessionTrustworthy(last_active_at, last_active_at + 5));
    CHECK(IsSessionTrustworthy(last_active_at, last_active_at + 60));

    // Inside the margin, still tolerated.
    CHECK(IsSessionTrustworthy(last_active_at, last_active_at - (kSessionDoubtMarginSeconds - 1)));
}

// A disagreement larger than the margin is not skew, it is a clock that is wrong.
void TestLargeClockDisagreementIsNotTrusted()
{
    const std::int64_t last_active_at = 1764849600;
    CHECK(!IsSessionTrustworthy(last_active_at, last_active_at - kSessionDoubtMarginSeconds - 1));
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

// **The ping goes to `/game/ping`, and it carries the session token.**
//
// Both halves of this were wrong at once and neither was caught, because no test ever looked
// at the request the slow path actually sends. The path was `/game/v2/ping`, which does not
// exist in the backend - `gameRoutes := app.Group("/game")` plus `parent.Get("/ping", ...)`
// is the whole route - so every check would have 404'd. And the token is not optional:
// `filters.PlayerAuth` runs before the ping handler and rejects a tokenless request with 403,
// so a ping without it could never have answered the question it was asked.
//
// Asserting on the wire rather than on `PingDef::kPath` is deliberate: a test that reads the
// constant agrees with the constant, including when the constant is wrong.
void TestPingSendsTheTokenToTheUnversionedPath()
{
    TempFile file("ping-path");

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

    // Never marked active, so the fast path cannot answer and the ping is sent.
    bool called = false;
    lootlocker::core::CheckSession(client, "ULID1", [&](lootlocker::Result<lootlocker::Empty> r) {
        called = true;
        CHECK(r.Ok());
    });
    client.Update();

    CHECK(!called);
    CHECK(transport->Order().size() == 1);
    if (transport->Order().size() != 1) {
        return;
    }

    const lootlocker::IHttpTransport::Request* request =
        transport->FindRequest(transport->Order().front());
    CHECK(request != nullptr);
    if (request == nullptr) {
        return;
    }

    CHECK(request->method == "GET");
    CHECK(request->url.find("/game/ping") != std::string::npos);
    CHECK(request->url.find("/game/v2/ping") == std::string::npos);

    // The token is what is being checked, so it has to be on the request.
    std::string token;
    CHECK(request->headers.Get("x-session-token", token));
    CHECK(token == "tok-1");

    // Finish it so the callback fires and the test leaves nothing in flight.
    transport->Complete(transport->Order().front(), 200, "{\"date\":\"2026-12-08T12:00:00Z\"}");
    client.Update();
    CHECK(called);
}

// A handle outliving its client reports invalid rather than dereferencing freed memory.
//
// **This is the answer to "can we tell if the client is gone".** Not without shared ownership,
// which D20 rules out - but the handle holds a `weak_ptr` to a liveness token the client owns,
// so it can answer without touching the client at all.
void TestHandleOutlivingItsClientIsInvalid()
{
    TempFile file("liveness");

    std::shared_ptr<FileStateWriter> writer = std::make_shared<FileStateWriter>(file.path);

    Config config = MakeConfig();
    config.state_writer = writer;

    lootlocker::Optional<lootlocker::Player> handle;

    {
        Client client(config);

        Session session;
        session.session_token = "tok-1";
        session.player_ulid   = "ULID1";
        client.SetSession(session);

        handle = client.RestoreSession("ULID1");
        CHECK(handle.has_value());
        if (handle.has_value()) {
            CHECK(handle->IsValid());
        }
    }

    // The client is gone. The handle must not touch it.
    CHECK(handle.has_value());
    if (handle.has_value()) {
        CHECK(!handle->IsValid());
        CHECK(!handle->GetSession().has_value());
    }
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
    TestSmallClockSkewIsTolerated();
    TestLargeClockDisagreementIsNotTrusted();
    TestComparisonIsOnUtcValues();
    TestOutOfRangeOffsetIsRejected();
    TestImpossibleDateIsRejected();
    TestFreshTokenSkipsThePing();
    TestStaleTokenIsNotTrusted();
    TestPingSendsTheTokenToTheUnversionedPath();
    TestHandleOutlivingItsClientIsInvalid();
    return testing::Report();
}
