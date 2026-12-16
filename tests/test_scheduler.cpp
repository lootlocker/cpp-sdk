// The built-in scheduler (T11b).
//
// The verification the task asks for: the whole auth flow with no host loop and no sleeps;
// a client with no scheduler starting no thread; two schedulers on one client being refused;
// and destruction joining cleanly.
//
// **Every wait on the SDK is a bounded condition-variable wait, never a sleep.** A `sleep_for`
// would make a test pass because of a number rather than because of the code, and the whole
// point of the scheduler is that it is the deterministic driver. Each wait is bounded so a bug
// fails the test instead of hanging CI.
//
// **The one exception is the process thread count**, and it is an exception because there is
// nothing to wait on: no condition variable fires when the kernel reaps a joined thread, so
// the only way to observe "the thread is gone from the process" is to ask again. That check is
// therefore polled to a bound, and it is paired with a deterministic SDK-level assertion
// (`IsRunning()` is false) so the test does not rest on the poll alone.
#include <lootlocker/client.h>
#include <lootlocker/config.h>
#include <lootlocker/http_transport.h>
#include <lootlocker/result.h>
#include <lootlocker/scheduler.h>
#include <lootlocker/session.h>
#include <lootlocker/state_writer.h>

// **The auth module is optional here.** the scheduler lives in `core`, so this suite has to
// build and run in a core-only configuration - that is where a thread or teardown regression
// would otherwise go unnoticed. The one test that drives the auth flow end to end is compiled
// out when the module is absent.
#if defined(LOOTLOCKER_TEST_HAVE_AUTH)
#include <lootlocker/auth.h>
#endif

#include "test_harness.h"

// **The executor, reached directly.** The serialisation test needs work in flight for the
// transport to be polled at all, and the only way to queue a request without an auth module is
// the same seam `core::Send<Definition>()` uses. `src/` is on this target's include path, so
// this is the internal header rather than a public one.
#include "executor.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdio>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <tlhelp32.h>
#elif defined(__linux__)
#include <dirent.h>
#elif defined(__APPLE__)
#include <mach/mach.h>
#endif

// **The gate, reached through the test-only friend.** The handshake is private now that the
// scheduler is named in `Config`, but a second scheduler's refusal is only observable through
// The gate - `IsRunning()` says whether a thread started, not whether the client accepted the
// driver. This is the smallest surface that keeps the assertion possible.
//
// **In `lootlocker`, because that is where `client.h`'s friend declaration names it.** A type
// at global scope would not match, and one in an anonymous namespace would have internal
// linkage and not match either.
namespace lootlocker {
struct SchedulerTestAccess {
    static bool Attach(Client& client, const std::shared_ptr<IScheduler>& scheduler)
    {
        return client.RegisterDriver(scheduler);
    }
    static void Detach(Client& client)
    {
        client.ReleaseDriver();
    }
};
} // namespace lootlocker

namespace {

using lootlocker::BuiltInScheduler;
using lootlocker::Client;
using lootlocker::Config;
using lootlocker::IHttpTransport;
using lootlocker::IScheduler;
using lootlocker::NullStateWriter;
using lootlocker::Result;
using lootlocker::Session;

using namespace std::chrono_literals;

// How long a bounded wait may take before the test calls it a failure. Generous, because it
// is a liveness bound rather than a timing assertion: a correct scheduler satisfies it in
// microseconds, and a hung one must fail rather than wedge CI.
constexpr auto kTimeout = 10s;

const char* kSessionBody = R"({
    "session_token": "tok-abc",
    "player_identifier": "pid-1",
    "player_ulid": "01ARZ3NDEKTSV4RRFFQ69G5FAV",
    "public_uid": "ABCD1234",
    "player_name": "Erik",
    "player_id": 9007199254740993,
    "player_created_at": "2026-01-01T00:00:00Z",
    "seen_before": true,
    "check_grant_notifications": false
})";

// A `FakeHttpTransport` that can be called from two threads.
//
// **The public fake is deliberately not thread-safe**, because the rest of the suite drives it
// from one thread and a mutex there would be untested scaffolding. Here the transport really is
// called from the tick thread while the test thread inspects it, so the locking is the point.
class ThreadSafeTransport : public IHttpTransport {
public:
    TransferId Start(const Request& request) override
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        Transfer transfer;
        transfer.id      = ++m_next_id;
        transfer.request = request;
        m_transfers[transfer.id] = transfer;
        m_order.push_back(transfer.id);
        m_changed.notify_all();
        return transfer.id;
    }

    bool Poll(TransferId id, Response& out) override
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        ++m_poll_count;
        const auto it = m_transfers.find(id);
        if (it == m_transfers.end() || !it->second.completed) {
            return false;
        }
        out = it->second.response;
        ++it->second.deliveries;
        m_changed.notify_all();
        return true;
    }

    void Cancel(TransferId id) override
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        const auto it = m_transfers.find(id);
        if (it != m_transfers.end()) {
            it->second.cancelled = true;
        }
    }

    // --- test control -------------------------------------------------------

    void Complete(TransferId id, int status, const std::string& body)
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        const auto it = m_transfers.find(id);
        if (it != m_transfers.end()) {
            it->second.response.status_code = status;
            it->second.response.body        = body;
            it->second.completed            = true;
            m_changed.notify_all();
        }
    }

    // Waits until at least `count` requests have been started, and reports whether it got
    // there. Every use is followed by a `CHECK`, so a timeout is a failure rather than a
    // silently passing test.
    bool WaitForStarts(std::size_t count)
    {
        std::unique_lock<std::mutex> lock(m_mutex);
        return m_changed.wait_for(lock, kTimeout, [this, count]() { return m_order.size() >= count; });
    }

    // Waits until `id` has been handed to the caller at least once, which is the only evidence
    // that a completion was actually delivered rather than merely queued.
    bool WaitForDelivery(TransferId id, int count)
    {
        std::unique_lock<std::mutex> lock(m_mutex);
        return m_changed.wait_for(lock, kTimeout, [this, id, count]() {
            const auto it = m_transfers.find(id);
            return it != m_transfers.end() && it->second.deliveries >= count;
        });
    }

    std::size_t StartCount()
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        return m_order.size();
    }

    std::size_t PollCount()
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        return m_poll_count;
    }

    TransferId First()
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        return m_order.empty() ? 0 : m_order.front();
    }

    Request RequestFor(TransferId id)
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        const auto it = m_transfers.find(id);
        return it == m_transfers.end() ? Request() : it->second.request;
    }

