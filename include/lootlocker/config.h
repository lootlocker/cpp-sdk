#pragma once

// Configuration (D9).
//
// The `Config` struct is the single runtime source of truth. Nothing is hard-coded and
// nothing is read implicitly: the SDK reads no file and no environment variable on its
// own. The file loader and the CLI parser are thin, optional helpers that *populate* the
// struct; the adopter calls them, or fills the struct by hand, or both in either order.
// Precedence is the adopter's business, not the SDK's.

#include <lootlocker/log.h>
#include <lootlocker/result.h>

#include <cstdint>
#include <memory>
#include <string>

namespace lootlocker {

class IStateWriter;
class IHttpTransport;
class IScheduler;
class TimezoneProvider;

// The execution queue's policy (D25). Ported from the Unreal SDK's behaviour, not its
// shape: the values are hard-won, the mechanism is ours.
struct QueueConfig {
    int  max_retries             = 5;
    int  backoff_factor          = 2;      // 50 ms, 100, 200, 400, ...
    int  initial_backoff_ms      = 50;
    int  max_in_flight           = 50;
    int  max_queue_size          = 5000;
    int  choke_warning_threshold = 500;
    int  request_timeout_seconds = 300;
    bool deny_when_backed_up     = true;
};

// The rate limiter's policy (D25).
//
// The moving-average threshold is *derived*, not configured separately, so the fraction
// and the effective per-bucket limit cannot disagree:
//
//   per_bucket_limit = floor(max_requests_per_tripwire * moving_average_fraction
//                            * seconds_per_bucket / tripwire_window_seconds)
//                    = floor(280 * 0.8 * 5 / 60) = 18
//
// `floor`, not round: the soft threshold must never be more permissive than the fraction
// says, or a client could sit above the intended rate indefinitely.
struct RateLimitConfig {
    bool   enabled                    = true;
    int    tripwire_window_seconds    = 60;
    int    max_requests_per_tripwire  = 280;
    int    seconds_per_bucket         = 5;
    double moving_average_fraction    = 0.8;   // of the tripwire rate
    int    moving_average_time_frames = 3;     // 3 x 60 s

    // The derived per-bucket limit. Not a field: computed, so it cannot drift.
    int PerBucketLimit() const;
};

// The only runtime input.
//
// A plain aggregate, so a game fills it directly.
//
// **The five injection seams are `weak_ptr`, not raw pointers.** The adopter owns their
// logger, state writer, transport and timezone provider; the SDK only observes them. A
// `weak_ptr` says exactly that, and it makes the dangerous case detectable: if the
// adopter's object dies while the client is still alive, `lock()` returns null and the
// SDK logs it and fails gracefully instead of dereferencing freed memory.
//
// The cost is that an injected object must be owned by a `shared_ptr`. A stack object
// cannot be observed this way, which is the price of the safety.
//
// `weak_ptr` rather than `shared_ptr` deliberately: a `shared_ptr` member would keep the
// object alive for the client's lifetime, which is ownership, not observation - and it
// would make the expiry check dead code.
struct Config {
    // Required. There is no host to talk to without a domain key: the base URL is
    // https://<domain_key>.api.lootlocker.com.
    std::string domain_key;

    // The Game API key.
    //
    // **One field, whatever the wire calls it.** The API is inconsistent - guest and
    // white-label bodies take `game_key`, Steam takes `game_api_key` - but that is an
    // inconsistency in the API, not a distinction an adopter should have to know about. It is
    // one key, and each definition writes it into whichever JSON field its endpoint expects.
    //
    // An earlier revision had two fields for this, which meant a Steam-only configuration
    // could set the wrong one and send an empty key. That is the class of bug a single field
    // makes impossible.
    std::string game_api_key;

    // Sent on every session start. Must be semver.
    std::string game_version;

    // `is_development` is a header, separate from the URL — a second, independent
    // environment switch.
    bool is_development = false;

    // Empty means derive from `domain_key`.
    std::string base_url;

    // Optional overrides. Empty means "use the SDK default".
    std::weak_ptr<Logger>         logger;            // default writes to stderr

    // **One writer per client.** The SDK keeps the player list in memory and rewrites the
    // whole metadata record on every save, so two clients sharing a writer clobber each
    // other's players - and the guest crash-recovery slot is shared for the same reason. Two
    // clients in one process are legal (D20), but they need two writers.
    std::weak_ptr<IStateWriter>    state_writer;      // default is FileStateWriter
    std::weak_ptr<IHttpTransport> transport;         // default is the libcurl one

