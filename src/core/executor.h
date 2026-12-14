#pragma once

// The request executor (D25). Internal: `lootlocker::core::` is not on an adopter's include
// path (D18).
//
// This is the queue state machine. It owns three things the transport does not: retry with
// back-off, timeouts, and the concurrency cap. It is driven entirely by `Update()`, which
// does a frame's worth of work and never waits on the network (D5).
//
// The rate limiter (T11a) is deliberately NOT here yet. It is a separate concern with its
// own clock arithmetic, and folding it in now would mean writing the queue twice.

#include <lootlocker/config.h>
#include <lootlocker/events.h>
#include <lootlocker/header_map.h>
#include <lootlocker/http_transport.h>
#include <lootlocker/log.h>
#include <lootlocker/request_id.h>
#include <lootlocker/result.h>
#include <lootlocker/timezone.h>

#include "clock.h"
#include "rate_limiter.h"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <vector>

namespace lootlocker {
namespace core {

// One request, as the executor sees it.
//
// Deliberately not `IHttpTransport::Request`: the transport's shape is the wire contract,
// and this carries the policy the transport has no business knowing about.
struct PendingRequest {
    std::string method;
    std::string url;
    HeaderMap   headers;
    std::string body;

    // Whether the executor should attach `x-session-token` when it sends this. False for an
    // authentication request, which is not an authenticated request by definition.
    bool requires_session = true;

    // Which player's session to attach (D29). Empty means "no session" - a game-scoped
    // request. The facade fills this from its own member, so the definition layer stays
    // unchanged: `Send` still takes a `Client&`, and the player context travels here.
    std::string player_ulid;
};

// The outcome of one request, delivered exactly once.
struct Completion {
    // 0 when no response arrived, which is how a transport failure is told apart from a
    // 4xx (D23).
    int         status_code = 0;
    HeaderMap   headers;
    std::string body;

    // `code` is `None` on success. On failure it is the coarse kind, and `status_code`
    // carries the HTTP status when there was one.
    Error error;

    // How many attempts were made in total, 1-based. A caller that sees 3 knows the
    // request was retried twice.
    int attempts = 1;
};

using CompletionHandler = std::function<void(const Completion&)>;

// Everything the executor needs to be constructed.
//
// A struct rather than a parameter list, because the executor has five dependencies and
// three of them are optional. Three overloads existed to avoid naming the optional ones;
// with no users yet there is nothing to keep compatible, and one shape is easier to read
// and to extend than three that differ by a trailing argument.
struct ExecutorSettings {
    QueueConfig queue;

    // The rate limiter's policy (D25). Defaults are the production values, so a caller that
    // does not care gets the real limiter rather than a disabled one.
    RateLimitConfig rate_limit;

    // The transport. Empty means "none available", which the executor reports rather than
    // crashing on - a build without curl and no injected transport is a supported state.
    std::weak_ptr<IHttpTransport> transport;

    // The clock. Never null: the executor dereferences it, and a test supplies a fake.
    Clock* clock = nullptr;

    // Supplies the session token to send as `x-session-token`, or an empty string when there
    // is no session for that player.
    //
    // **Keyed by player** (D29). A client-wide callback would send the first player's token
    // for the second player's request, which is a silent wrong-player bug.
    //
    // A callback rather than a string, because the token changes when a session starts or
    // ends and the executor must see the current one at send time, not the one that existed
    // when the request was queued.
    //
    // Empty means "no session support", which is what a test that does not care gets.
    std::function<std::string(const std::string&)> session_token;

    // Called when an authenticated request succeeds, with the player it was for and the
    // server's time from the response's `Date` header.
    //
    // **This is what keeps `last_active_at` current**, and therefore what makes the trust
    // window work: the backend extends the session on every successful call, so the moment of
    // that call is when the 12-hour TTL started counting. Without it the field would stay 0
    // and every check would ping.
    //
    // **A callback, not a flag.** The name says "on session active" but it is a notification
    // with a payload, not a boolean the executor consults - and the executor owns no session
    // state, which is the point of D29. It knows only that *some* player's session was
    // extended and tells whoever wired it up.
    //
    // Empty means "no session support", same as `session_token`.
    std::function<void(const std::string&, std::int64_t)> on_session_extended;