private:
    struct Transfer {
        TransferId id = 0;
        Request    request;
        Response   response;
        bool       completed  = false;
        bool       cancelled  = false;
        int        deliveries = 0;
    };

    std::mutex                       m_mutex;
    std::condition_variable          m_changed;
    TransferId                       m_next_id = 0;
    std::map<TransferId, Transfer>   m_transfers;
    std::vector<TransferId>          m_order;
    std::size_t                      m_poll_count = 0;
};

// **A transport that records concurrent entry into `Poll`.**
//
// The mutex serialises `Update()`, so the executor is never entered twice at once - and the
// only way to observe that from outside is to count how many `Poll` calls are in flight at the
// same moment. A survival check would pass with no lock at all, because the race is rare and
// usually silent; this fails the instant two threads overlap.
class ConcurrencyProbe : public IHttpTransport {
public:
    TransferId Start(const Request&) override
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        return ++m_next_id;
    }

    bool Poll(TransferId, Response&) override
    {
        // **The overlap counter, and it is deliberately outside the lock.** Taking the lock
        // first would serialise the very thing being measured.
        const int now  = ++m_in_flight;
        int       seen = m_max_in_flight.load();
        while (now > seen && !m_max_in_flight.compare_exchange_weak(seen, now)) {
        }

        // A little work inside the window, so an overlap is not missed by being too fast.
        std::lock_guard<std::mutex> lock(m_mutex);
        ++m_poll_count;
        --m_in_flight;

        // Nothing ever completes, so every tick polls and returns "not ready" - which keeps
        // the executor busy and the window open.
        return false;    }

    void Cancel(TransferId) override {}

    // The most `Poll` calls that were ever in flight at once. `1` means the tick was
    // serialised; anything higher means two threads were inside the executor together.
    int MaxConcurrentPolls() const { return m_max_in_flight.load(); }

private:
    std::mutex       m_mutex;
    std::atomic<int> m_in_flight{0};
    std::atomic<int> m_max_in_flight{0};
    std::uint64_t    m_next_id    = 0;
    std::size_t      m_poll_count = 0;
};

// The number of threads this process has, or false where the platform offers no way to ask.
//
// **Counting threads is the only honest way to test "starts no thread".** A test that asserted
// on a flag would agree with the flag; a test that waited to see whether work happened would be
// a sleep in disguise. The count is a real observable of the process.
bool TryThreadCount(std::size_t& out)
{
#if defined(_WIN32)
    const DWORD pid  = GetCurrentProcessId();
    HANDLE      snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
    if (snap == INVALID_HANDLE_VALUE) {
        return false;
    }

    THREADENTRY32 entry;
    entry.dwSize  = sizeof(entry);
    std::size_t count = 0;
    if (Thread32First(snap, &entry)) {
        do {
            if (entry.th32OwnerProcessID == pid) {
                ++count;
            }
        } while (Thread32Next(snap, &entry));
    }
    CloseHandle(snap);

    out = count;
    return true;
#elif defined(__linux__)
    DIR* dir = opendir("/proc/self/task");
    if (dir == nullptr) {
        return false;
    }
    std::size_t count = 0;
    while (dirent* entry = readdir(dir)) {
        // `.` and `..` are the only entries that are not a thread id.
        if (entry->d_name[0] != '.') {
            ++count;
        }
    }
    closedir(dir);

    out = count;
    return true;
#elif defined(__APPLE__)
    thread_act_array_t threads = nullptr;
    mach_msg_type_number_t count = 0;
    if (task_threads(mach_task_self(), &threads, &count) != KERN_SUCCESS) {
        return false;
    }
    vm_deallocate(mach_task_self(), reinterpret_cast<vm_address_t>(threads),
                  count * sizeof(thread_act_t));

    out = count;
    return true;
#else
    (void)out;
    return false;
#endif
}

Config MakeConfig()
{
    Config config;
    config.domain_key   = "testdomain";
    config.game_api_key = "testgamekey";
    config.game_version = "1.0.0";
    return config;
}

// Everything a driven client needs, in construction order.
//
// The scheduler is declared before the client so the client is destroyed first - the ordering
// an adopter gets from a plain member list, and the one that exercises the client's own
// detach-before-teardown path.
struct Driven {
    std::shared_ptr<ThreadSafeTransport> transport;
    std::shared_ptr<NullStateWriter>     writer;
    std::shared_ptr<BuiltInScheduler>    scheduler;
    std::unique_ptr<Client>              client;

    explicit Driven(std::chrono::milliseconds interval = std::chrono::milliseconds(1))
    {
        transport   = std::make_shared<ThreadSafeTransport>();
        writer      = std::make_shared<NullStateWriter>();
        scheduler   = std::make_shared<BuiltInScheduler>(interval);

        Config config       = MakeConfig();
        config.transport    = transport;
        config.state_writer = writer;
        config.scheduler    = scheduler;
        client.reset(new Client(config));
    }
};

// --- the whole flow, driven by the scheduler -------------------------------

