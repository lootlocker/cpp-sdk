// Guest auth (T14).
//
// The verification the task asks for: `auth::StartGuestSession` over
// `POST /game/v2/session/guest`, including the guest identifier's reuse across restarts.

#include <lootlocker/auth.h>
#include <lootlocker/client.h>
#include <lootlocker/config.h>
#include <lootlocker/fake_http_transport.h>
#include <lootlocker/platform.h>
#include <lootlocker/request_id.h>
#include <lootlocker/result.h>
#include <lootlocker/session.h>
#include <lootlocker/state_writer.h>
#include <lootlocker/timezone.h>

#include "test_harness.h"

#include <cstdio>
#include <memory>
#include <string>

namespace {

using lootlocker::Client;
using lootlocker::Config;
using lootlocker::ErrorCode;
using lootlocker::FakeHttpTransport;
using lootlocker::GuestSessionInputs;
using lootlocker::IHttpTransport;
using lootlocker::NullStateWriter;
using lootlocker::Platform;
using lootlocker::RequestId;
using lootlocker::Result;
using lootlocker::Session;
using lootlocker::SessionOptionals;

// A scratch file that removes itself.
struct TempFile {
    std::string path;

    explicit TempFile(const char* name)
    {
        path = std::string("test-auth-") + name + ".txt";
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

// A config with no persistence, for the tests that do not care about it.
//
// Without this, a test that does not inject a writer falls back to the default
// `FileStateWriter`, which reads and writes `lootlocker-state.txt` in the working directory -
// so tests leak state into each other and into the developer's checkout. That is exactly
// what happened once: a stale file made a sabotage test pass.
Config MakeConfigWithoutPersistence(std::shared_ptr<NullStateWriter>& keep_alive)
{
    Config config = MakeConfig();
    keep_alive    = std::make_shared<NullStateWriter>();
    config.state_writer = keep_alive;
    return config;
}

// A successful guest session response, as the API sends it.
const char* kSessionBody = R"({
    "session_token": "tok-abc",
    "player_identifier": "pid-1",
    "player_ulid": "01ARZ3NDEKTSV4RRFFQ69G5FAV",
    "public_uid": "ABCD1234",
    "player_name": "Erik",
    "player_id": 9007199254740993,
    "player_created_at": "2026-01-01T00:00:00Z",
    "seen_before": true,
    "check_grant_notifications": false,
    "check_deactivation_notifications": true
})";

struct Fixture {
    std::shared_ptr<FakeHttpTransport> transport;
    std::unique_ptr<Client>            client;

    explicit Fixture(const Config& config_in)
    {
        transport        = std::make_shared<FakeHttpTransport>();
        Config config    = config_in;
        config.transport = transport;
        client.reset(new Client(config));
    }

