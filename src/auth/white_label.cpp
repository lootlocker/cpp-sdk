// White label authentication (T15).
//
// **Two endpoints, two tokens, and the SDK must not conflate them.** `POST
// /white-label-login/login` returns a white-label `session_token` that authenticates the
// white-label *user*; it is not a LootLocker session token and the game API rejects it. That
// token is exchanged at `POST /game/v2/session/white-label` for a real session, together with
// the email it belongs to, the game key and the game version.
//
// `auth::LogInWhiteLabel` performs both steps, because making the adopter do the exchange by
// hand is how the other SDKs leak their internals (D24). The two steps stay available
// separately for an adopter that needs them - a game that keeps its own white-label session
// across launches, say - and they are the same code the one-call form runs.

#include <lootlocker/auth.h>

#include <lootlocker/json_builder.h>

#include "auth_shared.h"
#include "core/definition.h"
#include "core/json.h"
#include "core/query_parameters.h"

#include <string>
#include <utility>

namespace lootlocker {

namespace core {

// The login body.
//
// **`remember` is sent as `false`, and is not exposed on `WhiteLabelCredentials`.** The
// backend reads it to pick a 30-day white-label session instead of the default one day, but
// the sketched credentials struct is email and password only, and a third field is a public
// surface change rather than an implementation detail. Sending the field explicitly rather
// than omitting it keeps the body the shape the OAS documents, where it is required.
struct WhiteLabelLoginRequest {
    std::string email;
    std::string password;
    bool        remember = false;

    // **Header fields, carried on the request because `ConstructHeaders` only sees the
    // request.** The definition has no access to the client, and the login endpoint is the
    // one place these two headers are read, so they travel with the request rather than
    // becoming default headers on every call (T13).
    //
    // **`domain_key` comes from the config, not from the caller** (owner, 2026-12-14). It is
    // a client-wide value, and a per-call override would let a caller send a request to a
    // domain the client was not configured for.
    //
    // **`is_development` is hardcoded true** (owner, 2026-12-14). The backend has moved to
    // serving the development environment for all active customers, and only supports live
    // mode for legacy games that are no longer updated. Exposing the flag would let a new
    // game opt into a mode the backend no longer maintains.
    std::string domain_key;
    bool        is_development = true;
};

void to_json(JsonBuilder& b, const WhiteLabelLoginRequest& in)
{
    b.Set("email", in.email);
    b.Set("password", in.password);
    b.Set("remember", in.remember);
}

// The login response, as the SDK sees it.
//
// **A wire type in core, not the public WhiteLabelSession.** DecodeJson finds a decoder by
// ADL on the response type, so a decoder for a type in lootlocker has to live in lootlocker
// - and core is where definitions belong (D17). Keeping the response type here means the
// decoder sits next to it, and the wrapper converts to the public type.
//
// **The response is the white-label user, not a player.** It carries `id`, `game_id`,
// `email` and the timestamps, and exactly one field the SDK needs: `session_token`. There is
// no `player_ulid` or `public_uid` because the player does not exist until the exchange
// creates one.
struct WhiteLabelLoginResponse {
    std::string session_token;
};

struct WhiteLabelLoginDef {
    static constexpr const char* kMethod = "POST";
    static constexpr const char* kPath   = "/white-label-login/login";

    // A login response carries the token, so an empty body is a malformed response rather
    // than a success. Without this a 200 with no body would become an empty token that the
    // exchange then sends and the server rejects with a confusing "no session found".
    static constexpr bool kAllowEmptyResponse = false;

    // An authentication request is not an authenticated request.
    static constexpr bool kRequiresSession = false;

    using Request  = WhiteLabelLoginRequest;
    using Response = WhiteLabelLoginResponse;

    static void ConstructQueryParameters(const Request&, QueryParameters&) {}

    // **`domain-key` and `is-development` are required here and nowhere else.** The backend's
    // `WhiteLabelLoginAuth` filter rejects a request without `domain-key` with a 403 before
    // the handler runs, and reads `is-development` to choose the live or development game.
    // That is a second, independent environment switch from the base URL, which is why it is
    // a header on this path rather than a default header on every request.
    static void ConstructHeaders(const Request& in, HeaderMap& headers)
    {
        
        headers.Set("domain-key", in.domain_key);
        headers.Set("is-development", in.is_development ? "true" : "false");
    }
};

// **`session_token` is required.** The backend always sends it on a 200, and a body without
// it is a malformed response rather than a login that produced no token - a default of empty
// would turn a contract change into a 400 on the next call.
Result<Empty> from_json(const JsonValue& j, WhiteLabelLoginResponse& out)
{
    if (j.GetKind() != JsonValue::Kind::Object) {
        Error e;
        e.code    = ErrorCode::MalformedResponse;
        e.message = "the white-label login response is not an object";
        return Result<Empty>::Fail(std::move(e));
    }

    Error error;
    if (!ReadRequiredString(j, "session_token", out.session_token, error)) {
        return Result<Empty>::Fail(std::move(error));
    }

    return Result<Empty>::Ok(Empty());
}

// The sign-up body. Email and password, and nothing else: the endpoint takes no `remember`
// and no optionals.
struct WhiteLabelSignUpRequest {
    std::string email;
    std::string password;

