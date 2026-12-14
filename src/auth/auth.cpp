#include <lootlocker/auth.h>

#include <lootlocker/json_builder.h>
#include <lootlocker/state_writer.h>
#include <lootlocker/timezone.h>

#include "core/definition.h"
#include "core/player_store.h"
#include "core/query_parameters.h"

#include <cstdio>
#include <random>
#include <string>
#include <utility>

namespace lootlocker {

namespace {

// The key the SDK persists. Named in `player_store.h` rather than inline so a typo is a
// compile error rather than a silently missing key, and so the store and auth cannot drift
// apart on the spelling.
//
// **`guest_identifier`, not `player_identifier`.** The wire field is `player_identifier` on
// every platform, but only on guest is it a client-generated value; on the others the server
// owns it. Naming the persisted key after the concept rather than the wire field keeps the
// two from being confused.
//
// **This is the staging value, not the player's copy.** It is written before the request is
// sent, because the ULID is not known until the response arrives. `Client::SetSession` then
// copies it into the player's record and clears this key, so the next guest start generates a
// fresh identifier rather than logging back in as the same player.
const std::string& kGuestIdentifierKey = core::kGuestIdentifierKey;

// A guest identifier: a UUID-shaped random string.
//
// Not a security token - the server treats it as an opaque account handle - so
// `std::random_device` is the right tool rather than a cryptographic generator. It only has
// to be unlikely to collide, and it must be stable once persisted.
std::string GenerateGuestIdentifier()
{
    std::random_device device;
    std::uint64_t high = (static_cast<std::uint64_t>(device()) << 32) ^ device();
    std::uint64_t low  = (static_cast<std::uint64_t>(device()) << 32) ^ device();

    high = (high & 0xFFFFFFFFFFFF0FFFULL) | 0x0000000000004000ULL;
    low  = (low & 0x3FFFFFFFFFFFFFFFULL) | 0x8000000000000000ULL;

    char buffer[37];
    std::snprintf(buffer, sizeof(buffer), "%08x-%04x-%04x-%04x-%012llx",
                  static_cast<unsigned>((high >> 32) & 0xFFFFFFFFULL),
                  static_cast<unsigned>((high >> 16) & 0xFFFFULL),
                  static_cast<unsigned>(high & 0xFFFFULL),
                  static_cast<unsigned>((low >> 48) & 0xFFFFULL),
                  static_cast<unsigned long long>(low & 0xFFFFFFFFFFFFULL));
    return std::string(buffer);
}

// The identifier to send: the caller's, else the persisted one, else a new one.
//
// **Whatever is chosen is persisted, including the caller's.** A game that supplies an
// identifier on the first launch and then relies on the SDK's persisted value would
// otherwise get a different account on the next launch - which is the failure this whole
// mechanism exists to prevent.
//
// The value is written *before* the request is sent. A crash between sending and receiving
// would otherwise lose the identifier and orphan the account the server just created.
std::string ResolveGuestIdentifier(Client& ll, const GuestSessionInputs& inputs)
{
    std::shared_ptr<IStateWriter> writer = ll.GetStateWriter().lock();

    if (inputs.guest_identifier.has_value() && !inputs.guest_identifier->empty()) {
        if (writer) {
            writer->SetString(kGuestIdentifierKey, *inputs.guest_identifier);
        }
        return *inputs.guest_identifier;
    }

    if (writer) {
        std::string persisted;
        if (writer->GetString(kGuestIdentifierKey, persisted) && !persisted.empty()) {
            return persisted;
        }
    }

    const std::string generated = GenerateGuestIdentifier();
    if (writer) {
        writer->SetString(kGuestIdentifierKey, generated);
    }
    return generated;
}

// The timezone to send, or empty for "send none".
//
// **Delegates to the public `ResolveTimezone` helper** rather than reimplementing the chain.
// The first version did reimplement it and skipped the OS step, so a normal guest start
// ignored the machine timezone entirely - which is the bug the helper exists to prevent.
//
// The caller's option wins over `Config::timezone`, because a per-call value is more
// specific than a per-client one.
std::string ResolveSessionTimezone(Client& ll, const SessionOptionals& optionals)
{
    const Config& config = ll.GetConfig();

    const std::string& override_value =
        optionals.timezone.empty() ? config.timezone : optionals.timezone;

    return ResolveTimezone(config.timezone_provider.lock().get(), override_value,
                           config.send_timezone);
}

// The backend's `optionals` object, serialised only when it carries something.
//
// The defaults are the backend's, so a field equal to its default is omitted rather than
// sent - which keeps the body small and makes "the caller did not care" visible on the wire.
struct SessionOptionalsBody {
    std::string timezone;
    std::string player_name;
    bool        auto_create_profile = true;
    bool        check_dlc           = false;
    std::string referral_code;
    std::string referral_program_key;
};

void to_json(JsonBuilder& b, const SessionOptionalsBody& in)
{
    if (!in.timezone.empty()) {
        b.Set("timezone", in.timezone);
    }
    if (!in.player_name.empty()) {
        b.Set("player_name", in.player_name);
    }
    if (!in.auto_create_profile) {
        b.Set("auto_create_profile", false);
    }
    if (in.check_dlc) {
        b.Set("check_dlc", true);
    }
    if (!in.referral_code.empty()) {
        b.Set("referral_code", in.referral_code);
    }
    if (!in.referral_program_key.empty()) {
        b.Set("referral_program_key", in.referral_program_key);
    }
}

// The request body.
//
// **`optionals` is a nested object, not root fields.** The backend's `GuestInput` embeds
// `BaseInput` and carries `Optionals Optionals` tagged `json:"optionals"`, so a `timezone`
// at the root is silently ignored and the player gets UTC. Verified against
// `services/gamesession/models.go` rather than inferred from the Unity SDK.
struct GuestSessionRequest {
    std::string           game_key;
    std::string           game_version;
    std::string           player_identifier;
    Platform              platform = Platform::Guest;
    SessionOptionalsBody  optionals;
    bool                  has_optionals = false;
};

void to_json(JsonBuilder& b, const GuestSessionRequest& in)
{
    b.Set("game_key", in.game_key);
    b.Set("game_version", in.game_version);
    b.Set("player_identifier", in.player_identifier);
    b.Set("platform", ToString(in.platform));

    // Omitted entirely when nothing is set: the backend defaults an absent `optionals` to
    // UTC, and an empty object is noise.
    if (in.has_optionals) {
        b.Set("optionals", in.optionals);
    }
}

} // namespace

namespace core {

struct GuestSessionDef {
    static constexpr const char* kMethod = "POST";
    static constexpr const char* kPath   = "/game/v2/session/guest";