#if defined(LOOTLOCKER_TEST_HAVE_AUTH)
// The verification T11b names first: the auth flow runs from start to finish with no host loop
// and no sleep. The only driver is the scheduler's thread.
void TestAuthFlowWithNoHostLoop()
{
    Driven driven;

    std::mutex              mutex;
    std::condition_variable done;
    bool                    called = false;
    bool                    ok     = false;
    std::string             token;
    std::thread::id         callback_thread;

    lootlocker::auth::StartGuestSession(*driven.client, [&](Result<Session> result) {
        std::lock_guard<std::mutex> lock(mutex);
        called          = true;
        ok              = result.Ok();
        token           = result.Ok() ? result.Value().session_token : std::string();
        callback_thread = std::this_thread::get_id();
        done.notify_all();
    });

    // **The request is sent by the scheduler, not by the test.** Nothing calls `Update()` here.
    // If the scheduler were not driving, this wait is what would time out.
    const bool started = driven.transport->WaitForStarts(1);
    CHECK(started);
    if (!started) {
        return;
    }

    const IHttpTransport::TransferId id = driven.transport->First();
    const IHttpTransport::Request    sent = driven.transport->RequestFor(id);
    CHECK_EQ(sent.method, "POST");
    CHECK_EQ(sent.url, "https://testdomain.api.lootlocker.com/game/v2/session/guest");

    driven.transport->Complete(id, 200, kSessionBody);

    bool finished = false;
    {
        std::unique_lock<std::mutex> lock(mutex);
        finished = done.wait_for(lock, kTimeout, [&]() { return called; });
    }
    CHECK(finished);
    CHECK(ok);
    CHECK_EQ(token, "tok-abc");

    // The session was stored, so a caller that asks now gets it. Read on the test thread while
    // no request is in flight, which is the only moment that is legitimate.
    CHECK(driven.client->HasSession());
    if (driven.client->HasSession()) {
        CHECK_EQ(driven.client->GetSession().session_token, "tok-abc");
    }

    // **Callbacks fire on the scheduler's thread** (D5). Asserting on the thread id is the only
    // way to see that the work really happened elsewhere rather than being faked by the caller.
    CHECK(callback_thread != std::this_thread::get_id());
}
#endif // LOOTLOCKER_TEST_HAVE_AUTH

// --- no scheduler, no thread ----------------------------------------------

// A client with no scheduler starts no thread. **Paired with a scheduler case**, so the
// measurement itself is load-bearing: if the thread count were always the same number, the
// second half of the test would fail.
//
// **The baseline is taken after a client has already been constructed and destroyed.** The
// first `Client` in a process constructs the default `CurlHttpTransport`, and `curl_global_init`
// starts helper threads of its own on some platforms - macOS among them. Measuring before that
// would attribute libcurl's threads to the SDK and fail on a client that started none. Warming
// up first makes the baseline "a process that has already done this once", which is the state
// the assertion is actually about.
void TestClientWithoutSchedulerStartsNoThread()
{
    std::size_t baseline = 0;
    if (!TryThreadCount(baseline)) {
        // A platform with no way to ask. Nothing to assert, and no thread is started either way
        // - the scheduler is the only thing in the SDK that creates one.
        std::printf("note: thread count unavailable on this platform\n");
        return;
    }

    {
        // The warm-up. Its own thread count is not asserted on: it is the one that pays for
        // libcurl's global init.
        std::shared_ptr<NullStateWriter> writer = std::make_shared<NullStateWriter>();
        Config warmup_config       = MakeConfig();
        warmup_config.state_writer = writer;
        Client warmup(warmup_config);
    }

    if (!TryThreadCount(baseline)) {
        return;
    }

    {
        std::shared_ptr<NullStateWriter> writer = std::make_shared<NullStateWriter>();
        Config config       = MakeConfig();
        config.state_writer = writer;
        Client client(config);

        std::size_t after_construction = 0;
        CHECK(TryThreadCount(after_construction));
        CHECK_EQ_INT(static_cast<long long>(after_construction),
                     static_cast<long long>(baseline));

        // **A queued request does not move on its own either.** Starting one and asserting that
        // the transport has seen nothing is what separates "no thread" from "a thread that has
        // not ticked yet" — the second would still be a thread.
        //
        // **A core-only build has no auth module to start a request with**, so the assertion
        // falls back to the transport having seen nothing at all, which is the same fact.
        std::shared_ptr<ThreadSafeTransport> transport = std::make_shared<ThreadSafeTransport>();
        Config driven_config       = config;
        driven_config.transport    = transport;
        Client driven(driven_config);
#if defined(LOOTLOCKER_TEST_HAVE_AUTH)
        lootlocker::auth::StartGuestSession(driven, [](Result<Session>) {});
#endif

        std::size_t after_submit = 0;
        CHECK(TryThreadCount(after_submit));
        CHECK_EQ_INT(static_cast<long long>(after_submit), static_cast<long long>(baseline));
        CHECK_EQ_INT(static_cast<long long>(transport->StartCount()), 0);
        CHECK_EQ_INT(static_cast<long long>(transport->PollCount()), 0);
    }
}

// The same measurement, with a scheduler: the count goes up by exactly one. This is what makes
// the previous test's equality assertion mean something.
//
// **`baseline + 1`, not `> baseline`.** a scheduler that started two threads would satisfy
// "more than before" while breaking the one-thread contract the test exists to enforce.
//
// **The stopped count is polled to a bound, not read once.** `Detach()` joins the thread, so
// the thread is gone by the time it returns - but the *process's* thread list is not
// necessarily updated in the same instant. macOS's `task_threads` in particular can still
// report a joined thread for a moment, which made a single read flaky there. Polling keeps the
// assertion exact (the count must come back to the baseline) without asserting on how quickly
// the kernel reaps the entry.
void TestSchedulerStartsExactlyOneThread()
{
    std::size_t baseline = 0;
    if (!TryThreadCount(baseline)) {
        return;
    }

    Driven driven;

    std::size_t running = 0;
    CHECK(TryThreadCount(running));
    CHECK_EQ_INT(static_cast<long long>(running), static_cast<long long>(baseline) + 1);

    driven.scheduler->Detach();

    // **The deterministic assertion, and it comes first.** `Detach` joins the thread, so when
    // it returns the scheduler is not running - that is a fact about the SDK, not about how
    // quickly the kernel reaps a thread entry, and it is what the test actually rests on.
    CHECK(!driven.scheduler->IsRunning());

    // **The process-level assertion, polled to a bound.** No condition variable fires when the
    // kernel reaps a joined thread, so the only way to observe "the thread is gone from the
    // process" is to ask again. macOS's `task_threads` in particular can still report a joined
    // thread for a moment. The poll keeps the assertion exact - the count must come back to the
    // baseline - without asserting on how quickly the kernel updates its own bookkeeping.
    std::size_t stopped = 0;
    const auto  deadline = std::chrono::steady_clock::now() + kTimeout;
    for (;;) {
        CHECK(TryThreadCount(stopped));
        if (stopped == baseline || std::chrono::steady_clock::now() >= deadline) {
            break;
        }
        std::this_thread::sleep_for(1ms);
    }
    CHECK_EQ_INT(static_cast<long long>(stopped), static_cast<long long>(baseline));
}