    // The driver, when the adopter has no loop of their own (D5).
    //
    // **Empty means caller-pumped, and that is the default.** This is the one seam whose
    // default is *absence* rather than an implementation: an implicit thread inside a game
    // library is the support incident D5 exists to prevent, so the SDK never constructs a
    // scheduler on the adopter's behalf. `BuiltInScheduler` is available to name, not applied
    // by default.
    //
    // **A `weak_ptr` for the same reason as the other four.** The adopter owns the scheduler;
    // the SDK only observes it. If the adopter's scheduler dies while the client is alive,
    // `lock()` returns null and the client falls back to being caller-pumped rather than
    // dereferencing freed memory.
    //
    // **One scheduler drives one client.** Two clients naming the same scheduler is refused
    // by the second one, which stays caller-pumped - the same two-loops-one-queue mistake as
    // two schedulers on one client (R15), seen from the other side.
    //
    // **The scheduler must be owned by a `shared_ptr`**, because the client holds it weakly:
    //
    //     auto scheduler = std::make_shared<lootlocker::BuiltInScheduler>();
    //     config.scheduler = scheduler;
    //     lootlocker::Client ll(config);
    //
    // A stack `BuiltInScheduler` cannot be named here: `weak_ptr` has no assignment from a
    // non-`shared_ptr`, so it is a compile error rather than a silent fallback to
    // caller-pumped. That is the intended shape - the client observes the scheduler, it does
    // not own it - but it does mean the scheduler must be `shared_ptr`-owned.
    std::weak_ptr<IScheduler> scheduler;

    // Whether `Update()` may be called from more than one thread.
    //
    // **False by default, and that is the safe answer.** The executor is single-threaded by
    // contract: it holds no lock, and its queue, its rate limiter and its in-flight table are
    // all plain members. Two threads in `Update()` at once is a data race, so the client names
    // the first thread that ticks it and refuses any other.
    //
    // **Set this when the adopter's scheduler cannot promise one thread** - an engine that
    // ticks from a job system, a thread pool, or a frame scheduler that may resume on a
    // different worker. With it set, `Update()` serialises on a mutex instead of refusing, so
    // any thread may take a turn and the executor is never entered twice.
    //
    // **What it costs:** a lock per `Update()`, and callbacks that fire on whichever thread
    // won the lock rather than on a thread the adopter chose. A game that reads or writes its
    // own state from a callback has to handle that, which is why this is opt-in rather than
    // the default. It is also why the refusal exists: a scheduler that silently raced would
    // corrupt the queue, and one that is refused says so in the log.
    //
    // **It does not make the SDK thread-safe in general.** `Submit`, `SetSession` and the rest
    // are still the caller's thread's business; this only serialises the tick.
    bool allow_multithreaded_update = false;

    // The least-verbose level the SDK emits (D26).
    //
    // `NoLogging` silences the SDK without replacing the logger, which is what a shipped
    // game wants: the logger is still there for a bug report build, and nothing is
    // constructed differently. Levels are ordered most severe first, so this is a maximum
    // in terms of severity and a minimum in terms of volume.
    LogLevel log_level = LogLevel::Warning;

    // Empty means resolve it: the injected provider, then the OS, then Etc/UTC (D26).
    //
    // Set this when the game has its own timezone setting — a settings menu, a profile
    // field, a platform API. The OS value is frequently not what the player chose.
    std::string timezone;

    // Supplies the player's timezone. Empty means "use the OS".
    //
    // This is a seam for the same reason `state_writer` is: timezone and locale are both
    // potentially user-configurable in a game, and every engine exposes them differently.
    // The SDK's default reads the OS, which is right for a plain application and often
    // wrong for a game whose player picked a timezone in a menu.
    std::weak_ptr<TimezoneProvider> timezone_provider;

    // False means send no timezone at all, so the server treats the player as UTC.
    //
    // A separate flag rather than an empty `timezone`, because empty means "resolve it".
    // Overloading one field for both would make "I have no opinion" and "I have an opinion
    // and it is none" indistinguishable.
    bool send_timezone = true;

    // Whether the SDK recovers a rejected session automatically (T18).
    //
    // **On by default, because a game that links `auth` and restores a session almost always
    // wants it** - that is the whole point of the feature, and a forgotten opt-in fails
    // silently: the first 401 is delivered as an error instead of being handled, and nothing
    // tells the developer they missed a call.
    //
    // **Off is a real choice, not a formality.** Re-authenticating on a 401 creates a new
    // session, which the backend may treat as a new login event - extending a ban check,
    // firing analytics, or silently re-authenticating a player who was deliberately kicked. A
    // game that wants to handle an expired session itself (show "your session ended", prompt
    // for credentials, refuse to re-auth) sets this false and gets the 401 delivered.
    //
    // **It only ever applies to a player that can actually recover.** The hook is consulted
    // per player, and a player with no refresh token and no persisted identifier - a platform
    // auth path with no recovery capability - is not recovered even with this true. The flag
    // is permission, not a promise.
    bool recover_rejected_sessions = true;

    QueueConfig     queue;
    RateLimitConfig rate_limit;

    // The base URL to use, derived from `domain_key` when `base_url` is empty.
    std::string ResolveBaseUrl() const;
};

// Validate a config before any request is made.
//
// Returns an `InvalidConfig` error naming the first problem found, or an empty error when
// the config is usable. Called by the client's constructor, so a bad config fails at
// construction rather than on the first request.
Error ValidateConfig(const Config& config);

} // namespace lootlocker
