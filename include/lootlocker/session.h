#pragma once

// The session (D8, D12). A wire mirror: fields are `snake_case` and match the JSON exactly.
//
// This is the one type that is both a wire mirror and a persisted record, which is why its
// field set is exactly what D8 says to store and nothing more.

#include <lootlocker/json_value.h>
#include <lootlocker/result.h>

#include <cstdint>
#include <string>
#include <type_traits>

namespace lootlocker {

struct Session {
    std::string   session_token;
    std::string   player_identifier;
    std::string   player_ulid;
    std::string   public_uid;
    std::string   player_name;
    std::uint64_t player_id = 0;      // uint64 on the wire; see D4

    // When the player's account was created, as **UTC epoch seconds**.
    //
    // **Parsed, not a raw string** (owner, 2026-12-04). The wire field is RFC3339, and a
    // string that is never parsed is a string a game has to parse itself - which is how two
    // decoders end up disagreeing about whether a trailing `Z` counts as UTC. `0` means
    // "absent", which is the legitimate identity-only case: the API omits the field on some
    // auth paths, and a default of 0 is the correct reading rather than a silent default.
    //
    // **UTC, not local time.** The backend is in UTC, so comparing it against a local-time
    // value would be off by the machine's offset. `TryParseRfc3339` applies the offset, so
    // this is always UTC regardless of what the server sent.
    std::int64_t  player_created_at = 0;

    // The token that buys a new session without re-authenticating, when the auth path issues
    // one.
    //
    // **Empty on every MVP auth path.** Only the platform auth endpoints (Apple, Google,
    // Nintendo, Xbox, Epic, Meta, Discord) return a refresh token; `startGuestSession` and
    // the white-label exchange return a plain `PostSessionResponse`. So for the MVP this is
    // always empty, and recovery re-authenticates with the persisted identifier instead.
    // It is modelled now because T15/T16 and the platform paths will populate it, and a
    // second migration later is worse than an unused field now.
    std::string   refresh_token;

    bool          seen_before = false;

    // Whether the player has new grant information to check. Live: the backend computes it
    // per session in `CheckNotifications`.
    bool          check_grant_notifications = false;

    // `check_deactivation_notifications` is deliberately absent. The backend declares it on
    // `PostSessionResponse` but never populates it - `identity.PlayerSession` has no such
    // field, so `NewPostSessionResponse` cannot set it and it is always false. Modelling a
    // field that is always false invites a caller to branch on it.
};

// `player_id` must stay an unsigned 64-bit integer.
//
// **This guards against 2^53 JSON truncation** (D4, R9). The D4 spike showed both candidate
// parsers are exact by default, so the hazard is not the parser but a `double` field in our
// own structs - and the failure is silent, because a value above 2^53 loses precision
// without any error. The assert is what makes adding such a field a compile error rather
// than a support ticket.
static_assert(sizeof(Session::player_id) == 8 && !std::is_floating_point<decltype(Session::player_id)>::value,
              "player_id must be an unsigned 64-bit integer to survive 2^53 JSON truncation (D4, R9)");

// Decodes a session response (D27).
//
// **Which fields are required, and why that is not a silent default.** D23 says a missing
// field is a decode error rather than a zero, and that rule exists to stop a field the SDK
// depends on being silently defaulted. It does not mean every field is mandatory:
//
//   - `session_token`, `player_identifier`, `player_ulid`, `public_uid` and `player_id` are
//     required. Without them the session is unusable or the player cannot be identified,
//     and a default would be a lie.
//   - `player_name` is optional, because an absent name genuinely means "this player has
//     not set one". Defaulting it to empty is the correct reading, not a silent default.
//   - `player_created_at` and the three booleans are optional for the same reason: they are
//     display and notification hints, and the API omits them on some auth paths.
//
// **`player_created_at` is parsed to UTC epoch seconds, and a present value that is not an
// RFC3339 timestamp is a decode error.** Absent stays 0, which means "not set" - but a
// present value that cannot be parsed is a malformed response rather than a zero, because
// silently turning it into 0 would make a corrupt field look like a player whose account has
// no creation date.
Result<Empty> from_json(const JsonValue& j, Session& out);

// Serialises a session. Declared here so the `JsonBuilder::Set` template can find it by ADL
// at the point of instantiation - a definition later in the same translation unit is too
// late for a template that is instantiated before it.
class JsonBuilder;
void to_json(JsonBuilder& b, const Session& s);

} // namespace lootlocker