    const IHttpTransport::Request* Sent() const
    {
        if (transport->Order().empty()) {
            return nullptr;
        }
        return transport->FindRequest(transport->Order().front());
    }
};

// Pulls a string field out of a JSON body. Crude on purpose: the tests assert on the wire
// shape, so parsing it with the SDK's own parser would let a bug hide.
std::string FieldFromBody(const std::string& body, const std::string& key)
{
    const std::string marker = "\"" + key + "\":\"";
    const std::size_t at = body.find(marker);
    if (at == std::string::npos) {
        return std::string();
    }
    const std::size_t start = at + marker.size();
    const std::size_t end   = body.find('"', start);
    if (end == std::string::npos) {
        return std::string();
    }
    return body.substr(start, end - start);
}

// --- the request -----------------------------------------------------------

// The endpoint, method and body are what the API expects.
void TestGuestSessionRequest()
{
    std::shared_ptr<NullStateWriter> keep_alive;
    Fixture f(MakeConfigWithoutPersistence(keep_alive));

    lootlocker::auth::StartGuestSession(*f.client, [](Result<Session>) {});
    f.client->Update();

    const IHttpTransport::Request* sent = f.Sent();
    CHECK(sent != nullptr);
    if (sent == nullptr) {
        return;
    }

    CHECK_EQ(sent->method, "POST");
    CHECK_EQ(sent->url, "https://testdomain.api.lootlocker.com/game/v2/session/guest");

    CHECK(sent->body.find(R"("game_key":"testgamekey")") != std::string::npos);
    CHECK(sent->body.find(R"("game_version":"1.0.0")") != std::string::npos);
    CHECK(sent->body.find(R"("platform":"guest")") != std::string::npos);
    CHECK(!FieldFromBody(sent->body, "player_identifier").empty());
}

// An authentication request is not an authenticated request, so it must not carry a token -
// even when a session from a previous call exists.
void TestTokenIsNotSentOnAuthRequest()
{
    std::shared_ptr<NullStateWriter> keep_alive;
    Fixture f(MakeConfigWithoutPersistence(keep_alive));

    // Establish a session first.
    lootlocker::auth::StartGuestSession(*f.client, [](Result<Session>) {});
    f.client->Update();
    f.transport->Complete(f.transport->Order().front(), 200, kSessionBody);
    f.client->Update();
    CHECK(f.client->HasSession());

    // A second auth request must not carry the token.
    lootlocker::auth::StartGuestSession(*f.client, [](Result<Session>) {});
    f.client->Update();

    const auto order = f.transport->Order();
    CHECK_EQ_INT(static_cast<long long>(order.size()), 2);
    if (order.size() < 2) {
        return;
    }

    const IHttpTransport::Request* second = f.transport->FindRequest(order[1]);
    CHECK(second != nullptr);
    if (second != nullptr) {
        CHECK(!second->headers.Has("x-session-token"));
    }
}

// The optionals are nested under `optionals`, not at the root. The backend's `GuestInput`
// carries `Optionals Optionals` tagged `json:"optionals"`, so a root-level `timezone` is
// silently ignored and the player gets UTC.
void TestOptionalsAreNested()
{
    std::shared_ptr<NullStateWriter> keep_alive;
    Fixture f(MakeConfigWithoutPersistence(keep_alive));

    GuestSessionInputs inputs;
    SessionOptionals optionals;
    optionals.timezone    = "Europe/Stockholm";
    optionals.player_name = "Erik";
    inputs.optionals      = optionals;

    lootlocker::auth::StartGuestSession(*f.client, inputs, [](Result<Session>) {});
    f.client->Update();

    const IHttpTransport::Request* sent = f.Sent();
    CHECK(sent != nullptr);
    if (sent == nullptr) {
        return;
    }

    CHECK(sent->body.find(R"("optionals":{)") != std::string::npos);
    CHECK(sent->body.find(R"("timezone":"Europe/Stockholm")") != std::string::npos);
    CHECK(sent->body.find(R"("player_name":"Erik")") != std::string::npos);

    // And not at the root: `timezone` appears after `optionals` opens.
    const std::size_t optionals_at = sent->body.find(R"("optionals")");
    CHECK(sent->body.find(R"("timezone")") > optionals_at);
}

// The optionals carry the backend's fields, not invented ones.
void TestOptionalsFields()
{
    std::shared_ptr<NullStateWriter> keep_alive;
    Fixture f(MakeConfigWithoutPersistence(keep_alive));

    GuestSessionInputs inputs;
    SessionOptionals optionals;
    optionals.auto_create_profile  = false;
    optionals.check_dlc            = true;
    optionals.referral_code        = "REF123";
    optionals.referral_program_key = "prog";
    inputs.optionals               = optionals;

    lootlocker::auth::StartGuestSession(*f.client, inputs, [](Result<Session>) {});
    f.client->Update();

    const IHttpTransport::Request* sent = f.Sent();
    CHECK(sent != nullptr);
    if (sent == nullptr) {
        return;
    }

    CHECK(sent->body.find(R"("auto_create_profile":false)") != std::string::npos);
    CHECK(sent->body.find(R"("check_dlc":true)") != std::string::npos);
    CHECK(sent->body.find(R"("referral_code":"REF123")") != std::string::npos);
    CHECK(sent->body.find(R"("referral_program_key":"prog")") != std::string::npos);

    // The invented fields are gone.
    CHECK(sent->body.find("locale") == std::string::npos);
    CHECK(sent->body.find("character_name") == std::string::npos);
}

// A field equal to the backend's default is omitted rather than sent.
void TestDefaultsAreOmitted()
{
    std::shared_ptr<NullStateWriter> keep_alive;
    Fixture f(MakeConfigWithoutPersistence(keep_alive));

    GuestSessionInputs inputs;
    inputs.optionals = SessionOptionals();   // all defaults

    lootlocker::auth::StartGuestSession(*f.client, inputs, [](Result<Session>) {});
    f.client->Update();

    const IHttpTransport::Request* sent = f.Sent();
    CHECK(sent != nullptr);
    if (sent == nullptr) {
        return;
    }

    CHECK(sent->body.find("auto_create_profile") == std::string::npos);
    CHECK(sent->body.find("check_dlc") == std::string::npos);
}

// **The SDK sends no timezone unless the caller asked for one** (owner, 2026-12-14).
//
// An earlier version resolved the timezone on every session start, so a game that never
// mentioned a timezone still sent one. Optionals are optional: the backend applies its own
// default (UTC), and the SDK deciding on the caller's behalf is the mistake this test exists
// to prevent.
//
// A caller that wants the SDK's resolution chain calls `ResolveTimezone` itself and puts the
// result in `SessionOptionals::timezone`.
void TestNoTimezoneIsSentUnlessAsked()
{
    std::shared_ptr<NullStateWriter> keep_alive;
    Config config = MakeConfigWithoutPersistence(keep_alive);
    config.timezone = "W. Europe Standard Time";

    Fixture f(config);
    lootlocker::auth::StartGuestSession(*f.client, [](Result<Session>) {});
    f.client->Update();

    const IHttpTransport::Request* sent = f.Sent();
    CHECK(sent != nullptr);
    if (sent != nullptr) {
        // No `optionals` object at all: the caller expressed no opinion.
        CHECK(sent->body.find("optionals") == std::string::npos);
        CHECK(sent->body.find("timezone") == std::string::npos);
    }
}

// A caller that supplies a timezone gets it, normalised to an IANA name.
void TestSuppliedTimezoneIsSent()
{
    std::shared_ptr<NullStateWriter> keep_alive;
    Config config = MakeConfigWithoutPersistence(keep_alive);
    config.timezone = "W. Europe Standard Time";

    Fixture f(config);

    lootlocker::GuestSessionInputs inputs;
    lootlocker::SessionOptionals optionals;
    // **The caller resolves it**, using the public helper - the SDK does not do it for them.
    optionals.timezone = lootlocker::ResolveTimezone(
        config.timezone_provider.lock().get(), config.timezone, config.send_timezone);
    inputs.optionals = optionals;
    lootlocker::auth::StartGuestSession(*f.client, inputs, [](Result<Session>) {});
    f.client->Update();

    const IHttpTransport::Request* sent = f.Sent();
    CHECK(sent != nullptr);
    if (sent != nullptr) {
        CHECK(sent->body.find(R"("timezone":"Europe/Berlin")") != std::string::npos);
    }
}

// `send_timezone = false` sends no timezone at all, which is a different statement from
// "I have no opinion".
void TestSendTimezoneFalse()
{
    std::shared_ptr<NullStateWriter> keep_alive;
    Config config = MakeConfigWithoutPersistence(keep_alive);
    config.send_timezone = false;

    Fixture f(config);
    lootlocker::auth::StartGuestSession(*f.client, [](Result<Session>) {});
    f.client->Update();

    const IHttpTransport::Request* sent = f.Sent();
    CHECK(sent != nullptr);
    if (sent != nullptr) {
        CHECK(sent->body.find("timezone") == std::string::npos);
    }
}

// --- the response ----------------------------------------------------------

void TestSuccessfulSession()
{
    std::shared_ptr<NullStateWriter> keep_alive;
    Fixture f(MakeConfigWithoutPersistence(keep_alive));

    bool    called = false;
    Session received;

    lootlocker::auth::StartGuestSession(*f.client, [&](Result<Session> result) {
        called = true;
        CHECK(result.Ok());
        if (result.Ok()) {
            received = result.Value();
        }
    });

    f.client->Update();
    f.transport->Complete(f.transport->Order().front(), 200, kSessionBody);
    f.client->Update();

    CHECK(called);
    CHECK_EQ(received.session_token, "tok-abc");
    CHECK_EQ(received.player_identifier, "pid-1");
    CHECK_EQ(received.player_ulid, "01ARZ3NDEKTSV4RRFFQ69G5FAV");
    CHECK_EQ(received.public_uid, "ABCD1234");
    CHECK_EQ(received.player_name, "Erik");
    CHECK(received.player_id == 9007199254740993ULL);   // exact, above 2^53
    CHECK(received.seen_before);
    CHECK(!received.check_grant_notifications);

    // **Parsed to UTC epoch seconds, not stored as a string.** 2026-01-01T00:00:00Z is
    // 1767225600. A value that is written but never read back is worse than one that is not
    // written at all, because it looks like it works.
    CHECK(received.player_created_at == 1767225600);

    CHECK(f.client->HasSession());
    CHECK_EQ(f.client->GetSession().session_token, "tok-abc");
}

// A missing required field is a decode error, not a silent default (D23).
void TestMissingRequiredFieldIsAnError()
{
    std::shared_ptr<NullStateWriter> keep_alive;
    Fixture f(MakeConfigWithoutPersistence(keep_alive));

    bool      called = false;
    ErrorCode code   = ErrorCode::None;

    lootlocker::auth::StartGuestSession(*f.client, [&](Result<Session> result) {
        called = true;
        if (!result.Ok()) {
            code = result.Error().code;
        }
    });

    f.client->Update();
    f.transport->Complete(f.transport->Order().front(), 200,
                          R"({"player_identifier":"p","player_ulid":"u","public_uid":"x","player_id":1})");
    f.client->Update();

    CHECK(called);
    CHECK(code == ErrorCode::MalformedResponse);
    CHECK(!f.client->HasSession());
}

// An absent optional field is not an error: an absent name genuinely means "not set".
void TestMissingOptionalFieldIsFine()
{
    std::shared_ptr<NullStateWriter> keep_alive;
    Fixture f(MakeConfigWithoutPersistence(keep_alive));

    bool called = false;
    bool ok     = false;

    lootlocker::auth::StartGuestSession(*f.client, [&](Result<Session> result) {
        called = true;
        ok     = result.Ok();
    });

    f.client->Update();
    f.transport->Complete(f.transport->Order().front(), 200,
                          R"({"session_token":"t","player_identifier":"p","player_ulid":"u",)"
                          R"("public_uid":"x","player_id":1})");
    f.client->Update();

    CHECK(called);
    CHECK(ok);
    CHECK(f.client->HasSession());
    CHECK_EQ(f.client->GetSession().player_name, "");
}

// A 200 with an empty body is a malformed response for a definition whose response carries
// required fields.
void TestEmptyBodyIsNotASuccess()
{
    std::shared_ptr<NullStateWriter> keep_alive;
    Fixture f(MakeConfigWithoutPersistence(keep_alive));

    bool      called = false;
    ErrorCode code   = ErrorCode::None;

    lootlocker::auth::StartGuestSession(*f.client, [&](Result<Session> result) {
        called = true;
        if (!result.Ok()) {
            code = result.Error().code;
        }
    });

    f.client->Update();
    f.transport->Complete(f.transport->Order().front(), 200, "");
    f.client->Update();

    CHECK(called);
    CHECK(code == ErrorCode::MalformedResponse);
    CHECK(!f.client->HasSession());
}

// A present field of the wrong type says so, rather than claiming it is missing.
void TestWrongTypeMessage()
{
    std::shared_ptr<NullStateWriter> keep_alive;
    Fixture f(MakeConfigWithoutPersistence(keep_alive));

    std::string message;

    lootlocker::auth::StartGuestSession(*f.client, [&](Result<Session> result) {
        if (!result.Ok()) {
            message = result.Error().message;
        }
    });

    f.client->Update();
    f.transport->Complete(f.transport->Order().front(), 200,
                          R"({"session_token":42,"player_identifier":"p","player_ulid":"u",)"
                          R"("public_uid":"x","player_id":1})");
    f.client->Update();

    CHECK(message.find("non-string") != std::string::npos);
    CHECK(message.find("missing") == std::string::npos);
}

// --- identifier reuse across restarts --------------------------------------

// The whole point of guest auth: the same identifier on the next launch, so the player is
// the same account.
//
// The writer is held in a named `shared_ptr` in each scope, not assigned as a temporary:
// `Config` holds a `weak_ptr`, so a temporary expires before the client is constructed and
// the SDK silently falls back to the default file - which would make this test pass for the
// wrong reason.
// **A staged identifier is adopted by the first start of the next run** (T9h).
//
// The slot exists for crash recovery: a process that died between sending and receiving
// leaves the identifier staged, and the next run adopts it rather than orphaning the account
// the server created. That is the one case where a start with no identifier does not create a
// new account.
//
// **Only the first start adopts it.** A second start in the same client instance generates a
// fresh identifier, because the slot looks identical whether a previous run was interrupted
// or a request is in flight right now - and only the client knows which.
void TestStagedIdentifierIsAdoptedByTheNextRun()
{
    TempFile file("reuse");

    std::string first_identifier;

    {
        std::shared_ptr<lootlocker::FileStateWriter> writer =
            std::make_shared<lootlocker::FileStateWriter>(file.path);

        Config config = MakeConfig();
        config.state_writer = writer;

        Fixture f(config);
        lootlocker::auth::StartGuestSession(*f.client, [](Result<Session>) {});
        f.client->Update();

        const IHttpTransport::Request* sent = f.Sent();
        CHECK(sent != nullptr);
        if (sent != nullptr) {
            first_identifier = FieldFromBody(sent->body, "player_identifier");
        }
        CHECK(!first_identifier.empty());

        // **The response never arrives**, as if the process died here. The slot still holds
        // the identifier, which is what the next run recovers.
    }

    // A new client, as if the game restarted, reading the same file.
    {
        std::shared_ptr<lootlocker::FileStateWriter> writer =
            std::make_shared<lootlocker::FileStateWriter>(file.path);

        Config config = MakeConfig();
        config.state_writer = writer;

        Fixture f(config);
        lootlocker::auth::StartGuestSession(*f.client, [](Result<Session>) {});
        f.client->Update();

        const IHttpTransport::Request* sent = f.Sent();
        CHECK(sent != nullptr);
        if (sent != nullptr) {
            CHECK_EQ(FieldFromBody(sent->body, "player_identifier"), first_identifier);
        }
    }
}

// **A second start in the same run does not adopt the slot.** It looks identical to an
// interrupted run, and only the client can tell them apart.
void TestSecondStartInTheSameRunDoesNotAdoptTheSlot()
{
    TempFile file("second");

    std::shared_ptr<lootlocker::FileStateWriter> writer =
        std::make_shared<lootlocker::FileStateWriter>(file.path);

    Config config = MakeConfig();
    config.state_writer = writer;

    Fixture f(config);

    lootlocker::auth::StartGuestSession(*f.client, [](Result<Session>) {});
    f.client->Update();
    lootlocker::auth::StartGuestSession(*f.client, [](Result<Session>) {});
    f.client->Update();

    const std::deque<IHttpTransport::TransferId>& order = f.transport->Order();
    CHECK_EQ_INT(static_cast<long long>(order.size()), 2);
    if (order.size() != 2) {
        return;
    }

    const std::string first =
        FieldFromBody(f.transport->FindRequest(order[0])->body, "player_identifier");
    const std::string second =
        FieldFromBody(f.transport->FindRequest(order[1])->body, "player_identifier");

    CHECK(!first.empty());
    CHECK(!second.empty());
    CHECK(first != second);
}

// **Two overlapping guest starts each keep their own identifier** (T9h).
//
// The bug this covers: the identifier used to be staged under one client-wide key and
// consumed by `SetSession` from whatever was there when a response arrived. With two starts
// in flight, the first response consumed the *second* call's identifier, and the second
// response found nothing - so one player was recorded under the other's identifier, and the
// next launch re-authenticated as the wrong account.
//
// The fix carries the identifier on the request and passes it to `SetSession`, so the
// response is joined to the identifier that was actually sent.
//
// **The responses are completed out of order on purpose.** Completing them in order would
// pass even with the shared slot, because the slot would happen to hold the right value.
void TestOverlappingGuestStartsKeepTheirOwnIdentifiers()
{
    TempFile file("overlap");

    std::shared_ptr<lootlocker::FileStateWriter> writer =
        std::make_shared<lootlocker::FileStateWriter>(file.path);

    Config config = MakeConfig();
    config.state_writer = writer;

    Fixture f(config);

    // Two starts, both in flight before either response arrives.
    lootlocker::auth::StartGuestSession(*f.client, [](Result<Session>) {});
    f.client->Update();
    lootlocker::auth::StartGuestSession(*f.client, [](Result<Session>) {});
    f.client->Update();

    const std::deque<IHttpTransport::TransferId>& order = f.transport->Order();
    CHECK_EQ_INT(static_cast<long long>(order.size()), 2);
    if (order.size() != 2) {
        return;
    }

    const std::string first_identifier =
        FieldFromBody(f.transport->FindRequest(order[0])->body, "player_identifier");
    const std::string second_identifier =
        FieldFromBody(f.transport->FindRequest(order[1])->body, "player_identifier");

    CHECK(!first_identifier.empty());
    CHECK(!second_identifier.empty());
    CHECK(first_identifier != second_identifier);

    // **The second response arrives first.** With a shared slot this is where the crossing
    // happens: the slot holds the second identifier, and the first response would consume it.
    f.transport->Complete(order[1], 200, kSessionBody);
    f.client->Update();

    // The second player is recorded under the identifier it actually sent.
    CHECK(f.client->GetGuestIdentifier("01ARZ3NDEKTSV4RRFFQ69G5FAV").has_value());
    if (f.client->GetGuestIdentifier("01ARZ3NDEKTSV4RRFFQ69G5FAV").has_value()) {
        CHECK_EQ(*f.client->GetGuestIdentifier("01ARZ3NDEKTSV4RRFFQ69G5FAV"),
                 second_identifier);
    }

    // Now the first response, for a different player.
    const char* kSecondPlayerBody = R"({
        "session_token": "tok-def",
        "player_identifier": "pid-2",
        "player_ulid": "01ARZ3NDEKTSV4RRFFQ69G5FAW",
        "public_uid": "EFGH5678",
        "player_name": "Second",
        "player_id": 9007199254740994,
        "player_created_at": "2026-01-01T00:00:00Z",
        "seen_before": false,
        "check_grant_notifications": false
    })";
    f.transport->Complete(order[0], 200, kSecondPlayerBody);
    f.client->Update();

    // **The first player keeps the identifier it sent**, not the second one's.
    CHECK(f.client->GetGuestIdentifier("01ARZ3NDEKTSV4RRFFQ69G5FAW").has_value());
    if (f.client->GetGuestIdentifier("01ARZ3NDEKTSV4RRFFQ69G5FAW").has_value()) {
        CHECK_EQ(*f.client->GetGuestIdentifier("01ARZ3NDEKTSV4RRFFQ69G5FAW"),
                 first_identifier);
    }
}

