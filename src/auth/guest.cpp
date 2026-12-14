// Guest authentication (T14).
//
// `POST /game/v2/session/guest`. The MVP's primary auth path: no credentials, no platform,
// just an identifier the SDK generates once and reuses. **The reuse is the whole point** - a
// guest who loses their identifier silently becomes a new account with no inventory, so the
// SDK persists it (D8) and sends it back on the next launch.

#include <lootlocker/auth.h>

#include <lootlocker/json_builder.h>
#include <lootlocker/state_writer.h>

#include "auth_shared.h"
#include "core/definition.h"
#include "core/player_store.h"
#include "core/query_parameters.h"

#include <cstdio>
#include <random>
#include <string>
#include <utility>

namespace lootlocker {
namespace auth {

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


} // namespace

} // namespace auth

namespace core {

// The request body.
//
// **`optionals` is a nested object, not root fields.** The backend's `GuestInput` embeds
// `BaseInput` and carries `Optionals Optionals` tagged `json:"optionals"`, so a `timezone`
// at the root is silently ignored and the player gets UTC. Verified against
// `services/gamesession/models.go` rather than inferred from the Unity SDK.
struct GuestSessionRequest {
    std::string                   game_key;
    std::string                   game_version;
    std::string                   player_identifier;
    Platform                      platform = Platform::Guest;
    auth::detail::SessionOptionalsBody optionals;
    bool                          has_optionals = false;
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

namespace auth {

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
    detail::InstallSessionRecovery(ll);

    core::GuestSessionRequest request;
    request.game_key          = config.game_api_key;
    request.game_version      = config.game_version;
    request.platform          = Platform::Guest;
    request.player_identifier = ResolveGuestIdentifier(ll, inputs);

    if (inputs.optionals.has_value()) {
        request.has_optionals =
            detail::BuildOptionals(*inputs.optionals, request.optionals);
    } else {
        // **No optionals supplied means no `optionals` key on the wire.** The backend applies
        // its own defaults, and sending a timezone the caller never mentioned would be the
        // SDK deciding something it was not asked to decide.
        request.has_optionals = false;
    }

    return core::Send<core::GuestSessionDef>(        ll, request, [&ll, on_done](Result<Session> result) {
            if (result.Ok()) {
                // Stored on the client so subsequent requests carry `x-session-token` and
                // `GetSession()` returns it. Done here rather than by the caller, because a
                // caller that forgot would get a 401 on the next call with no clue why.
                ll.SetSession(result.Value());
            }
            on_done(std::move(result));
        });
}

} // namespace auth
} // namespace lootlocker
