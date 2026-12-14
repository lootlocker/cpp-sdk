// Tier 2 (D14): a consumer that links only LootLocker::auth.
//
// This file is the target-graph assertion. It includes only the auth header and links
// only the auth target, so if auth ever grows a dependency on broadcasts — or if the
// include-path boundary (D18) leaks — this stops compiling or linking.
//
// **It also names the recovery entry points**, so the public surface the docs describe is
// the surface that actually compiles. A function that exists but is never referenced from
// outside the library is a function whose signature nobody has checked.

#include <lootlocker/auth.h>
#include <lootlocker/client.h>
#include <lootlocker/config.h>
#include <lootlocker/version.h>

#include <cstdio>

int main()
{
    std::printf("consumer_auth built against LootLocker %s\n",
                lootlocker::GetVersionString());

    lootlocker::Config config;
    config.domain_key   = "consumer-domain";
    config.game_api_key     = "consumer-game";
    config.game_version = "1.0.0";

    // **Recovery is on by default**, so this is the whole of what a game that authenticates
    // has to do. The flag is shown here because turning it off is the only other choice.
    config.recover_rejected_sessions = true;

    lootlocker::Client client(config);

    // The restore-only flow: no fresh authentication, so the hook has to be installed
    // explicitly. `core` cannot reach `auth` to do it (D17).
    lootlocker::auth::EnableSessionRecovery(client);

    return 0;
}
