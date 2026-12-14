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

// The identifier to send: the caller's, else a recovered one, else a new one.
//
// **The staging slot is consulted exactly once per client instance** (T9h). It exists for
// crash recovery: a value written before the request, so a process that dies between sending
// and receiving does not orphan the account the server just created. On the next run the slot
// still holds that identifier, and the first guest start adopts it.
//
// **Only the first start may adopt it.** Reading the slot on every start made it do a second
// job it cannot do safely: under two overlapping starts the slot still holds the first call's
// value when the second resolves, so both would send the same identifier and the second
// player would be created as the first. `ClaimGuestRecoverySlot` is what distinguishes "a
// previous run was interrupted" from "a request is in flight right now" - the slot looks
// identical in both cases, and only the client knows which it is.
//
// **Reuse across restarts comes from the player's record, not from this slot.** A game that
// wants to continue as a known player restores it and passes `guest_identifier` explicitly,
// which is what `Player`-based recovery already does. A fresh guest start is a fresh account,
// which is the correct reading of "start a guest session".
std::string ResolveGuestIdentifier(Client& ll, const GuestSessionInputs& inputs)
{
    std::shared_ptr<IStateWriter> writer = ll.GetStateWriter().lock();

    // Claimed before anything else, so a caller-supplied identifier also marks the slot as
    // spoken for - a later no-argument start must not adopt it.
    const bool may_recover = ll.ClaimGuestRecoverySlot();

    if (inputs.guest_identifier.has_value() && !inputs.guest_identifier->empty()) {
        if (writer) {
            writer->SetString(kGuestIdentifierKey, *inputs.guest_identifier);
        }
        return *inputs.guest_identifier;
    }

    // **A non-empty slot on the first start means the previous run was interrupted.** The
    // slot is cleared on success, so anything still there was never confirmed.
    if (may_recover && writer) {
        std::string staged;
        if (writer->GetString(kGuestIdentifierKey, staged) && !staged.empty()) {
            return staged;
        }
    }

    const std::string generated = GenerateGuestIdentifier();
    if (writer) {
        writer->SetString(kGuestIdentifierKey, generated);
    }
    return generated;
}


// Clears the staging key, but only if it still holds `identifier`.
//
// **The staging key survives a crash between sending and receiving**, which is why it is
// written before the request rather than after the response. Once a session has succeeded the
// identifier lives in the player's record, so the slot is cleared - otherwise the next guest
// start would read it and silently log back in as the same player, and two local guests could
// never coexist.
//
// **Only if it still holds ours** (T9h). A second guest start may have overwritten the slot
// while this request was in flight; erasing unconditionally would destroy *its* crash
// recovery, and the identifier it needs is not ours to discard.
void ConsumeStagedIdentifier(Client& ll, const std::string& identifier)
{
    std::shared_ptr<IStateWriter> writer = ll.GetStateWriter().lock();
    if (!writer) {
        return;
    }

    std::string staged;
    if (writer->GetString(kGuestIdentifierKey, staged) && staged == identifier) {
        writer->Erase(kGuestIdentifierKey);
    }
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

    return core::Send<core::GuestSessionDef>(
        ll, request,
        [&ll, identifier = request.player_identifier, on_done](Result<Session> result) {
            if (result.Ok()) {
                // **The identifier this session belongs to is the one that was sent**, not
                // whatever a shared slot happens to hold when the response arrives (T9h).
                // Two overlapping guest starts each carry their own, so neither can consume
                // the other's.
                ll.SetSession(result.Value(), identifier);

                // **The staging slot is cleared only if it still holds this identifier.** A
                // second guest start may have overwritten it while this request was in
                // flight, and erasing unconditionally would destroy that call's crash
                // recovery.
                ConsumeStagedIdentifier(ll, identifier);
            }
            on_done(std::move(result));
        });
}

} // namespace auth
} // namespace lootlocker
