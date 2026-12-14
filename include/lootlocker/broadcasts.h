#pragma once

// Broadcasts (T17, D29).
//
// **Player-scoped, and that is not obvious.** It reads like a game-wide announcement feed,
// but the backend mounts `GET /game/broadcasts/v1` behind `gameauth.Middleware`
// (`api/broadcastshttp/internal/game/routes.go`) and filters on the session's player,
// platform, timezone and last-seen. The segments system means two players in the same game
// are **not** guaranteed the same broadcasts, so this lives on `Player` rather than
// `Client`. Putting it on `Client` would be a correctness bug rather than a style choice.
//
// **The reserved keys are lifted into named fields and also left in `extra`.** An adopter
// who uses the ergonomic path never loses data, which is a deliberate difference from the
// Unreal SDK - that one drops them from the map.

#include <lootlocker/json_value.h>
#include <lootlocker/player.h>
#include <lootlocker/request_id.h>
#include <lootlocker/result.h>

#include <functional>
#include <map>
#include <string>
#include <vector>

namespace lootlocker {

// One language's localisations of one broadcast, with the reserved keys lifted.
//
// A wire mirror (D12): the fields are `snake_case` and match the JSON. The wire sends the
// localisations as an array of `{key, value}` pairs rather than as an object, so `extra` is
// built from that array.
struct BroadcastLocalization {
    std::string language_code;

    // Lifted from `ll.headline`, `ll.body`, `ll.image_url`, `ll.action` and `ll.action_name`
    // by the definition's `NormalizeResponse` (D27). Empty when the API did not send the key,
    // which is a legitimate state - a broadcast may carry only a headline.
    std::string headline;
    std::string body;
    std::string image_url;
    std::string action;
    std::string action_name;

    // Every localisation key, verbatim - **including the reserved ones**. Dropping them
    // would make the ergonomic path lossy, and an adopter who wants the raw map should not
    // have to choose between it and the named fields.
    std::map<std::string, std::string> extra;
};

struct Broadcast {
    std::string id;
    std::string name;
    std::string game_name;

    // Empty when the broadcast has no localisations. The backend marshals a nil Go slice as
    // `null`, so an absent key, an explicit `null` and an empty array all mean the same
    // thing here - and treating `null` as a decode error would fail a legitimate response.
    std::vector<BroadcastLocalization> languages;
};

// Decoders (D27). Declared here so the definition's decoder can find them by ADL, the same
// way `session.h` declares the session's.
Result<Empty> from_json(const JsonValue& j, BroadcastLocalization& out);
Result<Empty> from_json(const JsonValue& j, Broadcast& out);

namespace broadcasts {

struct ListOptions {
    // Required by the API, and 1 is its own default. The backend clamps a non-positive value
    // to 10 and anything above 100 to 100, so a caller who wants "as many as I can get" asks
    // for 100 rather than 0.
    int limit = 1;

    // Empty means "let the server decide". The backend parses it as an `Accept-Language`
    // list, keeps the first three tags and always adds `en` as a fallback.
    std::string accept_language;
};

using ListCallback = std::function<void(Result<std::vector<Broadcast>>)>;

} // namespace broadcasts

// The player-scoped facade (D29). Holds the client and the ULID - **not a `Player&`**,
// because a back-reference would make `Player` non-movable and break `Result<Player>`.
//
// Defined in `src/broadcasts/broadcasts_facade.cpp`, so an adopter who does not link this
// module gets a link error rather than a runtime null.
//
// **Precondition: the client this facade was made from is still alive.** The facade holds a
// raw pointer, exactly as `Player` does, and `Player::IsValid()` is the question to ask
// before reaching it. `broadcasts::List(Player&, ...)` checks for you; a caller that goes
// through `GetBroadcastsFacade()` directly has taken the handle's precondition on itself.
class BroadcastsFacade {
public:
    BroadcastsFacade(Client& client, std::string player_ulid);

    // GET /game/broadcasts/v1
    RequestId List(const broadcasts::ListOptions& opts, broadcasts::ListCallback on_done);
    RequestId List(broadcasts::ListCallback on_done);

private:
    Client*     m_client;
    std::string m_player_ulid;
};

namespace broadcasts {

// GET /game/broadcasts/v1
//
// The free-function form, for a caller that has a `Player` and no reason to reach for the
// facade. It delegates, so there is one implementation and one place the ULID is attached.
//
// **A handle whose client is gone fails with `Cancelled` rather than dereferencing it.** The
// callback fires inline in that one case, for the same reason `auth::EndSession`'s does: the
// executor lives in the client, so there is no queue left to deliver through.
RequestId List(Player& player, const ListOptions& opts, ListCallback on_done);
RequestId List(Player& player, ListCallback on_done);

} // namespace broadcasts
} // namespace lootlocker
