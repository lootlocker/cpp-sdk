// Steam authentication (T16).
//
// `POST /game/session/steam`. The SDK takes an auth session ticket and does nothing else:
// obtaining one means linking Steamworks and running Steam, which is the host's job (D6).
// There is no provider interface here on purpose - a ticket is a string, and the SDK has no
// opinion about where it came from.

#include <lootlocker/auth.h>

#include <lootlocker/json_builder.h>

#include "auth_shared.h"
#include "core/definition.h"
#include "core/query_parameters.h"

#include <string>
#include <utility>

namespace lootlocker {

namespace core {

// The request body.
//
// **`game_api_key`, not `game_key`.** Steam is the path that takes the API key; guest and
// white label take `game_key`. The difference is real and is in the OAS, so it is not a typo
// to be normalised away.
//
// **`steam_app_id` is optional and usually absent.** The backend only needs it when the game
// has more than one Steam app ID configured, and sending an empty string would be a value
// rather than an omission.
struct SteamSessionRequest {
    std::string game_api_key;
    std::string steam_ticket;
    std::string steam_app_id;
    std::string game_version;

    auth::detail::SessionOptionalsBody optionals;
    bool                               has_optionals = false;
};

void to_json(JsonBuilder& b, const SteamSessionRequest& in)
{
    b.Set("game_api_key", in.game_api_key);
    b.Set("steam_ticket", in.steam_ticket);
    b.Set("game_version", in.game_version);

    // Omitted rather than sent empty: the backend distinguishes "no app ID given" from "an
    // app ID that matches nothing", and an empty string is the second.
    if (!in.steam_app_id.empty()) {
        b.Set("steam_app_id", in.steam_app_id);
    }

    // Omitted entirely when nothing is set: the backend defaults an absent `optionals` to
    // UTC, and an empty object is noise.
    if (in.has_optionals) {
        b.Set("optionals", in.optionals);
    }
}

// POST /game/session/steam
struct SteamSessionDef {
    static constexpr const char* kMethod = "POST";
    static constexpr const char* kPath   = "/game/session/steam";

    // A session response carries required fields, so an empty body is a malformed response
    // rather than a success. Without this a 200 with no body would become an all-default
    // `Session` and `HasSession()` would report true with no token.
    static constexpr bool kAllowEmptyResponse = false;

    // An authentication request is not an authenticated request, so it must not carry a
    // session token. A stale token from a previous session would otherwise be sent to an
    // endpoint that has no use for it.
    static constexpr bool kRequiresSession = false;

    using Request  = SteamSessionRequest;
    using Response = Session;

    static void ConstructQueryParameters(const Request&, QueryParameters&) {}

    static void ConstructHeaders(const Request&, HeaderMap&) {}
};

} // namespace core

namespace auth {

namespace {

// Both overloads differ only in whether an app ID is sent, so the body is built once.
RequestId StartSteamSessionWithAppId(Client& ll, const std::string& steam_ticket,
                                     const std::string& steam_app_id,
                                     const std::optional<SessionOptionals>& optionals,
                                     SessionCallback on_done)
{
    const Config& config = ll.GetConfig();

    // Every auth entry point installs the hook, so a game that authenticates gets recovery
    // without having to know it exists (T18).
    detail::InstallSessionRecovery(ll);

    core::SteamSessionRequest request;
    request.game_api_key = config.game_api_key;
    request.steam_ticket = steam_ticket;
    request.steam_app_id = steam_app_id;
    request.game_version = config.game_version;

    // **Steam takes optionals like every other session start.** An earlier version resolved
    // the timezone from the config and sent it unconditionally, which meant a game that never
    // mentioned a timezone still sent one - the SDK deciding something it was not asked to
    // decide. A caller that wants a timezone sets it here, using `ResolveTimezone` if it wants
    // the SDK's chain.
    if (optionals.has_value()) {
        request.has_optionals = detail::BuildOptionals(*optionals, request.optionals);
    }

    return core::Send<core::SteamSessionDef>(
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

} // namespace

RequestId StartSteamSession(Client& ll, const std::string& steam_ticket,
                            SessionCallback on_done)
{
    return StartSteamSessionWithAppId(ll, steam_ticket, std::string(), std::nullopt,
                                      std::move(on_done));
}

RequestId StartSteamSession(Client& ll, const std::string& steam_ticket,
                            const std::string& steam_app_id, SessionCallback on_done)
{
    return StartSteamSessionWithAppId(ll, steam_ticket, steam_app_id, std::nullopt,
                                      std::move(on_done));
}

RequestId StartSteamSession(Client& ll, const std::string& steam_ticket,
                            const SessionOptionals& optionals, SessionCallback on_done)
{
    return StartSteamSessionWithAppId(ll, steam_ticket, std::string(), optionals,
                                      std::move(on_done));
}

RequestId StartSteamSession(Client& ll, const std::string& steam_ticket,
                            const std::string& steam_app_id, const SessionOptionals& optionals,
                            SessionCallback on_done)
{
    return StartSteamSessionWithAppId(ll, steam_ticket, steam_app_id, optionals,
                                      std::move(on_done));
}

} // namespace auth
} // namespace lootlocker
