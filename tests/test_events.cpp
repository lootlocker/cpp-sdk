// The central event system (D22, T11c).
//
// The verification the task asks for: a 401-triggered refresh fires `SessionRefreshed` exactly
// once and the original request then completes; a `Subscription` going out of scope stops
// delivery; no event is delivered after `UnsubscribeAll()`; and no event is delivered after
// the client is destroyed.
//
// **Every assertion is on what a handler received**, not on the bus's internals. A test that
// asserts on a helper agrees with the helper, including when the helper is wrong - which is
// how three tests in this repository passed under sabotage.

#include <lootlocker/auth.h>
#include <lootlocker/client.h>
#include <lootlocker/config.h>
#include <lootlocker/events.h>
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
#include <vector>

namespace {

using lootlocker::Client;
using lootlocker::Config;
using lootlocker::Empty;
using lootlocker::EventType;
using lootlocker::FakeHttpTransport;
using lootlocker::IHttpTransport;
using lootlocker::Optional;
using lootlocker::Player;
using lootlocker::Result;
using lootlocker::Session;
using lootlocker::SessionEvent;
using lootlocker::Subscription;

const char* kUlid = "01ARZ3NDEKTSV4RRFFQ69G5FAV";

struct TempFile {
    std::string path;

    explicit TempFile(const char* name)
    {
        path = std::string("test-events-") + name + ".txt";
        std::remove(path.c_str());
    }

