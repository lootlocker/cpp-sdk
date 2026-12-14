// Steam auth (T16).
//
// The verification the task asks for: `POST /game/session/steam` with an opaque ticket, the
// `game_api_key` field rather than `game_key`, and the optional app ID being omitted rather
// than sent empty.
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

Config MakeConfig()
{
    Config config;
    config.domain_key   = "testdomain";
    // **`game_api_key`, not `game_key`.** Steam is the path that takes the API key, and a
    // Steam-only configuration has `game_key` empty. A test that populated `game_key` would
    // pass while the real configuration sent an empty key - which is exactly what happened.
    config.game_api_key = "testgamekey";
    config.game_version = "1.0.0";
    return config;
}

const char* kSessionBody = R"({
    "session_token": "steam-token-abc",
    "player_identifier": "76561198000000000",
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

// --- the request -----------------------------------------------------------

// The endpoint, method and body are what the API expects.
void TestSteamRequestShape()
{
    Fixture f(MakeConfig());

    lootlocker::auth::StartSteamSession(*f.client, "ticket-abc", [](Result<Session>) {});
    f.client->Update();

    CHECK(f.SentCount() == 1);
    const IHttpTransport::Request* sent = f.Sent(0);
    CHECK(sent != nullptr);
    if (sent == nullptr) {
        return;
    }

    CHECK(sent->method == "POST");
    CHECK(sent->url.find("/game/session/steam") != std::string::npos);

    // **`game_api_key`, not `game_key`.** Steam is the path that takes the API key; guest and
    // white label take `game_key`. The difference is real and is in the OAS.
    CHECK(sent->body.find(R"("game_api_key":"testgamekey")") != std::string::npos);
    CHECK(sent->body.find(R"("game_key")") == std::string::npos);
    CHECK(sent->body.find(R"("steam_ticket":"ticket-abc")") != std::string::npos);
    CHECK(sent->body.find(R"("game_version":"1.0.0")") != std::string::npos);
}

// **No app ID means the field is absent, not empty.** The backend distinguishes "no app ID
// given" from "an app ID that matches nothing", and an empty string is the second.
void TestSteamOmitsAnAbsentAppId()
{
    Fixture f(MakeConfig());

    lootlocker::auth::StartSteamSession(*f.client, "ticket-abc", [](Result<Session>) {});
    f.client->Update();

    const IHttpTransport::Request* sent = f.Sent(0);
    CHECK(sent != nullptr);
    if (sent == nullptr) {
        return;
    }

    CHECK(sent->body.find("steam_app_id") == std::string::npos);
}

// An app ID that is supplied is sent.
void TestSteamSendsASuppliedAppId()
{
    Fixture f(MakeConfig());

    lootlocker::auth::StartSteamSession(*f.client, "ticket-abc", "480",
                                        [](Result<Session>) {});
    f.client->Update();

    const IHttpTransport::Request* sent = f.Sent(0);
    CHECK(sent != nullptr);
    if (sent == nullptr) {
        return;
    }

    CHECK(sent->body.find(R"("steam_app_id":"480")") != std::string::npos);
}

// **The request carries no session token.** An authentication request is not an
// authenticated request, and a stale token from a previous session has no business on it.
void TestSteamCarriesNoSessionToken()
{
    Fixture f(MakeConfig());

    Session existing;
    existing.session_token = "stale-token";
    existing.player_ulid   = "01ARZ3NDEKTSV4RRFFQ69G5FAV";
    f.client->SetSession(existing);

    lootlocker::auth::StartSteamSession(*f.client, "ticket-abc", [](Result<Session>) {});
    f.client->Update();

    const IHttpTransport::Request* sent = f.Sent(0);
    CHECK(sent != nullptr);
    if (sent == nullptr) {
        return;
    }

    std::string token;
    CHECK(!sent->headers.Get("x-session-token", token));
}

// A successful session is stored, so subsequent calls carry the token.
void TestSteamStoresTheSession()
{
    Fixture f(MakeConfig());

    bool called = false;
    bool ok     = false;
    lootlocker::auth::StartSteamSession(*f.client, "ticket-abc", [&](Result<Session> r) {
        called = true;
        ok     = r.Ok();
    });
    f.client->Update();

    f.Complete(0, 200, kSessionBody);
    f.client->Update();

    CHECK(called);
    CHECK(ok);
    CHECK(f.client->HasSession());
    if (f.client->HasSession()) {
        CHECK(f.client->GetSession().session_token == "steam-token-abc");
    }
}

} // namespace

int main()
{
    TestSteamRequestShape();
    TestSteamOmitsAnAbsentAppId();
    TestSteamSendsASuppliedAppId();
    TestSteamCarriesNoSessionToken();
    TestSteamStoresTheSession();
    return testing::Report();
}
