#pragma once

// Guest authentication (D16, T14).
//
// A guest session is the MVP's primary auth path: no credentials, no platform, just an
// identifier the SDK generates and persists. **The persistence is the whole point** - a guest
// who loses their identifier silently becomes a new account with no inventory, so the SDK
// stores it (D8).
//
// **A start with no identifier creates a new account.** It does not continue as the previous
// player. Continuity comes from restoring the player and passing its identifier explicitly,
// which is what `Player`-based recovery does - the identifier is in the player's record, and
// the record is what survives a restart.
//
// **The one exception is crash recovery.** If a previous run died between sending and
// receiving, the identifier it staged is still on disk, and the first start of the next run
// adopts it rather than orphaning the account the server created. That is recovery of an
// interrupted request, not continuity: it happens once, and only for a run that never
// confirmed a session.
//
// The identifier is generated here rather than by the caller, because a caller that has to
// invent one will invent a different one on the next launch.

#include <lootlocker/client.h>
#include <lootlocker/player.h>
#include <lootlocker/platform.h>
#include <lootlocker/request_id.h>
#include <lootlocker/result.h>
#include <lootlocker/session.h>

#include <functional>
#include <optional>
#include <string>

namespace lootlocker {

// The backend's `optionals` object, verbatim.
//
// **Named `optionals`, not `options`.** It is the backend's term for "a set of optional
// values", and `options` invokes a different meaning - configuration rather than
// per-request optional data. The other SDKs use the backend term for the same reason.
//
// Every field is optional, and the defaults are the backend's: an absent `timezone` means
// UTC, an absent `auto_create_profile` means true.
struct SessionOptionals {
    // IANA format. Empty means "resolve it": the injected provider, then the OS, then
    // `Etc/UTC` (D26).
    std::string timezone;

    // The player's display name. Empty means "leave it as it is".
    std::string player_name;

    // Whether to create a profile for a player who does not have one. Defaults to true;
    // false makes the session fail with a 404 for an unknown player.
    bool auto_create_profile = true;

    // Whether the client reports owning DLC, so the server reconciles ownership at session
    // start. Defaults to false.
    bool check_dlc = false;

    // The referrer's public UID, for attributing a referral on a first session. Ignored for
    // returning players.
    std::string referral_code;

    // The referral program the code redeems. Omit when the game has a single active program.
    std::string referral_program_key;
};

// Everything a guest session start takes.
//
// **An input struct rather than parameters plus overloads** (owner, 2026-11-26). Two
// optional parameters is four overloads and four is sixteen; a struct is one shape that
// gains fields without breaking callers. The zero-argument `StartGuestSession(ll, cb)` stays
// as the common call.
//
// Both fields are `Optional` because neither is required, and "unset" is a different
// statement from "set to empty" - the same distinction `Config::send_timezone` exists to
// preserve.
struct GuestSessionInputs {
    // The guest identifier to use. Unset means "generate a new one", which is what almost
    // every caller wants for a fresh account.
    //
    // **Unset does not mean "continue as the previous player".** A guest start with no
    // identifier creates a new account. To continue as a known player, restore it and pass
    // its identifier here - which is what `Player`-based recovery does. The one exception is
    // crash recovery: if a previous run died between sending and receiving, the first start
    // of the next run adopts the staged identifier rather than orphaning the account.
    //
    // **Not part of `optionals`.** The backend's `optionals` object does not contain it, and
    // muddling the two would make the SDK's shape disagree with the wire's.
    std::optional<std::string> guest_identifier;

