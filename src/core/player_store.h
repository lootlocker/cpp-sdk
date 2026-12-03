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

// The key holding the guest identifier to send on the *next* guest authentication.
//
// **Flat, not per-player, and that is not an oversight.** The identifier is chosen before
// the request is sent, and the player's ULID is not known until the response arrives - so
// there is no record to key it by yet. It is the staging value, and it must survive a
// restart: a crash between sending and receiving would otherwise lose the identifier and
// orphan the account the server just created.
//
// Once the session arrives, `Client::SetSession` copies it into the player's record, where
// it lives alongside the identity it belongs to. The two are the same value for the active
// guest, and neither can be derived from the other: this one exists before the ULID does.
//
// **It is live state, not a legacy key to delete.** An earlier version erased it on restore,
// which broke guest continuity outright: the next launch generated a new identifier and
// created a new account.
extern const char* const kGuestIdentifierKey;

// What the store knows about one player.
//
// The session is `Optional` because a player can be known without being authenticated: a
// restored identity has a ULID and a name but no token until it authenticates again.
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
    void Restore();

    // The ULIDs the store knows about, in the order they were first saved.
    std::vector<std::string> ListPlayers() const;

    // The player whose session is the client's "current" one: the most recently saved or
    // updated player, or empty when the store knows none.
    //
    // **`Optional`, not an empty string.** An empty ULID is a legal key - `SetSession` stores
    // a session that has no ULID under one - so a bare string cannot tell "no active player"
    // from "the active player is the one with no ULID". The two mean different things:
    // `HasSession()` is false for the first and asks the record for the second.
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