// The staging identifier is consumed once a session arrives, so a second guest start creates
// a new account rather than silently logging back in as the first player.
//
// **This is the test the first version was missing.** The key was copied into the record but
// never erased, so `ResolveGuestIdentifier` read the same value on the next start and two
// local guests could never coexist.
void TestStagingIdentifierIsConsumed()
{
    TempFile file("consume");

    std::shared_ptr<lootlocker::FileStateWriter> writer =
        std::make_shared<lootlocker::FileStateWriter>(file.path);

    Config config = MakeConfig();
    config.state_writer = writer;

    Fixture f(config);
    lootlocker::auth::StartGuestSession(*f.client, [](Result<Session>) {});
    f.client->Update();

    const IHttpTransport::Request* sent = f.Sent();
    CHECK(sent != nullptr);
    if (sent == nullptr) {
        return;
    }
    const std::string first_identifier = FieldFromBody(sent->body, "player_identifier");
    CHECK(!first_identifier.empty());

    // Before the response, the identifier is staged - a crash here must not orphan the
    // account the server is about to create.
    CHECK(writer->Has("lootlocker_guest_identifier"));

    f.transport->Complete(f.transport->Order().front(), 200, kSessionBody);
    f.client->Update();

    // After the session arrives it has moved into the record and the slot is empty.
    CHECK(!writer->Has("lootlocker_guest_identifier"));

    // A second start therefore generates a fresh identifier rather than reusing the first.
    lootlocker::auth::StartGuestSession(*f.client, [](Result<Session>) {});
    f.client->Update();

    // `Sent()` returns the first request, so the second one is looked up by its own id.
    const std::deque<IHttpTransport::TransferId>& order = f.transport->Order();
    CHECK_EQ_INT(static_cast<long long>(order.size()), 2);
    if (order.size() != 2) {
        return;
    }
    const IHttpTransport::Request* second = f.transport->FindRequest(order[1]);
    CHECK(second != nullptr);
    if (second != nullptr) {
        CHECK(FieldFromBody(second->body, "player_identifier") != first_identifier);
    }
}

