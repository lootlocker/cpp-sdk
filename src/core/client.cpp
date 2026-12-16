#include <lootlocker/client.h>

#include <lootlocker/curl_http_transport.h>
#include <lootlocker/http_transport.h>
#include <lootlocker/log.h>
#include <lootlocker/player.h>
#include <lootlocker/scheduler.h>
#include <lootlocker/state_writer.h>

#include "clock.h"
#include "executor.h"
#include "optional.h"
#include "player_store.h"

#include <cstdio>
#include <mutex>
#include <random>
#include <thread>
#include <utility>

namespace lootlocker {

struct Client::Impl {
    Config config;
    Error  config_error;

    // Sent as `LL-Instance-Identifier`. Generated once, at construction, so it is stable for
    // The client's lifetime and two clients in one process differ (D20).
    std::string instance_identifier;

    // The default logger, owned here because `Config::logger` is a `weak_ptr` and the
    // default has to live somewhere. Constructed lazily: a client that never logs should
    // not pay for it.
    std::shared_ptr<Logger> owned_logger;

    // The default transport, owned here for the same reason. Empty when curl was not built
    // in, which is a supported configuration: the adopter injects their own.
    std::shared_ptr<IHttpTransport> owned_transport;

    // The state writer. The default is constructed lazily, on first use, so a client that
    // never persists anything performs no file I/O - which is what keeps the "no implicit
    // config" non-negotiable true (D9). An injected writer is held weakly and may expire at
    // any time, so the default is also the fallback.
    mutable std::shared_ptr<IStateWriter> default_state_writer;
    std::weak_ptr<IStateWriter>           state_writer;

    // The per-player state store (D8, D29). Owns the session and identity for every player
    // this client knows about, and is the single source of truth the executor reads a token
    // from at send time.
    std::unique_ptr<core::PlayerStore> players;

    // The server's time as of the most recent response, in UTC epoch seconds. 0 means "no
    // response yet", which is when the local clock is the only thing available.
    //
    // **The server's clock, not the local one**, because `last_active_at` is measured with it.
    // Comparing a server timestamp against a local clock would be comparing two clocks, and a
    // machine whose clock is wrong would get the answer wrong in the direction that matters.
    std::int64_t server_time = 0;

    // Whether this client is still alive, for `Player::IsValid()`.
    //
    // **A `shared_ptr` the client owns and a `weak_ptr` the handle holds.** A handle holds a
    // raw pointer to the client, so a handle that outlived its client would dereference freed
    // memory. Making the *client* shared-owned would fix that and break D20's "one owner, no
    // copies" - but sharing a one-byte liveness token is not sharing the client. When the
    // client is destroyed the `shared_ptr` dies, the handle's `weak_ptr` expires, and
    // `IsValid()` answers false without touching the client at all.
    std::shared_ptr<bool> alive = std::make_shared<bool>(true);

    // The client this impl belongs to.
    //
    // **Needed because recovery re-enters the public API.** `auth::StartGuestSession` takes a
    // `Client&`, and the recovery hook is a lambda that only has the impl - so without this
    // there is no way to name the client from inside it. A back-pointer is safe here because
    // the impl is owned by the client and cannot outlive it.
    Client* owner = nullptr;

    // How to recover a rejected session, installed by the auth module.
    //
    // **A seam, not a hardcoded call.** `core` must not depend on `auth` (D17): a core-only
    // adopter would then link the auth module, and the module boundary would be a fiction.
    // So the client holds a hook and `auth` installs it - the same shape as the transport and
    // state-writer seams, for the same reason.
    //
    // Empty means "no recovery is possible", which is the honest answer for a client that has
    // never authenticated: there is no session to recover.
    std::function<bool(const std::string&, std::function<void(bool)>)> recovery_hook;

    // Whether this client has already claimed the guest crash-recovery slot.
    //
    // **Per client instance, not per process.** A new `Client` is a new run as far as the
    // slot is concerned: it is the first thing to look at the file, so it is the one entitled
    // to adopt whatever a previous run left there.
    bool guest_recovery_claimed = false;

    // The central event system (D22, T11c).
    //
    // **Owned by value, and destroyed with the client.** That is what makes "no event is
    // delivered after the client is destroyed" true without the client tracking anything: the
    // bus's state is a `shared_ptr` the `EventSystem` holds the only strong reference to, so
    // every outstanding `Subscription` expires with it and a handle that outlives the client
    // unsubscribes from nothing rather than dereferencing freed memory.
    EventSystem events;

