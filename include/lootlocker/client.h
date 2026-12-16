#pragma once

// The client (D5, D20). The only object an adopter owns.
//
// It is not a singleton, it starts no thread, and it exposes no player-scoped feature
// methods: those live on `Player` (D29). What stays here is what is game-scoped - the pump,
// The seams, the event system, and the per-player state store. Constructing one starts
// nothing; requests move only when someone calls `Update()`.

#include <lootlocker/config.h>
#include <lootlocker/events.h>
#include <lootlocker/optional.h>
#include <lootlocker/player.h>
#include <lootlocker/result.h>
#include <lootlocker/session.h>

#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>
namespace lootlocker {

class Client;
class IStateWriter;
class IScheduler;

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
    //
    // **The driver is named in the config, not here** (D5). `Config::scheduler` is the seam,
    // the same shape as `transport` and `state_writer`: an interface the adopter can override,
    // with an internal implementation available to name. Empty means caller-pumped, which is
    // the default and the only value that starts no thread.
    explicit Client(const Config& config);

    ~Client();

    Client(const Client&)            = delete;   // one owner, no copies
    Client& operator=(const Client&) = delete;

    // Drives the queue. Returns false when nothing is in flight and nothing is queued.
    //
    // Does a frame's worth of work, not one item: it polls, retries, promotes and delivers
    // in one call. Callbacks fire here, on the calling thread (D5).
    //
    // **With a scheduler attached, only the scheduler's thread may call this** (R15). The
    // first tick after an attach names that thread; a call from any other thread is refused,
    // does no work, and returns false - which stops a `while (Update())` loop rather than
    // letting two loops race over one queue. The refusal is logged once, because a host loop
    // that ignores it would otherwise fill the log at frame rate.
    //
    // The check is skipped entirely when no scheduler is attached, so the default
    // single-threaded contract is unchanged and costs nothing.
    //
    // **A callback must not destroy the `Client` it was invoked from.** A callback runs on the
    // tick thread, inside this call, so destroying the client there frees the executor while it
    // is still unwinding - and the destructor would be joining the very thread it is running
    // on. Destroy the client after the loop that drives it, or after the scheduler has stopped.
    // This is a constraint rather than a check, because there is no way to detect it that does
    // not itself touch freed memory.
    bool Update();

    // The central event system (D22, T11c).
    //
    // **On the client, not on `Player`** (D29): each event carries the player it is for, so a
    // game that holds several handles to one player does not get several subscriptions to the
    // same event. `Player` stays a thin, copyable, stateless view.
    //
    // **Subscribe once and hear about it whichever call triggered it.** A session can expire
    // from any request, at any time, with no call site to attach a callback to - which is the
    // whole reason this exists rather than a per-call callback.
    //
    // Handlers fire from `Update()` (D5), never from inside a request.
    EventSystem& Events();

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

    // The same, with the guest identifier the session belongs to.
    //
    // **The identifier travels with the session, not through a shared slot** (T9h). A guest
    // start knows which identifier it sent, so it passes it here and the record is joined to
    // the right account. A shared slot would let two overlapping guest starts cross their
    // identifiers - attaching the wrong one to a player, which is the exact failure D8 exists
    // to prevent.
    //
    // **An empty `guest_identifier` means "not a guest"**, which is what white label and
    // Steam pass. It does not clear an identifier the record already has.
    void SetSession(const Session& session, const std::string& guest_identifier);

    // Clears the session. Does not call the API - `auth::EndSession` is the call that ends
    // a session server-side.
    void ClearSession();

    // Clears one player's session, keeping the identity.
    //
    // **For `auth::EndSession`**, which knows which player it ended and must not rely on
    // "the active player" - a client with several players would otherwise clear whichever one
    // happened to be most recently saved.
    void ClearSessionFor(const std::string& player_ulid);

    // --- per-player state (D8, D29) ----------------------------------------