// An explicit identifier wins over the persisted one, and is persisted itself.
void TestExplicitIdentifierWinsAndPersists()
{
    TempFile file("explicit");

    std::shared_ptr<lootlocker::FileStateWriter> writer =
        std::make_shared<lootlocker::FileStateWriter>(file.path);

    Config config = MakeConfig();
    config.state_writer = writer;

    {
        Fixture f(config);

        GuestSessionInputs inputs;
        inputs.guest_identifier = std::string("chosen-by-the-game");

        lootlocker::auth::StartGuestSession(*f.client, inputs, [](Result<Session>) {});
        f.client->Update();

        const IHttpTransport::Request* sent = f.Sent();
        CHECK(sent != nullptr);
        if (sent != nullptr) {
            CHECK_EQ(FieldFromBody(sent->body, "player_identifier"), "chosen-by-the-game");
        }
    }

    // A second launch, with no explicit identifier: **the staged one is adopted**, because
    // the first run never confirmed a session - the slot is only cleared on success.
    std::shared_ptr<lootlocker::FileStateWriter> reopened =
        std::make_shared<lootlocker::FileStateWriter>(file.path);

    Config second = MakeConfig();
    second.state_writer = reopened;

    Fixture f(second);
    lootlocker::auth::StartGuestSession(*f.client, [](Result<Session>) {});
    f.client->Update();

    const IHttpTransport::Request* sent = f.Sent();
    CHECK(sent != nullptr);
    if (sent != nullptr) {
        CHECK_EQ(FieldFromBody(sent->body, "player_identifier"), "chosen-by-the-game");
    }
}

