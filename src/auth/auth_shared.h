#pragma once

// What every auth path shares. Internal: `src/` is not on an adopter's include path (D18).
//
// **A module is a namespace, not a file.** `auth` holds guest, white label, Steam and
// end-session, and each lives in its own translation unit so they can be written and reviewed
// independently. What they genuinely share lives here, and only what they share: the
// backend's `optionals` object, the timezone resolution that feeds it, and the recovery hook
// that every entry point installs.
//
// **Nothing here is public.** The module's contract is `include/lootlocker/auth.h`, which
// stays one header: an adopter includes it and gets the whole module. Splitting the public
// header would fragment the contract for no gain, because a namespace does not need one file
// per name.

#include <lootlocker/auth.h>
#include <lootlocker/client.h>
#include <lootlocker/json_builder.h>

#include <string>

namespace lootlocker {
namespace auth {
namespace detail {

// The backend's `optionals` object, serialised only when it carries something.
//
// **Shared by every session-start path**, because all of them take it: guest, white label and
// Steam each embed `Optionals Optionals` tagged `json:"optionals"` in their request body.
// Verified against `services/gamesession/models.go` rather than inferred from the Unity SDK.
//
// The defaults are the backend's, so a field equal to its default is omitted rather than
// sent - which keeps the body small and makes "the caller did not care" visible on the wire.
struct SessionOptionalsBody {
    std::string timezone;
    std::string player_name;
    bool        auto_create_profile = true;
    bool        check_dlc           = false;
    std::string referral_code;
    std::string referral_program_key;
};

void to_json(JsonBuilder& b, const SessionOptionalsBody& in);

// Fills `out` from the caller's optionals, resolving the timezone.
//
// **The timezone is resolved even when the caller supplied no optionals at all.** It is a
// config-level concern rather than a per-call one, and a game that set `Config::timezone`
// expects it to be sent. Returns whether anything ended up set, which is what decides if the
// `optionals` object is emitted at all.
bool BuildOptionals(Client& ll, const SessionOptionals& in, SessionOptionalsBody& out);

// The same, for a caller that supplied no optionals.
bool BuildDefaultOptionals(Client& ll, SessionOptionalsBody& out);

// The timezone to send, or empty for "send none".
//
// **Delegates to the public `ResolveTimezone` helper** rather than reimplementing the chain.
// The first version did reimplement it and skipped the OS step, so a normal guest start
// ignored the machine timezone entirely - which is the bug the helper exists to prevent.
//
// The caller's option wins over `Config::timezone`, because a per-call value is more specific
// than a per-client one.
std::string ResolveSessionTimezone(Client& ll, const SessionOptionals& optionals);

// Installs the recovery hook on the client.
//
// **Every auth entry point calls this**, so a game that authenticates gets recovery without
// having to know it exists. A game that only restores calls `EnableSessionRecovery` once at
// startup, because `core` cannot reach `auth` to install it (D17) and a new process starts
// with no hook.
//
// **Idempotent and cheap**: the hook is a lambda over the client, and re-installing it on
// every session start is a single assignment.
void InstallSessionRecovery(Client& ll);

} // namespace detail
} // namespace auth
} // namespace lootlocker
