// End session and session recovery (T18).
//
// The verification the task asks for: `EndSession` revokes the session and clears it locally;
// a 401 on an authenticated request triggers exactly one recovery attempt and the original
// request then completes; a guest session recovers by re-authenticating with the persisted
// identifier; and recovery is not attempted twice for the same request.

#include <lootlocker/auth.h>
#include <lootlocker/client.h>
#include <lootlocker/config.h>
#include <lootlocker/fake_http_transport.h>
#include <lootlocker/player.h>
#include <lootlocker/result.h>
#include <lootlocker/session.h>
#include <lootlocker/state_writer.h>

#include "definition.h"
#include "query_parameters.h"
#include "test_harness.h"

#include <cstdio>
#include <memory>
#include <string>

namespace {

using lootlocker::Client;
using lootlocker::Config;
using lootlocker::Empty;
using lootlocker::ErrorCode;
using lootlocker::FakeHttpTransport;
using lootlocker::IHttpTransport;
using lootlocker::NullStateWriter;
using lootlocker::Player;
using lootlocker::Result;
using lootlocker::Session;

struct TempFile {
    std::string path;

    explicit TempFile(const char* name)
    {
        path = std::string("test-recovery-") + name + ".txt";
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

const char* kSessionBody = R"({
    "session_token": "tok-abc",
    "player_identifier": "pid-1",
    "player_ulid": "01ARZ3NDEKTSV4RRFFQ69G5FAV",
    "public_uid": "ABCD1234",
    "player_name": "Erik",
    "player_id": 9007199254740993,
    "player_created_at": "2026-01-01T00:00:00Z",
    "seen_before": true,
    "check_grant_notifications": false
})";

// A definition for an authenticated request, so the tests exercise the executor's recovery
// path rather than a real endpoint. The path is arbitrary: nothing asserts on it.
struct ProbeDef {
    static constexpr const char* kMethod = "GET";
    static constexpr const char* kPath   = "/game/probe";

    struct Request {};
    struct Response {
        bool ok = false;
    };

    static void ConstructQueryParameters(const Request&, lootlocker::core::QueryParameters&) {}
    static void ConstructHeaders(const Request&, lootlocker::HeaderMap&) {}
};

Result<Empty> from_json(const lootlocker::JsonValue& j, ProbeDef::Response& out)
{
    out.ok = j.GetKind() == lootlocker::JsonValue::Kind::Object;
    return Result<Empty>::Ok(Empty());
}

struct Fixture {
    std::shared_ptr<FakeHttpTransport> transport;
    std::shared_ptr<lootlocker::FileStateWriter> writer;
    std::unique_ptr<Client>            client;
    TempFile                           file;

    // **A real file writer, not `NullStateWriter`.** The guest identifier is staged through
    // the writer before the request and consumed into the record afterwards, so a writer that
    // discards everything leaves the record with no identifier - and recovery, which depends
    // on that identifier, would have nothing to recover with. The test would then pass for
    // the wrong reason or fail for one.
    explicit Fixture(const Config& config_in, const char* name) : file(name)
    {
        transport        = std::make_shared<FakeHttpTransport>();
        writer           = std::make_shared<lootlocker::FileStateWriter>(file.path);
        Config config    = config_in;
        config.transport = transport;
        config.state_writer = writer;
        client.reset(new Client(config));
    }

    // The request at `index` in the order they were started.
    const IHttpTransport::Request* Sent(std::size_t index) const
    {
        const auto order = transport->Order();
        if (index >= order.size()) {
            return nullptr;
        }
        return transport->FindRequest(order[index]);
    }

    std::size_t SentCount() const { return transport->Order().size(); }