// With no persistence, every launch generates a new identifier - which is the documented
// cost of a `NullStateWriter`.
void TestNullWriterGeneratesNewIdentifierEachTime()
{
    std::string first;
    std::string second;

    for (std::string* out : {&first, &second}) {
        std::shared_ptr<NullStateWriter> writer = std::make_shared<NullStateWriter>();

        Config config = MakeConfig();
        config.state_writer = writer;

        Fixture f(config);
        lootlocker::auth::StartGuestSession(*f.client, [](Result<Session>) {});
        f.client->Update();

        const IHttpTransport::Request* sent = f.Sent();
        CHECK(sent != nullptr);
        if (sent != nullptr) {
            *out = FieldFromBody(sent->body, "player_identifier");
        }
    }

    CHECK(!first.empty());
    CHECK(!second.empty());
    CHECK(first != second);
}

// --- platform --------------------------------------------------------------

void TestPlatformNames()
{
    CHECK_EQ(lootlocker::ToString(Platform::Guest), "guest");
    CHECK_EQ(lootlocker::ToString(Platform::WhiteLabel), "white_label_login");
    CHECK_EQ(lootlocker::ToString(Platform::PlayStationNetwork), "psn");
    CHECK_EQ(lootlocker::ToString(Platform::NintendoSwitch), "nintendo_switch");

    Platform parsed = Platform::None;
    CHECK(lootlocker::TryParsePlatform("steam", parsed));
    CHECK(parsed == Platform::Steam);

    // An unknown name is a contract change, not a missing value.
    CHECK(!lootlocker::TryParsePlatform("not_a_platform", parsed));
}

