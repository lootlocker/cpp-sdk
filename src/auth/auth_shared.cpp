#include "auth_shared.h"

#include <lootlocker/timezone.h>

#include <utility>

namespace lootlocker {
namespace auth {
namespace detail {

void to_json(JsonBuilder& b, const SessionOptionalsBody& in)
{
    if (!in.timezone.empty()) {
        b.Set("timezone", in.timezone);
    }
    if (!in.player_name.empty()) {
        b.Set("player_name", in.player_name);
    }
    if (!in.auto_create_profile) {
        b.Set("auto_create_profile", false);
    }
    if (in.check_dlc) {
        b.Set("check_dlc", true);
    }
    if (!in.referral_code.empty()) {
        b.Set("referral_code", in.referral_code);
    }
    if (!in.referral_program_key.empty()) {
        b.Set("referral_program_key", in.referral_program_key);
    }
}

std::string ResolveSessionTimezone(Client& ll, const SessionOptionals& optionals)
{
    const Config& config = ll.GetConfig();

    const std::string& override_value =
        optionals.timezone.empty() ? config.timezone : optionals.timezone;

    return ResolveTimezone(config.timezone_provider.lock().get(), override_value,
                           config.send_timezone);
}

bool BuildOptionals(Client& ll, const SessionOptionals& in, SessionOptionalsBody& out)
{
    out.timezone             = ResolveSessionTimezone(ll, in);
    out.player_name          = in.player_name;
    out.auto_create_profile  = in.auto_create_profile;
    out.check_dlc            = in.check_dlc;
    out.referral_code        = in.referral_code;
    out.referral_program_key = in.referral_program_key;

    return !out.timezone.empty() || !out.player_name.empty() || !out.auto_create_profile ||
           out.check_dlc || !out.referral_code.empty() || !out.referral_program_key.empty();
}

bool BuildDefaultOptionals(Client& ll, SessionOptionalsBody& out)
{
    // No optionals supplied, but the timezone is still resolved: it is a config-level
    // concern rather than a per-call one, and a game that set `Config::timezone` expects it
    // to be sent.
    out.timezone = ResolveSessionTimezone(ll, SessionOptionals());
    return !out.timezone.empty();
}

void InstallSessionRecovery(Client& ll)
{
    ll.SetSessionRecoveryHook(
        [&ll](const std::string& player_ulid, std::function<void(bool)> on_done) -> bool {
            // **The adopter's permission, checked first.** A game that turned recovery off
            // gets the 401 delivered, which is what it asked for.
            if (!ll.GetConfig().recover_rejected_sessions) {
                return false;
            }

            const Optional<Session> cached = ll.GetCachedSession(player_ulid);

            // **A refresh token is the cheap path**, and the only one that does not re-run an
            // auth call. No MVP auth path issues one, so this is currently unreachable - it
            // is here because the platform paths will populate it, and a recovery that
            // silently ignored a token it had would be a bug waiting for the first platform
            // auth.
            if (cached.has_value() && !cached->refresh_token.empty()) {
                // Not implemented: no MVP path issues a refresh token, so there is no
                // endpoint to call and no way to test it. Reporting "cannot recover" is
                // honest; pretending to refresh would be worse.
                return false;
            }

            // The identifier path. A guest re-authenticates with the identifier its account
            // was created with, so it comes back as the same player rather than a new one.
            //
            // **The identifier is passed explicitly**, not left to the staging slot: the slot
            // is consumed on use, and a recovery that relied on it would work once and then
            // silently create a new account on the second attempt.
            //
            // **No identifier means this player cannot recover**, which is the per-player
            // capability check: a platform-authenticated player has no guest identifier, so
            // it is not recovered even with `recover_rejected_sessions` true. That is the
            // honest answer rather than a failed attempt.
            const Optional<std::string> identifier = ll.GetGuestIdentifier(player_ulid);
            if (!identifier.has_value() || identifier->empty()) {
                return false;
            }

            GuestSessionInputs inputs;
            inputs.guest_identifier = *identifier;

            StartGuestSession(ll, inputs,
                              [on_done](Result<Session> result) { on_done(result.Ok()); });
            return true;
        });
}

} // namespace detail

void EnableSessionRecovery(Client& ll)
{
    detail::InstallSessionRecovery(ll);
}

} // namespace auth
} // namespace lootlocker