    // A session response carries required fields, so an empty body is a malformed response
    // rather than a success. Without this a 200 with no body would become an all-default
    // `Session` and `HasSession()` would report true with no token.
    static constexpr bool kAllowEmptyResponse = false;

    // An authentication request is not an authenticated request, so it must not carry a
    // session token. A stale token from a previous session would otherwise be sent to an
    // endpoint that has no use for it.
    static constexpr bool kRequiresSession = false;

    using Request  = GuestSessionRequest;
    using Response = Session;

    static void ConstructQueryParameters(const Request&, QueryParameters&) {}

    static void ConstructHeaders(const Request&, HeaderMap&) {}
};

} // namespace core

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
//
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

namespace {

// Installs the recovery hook on the client.
//
// **Two strategies, chosen by what the player has** (T18). A player with a refresh token
// refreshes. A player without one re-runs the original auth call using the persisted
// identifier - which is the only option on every MVP auth path, because guest and white-label
// both return a plain `PostSessionResponse` with no refresh token. That works because guest
// continuity already depends on the identifier surviving a restart.
//
// **Installed from every auth entry point**, so a game that authenticates needs nothing. A
// game that only restores calls `EnableSessionRecovery` once at startup, because `core` cannot
// reach `auth` to install it (D17) and a new process starts with no hook.
//
// **The hook is per player, not per client.** It is consulted with the ULID of the player whose
// request was rejected, and it answers "can *this* player recover" - so a client holding a
// guest and a platform-authenticated player recovers the guest and leaves the other alone. A
// client-wide "recovery is on" flag could not express that, and would either recover a player
// it cannot or refuse one it could.
void InstallSessionRecovery(Client& ll)
{
    ll.SetSessionRecoveryHook(
        [&ll](const std::string& player_ulid, std::function<void(bool)> on_done) -> bool {
            // **The adopter's permission, checked first.** A game that turned recovery off
            // gets the 401 delivered, which is what it asked for.
            if (!ll.GetConfig().recover_rejected_sessions) {
                return false;
            }

            const Optional<Session> cached = ll.GetCachedSession(player_ulid);

            // **A refresh token is the cheap path**, and the only one that does not re-run an
            // auth call. No MVP auth path issues one, so this is currently unreachable - it
            // is here because T15/T16 and the platform paths will populate it, and a recovery
            // that silently ignored a token it had would be a bug waiting for the first
            // platform auth.
            if (cached.has_value() && !cached->refresh_token.empty()) {
                // Not implemented: no MVP path issues a refresh token, so there is no
                // endpoint to call and no way to test it. Reporting "cannot recover" is
                // honest; pretending to refresh would be worse.
                return false;
            }

            // The identifier path. A guest re-authenticates with the identifier its account
            // was created with, so it comes back as the same player rather than a new one.
            //
            // **The identifier is passed explicitly**, not left to the staging slot: the slot
            // is consumed on use, and a recovery that relied on it would work once and then
            // silently create a new account on the second attempt.
            //
            // **No identifier means this player cannot recover**, which is the per-player
            // capability check: a platform-authenticated player has no guest identifier, so
            // it is not recovered even with `recover_rejected_sessions` true. That is the
            // honest answer rather than a failed attempt.
            const Optional<std::string> identifier = ll.GetGuestIdentifier(player_ulid);
            if (!identifier.has_value() || identifier->empty()) {
                return false;
            }

            GuestSessionInputs inputs;
            inputs.guest_identifier = *identifier;

            StartGuestSession(ll, inputs,
                              [on_done](Result<Session> result) { on_done(result.Ok()); });
            return true;
        });
}

} // namespace

void EnableSessionRecovery(Client& ll)
{
    InstallSessionRecovery(ll);
}

RequestId StartGuestSession(Client& ll, SessionCallback on_done)
{
    return StartGuestSession(ll, GuestSessionInputs(), std::move(on_done));
}

RequestId StartGuestSession(Client& ll, const GuestSessionInputs& inputs,
                            SessionCallback on_done)
{
    const Config& config = ll.GetConfig();

    // **Installs the recovery hook on first use.** `core` cannot call `auth` (D17), so the
    // module that knows how to re-authenticate is the one that registers the ability. Doing
    // it here rather than in a separate `Install()` call means an adopter who links `auth`
    // and starts a session gets recovery without having to know it exists.
    //
    // **Idempotent and cheap**: the hook is a lambda over the client, and re-installing it on
    // every session start is a single assignment.
    InstallSessionRecovery(ll);

    GuestSessionRequest request;
    request.game_key          = config.game_key;
    request.game_version      = config.game_version;
    request.platform          = Platform::Guest;
    request.player_identifier = ResolveGuestIdentifier(ll, inputs);

    if (inputs.optionals.has_value()) {
        const SessionOptionals& in = *inputs.optionals;

        request.optionals.timezone             = ResolveSessionTimezone(ll, in);
        request.optionals.player_name          = in.player_name;
        request.optionals.auto_create_profile  = in.auto_create_profile;
        request.optionals.check_dlc            = in.check_dlc;
        request.optionals.referral_code        = in.referral_code;
        request.optionals.referral_program_key = in.referral_program_key;

        request.has_optionals = !request.optionals.timezone.empty() ||
                                !request.optionals.player_name.empty() ||
                                !request.optionals.auto_create_profile ||
                                request.optionals.check_dlc ||
                                !request.optionals.referral_code.empty() ||
                                !request.optionals.referral_program_key.empty();
    } else {
        // No optionals supplied, but the timezone is still resolved: it is a config-level
        // concern rather than a per-call one, and a game that set `Config::timezone` expects
        // it to be sent.
        request.optionals.timezone = ResolveSessionTimezone(ll, SessionOptionals());
        request.has_optionals      = !request.optionals.timezone.empty();
    }

    return core::Send<core::GuestSessionDef>(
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
        [&ll, player_ulid = player.GetPlayerUlid(), on_done](Result<core::EndSessionDef::Response> result) {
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
