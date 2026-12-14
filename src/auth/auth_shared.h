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
// **Every field is genuinely optional, and a default is omitted rather than sent.** The
// backend applies its own defaults - UTC for an absent timezone, true for an absent
// `auto_create_profile` - so sending a value the caller did not ask for is not a convenience,
// it is the SDK overriding a decision it was not given. An earlier version resolved the
// timezone automatically on every session start, which meant a game that never mentioned a
// timezone still sent one; that is the mistake this comment exists to prevent.
struct SessionOptionalsBody {
    std::string timezone;
    std::string player_name;
    bool        auto_create_profile = true;
    bool        check_dlc           = false;
    std::string referral_code;
    std::string referral_program_key;
};

void to_json(JsonBuilder& b, const SessionOptionalsBody& in);

// Fills `out` from the caller's optionals, and nothing else.
//
// **No timezone resolution here.** A caller that wants one sets `SessionOptionals::timezone`
// itself, using the public `ResolveTimezone` helper if it wants the SDK's chain. The SDK does
// not decide on the caller's behalf.
//
// Returns whether anything ended up set, which is what decides if the `optionals` object is
// emitted at all. A caller that supplied nothing gets `false`, and the request carries no
// `optionals` key - which is the honest representation of "I have no opinion".
bool BuildOptionals(const SessionOptionals& in, SessionOptionalsBody& out);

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
