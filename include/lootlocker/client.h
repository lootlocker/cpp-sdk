#pragma once

// The client (D5, D20). The only object an adopter owns.
//
// It is not a singleton, it starts no thread, and it exposes no player-scoped feature
// methods: those live on `Player` (D29). What stays here is what is game-scoped - the pump,
// the seams, the event system, and the per-player state store. Constructing one starts
// nothing; requests move only when someone calls `Update()`.

#include <lootlocker/config.h>
#include <lootlocker/result.h>
#include <lootlocker/session.h>

#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace lootlocker {

class Client;
class IStateWriter;

// `Optional<T>` is `std::optional` behind our own name, so the type can change later without
// a breaking change (D1).
template <typename T>
using Optional = std::optional<T>;

namespace core {
class Executor;

// The internal access point a module uses to reach the queue.
//
// Declared here rather than in a `src/` header because a module target has to be able to
// name it, and a module may include `core`'s internals (D18). An adopter cannot use it:
// `src/` is not on their include path, so the definition is unreachable even though the
// declaration is visible.
//
// This is the seam `core::Send<Definition>()` is built on (T13). It is not test
// scaffolding.
Executor& GetExecutor(Client& client);
} // namespace core

class Client {
public:
    // Validates the config and throws nothing: a bad config is reported through
    // `ConfigError()`, because a constructor cannot return a `Result` and the SDK does not
    // throw (D7).
    //
    // A client with an invalid config is inert: `Update()` returns false, every request is
    // rejected with `InvalidConfig`, and nothing is sent. That is deliberate - a game that
    // ships a bad config gets a clear error in its log rather than a crash at startup.
    explicit Client(const Config& config);
    ~Client();

    Client(const Client&)            = delete;   // one owner, no copies
    Client& operator=(const Client&) = delete;

    // Drives the queue. Returns false when nothing is in flight and nothing is queued.
    //
    // Does a frame's worth of work, not one item: it polls, retries, promotes and delivers
    // in one call. Callbacks fire here, on the calling thread (D5).
    bool Update();

    // The config the client was built with, after validation.
    const Config& GetConfig() const;

    // Empty when the config was usable. Set when it was not, and the client is inert.
    const Error& ConfigError() const;

    // Replaces the transport. The client observes it through a `weak_ptr`, so the adopter
    // keeps ownership and a transport that dies is detected rather than dereferenced.
    //
    // Returns false when the replacement was refused because requests are still in flight.
    // An in-flight transfer id is meaningful only to the transport that issued it, so
    // swapping underneath would strand the old transfer. Drain first, then replace.
    bool SetTransport(std::weak_ptr<IHttpTransport> transport);

    // The transport in use, for a test or a wrapper that needs to inspect it. Empty when
    // the client has none, which happens when curl was not built in and nothing was
    // injected.
    std::weak_ptr<IHttpTransport> GetTransport() const;

    // A per-client identifier, sent as `LL-Instance-Identifier`.
    //
    // Generated once when the client is constructed and stable for its lifetime, so the
    // backend can tell two clients in one process apart (D20) and a support ticket can be
    // tied to a session. Not a security token: it identifies a client instance, nothing
    // more.
    const std::string& GetInstanceIdentifier() const;

    // Replaces the state writer. The client observes it through a `weak_ptr`, so the
    // adopter keeps ownership.
    //
    // Unlike `SetTransport`, this is allowed at any time, because a state writer has no
    // in-flight state to strand. That is a property of the implementation rather than an
    // invitation: swapping the writer mid-game is not a use case anyone has, and a game
    // that does it will find the new writer knows nothing the old one had already stored.
    // Set it once, before the first request.
    //
    // An empty or dead `weak_ptr` falls back to the default `FileStateWriter`.
    void SetStateWriter(std::weak_ptr<IStateWriter> writer);

    // The state writer in use. Never empty: the client always has one, defaulting to
    // `FileStateWriter`.
    std::weak_ptr<IStateWriter> GetStateWriter() const;

    // The session, if one has been started.
    //
    // Returns a reference to the client's own copy rather than a value, so a per-frame read
    // costs nothing. `HasSession()` is the cheap check; `GetSession()` is only valid when it
    // is true.
    bool HasSession() const;

    // Precondition: `HasSession()`. Dereferencing without checking is a precondition
    // violation, the same contract as `Result::Value()`.
    const Session& GetSession() const;

    // Sets the session directly, without a network call.
    //
    // For a game that restores a session from its own storage, and for a test. The SDK does
    // not call this itself: `auth::AuthenticateGuestPlayer` sets the session when the
    // response arrives.
    void SetSession(const Session& session);

    // Clears the session. Does not call the API - `auth::EndSession` is the call that ends
    // a session server-side.
    void ClearSession();

    // --- per-player state (D8, D29) ----------------------------------------

    // Reads the persisted players from the state writer.
    //
    // **Explicit, not implicit on construction**, because D9 says the SDK reads no file on
    // its own. Call it once at startup. Calling it twice is a no-op.
    void RestoreSession();

    // The ULIDs this client knows about, in the order they were first saved.
    std::vector<std::string> ListCachedPlayers() const;

    // The player whose session is the client's "current" one: the most recently saved or
    // updated player, or empty when the client knows none.
    //
    // **Not `ListCachedPlayers().back()`.** That is first-save order, so it does not move
    // when an existing player is updated: saving ULID1, then ULID2, then updating ULID1
    // leaves the order as `[ULID1, ULID2]`, and `back()` would still name ULID2 even though
    // ULID1 is the player that was just authenticated. This is what `HasSession()` and
    // `GetSession()` mean by "my session" in a single-player game, and what the current-player
    // `Send` overload attaches a token for.
    std::string ActivePlayer() const;

    // A player's session, or `Optional` empty when the player is unknown or has no session.
    //
    // `Optional` rather than a reference because a restored player has an identity but no
    // token until it authenticates again - a state a bare reference cannot represent.
    Optional<Session> GetCachedSession(const std::string& player_ulid) const;

    // The session token for a player, or empty when it has none. This is what the executor
    // reads at send time.
    std::string GetSessionToken(const std::string& player_ulid) const;

private:
    // The correct form: the function is declared in `core` above, so the friend
    // declaration names it qualified rather than declaring a new one in this scope.
    friend core::Executor& core::GetExecutor(Client& client);

    struct Impl;
    std::unique_ptr<Impl> m_impl;
};

} // namespace lootlocker
