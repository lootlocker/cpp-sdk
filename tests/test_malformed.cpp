// Malformed-response handling (T9b, D23).
//
// D23 exists because Cloudflare, captive portals and misconfigured proxies answer perfectly
// good requests with something that is not the API's JSON. The failure mode it was written
// to prevent is a decoder that returns an empty struct on garbage, so the game shows an
// empty leaderboard instead of an error.
//
// One test per failure shape D23 names. Each one asserts on two things and only two things:
//
//   1. **The wire.** The request the `FakeHttpTransport` actually received, so a test cannot
//      pass because the request was never sent.
//   2. **The `Result` the caller gets.** Not a helper's opinion of it - a helper that
//      classifies a result agrees with itself, including when it is wrong.
//
// Every failure case also asserts `RawBody()`, because a malformed response that loses the
// body is undiagnosable: the adopter cannot see the Cloudflare page for themselves (D7).
//
// The definitions live here rather than being borrowed from a module, because this file
// links `core` only - it has to build under `-DLOOTLOCKER_MODULE_ONLY=core`, where there is
// no `LootLocker::auth` or `LootLocker::broadcasts` to link.

#include <lootlocker/client.h>
#include <lootlocker/config.h>
#include <lootlocker/fake_http_transport.h>
#include <lootlocker/json_value.h>
#include <lootlocker/result.h>
#include <lootlocker/session.h>

#include "definition.h"
#include "query_parameters.h"

#include "test_harness.h"

#include <cstddef>
#include <memory>
#include <string>
#include <utility>

namespace lootlocker {

// The response of an endpoint that may legitimately answer with nothing.
//
// The real one is the white-label sign-up, where a 204 means "the account already exists"
// rather than an error - but that definition lives in the `auth` module, and this file must
// build without it. The shape is what matters: a response with no required fields, and a
// definition that says so with `kAllowEmptyResponse`.
struct AckResponse {
    bool acknowledged = false;
};

// Still strict about a body that *is* present: a 200 carrying an array is a contract change
// even for an endpoint that tolerates a 204.
Result<Empty> from_json(const JsonValue& j, AckResponse& out)
{
    if (j.GetKind() != JsonValue::Kind::Object) {
        Error e;
        e.code    = ErrorCode::MalformedResponse;
        e.message = "the ack response is not an object";
        return Result<Empty>::Fail(std::move(e));
    }
    out.acknowledged = true;
    return Result<Empty>::Ok(Empty());
}

namespace core {

// An endpoint whose 200 always carries a body: a session start. `kAllowEmptyResponse` is
// false, so an empty body is a contract violation rather than an empty success.
//
// The response type is the real `Session`, and its real decoder, because that is the decoder
// an adopter's first request goes through - a stand-in decoder here would prove that a
// stand-in rejects HTML.
struct SessionDef {
    static constexpr const char* kMethod = "POST";
    static constexpr const char* kPath   = "/game/v2/session/guest";

    // An authentication request is not an authenticated request.
    static constexpr bool kRequiresSession = false;

    static constexpr bool kAllowEmptyResponse = false;

    struct Request {};
    using Response = Session;

    static void ConstructQueryParameters(const Request&, QueryParameters&) {}
    static void ConstructHeaders(const Request&, HeaderMap&) {}
};

// An endpoint that may answer with nothing: the 204 case D23 calls out as legitimate.
struct AckDef {
    static constexpr const char* kMethod = "POST";
    static constexpr const char* kPath   = "/game/v1/ack";

    static constexpr bool kRequiresSession = false;

    static constexpr bool kAllowEmptyResponse = true;

    struct Request {};
    using Response = AckResponse;

    static void ConstructQueryParameters(const Request&, QueryParameters&) {}
    static void ConstructHeaders(const Request&, HeaderMap&) {}
};

} // namespace core
} // namespace lootlocker

