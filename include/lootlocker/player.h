#pragma once

// The player-centric surface (D29, T14a). A `Player` is a thin view: a client pointer and a
// ULID. It owns nothing, so it is copyable and movable, and `Result<Player>` can come back
// from an auth callback.
//
// **This header forward-declares the facades and includes no module header.** Including it is
// cheap and pulls in nothing; an adopter includes `broadcasts.h` only if they call
// `GetBroadcastsFacade()`. Each module owns its own facade definition
// (`src/<module>/<module>_facade.cpp`), so an auth-only adopter does not link every feature
// library. A module that is not linked is a **link error**, not a runtime null.
//
// **The client must outlive every `Player` it produced.** `Client` is neither copyable nor
// movable, so a handle cannot be invalidated by a move - but it can outlive the client itself,
// and then it dangles. Stated rather than engineered around: the alternative is a
// `shared_ptr` to the client's state, which would make `Client` shared-owned and break D20's
// "one owner, no copies".
//
// **Destroying a `Player` removes the view, not the session.** The session lives in the
// client until `EndSession`.

#include <lootlocker/optional.h>
#include <lootlocker/request_id.h>
#include <lootlocker/result.h>
#include <lootlocker/session.h>

#include <functional>
#include <memory>
#include <string>

namespace lootlocker {

class Client;
class BroadcastsFacade;

class Player {
public:
    Player(const Player&)            = default;
    Player& operator=(const Player&) = default;
    Player(Player&&) noexcept        = default;
    Player& operator=(Player&&) noexcept = default;

    const std::string& GetPlayerUlid() const;

    // The client this handle was made from.
    //
    // **Precondition: `IsValid()`.** A handle can outlive its client, and this returns the
    // raw pointer the handle holds - so a caller that has not checked is dereferencing freed
    // memory. It exists because a facade needs to reach the client to send a request, and
    // there is no other way to name it from a handle.
    Client& GetClient() const;

    // Whether the client this handle was made from is still alive.
    //
    // **A handle can outlive its client**, because the handle holds a pointer. Every method
    // that touches the client checks this first and fails cleanly rather than dereferencing a
    // dead object - see `IsValid()` on the methods below.
    //
    // This is the honest answer to "can we tell if the client is gone": not without shared
    // ownership, which D20 rules out. What we can do is make the check explicit and cheap, so
    // a caller who cares can ask before using the handle.
    bool IsValid() const;

    // `Optional`, because a handle can outlive its session and a restored-but-not-
    // authenticated player has none. A bare reference would make both states
    // unrepresentable and force a default-constructed `Session`, which is a lie.
    //
    // **The session token is not guaranteed to be alive.** The backend's session TTL is 12
    // hours, extended on every successful call, so a token that was last active recently is
    // almost certainly alive - but it may have been revoked, or the session may have ended on
    // another machine. A call can fail with `ErrorCode::Unauthorized` at any time, and
    // `CheckSession()` is how a game finds out before it matters rather than after.
    Optional<Session> GetSession() const;

    // Pings the server to check whether this player's session token is still alive.
    //
    // **`Unauthorized` means the token is dead** - re-authenticate as the same player,
    // keeping the identity so it does not become a new account. `NoSession` means there is
    // nothing cached to check. `Ok` means the token is alive and the session has been
    // extended by the backend.
    //
    // **This wraps core functionality rather than being the only copy.** The executor needs
    // the same check to pre-check a token before dispatch, so the logic lives in `core` and
    // both this and the executor call it. A facade that owned the only copy would make the
    // executor either duplicate it or reach through the facade.
    //
    // **The SDK does not ping on every call.** `last_active_at` is persisted per player and
    // is server time, so the executor can pre-check against the 12-hour window without a
    // round trip and only ping when the token is old enough to be worth doubting. Calling
    // this directly is for a game that wants certainty at a specific moment - before a
    // purchase, say - not for every frame.
    //
    // Returns the id the executor assigned. The callback fires on the thread that calls
    // `Client::Update()` (D5).
    RequestId CheckSession(std::function<void(Result<Empty>)> on_done);

    // One per player-scoped module. Forward-declared here, so including this header pulls in
    // no module header; each module owns its own facade definition.
    //
    // Constructed on first call, so the accessor always returns a valid reference and there
    // is no null case. A module that is not linked is a link error, not a runtime null.
    //
    // The `Get` prefix is deliberate: `player.Broadcasts()` reads as "fetch the broadcasts",
    // which is an API call. `GetBroadcastsFacade()` cannot be misread.
    BroadcastsFacade& GetBroadcastsFacade();

private:
    // Only `Client` constructs a handle, because only it knows which ULIDs are cached.
    friend class Client;

    Player(Client& client, std::string player_ulid);

    Client*             m_client = nullptr;
    std::string         m_player_ulid;

    // **A `weak_ptr` to the client's liveness token, not a `shared_ptr` to the client.** It
    // expires when the client is destroyed, so `IsValid()` can answer without touching the
    // client - which is the whole point, because touching a destroyed client is the bug.
    std::weak_ptr<bool> m_client_alive;

    // The lazily constructed facade, one per module.
    //
    // **`shared_ptr`, not `unique_ptr`, because the handle must stay copyable.** `Result<Player>`
    // and `Optional<Player>` both copy the handle, and a `unique_ptr` member would make it
    // move-only - a breaking change to a type D29 says is copyable by design. A `shared_ptr`
    // also works with an incomplete type, so this header still includes no module header: the
    // deleter is captured where the type is complete, in the module's own translation unit.
    //
    // **Null until the first `Get`.** A handle that never touches a facade pays one null
    // pointer, and copying it copies a null pointer rather than bumping a refcount.
    //
    // Two copies of one handle share one facade, which is correct: a facade is an immutable
    // (client, ULID) pair, so there is nothing for them to disagree about.
    std::shared_ptr<BroadcastsFacade> m_broadcasts_facade;
};

} // namespace lootlocker