    ~TempFile() { std::remove(path.c_str()); }
};

Config MakeConfig()
{
    Config config;
    config.domain_key   = "testdomain";
    config.game_api_key = "testgamekey";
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
    std::shared_ptr<FakeHttpTransport>          transport;
    std::shared_ptr<lootlocker::FileStateWriter> writer;
    std::unique_ptr<Client>                     client;
    TempFile                                    file;

    // **A real file writer, not `NullStateWriter`.** Recovery re-authenticates with the guest
    // identifier, which is staged through the writer before the request and consumed into the
    // record afterwards - so a writer that discards everything leaves nothing to recover with
    // and the refresh would never happen.
    explicit Fixture(const Config& config_in, const char* name) : file(name)
    {
        transport           = std::make_shared<FakeHttpTransport>();
        writer              = std::make_shared<lootlocker::FileStateWriter>(file.path);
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

// Establishes a session for the fixture's client, so a later request carries a token.
void EstablishSession(Fixture& f)
{
    lootlocker::auth::StartGuestSession(*f.client, [](Result<Session>) {});
    f.client->Update();
    f.Complete(0, 200, kSessionBody);
    f.client->Update();
}

// Starts a session that is a **start** rather than a refresh, by clearing first.
//
// **Needed because a second session for the same player is a refresh** (T11c): the store
// already has one, so `SetSession` publishes `SessionRefreshed`. A test that wants a second
// `SessionStarted` has to make the player sessionless first, which is also the honest flow -
// a game that logs out and back in.
void StartFreshSession(Fixture& f, std::size_t index)
{
    f.client->ClearSessionFor(kUlid);
    lootlocker::auth::StartGuestSession(*f.client, [](Result<Session>) {});
    f.client->Update();
    f.Complete(index, 200, kSessionBody);
    f.client->Update();
}

// Records every event a handler receives, so an assertion is on what was delivered rather
// than on what was published.
struct Recorder {
    std::vector<EventType> types;
    std::vector<std::string> ulids;
    std::vector<std::string> tokens;

    void operator()(const SessionEvent& event)
    {
        types.push_back(event.type);
        ulids.push_back(event.player_ulid);
        tokens.push_back(event.session.session_token);
    }

    std::size_t Count(EventType type) const
    {
        std::size_t count = 0;
        for (const EventType seen : types) {
            if (seen == type) {
                ++count;
            }
        }
        return count;
    }
};

// --- the refresh path ------------------------------------------------------

// **A 401-triggered refresh fires `SessionRefreshed` exactly once, and the original request
// then completes.** This is the task's headline verification: the event has no call site, so
// the only way to observe it is to subscribe and let a request trigger it.
void TestUnauthorizedRefreshFiresSessionRefreshedOnce()
{
    Fixture f(MakeConfig(), "refresh");

    Recorder recorder;
    Subscription sub = f.client->Events().Subscribe<SessionEvent>(
        EventType::SessionRefreshed, [&recorder](const SessionEvent& e) { recorder(e); });

    EstablishSession(f);

    // The session start is not a refresh, so nothing has been recorded yet.
    CHECK_EQ_INT(static_cast<long long>(recorder.Count(EventType::SessionRefreshed)), 0);

    bool called = false;
    bool ok     = false;
    lootlocker::core::Send<ProbeDef>(*f.client, ProbeDef::Request(), kUlid,
                                     [&](Result<ProbeDef::Response> r) {
                                         called = true;
                                         ok     = r.Ok();
                                     });
    f.client->Update();

    // The probe is rejected. Recovery starts, and the probe is held rather than delivered.
    f.Complete(1, 401, R"({"message":"expired"})");
    f.client->Update();
    f.client->Update();

    CHECK(!called);
    CHECK(f.SentCount() == 3);
    CHECK(f.Sent(2)->url.find("/game/v2/session/guest") != std::string::npos);

    // **The refresh has not fired yet.** The recovery request is in flight; nothing has been
    // replaced. A test that only checked the count at the end would pass even if the event
    // fired at the wrong moment.
    CHECK_EQ_INT(static_cast<long long>(recorder.Count(EventType::SessionRefreshed)), 0);

    // The re-authentication succeeds, which stores the new session and publishes the refresh.
    f.Complete(2, 200, kSessionBody);
    f.client->Update();
    f.client->Update();

    CHECK_EQ_INT(static_cast<long long>(recorder.Count(EventType::SessionRefreshed)), 1);

    // The payload is the new session, and the player it belongs to.
    CHECK(recorder.ulids.size() == 1);
    if (!recorder.ulids.empty()) {
        CHECK_EQ(recorder.ulids[0], std::string(kUlid));
        CHECK_EQ(recorder.tokens[0], std::string("tok-abc"));
    }

    // The original request then completes, which is the other half of the verification.
    f.Complete(3, 200, R"({"ok":true})");
    f.client->Update();

    CHECK(called);
    CHECK(ok);

    // **Still exactly one.** The retry succeeding is not a second refresh.
    CHECK_EQ_INT(static_cast<long long>(recorder.Count(EventType::SessionRefreshed)), 1);
}

// **`SessionExpired` fires before the refresh, and fires even when recovery is impossible.**
// The token was rejected, so the session is gone - that is a fact about the session, not about
// whether the SDK can get a new one.
void TestExpiredFiresEvenWhenRecoveryIsOff()
{
    Config config = MakeConfig();
    config.recover_rejected_sessions = false;

    Fixture f(config, "expired");

    Recorder recorder;
    Subscription sub = f.client->Events().Subscribe<SessionEvent>(
        EventType::SessionExpired, [&recorder](const SessionEvent& e) { recorder(e); });

    EstablishSession(f);

    bool called = false;
    lootlocker::core::Send<ProbeDef>(*f.client, ProbeDef::Request(), kUlid,
                                     [&](Result<ProbeDef::Response>) { called = true; });
    f.client->Update();

    f.Complete(1, 401, R"({"message":"expired"})");
    f.client->Update();
    f.client->Update();

    // Delivered, with no recovery attempt - and the event still fired.
    CHECK(called);
    CHECK(f.SentCount() == 2);
    CHECK_EQ_INT(static_cast<long long>(recorder.Count(EventType::SessionExpired)), 1);
    CHECK(recorder.ulids.size() == 1);
    if (!recorder.ulids.empty()) {
        CHECK_EQ(recorder.ulids[0], std::string(kUlid));
    }
}

// **A game-scoped request does not fire `SessionExpired`.** It carried no token, so a 403 on
// it is a real permission failure rather than an expired session - and reporting one would
// tell a game its session died when it never had one.
void TestGameScopedRejectionDoesNotFireExpired()
{
    Fixture f(MakeConfig(), "gamescoped");

    Recorder recorder;
    Subscription sub = f.client->Events().Subscribe<SessionEvent>(
        EventType::SessionExpired, [&recorder](const SessionEvent& e) { recorder(e); });

    EstablishSession(f);

    lootlocker::core::Send<ProbeDef>(*f.client, ProbeDef::Request(),
                                     [](Result<ProbeDef::Response>) {});
    f.client->Update();

    f.Complete(1, 403, R"({"message":"forbidden"})");
    f.client->Update();
    f.client->Update();

    CHECK_EQ_INT(static_cast<long long>(recorder.Count(EventType::SessionExpired)), 0);
}

// **A request that requires a session but was sent without a token does not fire
// `SessionExpired`.** `requires_session` describes the endpoint; whether a token actually went
// on the wire describes the attempt. A request made before the player has a session sends no
// token, so a 401 on it is not an expired session - there was none to expire - and reporting
// one would tell a game its session died when it never had one.
//
// **The distinction is invisible unless the request is sent before the session exists**, which
// is why this test deliberately does not call `EstablishSession` first.
void TestRejectionWithoutATokenDoesNotFireExpired()
{
    Fixture f(MakeConfig(), "notoken");

    Recorder recorder;
    Subscription sub = f.client->Events().Subscribe<SessionEvent>(
        EventType::SessionExpired, [&recorder](const SessionEvent& e) { recorder(e); });

    // No session for this player, so the executor attaches no token even though the definition
    // requires one.
    lootlocker::core::Send<ProbeDef>(*f.client, ProbeDef::Request(), kUlid,
                                     [](Result<ProbeDef::Response>) {});
    f.client->Update();

    CHECK(f.SentCount() == 1);
    CHECK(!f.Sent(0)->headers.Has("x-session-token"));

    f.Complete(0, 401, R"({"message":"no session"})");
    f.client->Update();
    f.client->Update();

    CHECK_EQ_INT(static_cast<long long>(recorder.Count(EventType::SessionExpired)), 0);
}

// **A client with no recovery hook delivers the rejection instead of calling through an empty
// `std::function`.** A client that never linked the auth module has no hook, and calling an
// empty `std::function` terminates the process - so the guard is the difference between "this
// client cannot recover" and a crash.
//
// **The hook is cleared explicitly**, because the fixture's client is built with the auth
// module linked and would otherwise have one installed.
void TestNoRecoveryHookDeliversTheRejection()
{
    Fixture f(MakeConfig(), "nohook");

    EstablishSession(f);

    // **After the session, not before.** `StartGuestSession` installs the hook, so clearing it
    // first would just be overwritten.
    f.client->SetSessionRecoveryHook(nullptr);

    bool called = false;
    int  status = 0;
    lootlocker::core::Send<ProbeDef>(*f.client, ProbeDef::Request(), kUlid,
                                     [&](Result<ProbeDef::Response> r) {
                                         called = true;
                                         status = r.Error().status_code;
                                     });
    f.client->Update();

    f.Complete(1, 401, R"({"message":"expired"})");
    f.client->Update();
    f.client->Update();

    // Delivered, with the real status rather than a synthesized one, and no recovery attempt.
    CHECK(called);
    CHECK_EQ_INT(status, 401);
    CHECK(f.SentCount() == 2);
}

// **Delivery happens from `Update()`, never synchronously from inside a request** (D5). A
// handler that ran inline would be a re-entrancy bug that only appears for the caller whose
// request happened to trigger the event.
void TestDeliveryIsDeferredToUpdate()
{
    Fixture f(MakeConfig(), "deferred");

    Recorder recorder;
    Subscription sub = f.client->Events().Subscribe<SessionEvent>(
        EventType::SessionStarted, [&recorder](const SessionEvent& e) { recorder(e); });

    // `SetSession` publishes. Nothing may be delivered until `Update()`.
    Session session;
    session.session_token = "tok-abc";
    session.player_ulid   = kUlid;
    f.client->SetSession(session);

    CHECK_EQ_INT(static_cast<long long>(recorder.Count(EventType::SessionStarted)), 0);

    f.client->Update();
    CHECK_EQ_INT(static_cast<long long>(recorder.Count(EventType::SessionStarted)), 1);
}

// --- the RAII handle -------------------------------------------------------

// **A `Subscription` going out of scope stops delivery.** The handle is the whole reason the
// API is shaped this way, so it is the thing that has to be proven.
void TestSubscriptionGoingOutOfScopeStopsDelivery()
{
    Fixture f(MakeConfig(), "scope");

    Recorder recorder;
    {
        Subscription sub = f.client->Events().Subscribe<SessionEvent>(
            EventType::SessionStarted, [&recorder](const SessionEvent& e) { recorder(e); });

        CHECK(sub.IsActive());

        EstablishSession(f);
        CHECK_EQ_INT(static_cast<long long>(recorder.Count(EventType::SessionStarted)), 1);
    }

    // The handle is gone. A second session start must not reach the handler.
    StartFreshSession(f, 1);

    CHECK_EQ_INT(static_cast<long long>(recorder.Count(EventType::SessionStarted)), 1);
}

// **`Reset()` unsubscribes early**, which is the rare case the handle exists to make explicit.
void TestResetStopsDelivery()
{
    Fixture f(MakeConfig(), "reset");

    Recorder recorder;
    Subscription sub = f.client->Events().Subscribe<SessionEvent>(
        EventType::SessionStarted, [&recorder](const SessionEvent& e) { recorder(e); });

    EstablishSession(f);
    CHECK_EQ_INT(static_cast<long long>(recorder.Count(EventType::SessionStarted)), 1);

    sub.Reset();
    CHECK(!sub.IsActive());

    StartFreshSession(f, 1);

    CHECK_EQ_INT(static_cast<long long>(recorder.Count(EventType::SessionStarted)), 1);
}

// **A moved-from handle does not unsubscribe the subscription the new handle owns.** Without
// this, `auto sub2 = std::move(sub1);` would silently stop delivery when `sub1` died.
void TestMoveTransfersTheSubscription()
{
    Fixture f(MakeConfig(), "move");

    Recorder recorder;
    Subscription outer = f.client->Events().Subscribe<SessionEvent>(
        EventType::SessionStarted, [&recorder](const SessionEvent& e) { recorder(e); });

    {
        Subscription inner = std::move(outer);
        CHECK(inner.IsActive());
        CHECK(!outer.IsActive());

        EstablishSession(f);
        CHECK_EQ_INT(static_cast<long long>(recorder.Count(EventType::SessionStarted)), 1);
    }

    // `inner` died at the end of the block, so delivery stops - and it stopped because of the
    // handle that actually owned the subscription, not the one that was moved from.
    StartFreshSession(f, 1);

    CHECK_EQ_INT(static_cast<long long>(recorder.Count(EventType::SessionStarted)), 1);
}

// **Move-assignment releases the subscription the target already owned.** Without it, assigning
// over a live handle leaks the old subscription - it stays registered for ever, because the
// destructor is the only other place that unsubscribes and it will not run for the overwritten
// value.
void TestMoveAssignmentReleasesTheOldSubscription()
{
    Fixture f(MakeConfig(), "moveassign");

    Recorder first;
    Recorder second;

    Subscription a = f.client->Events().Subscribe<SessionEvent>(
        EventType::SessionStarted, [&first](const SessionEvent& e) { first(e); });
    Subscription b = f.client->Events().Subscribe<SessionEvent>(
        EventType::SessionStarted, [&second](const SessionEvent& e) { second(e); });

    // `a` now owns `b`'s subscription, and `b`'s handler must be the only one left.
    a = std::move(b);

    EstablishSession(f);

    CHECK_EQ_INT(static_cast<long long>(first.Count(EventType::SessionStarted)), 0);
    CHECK_EQ_INT(static_cast<long long>(second.Count(EventType::SessionStarted)), 1);
}

// **A handler that unsubscribes another handler stops it being called.** The ids are snapshotted
// and each is looked up again before it runs, so a subscription removed mid-dispatch is not
// called - which is the observable half of the "mutating the map while iterating it" hazard.
void TestHandlerCanUnsubscribeAnother()
{
    Fixture f(MakeConfig(), "unsubother");

    int first_calls  = 0;
    int second_calls = 0;

    Subscription second;
    Subscription first = f.client->Events().Subscribe<SessionEvent>(
        EventType::SessionStarted, [&](const SessionEvent&) {
            ++first_calls;
            second.Reset();
        });
    second = f.client->Events().Subscribe<SessionEvent>(
        EventType::SessionStarted, [&second_calls](const SessionEvent&) { ++second_calls; });

    EstablishSession(f);

    CHECK_EQ_INT(first_calls, 1);

    // **The second handler never ran**, because the first removed it before its turn.
    CHECK_EQ_INT(second_calls, 0);
}

// --- UnsubscribeAll --------------------------------------------------------

// **No event is delivered after `UnsubscribeAll()`**, including one that was already queued.
void TestUnsubscribeAllStopsDelivery()
{
    Fixture f(MakeConfig(), "unsubscribeall");

    Recorder recorder;
    Subscription sub = f.client->Events().Subscribe<SessionEvent>(
        EventType::SessionStarted, [&recorder](const SessionEvent& e) { recorder(e); });

    // **Published but not yet dispatched.** `SetSession` queues the event; `Update()` is what
    // delivers it. Calling `UnsubscribeAll()` in between is the case that a naive
    // implementation gets wrong, because the event is already in the queue.
    Session session;
    session.session_token = "tok-abc";
    session.player_ulid   = kUlid;
    f.client->SetSession(session);

    f.client->Events().UnsubscribeAll();

    // **A handler that subscribes after the call must not receive the event either.** This is
    // the case that makes clearing the queue load-bearing rather than defensive: the event was
    // published before `UnsubscribeAll()`, so it belongs to the generation that was cancelled.
    // Without the clear it would sit in the queue and reach the new subscriber on the next
    // `Update()`, which is exactly the "delivered after the caller said stop" the guarantee
    // rules out.
    Recorder late;
    Subscription late_sub = f.client->Events().Subscribe<SessionEvent>(
        EventType::SessionStarted, [&late](const SessionEvent& e) { late(e); });

    f.client->Update();

    CHECK_EQ_INT(static_cast<long long>(recorder.Count(EventType::SessionStarted)), 0);
    CHECK_EQ_INT(static_cast<long long>(late.Count(EventType::SessionStarted)), 0);

    // And nothing published afterwards reaches the original handler either.
    StartFreshSession(f, 0);

    CHECK_EQ_INT(static_cast<long long>(recorder.Count(EventType::SessionStarted)), 0);
}

// --- lifetime --------------------------------------------------------------

// **No event is delivered after the client is destroyed**, and a handle that outlives the
// client is safe to destroy rather than a use-after-free.
void TestNoDeliveryAfterClientDestroyed()
{
    Recorder recorder;

    // **The handle outlives the client**, which is the case that would crash if the handle
    // held a raw pointer to the bus.
    Subscription sub;

    {
        Fixture f(MakeConfig(), "destroyed");

        sub = f.client->Events().Subscribe<SessionEvent>(
            EventType::SessionStarted, [&recorder](const SessionEvent& e) { recorder(e); });

        EstablishSession(f);
        CHECK_EQ_INT(static_cast<long long>(recorder.Count(EventType::SessionStarted)), 1);

        // The client is destroyed at the end of this block, with the event still subscribed.
    }

    // The handle is now inert rather than dangling.
    CHECK(!sub.IsActive());

    // Destroying it must not touch freed memory. If it did, this test would crash rather than
    // fail - which is still a failure, and the reason the handle holds a `weak_ptr`.
    sub.Reset();

    CHECK_EQ_INT(static_cast<long long>(recorder.Count(EventType::SessionStarted)), 1);
}

// --- the other three events ------------------------------------------------

// **`SessionRestored` fires when a session comes back from disk**, which is the one session
// transition with no call site: nothing was called to make it happen, so no callback can carry
// it and no other funnel sees it.
//
// **The event is the only way a game learns it is signed in at boot.** A game that restores a
// session and subscribes to `SessionStarted` would otherwise hear nothing, because a restore
// is not a start - the session already existed.
void TestSessionRestoredFiresForASessionFromDisk()
{
    Fixture f(MakeConfig(), "restored");

    Recorder recorder;
    Subscription sub = f.client->Events().Subscribe<SessionEvent>(
        EventType::SessionRestored, [&recorder](const SessionEvent& e) { recorder(e); });

    // A real session, written through the real auth flow, so the record on disk is the one the
    // SDK would actually produce.
    EstablishSession(f);
    CHECK_EQ_INT(static_cast<long long>(recorder.Count(EventType::SessionRestored)), 0);

    // **A second client over the same file**, which is what a relaunch is. The first client is
    // destroyed first so the file is closed and the record is what a fresh process would read.
    f.client.reset();

    std::shared_ptr<FakeHttpTransport> transport = std::make_shared<FakeHttpTransport>();
    Config config       = MakeConfig();
    config.transport    = transport;
    config.state_writer = f.writer;
    Client relaunched(config);

    Recorder second;
    Subscription sub2 = relaunched.Events().Subscribe<SessionEvent>(
        EventType::SessionRestored, [&second](const SessionEvent& e) { second(e); });

    const Optional<Player> player = relaunched.RestoreSession(kUlid);
    CHECK(player.has_value());

    // **Published, not yet delivered.** `RestoreSession` queues; `Update()` delivers.
    CHECK_EQ_INT(static_cast<long long>(second.Count(EventType::SessionRestored)), 0);

    relaunched.Update();

    CHECK_EQ_INT(static_cast<long long>(second.Count(EventType::SessionRestored)), 1);
    CHECK(second.ulids.size() == 1);
    if (!second.ulids.empty()) {
        CHECK_EQ(second.ulids[0], std::string(kUlid));
        // The session is carried, because a restored session is one the client now has.
        CHECK_EQ(second.tokens[0], std::string("tok-abc"));
    }
}

// **A record with no session does not fire `SessionRestored`.** `EndSession` leaves the record
// behind so the next launch re-authenticates as the same player, and reporting a restore for
// one would tell a game its player was signed in when they were not.
void TestRestoreWithoutASessionDoesNotFire()
{
    Fixture f(MakeConfig(), "restored-none");

    Recorder recorder;
    Subscription sub = f.client->Events().Subscribe<SessionEvent>(
        EventType::SessionRestored, [&recorder](const SessionEvent& e) { recorder(e); });

    EstablishSession(f);
    f.client->ClearSessionFor(kUlid);
    f.client->Update();
    f.client.reset();

    std::shared_ptr<FakeHttpTransport> transport = std::make_shared<FakeHttpTransport>();
    Config config       = MakeConfig();
    config.transport    = transport;
    config.state_writer = f.writer;
    Client relaunched(config);

    Recorder second;
    Subscription sub2 = relaunched.Events().Subscribe<SessionEvent>(
        EventType::SessionRestored, [&second](const SessionEvent& e) { second(e); });

    // The record is still there - that is the point of keeping it - but it has no session.
    const Optional<Player> player = relaunched.RestoreSession(kUlid);
    CHECK(player.has_value());
    relaunched.Update();

    CHECK_EQ_INT(static_cast<long long>(second.Count(EventType::SessionRestored)), 0);
}

// **`SessionEnded` fires when a session is cleared, and not when there was none.** A failed
// restore also clears, and reporting an end for a session that never existed would tell a game
// its player had been logged out when they never were.
void TestSessionEndedFiresOnlyForARealSession()
{
    Fixture f(MakeConfig(), "ended");

    Recorder recorder;
    Subscription sub = f.client->Events().Subscribe<SessionEvent>(
        EventType::SessionEnded, [&recorder](const SessionEvent& e) { recorder(e); });

    // No session yet, so clearing is a no-op and must not fire.
    f.client->ClearSessionFor(kUlid);
    f.client->Update();
    CHECK_EQ_INT(static_cast<long long>(recorder.Count(EventType::SessionEnded)), 0);

    EstablishSession(f);

    f.client->ClearSessionFor(kUlid);
    f.client->Update();

    CHECK_EQ_INT(static_cast<long long>(recorder.Count(EventType::SessionEnded)), 1);
    CHECK(recorder.ulids.size() == 1);
    if (!recorder.ulids.empty()) {
        CHECK_EQ(recorder.ulids[0], std::string(kUlid));
    }

    // **No session is carried**, because it has just been cleared.
    CHECK(recorder.tokens.size() == 1);
    if (!recorder.tokens.empty()) {
        CHECK(recorder.tokens[0].empty());
    }
}

// **`SessionStarted` fires for a fresh session and `SessionRefreshed` for a replacement**, and
// the two are never confused. This is the distinction the two types exist to make, and it is
// decided by whether the player already had a session - which only the store knows.
void TestStartedAndRefreshedAreDistinct()
{
    Fixture f(MakeConfig(), "distinct");

    Recorder started;
    Recorder refreshed;
    Subscription sub_started = f.client->Events().Subscribe<SessionEvent>(
        EventType::SessionStarted, [&started](const SessionEvent& e) { started(e); });
    Subscription sub_refreshed = f.client->Events().Subscribe<SessionEvent>(
        EventType::SessionRefreshed, [&refreshed](const SessionEvent& e) { refreshed(e); });

    EstablishSession(f);

    CHECK_EQ_INT(static_cast<long long>(started.Count(EventType::SessionStarted)), 1);
    CHECK_EQ_INT(static_cast<long long>(refreshed.Count(EventType::SessionRefreshed)), 0);

    // A second session for the same player replaces the first, so it is a refresh.
    lootlocker::auth::StartGuestSession(*f.client, [](Result<Session>) {});
    f.client->Update();
    f.Complete(1, 200, kSessionBody);
    f.client->Update();

    CHECK_EQ_INT(static_cast<long long>(started.Count(EventType::SessionStarted)), 1);
    CHECK_EQ_INT(static_cast<long long>(refreshed.Count(EventType::SessionRefreshed)), 1);
}

// **A handler that unsubscribes itself does not break the dispatch.** The handler is copied
// before it runs, so destroying the subscription from inside it is safe - which is the case a
// naive implementation gets wrong by calling through the map entry it is mutating.
//
// **The handler holds a `shared_ptr` whose use count is checked after the call.** That is what
// makes the copy observable: without it, calling through the map entry happens to work on this
// toolchain, so the test would pass under sabotage and prove nothing.
void TestHandlerCanUnsubscribeItself()
{
    Fixture f(MakeConfig(), "selfunsub");

    auto marker = std::make_shared<int>(0);

    int calls = 0;
    Subscription sub;
    sub = f.client->Events().Subscribe<SessionEvent>(
        EventType::SessionStarted, [&, marker](const SessionEvent&) {
            ++calls;
            sub.Reset();
        });

    // One reference here, one in the handler.
    CHECK_EQ_INT(static_cast<long long>(marker.use_count()), 2);

    EstablishSession(f);
    CHECK_EQ_INT(calls, 1);

    // **The handler is gone, so the marker is back to one reference.** If the dispatch had
    // called through the map entry, the callable would have been destroyed mid-call and this
    // would be reading freed memory rather than a count.
    CHECK_EQ_INT(static_cast<long long>(marker.use_count()), 1);

    StartFreshSession(f, 1);

    CHECK_EQ_INT(calls, 1);
}

// **A handler that submits a request makes the client busy, so `Update()` reports it.**
//
// The executor's answer is taken before `Dispatch()` runs, so a handler that reacts to an
// event by submitting work would leave that work queued while `Update()` returned `false` -
// and a game that drives `Update()` in a loop until it returns `false` would never tick again.
// Reacting to `SessionExpired` by re-authenticating is exactly that shape, which is why the
// answer is re-read after the dispatch.
void TestHandlerSubmittingDuringDispatchKeepsClientBusy()
{
    Fixture f(MakeConfig(), "busy");

    bool submitted = false;
    Subscription sub = f.client->Events().Subscribe<SessionEvent>(
        EventType::SessionStarted, [&](const SessionEvent&) {
            if (submitted) {
                return;
            }
            submitted = true;
            lootlocker::core::Send<ProbeDef>(*f.client, ProbeDef::Request(), kUlid,
                                             [](Result<ProbeDef::Response>) {});
        });

    // `SetSession` publishes; the handler runs inside the `Update()` below and submits there.
    Session session;
    session.session_token = "tok-abc";
    session.player_ulid   = kUlid;
    f.client->SetSession(session);

    // **The handler ran and submitted, so the client is busy even though the executor had
    // nothing to do when `Update()` started.** Without the re-read this is `false`.
    CHECK(f.client->Update());
    CHECK(submitted);

    // The submitted request is really queued, not merely counted: the next `Update()` sends it.
    const std::size_t before = f.SentCount();
    f.client->Update();
    CHECK(f.SentCount() == before + 1);
}

} // namespace

int main()
{
    TestUnauthorizedRefreshFiresSessionRefreshedOnce();
    TestExpiredFiresEvenWhenRecoveryIsOff();
    TestGameScopedRejectionDoesNotFireExpired();
    TestRejectionWithoutATokenDoesNotFireExpired();
    TestNoRecoveryHookDeliversTheRejection();
    TestDeliveryIsDeferredToUpdate();
    TestSubscriptionGoingOutOfScopeStopsDelivery();
    TestResetStopsDelivery();
    TestMoveTransfersTheSubscription();
    TestMoveAssignmentReleasesTheOldSubscription();
    TestUnsubscribeAllStopsDelivery();
    TestNoDeliveryAfterClientDestroyed();
    TestSessionEndedFiresOnlyForARealSession();
    TestSessionRestoredFiresForASessionFromDisk();
    TestRestoreWithoutASessionDoesNotFire();
    TestStartedAndRefreshedAreDistinct();
    TestHandlerCanUnsubscribeItself();
    TestHandlerCanUnsubscribeAnother();
    TestHandlerSubmittingDuringDispatchKeepsClientBusy();
    return testing::Report();
}