    // Reads the persisted players from the state writer.
    //
    // **Explicit, not implicit on construction**, because D9 says the SDK reads no file on
    // its own. Call it once at startup. Calling it twice is a no-op.
    //
    // **It loads the metadata list only, not every player's record.** A hardware owner who
    // has had ten friends over would otherwise load eleven players, several of whom may be
    // playing on other hardware at that moment. `RestoreSession(ulid)` loads one.
    //
    // **Named for what it does, not for the metaphor.** `Restore` alone was vague enough to
    // be unhelpful: it does not restore a session, it reads the index of what is on disk.
    void LoadPlayerStorage();

    // The ULIDs this client knows about, in the order they were first saved.
    //
    // **ULIDs only, and that is not a claim about sessions.** A cached player *may* still
    // have a session attached - that is what makes it restorable - but the list does not
    // carry it, because a session in a list is a copy that goes stale. The list answers "who
    // is on disk"; `RestoreSession` answers "is this one still good".
    std::vector<std::string> ListCachedPlayers() const;

    // The player whose session is the client's "current" one: the most recently saved or
    // updated player, or empty when the client knows none.
    //
    // **A ULID, not a `Player`.** Returning a `Player` would mean restoring, which can fail,
    // so the accessor would have a failure path of its own. Returning the ULID keeps one
    // failure path: the caller passes it to `RestoreSession`, which is the only thing that
    // can fail.
    //
    // **Tracked separately from `ListCachedPlayers()`'s order**, which is first-save order
    // and so does not move when an existing player is updated. Saving ULID1, then ULID2, then
    // updating ULID1 leaves the order as `[ULID1, ULID2]`, and `back()` would still name
    // ULID2 even though ULID1 is the player that was just authenticated.
    Optional<std::string> GetLastActivePlayer() const;

    // Restores one player's cached session and identity, and returns a handle for it.
    //
    // **Takes a non-optional ULID.** Restoring every cached player would mean a hardware
    // owner who has had ten friends over restores eleven players, several of whom may be
    // playing on other hardware at that moment. Restoring is a deliberate act on one player,
    // so the caller names it - after `ListCachedPlayers()` or `GetLastActivePlayer()`.
    //
    // **Returns `Optional<Player>`, not `Result<Player>`.** There is only one failure -
    // nothing cached for that ULID - so `Optional` collapses nothing. The caller
    // authenticates.
    //
    // **It does not ping.** A restored token is not authoritative, but checking it here would
    // cost a round trip on every restore, including the common case where the token is fine.
    // `Player::CheckSession()` is the check, and `last_active_at` is what makes it usually
    // unnecessary.
    Optional<Player> RestoreSession(const std::string& player_ulid);

    // A player's session, or `Optional` empty when the player is unknown or has no session.
    //
    // `Optional` rather than a reference because a restored player has an identity but no
    // token until it authenticates again - a state a bare reference cannot represent.
    Optional<Session> GetCachedSession(const std::string& player_ulid) const;

    // The session token for a player, or empty when it has none. This is what the executor
    // reads at send time.
    std::string GetSessionToken(const std::string& player_ulid) const;

    // Records that a player was active at `server_time` (UTC epoch seconds), and persists it.
    //
    // **Called on every successful authenticated call**, which is what makes the trust window
    // work: the backend extends the session on each one, so `last_active_at` is the moment the
    // 12-hour TTL started counting from. Without this the field would stay 0 for ever and
    // `IsSessionTrustworthy` could never take its fast path.
    //
    // `server_time` is the server's own clock, not the local one, so a machine whose clock is
    // wrong cannot make a token look fresher than it is.
    void MarkPlayerActive(const std::string& player_ulid, std::int64_t server_time);

    // When a player was last active, as UTC epoch seconds, or empty when the player is
    // unknown. `0` means "never active", which is not trustworthy.
    Optional<std::int64_t> GetPlayerLastActiveAt(const std::string& player_ulid) const;

