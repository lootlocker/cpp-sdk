#include "session_validity.h"

#include <lootlocker/client.h>
#include <lootlocker/session.h>
#include <lootlocker/timezone.h>

#include "definition.h"
#include "optional.h"
#include "player_store.h"

#include <string>
#include <utility>

namespace lootlocker {
namespace core {

namespace {

// GET /game/ping
//
// **The path is `/game/ping`, not `/game/v2/ping`.** `gameRoutes := app.Group("/game")` in
// `api/api.go` and `parent.Get("/ping", gamePing())` in `api/gameroutes/game.go` are the
// whole of it - there is no version segment, and `/game/v2/ping` does not exist. An earlier
// version of this file used the v2 path and would have 404'd on every check.
//
// **The response carries the server's time in the body**, not only in the `Date` header:
// `gamePing` returns `{"date": "<RFC3339>"}`. The body is what the SDK reads, because a
// header can be stripped by a proxy and the body cannot.
//
// **It sends the session token, and that is the whole point.** An earlier version opted out
// with `kRequiresSession = false`, which made the ping anonymous - and an anonymous 200
// cannot tell you whether a token is alive. The check would have reported "alive" for a
// revoked token without ever testing it. The token is what is being checked, so it has to be
// on the request.
//
// **The backend enforces that too.** `gameRoutes.Use(filters.PlayerAuth(...))` runs before
// `gameroutes.GameRouter(gameRoutes)`, and `/game/ping` is not in `authWhitelist`, so a
// tokenless request is rejected with 403 before the handler is reached. This is a
// session-validity probe, not an unauthenticated health check - `auth::Ping` over
// `POST /game/info/v1` is the health check, and it is a different call.
struct PingDef {
    static constexpr const char* kMethod = "GET";
    static constexpr const char* kPath   = "/game/ping";

    // A ping response carries a required field, so an empty body is a malformed response
    // rather than a success. Without this a 200 with no body would become an all-default
    // value and the check would report "alive" with no evidence.
    static constexpr bool kAllowEmptyResponse = false;

    struct Request {};
    struct Response {
        // The server's time, RFC3339. Parsed to seconds since the epoch.
        std::int64_t server_time = 0;
    };

    static void ConstructQueryParameters(const Request&, QueryParameters&) {}
    static void ConstructHeaders(const Request&, HeaderMap&) {}
};

// **A free function, not a static member.** `DecodeJson` finds `from_json` by ADL, so a
// decoder has to sit next to its type in the same namespace - a static member is not found
// and the template fails to instantiate with a conversion error that names neither.
//
// **`date` is required, not optional.** A ping response without it is a malformed response
// rather than a success with no evidence: the whole point of the call is to learn the
// server's time, and a default of 0 would make the check report "alive" on a body that said
// nothing.
Result<Empty> from_json(const JsonValue& j, PingDef::Response& out)
{
    Error error;
    std::string date;
    if (!ReadRequiredString(j, "date", date, error)) {
        return Result<Empty>::Fail(std::move(error));
    }

    std::int64_t server_time = 0;
    if (!TryParseRfc3339(date, server_time)) {
        Error parse_error;
        parse_error.code    = ErrorCode::MalformedResponse;
        parse_error.message = "the ping response's date is not an RFC3339 timestamp";
        return Result<Empty>::Fail(std::move(parse_error));
    }

    out.server_time = server_time;
    return Result<Empty>::Ok(Empty());
}

} // namespace

bool IsSessionTrustworthy(std::int64_t last_active_at, std::int64_t now)
{
    // Never active: no evidence behind the token, so it is not trustworthy.
    if (last_active_at <= 0) {
        return false;
    }

    // **A `now` before `last_active_at` is tolerated by the doubt margin, not rejected
    // outright** (owner, 2026-12-08). The two values come from different clocks - the server's
    // `Date` header and the local UTC clock - so a small disagreement is normal rather than
    // evidence of corruption. Rejecting any negative age made the check flaky on a machine
    // whose clock was a few seconds ahead, which is most of them.
    //
    // A disagreement larger than the margin is still not trusted: that is not skew, that is a
    // clock that is wrong, and trusting it would mean trusting a value that cannot be right.
    if (now + kSessionDoubtMarginSeconds < last_active_at) {
        return false;
    }

    const std::int64_t age = now - last_active_at;
    return age < kSessionTrustWindowSeconds - kSessionDoubtMarginSeconds;
}
RequestId CheckSession(Client& client, const std::string& player_ulid,
                       std::function<void(Result<Empty>)> on_done)
{
    // **Nothing cached is `NoSession`, not a ping.** A ping with no token would be an
    // unauthenticated request to an endpoint that does not need one, which would succeed and
    // report "alive" for a player who has no session at all.
    //
    // **The failure is queued, not delivered inline.** D5 says every callback fires on the
    // thread that calls `Client::Update()`, and a caller that got this one synchronously
    // would have a re-entrancy bug that only appears for players with no cached session -
    // the hardest kind to find. `Submit` with a rejected request is how the executor already
    // delivers a failure without sending anything.
    const Optional<Session> cached = client.GetCachedSession(player_ulid);
    if (!cached.has_value()) {
        Error error;
        error.code    = ErrorCode::NoSession;
        error.message = "no session cached for that player";

        Completion completion;
        completion.error = error;
        GetExecutor(client).DeliverLater(completion, [on_done](const Completion& c) {
            on_done(Result<Empty>::Fail(c.error));
        });
        return RequestId();
    }

    // **The fast path: a token that was active recently is trusted without a round trip.**
    // This is what makes the trust window worth having. The backend extends the session on
    // every successful call, so `last_active_at` is when the 12-hour TTL started counting -
    // and a token inside the 3-hour window is almost certainly alive.
    //
    // **The answer is still queued, not returned inline.** D5 says every callback fires from
    // `Client::Update()`, and a caller that got this one synchronously would have a
    // re-entrancy bug that only appears for players whose token happens to be fresh - the
    // hardest kind to find.
    const Optional<std::int64_t> last_active = client.GetPlayerLastActiveAt(player_ulid);
    if (last_active.has_value() &&
        IsSessionTrustworthy(*last_active, client.GetServerTimeSeconds())) {
        Completion completion;
        GetExecutor(client).DeliverLater(completion, [on_done](const Completion&) {
            on_done(Result<Empty>::Ok(Empty()));
        });
        return RequestId();
    }

    return Send<PingDef>(client, PingDef::Request(), player_ulid,
                         [&client, player_ulid, on_done](Result<PingDef::Response> result) {
                             if (!result.Ok()) {
                                 // **`Unauthorized` means the token is dead.** The caller
                                 // re-authenticates as the same player, keeping the identity
                                 // so it does not become a new account. Every other failure
                                 // is passed through unchanged: a transport failure is not
                                 // evidence that the token is dead.
                                 on_done(Result<Empty>::Fail(result.Error(), result.RawBody()));
                                 return;
                             }

                             // **A successful ping is a successful authenticated call**, so it
                             // extends the session on the server and refreshes the local
                             // timestamp. Without this the trust window could never take its
                             // fast path: `last_active_at` would stay 0 for ever and every
                             // check would ping.
                             client.MarkPlayerActive(player_ulid, result.Value().server_time);

                             on_done(Result<Empty>::Ok(Empty(), result.RawBody()));
                         });
}

} // namespace core
} // namespace lootlocker
