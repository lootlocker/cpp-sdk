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

// GET /game/v2/ping
//
// **The response carries the server's time in the body**, not only in the `Date` header:
// `gamePing` in `api/gameroutes/game.go` returns `{"date": "<RFC3339>"}`. The body is what
// the SDK reads, because a header can be stripped by a proxy and the body cannot.
//
// **An authentication request is not an authenticated request**, so this opts out of the
// session token. The token is what is being checked; sending it would make the check
// circular - a dead token would fail the ping for the wrong reason.
struct PingDef {
    static constexpr const char* kMethod = "GET";
    static constexpr const char* kPath   = "/game/v2/ping";

    static constexpr bool kRequiresSession = false;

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

    // A `now` before `last_active_at` means the clocks disagree - the server's time went
    // backwards, or the record was written by a machine whose clock was ahead. Treating the
    // token as trustworthy would be trusting a value that cannot be right, so it is not.
    if (now < last_active_at) {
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
    const Optional<Session> cached = client.GetCachedSession(player_ulid);
    if (!cached.has_value()) {
        Error error;
        error.code    = ErrorCode::NoSession;
        error.message = "no session cached for that player";
        on_done(Result<Empty>::Fail(std::move(error)));
        return RequestId();
    }

    return Send<PingDef>(client, PingDef::Request(), player_ulid,
                         [on_done](Result<PingDef::Response> result) {
                             if (!result.Ok()) {
                                 // **`Unauthorized` means the token is dead.** The caller
                                 // re-authenticates as the same player, keeping the identity
                                 // so it does not become a new account. Every other failure
                                 // is passed through unchanged: a transport failure is not
                                 // evidence that the token is dead.
                                 on_done(Result<Empty>::Fail(result.Error(), result.RawBody()));
                                 return;
                             }

                             on_done(Result<Empty>::Ok(Empty(), result.RawBody()));
                         });
}

} // namespace core
} // namespace lootlocker