namespace {

using lootlocker::AckResponse;
using lootlocker::Client;
using lootlocker::Config;
using lootlocker::Empty;
using lootlocker::ErrorCode;
using lootlocker::FakeHttpTransport;
using lootlocker::IHttpTransport;
using lootlocker::QueueConfig;
using lootlocker::Result;
using lootlocker::Session;
using lootlocker::core::AckDef;
using lootlocker::core::SessionDef;

// A client wired to a fake transport the test keeps alive.
//
// The queue policy is a parameter because the 5xx case has to narrow it: the default five
// retries with real back-off would sleep for over a second and prove nothing the first
// retry does not.
struct Fixture {
    std::shared_ptr<FakeHttpTransport> transport;
    std::unique_ptr<Client>            client;

    explicit Fixture(const QueueConfig& queue = QueueConfig())
    {
        transport = std::make_shared<FakeHttpTransport>();

        Config config;
        config.domain_key   = "testdomain";
        config.game_api_key = "testgamekey";
        config.game_version = "1.0.0";
        config.transport    = transport;
        config.queue        = queue;

        client.reset(new Client(config));
    }

    // The request the transport was asked to start, by position in the order it was asked.
    const IHttpTransport::Request* Sent(std::size_t index = 0) const
    {
        const auto order = transport->Order();
        if (index >= order.size()) {
            return nullptr;
        }
        return transport->FindRequest(order[index]);
    }
};

// --- HTML with a 200 -------------------------------------------------------

// A captive portal or a misconfigured proxy answers a perfectly good request with a page.
// The status says 200, so nothing upstream flags it; the body is the only evidence, and it
// is not JSON.
void TestHtmlWithOkStatus()
{
    Fixture f;

    bool        called  = false;
    bool        ok      = true;
    ErrorCode   code    = ErrorCode::None;
    int         status  = 0;
    std::string message;
    std::string raw;

    const std::string page =
        "<!DOCTYPE html>\n"
        "<html><head><title>Sign in to the network</title></head>\n"
        "<body><h1>Authentication required</h1></body></html>\n";

    lootlocker::core::Send<SessionDef>(
        *f.client, SessionDef::Request(), [&](Result<Session> result) {
            called = true;
            ok     = result.Ok();
            if (!result.Ok()) {
                code    = result.Error().code;
                status  = result.Error().status_code;
                message = result.Error().message;
            }
            raw = result.RawBody();
        });

    f.client->Update();

    // The request reached the wire, so the failure below is about the response and not about
    // a request that was never sent.
    CHECK_EQ_INT(static_cast<long long>(f.transport->StartCount()), 1);
    const IHttpTransport::Request* sent = f.Sent();
    CHECK(sent != nullptr);
    if (sent == nullptr) {
        return;
    }
    CHECK_EQ(sent->method, "POST");
    CHECK_EQ(sent->url, "https://testdomain.api.lootlocker.com/game/v2/session/guest");

    f.transport->Complete(f.transport->Order().front(), 200, page);
    f.client->Update();

    CHECK(called);
    CHECK(!ok);
    CHECK(code == ErrorCode::MalformedResponse);

    // **The status is kept.** It is what tells the caller the request was answered: a
    // `Transport` failure and a 200 full of HTML are different problems with different
    // fixes, and collapsing them would send the adopter looking at their network.
    CHECK_EQ_INT(status, 200);

    // A message, so a log line says something. The body is the detail; this is the summary.
    CHECK(!message.empty());

    // **The page survives.** This is the point of carrying the body on a failure: the
    // adopter can see which portal hijacked them, and support can recognise the page.
    CHECK_EQ(raw, page);
}

// --- HTML with a 5xx -------------------------------------------------------

// The common Cloudflare case: the origin is down and the edge answers with a page. The
// status is the answer here, not the body - so this is `Http`, not `MalformedResponse`, and
// the retry policy decides whether to try again (5xx is retryable, so it does).
void TestHtmlWithServerError()
{
    // One retry, no back-off. What matters is that a 5xx is retried at all and that the
    // final answer is `Http` with the body intact; the default five retries would only add
    // a second of sleeping.
    QueueConfig queue;
    queue.max_retries        = 1;
    queue.initial_backoff_ms = 0;

    Fixture f(queue);

    bool        called = false;
    bool        ok     = true;
    ErrorCode   code   = ErrorCode::None;
    int         status = 0;
    std::string raw;

    const std::string page =
        "<html><head><title>503 Service Temporarily Unavailable</title></head>\n"
        "<body><h1>Service Temporarily Unavailable</h1></body></html>\n";

    lootlocker::core::Send<SessionDef>(
        *f.client, SessionDef::Request(), [&](Result<Session> result) {
            called = true;
            ok     = result.Ok();
            if (!result.Ok()) {
                code   = result.Error().code;
                status = result.Error().status_code;
            }
            raw = result.RawBody();
        });

    f.client->Update();
    CHECK_EQ_INT(static_cast<long long>(f.transport->StartCount()), 1);

    f.transport->Complete(f.transport->Order().front(), 503, page);
    f.client->Update();

    // Retried, because a 5xx is retryable (D25). The retry is a fresh transfer, and nothing
    // has been delivered yet - a caller must not see an intermediate attempt.
    CHECK_EQ_INT(static_cast<long long>(f.transport->StartCount()), 2);
    CHECK(!called);

    f.transport->Complete(f.transport->Order().back(), 503, page);
    f.client->Update();

    CHECK(called);
    CHECK(!ok);

    // `Http`, not `MalformedResponse`: the server answered, and its answer was "I am broken".
    // Reporting a decode error would blame the body for a failure the status already
    // explains.
    CHECK(code == ErrorCode::Http);
    CHECK_EQ_INT(status, 503);

    // The page survives the retry chain, so the caller can see what the edge actually said.
    CHECK_EQ(raw, page);
}

// --- Empty body with a 204 -------------------------------------------------

// A 204 is the one legitimate empty success. Parsing an empty body would report
// `MalformedResponse` for a request that worked.
void TestNoContentIsNotAnError()
{
    Fixture f;

    bool      called = false;
    bool      ok     = false;
    ErrorCode code   = ErrorCode::MalformedResponse;
    std::string raw;

    lootlocker::core::Send<AckDef>(*f.client, AckDef::Request(), [&](Result<AckResponse> result) {
        called = true;
        ok     = result.Ok();
        // Assigned on both paths, so the sentinel above cannot survive a success and make the
        // assertion below vacuous.
        code = result.Ok() ? ErrorCode::None : result.Error().code;
        raw  = result.RawBody();
    });

    f.client->Update();
    CHECK_EQ_INT(static_cast<long long>(f.transport->StartCount()), 1);

    f.transport->Complete(f.transport->Order().front(), 204, "");
    f.client->Update();

    CHECK(called);
    CHECK(ok);
    CHECK(code == ErrorCode::None);

    // Nothing arrived, and nothing is what is carried. The assertion is that the SDK did not
    // invent a body to go with its invented success.
    CHECK_EQ(raw, "");

    // **The control: the same definition, given a body, decodes it.** Without this the test
    // would pass for a definition that accepts anything at all, and the 204 above would
    // prove nothing about the empty path specifically.
    bool      second_ok           = false;
    bool      acknowledged        = false;
    std::string second_raw;

    lootlocker::core::Send<AckDef>(*f.client, AckDef::Request(),
                                   [&](Result<AckResponse> result) {
                                       second_ok = result.Ok();
                                       if (result.Ok()) {
                                           acknowledged = result.Value().acknowledged;
                                       }
                                       second_raw = result.RawBody();
                                   });

    f.client->Update();
    f.transport->Complete(f.transport->Order().back(), 200, R"({"acknowledged":true})");
    f.client->Update();

    CHECK(second_ok);
    CHECK(acknowledged);
    CHECK_EQ(second_raw, R"({"acknowledged":true})");
}

// --- Empty body with a 200 -------------------------------------------------

// A 200 with no body is a contract violation, not a success. The server said "here is your
// answer" and then did not send one.
//
// **The same definition as the 204 test above**, so the only thing that differs between the
// two cases is the status code. That is the whole distinction D23 draws: a 204 is the server
// saying "done, nothing to return", and a 200 is the server saying "here it is" and then
// sending nothing.
void TestEmptyBodyWithOkStatusIsMalformed()
{
    Fixture f;

    bool        called = false;
    bool        ok     = true;
    ErrorCode   code   = ErrorCode::None;
    int         status = 0;
    std::string message;
    std::string raw;

    lootlocker::core::Send<AckDef>(*f.client, AckDef::Request(), [&](Result<AckResponse> result) {
        called = true;
        ok     = result.Ok();
        if (!result.Ok()) {
            code    = result.Error().code;
            status  = result.Error().status_code;
            message = result.Error().message;
        }
        raw = result.RawBody();
    });

    f.client->Update();
    CHECK_EQ_INT(static_cast<long long>(f.transport->StartCount()), 1);

    f.transport->Complete(f.transport->Order().front(), 200, "");
    f.client->Update();

    CHECK(called);
    CHECK(!ok);
    CHECK(code == ErrorCode::MalformedResponse);
    CHECK_EQ_INT(status, 200);
    CHECK(!message.empty());

    // Empty, because that is what arrived. The assertion that matters is the one above: the
    // empty body did not become a defaulted `AckResponse` reported as success.
    CHECK_EQ(raw, "");
}

// --- Truncated JSON --------------------------------------------------------

// A connection dropped mid-body, or a proxy that cut the response short. The bytes are valid
// JSON up to the point they stop, which is exactly why a decoder that trusted a prefix would
// be dangerous.
void TestTruncatedJson()
{
    Fixture f;

    bool        called = false;
    bool        ok     = true;
    ErrorCode   code   = ErrorCode::None;
    std::string raw;

    const std::string truncated =
        R"({"session_token":"tok","player_identifier":"p-1","player_ulid":"01H)";