// A 204 is also gated on the definition's flag. Gating only the empty-body case left a hole:
// a 204 from an endpoint whose response carries required fields would still become an
// all-default `Session`.
void TestNoContentIsNotASuccessForRequiredResponse()
{
    std::shared_ptr<NullStateWriter> keep_alive;
    Fixture f(MakeConfigWithoutPersistence(keep_alive));

    bool      called = false;
    ErrorCode code   = ErrorCode::None;

    lootlocker::auth::StartGuestSession(*f.client, [&](Result<Session> result) {
        called = true;
        if (!result.Ok()) {
            code = result.Error().code;
        }
    });

    f.client->Update();
    f.transport->Complete(f.transport->Order().front(), 204, "");
    f.client->Update();

    CHECK(called);
    CHECK(code == ErrorCode::MalformedResponse);
    CHECK(!f.client->HasSession());
}

// **The OS timezone is not consulted on a session start** (owner, 2026-12-14). It is
// available through `ResolveTimezone` for a caller that wants it, but the SDK does not decide
// to send one.
void TestSystemTimezoneIsNotSentAutomatically()
{
    std::shared_ptr<NullStateWriter> keep_alive;
    Fixture f(MakeConfigWithoutPersistence(keep_alive));

    lootlocker::auth::StartGuestSession(*f.client, [](Result<Session>) {});
    f.client->Update();

    const IHttpTransport::Request* sent = f.Sent();
    CHECK(sent != nullptr);
    if (sent == nullptr) {
        return;
    }

    CHECK(sent->body.find("timezone") == std::string::npos);
}

