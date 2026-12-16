#include <lootlocker/scheduler.h>

#include <lootlocker/client.h>

#include <condition_variable>
#include <mutex>
#include <thread>
#include <utility>

namespace lootlocker {

// The thread, and the two-way handshake that stops it.
//
// **The stop flag is guarded by a mutex rather than being an `atomic<bool>`**, because the
// thread has to wait on something too: a plain flag would make the loop spin at the interval
// with a `sleep_for`, and a sleep cannot be cut short. Shutting a scheduler down would then
// take up to one full interval for no reason, and a one-second interval - perfectly
// reasonable for a background poller - would make every teardown take a second.
struct BuiltInScheduler::Impl {
    std::chrono::milliseconds interval;

    std::mutex mutex;
    std::condition_variable wake;

    // Set by `Detach`. The tick loop tests it under the mutex, so "stopped" and "no client"
    // are always observed together: a tick can never read a cleared client pointer and still
    // believe it should run.
    bool stop = false;

    // The client being driven, or null when nothing is attached.
    //
    // **Cleared by `Detach` before the join, not after.** The loop reads it under the mutex
    // and releases the mutex before calling `Update()`, so a tick already in flight when
    // `Detach` runs will still finish - which is what the join is for. Clearing it early only
    // stops ticks that have not started yet.
    Client* client = nullptr;

    std::thread thread;

    // Whether the tick thread is still alive. **Cleared by the thread itself, not by
    // `Detach`**, because `Detach` cannot always wait for it: called from a callback it must
    // let the thread go rather than join. This is what makes `Attach` after such a detach
    // either wait its turn or refuse - without it, re-attaching would start a second thread
    // while the first was still winding down, and both would share one stop flag.
    bool thread_live = false;

    // Whether a `Detach` is in progress, so a second one does not try to join the same handle.
    //
    // **Set under the lock, cleared after the join.** `joinable()` is only a snapshot: two
    // concurrent `Detach` calls would both see `true`, one would consume the `std::thread`, and
    // the other would call `join()` on a non-joinable thread - which terminates. This flag is
    // what makes the documented idempotence actually thread-safe.
    bool detaching = false;

    // Set by `Detach` when it had to let the thread go instead of joining it, because it was
    // called from the tick thread itself.
    //
    // **The client's driver gate is released by the thread, not by `Detach`, in that case.**
    // `Detach` runs from inside a completion callback, so the tick thread is still inside
    // `Client::Update()` when it returns. Releasing the gate there would let another thread
    // into the single-threaded executor while the tick thread is still unwinding it. So the
    // release is deferred to the one place that knows the tick has finished: the loop, after
    // `Update()` returns.
    bool release_client_on_exit = false;

    // The client whose gate the deferred release must clear. Set by `Detach` alongside the
    // flag and consumed by the loop.
    //
    // **A `weak_ptr` to the client's state, not a `Client*`.** The deferred release runs after
    // the tick returns, and the client may have been destroyed from inside that tick - so a raw
    // pointer would be dangling. A `weak_ptr` makes "the client is gone" a no-op instead.
    std::weak_ptr<Client::DriverGate> detached_client;

