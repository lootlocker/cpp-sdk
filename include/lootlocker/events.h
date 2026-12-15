#pragma once

// The central event system (D22, T11c).
//
// **The rule: a callback reports the outcome of one call you made; an event reports that
// something happened in the system, whoever caused it.** A transition caused by your own call
// is reported by both, and they are not the same thing - the callback carries the HTTP result
// (status, body, error), the event carries the resulting state. Neither replaces the other.
//
// **So an event named `SessionStarted` fires on every session start**, including one the
// developer asked for. An event that skipped the transitions the caller caused would make its
// own name a lie, and would leave a game unable to answer "did my login actually take effect"
// from the event stream alone. This is what the Unity SDK does - `TriggerSessionStarted` is
// called from every auth path, alongside that path's own callback.
//
// **The callback runs first, the event second, in the same frame.** `SetSession` queues the
// event from inside the completion handler and `Dispatch()` runs after the executor, so a
// handler that reacts to `SessionStarted` sees the session already stored.
//
// **Delivery happens from `Client::Update()`** (D5), like every other callback. `Publish`
// only queues; nothing is delivered from inside a request, so a handler that submits a
// request cannot re-enter the executor.
//
// **A `Subscription` is move-only and RAII.** Going out of scope stops delivery, which is
// what makes unsubscribing impossible to forget. The Unity SDK's
// `Unsubscribe<T>(type, handler)` requires the caller to keep the exact handler object alive
// to unsubscribe, which is a lifetime trap in C++; a handle removes the trap.
//
// **A `Subscription` may outlive the client.** It holds a `weak_ptr` to the event system's
// state rather than a pointer to the client, so destroying the client first is safe and
// delivers nothing - the same shape as `Player::IsValid()`.

#include <lootlocker/session.h>

#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <type_traits>
#include <utility>

namespace lootlocker {

// What happened. Presence and connectivity land here later (D22).
enum class EventType {
    SessionStarted,
    SessionRefreshed,
    SessionExpired,
    SessionEnded,
    SessionRestored,
};

// The base every event carries.
//
// **`timestamp_ms` is stamped by `Publish`, not by the publisher.** A field every publisher
// has to remember to set is a field that is eventually wrong, and the value answers the same
// question for every event: when did this happen. It is wall-clock UTC milliseconds rather
// than a monotonic count, because an event is a record of when something happened - a game
// logging it wants a time it can compare against its own logs, not a value that is only
// meaningful relative to the process that produced it.
struct Event {
    EventType    type = EventType::SessionStarted;
    std::int64_t timestamp_ms = 0;
};
// A session lifecycle event.
//
// **`session` is populated for `SessionStarted`, `SessionRefreshed` and `SessionRestored`;
// `player_ulid` for all five.** An expired session has no session to carry - that is what
// expired means - and an ended one has just been cleared, so a copy would be a snapshot of
// something the client no longer has. `player_ulid` is populated on every one, because "which
// player" is the question a handler asks first in every case.
struct SessionEvent : Event {
    Session     session;
    std::string player_ulid;
};

// Marks an event type as one the SDK publishes.
//
// **This is what makes `Subscribe<E>(type, ...)` safe without RTTI.** The handler's downcast
// is only valid if the queue entry really is an `E`, and the queue entry is created by
// `Publish<E>`. Without this, `Subscribe<OtherEvent>(EventType::SessionStarted, ...)` compiles
// and then casts a `SessionEvent` to `OtherEvent` - undefined behaviour from a call that
// looked reasonable.
//
// **A new event type must add a specialisation here**, which is the point: the compiler asks
// the question rather than a comment.
//
// The primary template answers `false` rather than being left undefined, so the `static_assert`
// in `Subscribe` fires with its own message instead of failing to instantiate.
template <typename E>
struct EventTypeOf {
    static constexpr bool kKnown = false;
};

template <>
struct EventTypeOf<SessionEvent> {
    static constexpr bool kKnown = true;
};

// The event system's shared state. Defined in `src/core/events.cpp`; named here only so
// `Subscription` can hold a `weak_ptr` to it. Deliberately opaque: the subscription list and
// the delivery queue are the bus's business, and an adopter that could see them would be
// tempted to assert on them instead of on what a handler received.
struct EventSystemState;

// The RAII handle a `Subscribe` returns.
class Subscription {
public:
    Subscription() = default;
    ~Subscription();

    Subscription(Subscription&& other) noexcept;
    Subscription& operator=(Subscription&& other) noexcept;

    Subscription(const Subscription&)            = delete;
    Subscription& operator=(const Subscription&) = delete;

    // Unsubscribes now. The destructor does the same, so this is only for the rare case that
    // wants to stop delivery before the handle goes out of scope.
    void Reset();

