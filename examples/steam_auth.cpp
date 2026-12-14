// Steam auth, end to end (T16).
//
// **The SDK takes a ticket; it does not obtain one.** That is D6: no provider interface, no
// Steamworks dependency, no `#include <steam/steam_api.h>` anywhere in the library. A game
// that already links Steamworks has the ticket; a game that does not cannot use this path
// anyway. Putting the acquisition here rather than in the SDK keeps the library free of a
// dependency that only one platform needs.
//
// This example shows the whole shape: obtain the ticket, hand it to the SDK, drive `Update()`
// until the callback fires. The Steamworks calls are shown as comments rather than compiled,
// because linking Steamworks would make this example unbuildable for everyone who does not
// have it - and an example that only builds on one machine is not an example.

#include <lootlocker/auth.h>
#include <lootlocker/client.h>
#include <lootlocker/config.h>
#include <lootlocker/result.h>
#include <lootlocker/session.h>

#include <cstdio>
#include <string>

namespace {

// **Where the ticket comes from, in a real game.**
//
//   #include <steam/steam_api.h>
//
//   std::string GetSteamTicket()
//   {
//       // The auth session ticket is what the backend verifies. `GetAuthTicketForWebApi`
//       // is the modern call; `GetAuthSessionTicket` is the older one and still works.
//       std::uint8_t  buffer[1024];
//       std::uint32_t length = 0;
//       steam::HAuthTicket ticket =
//           SteamUser()->GetAuthTicketForWebApi("lootlocker", buffer, sizeof(buffer), &length);
//
//       // **Hex, not raw bytes.** The backend expects the ticket as a hex string, and
//       // sending the raw buffer would produce a ticket that never validates.
//       std::string hex;
//       for (std::uint32_t i = 0; i < length; ++i) {
//           char pair[3];
//           std::snprintf(pair, sizeof(pair), "%02x", buffer[i]);
//           hex += pair;
//       }
//
//       // **The ticket must stay alive until the session call completes.** Steam invalidates
//       // it when the handle is cancelled, so cancelling it before the callback fires makes
//       // the backend's verification fail with a ticket that looked valid when it was read.
//       // Keep `ticket` in scope until `on_done` runs, then call
//       // `SteamUser()->CancelAuthTicket(ticket)`.
//       return hex;
//   }
// The SDK's job starts here, with a string it never inspects.

} // namespace

int main()
{
    lootlocker::Config config;
    config.domain_key   = "your-domain-key";
    // **`game_api_key`, not `game_key`.** Steam is the path that takes the API key, and a
    // Steam-only configuration leaves `game_key` empty. Filling the wrong field here would
    // teach adopters a configuration that cannot authenticate.
    config.game_api_key = "your-game-api-key";
    config.game_version = "1.0.0";

    lootlocker::Client client(config);

    if (!client.ConfigError().Ok()) {
        std::printf("bad config: %s\n", client.ConfigError().message.c_str());
        return 1;
    }

    // In a real game this is `GetSteamTicket()` above.
    const std::string steam_ticket = "0123456789abcdef0123456789abcdef01234567";

    bool done = false;
    lootlocker::auth::StartSteamSession(
        client, steam_ticket, [&done](lootlocker::Result<lootlocker::Session> result) {
            done = true;
            if (!result.Ok()) {
                std::printf("steam auth failed: %s\n", result.Error().message.c_str());
                return;
            }
            std::printf("signed in as %s (%s)\n", result.Value().player_name.c_str(),
                        result.Value().player_ulid.c_str());
        });

    // **The callback fires from `Update()`, never synchronously** (D5). A game calls this once
    // per frame; this loop is what a program without a frame loop does instead.
    while (!done && client.Update()) {
    }

    return done ? 0 : 1;
}
