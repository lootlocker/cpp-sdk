// White label auth (T15).
//
// The verification the task asks for: the two-step login (white-label token, then the
// exchange), the `domain-key` and `is-development` headers on the login path only, and that
// the white-label token is never sent as `x-session-token`.
//
// **Every assertion is on the wire.** A test that reads a constant agrees with the constant,
// including when the constant is wrong - which has bitten this repo three times.

#include <lootlocker/auth.h>
#include <lootlocker/client.h>
#include <lootlocker/config.h>
#include <lootlocker/fake_http_transport.h>
#include <lootlocker/result.h>
#include <lootlocker/session.h>
#include <lootlocker/state_writer.h>

#include "test_harness.h"

#include <cstdio>
#include <memory>
#include <string>

namespace {

using lootlocker::Client;
using lootlocker::Config;
using lootlocker::FakeHttpTransport;
using lootlocker::IHttpTransport;
using lootlocker::NullStateWriter;
using lootlocker::Result;
using lootlocker::Session;
using lootlocker::WhiteLabelCredentials;
using lootlocker::WhiteLabelSession;

Config MakeConfig()
{
    Config config;
    config.domain_key     = "testdomain";
    config.game_api_key       = "testgamekey";
    config.game_version   = "1.0.0";
    config.is_development = false;
    return config;
}

// The white-label login response. **`session_token` here is the white-label token**, not the
// game session token - the whole point of the two-step flow.
const char* kLoginBody = R"({
    "session_token": "wl-token-abc",
    "user": { "id": 7, "email": "player@example.com" }
})";

// The exchange response: a real LootLocker session.
const char* kSessionBody = R"({
    "session_token": "game-token-xyz",
    "player_identifier": "player@example.com",
    "player_ulid": "01ARZ3NDEKTSV4RRFFQ69G5FAV",
    "public_uid": "ABCD1234",
    "player_name": "Erik",
    "player_id": 9007199254740993,
    "player_created_at": "2026-01-01T00:00:00Z",
    "seen_before": true,
    "check_grant_notifications": false
})";

struct Fixture {
    std::shared_ptr<FakeHttpTransport> transport;
    std::shared_ptr<NullStateWriter>   writer;
    std::unique_ptr<Client>            client;

    explicit Fixture(const Config& config_in)
    {
        transport           = std::make_shared<FakeHttpTransport>();
        writer              = std::make_shared<NullStateWriter>();
        Config config       = config_in;
        config.transport    = transport;
        config.state_writer = writer;
        client.reset(new Client(config));
    }

    const IHttpTransport::Request* Sent(std::size_t index) const
    {
        const auto order = transport->Order();
        if (index >= order.size()) {
            return nullptr;
        }
        return transport->FindRequest(order[index]);
    }

    std::size_t SentCount() const { return transport->Order().size(); }

    void Complete(std::size_t index, int status, const std::string& body)
    {
        const auto order = transport->Order();
        if (index < order.size()) {
            transport->Complete(order[index], status, body);
        }
    }
};

WhiteLabelCredentials MakeCredentials()
{
    WhiteLabelCredentials creds;
    creds.email    = "player@example.com";
    creds.password = "hunter2";
    return creds;
}

// --- the login step --------------------------------------------------------

// The login goes to `/white-label-login/login` with the domain headers, and carries the
// credentials.
void TestLoginRequestShape()
{
    Fixture f(MakeConfig());

    lootlocker::auth::LogInWhiteLabel(*f.client, MakeCredentials(),
                                      [](Result<Session>) {});
    f.client->Update();

    CHECK(f.SentCount() == 1);
    const IHttpTransport::Request* sent = f.Sent(0);
    CHECK(sent != nullptr);
    if (sent == nullptr) {
        return;
    }

    CHECK(sent->method == "POST");
    CHECK(sent->url.find("/white-label-login/login") != std::string::npos);

    // **The two headers the backend's `WhiteLabelLoginAuth` filter requires.** Without
    // `domain-key` it rejects with a 403 before the handler runs.
    std::string domain_key;
    CHECK(sent->headers.Get("domain-key", domain_key));
    CHECK(domain_key == "testdomain");

    std::string is_dev;
    CHECK(sent->headers.Get("is-development", is_dev));
    CHECK(is_dev == "true");

    CHECK(sent->body.find("player@example.com") != std::string::npos);
    CHECK(sent->body.find("hunter2") != std::string::npos);
}

// **The login request carries no session token.** An authentication request is not an
// authenticated request, and a stale token from a previous session has no business on it.
void TestLoginCarriesNoSessionToken()
{
    Fixture f(MakeConfig());

    // Establish a session first, so there is a token that could wrongly be attached.
    Session existing;
    existing.session_token = "stale-token";
    existing.player_ulid   = "01ARZ3NDEKTSV4RRFFQ69G5FAV";
    f.client->SetSession(existing);

    lootlocker::auth::LogInWhiteLabel(*f.client, MakeCredentials(),
                                      [](Result<Session>) {});
    f.client->Update();

    const IHttpTransport::Request* sent = f.Sent(0);
    CHECK(sent != nullptr);
    if (sent == nullptr) {
        return;
    }

    std::string token;
    CHECK(!sent->headers.Get("x-session-token", token));
}

// --- the exchange step -----------------------------------------------------