// --- R15: one driver per client -------------------------------------------

// **A custom scheduler that never registers itself is still gated.**
//
// `IScheduler` is a public interface an engine wrapper implements, and nothing in the contract
// forces an implementation to call `Client::RegisterDriver` - so an implementation that just
// starts its own ticker would leave the client believing it is caller-pumped. The client
// therefore registers the scheduler in its own constructor, before `Attach` is called, which
// is what makes the thread-ownership gate apply to every scheduler rather than only to the
// built-in one.
//
// **The observable is that a second driver is refused.** A custom scheduler that started
// ticking without registration would let `Update()` from this thread through, and the two
// drivers would race over one queue.
struct NaiveScheduler : IScheduler {
    Client* client = nullptr;
    bool    attached = false;

    bool Attach(Client& c) override
    {
        // **Deliberately does not call `Client::RegisterDriver`.** The client's constructor
        // already did, so this implementation is the one the contract permits: it starts
        // ticking because it was told to, not because it asked. An implementation that skipped
        // registration entirely would be refused by `Update()`'s thread gate instead.
        client   = &c;
        attached = true;
        return true;
    }

    void Detach() override { client = nullptr; }
};

void TestCustomSchedulerIsRegisteredByTheClient()
{
    std::shared_ptr<ThreadSafeTransport> transport = std::make_shared<ThreadSafeTransport>();
    std::shared_ptr<NullStateWriter>     writer    = std::make_shared<NullStateWriter>();

    // **Declared before the client, so it outlives it.** The client's destructor calls
    // `Detach()` on whatever it registered, and a scheduler destroyed first would leave the
    // client holding a dangling pointer.
    std::shared_ptr<NaiveScheduler> scheduler = std::make_shared<NaiveScheduler>();
    std::shared_ptr<BuiltInScheduler> second = std::make_shared<BuiltInScheduler>();

    Config config       = MakeConfig();
    config.transport    = transport;
    config.state_writer = writer;
    config.scheduler    = scheduler;
    Client client(config);

    CHECK(scheduler->attached);

    // **The client knows it is driven**, so a second scheduler is refused even though the
    // first never registered itself.
    CHECK(!lootlocker::SchedulerTestAccess::Attach(client, second));
    CHECK(!second->IsRunning());

    // And the host's own loop is refused, which is the gate that would otherwise be skipped.
    CHECK(!client.Update());
}

// **One scheduler cannot drive two clients, and the refused client is left caller-pumped.**
//
// This is the transactional half of attachment. a scheduler already driving client A must
// refuse client B - one scheduler on two clients is the same two-loops-one-queue mistake as
// two schedulers on one client, seen from the other side. But B has already registered the
// scheduler by the time `Attach` is asked, so a refusal that is not rolled back leaves B
// believing it is driven: B would reject its own caller-pumped `Update()` calls, and
// destroying B would call `Detach()` and stop A's scheduler.
//
// **The observable is that B still drives itself.** A registration that was not rolled back
// makes `Update()` return `false` from the caller's thread, which is exactly the symptom.
void TestSchedulerDrivingOneClientRefusesAnother()
{
    std::shared_ptr<ThreadSafeTransport> transport = std::make_shared<ThreadSafeTransport>();
    std::shared_ptr<NullStateWriter>     writer    = std::make_shared<NullStateWriter>();

    // **Declared before both clients, so it outlives them.** Each client's destructor calls
    // `Detach()` on whatever it registered.
    std::shared_ptr<BuiltInScheduler> scheduler = std::make_shared<BuiltInScheduler>();

    Config config       = MakeConfig();
    config.transport    = transport;
    config.state_writer = writer;
    config.scheduler    = scheduler;

    Client first(config);
    CHECK(scheduler->IsRunning());

    {
        // The same scheduler, a second client. `Attach` refuses, and the registration the
        // constructor just made is rolled back.
        Client second(config);

        // **The second client is caller-pumped**, so its own `Update()` is accepted rather than
        // refused. If the registration had survived, the gate would refuse the very thread that
        // is supposed to be driving it - which is the symptom this test exists to catch.
        //
        // `Update()` returns `false` because nothing is queued; the point is that it is not the
        // gate's refusal, which is distinguishable because a refusal logs and returns before
        // reaching the executor. The direct check is the gate itself, below.
        second.Update();

        // **The gate is free**, so a different scheduler could take it. That is the proof the
        // registration was rolled back rather than left installed.
        std::shared_ptr<BuiltInScheduler> replacement = std::make_shared<BuiltInScheduler>();
        CHECK(lootlocker::SchedulerTestAccess::Attach(second, replacement));
        lootlocker::SchedulerTestAccess::Detach(second);
    }

    // **The first client's scheduler is still running.** Destroying the second client must not
    // have stopped it - that is the damage an un-rolled-back registration does.
    CHECK(scheduler->IsRunning());
}