    // Whether this handle still refers to a live subscription. False after `Reset()`, after a
    // move, and after the client that owned the event system was destroyed.
    bool IsActive() const;

private:
    friend class EventSystem;

    Subscription(std::weak_ptr<EventSystemState> state, std::uint64_t id);

    std::weak_ptr<EventSystemState> m_state;
    std::uint64_t                   m_id = 0;
};

class EventSystem {
public:
    EventSystem();
    ~EventSystem();

    EventSystem(const EventSystem&)            = delete;
    EventSystem& operator=(const EventSystem&) = delete;

    // Registers `handler` for `type` and returns the handle that unsubscribes it.
    //
    // **`E` is the event type the handler takes**, and it must be the type the SDK publishes
    // for `type` - `Subscribe<SessionEvent>(EventType::SessionRefreshed, ...)`. It is carried
    // by the template rather than deduced from the handler because a lambda's parameter type
    // is not deducible through a `std::function` conversion.
    //
    // **The event type is checked, not just the base class.** `Subscribe<OtherEvent>(
    // EventType::SessionStarted, ...)` would compile with only a `is_base_of` assert, and
    // then the SDK's `SessionEvent` would be `static_cast` to `OtherEvent` - undefined
    // behaviour from a call that looked reasonable. `EventTypeOf<E>` is specialised for every
    // event type the SDK publishes, so an unknown one is a compile error.
    //
    // **The enumerator itself cannot be checked here**, because `type` is a runtime argument
    // and a `static_assert` on it does not evaluate to a constant. It does not need to be:
    // `SessionEvent` is the only event type, and it is published under all four session
    // enumerators, so any `type` an adopter can name is one `SessionEvent` covers.
    template <typename E, typename Handler>
    Subscription Subscribe(EventType type, Handler handler)
    {
        static_assert(std::is_base_of<Event, E>::value,
                      "an event type must derive from lootlocker::Event");
        static_assert(EventTypeOf<E>::kKnown,
                      "this event type is not one the SDK publishes - "
                      "Subscribe<SessionEvent>(EventType::SessionStarted, ...) is the only "
                      "event type available");

        return SubscribeErased(type, [handler](const Event& event) {
            // **A downcast with no RTTI, and it is safe because the queue entry was created
            // by `Publish<E>` for this same `type`.** The SDK is the only publisher, so a
            // mismatch is a bug in the SDK rather than something an adopter can cause.
            handler(static_cast<const E&>(event));
        });
    }

    // Stops delivery to every subscriber, and drops anything already queued.
    //
    // **Queued events are dropped too.** "No event is delivered after `UnsubscribeAll()`" has
    // to cover the events that were already in flight as well as the ones that have not
    // happened yet - otherwise a handler runs after the caller said stop.
    void UnsubscribeAll();

    // Queues an event for delivery on the next `Dispatch()`.
    //
    // **Not for adopters.** It is public because `core` publishes from the executor and
    // `src/` is not on an adopter's include path (D18), the same reason
    // `Client::SetSessionRecoveryHook` is.
    template <typename E>
    void Publish(const E& event)
    {
        static_assert(std::is_base_of<Event, E>::value,
                      "an event type must derive from lootlocker::Event");

        E stamped = event;
        stamped.timestamp_ms = NowMs();

        // **Boxed as the concrete type, not sliced to `Event`.** The queue has to preserve
        // what was published, because the handler's downcast is what makes the typed
        // `Subscribe<E>` work without RTTI.
        std::shared_ptr<const Event> boxed = std::make_shared<E>(std::move(stamped));
        PublishErased(std::move(boxed));
    }

    // Delivers everything queued. Called by `Client::Update()` after the executor has run, so
    // an event produced by a request is delivered in the same frame as that request's
    // callback (D5).
    //
    // **Not for adopters, so it is private.** Delivery is the client's frame, not the
    // adopter's: a handler that ran because someone called `Dispatch()` directly would run
    // outside `Update()`, where the SDK's own ordering guarantees do not hold. `Client` is the
    // only friend, which is how `core` reaches it - `src/` is not on an adopter's include path
    // (D18), the same reason `Publish` is public.

private:
    friend class Client;

    void Dispatch();

    Subscription SubscribeErased(EventType type, std::function<void(const Event&)> handler);
    void         PublishErased(std::shared_ptr<const Event> event);

    static std::int64_t NowMs()
    {
        return std::chrono::duration_cast<std::chrono::milliseconds>(
                   std::chrono::system_clock::now().time_since_epoch())
            .count();
    }

    std::shared_ptr<EventSystemState> m_state;
};

} // namespace lootlocker
