#include <lootlocker/player.h>

#include <lootlocker/client.h>

#include "session_validity.h"

#include <utility>

namespace lootlocker {

Player::Player(Client& client, std::string player_ulid)
    : m_client(&client), m_player_ulid(std::move(player_ulid)),
      m_client_alive(client.GetLivenessToken())
{
}

const std::string& Player::GetPlayerUlid() const
{
    return m_player_ulid;
}

Client& Player::GetClient() const
{
    // **No validity check here.** The precondition is documented on the declaration, and a
    // check that returned a reference would have nothing to return on failure - the caller
    // checks `IsValid()` first, which is the only shape that can fail cleanly.
    return *m_client;
}

bool Player::IsValid() const
{
    // **The token expiring is the signal, not a null check.** A handle holds a raw pointer to
    // the client, so a handle that outlived its client would dereference freed memory. The
    // `weak_ptr` expires when the client is destroyed, so this answers without touching the
    // client at all.
    //
    // The alternative - a `shared_ptr` to the client's state - would make `Client`
    // shared-owned and break D20's "one owner, no copies". Sharing a one-byte liveness token
    // is not sharing the client.
    return m_client != nullptr && !m_client_alive.expired();
}

Optional<Session> Player::GetSession() const
{
    // **Reads through to the client's store, never a copy.** A handle that cached a `Session`
    // would go stale the moment the session refreshed, and the store is the single source of
    // truth (D29). `Optional` because a handle can outlive its session.
    if (!IsValid()) {
        return Optional<Session>();
    }
    return m_client->GetCachedSession(m_player_ulid);
}

RequestId Player::CheckSession(std::function<void(Result<Empty>)> on_done)
{
    // **Wraps `core::CheckSession` rather than reimplementing it.** The executor needs the
    // same check to pre-check a token before dispatch, so the logic lives in core and both
    // call it. A facade that owned the only copy would make the executor either duplicate it
    // or reach through the facade.
    if (!IsValid()) {
        // A dead client is `NoSession`: there is nothing to check against. Delivered through
        // the callback rather than returned, so the caller sees the same shape as any other
        // failure.
        Error error;
        error.code    = ErrorCode::NoSession;
        error.message = "the client this player was created from no longer exists";
        on_done(Result<Empty>::Fail(std::move(error)));
        return RequestId();
    }
    return core::CheckSession(*m_client, m_player_ulid, std::move(on_done));
}

} // namespace lootlocker