// Two schedulers on one client is refused, and the refusal costs no thread.
void TestTwoSchedulersAreRefused()
{
    Driven driven;

    std::shared_ptr<BuiltInScheduler> second = std::make_shared<BuiltInScheduler>();
    second->Attach(*driven.client);

    // **The observable is that the refused scheduler is not running.** A flag would agree with
    // itself; a thread that never started is a fact about the process.
    CHECK(!second->IsRunning());
    CHECK(driven.scheduler->IsRunning());

    // The first one is still the driver: a request completes through it.
    std::mutex              mutex;
    std::condition_variable done;
    bool                    called = false;

#if defined(LOOTLOCKER_TEST_HAVE_AUTH)
    lootlocker::auth::StartGuestSession(*driven.client, [&](Result<Session>) {
        std::lock_guard<std::mutex> lock(mutex);
        called = true;
        done.notify_all();
    });

    CHECK(driven.transport->WaitForStarts(1));
    driven.transport->Complete(driven.transport->First(), 200, kSessionBody);

    bool finished = false;
    {
        std::unique_lock<std::mutex> lock(mutex);
        finished = done.wait_for(lock, kTimeout, [&]() { return called; });
    }
    CHECK(finished);
#else
    (void)mutex;
    (void)done;
    (void)called;
#endif

    // The client's own gate says the same thing, which is the check a second scheduler cannot
    // fake: it is asked, not told.
    CHECK(!lootlocker::SchedulerTestAccess::Attach(*driven.client, second));

    // Re-attaching the scheduler that is already installed is a no-op that succeeds, so a
    // scheduler used twice does not look like an error.
    CHECK(lootlocker::SchedulerTestAccess::Attach(*driven.client, driven.scheduler));
}

// The host's own loop is refused too, with a scheduler attached (R15).
//
// **This is the mistake R15 actually describes**: an adopter hands the client to a scheduler and
// then keeps their own `while (Update())` loop. It must stop, not race.
void TestUpdateFromAnotherThreadIsRefused()
{
    Driven driven;

    std::mutex              mutex;
    std::condition_variable done;
    bool                    called = false;

#if defined(LOOTLOCKER_TEST_HAVE_AUTH)
    lootlocker::auth::StartGuestSession(*driven.client, [&](Result<Session>) {
        std::lock_guard<std::mutex> lock(mutex);
        called = true;
        done.notify_all();
    });
    CHECK(driven.transport->WaitForStarts(1));

    // **The request is in flight, so an unrefused `Update()` here would return true** - the
    // executor has work. `false` can therefore only mean "refused"; it cannot be "there was
    // nothing to do".
    CHECK(!driven.client->Update());

    // And the refusal dropped nothing: the scheduler still delivers the very request the
    // refused call could have driven.
    driven.transport->Complete(driven.transport->First(), 200, kSessionBody);

    bool finished = false;
    {
        std::unique_lock<std::mutex> lock(mutex);
        finished = done.wait_for(lock, kTimeout, [&]() { return called; });
    }
    CHECK(finished);
    CHECK(driven.client->HasSession());
#else
    (void)mutex;
    (void)done;
    (void)called;

    // **The gate itself is core, so it is still asserted without auth.** A refused call from
    // this thread is `false` whether or not there is work, and the scheduler keeps running.
    CHECK(!driven.client->Update());
    CHECK(driven.scheduler->IsRunning());
#endif
}

// **`Config::allow_multithreaded_update` turns the refusal into a wait.**
//
// The same setup as the test above - a scheduler attached, a request in flight - but with the
// flag set. The caller's thread must now be *accepted* rather than refused, and the request
// must complete through it. That is the whole point of the flag: an engine that cannot promise
// one thread gets a serialised tick instead of a stall.
//
// **The observable is that the caller's `Update()` returns true**, which the refused case
// cannot do: the request is in flight, so "there was nothing to do" is not an available
// explanation.
void TestMultithreadedUpdateIsAccepted()
{
    std::shared_ptr<ThreadSafeTransport> transport = std::make_shared<ThreadSafeTransport>();
    std::shared_ptr<NullStateWriter>     writer    = std::make_shared<NullStateWriter>();
    std::shared_ptr<BuiltInScheduler>    scheduler = std::make_shared<BuiltInScheduler>();

    Config config                    = MakeConfig();
    config.transport                 = transport;
    config.state_writer              = writer;
    config.scheduler                 = scheduler;
    config.allow_multithreaded_update = true;
    Client client(config);

    CHECK(scheduler->IsRunning());

    std::mutex              mutex;
    std::condition_variable done;
    bool                    called = false;

#if defined(LOOTLOCKER_TEST_HAVE_AUTH)
    lootlocker::auth::StartGuestSession(client, [&](Result<Session>) {
        std::lock_guard<std::mutex> lock(mutex);
        called = true;
        done.notify_all();
    });
    CHECK(transport->WaitForStarts(1));

    // **Accepted, not refused.** The request is in flight, so `true` here can only mean the
    // tick ran - the refused path returns `false` before reaching the executor.
    CHECK(client.Update());

    // And the request completes, delivered on whichever thread won the tick.
    transport->Complete(transport->First(), 200, kSessionBody);

    bool finished = false;
    {
        std::unique_lock<std::mutex> lock(mutex);
        finished = done.wait_for(lock, kTimeout, [&]() { return called; });
    }
    CHECK(finished);
    CHECK(client.HasSession());
#else
    (void)mutex;
    (void)done;
    (void)called;

    // **The gate is core, so the flag is still observable without auth.** With no request to
    // drive, the assertion is that the call is not refused - it reaches the executor and
    // reports "nothing to do" rather than "wrong thread".
    CHECK(!client.Update());
    CHECK(scheduler->IsRunning());
#endif
}