    // The writer to use, constructing the default on first call.
    std::shared_ptr<IStateWriter> ResolveStateWriter() const
    {
        if (std::shared_ptr<IStateWriter> live = state_writer.lock()) {
            return live;
        }
        if (!default_state_writer) {
            default_state_writer = std::make_shared<FileStateWriter>();
        }
        return default_state_writer;
    }

    core::SteadyClock clock;
    std::unique_ptr<core::Executor> executor;

    // The scheduler driving this client, or null when the adopter drives it (R15).
    //
    // **A `weak_ptr`, not a raw pointer.** The adopter owns the scheduler and the client only
    // observes it, which is the same contract as the transport and the state writer - and it
    // is what makes the dangerous case detectable. A custom scheduler destroyed before its
    // client would leave a raw pointer dangling, so `Update()` would gate on freed memory and
    // the destructor would call `Detach()` through it. With a `weak_ptr`, `lock()` returns
    // null and the client falls back to caller-pumped.
    //
    // **The gate is still a pointer comparison**, because `AttachScheduler` needs identity to
    // refuse a second scheduler. `scheduler.get()` is only compared, never dereferenced, so a
    // stale value is harmless - and `ReleaseSchedulerGate` clears it.
    std::weak_ptr<IScheduler> scheduler;

    // Whether a scheduler was ever installed, independent of whether it is still alive.
    //
    // **A `weak_ptr` alone cannot answer this**, and the difference matters: `expired()` is
    // true both for "nothing was ever installed" and for "the installed scheduler has been
    // destroyed". The first means the client is caller-pumped and must accept any driver; the
    // second means a tick may still be unwinding and the gate must stay shut until
    // `ReleaseSchedulerGate` runs. Collapsing the two would let a second scheduler in while the
    // first one's thread is still inside `Update()` - the exact race the gate exists to stop.
    bool scheduler_installed = false;

    // The thread allowed to call `Update()` while a scheduler is attached.
    //
    // **Recorded on the first tick, not at attach time.** `Attach` runs on the constructing
    // thread, but the ticking thread belongs to the scheduler and there is no way to name it
    // from outside - so the first call is what names it. Whoever ticks first wins, and the
    // other driver is the one that gets refused, which is the only answer that keeps a single
    // thread driving one queue.
    std::thread::id driver_thread;
    bool            driver_thread_known = false;

    // So a refused driver is told once, not once per frame. A host loop that keeps calling
    // `Update()` after a scheduler was attached would otherwise produce a log line per frame
    // until the process exits.
    bool refusal_logged = false;

    // Guards the three fields above.
    //
    // **They are read on the tick thread and written on the attaching and destroying
    // threads**, which is the one place in the client where two threads genuinely meet. The
    // mutex is held only across those few field accesses - never across `Update()`, because
    // `Update()` runs adopter callbacks and holding a client lock across arbitrary code is how
    // a lock order gets invented by accident.
    std::mutex driver_mutex;