    // Called when an authenticated request is rejected with 401/403, before any recovery is
    // attempted (D22, T11c).
    //
    // **`SessionExpired` is published from here and nowhere else.** The other three session
    // events are store transitions, so `Client::SetSession` and `Client::ClearSessionFor`
    // publish them - they are the single funnel every session change passes through, and the
    // only places that can tell a refresh from a start. Expiry is different: it is detected
    // from a response, which only the executor sees.
    //
    // **Published whether or not recovery is possible.** The token was rejected, so the
    // session is gone - that is a fact about the session, not about whether this SDK can get a
    // new one. A game that turned recovery off still needs to hear it, and this is the only
    // way it can: the 401 is delivered to one caller, and every other subscriber would
    // otherwise never know.
    //
    // Empty means "no events", which is what a test that does not care gets.
    std::function<void(const std::string&)> on_session_expired;

    // Called when an authenticated request is rejected with 401/403, to recover the session
    // and let the request be retried.
    //
    // **The executor owns the decision, not the caller** (T18). A caller that had to handle
    // this itself would get it wrong in the same way for every endpoint, and the retry has to
    // reuse the same `RequestId` so a server log shows one id across the recovery.
    //
    // Returns true when recovery was started, in which case the request is held rather than
    // delivered and is retried once the callback fires. Returns false when there is nothing
    // to recover with, in which case the 401 is delivered as a failure.
    //
    // **Called at most once per request.** A second 401 after a successful recovery is
    // delivered: the token was fresh and still rejected, so the problem is not the token.
    //
    // Empty means "no recovery", which is what a test that does not care gets.
    std::function<bool(const std::string&, std::function<void(bool)>)> on_session_rejected;

    std::weak_ptr<Logger> logger;

    // Empty when the config was usable. A non-empty error makes every submission reject with
    // it, which is how an inert client still delivers its handlers.
    Error config_error;
};

class Executor {
public:
    explicit Executor(const ExecutorSettings& settings);
    ~Executor();

    Executor(const Executor&)            = delete;
    Executor& operator=(const Executor&) = delete;

    // Queues a request and returns its id. Never invokes the handler synchronously: the
    // contract is that callbacks fire on the thread that calls `Update()` (D5), so a
    // rejected request is delivered on the next `Update()` too.
    //
    // Returns an invalid `RequestId` when the request was rejected outright, which happens
    // when the queue is full and `deny_when_backed_up` is set, or when the config is
    // invalid. The handler still runs, with `QueueFull` or `InvalidConfig`.
    //
    // **Every submission is its own request. There is no deduplication or grouping**
    // (owner, 2026-11-19). Two identical submissions are two requests, and both are sent.
    // The reason is that the API is not guaranteed to be idempotent: "add 5 gold" sent
    // five times must yield 25, not 5, and the SDK cannot tell that case apart from a
    // harmless repeated read. The Unity SDK built this and then turned it off for the same
    // reason.
    RequestId Submit(PendingRequest request, CompletionHandler on_done);

    // Delivers a completion on the next `Update()` without sending anything.
    //
    // **For a decision the SDK can make locally.** `CheckSession` answers from the trust
    // window when the token is fresh, and that answer still has to arrive from `Update()`
    // like every other callback (D5) - a caller that got it synchronously would have a
    // re-entrancy bug that only appears for players whose token happens to be fresh.
    //
    // `Submit` cannot express this: it either sends the request or rejects it with an error,
    // and a locally-decided *success* is neither.
    void DeliverLater(Completion completion, CompletionHandler on_done);

    // A frame's worth of work. Returns false when nothing is queued and nothing is in
    // flight, which is what lets a loop-less program terminate.
    bool Update();

    // Replaces the transport. The executor holds a `weak_ptr` and locks it per use, so a
    // transport that dies mid-flight is detected rather than dereferenced.
    //
    // **Refused while anything is in flight**, and returns false when it refuses. An
    // in-flight entry holds only a transfer id, which is meaningful to the transport that
    // issued it and to no other: swapping the transport underneath would poll and cancel
    // that id on the new one, and the old transfer would never be cancelled. Draining
    // first is the caller's job, because only the caller knows whether waiting is
    // acceptable.
    bool SetTransport(std::weak_ptr<IHttpTransport> transport);

    // The transport in use. Empty when the client has none, which happens when curl was
    // not built in and nothing was injected.
    std::weak_ptr<IHttpTransport> GetTransport() const;

