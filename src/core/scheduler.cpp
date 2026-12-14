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

void BuiltInScheduler::Attach(Client& client)
{
    std::lock_guard<std::mutex> lock(m_impl->mutex);

    if (m_impl->client != nullptr || m_impl->thread_live) {
        // Already driving a client, or still winding down from one. Idempotent when it is the
        // same client; a different client is refused rather than silently re-pointed, because
        // one scheduler on two clients is the same two-loops-one-queue mistake as two
        // schedulers on one client (R15), seen from the other side.
        return;
    }

    // **The client decides, and it decides before any thread exists.** The constructor has
    // already registered this scheduler, so this call is a no-op for the accepted one - but it
    // is what refuses a scheduler attached outside the constructor, which is the other way to
    // become a second driver. Asking first is also what makes "a refused scheduler starts no
    // thread" true rather than approximately true: a thread started and then abandoned would
    // already have ticked.
    if (!client.AttachScheduler(*this)) {
        return;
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
    m_impl->thread = std::thread([impl]() {
        for (;;) {
            Client* client = nullptr;
            {
                std::unique_lock<std::mutex> lock(impl->mutex);

                // **A timed wait on the condition variable, not a sleep.** It is
                // interruptible, so `Detach` does not have to wait out the interval, and it is
                // the reason shutdown is immediate rather than "up to one interval".
                impl->wake.wait_for(lock, impl->interval, [&impl]() { return impl->stop; });

                if (impl->stop) {
                    impl->thread_live = false;
                    impl->wake.notify_all();
                    return;
                }
                client = impl->client;
            }

            // Outside the lock: `Update()` runs callbacks and can re-enter the client, and
            // holding a scheduler lock across arbitrary adopter code is how a lock order gets
            // invented by accident.
            if (client != nullptr) {
                client->Update();
            }
        }
    });
}

void BuiltInScheduler::Detach()
{
    Client* client = nullptr;
    {
        std::lock_guard<std::mutex> lock(m_impl->mutex);
        m_impl->stop = true;
        client = m_impl->client;
        m_impl->client = nullptr;
    }

    // **The notify and the join happen outside the lock.** Joining while holding the mutex the
    // tick loop needs to notice the stop flag is a guaranteed deadlock - the loop wakes, tries
    // to re-acquire, and waits for a thread that is waiting for it.
    m_impl->wake.notify_all();

    if (m_impl->thread.joinable()) {
        if (m_impl->thread.get_id() == std::this_thread::get_id()) {
            // **`Detach` called from inside a callback**, so from the tick thread itself.
            // Joining would call `std::terminate`, so the thread is let go: the stop flag is
            // set, it re-reads it as soon as `Update()` returns, and it owns a reference to the
            // impl so it cannot outlive what it reads.
            m_impl->thread.detach();
        } else {
            m_impl->thread.join();
        }
    }

    // **Released in both cases, including the self-detached one.** Leaving the client pointing
    // at a scheduler that is being destroyed is a dangling pointer the client's destructor
    // would follow. This is safe from the tick thread: it takes the client's driver lock
    // briefly and calls nothing.
    if (client != nullptr) {
        client->DetachScheduler(*this);
    }
}

bool BuiltInScheduler::IsRunning() const
{
    std::lock_guard<std::mutex> lock(m_impl->mutex);
    return m_impl->client != nullptr;
}

std::chrono::milliseconds BuiltInScheduler::Interval() const
{
    return m_impl->interval;
}

} // namespace lootlocker