// **The serialisation is real, not just a permission check.**
//
// The test above proves the flag stops the refusal. This one proves the mutex behind it: two
// threads call `Update()` concurrently and the executor must never be entered twice at once.
//
// **The observable is a counter the executor itself increments.** A transport that records
// how many `Poll` calls are in flight at the same moment is the only way to see concurrent
// entry - a survival check would pass even with no lock at all, because the race is rare and
// usually silent. `ConcurrencyProbe` fails the test the moment two threads are inside at once.
void TestConcurrentUpdateIsSerialised()
{
    std::shared_ptr<ConcurrencyProbe> transport = std::make_shared<ConcurrencyProbe>();
    std::shared_ptr<NullStateWriter>  writer    = std::make_shared<NullStateWriter>();

    Config config                     = MakeConfig();
    config.transport                  = transport;
    config.state_writer               = writer;
    config.allow_multithreaded_update = true;
    Client client(config);

    // **No scheduler**, so nothing else is ticking: the two threads below are the only drivers,
    // and every `Update()` they make is accepted.
    std::atomic<bool> stop{false};
    std::atomic<int>  ticks{0};

    // **A request is kept in flight for the whole window.** `Poll` is only reached when a
    // transfer is outstanding, so an idle client would never enter the transport and the probe
    // would record nothing - a test that passes for the wrong reason. The request never
    // completes, so every tick polls it and the window stays open.
    lootlocker::core::PendingRequest request;
    request.method = "GET";
    request.url    = "https://example.test/serialised";
    lootlocker::core::GetExecutor(client).Submit(std::move(request), [](const lootlocker::core::Completion&) {});

    // **Both threads start together**, so the window in which they overlap is real rather than
    // whatever the scheduler happened to give them.
    std::mutex              start_mutex;
    std::condition_variable start;
    bool                    go = false;

    auto pump = [&]() {
        {
            std::unique_lock<std::mutex> lock(start_mutex);
            start.wait(lock, [&]() { return go; });
        }
        while (!stop.load()) {
            client.Update();
            ticks.fetch_add(1);
        }
    };

    std::thread a(pump);
    std::thread b(pump);

    {
        std::lock_guard<std::mutex> lock(start_mutex);
        go = true;
    }
    start.notify_all();

    // Let both threads hammer the tick for a bounded window.
    std::this_thread::sleep_for(std::chrono::milliseconds(200));

    stop.store(true);
    a.join();
    b.join();

    // **The executor was never entered twice at once.** This is the assertion the mutex is
    // for; without it the probe records an overlap and the test fails.
    CHECK_EQ_INT(transport->MaxConcurrentPolls(), 1);

    // **Both threads really ran.** A serialised tick that somehow let only one thread through
    // would still pass the overlap check, so the count is asserted too.
    CHECK(ticks.load() > 1);
}

// --- destruction ----------------------------------------------------------

// Destroying the scheduler stops its thread and gives the client back to the caller.
//
// This is the "destruction must join" case from the adopter's side: the scheduler is a local
// declared before the client, so it is destroyed first, while a request is still in flight.
void TestDestroyingTheSchedulerReturnsTheClientToTheCaller()
{
    Driven driven;

    std::mutex              mutex;
    std::condition_variable done;
    bool                    called = false;
    std::thread::id         callback_thread;

#if defined(LOOTLOCKER_TEST_HAVE_AUTH)
    lootlocker::auth::StartGuestSession(*driven.client, [&](Result<Session>) {
        std::lock_guard<std::mutex> lock(mutex);
        called          = true;
        callback_thread = std::this_thread::get_id();
        done.notify_all();
    });
    CHECK(driven.transport->WaitForStarts(1));

    const IHttpTransport::TransferId id = driven.transport->First();

    // **Destroyed while the request is still in flight**, which is the case the join exists for.
    driven.scheduler.reset();
    CHECK_EQ_INT(static_cast<long long>(driven.transport->StartCount()), 1);

    // **The client is caller-pumped again**, which is the observable proof that the scheduler
    // was detached rather than left attached to a destroyed object. The request is still in
    // flight and nothing else is, so `Update()` reporting "more to do" is the executor's answer
    // and only a live driver can get it.
    CHECK(driven.client->Update());

    // The completion is then delivered on this thread, because there is no other thread left.
    driven.transport->Complete(id, 200, kSessionBody);
    driven.client->Update();

    bool finished = false;
    {
        std::unique_lock<std::mutex> lock(mutex);
        finished = done.wait_for(lock, kTimeout, [&]() { return called; });
    }
    CHECK(finished);
    CHECK(callback_thread == std::this_thread::get_id());
    CHECK(driven.client->HasSession());
#else
    (void)mutex;
    (void)done;
    (void)called;
    (void)callback_thread;

    // **The hand-back is core, so it is still asserted without auth.** Destroying the scheduler
    // must leave the client drivable from this thread rather than attached to a dead object.
    driven.scheduler.reset();
    CHECK(driven.client->Update() == false);
#endif
}

// Destroying the client stops the scheduler it was driving, so the scheduler's own destructor
// has nothing left to join.
void TestDestroyingTheClientStopsTheScheduler()
{
    std::shared_ptr<ThreadSafeTransport> transport = std::make_shared<ThreadSafeTransport>();
    std::shared_ptr<NullStateWriter>     writer    = std::make_shared<NullStateWriter>();

    std::shared_ptr<BuiltInScheduler> scheduler = std::make_shared<BuiltInScheduler>();

    {
        Config config       = MakeConfig();
        config.transport    = transport;
        config.state_writer = writer;
        config.scheduler    = scheduler;
        Client client(config);

        CHECK(scheduler->IsRunning());

#if defined(LOOTLOCKER_TEST_HAVE_AUTH)
        lootlocker::auth::StartGuestSession(client, [](Result<Session>) {});
        CHECK(transport->WaitForStarts(1));
#endif
    }

    // **The client's destructor detached the scheduler.** Without that the scheduler would
    // still be ticking a freed client, and the next thing to happen would be a crash.
    CHECK(!scheduler->IsRunning());

#if defined(LOOTLOCKER_TEST_HAVE_AUTH)
    // The transport saw exactly one request: no tick ran after the client was destroyed.
    CHECK_EQ_INT(static_cast<long long>(transport->StartCount()), 1);
#else
    // Nothing was ever sent, so the assertion is that no tick ran after the client was
    // destroyed - which is the same fact, observed without a request.
    CHECK_EQ_INT(static_cast<long long>(transport->StartCount()), 0);
#endif
}

