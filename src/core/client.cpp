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

// The driver gate: who may tick a client, and from which thread.
//
// **Its own object, because it must outlive the client.** A scheduler that detaches itself from
// inside a callback cannot join its own thread, so it releases the gate once the tick returns -
// and by then the `Client` may be gone. Giving the gate its own lifetime is what makes that
// release safe without making the whole client shared-owned, which D20 rules out.
//
// **It is also the single owner of every driver transition.** Attach, detach, self-detach and
// teardown all mutate this one object under this one mutex, so no two of them can disagree
// about the state - which is what the previous design got wrong, with the same fact copied
// into three fields on two objects.
//
// **The three states are distinct and each is load-bearing:**
//
// - `registered` - a scheduler holds the gate. Cleared only when the gate is released.
// - `detaching` - a scheduler is shutting down but its tick may still be unwinding. A new
//   scheduler must not start a thread into that, so `Register` refuses while this is set.
// - `thread_known` - the first tick has named the thread allowed to call `Update()`.
struct Client::DriverGate {
    // The scheduler holding the gate, or empty when the client is caller-pumped.
    //
    // **A `weak_ptr`, not a raw pointer.** The adopter owns the scheduler and the client only
    // observes it, the same contract as the transport and the state writer. A scheduler
    // destroyed before its client is simply absent rather than a dangling pointer.
    std::weak_ptr<IScheduler> scheduler;

    bool registered    = false;
    bool detaching     = false;

    // The thread allowed to call `Update()` while a scheduler holds the gate.
    //
    // **Recorded on the first tick, not at attach time.** `Attach` runs on the constructing
    // thread, but the ticking thread belongs to the scheduler and there is no way to name it
    // from outside - so the first call is what names it. Whoever ticks first wins, and the
    // other driver is the one that gets refused, which is the only answer that keeps a single
    // thread driving one queue.
    std::thread::id thread;
    bool            thread_known = false;

    // So a refused driver is told once, not once per frame. A host loop that keeps calling
    // `Update()` after a scheduler was attached would otherwise produce a log line per frame
    // until the process exits.
    bool refusal_logged = false;

    // Guards every field above.
    //
    // **They are read on the tick thread and written on the attaching and destroying threads**,
    // which is the one place in the client where two threads genuinely meet. The mutex is held
    // only across those few field accesses - never across `Update()`, because `Update()` runs
    // adopter callbacks and holding a lock across arbitrary code is how a lock order gets
    // invented by accident.
    mutable std::mutex mutex;

    // Takes the gate for `scheduler`, or refuses.
    bool Register(const std::shared_ptr<IScheduler>& scheduler_in)
    {
        std::lock_guard<std::mutex> lock(mutex);

        // **Compared by identity, never dereferenced.** `lock()` is the only use of the weak
        // pointer here, so a stale value cannot be followed.
        if (scheduler.lock() == scheduler_in) {
            // Registering the same scheduler twice is a no-op, not a failure. A scheduler that
            // re-registers after a `Detach` is doing something reasonable, and refusing it
            // would make "register" mean something different the second time.
            return true;
        }
        if (registered || detaching) {
            // Already driven, or a previous driver is still shutting down. This is the R15
            // gate, and it is here because only the client knows whether something else
            // already ticks it - a scheduler cannot.
            return false;
        }

        scheduler      = scheduler_in;
        registered     = true;
        thread_known   = false;
        refusal_logged = false;
        return true;
    }

    // Gives the gate back, so the client is caller-pumped again.
    void Release()
    {
        std::lock_guard<std::mutex> lock(mutex);
        scheduler.reset();
        registered     = false;
        detaching      = false;
        thread_known   = false;
        refusal_logged = false;
    }

    // Whether `scheduler_in` is the registered driver.
    bool IsRegistered(const IScheduler& scheduler_in) const
    {
        std::lock_guard<std::mutex> lock(mutex);
        return scheduler.lock().get() == &scheduler_in;
    }
};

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

    // The driver gate: who may tick this client, and from which thread.
    //
    // **A separate object, held by `shared_ptr`, because it must outlive the client.** A
    // scheduler that detaches itself from inside a callback cannot join its own thread, so it
    // releases the gate once the tick returns - and by then the `Client` may be gone. Giving
    // the gate its own lifetime is what makes that release safe without making the whole client
    // shared-owned, which D20 rules out.
    //
    // **It is also the single owner of every driver transition**, which is the point: attach,
    // detach, self-detach and teardown all mutate this one object under this one mutex, so no
    // two of them can disagree about the state.
    std::shared_ptr<DriverGate> gate;

    // Serialises `Update()` when `Config::allow_multithreaded_update` is set.
    //
    // **A separate mutex from the gate's, and held across the whole tick.** The executor
    // holds no lock of its own - it is single-threaded by contract - so the only way to let
    // several threads take turns is to make the tick itself exclusive. Reusing the gate's mutex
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