    explicit Impl(std::chrono::milliseconds interval_in) : interval(interval_in) {}
};

BuiltInScheduler::BuiltInScheduler(std::chrono::milliseconds interval)
    : m_impl(std::make_shared<Impl>(interval))
{
    // Zero or negative would make `wait_for` return immediately every time, turning an idle
    // client into a busy loop that burns a core. The interval is clamped rather than rejected
    // because there is no constructor that can return an error (D7), and 1 ms is a defensible
    // reading of "as fast as you can" that still yields.
    if (m_impl->interval < std::chrono::milliseconds(1)) {
        m_impl->interval = std::chrono::milliseconds(1);
    }
}

BuiltInScheduler::~BuiltInScheduler()
{
    // **The scheduler stops itself, not only the client.** An adopter who destroys the
    // scheduler first - the natural order, since it is a local declared before the client -
    // must get a joined thread here rather than a thread outliving its own object.
    Detach();
}

bool BuiltInScheduler::Attach(Client& client)
{
    std::lock_guard<std::mutex> lock(m_impl->mutex);

    if (m_impl->client == &client) {
        // Already driving this client. Idempotent, and `true` because the caller's question -
        // "are you driving me" - is answered yes.
        return true;
    }

    if (m_impl->client != nullptr || m_impl->thread_live || m_impl->detaching) {
        // **Driving another client, or still winding down from one.** Refused rather than
        // silently re-pointed, because one scheduler on two clients is the same
        // two-loops-one-queue mistake as two schedulers on one client (R15), seen from the
        // other side. `false` is what lets the client stay caller-pumped rather than believing
        // it is driven.
        return false;
    }

    // **The client decides, and it decides before any thread exists.** The client's constructor
    // has already registered this scheduler through `RegisterDriver`, so this asks whether that
    // happened - and refuses if it did not. Asking is what makes "a refused scheduler starts no
    // thread" true rather than approximately true: a thread started and then abandoned would
    // already have ticked.
    //
    // **This is the public half of the handshake**, which is what makes `IScheduler`
    // implementable by a third party. `Attach` is handed a `Client&` and has no `shared_ptr` to
    // itself, so it cannot register on its own behalf - the client's constructor holds the
    // `shared_ptr` and registers there. `IsRegisteredDriver` is public so an implementation can
    // ask the question without friendship.
    if (!client.IsRegisteredDriver(*this)) {
        return false;
    }

    m_impl->client = &client;
    m_impl->stop = false;
    m_impl->thread_live = true;

    // **The thread holds its own reference to the impl.** That is what makes a tick that
    // outlives the scheduler safe: if a completion callback destroys the scheduler, the
    // detached thread drops the last reference when it exits rather than reading freed memory.
    // Started under the lock so `Detach` cannot observe a client with no thread; the new thread
    // only takes the mutex inside `wait_for`, which is after this scope releases it.
    std::shared_ptr<Impl> impl = m_impl;
    m_impl->thread = std::thread(&BuiltInScheduler::RunTickLoop, std::move(impl));

    return true;
}

// The tick loop, as a named function rather than a lambda.
//
// **A named function because it is the scheduler's whole behaviour**, not a callback passed to
// `std::thread`. It is the thing a reader has to understand to know what the scheduler does, so
// it belongs beside `Attach` and `Detach` rather than buried in a constructor argument.
//
// **`static`, because it must not touch `this`.** The thread outlives the scheduler object in
// the self-detach case, so everything it needs comes from the `Impl` it holds a reference to.
void BuiltInScheduler::RunTickLoop(std::shared_ptr<Impl> impl)
{
    for (;;) {
        Client* client = nullptr;
        {
            std::unique_lock<std::mutex> lock(impl->mutex);

            // **A timed wait on the condition variable, not a sleep.** It is interruptible, so
            // `Detach` does not have to wait out the interval, and it is the reason shutdown is
            // immediate rather than "up to one interval".
            impl->wake.wait_for(lock, impl->interval, [&impl]() { return impl->stop; });

            if (impl->stop) {
                impl->thread_live = false;
                impl->wake.notify_all();
                return;
            }
            client = impl->client;
        }

        // Outside the lock: `Update()` runs callbacks and can re-enter the client, and holding
        // a scheduler lock across arbitrary adopter code is how a lock order gets invented by
        // accident.
        if (client != nullptr) {
            client->Update();
        }

        // **The deferred release, and it happens here because this is the only place that
        // knows the tick has finished.** `Detach` called from inside a callback cannot join its
        // own thread, so it sets the flag and lets the thread go - but the client is still
        // inside `Update()` at that moment. Releasing the gate there would let another thread
        // into the single-threaded executor while this one is unwinding it, and would let the
        // client be destroyed, freeing the executor underneath this tick. So the release waits
        // until `Update()` has returned.
        //
        // **By client identity, not by scheduler pointer.** the scheduler object may already be
        // destroyed by now - `Detach` is called from its destructor in the common case - so
        // naming it here would be a dangling pointer. The client outlives the scheduler in
        // every ordering the contract allows.
        std::weak_ptr<Client::DriverGate> release;
        {
            std::lock_guard<std::mutex> lock(impl->mutex);
            if (impl->release_client_on_exit) {
                impl->release_client_on_exit = false;
                release                      = impl->detached_client;
                impl->detached_client        = std::weak_ptr<Client::DriverGate>();
            }
        }
        if (!release.expired()) {
            Client::ReleaseDriver(release);
        }

        // **`detaching` is cleared here, not by `Detach`, in the self-detach case.** `Detach`
        // returned while this thread was still inside `Update()`, so it could not clear the
        // flag without letting a new scheduler start a thread into this tick. This is the first
        // moment it is safe, and it is the same moment the gate is released.
        {
            std::lock_guard<std::mutex> lock(impl->mutex);
            impl->detaching = false;
        }
    }
}

void BuiltInScheduler::Detach()
{
    Client* client = nullptr;
    bool    self_detach = false;
    std::thread owned;
    {
        std::lock_guard<std::mutex> lock(m_impl->mutex);

        // **A second `Detach` returns immediately.** `joinable()` is only a snapshot, so two
        // concurrent calls would both see `true`, one would consume the handle and the other
        // would join a non-joinable thread - which terminates. This flag is what makes the
        // documented idempotence actually thread-safe.
        if (m_impl->detaching) {
            return;
        }
        m_impl->detaching = true;

        m_impl->stop = true;
        client = m_impl->client;
        m_impl->client = nullptr;

        // **Whether this is the tick thread detaching itself**, decided under the lock so it
        // cannot change between the decision and the join below.
        self_detach = m_impl->thread.joinable() &&
                      m_impl->thread.get_id() == std::this_thread::get_id();

        // **The handle is taken out under the lock, so this call owns it.** Joining outside the
        // lock is required - the tick loop needs the mutex to notice the stop flag, so joining
        // while holding it is a guaranteed deadlock - but acting on `m_impl->thread` outside
        // the lock is what let two callers race. Moving it out gives this call sole ownership
        // of the join, and leaves `m_impl->thread` empty for the next `Attach`.
        owned = std::move(m_impl->thread);
    }

    // **The notify and the join happen outside the lock.** Joining while holding the mutex the
    // tick loop needs to notice the stop flag is a guaranteed deadlock - the loop wakes, tries
    // to re-acquire, and waits for a thread that is waiting for it.
    m_impl->wake.notify_all();

    if (owned.joinable()) {
        if (self_detach) {
            // **`Detach` called from inside a callback**, so from the tick thread itself.
            // Joining would call `std::terminate`, so the thread is let go: the stop flag is
            // set, it re-reads it as soon as `Update()` returns, and it owns a reference to the
            // impl so it cannot outlive what it reads.
            owned.detach();
        } else {
            owned.join();
        }
    }

    if (client == nullptr) {
        // Nothing was attached, so there is no gate to release and no thread to wait for.
        std::lock_guard<std::mutex> lock(m_impl->mutex);
        m_impl->detaching = false;
        return;
    }

    if (self_detach) {
        // **The release is deferred to the tick thread, because this call is running inside
        // it.** The client is still inside `Update()` right now - this `Detach` was called
        // from a completion callback - so clearing the gate here would let another thread into
        // the single-threaded executor while this one is still unwinding it. The loop releases
        // it after `Update()` returns, which is the first moment it is safe.
        //
        // **`detaching` stays set until then**, so a new scheduler cannot start a thread into
        // this tick even though the scheduler object may already be gone.
        //
        // **A `weak_ptr` to the client's state, not the client itself.** The client may be
        // destroyed from inside this very callback, so by the time the loop releases the gate
        // the `Client` object may be gone - and the state with it, which makes the release a
        // no-op rather than a use-after-free.
        std::lock_guard<std::mutex> lock(m_impl->mutex);
        m_impl->detached_client        = Client::GetGate(*client);
        m_impl->release_client_on_exit = true;
        return;
    }

    // **Released here, because the join above has already proved the tick is finished.**
    // Leaving the client pointing at a scheduler that is being destroyed is a dangling pointer
    // the client's destructor would follow.
    client->ReleaseDriver();

    std::lock_guard<std::mutex> lock(m_impl->mutex);
    m_impl->detaching = false;
}

bool BuiltInScheduler::IsRunning() const
{
    std::lock_guard<std::mutex> lock(m_impl->mutex);

    // **`thread_live`, not `client != nullptr`.** The two differ in exactly the case that
    // matters: a self-detach clears `client` while the tick thread is still unwinding
    // `Update()`, so reporting attachment would say "stopped" while a thread is still alive and
    // about to touch the client. `thread_live` is cleared by the thread itself as it exits,
    // which is the question a caller actually asks - "is it safe to reattach or touch the
    // client".
    return m_impl->thread_live;
}

std::chrono::milliseconds BuiltInScheduler::Interval() const
{
    return m_impl->interval;
}

} // namespace lootlocker