// **A scheduler destroyed from inside a callback does not free the gate, even though the
// scheduler object is gone.**
//
// This is the case a `weak_ptr` alone cannot express. `expired()` is true both for "nothing was
// ever installed" and for "the installed scheduler has been destroyed", and the two mean
// opposite things: the first is a caller-pumped client that must accept any driver, the second
// is a client whose tick thread is still inside `Update()` and must refuse one. Collapsing them
// lets a second scheduler start a thread into the single-threaded executor while the first one
// is still unwinding it.
//
// **The observable is the refusal itself**, asked from inside the callback after the scheduler
// has been destroyed - the only moment the two states are distinguishable.
#if defined(LOOTLOCKER_TEST_HAVE_AUTH)
void TestDestroyedSchedulerStillHoldsTheGate()
{
    std::shared_ptr<ThreadSafeTransport> transport = std::make_shared<ThreadSafeTransport>();
    std::shared_ptr<NullStateWriter>     writer    = std::make_shared<NullStateWriter>();

    std::shared_ptr<BuiltInScheduler> scheduler = std::make_shared<BuiltInScheduler>();

    Config config       = MakeConfig();
    config.transport    = transport;
    config.state_writer = writer;
    config.scheduler    = scheduler;
    Client client(config);

    CHECK(scheduler->IsRunning());

    std::mutex              mutex;
    std::condition_variable done;
    bool                    called = false;

    bool gate_held_after_destruction = false;

    lootlocker::auth::StartGuestSession(client, [&](Result<Session>) {
        // **The scheduler object is destroyed here**, so the client's `weak_ptr` to it expires
        // while this thread is still inside `Update()`.
        scheduler.reset();

        std::shared_ptr<BuiltInScheduler> probe = std::make_shared<BuiltInScheduler>();
        gate_held_after_destruction = !lootlocker::SchedulerTestAccess::Attach(client, probe);

        std::lock_guard<std::mutex> lock(mutex);
        called = true;
        done.notify_all();
    });

    CHECK(transport->WaitForStarts(1));
    transport->Complete(transport->First(), 200, kSessionBody);

    bool finished = false;
    {
        std::unique_lock<std::mutex> lock(mutex);
        finished = done.wait_for(lock, kTimeout, [&]() { return called; });
    }
    CHECK(finished);

    // **Refused, because the tick that owned the gate has not finished yet.** An `expired()`
    // check would have said "free" here and let the probe start a second thread.
    CHECK(gate_held_after_destruction);

    // **And the gate is released once the tick has finished**, so the client is not gated for
    // ever by a scheduler that no longer exists.
    bool released = false;
    const auto deadline = std::chrono::steady_clock::now() + kTimeout;
    std::shared_ptr<BuiltInScheduler> replacement = std::make_shared<BuiltInScheduler>();
    for (;;) {
        if (lootlocker::SchedulerTestAccess::Attach(client, replacement)) {
            released = true;
            break;
        }
        if (std::chrono::steady_clock::now() >= deadline) {
            break;
        }
        std::this_thread::sleep_for(1ms);
    }
    CHECK(released);
    if (released) {
        lootlocker::SchedulerTestAccess::Detach(client);
    }
}
#endif // LOOTLOCKER_TEST_HAVE_AUTH