    // The guest identifier a player's account was created with, or empty when it is unknown
    // or the player did not authenticate as a guest.
    //
    // **For session recovery** (T18): a guest whose token was rejected re-authenticates with
    // this identifier, so it comes back as the same player rather than a new account. It
    // survives `EndSession`, which is what makes that possible.
    Optional<std::string> GetGuestIdentifier(const std::string& player_ulid) const;

    // Claims the guest crash-recovery slot for this client instance, returning true the first
    // time and false afterwards.
    //
    // **The slot looks identical whether a previous run was interrupted or a request is in
    // flight right now**, and only the client knows which. A process that died between
    // sending and receiving leaves the identifier staged; a process with a request in flight
    // has also staged it. The first guest start of a client instance is the only one that can
    // be the former, so it is the only one allowed to adopt the value.
    //
    // **The claim is per client, and the slot is per writer.** Two clients sharing one
    // `IStateWriter` would each claim their first start, and the second would adopt the
    // first's in-flight identifier. That configuration is already unsupported for a stronger
    // reason - `PlayerStore` keeps the player list in memory and rewrites the whole metadata
    // record, so two clients on one writer clobber each other's players regardless. See
    // `Config::state_writer`.
    //
    // **Not for adopters.** It is public because the auth module has to reach it and `src/`
    // is not on an adopter's include path (D18), the same reason `SetSessionRecoveryHook` is.
    bool ClaimGuestRecoverySlot();

    // The server's time as of the most recent response, in UTC epoch seconds.
    //
    // **The server's clock, not the local one.** `last_active_at` comes from a response's
    // `Date` header, so comparing it against a local clock would be comparing two clocks - and
    // a machine whose clock is wrong would get the answer wrong in the direction that matters.
    // Falls back to the local UTC clock before the first response, which is the only moment
    // there is nothing better to use.
    std::int64_t GetServerTimeSeconds() const;

    // Whether this client is still alive.
    //
    // **For `Player::IsValid()`.** A handle holds a raw pointer to the client, so a handle
    // that outlived its client would dereference freed memory. The handle holds a `weak_ptr`
    // to a liveness token this client owns, so it can answer "is this still safe" without
    // touching the client at all - and without making the client shared-owned, which D20
    // rules out.
    bool IsAlive() const;

    // How to recover a rejected session, installed by the auth module (T18).
    //
    // **A seam, not a hardcoded call.** `core` must not depend on `auth` (D17), so the client
    // holds a hook and the auth module installs it. An adopter that links only `core` has no
    // hook, and a 401 is delivered as a failure - which is the honest answer, because there
    // is no session to recover.
    //
    // The hook returns true when recovery was started, in which case the rejected request is
    // held and retried once the callback fires with `true`. It returns false when there is
    // nothing to recover with.
    //
    // **Not for adopters.** It is public because a module target has to reach it and `src/`
    // is not on an adopter's include path (D18), the same reason `core::GetExecutor` is
    // declared here.
    void SetSessionRecoveryHook(
        std::function<bool(const std::string&, std::function<void(bool)>)> hook);

    // Takes the driver gate, so this client is driven by `scheduler` and refuses any other.
    //
    // **Public, because every `IScheduler` implementation has to call it.** `Attach` is handed
    // a `Client&` and must be able to register before it starts a thread; a private method
    // would be reachable by `BuiltInScheduler` and by nobody else, because friendship is not
    // inherited. Without this, a third-party scheduler cannot implement `Attach` at all.
    //
    // **Returns false when the client is already driven**, by this scheduler or another, or
    // when a previous driver is still shutting down. A scheduler that gets `false` must start
    // no thread and return `false` from its own `Attach`.
    //
    // **Takes the `shared_ptr`, not a reference.** The client holds the scheduler weakly, so it
    // needs an owning pointer - and recovering one with `shared_from_this()` would make
    // "the scheduler must be `shared_ptr`-owned" a runtime requirement that fails as
    // `bad_weak_ptr` (which terminates, since exceptions are off) rather than at the call site.
    // Passing it in makes the requirement visible in the signature.
    //
    // **Not for adopters.** It is the scheduler's half of the handshake; an adopter names a
    // scheduler in `Config` and never calls this.
    bool RegisterDriver(const std::shared_ptr<IScheduler>& scheduler);