// **An injected provider is used when the caller asks for a timezone**, and not otherwise.
// The provider is a seam for `ResolveTimezone`, not something the SDK consults on its own.
void TestInjectedProviderIsUsedWhenAsked()
{
    std::shared_ptr<NullStateWriter> keep_alive;
    Config config = MakeConfigWithoutPersistence(keep_alive);

    struct FixedProvider : lootlocker::TimezoneProvider {
        std::string GetTimezone() override { return "Asia/Tokyo"; }
    };
    std::shared_ptr<FixedProvider> provider = std::make_shared<FixedProvider>();
    config.timezone_provider = provider;

    Fixture f(config);

    lootlocker::GuestSessionInputs inputs;
    lootlocker::SessionOptionals optionals;
    optionals.timezone = lootlocker::ResolveTimezone(
        config.timezone_provider.lock().get(), config.timezone, config.send_timezone);
    inputs.optionals = optionals;

    lootlocker::auth::StartGuestSession(*f.client, inputs, [](Result<Session>) {});
    f.client->Update();

    const IHttpTransport::Request* sent = f.Sent();
    CHECK(sent != nullptr);
    if (sent != nullptr) {
        CHECK_EQ(FieldFromBody(sent->body, "timezone"), "Asia/Tokyo");
    }
}