    std::optional<SessionOptionals> optionals;
};

// The white-label credentials. Email and password, because that is what the login endpoint
// takes; the token it returns is the SDK's business, not the caller's.
struct WhiteLabelCredentials {
    std::string email;
    std::string password;
};

// The white-label login response, before the LootLocker session exists.
//
// **`session_token` here is the white-label token, not the game session token.** They are
// two different tokens from two different endpoints, and conflating them is the mistake this
// type exists to make impossible: a caller that stored this one as the session token would
// send it as `x-session-token` and get a 401 on every call.
//
// **Only `session_token` is modelled, and that is the whole response.** The login endpoint
// returns the white-label user (`id`, `game_id`, `email`, the timestamps) and no player
// identity at all - the player does not exist until the exchange creates one. So there is no
// `player_ulid` or `public_uid` to carry here, and inventing them would be a field that is
// always empty.
struct WhiteLabelSession {
    std::string session_token;
};

using SessionCallback = std::function<void(Result<Session>)>;

// The white-label login result, before the exchange. Separate from `SessionCallback` because
// the token it carries is not a session token.
using WhiteLabelCallback = std::function<void(Result<WhiteLabelSession>)>;

// `Result<Empty>` rather than `Result<void>`: a `void` specialisation is a second code path
// through every generic helper for no gain, and `Empty` is one empty struct.
using EndSessionCallback = std::function<void(Result<Empty>)>;

// The sign-up response. `Result<WhiteLabelSession>` because that is the sketched signature,
// and the token in it is **empty**: sign-up creates the account and returns the white-label
// user, but no session token - the caller logs in afterwards. The type is reused rather than
// inventing a second one for a result that carries nothing.
using SignUpCallback = std::function<void(Result<WhiteLabelSession>)>;

namespace auth {

// POST /game/v2/session/guest
//
// Starts a guest session and stores it on the client, so subsequent requests carry
// `x-session-token` and `Client::GetSession()` returns it.
//
// **The identifier is resolved in this order:** `inputs.guest_identifier` if set, then a
// staged identifier from an interrupted previous run (first start of a client instance only),
// then a newly generated one. Whatever is chosen is persisted before the request is sent, so
// a crash between sending and receiving does not lose it and orphan the account.
//
// **A start with no identifier creates a new account.** It does not continue as the previous
// player - that requires restoring the player and passing its identifier, which is what
// `Player`-based recovery does. The staged-identifier case is crash recovery, not continuity.
//
// **The session token is never sent on this request.** An authentication request is not an
// authenticated request, so attaching a token to it is wrong by definition - and a stale
// token from a previous session would be sent to an endpoint that has no use for it.
//
// Returns the id the executor assigned. The callback fires on the thread that calls
// `Client::Update()` (D5).
RequestId StartGuestSession(Client& ll, SessionCallback on_done);

RequestId StartGuestSession(Client& ll, const GuestSessionInputs& inputs,
                            SessionCallback on_done);

// POST /white-label-login/login, then POST /game/v2/session/white-label
//
// Logs in a white-label player and stores the resulting session on the client.
//
// **Two requests, one call.** The login endpoint returns a white-label token that the game
// API does not accept; it has to be exchanged for a session token. Making the adopter do
// that by hand is how the other SDKs leak their internals, so the one-call form does both.
// `RequestWhiteLabelToken` and `StartWhiteLabelSession` below are the two halves, for a game
// that keeps its own white-label session across launches.
//
// **The white-label token never becomes the session token.** It is passed to the exchange
// and dropped; only the exchange answer is stored.
//
// Returns the id of the login request. The exchange is a second request with its own id, and
// it only exists once the login succeeds.
RequestId LogInWhiteLabel(Client& ll, const WhiteLabelCredentials& credentials,
                          SessionCallback on_done);

// POST /white-label-login/login
//
// The first half of `LogInWhiteLabel`, on its own: authenticates the white-label user and
// hands back the white-label token, without exchanging it.
//
// **The token is not a session token and is not stored.** A caller that wants a session
// passes it to `StartWhiteLabelSession`.
RequestId RequestWhiteLabelToken(Client& ll, const WhiteLabelCredentials& credentials,
                                 WhiteLabelCallback on_done);

// POST /game/v2/session/white-label
//
// The second half of `LogInWhiteLabel`, on its own: exchanges a white-label token for a
// session and stores it on the client.
//
// **The credentials are needed as well as the token**, because the exchange identifies the
// white-label user by login as well as by token.
RequestId StartWhiteLabelSession(Client& ll, const WhiteLabelCredentials& credentials,
                                 const std::string& white_label_token,
                                 SessionCallback on_done);

// POST /white-label-login/sign-up
//
// Creates a white-label account. **Does not log in**: the endpoint issues no session token,
// so the caller follows with `LogInWhiteLabel`.
//
// **A login that is already registered is a failure, not a success.** The backend answers
// `204 No Content` rather than an error, so the SDK turns that into an `ErrorCode::Http`
// failure with status 204 - otherwise the caller would be told the account was created when
// it was not.
RequestId SignUpWhiteLabel(Client& ll, const WhiteLabelCredentials& credentials,
                           SignUpCallback on_done);

// POST /game/session/steam
//
// Starts a session from a Steam auth session ticket and stores it on the client.
//
// **The SDK takes a ticket; it does not obtain one** (D6). Getting the ticket means linking
// Steamworks and running Steam, which is the host job - the SDK has no provider interface
// and no opinion about where the string came from. `examples/steam_auth.cpp` shows
// the host side.
//
// **No refresh token is issued on this path**, so `Session::refresh_token` is empty and there
// is nothing to refresh with. A game that needs a long-lived session re-authenticates with a
// fresh ticket.
//
// Returns the id the executor assigned. The callback fires on the thread that calls
// `Client::Update()` (D5).
RequestId StartSteamSession(Client& ll, const std::string& steam_ticket,
                            SessionCallback on_done);

// The same, for a game with more than one Steam app ID configured.
//
// **`steam_app_id` is optional on the wire and only needed in that case**, which is why it is
// an overload rather than a field on an inputs struct: the common call has nothing to say
// about it.
RequestId StartSteamSession(Client& ll, const std::string& steam_ticket,
                            const std::string& steam_app_id, SessionCallback on_done);

// Installs the recovery hook on this client (T18).
//
// **Recovery is on by default**, so a game that authenticates needs nothing: every auth entry
// point installs the hook. This call exists for the restore-only flow - after a restart the
// common path is `LoadPlayerStorage()` then `RestoreSession()` then a player-scoped request,
// with no fresh authentication, so nothing would have installed it. `core` cannot reach `auth`
// to install it itself (D17), and a new process starts with no hook.
//
// **Turning recovery off is `Config::recover_rejected_sessions = false`**, not the absence of
// this call. The flag is the adopter's permission; this is the mechanism.
//
// Idempotent and cheap: it assigns one `std::function`.
void EnableSessionRecovery(Client& ll);

// DELETE /game/v1/session
//
// Ends the player's session server-side and clears it locally, so a handle that outlives the
// call reports `NoSession` rather than a dead token.
//
// **Takes the player, not the client**, because ending a session is player-scoped: it ends
// *that* player's session and leaves any other player's alone. A client-wide version would
// have to guess which player the caller meant, which is the "default player" concept D29
// rejects.
//
// **The identity survives.** The guest identifier and the white-label credentials stay in the
// record, so the next launch re-authenticates as the same player rather than creating a new
// account. Ending a session is not deleting a player.
//
// **The local session is cleared on success only.** A failed call leaves the token in place,
// because the server may still consider it alive - clearing it locally would strand a player
// who could have kept playing.
//
// Returns the id the executor assigned. The callback fires on the thread that calls
// `Client::Update()` (D5).
RequestId EndSession(Player& player, EndSessionCallback on_done);

} // namespace auth
} // namespace lootlocker