    // Whether `scheduler` is the driver this client registered.
    //
    // **Public so an `IScheduler` implementation can answer its own `Attach`.** It is handed a
    // `Client&` and has no `shared_ptr` to itself, so it cannot register - but it must be able
    // to tell whether the client's constructor registered it, and refuse if it did not.
    //
    // **Not for adopters**, for the same reason as `RegisterDriver`.
    bool IsRegisteredDriver(const IScheduler& scheduler) const;

    // Gives the driver gate back, so the client is caller-pumped again.
    //
    // **Public for the same reason as `RegisterDriver`.** A scheduler that stops its own
    // ticker must tell the client it is no longer driven, or the client keeps refusing
    // caller-pumped `Update()` calls.
    //
    // **Call it only after the tick has finished.** Clearing the gate while a tick is in
    // flight lets another thread into the single-threaded executor. A scheduler that cannot
    // join its own thread - the self-detach case - must therefore release from the tick loop
    // after `Update()` returns, not from `Detach`.
    //
    // **Not for adopters**, for the same reason as `RegisterDriver`.
    void ReleaseDriver();

private:
    struct Impl;
    struct DriverGate;

    // Releases the driver gate through the gate object rather than through a `Client`.
    //
    // **For the deferred release, which runs after the client may already be destroyed.** A
    // scheduler that detaches itself from inside a callback cannot join its own thread, so it
    // releases the gate once the tick returns - and by then the `Client` object may be gone.
    // The gate has its own lifetime, so the release is a no-op rather than a use-after-free.
    //
    // **Private, because `DriverGate` is.** `BuiltInScheduler` is a friend, which is the only
    // caller.
    static void ReleaseDriver(std::weak_ptr<DriverGate> gate);

    // The gate, for a scheduler that has to hold it weakly.
    //
    // **Private, because `DriverGate` is.** `BuiltInScheduler` is a friend, which is the only
    // caller.
    static std::weak_ptr<DriverGate> GetGate(Client& client);

    // The liveness token a `Player` holds weakly. Private, because an adopter has no reason
    // to see it and `IsValid()` is the question they actually want to ask.
    std::weak_ptr<bool> GetLivenessToken() const;

    // The correct form: the function is declared in `core` above, so the friend
    // declaration names it qualified rather than declaring a new one in this scope.
    friend core::Executor& core::GetExecutor(Client& client);

    // A `Player` is constructed by the client and needs its liveness token.
    friend class Player;

    // **`BuiltInScheduler` is the only caller of the two private statics above**, which take a
    // `weak_ptr<Impl>` because the deferred release can run after the client is gone. A
    // third-party scheduler does not need them: it releases through the public `ReleaseDriver`
    // from its own tick loop, where the `Client` is still alive.
    friend class BuiltInScheduler;

    // **The tests assert on the gate directly**, because a second scheduler's refusal is
    // observable only through it - `IsRunning()` says whether a thread started, not whether
    // the client accepted the driver. A test-only friend keeps that assertion possible without
    // putting the handshake back on the public surface.
    friend struct SchedulerTestAccess;

    // **`unique_ptr`, because destroying the client from inside its own callback is
    // forbidden.** A callback runs on the tick thread, inside `Update()`, so destroying the
    // client there would free the executor while it is still unwinding - and no amount of
    // shared ownership fixes that, because the `Client` object itself is what the callback
    // would be destroying. The constraint is documented on `Update()` and costs the documented
    // use case nothing: a program that drives the client from a loop destroys it after the
    // loop, and one that uses a scheduler destroys it after the scheduler has stopped.
    std::unique_ptr<Impl> m_impl;
};
} // namespace lootlocker
