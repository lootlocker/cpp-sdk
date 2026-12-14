// End session (T18).
//
// `DELETE /game/v1/session`. Ends the player's session server-side and clears it locally,
// keeping the identity so the next launch re-authenticates as the same player.

#include <lootlocker/auth.h>

#include <lootlocker/player.h>

#include "auth_shared.h"
#include "core/definition.h"
#include "core/query_parameters.h"

#include <string>
#include <utility>

namespace lootlocker {

namespace core {

// DELETE /game/v1/session
//
// **The response is `{"success": true}`, not a 204.** The backend's `deleteSession` returns
// `c.JSON(gamesession.DeleteResponse{Success: true})`, so the body is a JSON object with one
// boolean. An earlier revision of the spec said 204; that was wrong, and a definition that
// expected an empty body would have reported `MalformedResponse` on every successful end.
//
// **It carries the session token**, because the token is what identifies the session being
// ended - there is no player id in the path or body.
struct EndSessionDef {
    static constexpr const char* kMethod = "DELETE";
    static constexpr const char* kPath   = "/game/v1/session";

    // The body is a JSON object, so an empty one is a malformed response rather than a
    // success. Without this a 200 with no body would report success for a call that may not
    // have ended anything.
    static constexpr bool kAllowEmptyResponse = false;

    struct Request {};
    struct Response {
        bool success = false;
    };

    static void ConstructQueryParameters(const Request&, QueryParameters&) {}
    static void ConstructHeaders(const Request&, HeaderMap&) {}
};

// **`success` is required.** The backend always sends it, and a body without it is a
// malformed response rather than a success - a default of `false` would report a failure for
// a call that worked, and a default of `true` would report success for one that did not.
Result<Empty> from_json(const JsonValue& j, EndSessionDef::Response& out)
{
    Error error;
    bool  success = false;
    if (!ReadOptionalBool(j, "success", success, error)) {
        return Result<Empty>::Fail(std::move(error));
    }

    const JsonValue value = j["success"];
    if (value.GetKind() == JsonValue::Kind::Invalid ||
        value.GetKind() == JsonValue::Kind::Null) {
        Error missing;
        missing.code    = ErrorCode::MalformedResponse;
        missing.message = "the end-session response has no success field";
        return Result<Empty>::Fail(std::move(missing));
    }

    out.success = success;

    // **`success: false` is a failure, not a success with a flag.** The backend sends this
    // body on a successful HTTP call, so decoding it as `Ok` and letting the caller clear the
    // local session would clear a session the server did not confirm ending. The flag is the
    // answer; the status code is not.
    if (!success) {
        Error refused;
        refused.code    = ErrorCode::Http;
        refused.message = "the server did not confirm the session ended";
        return Result<Empty>::Fail(std::move(refused));
    }

    return Result<Empty>::Ok(Empty());
}

} // namespace core

namespace auth {

RequestId EndSession(Player& player, EndSessionCallback on_done)
{
    // **A handle whose client is gone cannot end anything.** Checked rather than
    // dereferenced, because `Player` holds a raw pointer and a dead client is the one case
    // that would be a crash rather than an error.
    //
    // **This is the one place a callback fires inline, and it cannot be otherwise.** D5 says
    // callbacks fire from `Client::Update()`, but `IsValid()` is false precisely because the
    // client - and with it the executor - has been destroyed. There is no queue left to
    // deliver through, so delivering inline is the only way to tell the caller anything at
    // all. The alternative would be to dereference freed memory to reach an executor that no
    // longer exists.
    //
    // A caller that cares should check `IsValid()` before calling, which is what the method
    // is for; this is the backstop for one that did not.
    if (!player.IsValid()) {
        Error error;
        error.code    = ErrorCode::Cancelled;
        error.message = "the client this player belongs to is gone";
        on_done(Result<Empty>::Fail(std::move(error)));
        return RequestId();
    }
    Client& ll = player.GetClient();

    return core::Send<core::EndSessionDef>(
        ll, core::EndSessionDef::Request(), player.GetPlayerUlid(),
        [&ll, player_ulid = player.GetPlayerUlid(),
         on_done](Result<core::EndSessionDef::Response> result) {
            if (!result.Ok()) {
                // **The local session is left alone on failure.** The server may still
                // consider the token alive, and clearing it locally would strand a player who
                // could have kept playing.
                on_done(Result<Empty>::Fail(result.Error(), result.RawBody()));
                return;
            }

            // **The identity survives; only the session goes.** The guest identifier and the
            // white-label credentials stay in the record, so the next launch re-authenticates
            // as the same player rather than creating a new account.
            ll.ClearSessionFor(player_ulid);

            on_done(Result<Empty>::Ok(Empty(), result.RawBody()));
        });
}

} // namespace auth
} // namespace lootlocker