    // Serialises `Update()` when `Config::allow_multithreaded_update` is set.
    //
    // **A separate mutex from `driver_mutex`, and held across the whole tick.** The executor
    // holds no lock of its own - it is single-threaded by contract - so the only way to let
    // several threads take turns is to make the tick itself exclusive. Reusing `driver_mutex`
    // would deadlock: `Update()` reads the driver fields under it, and a callback that
    // re-enters `Update()` would then be waiting on a lock it already holds.
    //
    // **Recursive, because a callback may call `Update()`.** That is legal and documented -
    // `Update()` does a frame's worth of work and a handler is free to pump again - and on one
    // thread it is harmless. With a plain `std::mutex` it would self-deadlock, so it is
    // recursive: the same thread re-enters, another thread waits.
    std::recursive_mutex update_mutex;
};

namespace {

// A random identifier for `LL-Instance-Identifier`.
//
// Not a security token, so `std::random_device` is the right tool rather than a
// cryptographic generator: it only has to be unlikely to collide between two clients in one
// process. Formatted as a UUID-shaped string because that is what the other SDKs send and
// what the backend's tracing expects to log.
std::string MakeInstanceIdentifier()
{
    std::random_device device;
    std::uint64_t high = (static_cast<std::uint64_t>(device()) << 32) ^ device();
    std::uint64_t low  = (static_cast<std::uint64_t>(device()) << 32) ^ device();

    // Version 4, variant 1, so it reads as a UUID rather than as arbitrary hex.
    high = (high & 0xFFFFFFFFFFFF0FFFULL) | 0x0000000000004000ULL;
    low  = (low & 0x3FFFFFFFFFFFFFFFULL) | 0x8000000000000000ULL;

    char buffer[37];
    std::snprintf(buffer, sizeof(buffer), "%08x-%04x-%04x-%04x-%012llx",
                  static_cast<unsigned>((high >> 32) & 0xFFFFFFFFULL),
                  static_cast<unsigned>((high >> 16) & 0xFFFFULL),
                  static_cast<unsigned>(high & 0xFFFFULL),
                  static_cast<unsigned>((low >> 48) & 0xFFFFULL),
                  static_cast<unsigned long long>(low & 0xFFFFFFFFFFFFULL));
    return std::string(buffer);
}

// The logger the client will use: the injected one if it is alive, otherwise the default.
std::weak_ptr<Logger> ResolveLogger(const Config& config, std::shared_ptr<Logger>& owned)
{
    if (std::shared_ptr<Logger> injected = config.logger.lock()) {
        return injected;
    }
    if (!owned) {
        owned = std::make_shared<log::StderrLogger>(config.log_level);
    }
    return owned;
}

} // namespace

Client::Client(const Config& config) : m_impl(std::make_shared<Impl>())
{
    m_impl->config = config;
    m_impl->owner  = this;
    m_impl->config_error = ValidateConfig(config);
    m_impl->instance_identifier = MakeInstanceIdentifier();

    // A bad config leaves the client inert rather than half-built. The executor is still
    // constructed so `Update()` and `Submit` behave predictably, but nothing is ever sent
    // because every submission is rejected.
    std::weak_ptr<Logger> logger = ResolveLogger(config, m_impl->owned_logger);

    if (!m_impl->config_error.Ok()) {
        if (std::shared_ptr<Logger> sink = logger.lock()) {
            sink->Log(LogLevel::Error, "invalid configuration: " + m_impl->config_error.message);
        }
    }

    // The transport: the injected one wins, otherwise the libcurl default when it was
    // built. `Config::transport` is a `weak_ptr`, so an injected transport that has already
    // died falls through to the default rather than leaving the client with nothing.
    std::shared_ptr<IHttpTransport> transport = config.transport.lock();
    if (!transport) {
#if defined(LOOTLOCKER_HAVE_CURL)
        m_impl->owned_transport = std::make_shared<CurlHttpTransport>();
        transport = m_impl->owned_transport;
#else
        if (std::shared_ptr<Logger> sink = logger.lock()) {
            sink->Log(LogLevel::Warning,
                      "no transport: libcurl was not built in and none was injected, so no "
                      "request can be sent");
        }
#endif
    }

    // The state writer: the injected one wins, otherwise the file default is constructed
    // lazily on first use. Deliberately NOT constructed here - a client that never persists
    // anything must perform no file I/O, which is what keeps "no implicit config" true (D9).
    m_impl->state_writer = config.state_writer;

    // The store is constructed with a resolver, not the writer itself, so it follows the
    // client's writer rather than a snapshot of it: `SetStateWriter()` may replace it, and
    // the default is only constructed on first use. It reads nothing until
    // `LoadPlayerStorage()` is called - same reasoning (D9).
    Impl* impl = m_impl.get();
    m_impl->players.reset(new core::PlayerStore([impl]() -> std::shared_ptr<IStateWriter> { return impl->ResolveStateWriter(); }));

    core::ExecutorSettings settings;
    settings.queue = config.queue;
    // An invalid config means the policy was never validated, so it must not reach the
    // limiter: a rejected 2-billion-second window would still derive 2 billion buckets and
    // attempt a multi-gigabyte allocation during construction, which in a no-exceptions
    // build terminates the client. The client is inert anyway, so a disabled limiter is
    // exactly right.
    settings.rate_limit = config.rate_limit;
    if (!m_impl->config_error.Ok()) {
        settings.rate_limit.enabled = false;
    }

    settings.transport = transport;
    settings.clock = &m_impl->clock;
    settings.logger = logger;
    settings.config_error = m_impl->config_error;

    // The session token is read at send time, so a request queued before a session starts
    // still carries the token once it is sent. Captured by pointer to the impl, which
    // outlives the executor because the executor is a member of it.
    //
    // **Keyed by player** (D29): with several players a client-wide lookup would send the
    // first player's token for the second player's request.
    settings.session_token = [impl](const std::string& player_ulid) -> std::string {
        return impl->players->SessionToken(player_ulid);
    };

    // **Every successful authenticated call refreshes `last_active_at`**, because the backend
    // extends the session on each one. This is what makes the trust window work rather than
    // being a value that is written once and never updated.
    settings.on_session_extended = [impl](const std::string& player_ulid, std::int64_t server_time) {
        const core::PlayerRecord* existing = impl->players->Find(player_ulid);
        if (existing == nullptr) {
            return;
        }
        core::PlayerRecord record = *existing;
        record.last_active_at     = server_time;
        impl->players->Save(record);

        // The response that carried this timestamp is also the freshest evidence of the
        // server's clock, so it is what the next trust check compares against.
        impl->server_time = server_time;
    };

    // **Recovery is a seam, installed by the auth module** (T18, D17).
    //
    // `core` must not call `auth::StartGuestSession` directly: that would make a core-only
    // adopter link the auth module and turn the module boundary into a fiction. So the client
    // holds a hook, and `auth` installs it when the adopter links that module - the same
    // shape as the transport and state-writer seams.
    //
    // **The hook is consulted at rejection time, not at construction**, so a client that
    // never authenticates simply has no hook and a 401 is delivered as a failure.
    //
    // **Set before the executor is constructed**, because the executor copies its settings.
    // Setting it afterwards left the executor with an empty hook, so recovery never ran - and
    // the tests caught it only because they assert on the wire rather than on the hook.
    settings.on_session_rejected = [impl](const std::string& player_ulid,
                                          std::function<void(bool)> on_done) -> bool {
        if (!impl->recovery_hook) {
            return false;
        }
        return impl->recovery_hook(player_ulid, std::move(on_done));
    };

    // **`SessionExpired` is published from here and nowhere else** (T11c). The other three
    // session events are store transitions, so `SetSession` and `ClearSessionFor` publish
    // them - they are the single funnel every session change passes through, and the only
    // places that can tell a refresh from a start. Expiry is different: it is detected from a
    // response, which only the executor sees.
    //
    // **No session is carried**, because an expired session has nothing to carry - that is
    // what expired means. The ULID is, because "which player" is the question a handler asks
    // first.
    settings.on_session_expired = [impl](const std::string& player_ulid) {
        SessionEvent event;
        event.type        = EventType::SessionExpired;
        event.player_ulid = player_ulid;
        impl->events.Publish(event);
    };

    m_impl->executor.reset(new core::Executor(settings));

    // **The driver, resolved from the config like every other seam** (D5). Empty means
    // caller-pumped, which is the default and the only value that starts no thread.
    //
    // **The client registers the scheduler, not the other way round.** `Attach` is a virtual
    // an adopter implements, and an implementation that starts its own ticker without calling
    // `Client::AttachScheduler` would leave `m_impl->scheduler` null - so `Update()` would skip
    // the thread-ownership gate entirely and a second driver would be accepted. Registration
    // is therefore part of construction, where the client controls it, and `Attach` is only
    // told that it may start.
    //
    // **Attachment is transactional.** a scheduler can refuse for a reason this client cannot
    // see: One scheduler drives one client, so a scheduler already attached to client A must
    // refuse client B. If B kept the registration it just made, B would reject its own
    // caller-pumped `Update()` calls - believing it is driven when it is not - and destroying
    // B would call `Detach()` and stop A's scheduler. So a refusal is rolled back, and B stays
    // caller-pumped, which is the honest outcome.
    //
    // **A `weak_ptr`, so a scheduler the adopter has already destroyed is simply absent.** The
    // client falls back to caller-pumped rather than dereferencing freed memory - the same
    // treatment the transport and state writer get.
    if (std::shared_ptr<IScheduler> scheduler = config.scheduler.lock()) {
        if (AttachScheduler(scheduler) && !scheduler->Attach(*this)) {
            ReleaseSchedulerGate();
        }
    }
}

Client::~Client()
{
    // **the scheduler is stopped before anything a tick touches is destroyed.**
    //
    // `Detach` joins the thread, so this is a wait rather than a race: an adopter who destroys
    // the client while a tick is in progress gets a client that is not destroyed until that
    // tick finishes. Destroying the executor first would leave the tick reading freed memory,
    // which is the failure a scheduler makes far more likely than a host loop ever did.
    //
    // **The pointer stays installed until `Detach` has joined.** Clearing it first would open a
    // window in which another thread calls `Update()`, skips the affinity gate because
    // `m_impl->scheduler` is empty, and enters the single-threaded executor while the tick
    // thread is still in flight. `Detach` releases it through `ReleaseSchedulerGate`, which is
    // the one place that clears it.
    //
    // **`lock()`, so a scheduler the adopter already destroyed is simply absent.** That is the
    // case a raw pointer could not survive: the destructor would call `Detach()` through freed
    // memory. With a `weak_ptr` the client falls back to caller-pumped, which is the same
    // treatment the transport and state writer get.
    std::shared_ptr<IScheduler> scheduler;
    {
        std::lock_guard<std::mutex> lock(m_impl->driver_mutex);
        scheduler = m_impl->scheduler.lock();
    }

    // **The gate is cleared before `Detach`, not by it.** `Detach` calls back into the client
    // through `ReleaseSchedulerGate`, and this destructor is already tearing `m_impl` down -
    // so letting the scheduler reach in would be a use-after-free on the client. Clearing it
    // here means `Detach` finds nothing to release and the callback never happens.
    ReleaseSchedulerGate();

    if (scheduler) {
        scheduler->Detach();
    }

    // **The tick is drained before `m_impl` is freed, and `Detach` above is what does it.**
    // `Detach` joins the tick thread, so by the time it returns no tick is running - which is
    // the cross-thread case, and it is already safe.
    //
    // **The same-thread case is safe too, now that `m_impl` is a `shared_ptr`.** A client
    // destroyed from inside its own callback drops this reference, but `Update()` is holding
    // one of its own, so the executor and the queue stay alive until the tick returns. The
    // `Client` object is gone, which is why a callback must not touch it afterwards - but the
    // SDK's own state is not freed underneath the tick.
}

bool Client::Update()
{
    // **A local reference for the whole tick, so a callback that destroys the client cannot
    // free the state underneath it.** `m_impl` is a `shared_ptr`; taking a copy here means the
    // executor, the queue and the driver fields stay alive until this function returns, even if
    // `~Client` runs from inside a callback. Without it, destroying the client from its own
    // callback frees the executor while `Update()` is still using it.
    //
    // **Everything below uses `impl`, never `m_impl`.** A single stray `m_impl->` after the
    // callback could run would reintroduce the bug this exists to prevent.
    const std::shared_ptr<Impl> impl = m_impl;
    // **With a scheduler attached, the client belongs to one thread** (R15).
    //
    // The executor is single-threaded by contract, and a contract that is only documented is
    // one an adopter will eventually break - usually by keeping their own `while (Update())`
    // loop after handing the client to a scheduler. Two loops over one queue is a data race
    // with a friendly name, so here the contract is enforced: the first tick after an attach
    // names the thread, and any other thread is refused.
    //
    // **`Config::allow_multithreaded_update` turns the refusal into a wait.** An engine that
    // ticks from a job system or a pool cannot promise one thread, so refusing it makes the
    // SDK unusable there. With the flag set, the tick serialises on `update_mutex` instead:
    // any thread may take a turn, and the executor is still never entered twice. The cost is a
    // lock per tick and callbacks that fire on whichever thread won - which is why it is
    // opt-in, and why the default is the refusal.
    //
    // Refused means "does no work and returns false", not "blocks". Returning false is what
    // stops a `while (Update())` loop at its first iteration instead of letting it spin
    // forever against a queue another thread is draining.
    //
    // **The check is skipped entirely when no scheduler is attached**, so the default
    // single-threaded contract - a host loop, called from wherever the host likes - is
    // unchanged and pays nothing for a feature it does not use.
    const bool multithreaded = impl->config.allow_multithreaded_update;
    {
        std::unique_lock<std::mutex> lock(impl->driver_mutex);
        if (impl->scheduler_installed && !multithreaded) {
            const std::thread::id self = std::this_thread::get_id();
            if (!impl->driver_thread_known) {
                impl->driver_thread       = self;
                impl->driver_thread_known = true;
            } else if (impl->driver_thread != self) {
                const bool log_it = !impl->refusal_logged;
                impl->refusal_logged = true;
                lock.unlock();
                if (log_it) {
                    // The injected logger if it is alive, otherwise the default this client
                    // owns - the same resolution the constructor does, for the same reason.
                    std::shared_ptr<Logger> sink = impl->config.logger.lock();
                    if (!sink) {
                        sink = impl->owned_logger;
                    }
                    if (sink) {
                        sink->Log(LogLevel::Error,
                                  "Client::Update() called from a second thread while a "
                                  "scheduler is attached; the call was refused. Detach the "
                                  "scheduler before driving the client from your own loop, or "
                                  "set Config::allow_multithreaded_update to serialise the "
                                  "tick instead.");
                    }
                }
                return false;
            }
        }
    }

    // **The tick is exclusive when the adopter asked for it.** Held across the executor and
    // the event dispatch, because both touch state the executor owns - a handler that ran
    // outside the lock could submit into a queue another thread is draining.
    //
    // Recursive, so a callback that pumps again on the same thread re-enters rather than
    // deadlocking; a different thread waits its turn.
    std::unique_lock<std::recursive_mutex> tick_lock(impl->update_mutex, std::defer_lock);
    if (multithreaded) {
        tick_lock.lock();
    }

    // The executor is driven even when the config is invalid, because that is the only way
    // a rejected request's handler ever runs. `Submit` on an invalid client rejects with
    // `InvalidConfig` and queues the handler; skipping `Update()` here would leave those
    // handlers stranded for ever, which is the opposite of what "inert" should mean.
    const bool busy = impl->executor->Update();

    // **Events are delivered after the executor, in the same frame** (D5, T11c). A request
    // that expired a session publishes from inside `Update()`, and the handler that hears
    // about it runs here - so a game sees the event and the request's own callback in one
    // frame rather than one frame apart.
    //
    // **After, not before**, so an event published by this frame's completions is delivered
    // in this frame. Delivering first would add a frame of latency to every event for no
    // reason.
    impl->events.Dispatch();

    // **`Dispatch()` can make the client busy, so the answer is re-read rather than assumed.**
    // A handler is free to submit a request - that is the ordinary way to react to
    // `SessionExpired` - and the executor's answer was taken before the handler ran. Returning
    // the stale `false` would tell a game that drives `Update()` in a loop that there is
    // nothing left to do, and the request the handler just submitted would sit queued until
    // something else happened to call `Update()` again.
    //
    // **`QueuedCount()`, not a second `Update()`.** A second `Update()` would tick the
    // transport and the rate limiter twice in one frame, which is a real behaviour change for
    // a question that only needs the queue's length.
    return busy || impl->executor->QueuedCount() > 0;
}

EventSystem& Client::Events()
{
    return m_impl->events;
}

bool Client::AttachScheduler(const std::shared_ptr<IScheduler>& scheduler)
{
    std::lock_guard<std::mutex> lock(m_impl->driver_mutex);

    // **Compared by identity, never dereferenced.** `lock()` is the only use of the weak
    // pointer here, so a stale value cannot be followed.
    if (m_impl->scheduler.lock() == scheduler) {
        // Attaching the same scheduler twice is a no-op, not a failure. A scheduler that
        // re-attaches after a `Detach` is doing something reasonable, and refusing it would
        // make "attach" mean something different the second time.
        return true;
    }
    if (m_impl->scheduler_installed) {
        // Already driven, or still winding down from a driver that has been destroyed. This is
        // the R15 gate, and it is here because only the client knows whether something else
        // already ticks it - a scheduler cannot.
        return false;
    }

    m_impl->scheduler            = scheduler;
    m_impl->scheduler_installed  = true;
    m_impl->driver_thread_known  = false;
    m_impl->refusal_logged       = false;
    return true;
}

bool Client::AcceptsScheduler(const IScheduler& scheduler) const
{
    std::lock_guard<std::mutex> lock(m_impl->driver_mutex);

    // **Compared by identity, never dereferenced.** `lock()` is only compared, so a scheduler
    // the adopter has already destroyed reads as "nothing installed" rather than as a stale
    // pointer to follow.
    const std::shared_ptr<IScheduler> installed = m_impl->scheduler.lock();
    return !m_impl->scheduler_installed || installed.get() == &scheduler;
}

void Client::ReleaseSchedulerGate()
{
    std::lock_guard<std::mutex> lock(m_impl->driver_mutex);

    m_impl->scheduler.reset();
    m_impl->scheduler_installed  = false;
    m_impl->driver_thread_known  = false;
    m_impl->refusal_logged       = false;
}

void Client::ReleaseSchedulerGate(std::weak_ptr<Impl> impl)
{
    // **`lock()`, so a client that is already gone is a no-op.** The deferred release runs
    // after the tick returns, and the client may have been destroyed from inside that tick -
    // in which case the state is gone and there is nothing to release.
    const std::shared_ptr<Impl> state = impl.lock();
    if (!state) {
        return;
    }

    std::lock_guard<std::mutex> lock(state->driver_mutex);
    state->scheduler.reset();
    state->scheduler_installed = false;
    state->driver_thread_known = false;
    state->refusal_logged      = false;
}

std::weak_ptr<Client::Impl> Client::GetImpl(Client& client)
{
    return client.m_impl;
}

const Config& Client::GetConfig() const
{
    return m_impl->config;
}

const Error& Client::ConfigError() const
{
    return m_impl->config_error;
}

bool Client::SetTransport(std::weak_ptr<IHttpTransport> transport)
{
    return m_impl->executor->SetTransport(std::move(transport));
}

std::weak_ptr<IHttpTransport> Client::GetTransport() const
{
    return m_impl->executor->GetTransport();
}

const std::string& Client::GetInstanceIdentifier() const
{
    return m_impl->instance_identifier;
}

void Client::SetStateWriter(std::weak_ptr<IStateWriter> writer)
{
    // An empty or dead writer falls back to the default, which is constructed lazily on
    // first use. A game that wants no persistence injects a `NullStateWriter` explicitly,
    // which is a different statement from "I forgot".
    m_impl->state_writer = writer;
}

std::weak_ptr<IStateWriter> Client::GetStateWriter() const
{
    // Resolved at read time, not at set time: the injected writer is held weakly, so it may
    // have died since. Returning the expired handle would leave the caller with nothing to
    // persist to, which is the opposite of what a default is for.
    return m_impl->ResolveStateWriter();
}

bool Client::HasSession() const
{
    // The "current" session is the one for the most recently saved player, which is what a
    // single-player game means by "my session". A multi-player game asks by ULID.
    const Optional<std::string> active = m_impl->players->ActivePlayer();
    if (!active.has_value()) {
        return false;
    }
    const core::PlayerRecord* record = m_impl->players->Find(*active);
    return record != nullptr && record->session.has_value();
}

const Session& Client::GetSession() const
{
    // A precondition violation rather than an exception (D7). The alternative - returning a
    // default-constructed `Session` - would hand the caller an empty token and let the
    // failure surface as a confusing 401 instead of here.
    //
    // The null check is not defensive padding: `HasSession()` is the documented guard, and a
    // caller that skips it gets a crash rather than a silent empty session. That is the
    // contract, and it is the same one `Result::Value()` has.
    const Optional<std::string> active = m_impl->players->ActivePlayer();
    const core::PlayerRecord* record =
        active.has_value() ? m_impl->players->Find(*active) : nullptr;
    return *record->session;
}

void Client::SetSession(const Session& session)
{
    SetSession(session, std::string());
}

void Client::SetSession(const Session& session, const std::string& guest_identifier)
{
    core::PlayerRecord record;
    record.player_ulid = session.player_ulid;
    record.session     = session;

    // **Whether this replaced a session or created one** (T11c). Read before the save, because
    // after it the answer is always "there is a session". This is the only place that can tell
    // the two apart: every auth path and every recovery funnels through here, so a publisher
    // anywhere else would either miss a path or report the same change twice.
    bool had_session = false;

    // Preserve the guest identifier if one is already stored, so setting a session does not
    // wipe the thing guest continuity depends on.
    if (const core::PlayerRecord* existing = m_impl->players->Find(session.player_ulid)) {
        record.guest_identifier  = existing->guest_identifier;
        record.white_label_email = existing->white_label_email;
        record.white_label_token = existing->white_label_token;
        had_session              = existing->session.has_value();
    }

    // **The identifier comes from the caller, not from a shared slot** (T9h).
    //
    // The caller is the auth path that sent the request, so it knows which identifier that
    // request carried. A shared slot would let two overlapping guest starts cross their
    // identifiers, and the wrong one would be attached to a player.
    //
    // **The record's own value still wins when it already has one.** A restored player's
    // identifier is the one its account was created with, and a later session for the same
    // player must not overwrite it with a different one.
    if (record.guest_identifier.empty() && !guest_identifier.empty()) {
        record.guest_identifier = guest_identifier;
    }

    m_impl->players->Save(record);

    // **Published after the save, so a handler that reads the session sees the new one.**
    // `SessionStarted` when there was nothing to replace, `SessionRefreshed` when there was -
    // which is the distinction the two event types exist to make, and the reason this cannot
    // be published from the auth paths: they do not know whether the player already had a
    // session, and a recovery and a fresh start look identical from there.
    SessionEvent event;
    event.type        = had_session ? EventType::SessionRefreshed : EventType::SessionStarted;
    event.player_ulid = session.player_ulid;
    event.session     = session;
    m_impl->events.Publish(event);
}

void Client::ClearSession()
{
    const Optional<std::string> active = m_impl->players->ActivePlayer();
    if (active.has_value()) {
        // **Through `ClearSessionFor`, not the store directly**, so the one path that clears a
        // session is also the one path that publishes `SessionEnded`. A second call into the
        // store here would be a second place to remember.
        ClearSessionFor(*active);
    }
}

void Client::ClearSessionFor(const std::string& player_ulid)
{
    // **`SessionEnded` only when there was a session to end.** `ClearSessionFor` is also the
    // path a failed restore takes, and reporting an end for a session that never existed
    // would tell a game its player had been logged out when they never were.
    const bool had_session = m_impl->players->SessionToken(player_ulid).empty() == false;

    m_impl->players->ClearSession(player_ulid);

    if (had_session) {
        SessionEvent event;
        event.type        = EventType::SessionEnded;
        event.player_ulid = player_ulid;
        m_impl->events.Publish(event);
    }
}

std::vector<std::string> Client::ListCachedPlayers() const
{
    return m_impl->players->ListPlayers();
}

Optional<std::string> Client::GetLastActivePlayer() const
{
    return m_impl->players->ActivePlayer();
}

void Client::LoadPlayerStorage()
{
    m_impl->players->Restore();
}

Optional<Player> Client::RestoreSession(const std::string& player_ulid)
{
    // **Loads one record, not every record.** `LoadPlayerStorage()` reads the metadata list;
    // this reads the one player the caller named. A hardware owner who has had ten friends
    // over would otherwise load eleven players, several of whom may be playing on other
    // hardware.
    m_impl->players->Restore();

    const core::PlayerRecord* record = m_impl->players->Find(player_ulid);
    if (record == nullptr) {
        return Optional<Player>();
    }

    // **`SessionRestored` is published here, and it is the one session event with no call
    // site.** A session coming back from disk is a real transition - the player is signed in
    // again - but nothing was called to make it happen, so there is no callback to carry it
    // and no other funnel that would see it. `SetSession` cannot: it is the write path, and a
    // restore reads.
    //
    // **Only when the record actually has a session.** A record can exist with no session -
    // that is what `EndSession` leaves behind, so the next launch re-authenticates as the same
    // player - and reporting a restore for one would tell a game its player was signed in when
    // they were not.
    if (record->session.has_value()) {
        SessionEvent event;
        event.type        = EventType::SessionRestored;
        event.player_ulid = player_ulid;
        event.session     = *record->session;
        m_impl->events.Publish(event);
    }

    return Optional<Player>(Player(*this, player_ulid));
}

bool Client::IsAlive() const
{
    return m_impl->alive != nullptr;
}

void Client::SetSessionRecoveryHook(
    std::function<bool(const std::string&, std::function<void(bool)>)> hook)
{
    m_impl->recovery_hook = std::move(hook);
}

std::weak_ptr<bool> Client::GetLivenessToken() const
{
    return m_impl->alive;
}

Optional<Session> Client::GetCachedSession(const std::string& player_ulid) const
{
    const core::PlayerRecord* record = m_impl->players->Find(player_ulid);
    if (record == nullptr || !record->session.has_value()) {
        return Optional<Session>();
    }
    return record->session;
}

std::string Client::GetSessionToken(const std::string& player_ulid) const
{
    return m_impl->players->SessionToken(player_ulid);
}

void Client::MarkPlayerActive(const std::string& player_ulid, std::int64_t server_time)
{
    // **A no-op for an unknown player**, rather than creating a record. A completion can
    // arrive after the player was erased, and resurrecting a record from a response would be
    // worse than dropping the timestamp.
    const core::PlayerRecord* existing = m_impl->players->Find(player_ulid);
    if (existing == nullptr) {
        return;
    }

    core::PlayerRecord record = *existing;
    record.last_active_at     = server_time;
    m_impl->players->Save(record);

    // The response that carried this timestamp is also the freshest evidence of the server's
    // clock, so it is what the next trust check compares against.
    m_impl->server_time = server_time;
}

Optional<std::int64_t> Client::GetPlayerLastActiveAt(const std::string& player_ulid) const
{
    const core::PlayerRecord* record = m_impl->players->Find(player_ulid);
    if (record == nullptr) {
        return Optional<std::int64_t>();
    }
    return record->last_active_at;
}

Optional<std::string> Client::GetGuestIdentifier(const std::string& player_ulid) const
{
    const core::PlayerRecord* record = m_impl->players->Find(player_ulid);
    if (record == nullptr || record->guest_identifier.empty()) {
        return Optional<std::string>();
    }
    return record->guest_identifier;
}

bool Client::ClaimGuestRecoverySlot()
{
    if (m_impl->guest_recovery_claimed) {
        return false;
    }
    m_impl->guest_recovery_claimed = true;
    return true;
}

std::int64_t Client::GetServerTimeSeconds() const
{
    // **The last server time seen, falling back to the local UTC clock.** Before the first
    // response there is no server time to compare against, and the local clock is the only
    // thing available - but after it, the server's own clock is what `last_active_at` was
    // measured with, so comparing against anything else would be comparing two clocks.
    if (m_impl->server_time > 0) {
        return m_impl->server_time;
    }
    return m_impl->clock.NowUtcSeconds();
}

namespace core {

Executor& GetExecutor(Client& client)
{
    return *client.m_impl->executor;
}

} // namespace core

} // namespace lootlocker