    lootlocker::core::Send<SessionDef>(
        *f.client, SessionDef::Request(), [&](Result<Session> result) {
            called = true;
            ok     = result.Ok();
            if (!result.Ok()) {
                code = result.Error().code;
            }
            raw = result.RawBody();
        });

    f.client->Update();
    CHECK_EQ_INT(static_cast<long long>(f.transport->StartCount()), 1);

    f.transport->Complete(f.transport->Order().front(), 200, truncated);
    f.client->Update();

    CHECK(called);
    CHECK(!ok);
    CHECK(code == ErrorCode::MalformedResponse);

    // The partial body is preserved exactly, including the unterminated string - that is
    // what lets the adopter see where the response stopped.
    CHECK_EQ(raw, truncated);
}

// --- Valid JSON of the wrong shape -----------------------------------------

// The parser is happy and the endpoint's contract is not. Two shapes, because they fail for
// different reasons and a decoder can get one right and the other wrong:
//
//   - an array where an object is expected: the wrong *kind*;
//   - an object missing required fields: the wrong *content*, which is the silent-default
//     case D23 exists for.
void TestValidJsonOfTheWrongShape()
{
    Fixture f;

    bool        called = false;
    bool        ok     = true;
    ErrorCode   code   = ErrorCode::None;
    std::string raw;

    lootlocker::core::Send<SessionDef>(
        *f.client, SessionDef::Request(), [&](Result<Session> result) {
            called = true;
            ok     = result.Ok();
            if (!result.Ok()) {
                code = result.Error().code;
            }
            raw = result.RawBody();
        });

    f.client->Update();
    CHECK_EQ_INT(static_cast<long long>(f.transport->StartCount()), 1);

    // An array of one perfectly good session. Valid JSON, and the wrong shape for this
    // endpoint.
    const std::string array_body = R"([{"session_token":"tok"}])";
    f.transport->Complete(f.transport->Order().front(), 200, array_body);
    f.client->Update();

    CHECK(called);
    CHECK(!ok);
    CHECK(code == ErrorCode::MalformedResponse);
    CHECK_EQ(raw, array_body);

    // **A partial object must not become a `Session` with empty fields.** This is the exact
    // failure D23 was written for: a decoder that defaulted the missing fields would report
    // success, `HasSession()` would be true, and the game would send an empty token to every
    // endpoint that followed.
    bool        second_called = false;
    bool        second_ok     = true;
    ErrorCode   second_code   = ErrorCode::None;
    std::string second_raw;

    lootlocker::core::Send<SessionDef>(
        *f.client, SessionDef::Request(), [&](Result<Session> result) {
            second_called = true;
            second_ok     = result.Ok();
            if (!result.Ok()) {
                second_code = result.Error().code;
            }
            second_raw = result.RawBody();
        });

    f.client->Update();
    CHECK_EQ_INT(static_cast<long long>(f.transport->StartCount()), 2);

    const std::string partial_body = R"({"session_token":"tok"})";
    f.transport->Complete(f.transport->Order().back(), 200, partial_body);
    f.client->Update();

    CHECK(second_called);
    CHECK(!second_ok);
    CHECK(second_code == ErrorCode::MalformedResponse);
    CHECK_EQ(second_raw, partial_body);
}