// --- the client accessors --------------------------------------------------

void TestSessionAccessors()
{
    std::shared_ptr<NullStateWriter> keep_alive;
    Client client(MakeConfigWithoutPersistence(keep_alive));

    CHECK(!client.HasSession());

    Session session;
    session.session_token = "t";
    client.SetSession(session);

    CHECK(client.HasSession());
    CHECK_EQ(client.GetSession().session_token, "t");

    client.ClearSession();
    CHECK(!client.HasSession());
}

// The task's stated verification: the typed wrapper returns the id the executor assigned.
void TestReturnsExecutorId()
{
    std::shared_ptr<NullStateWriter> keep_alive;
    Fixture f(MakeConfigWithoutPersistence(keep_alive));

    const RequestId returned =
        lootlocker::auth::StartGuestSession(*f.client, [](Result<Session>) {});

    CHECK(returned.IsValid());
}

} // namespace

int main()
{
    TestGuestSessionRequest();
    TestTokenIsNotSentOnAuthRequest();
    TestOptionalsAreNested();
    TestOptionalsFields();
    TestDefaultsAreOmitted();
    TestNoTimezoneIsSentUnlessAsked();
    TestSuppliedTimezoneIsSent();
    TestSendTimezoneFalse();
    TestSuccessfulSession();
    TestMissingRequiredFieldIsAnError();
    TestMissingOptionalFieldIsFine();
    TestEmptyBodyIsNotASuccess();
    TestNoContentIsNotASuccessForRequiredResponse();
    TestWrongTypeMessage();
    TestSystemTimezoneIsNotSentAutomatically();
    TestInjectedProviderIsUsedWhenAsked();
    TestStagedIdentifierIsAdoptedByTheNextRun();
    TestSecondStartInTheSameRunDoesNotAdoptTheSlot();
    TestOverlappingGuestStartsKeepTheirOwnIdentifiers();
    TestStagingIdentifierIsConsumed();
    TestExplicitIdentifierWinsAndPersists();
    TestNullWriterGeneratesNewIdentifierEachTime();
    TestPlatformNames();
    TestSessionAccessors();
    TestReturnsExecutorId();
    return testing::Report();
}