// **The two-step flow: the login's token is exchanged for a session.** The exchange is a
// second request, and it carries the white-label token in the body rather than as a header.
void TestLoginExchangesTheTokenForASession()
{
    Fixture f(MakeConfig());

    bool called = false;
    bool ok     = false;
    lootlocker::auth::LogInWhiteLabel(*f.client, MakeCredentials(),
                                      [&](Result<Session> r) {
                                          called = true;
                                          ok     = r.Ok();
                                      });
    f.client->Update();

    // The login succeeded, so the exchange is queued.
    f.Complete(0, 200, kLoginBody);
    f.client->Update();
    f.client->Update();

    CHECK(f.SentCount() == 2);
    const IHttpTransport::Request* exchange = f.Sent(1);
    CHECK(exchange != nullptr);
    if (exchange == nullptr) {
        return;
    }

    CHECK(exchange->method == "POST");
    CHECK(exchange->url.find("/game/v2/session/white-label") != std::string::npos);

    // The white-label token travels in the body, not as `x-session-token`.
    CHECK(exchange->body.find("wl-token-abc") != std::string::npos);
    std::string token;
    CHECK(!exchange->headers.Get("x-session-token", token));

    // **No `domain-key` on the exchange.** It is a game API call, identified by the key in
    // the body; only the `/white-label-login/*` family reads the domain header.
    std::string domain_key;
    CHECK(!exchange->headers.Get("domain-key", domain_key));

    f.Complete(1, 200, kSessionBody);
    f.client->Update();

    CHECK(called);
    CHECK(ok);

    // The session is stored, so subsequent calls carry the game token.
    CHECK(f.client->HasSession());
    if (f.client->HasSession()) {
        CHECK(f.client->GetSession().session_token == "game-token-xyz");
    }
}

// **A failed login does not attempt the exchange.** There is no token to exchange, and a
// second request would be a call the server cannot answer.
void TestFailedLoginDoesNotExchange()
{
    Fixture f(MakeConfig());

    bool called = false;
    lootlocker::ErrorCode code = lootlocker::ErrorCode::None;
    lootlocker::auth::LogInWhiteLabel(*f.client, MakeCredentials(),
                                      [&](Result<Session> r) {
                                          called = true;
                                          code   = r.Error().code;
                                      });
    f.client->Update();

    f.Complete(0, 400, R"({"message":"invalid credentials"})");
    f.client->Update();
    f.client->Update();

    CHECK(called);
    CHECK(code != lootlocker::ErrorCode::None);

    // One request only: the login. No exchange.
    CHECK(f.SentCount() == 1);
    CHECK(!f.client->HasSession());
}

// **The login's own error is delivered, not replaced.** A wrong password is a 400 with the
// server's message, and substituting a generic failure would hide what the server said.
void TestLoginFailureKeepsTheServerMessage()
{
    Fixture f(MakeConfig());

    std::string body;
    lootlocker::auth::LogInWhiteLabel(*f.client, MakeCredentials(),
                                      [&](Result<Session> r) { body = r.RawBody(); });
    f.client->Update();

    f.Complete(0, 400, R"({"message":"invalid credentials"})");
    f.client->Update();
    f.client->Update();

    CHECK(body.find("invalid credentials") != std::string::npos);
}

// --- sign up ---------------------------------------------------------------

// Sign-up goes to `/white-label-login/sign-up` with the same domain headers.
void TestSignUpRequestShape()
{
    Fixture f(MakeConfig());

    lootlocker::auth::SignUpWhiteLabel(*f.client, MakeCredentials(),
                                       [](Result<WhiteLabelSession>) {});
    f.client->Update();

    const IHttpTransport::Request* sent = f.Sent(0);
    CHECK(sent != nullptr);
    if (sent == nullptr) {
        return;
    }

    CHECK(sent->method == "POST");
    CHECK(sent->url.find("/white-label-login/sign-up") != std::string::npos);

    std::string domain_key;
    CHECK(sent->headers.Get("domain-key", domain_key));
    CHECK(domain_key == "testdomain");

    CHECK(sent->body.find("player@example.com") != std::string::npos);
}

// **An empty 200 is a malformed response, not a successful sign-up.** `Send` used to treat
// any empty body as success, so an empty 200 reached `NormalizeResponse` as
// `already_exists == false` and was reported as a sign-up that happened. Only a 204 is the
// documented empty success.
void TestEmptyTwoHundredIsMalformed()
{
    Fixture f(MakeConfig());

    bool called = false;
    bool ok     = true;
    lootlocker::auth::SignUpWhiteLabel(*f.client, MakeCredentials(),
                                       [&](Result<WhiteLabelSession> r) {
                                           called = true;
                                           ok     = r.Ok();
                                       });
    f.client->Update();

    f.Complete(0, 200, "");
    f.client->Update();

    CHECK(called);
    CHECK(!ok);
}
// **A 204 means "that email is already registered", and is delivered as a failure.** The
// backend answers 204 rather than an error, so without this the caller would be told the
// account was created when it was not - and the next login would be the first time they
// learned otherwise.
void TestNoContentMeansAlreadyRegistered()
{
    Fixture f(MakeConfig());

    bool called = false;
    bool ok     = true;
    std::string message;
    lootlocker::auth::SignUpWhiteLabel(*f.client, MakeCredentials(),
                                       [&](Result<WhiteLabelSession> r) {
                                           called  = true;
                                           ok      = r.Ok();
                                           message = r.Error().message;
                                       });
    f.client->Update();

    f.Complete(0, 204, "");
    f.client->Update();

    CHECK(called);
    CHECK(!ok);
    CHECK(message.find("already registered") != std::string::npos);
}

} // namespace

int main()
{
    TestLoginRequestShape();
    TestLoginCarriesNoSessionToken();
    TestLoginExchangesTheTokenForASession();
    TestFailedLoginDoesNotExchange();
    TestLoginFailureKeepsTheServerMessage();
    TestSignUpRequestShape();
    TestEmptyTwoHundredIsMalformed();
    TestNoContentMeansAlreadyRegistered();
    return testing::Report();
}
