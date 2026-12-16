#pragma once

// The scheduler seam (D5, D18, R15).
//
// The SDK is caller-pumped: nothing moves until someone calls `Client::Update()`. That is the
// right default for a game, which already has a loop. It is the wrong default for a tool, a
// test, or a small application with no loop of its own - so the SDK ships one scheduler, and
// the adopter has to name it.
//
// **Nothing here starts on its own.** Constructing a `Client` starts no thread; a thread
// exists only because the adopter constructed a `BuiltInScheduler` and handed it to the
// client. That is the whole of D5's "opt-in" rule, and it is what keeps an implicit thread
// out of a game library: an implicit thread fights the host's own threading model, breaks on
// platforms where thread creation is restricted, and makes shutdown ordering the SDK's
// problem instead of the host's.
//
// **The seam is public and the mechanism is not** (D18). `IScheduler` is an interface an
// engine wrapper can implement to drive the client from its own ticker; the tick loop lives
// in a `.cpp`, so a game can drive the client however it likes and still cannot reach inside
// it.

#include <chrono>
#include <memory>

namespace lootlocker {

class Client;

// How a client is driven.
//
// The client calls `Attach` once, at construction, and `Detach` once, at destruction. An
// implementation owns whatever thread it needs and calls `Client::Update()` from it.
//
// **One scheduler per client** (R15). A client refuses a second one, because two loops
// ticking one queue is a data race with a friendly name: the executor is single-threaded by
// contract, and here the contract is enforced rather than documented.
//
// **A scheduler must be owned by a `shared_ptr`.** The client holds it weakly - the same
// contract as the transport and the state writer - so that a scheduler the adopter destroys
// before its client is simply absent rather than a dangling pointer. The client takes that
// weak reference from the `shared_ptr` it is handed, so ownership is a requirement of the
// call rather than something recovered at runtime.
class IScheduler {
public:
    virtual ~IScheduler() = default;

    // Called by the client once, at construction, **after** the client has registered this
    // scheduler. The scheduler must call `client.Update()` from whatever thread it owns.
    //
    // **Called from the constructing thread**, so an implementation that starts a thread here
    // must not assume the client is already being ticked when this returns.
    //
    // **Returns whether this scheduler is now driving `client`.** `false` means it refused and
    // started no thread, and the client stays caller-pumped.
    //
    // **An implementation computes this from its own state, and from
    // `Client::RegisterDriver()`.** It does not need anything private: one scheduler drives one
    // client, so a scheduler already attached to client A refuses client B by looking at its
    // own `client` field, and a scheduler that is free calls `client.RegisterDriver(*this)` -
    // which is public for exactly this reason - to take the client's gate before starting a
    // thread. A scheduler that skips `RegisterDriver` and starts a ticker anyway is not
    // registered, so the client will refuse its ticks and accept the host's.
    //
    // **`Attach` must tick from one consistent thread.** This is a contract on the
    // implementation, not a suggestion: the client's executor is single-threaded, and the
    // client enforces it by naming the first thread that calls `Update()` and refusing any
    // other. An engine wrapper that ticks from a job system, a thread pool, or any source that
    // can hand the tick to a different thread each time will be refused - the client will
    // appear to stall, and the log will say why.
    //
    // That is deliberate rather than an oversight. Unity's `MonoBehaviour.Update` and Unreal's
    // `FTSTicker` both tick from one thread, so the contract costs an engine wrapper nothing.
    // An adopter whose tick source genuinely cannot promise one thread - a job system, a
    // thread pool - sets `Config::allow_multithreaded_update`, which turns the refusal into a
    // serialised wait instead. The trade is stated there: callbacks then fire on whichever
    // thread won, which is why it is opt-in and the default is the refusal.
    virtual bool Attach(Client& client) = 0;