// --- A bare non-object -----------------------------------------------------

// `"hello"` and `42` are valid JSON documents, and D4 requires the parser to accept them -
// the API sends bare values in some error bodies. So the rejection has to happen in the
// decoder, and it has to happen for every non-object, not just for arrays.
void TestBareNonObject()
{
    Fixture f;

    bool        called = false;
    bool        ok     = true;
    ErrorCode   code   = ErrorCode::None;
    std::string raw;

    lootlocker::core::Send<SessionDef>(
        *f.client, SessionDef::Request(), [&](Result<Session> result) {
            called = true;
            ok     = result.Ok();
            if (!result.Ok()) {
                code = result.Error().code;
            }
            raw = result.RawBody();
        });

    f.client->Update();
    CHECK_EQ_INT(static_cast<long long>(f.transport->StartCount()), 1);

    // A bare string, quotes included: the body is preserved byte for byte, so the assertion
    // is on the JSON text and not on the string it decodes to.
    f.transport->Complete(f.transport->Order().front(), 200, R"("hello")");
    f.client->Update();

    CHECK(called);
    CHECK(!ok);
    CHECK(code == ErrorCode::MalformedResponse);
    CHECK_EQ(raw, R"("hello")");

    // A bare number, which is the other shape a proxy or an error handler tends to emit.
    bool        second_called = false;
    bool        second_ok     = true;
    ErrorCode   second_code   = ErrorCode::None;
    std::string second_raw;

    lootlocker::core::Send<SessionDef>(
        *f.client, SessionDef::Request(), [&](Result<Session> result) {
            second_called = true;
            second_ok     = result.Ok();
            if (!result.Ok()) {
                second_code = result.Error().code;
            }
            second_raw = result.RawBody();
        });

    f.client->Update();
    CHECK_EQ_INT(static_cast<long long>(f.transport->StartCount()), 2);

    f.transport->Complete(f.transport->Order().back(), 200, "42");
    f.client->Update();

    CHECK(second_called);
    CHECK(!second_ok);
    CHECK(second_code == ErrorCode::MalformedResponse);
    CHECK_EQ(second_raw, "42");

    // **The same body against a definition with no required fields.** This is the case that
    // proves the *object* check is doing the work rather than a missing-field read happening
    // to fail: `AckResponse` has nothing to be missing, so without an explicit kind check a
    // bare `"hello"` would decode into a perfectly valid all-default struct and be reported
    // as success. That is precisely the silent default D23 exists to prevent.
    bool        third_called = false;
    bool        third_ok     = true;
    ErrorCode   third_code   = ErrorCode::None;
    std::string third_raw;

    lootlocker::core::Send<AckDef>(*f.client, AckDef::Request(), [&](Result<AckResponse> result) {
        third_called = true;
        third_ok     = result.Ok();
        if (!result.Ok()) {
            third_code = result.Error().code;
        }
        third_raw = result.RawBody();
    });

    f.client->Update();
    CHECK_EQ_INT(static_cast<long long>(f.transport->StartCount()), 3);

    f.transport->Complete(f.transport->Order().back(), 200, R"("hello")");
    f.client->Update();

    CHECK(third_called);
    CHECK(!third_ok);
    CHECK(third_code == ErrorCode::MalformedResponse);
    CHECK_EQ(third_raw, R"("hello")");
}

} // namespace

int main()
{
    TestHtmlWithOkStatus();
    TestHtmlWithServerError();
    TestNoContentIsNotAnError();
    TestEmptyBodyWithOkStatusIsMalformed();
    TestTruncatedJson();
    TestValidJsonOfTheWrongShape();
    TestBareNonObject();
    return testing::Report();
}
