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

#include <memory>
#include <string>
#include <vector>

namespace lootlocker {
namespace core {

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
    // `writer` is held weakly, because the adopter owns it (D8). A dead writer means the
    // store degrades to in-memory rather than failing.
    explicit PlayerStore(std::weak_ptr<IStateWriter> writer);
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
