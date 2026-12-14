#pragma once

// The per-player state store (D8, D29, T12b). Internal: `lootlocker::core::` is not on an
// adopter's include path (D18).
//
// **Why per-player and not flat.** A flat key cannot represent two players in one process,
// and D29 makes players first-class. The layout is Unity's: a metadata record naming the
// saved ULIDs, plus one record per player loaded lazily.
//
// **Why the metadata record is load-bearing rather than an optimisation.** `IStateWriter`
// has no enumeration API - it is a flat key-value store with `Has` and `Get` - so without a
// saved-ULID list an upgraded game cannot discover which players a previous run persisted.
// It would then silently create a new guest account, which is the exact failure D8 exists to
// prevent. The metadata record is written *before* any per-player record, so a crash
// mid-write leaves a discoverable player rather than an orphan.

#include <lootlocker/session.h>
#include <lootlocker/state_writer.h>

#include "optional.h"

#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace lootlocker {
namespace core {

// The prefix every SDK-owned key carries, **without a trailing separator**. The separator is
// added where the key is built, so the prefix and the separator are two decisions rather than
// one string that has to be read carefully to see where it ends.
//
// **A broader prefix is the adopter's job, in their `IStateWriter`.** A game that wants all
// its LootLocker data under its own namespace implements that in the writer it injects,
// because the writer is the only thing that knows the storage layout. Putting it in the SDK
// would mean the SDK guessing at a layout it does not own, and it would make the prefix
// unchangeable without a rebuild.
extern const char* const kKeyPrefix;

// The key holding the guest identifier to send on the *next* guest authentication.
//
// **A staging slot for crash recovery, not the source of truth for a session's identity.**
// The identifier is chosen before the request is sent, and the player's ULID is not known
// until the response arrives - so there is no record to key it by yet. It is written here
// before the request, because a crash between sending and receiving would otherwise lose the
// identifier and orphan the account the server just created.
//
// **It is not how a session learns its identifier** (T9h). The auth path carries the
// identifier on the request and passes it to `Client::SetSession`, so two overlapping guest
// starts cannot cross theirs. This slot is only the crash-recovery copy, and it is cleared
// once a session has succeeded - but only if it still holds that session's identifier, since
// a later start may have overwritten it.
//
// **The value already carries the prefix**, so every caller - auth, the client and the store -
// gets the same key without having to remember to apply it.
extern const std::string kGuestIdentifierKey;

// What the store knows about one player.
//
// **The full identity, not just the token.** The other SDKs store this set because a game
// needs it before it has a network round trip: "welcome back, <name>", routing to the right
// profile, and a support ticket that can be tied to a `public_uid` without being online.
struct PlayerRecord {
    std::string       player_ulid;
    Optional<Session> session;

    // The guest identifier, when this player authenticated as a guest. Kept separately from
    // the session because it must survive the session ending - losing it turns the player
    // into a new account on the next launch.
    std::string guest_identifier;

    // White-label credentials, populated by T15. Present now so there is no second
    // migration.
    std::string white_label_email;
    std::string white_label_token;

    // When this player was last active, as **server time** read from the response's `Date`
    // header - not a local clock.
    //
    // Go's `net/http` sets `Date` on every response automatically, so it is always present
    // and needs no backend change. This is strictly better than a local clock: a machine
    // whose clock is wrong, or whose timezone changed between runs, would otherwise order
    // players by a value that is not comparable across machines. Server time is one clock for
    // everyone, and **the SDK needs no clock for this** - which matters because `Clock` is an
    // adopter-injected seam.
    std::int64_t last_active_at = 0;
};

// The store. Owns no I/O policy: it reads and writes through the injected `IStateWriter`,
// which is what keeps the seam meaningful.
class PlayerStore {
public:
    // Supplies the writer to use, resolved at every read and write.
    //
    // **A resolver, not a captured `weak_ptr`.** The client's writer is a `weak_ptr` that
    // falls back to a lazily constructed `FileStateWriter`, and `SetStateWriter()` may
    // replace it at any time. A store that captured the handle once would be attached to
    // whatever existed at construction - an empty handle when nothing was injected, or a
    // dead one after the adopter's writer expired - so `SetSession` and `RestoreSession`
    // would silently do nothing. Resolving per call is what makes the store follow the
    // client's writer rather than a snapshot of it.
    //
    // Empty means "no writer", which degrades the store to in-memory rather than failing.
    using WriterResolver = std::function<std::shared_ptr<IStateWriter>()>;

    explicit PlayerStore(WriterResolver resolve_writer);
    ~PlayerStore();

    PlayerStore(const PlayerStore&)            = delete;
    PlayerStore& operator=(const PlayerStore&) = delete;

    // Reads the metadata record and loads every player it names.
    //
    // **Explicit, not implicit on construction**, because D9 says the SDK reads no file on
    // its own. The adopter calls this once at startup. Calling it twice is a no-op.
    //
    // **It loads the metadata list only, not every player's record.** A hardware owner who
    // has had ten friends over would otherwise load eleven players, several of whom may be
    // playing on other hardware at that moment. `RestoreSession(ulid)` loads one.
    void Restore();

    // The ULIDs the store knows about, in the order they were first saved.
    //
    // **ULIDs only, and that is not a claim about sessions.** A cached player *may* still
    // have a session attached - that is what makes it restorable - but the list does not
    // carry it, because a session in a list is a copy that goes stale. The list answers "who
    // is on disk"; `RestoreSession` answers "is this one still good".
    std::vector<std::string> ListPlayers() const;

    // The player whose session is the client's "current" one: the most recently saved or
    // updated player, or empty when the store knows none.
    //
    // **A ULID, not a `Player`.** Returning a `Player` would mean restoring, which can fail,
    // so the accessor would have a failure path of its own. Returning the ULID keeps one
    // failure path: the caller passes it to `RestoreSession`, which is the only thing that
    // can fail.
    //
    // **Tracked separately from `ListPlayers()`'s order**, which is first-save order and so
    // does not change when an existing player is updated. Saving ULID1, then ULID2, then
    // updating ULID1 leaves the order as `[ULID1, ULID2]` - so the order cannot answer
    // "which player did the caller just authenticate as", and `HasSession()` would report
    // ULID2's session after ULID1 was replaced.
    Optional<std::string> ActivePlayer() const;

    // A player's record, or nullptr when the ULID is unknown.
    const PlayerRecord* Find(const std::string& player_ulid) const;

    // Creates or replaces a player's record and persists it.
    //
    // **A replacement clears the fields the new record does not carry.** A prior
    // `player_<ulid>_session_token` would otherwise remain in the writer, and after a restart
    // `LoadRecord` would see that stale token and resurrect the old session. The record is
    // written whole, so a field absent from `record` is absent from the file.
    //
    // The metadata record is written first, so a crash between the two leaves a discoverable
    // player with no data rather than data with no discoverable player.
    void Save(const PlayerRecord& record);

    // Ends a player's session but keeps the identity, which is what guest continuity needs:
    // the next launch re-authenticates as the same player.
    void ClearSession(const std::string& player_ulid);

    // Removes the player entirely, including from the metadata record.
    void Erase(const std::string& player_ulid);

    // The session token for a player, or empty when it has none. This is what the executor
    // calls at send time (D29).
    std::string SessionToken(const std::string& player_ulid) const;

private:
    struct Impl;
    std::unique_ptr<Impl> m_impl;
};

} // namespace core
} // namespace lootlocker
