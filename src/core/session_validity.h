#pragma once

// Session validity (D29, T14a). Internal: `lootlocker::core::` is not on an adopter's include
// path (D18).
//
// **The SDK does not ping on every call.** The backend's session TTL is 12 hours
// (`defaultSessionExtension` in `services/gamesession/repository.go`), extended on every
// successful call. So a token that was last active recently is almost certainly alive, and
// `last_active_at` - already persisted, already server time - is what makes that checkable
// without a round trip.
//
// **This is the one copy of the logic.** `Player::CheckSession()` and the executor's
// pre-check both call it, because a facade that owned the only copy would make the executor
// either duplicate it or reach through the facade. The facade wraps this; it does not
// reimplement it.

#include <lootlocker/request_id.h>
#include <lootlocker/result.h>

#include <cstdint>
#include <functional>

namespace lootlocker {

class Client;

namespace core {

// The backend's session TTL, in seconds. A token that was last active longer ago than this
// is dead: the backend has expired it, and a request carrying it will fail with
// `Unauthorized`.
//
// **12 hours, matching `defaultSessionExtension`.** Not a guess: the backend extends the
// session by exactly this on every successful call, so a token's remaining life is this
// window measured from its last successful use.
constexpr std::int64_t kSessionTtlSeconds = 12 * 60 * 60;

// How long the SDK believes a token without checking, in seconds.
//
// **A quarter of the backend TTL, not the TTL itself** (owner, 2026-12-04). The window is not
// "how long is a token good for" - that is the backend's 12 hours and we do not change it.
// It is "how long can a player be idle before we stop believing the token", and in client
// land that is short: 3 hours is an eternity.
//
// **It costs nothing for an active player.** `last_active_at` is updated on every successful
// call, so a player who is actually playing never reaches this window. It only fires for a
// player who has genuinely been idle that long, which is exactly when a check is worth a
// round trip.
constexpr std::int64_t kSessionTrustWindowSeconds = 3 * 60 * 60;

// How long before the trust window closes a token is treated as doubtful, in seconds.
//
// **A margin, not a guess.** A token that expires while a request is in flight fails that
// request, and the caller has already committed to it. Treating the last ten minutes as
// doubtful means the pre-check pings rather than sending a request that is about to be
// rejected - one round trip instead of a failed call plus a retry.
//
// **Ten minutes, and it must stay smaller than the window.** A margin larger than the window
// would make every token doubtful, which is the same as having no window at all.
constexpr std::int64_t kSessionDoubtMarginSeconds = 10 * 60;

// Whether a token last active at `last_active_at` is worth trusting without a ping, given the
// current time `now`.
//
// **Both are UTC epoch seconds.** `last_active_at` is read from the response's `Date` header,
// which is UTC, so `now` must be UTC too - comparing against local time would be off by the
// machine's offset. `Clock::NowUtcSeconds()` is the source, not `NowMs()`, because the latter
// is monotonic and comparing a monotonic count against a wall-clock timestamp is meaningless.
//
// A `last_active_at` of 0 means "never active", which is not trustworthy: a restored player
// has an identity but no session, and a session with no recorded activity has no evidence
// behind it.
bool IsSessionTrustworthy(std::int64_t last_active_at, std::int64_t now);

// Pings the server to check whether a player's session token is still alive.
//
// **`Unauthorized` means the token is dead** - re-authenticate as the same player, keeping
// the identity so it does not become a new account. `NoSession` means there is nothing cached
// to check. `Ok` means the token is alive and the session has been extended by the backend.
//
// Returns the id the executor assigned. The callback fires on the thread that calls
// `Client::Update()` (D5).
RequestId CheckSession(Client& client, const std::string& player_ulid,
                       std::function<void(Result<Empty>)> on_done);

} // namespace core
} // namespace lootlocker