    // From the config, and hardcoded true - see `WhiteLabelLoginRequest`.
    std::string domain_key;
    bool        is_development = true;
};

void to_json(JsonBuilder& b, const WhiteLabelSignUpRequest& in)
{
    b.Set("email", in.email);
    b.Set("password", in.password);
}

// The sign-up response, as the SDK sees it.
//
// **The 200 body is the white-label user and the SDK models none of it**, because none of it
// is a token or a player identity - the caller logs in afterwards. What matters is the other
// answer the endpoint gives: **a 204 means the account already exists**, which the backend
// returns instead of an error. That is not a successful sign-up, so it is carried here and
// turned into a failure by the wrapper.
struct WhiteLabelSignUpResponse {
    bool already_exists = false;
};

// POST /white-label-login/sign-up
struct WhiteLabelSignUpDef {
    static constexpr const char* kMethod = "POST";
    static constexpr const char* kPath   = "/white-label-login/sign-up";

    // **True, because a 204 is a real answer from this endpoint.** The backend returns
    // `204 No Content` when the email is already registered, so treating an empty body as a
    // malformed response would report a decode error for the most common sign-up failure.
    // `NormalizeResponse` below turns that 204 into a failure with a message that says what
    // happened.
    static constexpr bool kAllowEmptyResponse = true;

    static constexpr bool kRequiresSession = false;

    using Request  = WhiteLabelSignUpRequest;
    using Response = WhiteLabelSignUpResponse;

    static void ConstructQueryParameters(const Request&, QueryParameters&) {}

    static void ConstructHeaders(const Request& in, HeaderMap& headers)
    {
        
        headers.Set("domain-key", in.domain_key);
        headers.Set("is-development", in.is_development ? "true" : "false");
    }

    // **The status code is the only thing that distinguishes the two answers**, so it is read
    // from the raw response rather than from the decoded body - which is empty on the 204.
    static void NormalizeResponse(Response& out, const RawResponse& raw)
    {
        out.already_exists = raw.status_code == 204;
    }
};

// The 200 body is the white-label user object. Nothing in it is modelled, so the decoder only
// checks that it is an object: a 200 with a body of the wrong shape is still a contract
// change, and reporting it is cheaper than silently accepting it.
Result<Empty> from_json(const JsonValue& j, WhiteLabelSignUpResponse&)
{
    if (j.GetKind() != JsonValue::Kind::Object) {
        Error e;
        e.code    = ErrorCode::MalformedResponse;
        e.message = "the white-label sign-up response is not an object";
        return Result<Empty>::Fail(std::move(e));
    }
    return Result<Empty>::Ok(Empty());
}

// The exchange body.
//
// **`game_key`, not `game_api_key`.** The backend's `WhiteLabelInput` embeds `BaseInput`,
// whose field is `game_key`; Steam is the path that takes `game_api_key`. The naming
// difference is real and is in the OAS.
//
// **`development_mode` is sent, and it is not optional in practice.** The handler passes it
// to `GetGameByAPIKey` to choose between the live and development game for a legacy key that
// exists in both. Omitting it means `false`, so a development game would look up the live
// game and fail with "invalid game_key".
struct WhiteLabelSessionRequest {
    std::string game_key;
    std::string email;
    std::string token;
    std::string game_version;
    bool        development_mode = true;

    auth::detail::SessionOptionalsBody optionals;
    bool                               has_optionals = false;
};

void to_json(JsonBuilder& b, const WhiteLabelSessionRequest& in)
{
    b.Set("game_key", in.game_key);
    b.Set("email", in.email);
    b.Set("token", in.token);
    b.Set("game_version", in.game_version);
    b.Set("development_mode", in.development_mode);

    // Omitted entirely when nothing is set: the backend defaults an absent `optionals` to
    // UTC, and an empty object is noise.
    if (in.has_optionals) {
        b.Set("optionals", in.optionals);
    }
}

// POST /game/v2/session/white-label
//
// **The response is a plain `PostSessionResponse`**, the same shape guest returns, so it
// decodes into `Session` unchanged. It carries no refresh token, which is why
// `Session::refresh_token` stays empty on this path.
struct WhiteLabelSessionDef {
    static constexpr const char* kMethod = "POST";
    static constexpr const char* kPath   = "/game/v2/session/white-label";

    static constexpr bool kAllowEmptyResponse = false;
    static constexpr bool kRequiresSession    = false;

    using Request  = WhiteLabelSessionRequest;
    using Response = Session;

    static void ConstructQueryParameters(const Request&, QueryParameters&) {}