    std::size_t QueuedCount() const;
    std::size_t InFlightCount() const;

    // Cancels every in-flight transfer and drops the queue without invoking handlers.
    // Called from the destructor, where invoking a handler would be a callback into a
    // half-destroyed client.
    void Abandon();

private:
    struct Entry {
        RequestId         id;
        PendingRequest    request;

        // The one handler waiting on this request. A single handler, not a vector: requests
        // are never grouped (owner, 2026-11-19), so an entry has exactly one caller. A
        // vector would add an allocation per submission and imply an invariant that no
        // longer exists.
        CompletionHandler on_done;

        // Attempts started so far, 1-based once the first one begins.
        int attempts = 0;

        // Whether recovery has already been tried for this request. **Once per request**, so
        // a second 401 after a successful recovery is delivered rather than looping.
        bool recovery_attempted = false;

        // Whether the request is waiting on a recovery attempt. Held rather than promoted
        // until the recovery callback fires.
        bool awaiting_recovery = false;

        // Set by the recovery callback when recovery failed, so the original rejection is
        // delivered on the next `Update()` rather than from inside the callback.
        bool recovery_failed = false;

        // Whether the attempt actually carried `x-session-token` (T11c).
        //
        // **`requires_session` describes the endpoint, not the attempt.** A request made
        // before the player has a session sends no token, so a 401 on it does not mean a
        // session expired - there was none to expire. The expiry event is gated on this.
        bool sent_token = false;

        // **The rejection that started the recovery, kept verbatim.**
        //
        // Synthesizing a fresh 401 on failure loses the real status (a 403 became a 401), the
        // body, and any server error or trace data - so `RawBody()` came back empty and the
        // caller could not see what the server actually said. The original completion is what
        // the contract promises to deliver, so it is what is stored.
        Completion rejected_completion;

        // Not before this time. Set on submit and on every retry.
        std::int64_t ready_at_ms = 0;

        std::int64_t                 started_at_ms = 0;
        IHttpTransport::TransferId   transfer = 0;
        bool                         in_flight = false;
    };

    // Decide whether a finished attempt is retried or delivered, and either requeue it or
    // move its handlers into the delivery lists. Shared by the poll path and the
    // start-failure path so the policy exists in exactly one place.
    void FinishOrRetry(RequestId id, Completion completion, std::int64_t now,
                       std::vector<CompletionHandler>& out_handlers,
                       std::vector<Completion>& out_completions);

    // Parse a `Retry-After` header into `error.retry_after_seconds`, clamping rather than
    // overflowing. Server-controlled input, so it is not trusted to be small.
    static void ParseRetryAfter(const std::string& value, Error& error);

    void Deliver(std::vector<CompletionHandler>& handlers, std::vector<Completion>& completions);

    void DrainRejected();

    void FailAll(const std::string& reason);

    void LogAttempt(const Entry& entry, const Completion& completion, std::int64_t duration_ms);

    std::int64_t TimeoutMs() const;
    std::int64_t BackoffMs(int attempts, const Completion& completion) const;

    // The longest delay a back-off may produce. A day is far beyond any sane back-off and
    // exists only to keep the arithmetic total.
    static constexpr std::int64_t kMaxBackoffMs = 86400000;

    QueueConfig                    m_config;
    Error                          m_config_error;
    std::weak_ptr<IHttpTransport>  m_transport;
    Clock&                         m_clock;
    std::weak_ptr<Logger>          m_logger;
    std::function<std::string(const std::string&)> m_session_token;
    std::function<void(const std::string&, std::int64_t)> m_on_session_extended;
    std::function<bool(const std::string&, std::function<void(bool)>)> m_on_session_rejected;
    std::function<void(const std::string&)> m_on_session_expired;

    std::int64_t m_last_tick_ms = 0;
    bool         m_has_ticked = false;

    // The client-side throttle (D25). Held by value: it is small, it is ticked by `Update()`,
    // and it has no reason to outlive the executor.
    RateLimiter m_rate_limiter;

    std::map<RequestId, Entry>     m_entries;

    // Handlers for requests rejected at submit time. Bounded by how many the caller
    // submits while the queue is full, and drained on the next `Update()`.
    //
    // `void()` rather than `CompletionHandler`: the completion is already decided, so
    // there is nothing left to pass.
    std::vector<std::function<void()>> m_rejected;
};

} // namespace core
} // namespace lootlocker
