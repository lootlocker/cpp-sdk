#include <lootlocker/events.h>

#include <cstddef>
#include <map>
#include <utility>
#include <vector>

namespace lootlocker {

// The bus's state, shared with every `Subscription` through a `weak_ptr`.
//
// **Shared-owned rather than owned by value by the `EventSystem`**, because a `Subscription`
// has to be able to ask "am I still live" without touching the client - and a handle that
// outlived its client must not dereference freed memory. The `EventSystem` holds the only
// strong reference, so the state dies with the client and every outstanding handle expires
// with it. That is what makes "no event is delivered after the client is destroyed" true
// without the client having to track its handles.
struct EventSystemState {
    struct Subscriber {
        EventType                            type;
        std::function<void(const Event&)>    handler;
    };

    // Keyed by id rather than by type, so unsubscribing is a lookup rather than a search for
    // a handler object - which is the lifetime trap the RAII handle exists to avoid.
    std::map<std::uint64_t, Subscriber> subscribers;

    // Events waiting for the next `Dispatch()`. A vector of pairs rather than a per-type
    // queue, because delivery order across types is the order things happened, and a handler
    // for one type should not be able to observe a different order than a handler for
    // another.
    std::vector<std::pair<EventType, std::shared_ptr<const Event>>> queue;

    std::uint64_t next_id = 1;

    // Bumped by `UnsubscribeAll()`, so a dispatch already in progress stops rather than
    // delivering to handlers the caller has just removed.
    std::uint64_t generation = 0;

    // Guards against a handler calling `Dispatch()` re-entrantly. The outer loop owns the
    // queue it took, so a nested call would deliver the same events twice.
    bool dispatching = false;
};

Subscription::Subscription(std::weak_ptr<EventSystemState> state, std::uint64_t id)
    : m_state(std::move(state)), m_id(id)
{
}

Subscription::~Subscription()
{
    Reset();
}

Subscription::Subscription(Subscription&& other) noexcept
    : m_state(std::move(other.m_state)), m_id(other.m_id)
{
    // **The moved-from handle is disarmed**, so its destructor does not unsubscribe the
    // subscription the new handle now owns. Belt and braces: moving the `weak_ptr` already
    // leaves the source empty, so its `Reset()` would be a no-op - but relying on that is a
    // subtlety a reader should not have to notice, and the invariant is cheaper to state than
    // to reason about.
    other.m_id = 0;
}

Subscription& Subscription::operator=(Subscription&& other) noexcept
{
    if (this != &other) {
        // The subscription this handle already owned is released first, or assigning over a
        // live handle would leak it - the destructor is the only other place that
        // unsubscribes, and it will not run for the overwritten value.
        Reset();

        m_state    = std::move(other.m_state);
        m_id       = other.m_id;
        other.m_id = 0;
    }
    return *this;
}

void Subscription::Reset()
{
    if (m_id == 0) {
        return;
    }

    // **A dead state is not an error.** The client was destroyed first, which took the
    // subscription list with it; there is nothing left to unsubscribe from.
    if (std::shared_ptr<EventSystemState> state = m_state.lock()) {
        state->subscribers.erase(m_id);
    }

    m_id = 0;
    m_state.reset();
}

bool Subscription::IsActive() const
{
    if (m_id == 0) {
        return false;
    }
    const std::shared_ptr<EventSystemState> state = m_state.lock();
    return state != nullptr && state->subscribers.find(m_id) != state->subscribers.end();
}

EventSystem::EventSystem() : m_state(std::make_shared<EventSystemState>())
{
}

EventSystem::~EventSystem() = default;

Subscription EventSystem::SubscribeErased(EventType type,
                                          std::function<void(const Event&)> handler)
{
    const std::uint64_t id = m_state->next_id++;

    EventSystemState::Subscriber subscriber;
    subscriber.type    = type;
    subscriber.handler = std::move(handler);
    m_state->subscribers.emplace(id, std::move(subscriber));

    return Subscription(m_state, id);
}

void EventSystem::PublishErased(std::shared_ptr<const Event> event)
{
    if (!event) {
        return;
    }
    m_state->queue.emplace_back(event->type, std::move(event));
}

void EventSystem::UnsubscribeAll()
{
    m_state->subscribers.clear();

    // **The queue goes too.** An event that was published before the call but not yet
    // delivered would otherwise reach a handler after the caller said stop, which is exactly
    // the guarantee `UnsubscribeAll()` makes.
    m_state->queue.clear();

    ++m_state->generation;
}

void EventSystem::Dispatch()
{
    if (m_state->dispatching) {
        return;
    }

    // **The queue is taken, not iterated.** A handler that publishes - or that causes a
    // request to complete - must not have its event delivered inside this loop, because that
    // would make delivery order depend on handler behaviour. It is delivered on the next
    // `Update()`, like everything else (D5).
    std::vector<std::pair<EventType, std::shared_ptr<const Event>>> pending;
    pending.swap(m_state->queue);

    if (pending.empty()) {
        return;
    }

    m_state->dispatching = true;
    const std::uint64_t generation = m_state->generation;

    for (const auto& entry : pending) {
        // **Re-checked per event, not once.** A handler may call `UnsubscribeAll()`, and the
        // events after it must not be delivered.
        if (m_state->generation != generation) {
            break;
        }

        // A snapshot of the ids, because a handler may subscribe or unsubscribe while this
        // loop runs and mutating the map underneath it would invalidate the iterator.
        std::vector<std::uint64_t> ids;
        ids.reserve(m_state->subscribers.size());
        for (const auto& pair : m_state->subscribers) {
            if (pair.second.type == entry.first) {
                ids.push_back(pair.first);
            }
        }

        for (const std::uint64_t id : ids) {
            if (m_state->generation != generation) {
                break;
            }

            // **Looked up again, not held.** A handler earlier in this loop may have
            // unsubscribed a later one, and a subscription that is gone must not be called.
            const auto it = m_state->subscribers.find(id);
            if (it == m_state->subscribers.end()) {
                continue;
            }

            // Copied, so a handler that unsubscribes itself does not destroy the callable it
            // is currently running inside.
            const std::function<void(const Event&)> handler = it->second.handler;
            handler(*entry.second);
        }
    }

    m_state->dispatching = false;
}

} // namespace lootlocker
