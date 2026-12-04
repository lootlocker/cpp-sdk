#include <lootlocker/player.h>

#include <lootlocker/client.h>

#include "session_validity.h"

#include <utility>

namespace lootlocker {

Player::Player(Client& client, std::string player_ulid)
    : m_client(&client), m_player_ulid(std::move(player_ulid))
{
}

Client& Player::GetClient() const
{
    return *m_client;
}

const std::string& Player::GetPlayerUlid() const
{
    return m_player_ulid;
}

Optional<Session> Player::GetSession() const
{
    // **Reads through to the client's store, never a copy.** A handle that cached a `Session`
    // would go stale the moment the session refreshed, and the store is the single source of
    // truth (D29). `Optional` because a handle can outlive its session.
    return m_client->GetCachedSession(m_player_ulid);
}

RequestId Player::CheckSession(std::function<void(Result<Empty>)> on_done)
{
    // **Wraps `core::CheckSession` rather than reimplementing it.** The executor needs the
    // same check to pre-check a token before dispatch, so the logic lives in core and both
    // call it. A facade that owned the only copy would make the executor either duplicate it
    // or reach through the facade.
    return core::CheckSession(*m_client, m_player_ulid, std::move(on_done));
}

} // namespace lootlocker
