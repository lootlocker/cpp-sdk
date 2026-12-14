// The broadcasts facade (T17, D29).
//
// **This file is the module boundary made concrete.** It is the only place that defines
// `Player::GetBroadcastsFacade()`, so an adopter who links `LootLocker::core` and
// `LootLocker::auth` but not `LootLocker::broadcasts` gets a link error the moment they call
// the accessor - and no error at all if they never do. Defining it in `player.cpp` would put
// the reference in `lootlocker_core`, which would drag this module into every adopter's link
// line and make the boundary nominal.
//
// It is a separate translation unit from `broadcasts.cpp` for the same reason: the facade is
// the part that names `Player`, and keeping it apart means the module's own code does not
// have to.

#include <lootlocker/broadcasts.h>
#include <lootlocker/client.h>
#include <lootlocker/player.h>

#include "broadcasts_def.h"
#include "core/definition.h"

#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace lootlocker {

BroadcastsFacade::BroadcastsFacade(Client& client, std::string player_ulid)
    : m_client(&client), m_player_ulid(std::move(player_ulid))
{
}

RequestId BroadcastsFacade::List(const broadcasts::ListOptions& opts,
                                 broadcasts::ListCallback on_done)
{
    core::ListBroadcastsRequest request;
    request.limit           = opts.limit;
    request.accept_language = opts.accept_language;

    // **The ULID is passed here, not read from the client.** That is the whole point of the
    // facade: the executor looks the token up by player, so a client with two players sends
    // each request with its own player's token. A client-wide lookup would send the first
    // player's token for the second player's request, which is a silent wrong-player bug.
    return core::Send<core::ListBroadcastsDef>(
        *m_client, request, m_player_ulid,
        [on_done](Result<core::ListBroadcastsResponse> response) {
            if (!response.Ok()) {
                // **The raw body is carried through.** D7 says it is populated on every
                // result, and it is the only way a caller can see what the server actually
                // said when the decode failed - which is the case it is most needed in.
                on_done(Result<std::vector<Broadcast>>::Fail(response.Error(),
                                                             response.RawBody()));
                return;
            }

            // The body is moved out rather than copied: a broadcast list can be large, and
            // the response object is about to be destroyed anyway.
            std::string raw_body = response.TakeRawBody();
            on_done(Result<std::vector<Broadcast>>::Ok(
                std::move(response.Value().broadcasts), std::move(raw_body)));
        });
}

RequestId BroadcastsFacade::List(broadcasts::ListCallback on_done)
{
    return List(broadcasts::ListOptions(), std::move(on_done));
}

BroadcastsFacade& Player::GetBroadcastsFacade()
{
    // **Constructed on first call, so the accessor always returns a valid reference.** A
    // `nullptr` return would push a null check onto every call site for a case that cannot
    // happen - the facade needs only the client and the ULID, both of which the handle
    // already has.
    //
    // The deleter is captured here, where `BroadcastsFacade` is complete. That is what lets
    // `player.h` hold a `shared_ptr` to a forward-declared type and still include no module
    // header.
    if (!m_broadcasts_facade) {
        m_broadcasts_facade = std::shared_ptr<BroadcastsFacade>(
            new BroadcastsFacade(*m_client, m_player_ulid),
            [](BroadcastsFacade* facade) { delete facade; });
    }
    return *m_broadcasts_facade;
}

} // namespace lootlocker