    // Completes the transfer at `index`.
    void Complete(std::size_t index, int status, const std::string& body)
    {
        const auto order = transport->Order();
        if (index < order.size()) {
            transport->Complete(order[index], status, body);
        }
    }
};

// Establishes a session for the fixture's client, so a later request carries a token.
void EstablishSession(Fixture& f)
{
    lootlocker::auth::StartGuestSession(*f.client, [](Result<Session>) {});
    f.client->Update();
    f.Complete(0, 200, kSessionBody);
    f.client->Update();
}

// --- EndSession ------------------------------------------------------------

// `EndSession` calls `DELETE /game/v1/session` with the token, and clears the session locally
// on success.
void TestEndSessionRevokesAndClears()
{
    Fixture f(MakeConfig(), "end");
    EstablishSession(f);

    const std::string ulid = "01ARZ3NDEKTSV4RRFFQ69G5FAV";
    lootlocker::Optional<Player> player = f.client->RestoreSession(ulid);
    CHECK(player.has_value());
    if (!player.has_value()) {
        return;
    }

    CHECK(f.client->HasSession());

    bool called = false;
    lootlocker::auth::EndSession(*player, [&](Result<Empty> r) {
        called = true;
        CHECK(r.Ok());
    });
    f.client->Update();

    // The request: DELETE, the right path, and the token on it.
    CHECK(f.SentCount() == 2);
    const IHttpTransport::Request* sent = f.Sent(1);
    CHECK(sent != nullptr);
    if (sent == nullptr) {
        return;
    }
    CHECK(sent->method == "DELETE");
    CHECK(sent->url.find("/game/v1/session") != std::string::npos);

    std::string token;
    CHECK(sent->headers.Get("x-session-token", token));
    CHECK(token == "tok-abc");

    // The backend answers `{"success": true}`, not a 204.
    f.Complete(1, 200, R"({"success":true})");
    f.client->Update();

    CHECK(called);
    CHECK(!f.client->HasSession());
}

// **A failed end leaves the local session alone.** The server may still consider the token
// alive, and clearing it locally would strand a player who could have kept playing.
void TestFailedEndSessionKeepsTheSession()
{
    Fixture f(MakeConfig(), "endfail");
    EstablishSession(f);

    lootlocker::Optional<Player> player = f.client->RestoreSession("01ARZ3NDEKTSV4RRFFQ69G5FAV");
    CHECK(player.has_value());
    if (!player.has_value()) {
        return;
    }

    bool called = false;
    lootlocker::auth::EndSession(*player, [&](Result<Empty> r) {
        called = true;
        CHECK(!r.Ok());
    });
    f.client->Update();

    // **400, not 500.** A 500 is retryable, so the executor would retry it rather than
    // deliver it, and the test would be asserting on the retry policy instead of on the
    // session being kept.
    f.Complete(1, 400, R"({"message":"boom"})");
    f.client->Update();

    CHECK(called);
    CHECK(f.client->HasSession());
}

// --- recovery --------------------------------------------------------------

// **A 401 on an authenticated request is recovered from, and the original request then
// completes.** The assertion is on the wire: the probe is sent, rejected, the session is
// re-established, and the probe is sent again.
void TestUnauthorizedTriggersOneRecoveryAndRetries()
{
    Fixture f(MakeConfig(), "recover");
    EstablishSession(f);

    bool called = false;
    bool ok     = false;
    lootlocker::core::Send<ProbeDef>(*f.client, ProbeDef::Request(),
                                     "01ARZ3NDEKTSV4RRFFQ69G5FAV",
                                     [&](Result<ProbeDef::Response> r) {
                                         called = true;
                                         ok     = r.Ok();
                                     });
    f.client->Update();

    // The probe went out with the token.
    CHECK(f.SentCount() == 2);
    f.Complete(1, 401, R"({"message":"expired"})");
    f.client->Update();
    f.client->Update();

    // Recovery started: a guest re-authentication was sent, and the probe was NOT delivered.
    CHECK(!called);
    CHECK(f.SentCount() == 3);
    const IHttpTransport::Request* recovery = f.Sent(2);
    CHECK(recovery != nullptr);
    if (recovery == nullptr) {
        return;
    }
    CHECK(recovery->url.find("/game/v2/session/guest") != std::string::npos);

    // The re-authentication succeeds. The recovery callback makes the probe ready, and the
    // **next** `Update()` promotes it - promotion is phase 3, which has already run by the
    // time phase 4 delivers the recovery's own completion.
    f.Complete(2, 200, kSessionBody);
    f.client->Update();
    f.client->Update();

    CHECK(f.SentCount() == 4);
    const IHttpTransport::Request* retry = f.Sent(3);
    CHECK(retry != nullptr);
    if (retry == nullptr) {
        return;
    }
    CHECK(retry->url.find("/game/probe") != std::string::npos);

    // **The retry reuses the same request id**, so a server log shows one id across the
    // recovery rather than two unrelated ones.
    std::string first_id;
    std::string retry_id;
    CHECK(f.Sent(1)->headers.Get("LL-Request-Id", first_id));
    CHECK(retry->headers.Get("LL-Request-Id", retry_id));
    CHECK(first_id == retry_id);

    f.Complete(3, 200, R"({"ok":true})");
    f.client->Update();

    CHECK(called);
    CHECK(ok);
}

// **Recovery is attempted once per request.** A second 401 after a successful recovery is
// delivered: the token was fresh and still rejected, so the problem is not the token.
void TestSecondUnauthorizedIsDelivered()
{
    Fixture f(MakeConfig(), "twice");
    EstablishSession(f);

    bool called = false;
    ErrorCode code = ErrorCode::None;
    lootlocker::core::Send<ProbeDef>(*f.client, ProbeDef::Request(),
                                     "01ARZ3NDEKTSV4RRFFQ69G5FAV",
                                     [&](Result<ProbeDef::Response> r) {
                                         called = true;
                                         code   = r.Error().code;
                                     });
    f.client->Update();

    f.Complete(1, 401, R"({"message":"expired"})");
    f.client->Update();
    f.client->Update();

    // Recovery ran and succeeded. The retry is promoted on the next `Update()`.
    f.Complete(2, 200, kSessionBody);
    f.client->Update();
    f.client->Update();

    // The retry is rejected again. This must be delivered, not recovered from a second time.
    f.Complete(3, 401, R"({"message":"still expired"})");
    f.client->Update();

    CHECK(called);
    CHECK(code != ErrorCode::None);

    // Exactly one recovery: three requests total (probe, recovery, retry), no fourth.
    CHECK(f.SentCount() == 4);
}

// **A guest recovers by re-authenticating with the persisted identifier**, so it comes back
// as the same player rather than a new account.
void TestGuestRecoveryUsesThePersistedIdentifier()
{
    Fixture f(MakeConfig(), "identifier");
    EstablishSession(f);

    // The identifier the account was created with.
    const lootlocker::Optional<std::string> identifier =
        f.client->GetGuestIdentifier("01ARZ3NDEKTSV4RRFFQ69G5FAV");
    CHECK(identifier.has_value());
    if (!identifier.has_value()) {
        return;
    }
    CHECK(!identifier->empty());

    lootlocker::core::Send<ProbeDef>(*f.client, ProbeDef::Request(),
                                     "01ARZ3NDEKTSV4RRFFQ69G5FAV",
                                     [](Result<ProbeDef::Response>) {});
    f.client->Update();

    f.Complete(1, 401, R"({"message":"expired"})");
    f.client->Update();
    f.client->Update();

    // The recovery request carries the same identifier, not a freshly generated one.
    const IHttpTransport::Request* recovery = f.Sent(2);
    CHECK(recovery != nullptr);
    if (recovery == nullptr) {
        return;
    }

    const std::string marker = "\"player_identifier\":\"";
    const std::size_t at     = recovery->body.find(marker);
    CHECK(at != std::string::npos);
    if (at == std::string::npos) {
        return;
    }
    const std::size_t start = at + marker.size();
    const std::size_t end   = recovery->body.find('"', start);
    CHECK(end != std::string::npos);
    if (end == std::string::npos) {
        return;
    }

    CHECK(recovery->body.substr(start, end - start) == *identifier);
}

// **A game-scoped request is not recovered.** It carries no token, so a 403 on it is a real
// permission failure rather than an expired session.
void TestGameScopedRequestIsNotRecovered()
{
    Fixture f(MakeConfig(), "gamescoped");
    EstablishSession(f);

    bool called = false;
    lootlocker::core::Send<ProbeDef>(*f.client, ProbeDef::Request(),
                                     [&](Result<ProbeDef::Response> r) {
                                         called = true;
                                         CHECK(!r.Ok());
                                     });
    f.client->Update();

    f.Complete(1, 403, R"({"message":"forbidden"})");
    f.client->Update();
    f.client->Update();

    // Delivered immediately, with no recovery attempt.
    CHECK(called);
    CHECK(f.SentCount() == 2);
}

// **A 403 is recovered from too.** The backend's `PlayerAuth` returns 403 for an expired
// token, not 401, so treating only 401 as recoverable would miss every expired session.
void TestForbiddenOnAuthenticatedRequestIsRecovered()
{
    Fixture f(MakeConfig(), "forbidden");
    EstablishSession(f);

    bool called = false;
    lootlocker::core::Send<ProbeDef>(*f.client, ProbeDef::Request(),
                                     "01ARZ3NDEKTSV4RRFFQ69G5FAV",
                                     [&](Result<ProbeDef::Response>) { called = true; });
    f.client->Update();

    f.Complete(1, 403, R"({"message":"Authentication failed"})");
    f.client->Update();
    f.client->Update();

    CHECK(!called);
    CHECK(f.SentCount() == 3);
    CHECK(f.Sent(2)->url.find("/game/v2/session/guest") != std::string::npos);
}

// **A failed recovery delivers the original rejection verbatim**, not a synthesized 401.
//
// The status, the body and the trace data are what the caller was promised. A 403 that became
// a 401 with an empty body would be a lie about what the server said, and `RawBody()` is the
// one thing a caller uses to diagnose a failure the SDK did not model.
void TestFailedRecoveryDeliversTheOriginalRejection()
{
    Fixture f(MakeConfig(), "recfail");

    // **Recovery is enabled explicitly**, because this test never authenticates - it is the
    // restore-only flow, which is exactly the case the hook has to be installed for.
    lootlocker::auth::EnableSessionRecovery(*f.client);

    // A real restart flow, so the record has a guest identifier to recover with.
    EstablishSession(f);
    lootlocker::Optional<Player> player = f.client->RestoreSession("01ARZ3NDEKTSV4RRFFQ69G5FAV");
    CHECK(player.has_value());
    if (!player.has_value()) {
        return;
    }

    bool called = false;
    int  status = 0;
    std::string body;
    lootlocker::core::Send<ProbeDef>(*f.client, ProbeDef::Request(),
                                     "01ARZ3NDEKTSV4RRFFQ69G5FAV",
                                     [&](Result<ProbeDef::Response> r) {
                                         called = true;
                                         status = r.Error().status_code;
                                         body   = r.RawBody();
                                     });
    f.client->Update();

    // **403, not 401**, so a synthesized 401 would be caught.
    f.Complete(1, 403, R"({"message":"Authentication failed","trace_id":"abc123"})");
    f.client->Update();
    f.client->Update();

    // The recovery itself fails.
    f.Complete(2, 400, R"({"message":"bad identifier"})");
    f.client->Update();
    f.client->Update();

    CHECK(called);
    CHECK(status == 403);
    CHECK(body.find("abc123") != std::string::npos);
}

// **A failed recovery does not re-send the original request.** The entry is excluded from
// promotion, so phase 4 is the only path that handles it - otherwise the request would go out
// a second time and its side effects would repeat.
void TestFailedRecoveryDoesNotResend()
{
    Fixture f(MakeConfig(), "noresend");
    lootlocker::auth::EnableSessionRecovery(*f.client);

    // **A real restart flow**, not a hand-built session: authenticate, then restore. That is
    // what gives the record a guest identifier, which is what recovery re-authenticates with.
    // A `SetSession` alone leaves the identifier empty, so recovery has nothing to use and
    // never starts - which is how this test first failed.
    EstablishSession(f);
    lootlocker::Optional<Player> player = f.client->RestoreSession("01ARZ3NDEKTSV4RRFFQ69G5FAV");
    CHECK(player.has_value());
    if (!player.has_value()) {
        return;
    }

    lootlocker::core::Send<ProbeDef>(*f.client, ProbeDef::Request(),
                                     "01ARZ3NDEKTSV4RRFFQ69G5FAV",
                                     [](Result<ProbeDef::Response>) {});
    f.client->Update();

    f.Complete(1, 401, R"({"message":"expired"})");
    f.client->Update();
    f.client->Update();

    // The recovery itself fails.
    f.Complete(2, 400, R"({"message":"bad identifier"})");
    f.client->Update();
    f.client->Update();

    // Exactly three requests: the session start, the probe, and the failed recovery. No
    // fourth - the probe is not re-sent.
    CHECK(f.SentCount() == 3);
}

// **`{"success": false}` is a failure**, so the local session is not cleared for an end the
// server did not confirm.
void TestEndSessionWithFalseSuccessKeepsTheSession()
{
    Fixture f(MakeConfig(), "falsesuccess");
    EstablishSession(f);

    lootlocker::Optional<Player> player = f.client->RestoreSession("01ARZ3NDEKTSV4RRFFQ69G5FAV");
    CHECK(player.has_value());
    if (!player.has_value()) {
        return;
    }

    bool called = false;
    lootlocker::auth::EndSession(*player, [&](Result<Empty> r) {
        called = true;
        CHECK(!r.Ok());
    });
    f.client->Update();

    f.Complete(1, 200, R"({"success":false})");
    f.client->Update();

    CHECK(called);
    CHECK(f.client->HasSession());
}

// **A restored session recovers too.** After a restart the game restores and makes a request
// without ever starting a fresh session, so the hook has to be installable independently.
void TestRestoredSessionRecovers()
{
    Fixture f(MakeConfig(), "restored");
    lootlocker::auth::EnableSessionRecovery(*f.client);

    EstablishSession(f);
    lootlocker::Optional<Player> player = f.client->RestoreSession("01ARZ3NDEKTSV4RRFFQ69G5FAV");
    CHECK(player.has_value());
    if (!player.has_value()) {
        return;
    }

    bool called = false;
    lootlocker::core::Send<ProbeDef>(*f.client, ProbeDef::Request(),
                                     "01ARZ3NDEKTSV4RRFFQ69G5FAV",
                                     [&](Result<ProbeDef::Response> r) { called = r.Ok(); });
    f.client->Update();

    f.Complete(1, 401, R"({"message":"expired"})");
    f.client->Update();
    f.client->Update();

    // Recovery ran: a guest re-authentication was sent.
    CHECK(!called);
    CHECK(f.SentCount() == 3);
    CHECK(f.Sent(2)->url.find("/game/v2/session/guest") != std::string::npos);
}

// **`recover_rejected_sessions = false` delivers the 401 instead of recovering.** The flag is
// the adopter's permission, and a game that wants to handle an expired session itself gets
// exactly that.
void TestRecoveryCanBeTurnedOff()
{
    Config config = MakeConfig();
    config.recover_rejected_sessions = false;

    Fixture f(config, "optout");
    EstablishSession(f);

    bool called = false;
    ErrorCode code = ErrorCode::None;
    lootlocker::core::Send<ProbeDef>(*f.client, ProbeDef::Request(),
                                     "01ARZ3NDEKTSV4RRFFQ69G5FAV",
                                     [&](Result<ProbeDef::Response> r) {
                                         called = true;
                                         code   = r.Error().code;
                                     });
    f.client->Update();

    f.Complete(1, 401, R"({"message":"expired"})");
    f.client->Update();
    f.client->Update();

    // Delivered, with no recovery attempt: two requests total.
    CHECK(called);
    CHECK(code != ErrorCode::None);
    CHECK(f.SentCount() == 2);
}

// **A player with no recovery capability is not recovered, even with the flag on.** The hook
// is per player: a platform-authenticated player has no guest identifier, so there is nothing
// to re-authenticate with and the 401 is delivered rather than attempted.
void TestPlayerWithoutCapabilityIsNotRecovered()
{
    Fixture f(MakeConfig(), "nocapability");
    lootlocker::auth::EnableSessionRecovery(*f.client);

    // A session with no guest identifier, as a platform auth path would leave it.
    lootlocker::Session session;
    session.session_token = "tok-abc";
    session.player_ulid   = "01ARZ3NDEKTSV4RRFFQ69G5FAV";
    f.client->SetSession(session);

    bool called = false;
    lootlocker::core::Send<ProbeDef>(*f.client, ProbeDef::Request(),
                                     "01ARZ3NDEKTSV4RRFFQ69G5FAV",
                                     [&](Result<ProbeDef::Response> r) {
                                         called = true;
                                         CHECK(!r.Ok());
                                     });
    f.client->Update();

    f.Complete(0, 401, R"({"message":"expired"})");
    f.client->Update();
    f.client->Update();

    // Delivered, with no recovery attempt: one request total.
    CHECK(called);
    CHECK(f.SentCount() == 1);
}

} // namespace

int main()
{
    TestEndSessionRevokesAndClears();
    TestFailedEndSessionKeepsTheSession();
    TestUnauthorizedTriggersOneRecoveryAndRetries();
    TestSecondUnauthorizedIsDelivered();
    TestGuestRecoveryUsesThePersistedIdentifier();
    TestGameScopedRequestIsNotRecovered();
    TestForbiddenOnAuthenticatedRequestIsRecovered();
    TestFailedRecoveryDeliversTheOriginalRejection();
    TestFailedRecoveryDoesNotResend();
    TestEndSessionWithFalseSuccessKeepsTheSession();
    TestRestoredSessionRecovers();
    TestRecoveryCanBeTurnedOff();
    TestPlayerWithoutCapabilityIsNotRecovered();
    return testing::Report();
}
