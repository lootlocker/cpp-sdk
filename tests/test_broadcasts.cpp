// Broadcasts (T17).
//
// **Every assertion here is on the wire, not on a helper.** The request the
// `FakeHttpTransport` actually received is what is checked - path, method, query string,
// headers - because a test that asserts on a constant agrees with the constant, including
// when the constant is wrong. That has bitten this repository three times.
//
// The other half of the task is the facade: `Player::GetBroadcastsFacade()` was declared and
// never defined, so an adopter calling it got a link error. The tests below reach the endpoint
// through a `Player` for that reason, not because it is convenient.

#include <lootlocker/broadcasts.h>
#include <lootlocker/client.h>
#include <lootlocker/config.h>
#include <lootlocker/fake_http_transport.h>
#include <lootlocker/player.h>
#include <lootlocker/request_id.h>
#include <lootlocker/result.h>
#include <lootlocker/session.h>
#include <lootlocker/state_writer.h>

#include "test_harness.h"

#include <cstdio>
#include <memory>
#include <string>
#include <vector>

namespace {

using lootlocker::Broadcast;
using lootlocker::BroadcastsFacade;
using lootlocker::Client;
using lootlocker::Config;
using lootlocker::ErrorCode;
using lootlocker::FakeHttpTransport;
using lootlocker::IHttpTransport;
using lootlocker::NullStateWriter;
using lootlocker::Optional;
using lootlocker::Player;
using lootlocker::RequestId;
using lootlocker::Result;

const char* kPlayerUlid = "01ARZ3NDEKTSV4RRFFQ69G5FAV";

Config MakeConfig(std::shared_ptr<NullStateWriter>& keep_alive)
{
    Config config;
    config.domain_key   = "testdomain";
    config.game_api_key     = "testgamekey";
    config.game_version = "1.0.0";

    // **A `NullStateWriter`, not the default `FileStateWriter`.** The default reads and
    // writes `lootlocker-state.txt` in the working directory, so tests leak state into each
    // other and into the developer's checkout. That is exactly what happened once already: a
    // stale file made a sabotage test pass.
    keep_alive          = std::make_shared<NullStateWriter>();
    config.state_writer = keep_alive;
    return config;
}

// A response in the shape the backend actually sends: `{"broadcasts": [...]}`, each broadcast
// with `id`, `name`, `game_name`, `games`, `publication_settings` and `languages`, and each
// language with `language_code` and `localizations` as an array of `{key, value}`.
const char* kBroadcastsBody = R"({
    "broadcasts": [
        {
            "id": "01JQZ8Z8Z8Z8Z8Z8Z8Z8Z8Z8Z8",
            "name": "welcome-back",
            "game_name": "Test Game",
            "games": [{"id": 1234, "name": "Test Game"}],
            "publication_settings": [
                {"id": 7, "start": "2026-01-01T00:00:00Z", "end": null, "tz": "Europe/Stockholm"}
            ],
            "languages": [
                {
                    "language_code": "en",
                    "localizations": [
                        {"key": "ll.headline", "value": "Welcome back"},
                        {"key": "ll.body", "value": "Here is what is new"},
                        {"key": "ll.image_url", "value": "https://cdn.example/banner.png"},
                        {"key": "ll.action", "value": "open_store"},
                        {"key": "ll.action_name", "value": "Open the store"},
                        {"key": "custom.badge", "value": "new"}
                    ]
                }
            ]
        }
    ]
})";

struct Fixture {
    std::shared_ptr<FakeHttpTransport> transport;
    std::shared_ptr<NullStateWriter>   writer;
    std::unique_ptr<Client>            client;

    Fixture()
    {
        transport        = std::make_shared<FakeHttpTransport>();
        Config config    = MakeConfig(writer);
        config.transport = transport;
        client.reset(new Client(config));
    }

