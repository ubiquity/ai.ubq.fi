// Links the sources of tests/responses_attempts_coverage_test.cpp.
#include "uos/codex/account_routing.hpp"
#include "uos/codex/index.hpp"
#include "uos/config.hpp"
#include "uos/kv.hpp"
#include "uos/paid_fallback/routing.hpp"
#include "uos/provider/capacity_events.hpp"
#include "uos/provider/selection.hpp"
#include "uos/rt/clock.hpp"
#include "uos/rt/fetch.hpp"
#include "uos/rt/fetch_transport.hpp"
#include "uos/rt/json.hpp"
#include "uos/rt/test_async.hpp"
#include "uos/rt/text_codec.hpp"

#include <exception>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace {
namespace rt = uos::rt;
namespace json = uos::json;
namespace routing = uos::paid_fallback::routing;
namespace rs = uos::responses_stream;

constexpr std::string_view CREATED =
    "data: "
    "{\"type\":\"response.created\",\"response\":{\"id\":\"resp_retry\"}}\n\n";
constexpr std::string_view DELTA =
    "data: {\"type\":\"response.output_text.delta\",\"delta\":\"hello\"}\n\n";
constexpr std::string_view COMPLETED =
    "data: "
    "{\"type\":\"response.completed\",\"response\":{\"id\":\"resp_retry\","
    "\"status\":\"completed\"}}\n\n";

struct Fixture {
  std::string savedSeed = uos::config::config.codexAuthJsonB64;
  std::shared_ptr<rt::MemoryKv> kv =
      std::make_shared<rt::MemoryKv>([] { return rt::dateNow(); });

  static void reset() {
    uos::codex::index::resetCodexAuthCacheForTest();
    uos::codex::account_routing::resetCodexAccountRoutingForTest();
    uos::provider::selection::resetProviderSelectionCacheForTest();
  }
  Fixture() {
    uos::config::config.codexAuthJsonB64.clear();
    uos::kv::setKvForTest(kv);
    uos::provider::capacity_events::setProviderCapacitySampleTriggerForTest(
        [](const auto &) {});
    reset();
  }
  ~Fixture() {
    uos::kv::setKvForTest(nullptr);
    uos::provider::capacity_events::setProviderCapacitySampleTriggerForTest({});
    reset();
    uos::config::config.codexAuthJsonB64 = savedSeed;
  }
  rt::Task<void> seed() {
    const double now = rt::dateNow();
    const json::object auth{
        {"accounts", json::array{json::object{{"access_token", "access-one"},
                                              {"refresh_token", "refresh-one"},
                                              {"account_id", "one"},
                                              {"updated_at_ms", now}}}},
        {"updated_at_ms", now}};
    auto writing =
        kv->set(uos::codex::index::CODEX_AUTH_POOL_KV_KEY, rt::KvValue(auth));
    co_await std::move(writing);
  }
};

rt::ByteStream failingStream(std::string prefix, rt::Reason error) {
  rt::UnderlyingSource<rt::ByteChunk> source;
  source.pull = [prefix = std::move(prefix),
                 error](rt::ReadableStreamDefaultController<rt::ByteChunk>
                            controller) mutable {
    if (!prefix.empty())
      controller.enqueue(rt::encodeUtf8(std::exchange(prefix, {})));
    else
      controller.error(error);
  };
  return rt::ByteStream(std::move(source));
}

rt::Task<void> checkReset(std::string prefix, rt::Reason failure,
                          unsigned expectedDispatches, bool committed = false) {
  Fixture fixture;
  auto seeding = fixture.seed();
  co_await std::move(seeding);
  unsigned dispatches = 0;
  rt::GlobalFetchOverride fetch(rt::Fetch(
      [&](rt::RequestInfo, rt::RequestInit init) -> rt::Task<rt::Response> {
        ASSERT(init.headers);
        EXPECT_EQ(init.method, std::optional<std::string>("POST"));
        EXPECT_EQ(init.headers->get("chatgpt-account-id"),
                  std::optional<std::string>("one"));
        const rt::ResponseInit responseInit{
            .headers = rt::Headers{{"content-type", "text/event-stream"}}};
        if (++dispatches == 1)
          co_return rt::Response(failingStream(prefix, failure), responseInit);
        co_return rt::Response(std::string(CREATED) + std::string(DELTA) +
                                   std::string(COMPLETED),
                               responseInit);
      }));
  auto preflight = std::make_shared<routing::CodexStreamPreflight>();
  routing::FetchResponsesWithPaidFallbackOptions options;
  options.model = "gpt-reserve";
  options.route = "responses";
  options.stream = true;
  options.allowedPaidProviders = std::vector<std::string>{};
  options.codexStreamPreflight = preflight;
  const json::object body{
      {"model", options.model}, {"input", "hi"}, {"stream", true}};
  auto fetching = routing::fetchResponsesWithPaidFallback(body, options);
  const auto routed = co_await std::move(fetching);
  EXPECT_EQ(routed.provider, "chatgpt_codex");
  EXPECT_EQ(routed.response.status(), 200);
  EXPECT_EQ(dispatches, expectedDispatches);
  if (expectedDispatches == 1 && !committed) {
    ASSERT(preflight->error);
    const auto *wrapped = rs::responsesStreamErrorOf(preflight->error);
    ASSERT(wrapped);
    EXPECT_EQ(wrapped->kind, "read_error");
    EXPECT_EQ(wrapped->causeValue, failure);
  } else {
    ASSERT(!preflight->error);
    ASSERT(preflight->prepared && preflight->prepared->semantic);
    if (committed) {
      rt::Reason error;
      try {
        co_await preflight->prepared->iterator.next();
      } catch (...) {
        error = std::current_exception();
      }
      ASSERT(error);
      const auto *wrapped = rs::responsesStreamErrorOf(error);
      ASSERT(wrapped);
      EXPECT_EQ(wrapped->causeValue, failure);
      EXPECT_EQ(dispatches, 1U);
    }
    auto closing = preflight->prepared->iterator.return_();
    co_await std::move(closing);
  }
}
} // namespace

ASYNC_TEST("Codex retries wrapped connection resets before semantic output on "
           "the same subscription") {
  for (const auto prefix : {std::string_view(), CREATED}) {
    const auto reset = rt::makeReason(
        rt::FetchError("connection reset", "ECONNRESET", "/responses"));
    auto checking = checkReset(std::string(prefix), reset, 2);
    co_await std::move(checking);
  }
}

ASYNC_TEST("Codex does not mistake arbitrary wrapped read failures for "
           "connection resets") {
  for (const auto &failure :
       {rt::makeReason(rt::JsError("ECONNRESET")),
        rt::makeReason(
            rt::FetchError("connection reset", "ETIMEDOUT", "/responses"))}) {
    auto checking = checkReset(std::string(CREATED), failure, 1);
    co_await std::move(checking);
  }
}

ASYNC_TEST("Codex never replays a connection reset after semantic output") {
  const auto reset = rt::makeReason(
      rt::FetchError("connection reset", "ECONNRESET", "/responses"));
  auto checking =
      checkReset(std::string(CREATED) + std::string(DELTA), reset, 1, true);
  co_await std::move(checking);
}