Client::Client(const Config& config) : m_impl(new Impl())
{
    m_impl->config = config;
    m_impl->owner  = this;
    m_impl->gate   = std::make_shared<DriverGate>();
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
    // **The client registers, then asks the scheduler to start.** Registration is the client's
    // decision - only it knows whether something else already ticks it - and it happens here
    // because this is where the `shared_ptr` is in hand. `Attach` then asks
    // `IsRegisteredDriver` to confirm, and refuses to start a thread if it was not registered.
    //
    // **A refusal is rolled back.** A scheduler refuses when it is already driving another
    // client, and it cannot tell this client that before the client has registered - so the
    // registration is undone here. Without the rollback this client would believe it is driven:
    // it would refuse its own caller-pumped `Update()` calls, and destroying it would call
    // `Detach()` and stop the other client's scheduler.
    //
    // **A `weak_ptr`, so a scheduler the adopter has already destroyed is simply absent.** The
    // client falls back to caller-pumped rather than dereferencing freed memory - the same
    // treatment the transport and state writer get.
    if (std::shared_ptr<IScheduler> scheduler = config.scheduler.lock()) {
        if (RegisterDriver(scheduler) && !scheduler->Attach(*this)) {
            ReleaseDriver();
        }
    }
}

Client::~Client()
{
    // **The scheduler is stopped before anything a tick touches is destroyed.**
    //
    // `Detach` joins the thread, so this is a wait rather than a race: an adopter who destroys
    // the client while a tick is in progress gets a client that is not destroyed until that
    // tick finishes. Destroying the executor first would leave the tick reading freed memory,
    // which is the failure a scheduler makes far more likely than a host loop ever did.
    //
    // **The gate is NOT cleared here.** Clearing it before `Detach` would open a window in
    // which another thread calls `Update()`, skips the affinity gate because the client looks
    // caller-pumped, and enters the single-threaded executor while the tick thread is still in
    // flight - the exact race the gate exists to stop. `Detach` releases it, and it is the one
    // place that does.
    //
    // **`lock()`, so a scheduler the adopter already destroyed is simply absent.** That is the
    // case a raw pointer could not survive: the destructor would call `Detach()` through freed
    // memory. With a `weak_ptr` the client falls back to caller-pumped, which is the same
    // treatment the transport and state writer get.
    std::shared_ptr<IScheduler> scheduler;
    {
        std::lock_guard<std::mutex> lock(m_impl->gate->mutex);
        scheduler = m_impl->gate->scheduler.lock();
    }

    if (scheduler) {
        scheduler->Detach();
    }

    // **Destroying the client from inside its own callback is forbidden**, which is what makes
    // this destructor safe to run at all. A callback runs on the tick thread, inside
    // `Update()`, so a destructor reached from there would free the executor while it is still
    // unwinding - and `Detach` above would be joining the very thread it is running on. The
    // constraint is documented on `Update()`; it costs the documented use case nothing.
}

bool Client::Update()
{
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
    const bool multithreaded = m_impl->config.allow_multithreaded_update;
    {
        std::unique_lock<std::mutex> lock(m_impl->gate->mutex);
        if (m_impl->gate->registered && !multithreaded) {
            const std::thread::id self = std::this_thread::get_id();
            if (!m_impl->gate->thread_known) {
                m_impl->gate->thread       = self;
                m_impl->gate->thread_known = true;
            } else if (m_impl->gate->thread != self) {
                const bool log_it = !m_impl->gate->refusal_logged;
                m_impl->gate->refusal_logged = true;
                lock.unlock();
                if (log_it) {
                    // The injected logger if it is alive, otherwise the default this client
                    // owns - the same resolution the constructor does, for the same reason.
                    std::shared_ptr<Logger> sink = m_impl->config.logger.lock();
                    if (!sink) {
                        sink = m_impl->owned_logger;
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
    std::unique_lock<std::recursive_mutex> tick_lock(m_impl->update_mutex, std::defer_lock);
    if (multithreaded) {
        tick_lock.lock();
    }

    // The executor is driven even when the config is invalid, because that is the only way
    // a rejected request's handler ever runs. `Submit` on an invalid client rejects with
    // `InvalidConfig` and queues the handler; skipping `Update()` here would leave those
    // handlers stranded for ever, which is the opposite of what "inert" should mean.
    const bool busy = m_impl->executor->Update();

    // **Events are delivered after the executor, in the same frame** (D5, T11c). A request
    // that expired a session publishes from inside `Update()`, and the handler that hears
    // about it runs here - so a game sees the event and the request's own callback in one
    // frame rather than one frame apart.
    //
    // **After, not before**, so an event published by this frame's completions is delivered
    // in this frame. Delivering first would add a frame of latency to every event for no
    // reason.
    m_impl->events.Dispatch();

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
    return busy || m_impl->executor->QueuedCount() > 0;
}

EventSystem& Client::Events()
{
    return m_impl->events;
}

bool Client::RegisterDriver(const std::shared_ptr<IScheduler>& scheduler)
{
    return m_impl->gate->Register(scheduler);
}

bool Client::IsRegisteredDriver(const IScheduler& scheduler) const
{
    return m_impl->gate->IsRegistered(scheduler);
}

void Client::ReleaseDriver()
{
    m_impl->gate->Release();
}

void Client::ReleaseDriver(std::weak_ptr<Client::DriverGate> gate)
{
    // **`lock()`, so a client that is already gone is a no-op.** The deferred release runs
    // after the tick returns, and the client may have been destroyed from inside that tick -
    // in which case the gate is gone with it and there is nothing to release.
    if (const std::shared_ptr<DriverGate> live = gate.lock()) {
        live->Release();
    }
}

std::weak_ptr<Client::DriverGate> Client::GetGate(Client& client)
{
    return client.m_impl->gate;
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