    // Called by the client once, at destruction, and by the scheduler's own destructor.
    //
    // **Must stop the thread and join it**, must be safe to call twice, and must be safe to
    // call when nothing is attached. The client calls it before it destroys anything a tick
    // touches, which is what makes "destroy the client while a tick is in progress" a wait
    // rather than a use-after-free.
    //
    // **The one exception, and it is unavoidable: a call from the tick thread itself cannot
    // join.** That happens when the scheduler is destroyed from inside a completion callback,
    // which runs on the tick thread. Joining your own thread is `std::terminate`, so an
    // implementation must let the thread go instead - set the stop flag, detach the handle, and
    // return. The thread then exits on its own, and it must hold a reference to whatever it
    // reads so it cannot outlive it.
    //
    // **`Detach` returning does not always mean the thread has stopped.** In the self-detach
    // case it returns while the thread is still unwinding its last `Update()`. That is why
    // `IsRunning()` exists and why it reports the thread rather than the attachment: a caller
    // that needs to know the thread is gone must ask, not assume.
    virtual void Detach() = 0;
};

// One thread, a fixed interval, `Update()` on each tick. Opt-in.
//
// **One thread, not a pool** (D5). The SDK's own work is queue bookkeeping and JSON decoding,
// which is cheap; the expensive part is the network wait, and that is already off-thread
// inside the transport. A pool would buy parallelism the MVP has no use for, at the cost of
// the ordering a single thread gives for free.
//
// **With a scheduler attached the client belongs to the scheduler's thread.** Callbacks fire
// there, and calling into the client from another thread is a data race - the same contract
// as a host loop, just on a thread the adopter did not write. Stop the scheduler with
// `Detach()` before touching the client from somewhere else.
class BuiltInScheduler : public IScheduler {
public:
    // 10 ms, which is the interval the README's hand-written loop uses. Fast enough that a
    // request submitted this frame is sent this frame, slow enough that an idle client is not
    // spinning a core.
    static constexpr std::chrono::milliseconds kDefaultInterval{10};

    explicit BuiltInScheduler(std::chrono::milliseconds interval = kDefaultInterval);
    ~BuiltInScheduler() override;

    BuiltInScheduler(const BuiltInScheduler&)            = delete;
    BuiltInScheduler& operator=(const BuiltInScheduler&) = delete;

    // Starts the thread. **Refused when this scheduler is already driving another client**,
    // in which case no thread is started, `IsRunning()` stays false, and `false` is returned
    // so the client can undo its registration (R15).
    //
    // The constructor registers the scheduler before calling this, so the client-side check is
    // a no-op for the accepted one; it is what refuses a scheduler attached outside the
    // constructor.
    //
    // Idempotent: attaching an already-running scheduler to the same client does nothing and
    // returns `true`.
    bool Attach(Client& client) override;

    // Stops the thread and joins it. Idempotent.
    void Detach() override;

    // Whether the tick thread is alive. For a test, and for an adopter who wants to assert
    // their own shutdown ordering.
    //
    // **`false` means no thread is running**, which is the question a caller asks before
    // reattaching or touching the client. It is not "is a client attached": a self-detach
    // clears the client while the thread is still unwinding its last `Update()`, and reporting
    // that as stopped would invite a caller to reattach into a live thread.
    bool IsRunning() const;

    std::chrono::milliseconds Interval() const;

private:
    // **Shared, not unique, because the tick thread holds a reference to it.**
    //
    // A completion callback runs on the tick thread and may destroy the scheduler - the
    // natural thing for a one-shot program to do from its last callback. With a `unique_ptr`
    // that destroys the very object the thread is executing in and frees the mutex and
    // condition variable it is about to wait on. A shared impl means the thread keeps its own
    // state alive until it exits, and the cost is one refcount.
    struct Impl;

    // The tick loop. `static` because it must not touch `this`: the thread outlives the
    // scheduler object in the self-detach case, so everything it needs comes from the `Impl` it
    // holds a reference to.
    static void RunTickLoop(std::shared_ptr<Impl> impl);

    std::shared_ptr<Impl> m_impl;
};

} // namespace lootlocker