    // A player with a live session, so the request carries `x-session-token`.
    //
    // **Through `SetSession` then `RestoreSession`, not a hand-built `Player`.** The
    // constructor is private and only `Client` may call it, which is the design: only the
    // client knows which ULIDs are cached.
    Optional<Player> MakePlayer()
    {
        lootlocker::Session session;
        session.session_token     = "tok-abc";
        session.player_identifier = "pid-1";
        session.player_ulid       = kPlayerUlid;
        session.public_uid        = "ABCD1234";
        session.player_name       = "Erik";
        session.player_id         = 9007199254740993ULL;
        client->SetSession(session);
        return client->RestoreSession(kPlayerUlid);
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

// --- the request shape -----------------------------------------------------

// The path, the method, the `limit` query parameter and the `Accept-Language` header, read
// off the request the transport received.
void TestRequestShape()
{
    Fixture f;
    Optional<Player> player = f.MakePlayer();
    CHECK(player.has_value());
    if (!player.has_value()) {
        return;
    }

    lootlocker::broadcasts::ListOptions opts;
    opts.limit           = 25;
    opts.accept_language = "sv-SE,en;q=0.8";

    bool called = false;
    lootlocker::broadcasts::List(*player, opts, [&](Result<std::vector<Broadcast>> r) {
        called = true;
        CHECK(r.Ok());
    });

    // **`Update()` is what promotes a queued request to the transport.** Nothing is sent
    // until the host pumps, which is the whole point of D5 - so a test that asserted on the
    // wire without pumping would be asserting on an empty transport and passing for the
    // wrong reason.
    f.client->Update();

    CHECK_EQ_INT(static_cast<long long>(f.SentCount()), 1);
    const IHttpTransport::Request* sent = f.Sent(0);
    CHECK(sent != nullptr);
    if (sent == nullptr) {
        return;
    }

    CHECK_EQ(sent->method, std::string("GET"));

    // The whole URL, not a substring: a substring check would pass for
    // `/game/broadcasts/v1/extra` or for a doubled path.
    CHECK_EQ(sent->url,
             std::string("https://testdomain.api.lootlocker.com/game/broadcasts/v1?limit=25"));

    std::string language;
    CHECK(sent->headers.Get("Accept-Language", language));
    CHECK_EQ(language, std::string("sv-SE,en;q=0.8"));

    // The endpoint is behind `gameauth.Middleware`, so a request without the token is
    // rejected before the handler runs. The token comes from the player the facade holds,
    // not from the client's "current" player.
    std::string token;
    CHECK(sent->headers.Get("x-session-token", token));
    CHECK_EQ(token, std::string("tok-abc"));

    // A GET carries no body and therefore no `Content-Type`.
    CHECK(sent->body.empty());
    CHECK(!sent->headers.Has("Content-Type"));

    f.Complete(0, 200, kBroadcastsBody);
    f.client->Update();
    CHECK(called);
}

// **`Accept-Language` is omitted when the caller has no preference**, so "let the server
// decide" is visible on the wire rather than being sent as an empty header the backend would
// have to special-case.
void TestAcceptLanguageOmittedWhenEmpty()
{
    Fixture f;
    Optional<Player> player = f.MakePlayer();
    CHECK(player.has_value());
    if (!player.has_value()) {
        return;
    }

    lootlocker::broadcasts::List(*player, [](Result<std::vector<Broadcast>>) {});
    f.client->Update();

    const IHttpTransport::Request* sent = f.Sent(0);
    CHECK(sent != nullptr);
    if (sent == nullptr) {
        return;
    }

    CHECK(!sent->headers.Has("Accept-Language"));

    // The default limit is 1, which is the API's own default. Asserted on the URL because
    // that is where a wrong default would show up.
    CHECK_EQ(sent->url,
             std::string("https://testdomain.api.lootlocker.com/game/broadcasts/v1?limit=1"));
}

// --- the reserved keys -----------------------------------------------------

// The five reserved keys are lifted into named fields.
void TestReservedKeysAreLifted()
{
    Fixture f;
    Optional<Player> player = f.MakePlayer();
    CHECK(player.has_value());
    if (!player.has_value()) {
        return;
    }

    Result<std::vector<Broadcast>> result;
    lootlocker::broadcasts::List(*player, [&](Result<std::vector<Broadcast>> r) {
        result = std::move(r);
    });
    f.client->Update();

    f.Complete(0, 200, kBroadcastsBody);
    f.client->Update();

    CHECK(result.Ok());
    if (!result.Ok()) {
        return;
    }

    const std::vector<Broadcast>& broadcasts = result.Value();
    CHECK_EQ_INT(static_cast<long long>(broadcasts.size()), 1);
    if (broadcasts.size() != 1) {
        return;
    }

    CHECK_EQ(broadcasts[0].id, std::string("01JQZ8Z8Z8Z8Z8Z8Z8Z8Z8Z8Z8"));
    CHECK_EQ(broadcasts[0].name, std::string("welcome-back"));
    CHECK_EQ(broadcasts[0].game_name, std::string("Test Game"));

    // **`games` and `publication_settings` are decoded, not dropped.** The response carries
    // them, and ignoring them made the typed result silently lossy - an adopter could not
    // tell which games a broadcast reached, or whether it was live, scheduled or expired.
    CHECK_EQ_INT(static_cast<long long>(broadcasts[0].games.size()), 1);
    if (broadcasts[0].games.size() == 1) {
        CHECK_EQ_INT(static_cast<long long>(broadcasts[0].games[0].id), 1234);
        CHECK_EQ(broadcasts[0].games[0].name, std::string("Test Game"));
    }

    CHECK_EQ_INT(static_cast<long long>(broadcasts[0].publication_settings.size()), 1);
    if (broadcasts[0].publication_settings.size() == 1) {
        const lootlocker::BroadcastPublicationSettings& setting =
            broadcasts[0].publication_settings[0];
        CHECK_EQ(setting.start, std::string("2026-01-01T00:00:00Z"));
        // **`null` end means unbounded**, which is a legitimate state rather than a decode
        // error - the broadcast runs until it is stopped.
        CHECK(setting.end.empty());
        CHECK_EQ(setting.tz, std::string("Europe/Stockholm"));
    }

    CHECK_EQ_INT(static_cast<long long>(broadcasts[0].languages.size()), 1);
    if (broadcasts[0].languages.size() != 1) {
        return;
    }

    const lootlocker::BroadcastLocalization& language = broadcasts[0].languages[0];
    CHECK_EQ(language.language_code, std::string("en"));
    CHECK_EQ(language.headline, std::string("Welcome back"));
    CHECK_EQ(language.body, std::string("Here is what is new"));
    CHECK_EQ(language.image_url, std::string("https://cdn.example/banner.png"));
    CHECK_EQ(language.action, std::string("open_store"));
    CHECK_EQ(language.action_name, std::string("Open the store"));
}

// **The reserved keys also stay in `extra`.** This is the deliberate difference from the
// Unreal SDK, which drops them: an adopter who uses the ergonomic path must not lose data,
// and one who wants the raw map must not have to choose between it and the named fields.
void TestReservedKeysSurviveInExtra()
{
    Fixture f;
    Optional<Player> player = f.MakePlayer();
    CHECK(player.has_value());
    if (!player.has_value()) {
        return;
    }

    Result<std::vector<Broadcast>> result;
    lootlocker::broadcasts::List(*player, [&](Result<std::vector<Broadcast>> r) {
        result = std::move(r);
    });
    f.client->Update();

    f.Complete(0, 200, kBroadcastsBody);
    f.client->Update();

    CHECK(result.Ok());
    if (!result.Ok() || result.Value().empty() || result.Value()[0].languages.empty()) {
        return;
    }

    const std::map<std::string, std::string>& extra = result.Value()[0].languages[0].extra;

    // All six keys, including the five that were lifted and the one that was not.
    CHECK_EQ_INT(static_cast<long long>(extra.size()), 6);

    const std::map<std::string, std::string>::const_iterator headline = extra.find("ll.headline");
    CHECK(headline != extra.end());
    if (headline != extra.end()) {
        CHECK_EQ(headline->second, std::string("Welcome back"));
    }

    const std::map<std::string, std::string>::const_iterator body = extra.find("ll.body");
    CHECK(body != extra.end());
    if (body != extra.end()) {
        CHECK_EQ(body->second, std::string("Here is what is new"));
    }

    const std::map<std::string, std::string>::const_iterator image = extra.find("ll.image_url");
    CHECK(image != extra.end());
    if (image != extra.end()) {
        CHECK_EQ(image->second, std::string("https://cdn.example/banner.png"));
    }

    const std::map<std::string, std::string>::const_iterator action = extra.find("ll.action");
    CHECK(action != extra.end());
    if (action != extra.end()) {
        CHECK_EQ(action->second, std::string("open_store"));
    }

    const std::map<std::string, std::string>::const_iterator action_name =
        extra.find("ll.action_name");
    CHECK(action_name != extra.end());
    if (action_name != extra.end()) {
        CHECK_EQ(action_name->second, std::string("Open the store"));
    }

    const std::map<std::string, std::string>::const_iterator custom = extra.find("custom.badge");
    CHECK(custom != extra.end());
    if (custom != extra.end()) {
        CHECK_EQ(custom->second, std::string("new"));
    }
}

// --- the response shapes ---------------------------------------------------

// **`{"broadcasts": null}` is the ordinary answer for a player with no broadcasts.** The
// backend builds the slice by appending, so a nil Go slice marshals as `null` rather than
// `[]`. Treating that as malformed would fail the common case.
void TestNullBroadcastsIsAnEmptyList()
{
    Fixture f;
    Optional<Player> player = f.MakePlayer();
    CHECK(player.has_value());
    if (!player.has_value()) {
        return;
    }

    Result<std::vector<Broadcast>> result;
    lootlocker::broadcasts::List(*player, [&](Result<std::vector<Broadcast>> r) {
        result = std::move(r);
    });
    f.client->Update();

    f.Complete(0, 200, R"({"broadcasts":null})");
    f.client->Update();

    CHECK(result.Ok());
    if (result.Ok()) {
        CHECK(result.Value().empty());
    }
}

// A response with no `broadcasts` key at all is a contract change, not an empty list.
void TestMissingBroadcastsKeyIsMalformed()
{
    Fixture f;
    Optional<Player> player = f.MakePlayer();
    CHECK(player.has_value());
    if (!player.has_value()) {
        return;
    }

    Result<std::vector<Broadcast>> result;
    lootlocker::broadcasts::List(*player, [&](Result<std::vector<Broadcast>> r) {
        result = std::move(r);
    });
    f.client->Update();

    f.Complete(0, 200, R"({"something_else":[]})");
    f.client->Update();

    CHECK(!result.Ok());
    if (!result.Ok()) {
        CHECK(result.Error().code == ErrorCode::MalformedResponse);
    }
}

// **An empty body is a malformed response, not an empty list.** Without
// `kAllowEmptyResponse = false` a 200 with no body would report success with no broadcasts,
// which is indistinguishable from a player who genuinely has none.
void TestEmptyBodyIsMalformed()
{
    Fixture f;
    Optional<Player> player = f.MakePlayer();
    CHECK(player.has_value());
    if (!player.has_value()) {
        return;
    }

    Result<std::vector<Broadcast>> result;
    lootlocker::broadcasts::List(*player, [&](Result<std::vector<Broadcast>> r) {
        result = std::move(r);
    });
    f.client->Update();

    f.Complete(0, 200, std::string());
    f.client->Update();

    CHECK(!result.Ok());
    if (!result.Ok()) {
        CHECK(result.Error().code == ErrorCode::MalformedResponse);
    }
}

// A failed request carries the raw body through, which is the only way a caller can see what
// the server actually said (D7).
void TestFailureCarriesRawBody()
{
    Fixture f;
    Optional<Player> player = f.MakePlayer();
    CHECK(player.has_value());
    if (!player.has_value()) {
        return;
    }

    Result<std::vector<Broadcast>> result;
    lootlocker::broadcasts::List(*player, [&](Result<std::vector<Broadcast>> r) {
        result = std::move(r);
    });
    f.client->Update();

    f.Complete(0, 401, R"({"error":"session_expired"})");
    f.client->Update();

    CHECK(!result.Ok());
    if (!result.Ok()) {
        CHECK_EQ(result.RawBody(), std::string(R"({"error":"session_expired"})"));
    }
}

// --- the facade ------------------------------------------------------------

// **The facade is reachable through `Player`, and it is the same object on every call.**
// This is the assertion that would have failed to link before T17: `GetBroadcastsFacade()`
// was declared in `player.h` and defined nowhere.
void TestFacadeIsReachableThroughPlayer()
{
    Fixture f;
    Optional<Player> player = f.MakePlayer();
    CHECK(player.has_value());
    if (!player.has_value()) {
        return;
    }

    BroadcastsFacade& first  = player->GetBroadcastsFacade();
    BroadcastsFacade& second = player->GetBroadcastsFacade();

    // Constructed on first call and kept, so the accessor always returns a valid reference
    // and there is no null case to check at every call site.
    CHECK(&first == &second);

    // A copy of the handle shares the facade, which is correct: a facade is an immutable
    // (client, ULID) pair, so two copies have nothing to disagree about.
    Player copy = *player;
    CHECK(&copy.GetBroadcastsFacade() == &first);

    // And it actually sends. Asserted on the wire, because a facade that returned a valid
    // reference and sent nothing would pass every check above.
    bool called = false;
    first.List([&](Result<std::vector<Broadcast>> r) {
        called = true;
        CHECK(r.Ok());
    });
    f.client->Update();

    CHECK_EQ_INT(static_cast<long long>(f.SentCount()), 1);
    const IHttpTransport::Request* sent = f.Sent(0);
    CHECK(sent != nullptr);
    if (sent != nullptr) {
        CHECK_EQ(sent->url,
                 std::string("https://testdomain.api.lootlocker.com/game/broadcasts/v1?limit=1"));
    }

    f.Complete(0, 200, kBroadcastsBody);
    f.client->Update();
    CHECK(called);
}

// The free function and the facade are one implementation, so the free function's request is
// byte-for-byte the facade's.
void TestFreeFunctionDelegatesToTheFacade()
{
    Fixture f;
    Optional<Player> player = f.MakePlayer();
    CHECK(player.has_value());
    if (!player.has_value()) {
        return;
    }

    lootlocker::broadcasts::ListOptions opts;
    opts.limit           = 7;
    opts.accept_language = "de";

    lootlocker::broadcasts::List(*player, opts, [](Result<std::vector<Broadcast>>) {});
    player->GetBroadcastsFacade().List(opts, [](Result<std::vector<Broadcast>>) {});
    f.client->Update();

    CHECK_EQ_INT(static_cast<long long>(f.SentCount()), 2);
    const IHttpTransport::Request* via_free    = f.Sent(0);
    const IHttpTransport::Request* via_facade  = f.Sent(1);
    CHECK(via_free != nullptr);
    CHECK(via_facade != nullptr);
    if (via_free == nullptr || via_facade == nullptr) {
        return;
    }

    CHECK_EQ(via_free->url, via_facade->url);
    CHECK_EQ(via_free->method, via_facade->method);

    std::string free_language;
    std::string facade_language;
    CHECK(via_free->headers.Get("Accept-Language", free_language));
    CHECK(via_facade->headers.Get("Accept-Language", facade_language));
    CHECK_EQ(free_language, facade_language);
}

// **A handle whose client is gone fails with `Cancelled` rather than dereferencing it.** The
// callback fires inline, because the executor lives in the client and there is no queue left
// to deliver through - the same shape as `auth::EndSession`.
void TestDeadClientFailsInline()
{
    std::shared_ptr<FakeHttpTransport> transport = std::make_shared<FakeHttpTransport>();
    std::shared_ptr<NullStateWriter>   writer;
    Config config    = MakeConfig(writer);
    config.transport = transport;

    Optional<Player> player;
    {
        Client client(config);
        lootlocker::Session session;
        session.session_token = "tok-abc";
        session.player_ulid   = kPlayerUlid;
        client.SetSession(session);
        player = client.RestoreSession(kPlayerUlid);
    }

    CHECK(player.has_value());
    if (!player.has_value()) {
        return;
    }

    CHECK(!player->IsValid());

    bool called = false;
    const RequestId id = lootlocker::broadcasts::List(*player, [&](Result<std::vector<Broadcast>> r) {
        called = true;
        CHECK(!r.Ok());
        if (!r.Ok()) {
            CHECK(r.Error().code == ErrorCode::Cancelled);
        }
    });

    // Inline, and nothing was sent.
    CHECK(called);
    CHECK(!id.IsValid());
    CHECK_EQ_INT(static_cast<long long>(transport->StartCount()), 0);
}

} // namespace

int main()
{
    TestRequestShape();
    TestAcceptLanguageOmittedWhenEmpty();
    TestReservedKeysAreLifted();
    TestReservedKeysSurviveInExtra();
    TestNullBroadcastsIsAnEmptyList();
    TestMissingBroadcastsKeyIsMalformed();
    TestEmptyBodyIsMalformed();
    TestFailureCarriesRawBody();
    TestFacadeIsReachableThroughPlayer();
    TestFreeFunctionDelegatesToTheFacade();
    TestDeadClientFailsInline();

    return testing::Report();
}
