#include "executor.h"

#include <algorithm>
#include <utility>

namespace lootlocker {
namespace core {

namespace {

Error MakeError(ErrorCode code, const std::string& message, int status_code = 0)
{
    Error e;
    e.code = code;
    e.status_code = status_code;
    e.message = message;
    return e;
}

// Whether a finished attempt may be retried at all, before the attempt budget is
// considered. This is the policy from D25, in one place.
bool IsRetryableStatus(int status_code)
{
    // 0 means no response arrived: a transport failure, which is retryable in principle.
    if (status_code == 0) {
        return true;
    }
    // 429 is the server asking us to come back later.
    if (status_code == 429) {
        return true;
    }
    // 5xx is the server failing, which may be transient.
    if (status_code >= 500 && status_code <= 599) {
        return true;
    }
    // Everything else, including every other 4xx, will be the same answer again. A 400
    // will be a 400 again.
    return false;
}

} // namespace

Executor::Executor(const ExecutorSettings& settings)
    : m_config(settings.queue), m_config_error(settings.config_error),
      m_transport(settings.transport), m_clock(*settings.clock), m_logger(settings.logger),
      m_session_token(settings.session_token),
      m_on_session_extended(settings.on_session_extended),
      m_on_session_rejected(settings.on_session_rejected),
      m_on_session_expired(settings.on_session_expired),
      m_rate_limiter(settings.rate_limit, *settings.clock)
{
}

Executor::~Executor()
{
    Abandon();
}

bool Executor::SetTransport(std::weak_ptr<IHttpTransport> transport)
{
    // Refused while anything is in flight. An in-flight entry holds only a transfer id,
    // which means nothing to a different transport: swapping underneath would poll and
    // cancel that id on the new one, and the old transfer would never be cancelled. The
    // caller drains first, because only the caller knows whether waiting is acceptable.
    if (InFlightCount() > 0) {
        if (std::shared_ptr<Logger> logger = m_logger.lock()) {
            logger->Log(LogLevel::Warning,
                        "SetTransport was refused: requests are still in flight, so the "
                        "current transport cannot be replaced yet");
        }
        return false;
    }

    m_transport = std::move(transport);
    return true;
}

std::weak_ptr<IHttpTransport> Executor::GetTransport() const
{
    return m_transport;
}

std::size_t Executor::QueuedCount() const
{
    std::size_t queued = 0;
    for (const auto& entry : m_entries) {
        if (!entry.second.in_flight) {
            ++queued;
        }
    }
    return queued;
}

std::size_t Executor::InFlightCount() const
{
    std::size_t in_flight = 0;
    for (const auto& entry : m_entries) {
        if (entry.second.in_flight) {
            ++in_flight;
        }
    }
    return in_flight;
}

std::int64_t Executor::TimeoutMs() const
{
    return static_cast<std::int64_t>(m_config.request_timeout_seconds) * 1000;
}

std::int64_t Executor::BackoffMs(int attempts, const Completion& completion) const
{
    // A server that told us when to come back is obeyed exactly. Guessing at a back-off
    // when the server has stated the answer is how a client gets itself rate limited
    // harder.
    //
    // `>= 0` rather than `> 0`: `Retry-After: 0` is a valid instruction to retry
    // immediately, and treating it as absent would apply the exponential back-off instead.
    // The field is only set when the header was present, so 0 here means "the server said
    // zero", not "no header".
    if (completion.error.retry_after_seconds >= 0 && completion.error.retry_after_present) {
        return static_cast<std::int64_t>(completion.error.retry_after_seconds) * 1000;
    }

    // initial * factor^(attempts-1), capped so a long retry chain cannot overflow into a
    // negative delay.
    //
    // The cap is checked BEFORE the multiplication, not after. Checking afterwards is
    // undefined behaviour rather than a late clamp: a large enough `backoff_factor` or
    // retry count overflows signed `int64_t` on the multiply itself, and the compiler is
    // entitled to assume that never happens.
    std::int64_t delay = m_config.initial_backoff_ms;
    for (int i = 1; i < attempts; ++i) {
        if (m_config.backoff_factor <= 0) {
            return kMaxBackoffMs;
        }
        if (delay > kMaxBackoffMs / m_config.backoff_factor) {
            return kMaxBackoffMs;
        }
        delay *= m_config.backoff_factor;
    }
    return delay > kMaxBackoffMs ? kMaxBackoffMs : delay;
}

void Executor::ParseRetryAfter(const std::string& value, Error& error)
{
    // `Retry-After` is server-controlled input, so it is not trusted to be small. The
    // accumulator is 64-bit and checked against the public field's range before narrowing:
    // a header of "99999999999999999999" would otherwise overflow a signed `int` on the
    // multiply, which is undefined behaviour and can produce a negative delay.
    std::int64_t seconds = 0;
    bool any_digit = false;

    for (const char c : value) {
        if (c < '0' || c > '9') {
            // Not a delay-seconds value. The HTTP-date form is legal but we do not parse
            // it, so it is treated as absent rather than guessed at.
            return;
        }
        any_digit = true;
        if (seconds > (2147483647 - (c - '0')) / 10) {
            // Clamp rather than reject: the server asked us to wait a very long time, and
            // waiting the maximum we can represent is closer to obeying than ignoring it.
            error.retry_after_seconds = 2147483647;
            error.retry_after_present = true;
            return;
        }
        seconds = seconds * 10 + (c - '0');
    }

    if (!any_digit) {
        return;
    }

    error.retry_after_seconds = static_cast<int>(seconds);
    error.retry_after_present = true;
}

RequestId Executor::Submit(PendingRequest request, CompletionHandler on_done)
{
    const std::int64_t now = m_clock.NowMs();

    // An invalid config rejects everything, and the handler still runs - on the next
    // `Update()`, like every other rejection, because callbacks fire from `Update()` (D5).
    // Silently dropping the handler would leave a caller waiting for a callback that never
    // comes.
    if (!m_config_error.Ok()) {
        if (on_done) {
            Completion completion;
            completion.error = m_config_error;
            m_rejected.push_back(
                [handler = std::move(on_done), completion]() { handler(completion); });
        }
        return RequestId();
    }

    // The queue is full. `deny_when_backed_up` decides whether that is an error or a wait:
    // a game that would rather stall than drop a request leaves it false and the request
    // simply waits its turn.
    if (m_config.deny_when_backed_up
        && static_cast<int>(QueuedCount()) >= m_config.max_queue_size) {
        if (on_done) {
            Completion completion;
            completion.error = MakeError(ErrorCode::QueueFull,
                                         "the request queue is full; the request was not sent");
            m_rejected.push_back(
                [handler = std::move(on_done), completion]() { handler(completion); });
        }
        return RequestId();
    }

    Entry entry;
    entry.id = RequestId::Next();
    entry.request = std::move(request);
    entry.on_done = std::move(on_done);
    entry.ready_at_ms = now;

    const RequestId id = entry.id;
    m_entries.emplace(id, std::move(entry));
    return id;
}

void Executor::DeliverLater(Completion completion, CompletionHandler on_done)
{
    // **The same queue a rejected request uses**, because the mechanism is identical: a
    // completion that is already decided, delivered on the next `Update()`. The only
    // difference is that this one is a success.
    m_rejected.push_back(
        [handler = std::move(on_done), completion]() { handler(completion); });
}

void Executor::DrainRejected()
{
    if (m_rejected.empty()) {
        return;
    }
    // Moved out first: a handler is allowed to submit another request, which would
    // otherwise mutate the vector we are iterating.
    std::vector<std::function<void()>> rejected;
    rejected.swap(m_rejected);
    for (auto& handler : rejected) {
        handler();
    }
}

void Executor::Deliver(std::vector<CompletionHandler>& handlers,
                       std::vector<Completion>& completions)
{
    for (std::size_t i = 0; i < handlers.size(); ++i) {
        if (handlers[i]) {
            handlers[i](completions[i]);
        }
    }
}

void Executor::LogAttempt(const Entry& entry, const Completion& completion,
                          std::int64_t duration_ms)
{
    std::shared_ptr<Logger> logger = m_logger.lock();
    if (!logger) {
        return;
    }

    log::HttpEntry http;
    http.method = entry.request.method;
    http.url = entry.request.url;
    http.request_body = entry.request.body;
    http.response_body = completion.body;
    http.status_code = completion.status_code;
    http.duration_ms = duration_ms;
    http.attempt = entry.attempts;
    http.request_id = entry.id.ToString();

    std::string trace_id;
    if (completion.headers.Get("LL-Trace-Id", trace_id)) {
        http.trace_id = trace_id;
    }

    // Through `LogExchange`, never `LogHttp` directly: that is the only path that
    // obfuscates both bodies first (D26, R28).
    log::LogExchange(*logger, http);
}

void Executor::FinishOrRetry(RequestId id, Completion completion, std::int64_t now,
                             std::vector<CompletionHandler>& out_handlers,
                             std::vector<Completion>& out_completions)
{
    const auto it = m_entries.find(id);
    if (it == m_entries.end()) {
        return;
    }
    Entry& entry = it->second;

    // --- Classify the outcome ---------------------------------------------------------
    //
    // Every non-2xx status is an error, not just 4xx and 5xx. A 3xx matters specifically
    // because redirects are disabled in the default transport (D3): a 302 arrives here as
    // a plain response, and if it were left as `None` the module layer would try to decode
    // the redirect body as a normal API response and report a confusing decode error
    // instead of "the server redirected us".
    //
    // 204 is the one legitimate empty success (`EndSession`), and it is a 2xx, so it is
    // unaffected.
    if (completion.status_code == 0) {
        completion.error = MakeError(ErrorCode::Transport,
                                     "no response arrived: the transport failed");
    } else if (completion.status_code == 429) {
        completion.error = MakeError(ErrorCode::RateLimited, "the server rate limited us",
                                     completion.status_code);
    } else if (completion.status_code >= 300) {
        completion.error = MakeError(ErrorCode::Http, "the server returned an error status",
                                     completion.status_code);
    }

    // A `Retry-After` header is the server's own instruction, so it is read before the
    // retry decision rather than after.
    std::string retry_after;
    if (completion.headers.Get("Retry-After", retry_after)) {
        ParseRetryAfter(retry_after, completion.error);
    }

    // The id goes on the completion as well as the log, so a caller holding a failed result
    // can quote the same id the server saw. `Error::request_id` documents itself as "also
    // sent as the LL-Request-Id header", and a support ticket is usually raised from a
    // failure, not a success - so leaving it empty on failure defeats the purpose.
    completion.error.request_id = id.ToString();

    // --- Recover a rejected session ---------------------------------------------------
    //
    // **A 401/403 on an authenticated request is not delivered; it is recovered from** (T18).
    // The token was rejected, so the request is held, the session is recovered, and the same
    // request is retried with the same `RequestId` - which is what makes a server log show
    // one id across the recovery rather than two unrelated ones.
    //
    // **Once per request.** A second 401 after a successful recovery falls through to the
    // normal path and is delivered: the token was fresh and still rejected, so the problem is
    // not the token, and retrying again would loop.
    //
    // **Only for a request that carried a token.** A game-scoped request has no session to
    // recover, and a 403 on one is a real permission failure rather than an expired token.
    //
    // 403 is included because the backend's `PlayerAuth` returns 403 for both a missing and
    // an expired token - it does not use 401 - so treating only 401 as recoverable would miss
    // every expired session.
    const bool session_rejected = (completion.status_code == 401 || completion.status_code == 403);
    if (session_rejected && entry.request.requires_session && !entry.request.player_ulid.empty() &&
        !entry.recovery_attempted) {
        entry.recovery_attempted = true;
        entry.in_flight          = false;
        entry.transfer           = 0;

        // **`SessionExpired` is published whether or not recovery is possible** (T11c). The
        // token was rejected, so the session is gone - that is a fact about the session, not
        // about whether this SDK can get a new one. A game that turned recovery off still
        // needs to hear that its session died, and this is the only way it can find out: the
        // 401 is delivered to one caller, and every other subscriber would otherwise never
        // know.
        //
        // Published before the recovery attempt, so a handler sees "expired" before
        // "refreshed" - which is the order the two happened in.
        // **`sent_token`, not `requires_session`** (T11c). The latter describes the endpoint;
        // a request made before the player has a session sends no token, and a 401 on it does
        // not mean a session expired - there was none to expire.
        if (m_on_session_expired && entry.sent_token) {
            m_on_session_expired(entry.request.player_ulid);
        }

        // Held, not promoted: `awaiting_recovery` keeps phase 3 from sending it again before
        // the recovery has finished.
        entry.awaiting_recovery = true;

        // **The rejection is kept, not discarded.** If recovery fails, this is what the
        // caller gets - with its real status, body and trace data rather than a synthesized
        // 401.
        entry.rejected_completion = completion;

        const RequestId   id_for_callback = id;
        const std::string player_ulid     = entry.request.player_ulid;

        // **The callback may fire synchronously or later.** A recovery that can answer
        // without a round trip may call back immediately; one that has to authenticate calls
        // back from a later `Update()`. Both are handled by looking the entry up again rather
        // than holding a reference, because it may have been erased by a cancellation.
        //
        // **An empty hook means "no recovery is possible"**, not "call it anyway". A client
        // that never linked the auth module has no hook, and calling through an empty
        // `std::function` terminates - so the rejection is delivered instead, which is the
        // honest answer for a client that cannot recover.
        const bool started =
            m_on_session_rejected &&
            m_on_session_rejected(player_ulid, [this, id_for_callback](bool recovered) {
                const auto held = m_entries.find(id_for_callback);
                if (held == m_entries.end()) {
                    return;
                }
                Entry& waiting = held->second;
                waiting.awaiting_recovery = false;

                if (recovered) {
                    // Ready now, so phase 3 promotes it on the next `Update()`.
                    //
                    // **`SessionRefreshed` is not published here.** The recovery's own auth
                    // call stores the new session, and `Client::SetSession` is the single
                    // funnel every session change passes through - so it is the one place
                    // that can tell "a session replaced an existing one" from "a session came
                    // into being", and it publishes there. Publishing here as well would
                    // report the same refresh twice.
                    waiting.ready_at_ms = 0;
                } else {
                    // Recovery failed, so the original rejection is what the caller gets.
                    // Flagged rather than delivered here, because this may be running inside
                    // the executor's own poll loop and delivering would re-enter it.
                    waiting.recovery_failed = true;
                }
            });

        if (started) {
            return;
        }

        // Nothing to recover with. Fall through and deliver the original rejection rather
        // than holding a request that will never be retried.
        entry.awaiting_recovery = false;
    }

    // --- Retry or deliver -------------------------------------------------------------

    const bool retryable = IsRetryableStatus(completion.status_code);

    // **A lost response is retried, whatever the method** (owner, 2026-11-20). This
    // deliberately does not distinguish a POST from a GET.
    //
    // The earlier design carried a per-request `idempotent` flag and refused to retry a
    // non-idempotent request whose response was lost, because a POST that timed out may
    // have succeeded and retrying it can double-grant (R25). The owner's call is that the
    // other SDKs do not do this and we should not either: the flag moves a correctness
    // decision onto the caller, and a caller who forgets it gets a request that silently
    // never retries. R25 is therefore an **accepted risk**, not a closed one - see the
    // spec's risk table.
    if (retryable && entry.attempts <= m_config.max_retries) {
        entry.in_flight = false;
        entry.transfer = 0;
        entry.ready_at_ms = now + BackoffMs(entry.attempts, completion);
        return;
    }

    // Delivered. The entry is erased before the handler runs, so a handler that submits a
    // new request cannot invalidate the map under us.
    out_handlers.push_back(std::move(entry.on_done));
    out_completions.push_back(std::move(completion));
    m_entries.erase(it);
}

bool Executor::Update()
{
    DrainRejected();

    const std::int64_t now = m_clock.NowMs();

    // The executor is the one place that reads the clock, and it pushes the delta into every
    // tickable component. A component that read the clock itself would advance only when
    // someone happened to ask it something, which is how the limiter used to work.
    //
    // Initialisation is tracked separately from the timestamp. `Clock` only promises
    // monotonic milliseconds, not a non-zero origin, so a clock that legitimately starts at 0
    // would otherwise leave `m_last_tick_ms` at 0 for ever and compute a delta of 0 every
    // time - the limiter's buckets would never advance and held requests would stay blocked.
    std::int64_t delta_ms = 0;
    if (m_has_ticked) {
        delta_ms = now - m_last_tick_ms;
    }
    m_has_ticked = true;
    m_last_tick_ms = now;
    m_rate_limiter.Tick(delta_ms);

    std::vector<CompletionHandler> handlers;
    std::vector<Completion>        completions;

    // --- Phase 0: is there a transport at all? ----------------------------------------
    //
    // A dead transport is not a retryable condition: there is nothing to retry with, so
    // every queued and in-flight request would sit in the queue forever and `Update()`
    // would keep returning true. That is a hang, and a hang is worse than an error.
    //
    // This is the case the `weak_ptr` seam exists to make detectable (D3): the adopter's
    // transport died, so the SDK notices and fails the requests instead of dereferencing
    // freed memory or spinning.
    std::shared_ptr<IHttpTransport> transport = m_transport.lock();
    if (!transport) {
        if (!m_entries.empty()) {
            if (std::shared_ptr<Logger> logger = m_logger.lock()) {
                logger->Log(LogLevel::Error,
                            "no transport is available; queued and in-flight requests are "
                            "being failed");
            }
            FailAll("no transport is available");
        }
        return false;
    }

    // --- Phase 1: poll what is in flight ----------------------------------------------
    //
    // Collected first, then processed, because `FinishOrRetry` erases from `m_entries` and
    // a handler may submit. Iterating the map while either happens is the bug this
    // two-step exists to avoid.
    //
    // The response is kept here rather than re-polled in phase 2. `IHttpTransport::Poll` is
    // documented as "called once per Update()", and a transport is entitled to consume its
    // completion on the first poll - so polling again would lose the response and report an
    // empty result.
    struct Finished {
        RequestId                 id;
        IHttpTransport::Response  response;
    };

    std::vector<Finished>      finished;
    std::vector<RequestId>     timed_out;

    for (auto& pair : m_entries) {
        Entry& entry = pair.second;
        if (!entry.in_flight) {
            continue;
        }

        // The timeout is checked before the poll, so a transfer that never reports
        // completion is still bounded. A transport that ignores `Cancel` cannot hold a
        // request forever.
        if (now - entry.started_at_ms >= TimeoutMs()) {
            timed_out.push_back(entry.id);
            continue;
        }

        Finished done;
        done.id = entry.id;
        if (transport->Poll(entry.transfer, done.response)) {
            finished.push_back(std::move(done));
        }
    }

    // --- Phase 2: collect completions -------------------------------------------------

    for (Finished& done : finished) {
        const auto it = m_entries.find(done.id);
        if (it == m_entries.end()) {
            continue;
        }
        Entry& entry = it->second;

        transport->Cancel(entry.transfer);

        Completion completion;
        completion.status_code = done.response.status_code;
        completion.headers = std::move(done.response.headers);
        completion.body = std::move(done.response.body);
        completion.attempts = entry.attempts;

        LogAttempt(entry, completion, now - entry.started_at_ms);

        // **A successful authenticated call extends the session**, so the moment of that call
        // is when the backend's 12-hour TTL started counting. Recording it here is what makes
        // the trust window work: without it `last_active_at` would stay 0 and every check
        // would ping.
        //
        // Only on success, and only for a request that carried a token - a 401 did not extend
        // anything, and a game-scoped request has no session to extend.
        if (m_on_session_extended && entry.request.requires_session &&
            !entry.request.player_ulid.empty() && completion.status_code >= 200 &&
            completion.status_code < 300) {
            std::string date;
            std::int64_t server_time = 0;
            if (completion.headers.Get("Date", date) && TryParseRfc3339(date, server_time)) {
                m_on_session_extended(entry.request.player_ulid, server_time);
            }
        }

        FinishOrRetry(done.id, std::move(completion), now, handlers, completions);
    }

    for (const RequestId id : timed_out) {
        const auto it = m_entries.find(id);
        if (it == m_entries.end()) {
            continue;
        }
        Entry& entry = it->second;

        if (entry.transfer != 0) {
            transport->Cancel(entry.transfer);
        }

        Completion completion;
        completion.status_code = 0;
        completion.attempts = entry.attempts;
        completion.error = MakeError(ErrorCode::Transport, "the request timed out");

        LogAttempt(entry, completion, now - entry.started_at_ms);
        FinishOrRetry(id, std::move(completion), now, handlers, completions);
    }

    // --- Phase 3: promote what is ready -----------------------------------------------
    //
    // After polling, so a slot freed by a completion in this same `Update()` is used in
    // this same `Update()`. That is what makes one call drain a frame's worth of work
    // rather than one item.

    {
        std::vector<RequestId>     ready;
        for (const auto& pair : m_entries) {
            const Entry& entry = pair.second;
            if (!entry.in_flight && !entry.awaiting_recovery && !entry.recovery_failed &&
                entry.ready_at_ms <= now) {
                ready.push_back(entry.id);
            }
        }
        // Id order, so the queue is FIFO among requests that are equally ready.
        std::sort(ready.begin(), ready.end());

        for (const RequestId id : ready) {
            if (static_cast<int>(InFlightCount()) >= m_config.max_in_flight) {
                break;
            }

            // The client-side throttle (D25). A tripped request is **held, not dropped**:
            // it stays queued and is promoted on a later `Update()` once the window clears.
            // The caller sees nothing until then, because a rate limit is self-restraint,
            // not an error.
            //
            // Checked here rather than at submit time, because the limiter counts requests
            // that are actually sent. Counting at submit would throttle a caller for
            // queueing work it never got to send.
            if (!m_rate_limiter.CanAcquire()) {
                // Nothing else can be promoted either: the limiter is a global gate, so
                // breaking here is correct and avoids a pointless loop over the rest.
                break;
            }

            const auto it = m_entries.find(id);
            if (it == m_entries.end()) {
                continue;
            }
            Entry& entry = it->second;

            IHttpTransport::Request request;
            request.method = entry.request.method;
            request.url = entry.request.url;
            request.headers = entry.request.headers;
            request.body = entry.request.body;
            request.timeout_seconds = m_config.request_timeout_seconds;

            // The id goes on the wire as `LL-Request-Id`, so a support ticket can be
            // matched to a server log line (D25).
            //
            // Set here, at send time, rather than on the stored request, so that a retry
            // re-sends the same logical request with the same id - which is what makes a
            // server log show one id across attempts rather than one per attempt.
            request.headers.Set("LL-Request-Id", entry.id.ToString());

            // The session token, read at send time rather than at queue time, so a request
            // queued before a session started still carries the token once it is sent.
            //
            // Set here rather than by a definition, because it is identical for every
            // endpoint and a definition that forgot it would produce a 401 that looks like
            // an auth bug. A definition that is itself an authentication request opts out,
            // because an authentication request is not an authenticated request.
            if (entry.request.requires_session && m_session_token) {
                const std::string token = m_session_token(entry.request.player_ulid);
                if (!token.empty()) {
                    request.headers.Set("x-session-token", token);
                    // **Recorded, because `requires_session` describes the endpoint, not the
                    // attempt** (T11c). A request made before the player has a session sends
                    // no token, and a 401 on it does not mean a session expired - there was
                    // none to expire. The expiry event is gated on this.
                    entry.sent_token = true;
                }
            }

            ++entry.attempts;
            entry.started_at_ms = now;

            const IHttpTransport::TransferId transfer = transport->Start(request);
            if (transfer == 0) {
                // The transport refused to start. Treated as a transport failure rather
                // than a request that is still running, so the retry policy decides.
                Completion completion;
                completion.status_code = 0;
                completion.attempts = entry.attempts;
                completion.error = MakeError(ErrorCode::Transport,
                                             "the transport could not start the request");
                FinishOrRetry(id, std::move(completion), now, handlers, completions);
                continue;
            }

            entry.transfer = transfer;
            entry.in_flight = true;

            // Recorded only now, after the transfer actually started. A `Start` that
            // returned 0 sent nothing, so counting it would burn quota for a request that
            // never left - and repeated failures could hold unrelated queued requests.
            m_rate_limiter.Commit();
        }
    }

    // --- Phase 4: deliver -------------------------------------------------------------
    //
    // Last, so every handler sees a queue that has already been advanced. A handler that
    // submits a request gets it started on the next `Update()`, not recursively inside
    // this one.

    // A recovery that failed leaves the original rejection to be delivered. Collected here
    // rather than delivered from the recovery callback, because that callback may run inside
    // phase 1's poll loop and delivering there would re-enter the executor.
    {
        std::vector<RequestId> failed;
        for (const auto& pair : m_entries) {
            if (pair.second.recovery_failed) {
                failed.push_back(pair.first);
            }
        }

        for (const RequestId id : failed) {
            const auto it = m_entries.find(id);
            if (it == m_entries.end()) {
                continue;
            }
            Entry& entry = it->second;

            // **The original rejection, delivered verbatim.** Not a synthesized 401: the real
            // status, body and trace data are what the caller was promised, and a 403 that
            // became a 401 with an empty body would be a lie about what the server said.
            Completion completion = std::move(entry.rejected_completion);
            completion.attempts   = entry.attempts;

            handlers.push_back(std::move(entry.on_done));
            completions.push_back(std::move(completion));
            m_entries.erase(it);
        }
    }

    Deliver(handlers, completions);

    return !m_entries.empty() || !m_rejected.empty();
}

void Executor::FailAll(const std::string& reason)
{
    std::vector<CompletionHandler> handlers;
    std::vector<Completion>        completions;

    for (auto& pair : m_entries) {
        Entry& entry = pair.second;
        Completion completion;
        completion.status_code = 0;
        completion.attempts = entry.attempts;
        // `Transport`, not `Cancelled`: the request did not fail because anyone
        // cancelled it, it failed because there is no way to send it. An adopter
        // branching on the code needs to tell "I cancelled this" from "the SDK could
        // not send this".
        completion.error = MakeError(ErrorCode::Transport, reason);
        completion.error.request_id = entry.id.ToString();

        handlers.push_back(std::move(entry.on_done));
        completions.push_back(std::move(completion));
    }
    m_entries.clear();

    Deliver(handlers, completions);
}

void Executor::Abandon()
{
    std::shared_ptr<IHttpTransport> transport = m_transport.lock();
    if (transport) {
        for (auto& pair : m_entries) {
            if (pair.second.in_flight && pair.second.transfer != 0) {
                transport->Cancel(pair.second.transfer);
            }
        }
    }

    // Handlers are dropped, not invoked. This runs from the destructor, where calling back
    // into a half-destroyed client is worse than silence.
    m_entries.clear();
    m_rejected.clear();
}

} // namespace core
} // namespace lootlocker