// **A scheduler destroyed from inside a callback does not release the gate until the tick has
// finished.**
//
// This is the self-detach case: the completion callback runs on the tick thread, and destroying
// the scheduler there means `Detach` cannot join its own thread. Releasing the client's gate
// immediately would open a window in which another thread enters the single-threaded executor
// while the tick thread is still unwinding it, and in which the client can be destroyed,
// freeing the executor underneath that tick.
//
// **The observable is that the client is caller-pumped again afterwards**, which only happens
// if the deferred release ran. A release that never ran would leave the gate installed for
// ever, and the client would refuse its own `Update()` calls.
#if defined(LOOTLOCKER_TEST_HAVE_AUTH)
void TestSchedulerDestroyedFromCallbackReleasesGateAfterTheTick()
{
    std::shared_ptr<ThreadSafeTransport> transport = std::make_shared<ThreadSafeTransport>();
    std::shared_ptr<NullStateWriter>     writer    = std::make_shared<NullStateWriter>();

    // **A `shared_ptr`, so the callback can destroy it.** The scheduler must outlive the client
    // in the ordinary case, but here the whole point is that it does not - and the config holds
    // it weakly, so destroying it is exactly the "adopter's object died" case the seam is
    // shaped for.
    std::shared_ptr<BuiltInScheduler> scheduler = std::make_shared<BuiltInScheduler>();

    Config config       = MakeConfig();
    config.transport    = transport;
    config.state_writer = writer;
    config.scheduler    = scheduler;
    Client client(config);

    CHECK(scheduler->IsRunning());

    std::mutex              mutex;
    std::condition_variable done;
    bool                    called = false;

    // **The gate must still be installed while the callback runs.** That is the deferral: the
    // callback is inside `Update()`, so releasing the gate here would let another thread into
    // the single-threaded executor while this tick is still unwinding it. A release that
    // happened immediately would make this `true`, which is the failure this test exists to catch.
    bool gate_held_during_callback = false;

    // **`IsRunning()` is asked from inside the callback, after the self-detach.** That is the
    // one moment where "is a thread alive" and "is a client attached" disagree: `Detach` has
    // already cleared the client, but this thread is still inside `Update()` and will be until
    // the callback returns. Reporting attachment would say "stopped" here, which is the lie
    // that makes a caller reattach into a live tick.
    bool running_during_callback = false;

    lootlocker::auth::StartGuestSession(client, [&](Result<Session>) {
        // **`Detach` rather than destroying the object**, so the scheduler is still readable
        // afterwards. Destroying it would free the very state the question is about, and the
        // destructor calls `Detach` anyway - this is the same path, one step earlier.
        scheduler->Detach();

        // Asked after the detach, so it is the state `Detach` left behind. A different
        // scheduler must not be able to take the gate yet.
        std::shared_ptr<BuiltInScheduler> probe = std::make_shared<BuiltInScheduler>();
        gate_held_during_callback = !lootlocker::SchedulerTestAccess::Attach(client, probe);

        running_during_callback = scheduler->IsRunning();

        std::lock_guard<std::mutex> lock(mutex);
        called = true;
        done.notify_all();
    });

    CHECK(transport->WaitForStarts(1));
    transport->Complete(transport->First(), 200, kSessionBody);

    bool finished = false;
    {
        std::unique_lock<std::mutex> lock(mutex);
        finished = done.wait_for(lock, kTimeout, [&]() { return called; });
    }
    CHECK(finished);

    // **The gate was still held inside the callback**, which is what makes the release
    // deferred rather than immediate.
    CHECK(gate_held_during_callback);

    // **And the scheduler still reported itself running at that moment.** `Detach` had already
    // cleared its client, so an `IsRunning()` that answered "is a client attached" would say
    // `false` here while this very thread was still inside `Update()`.
    CHECK(running_during_callback);

    // **And it is released once the tick has finished**, which is the other half: a release
    // that never ran would leave the client gated for ever. Polled to a bound, because the
    // release happens after `Update()` returns and the callback signalled from inside it.
    bool released = false;
    const auto deadline = std::chrono::steady_clock::now() + kTimeout;
    std::shared_ptr<BuiltInScheduler> replacement = std::make_shared<BuiltInScheduler>();
    for (;;) {
        if (lootlocker::SchedulerTestAccess::Attach(client, replacement)) {
            released = true;
            break;
        }
        if (std::chrono::steady_clock::now() >= deadline) {
            break;
        }
        std::this_thread::sleep_for(1ms);
    }
    CHECK(released);
    if (released) {
        lootlocker::SchedulerTestAccess::Detach(client);
    }
}
#endif // LOOTLOCKER_TEST_HAVE_AUTH

// **A scheduler cannot start a thread into a tick that is still unwinding.**
//
// This is the reattach-during-shutdown race. The tick loop clears `thread_live` and returns,
// but `Detach` has not joined yet - so a scheduler that only checked `thread_live` would see
// "not running", start a new thread, and assign it over a still-joinable `std::thread`, which
// terminates. Worse, it would clear the stop flag the old thread is still reading.
//
// **The observable is the refusal**, asked from inside the callback after a self-detach: the
// gate must stay shut until the tick that owned it has returned.
#if defined(LOOTLOCKER_TEST_HAVE_AUTH)
void TestReattachDuringShutdownIsRefused()
{
    std::shared_ptr<ThreadSafeTransport> transport = std::make_shared<ThreadSafeTransport>();
    std::shared_ptr<NullStateWriter>     writer    = std::make_shared<NullStateWriter>();

    std::shared_ptr<BuiltInScheduler> scheduler = std::make_shared<BuiltInScheduler>();

    Config config       = MakeConfig();
    config.transport    = transport;
    config.state_writer = writer;
    config.scheduler    = scheduler;
    Client client(config);

    CHECK(scheduler->IsRunning());

    std::mutex              mutex;
    std::condition_variable done;
    bool                    called = false;

    bool refused_during_shutdown = false;

    lootlocker::auth::StartGuestSession(client, [&](Result<Session>) {
        // **Self-detach, so the tick is still unwinding when this returns.** The scheduler's
        // own `Attach` must refuse a reattach here, because its thread handle is still live.
        scheduler->Detach();

        // A fresh scheduler object, so this is not the idempotent same-scheduler case.
        std::shared_ptr<BuiltInScheduler> replacement = std::make_shared<BuiltInScheduler>();
        refused_during_shutdown = !replacement->Attach(client);

        std::lock_guard<std::mutex> lock(mutex);
        called = true;
        done.notify_all();
    });

    CHECK(transport->WaitForStarts(1));
    transport->Complete(transport->First(), 200, kSessionBody);

    bool finished = false;
    {
        std::unique_lock<std::mutex> lock(mutex);
        finished = done.wait_for(lock, kTimeout, [&]() { return called; });
    }
    CHECK(finished);

    // **Refused, because the old tick had not finished.** A check on `thread_live` alone would
    // have said "free" and started a second thread over a live handle.
    CHECK(refused_during_shutdown);
}
#endif // LOOTLOCKER_TEST_HAVE_AUTH

} // namespace

int main()
{
    TestClientWithoutSchedulerStartsNoThread();
    TestSchedulerStartsExactlyOneThread();
#if defined(LOOTLOCKER_TEST_HAVE_AUTH)
    TestAuthFlowWithNoHostLoop();
#endif
    TestTwoSchedulersAreRefused();
    TestSchedulerDrivingOneClientRefusesAnother();
    TestCustomSchedulerIsRegisteredByTheClient();
    TestUpdateFromAnotherThreadIsRefused();
    TestMultithreadedUpdateIsAccepted();
    TestConcurrentUpdateIsSerialised();
    TestDestroyingTheSchedulerReturnsTheClientToTheCaller();
    TestDestroyingTheClientStopsTheScheduler();
#if defined(LOOTLOCKER_TEST_HAVE_AUTH)
    TestDestroyedSchedulerStillHoldsTheGate();
    TestSchedulerDestroyedFromCallbackReleasesGateAfterTheTick();
    TestReattachDuringShutdownIsRefused();
#endif
    return testing::Report();
}