    // No `domain-key` here: the exchange is a game API call, and the game is identified by
    // the key in the body. Only the `/white-label-login/*` family reads the domain header.
    static void ConstructHeaders(const Request&, HeaderMap&) {}
};

} // namespace core

namespace auth {

RequestId RequestWhiteLabelToken(Client& ll, const WhiteLabelCredentials& creds,
                                 WhiteLabelCallback on_done)
{
    const Config& config = ll.GetConfig();

    // Every auth entry point installs the hook, so a game that authenticates gets recovery
    // without having to know it exists (T18).
    detail::InstallSessionRecovery(ll);

    core::WhiteLabelLoginRequest request;
    request.email          = creds.email;
    request.password       = creds.password;
    request.domain_key     = config.domain_key;
    request.is_development = true;

    return core::Send<core::WhiteLabelLoginDef>(
        ll, request, [on_done](Result<core::WhiteLabelLoginResponse> result) {
            if (!result.Ok()) {
                on_done(Result<WhiteLabelSession>::Fail(result.Error(), result.RawBody()));
                return;
            }

            WhiteLabelSession session;
            session.session_token = result.Value().session_token;
            on_done(Result<WhiteLabelSession>::Ok(std::move(session), result.RawBody()));
        });
}

RequestId StartWhiteLabelSession(Client& ll, const WhiteLabelCredentials& creds,
                                 const std::string& white_label_token,
                                 SessionCallback on_done)
{
    const Config& config = ll.GetConfig();

    detail::InstallSessionRecovery(ll);

    core::WhiteLabelSessionRequest request;
    request.game_key         = config.game_api_key;
    request.email            = creds.email;
    request.token            = white_label_token;
    request.game_version     = config.game_version;
    request.development_mode = true;

    // The caller supplied no optionals on this path - the two-step form takes the token and
    // nothing else - so the timezone is still resolved from the config, which is what a game
    // that set `Config::timezone` expects.
    // **No optionals supplied means no `optionals` key on the wire.** The backend applies its
    // own defaults, and sending a timezone the caller never mentioned would be the SDK
    // deciding something it was not asked to decide.
    request.has_optionals = false;

    return core::Send<core::WhiteLabelSessionDef>(
        ll, request, [&ll, on_done](Result<Session> result) {
            if (result.Ok()) {
                // Stored on the client so subsequent requests carry `x-session-token` and
                // `GetSession()` returns it. Done here rather than by the caller, because a
                // caller that forgot would get a 401 on the next call with no clue why.
                ll.SetSession(result.Value());
            }
            on_done(std::move(result));
        });
}

RequestId LogInWhiteLabel(Client& ll, const WhiteLabelCredentials& creds,
                          SessionCallback on_done)
{
    // **The credentials are copied, not captured by reference.** The caller's struct may be a
    // temporary, and the exchange runs from a later `Update()` - after the call that started
    // the login has returned.
    const WhiteLabelCredentials credentials = creds;

    // **The returned id is the login's, not the exchange's.** The exchange is a second
    // request with its own id, and it only exists once the first one succeeds; reporting the
    // first id is the honest answer to "what did this call start".
    return RequestWhiteLabelToken(
        ll, credentials,
        [&ll, credentials, on_done](Result<WhiteLabelSession> result) {
            if (!result.Ok()) {
                // The login failed, so there is no token to exchange. The failure is
                // delivered as-is: a wrong password is a 400 with the server's message, and
                // replacing it would hide what the server said.
                on_done(Result<Session>::Fail(result.Error(), result.RawBody()));
                return;
            }

            StartWhiteLabelSession(ll, credentials, result.Value().session_token, on_done);
        });
}

RequestId SignUpWhiteLabel(Client& ll, const WhiteLabelCredentials& creds,
                           SignUpCallback on_done)
{
    const Config& config = ll.GetConfig();

    detail::InstallSessionRecovery(ll);

    core::WhiteLabelSignUpRequest request;
    request.email          = creds.email;
    request.password       = creds.password;
    request.domain_key     = config.domain_key;
    request.is_development = true;

    return core::Send<core::WhiteLabelSignUpDef>(
        ll, request, [on_done](Result<core::WhiteLabelSignUpResponse> result) {
            if (!result.Ok()) {
                on_done(Result<WhiteLabelSession>::Fail(result.Error(), result.RawBody()));
                return;
            }

            // **A 204 is "that email is already registered", not a success.** The backend
            // answers 204 rather than an error, so without this the caller would be told the
            // account was created when it was not - and the next login would be the first
            // time they learned otherwise.
            if (result.Value().already_exists) {
                Error error;
                error.code        = ErrorCode::Http;
                error.status_code = 204;
                error.message     =
                    "that address is already registered; log in instead of signing up";
                on_done(Result<WhiteLabelSession>::Fail(std::move(error), result.RawBody()));
                return;
            }

            // **The token is empty, and that is the endpoint's answer.** Sign-up creates the
            // white-label user and returns it; it issues no session token, so the caller logs
            // in afterwards. The type is reused rather than inventing a second result type
            // for a value that carries nothing.
            on_done(Result<WhiteLabelSession>::Ok(WhiteLabelSession(), result.RawBody()));
        });
}

} // namespace auth
} // namespace lootlocker
