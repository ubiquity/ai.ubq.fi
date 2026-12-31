// Links: src/provider/alerts.cpp
#include "uos/provider/alerts.hpp"
#include "uos/rt/clock.hpp"
#include "uos/rt/crypto.hpp"
#include "uos/rt/kv_sqlite.hpp"
#include "uos/rt/test_async.hpp"

#include <filesystem>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace rt = uos::rt;
namespace alerts = uos::provider::alerts;

namespace {
  const rt::KvKey codexRow{"uos_ai", "provider_alerts", "v1", "chatgpt_codex"};
  const rt::KvKey claudeRow{"uos_ai", "provider_alerts", "v1", "claude_code"};

  struct Fixture {
    std::filesystem::path directory = std::filesystem::temp_directory_path() / ("provider-alerts-" + rt::crypto::randomUUID());
    std::shared_ptr<rt::SqliteKv> kv;
    std::vector<std::string> urls;
    std::vector<std::string> titles;
    std::vector<std::string> bodies;
    double now = 1'800'000'000'000.0;
    std::function<double()> previousNow;
    bool failPublish = false;

    Fixture() {
      std::filesystem::create_directory(directory);
      previousNow = rt::globalDateNow();
      rt::globalDateNow() = [this] { return now; };
    }
    ~Fixture() {
      alerts::resetForTest();
      rt::globalDateNow() = previousNow;
      if (kv) kv->close();
      std::error_code ignored;
      std::filesystem::remove_all(directory, ignored);
    }

    rt::Task<void> start() {
      kv = std::make_shared<rt::SqliteKv>((directory / "kv.sqlite").string());
      const rt::Fetch mock([this](rt::RequestInfo info, rt::RequestInit init) -> rt::Response {
        if (const auto* url = std::get_if<std::string>(&info)) urls.push_back(*url);
        if (init.headers) titles.push_back(init.headers->get("Title").value_or(""));
        if (init.body) {
          if (const auto* text = std::get_if<std::string>(&*init.body)) bodies.push_back(*text);
        }
        if (failPublish) return rt::Response(nullptr, {.status = 503});
        return rt::Response(nullptr, {.status = 200});
      });
      auto enable = alerts::enableForTest("fixture-topic-only", mock, kv);
      co_await std::move(enable);
    }

    rt::Task<void> restart() {
      co_await alerts::closeNotifications().wait();
      alerts::resetForTest();
      kv->close();
      auto enabling = start();
      co_await std::move(enabling);
    }

    std::size_t posts() const { return bodies.size(); }
  };
}

ASYNC_TEST("provider alerts send one sign-in push on the first credential failure and remember it across restarts") {
  Fixture fixture;
  co_await fixture.start();
  co_await alerts::record("chatgpt_codex", alerts::Kind::auth).wait();
  co_await alerts::flushNotificationsForTest().wait();
  EXPECT_EQ(fixture.posts(), 1U);
  EXPECT_EQ(fixture.titles.back(), "Gateway provider alert");
  EXPECT_EQ(fixture.bodies.back(), "ChatGPT sign-in required. Run codex login on your Mac.");
  EXPECT_EQ(fixture.urls.back().rfind("https://ntfy.sh/", 0), 0U);

  co_await alerts::record("chatgpt_codex", alerts::Kind::auth).wait();
  co_await alerts::flushNotificationsForTest().wait();
  EXPECT_EQ(fixture.posts(), 1U);

  co_await fixture.restart();
  co_await alerts::record("chatgpt_codex", alerts::Kind::auth).wait();
  co_await alerts::flushNotificationsForTest().wait();
  EXPECT_EQ(fixture.posts(), 1U);

  fixture.now += 24 * 60 * 60 * 1000.0 - 1;
  co_await alerts::record("chatgpt_codex", alerts::Kind::auth).wait();
  co_await alerts::flushNotificationsForTest().wait();
  EXPECT_EQ(fixture.posts(), 1U);
  fixture.now += 1;
  co_await alerts::record("chatgpt_codex", alerts::Kind::auth).wait();
  co_await alerts::flushNotificationsForTest().wait();
  EXPECT_EQ(fixture.posts(), 2U);
  EXPECT_EQ(fixture.bodies.back(), "ChatGPT sign-in required. Run codex login on your Mac.");
}

ASYNC_TEST("provider alerts wait for five failed requests spanning two minutes and remember the outage") {
  Fixture fixture;
  co_await fixture.start();
  const double first = fixture.now;
  for (int i = 0; i < 5; ++i) {
    co_await alerts::record("chatgpt_codex", alerts::Kind::transient).wait();
    fixture.now += 10'000;
  }
  co_await alerts::flushNotificationsForTest().wait();
  EXPECT_EQ(fixture.posts(), 0U);
  co_await alerts::record("chatgpt_codex", alerts::Kind::transient).wait();
  co_await alerts::flushNotificationsForTest().wait();
  EXPECT_EQ(fixture.posts(), 0U);
  fixture.now = first + 121'000;
  co_await alerts::record("chatgpt_codex", alerts::Kind::transient).wait();
  co_await alerts::flushNotificationsForTest().wait();
  EXPECT_EQ(fixture.posts(), 1U);
  EXPECT_EQ(fixture.titles.back(), "Gateway provider alert");
  EXPECT_EQ(fixture.bodies.back(), "ChatGPT requests are failing. Check the gateway admin.");

  co_await alerts::record("chatgpt_codex", alerts::Kind::transient).wait();
  co_await alerts::flushNotificationsForTest().wait();
  EXPECT_EQ(fixture.posts(), 1U);

  co_await fixture.restart();
  co_await alerts::record("chatgpt_codex", alerts::Kind::transient).wait();
  co_await alerts::flushNotificationsForTest().wait();
  EXPECT_EQ(fixture.posts(), 1U);

  fixture.now += 24 * 60 * 60 * 1000.0;
  co_await alerts::record("chatgpt_codex", alerts::Kind::transient).wait();
  co_await alerts::flushNotificationsForTest().wait();
  EXPECT_EQ(fixture.posts(), 2U);
  EXPECT_EQ(fixture.bodies.back(), "ChatGPT requests are failing. Check the gateway admin.");

  co_await alerts::record("chatgpt_codex", alerts::Kind::success).wait();
  co_await alerts::flushNotificationsForTest().wait();
  EXPECT_EQ(fixture.posts(), 3U);
  EXPECT_EQ(fixture.titles.back(), "Gateway provider recovery");
  EXPECT_EQ(fixture.bodies.back(), "ChatGPT is working again.");
  co_await alerts::record("chatgpt_codex", alerts::Kind::success).wait();
  co_await alerts::flushNotificationsForTest().wait();
  EXPECT_EQ(fixture.posts(), 3U);
}

ASYNC_TEST("provider alerts isolate each provider, reset streaks on success and ignore cancels, quota and caller errors") {
  Fixture fixture;
  co_await fixture.start();
  using alerts::Kind;
  const auto kindOf = [](std::string_view provider, std::string_view event, std::optional<double> status) {
    return alerts::classifyHealthEvent(provider, event, status);
  };
  // Usage limits, caller errors and reachability notes are not failures; cancels never reach health.
  EXPECT(kindOf("codex", "quota_exhausted", 429) == Kind::ignored);
  EXPECT(kindOf("claude_code", "upstream_error", 429) == Kind::ignored);
  EXPECT(kindOf("claude_code", "upstream_error", 400) == Kind::ignored);
  EXPECT(kindOf("codex", "reachable", 400) == Kind::ignored);
  // An upstream request timeout is a failure even when the route counts as reachable.
  EXPECT(kindOf("codex", "reachable", 408) == Kind::transient);
  EXPECT(kindOf("deepseek", "reachable", 408) == Kind::ignored);
  EXPECT(kindOf("codex", "auth_invalid", 401) == Kind::ignored);
  EXPECT(kindOf("codex", "refresh_failed", 503) == Kind::ignored);
  EXPECT(kindOf("codex", "upstream_error", std::nullopt) == Kind::ignored);
  EXPECT(kindOf("codex", "upstream_error", 503) == Kind::transient);
  // A stream that fails after its headers carries the 2xx status.
  EXPECT(kindOf("codex", "upstream_error", 200) == Kind::ignored);
  EXPECT(kindOf("claude_code", "success", 200) == Kind::ignored);
  const auto stream = [](double status, std::string_view terminal, std::string_view failure, std::string_view code, bool caller) {
    return alerts::classifyStreamOutcome({.provider = "chatgpt_codex", .status = status, .terminalType = terminal,
                                          .failureKind = failure, .errorCode = code, .callerError = caller});
  };
  EXPECT(stream(200, "error", "read_error", {}, false) == Kind::transient);
  EXPECT(stream(200, "response.failed", {}, {}, false) == Kind::transient);
  EXPECT(stream(200, "error", {}, {}, true) == Kind::ignored);
  EXPECT(stream(200, "error", "upstream_http_4xx", "unsupported_value", false) == Kind::ignored);
  EXPECT(stream(200, "cancelled", "cancellation", {}, false) == Kind::ignored);
  EXPECT(stream(503, "error", {}, {}, false) == Kind::ignored);
  EXPECT(alerts::classifyStreamOutcome({.provider = "claude_code", .status = 200, .deliveredSuccess = true}) == Kind::success);
  EXPECT(alerts::classifyStreamOutcome({.provider = "claude_code", .status = 200, .interrupted = true}) == Kind::ignored);
  EXPECT(kindOf("claude_code", "upstream_error", std::nullopt) == Kind::transient);
  EXPECT(kindOf("claude_code", "auth_invalid", 401) == Kind::auth);
  EXPECT(kindOf("codex", "success", 200) == Kind::success);
  // No other provider is watched.
  EXPECT(kindOf("deepseek", "reachable", 402) == Kind::ignored);
  EXPECT(kindOf("lithos", "quota_exhausted", 402) == Kind::ignored);
  EXPECT(kindOf("openrouter", "upstream_error", 503) == Kind::ignored);

  for (int i = 0; i < 4; ++i) co_await alerts::record("chatgpt_codex", Kind::transient).wait();
  co_await alerts::record("chatgpt_codex", Kind::success).wait();
  for (int i = 0; i < 4; ++i) {
    fixture.now += 61'000;
    co_await alerts::record("chatgpt_codex", Kind::transient).wait();
  }
  co_await alerts::flushNotificationsForTest().wait();
  EXPECT_EQ(fixture.posts(), 0U);

  for (int i = 0; i < 5; ++i) {
    fixture.now += 31'000;
    co_await alerts::record("claude_code", Kind::transient).wait();
  }
  co_await alerts::flushNotificationsForTest().wait();
  EXPECT_EQ(fixture.posts(), 1U);
  EXPECT_EQ(fixture.bodies.back(), "Claude requests are failing. Check the gateway admin.");
}

ASYNC_TEST("provider alerts do not repeat a sign-in push while a sibling account keeps serving") {
  Fixture fixture;
  co_await fixture.start();
  for (int i = 0; i < 3; ++i) {
    co_await alerts::record("chatgpt_codex", alerts::Kind::auth, "broken").wait();
    co_await alerts::record("chatgpt_codex", alerts::Kind::success, "sibling").wait();
  }
  co_await alerts::flushNotificationsForTest().wait();
  EXPECT_EQ(fixture.posts(), 2U);
  // The broken account's own success forgets it, so its next failure is a new outage.
  co_await alerts::record("chatgpt_codex", alerts::Kind::success, "broken").wait();
  co_await alerts::record("chatgpt_codex", alerts::Kind::auth, "broken").wait();
  co_await alerts::flushNotificationsForTest().wait();
  EXPECT_EQ(fixture.posts(), 3U);
}

ASYNC_TEST("provider alerts never fail or block when the notification endpoint fails") {
  Fixture fixture;
  fixture.failPublish = true;
  co_await fixture.start();
  co_await alerts::record("claude_code", alerts::Kind::auth).wait();
  co_await alerts::flushNotificationsForTest().wait();
  EXPECT_EQ(fixture.posts(), 1U);
  // The undelivered alert is retried by a later failure, not in a loop.
  co_await alerts::record("claude_code", alerts::Kind::auth).wait();
  co_await alerts::flushNotificationsForTest().wait();
  EXPECT_EQ(fixture.posts(), 1U);
  fixture.failPublish = false;
  fixture.now += 60'000;
  co_await alerts::record("claude_code", alerts::Kind::auth).wait();
  co_await alerts::flushNotificationsForTest().wait();
  EXPECT_EQ(fixture.posts(), 2U);
  co_await alerts::record("claude_code", alerts::Kind::success).wait();
  co_await alerts::flushNotificationsForTest().wait();
  EXPECT_EQ(fixture.posts(), 3U);
  EXPECT_EQ(fixture.bodies.back(), "Claude is working again.");
  EXPECT((co_await fixture.kv->get(claudeRow)).versionstamp.has_value());
  EXPECT(!(co_await fixture.kv->get(codexRow)).versionstamp.has_value());
}

ASYNC_TEST("provider alerts keep a broken Claude account remembered while another Claude account serves") {
  Fixture fixture;
  co_await fixture.start();
  for (int i = 0; i < 3; ++i) {
    co_await alerts::record("claude_code", alerts::Kind::auth, "broken").wait();
    co_await alerts::record("claude_code", alerts::Kind::success, "sibling").wait();
  }
  co_await alerts::flushNotificationsForTest().wait();
  EXPECT_EQ(fixture.posts(), 2U);
}

ASYNC_TEST("provider alerts stay quiet after an undelivered alert recovers") {
  Fixture fixture;
  fixture.failPublish = true;
  co_await fixture.start();
  alerts::observeHealth("claude_code", "default", "auth_invalid", 401);
  co_await alerts::record("claude_code", alerts::Kind::ignored).wait();
  co_await alerts::record("claude_code", alerts::Kind::auth, "default").wait();
  co_await alerts::flushNotificationsForTest().wait();
  EXPECT_EQ(fixture.posts(), 1U);
  co_await alerts::record("claude_code", alerts::Kind::success).wait();
  co_await alerts::flushNotificationsForTest().wait();
  EXPECT_EQ(fixture.posts(), 1U);
}

// Health identities carry account, cohort and generation; the request log carries the cohort.
ASYNC_TEST("provider alerts match a Claude health identity to the account of its own request") {
  Fixture fixture;
  co_await fixture.start();
  for (int i = 0; i < 2; ++i) {
    alerts::observeHealth("claude_code", "account-a:cohort-a:generation-1", "auth_invalid", 401);
    co_await alerts::record("claude_code", alerts::Kind::ignored).wait();
    co_await alerts::record("claude_code", alerts::Kind::success, "cohort-b").wait();
  }
  co_await alerts::flushNotificationsForTest().wait();
  EXPECT_EQ(fixture.posts(), 2U);
  co_await alerts::record("claude_code", alerts::Kind::auth, "cohort-a").wait();
  co_await alerts::flushNotificationsForTest().wait();
  EXPECT_EQ(fixture.posts(), 2U);
}

ASYNC_TEST("provider alerts keep an undelivered alert eligible and send no recovery for it") {
  Fixture fixture;
  fixture.failPublish = true;
  co_await fixture.start();
  for (int i = 0; i < 5; ++i) {
    co_await alerts::record("chatgpt_codex", alerts::Kind::transient).wait();
    fixture.now += 31'000;
  }
  co_await alerts::flushNotificationsForTest().wait();
  EXPECT_EQ(fixture.posts(), 1U);
  co_await fixture.restart();
  fixture.failPublish = false;
  fixture.now += 60'000;
  co_await alerts::record("chatgpt_codex", alerts::Kind::transient).wait();
  co_await alerts::flushNotificationsForTest().wait();
  EXPECT_EQ(fixture.posts(), 2U);
  co_await alerts::record("chatgpt_codex", alerts::Kind::success).wait();
  co_await alerts::flushNotificationsForTest().wait();
  EXPECT_EQ(fixture.posts(), 3U);
  EXPECT_EQ(fixture.bodies.back(), "ChatGPT is working again.");
}

ASYNC_TEST("provider alerts send recovery after the alert when a success overtakes its delivery") {
  Fixture fixture;
  co_await fixture.start();
  // Not awaited in between: the success lands while the first push is still being delivered.
  auto failing = alerts::record("claude_code", alerts::Kind::auth, "cohort-a");
  auto succeeding = alerts::record("claude_code", alerts::Kind::success, "cohort-a");
  co_await failing.wait();
  co_await succeeding.wait();
  co_await alerts::flushNotificationsForTest().wait();
  EXPECT_EQ(fixture.bodies, (std::vector<std::string>{"Claude sign-in required. Save a new Claude token or API key in gateway admin.", "Claude is working again."}));
}

ASYNC_TEST("provider alerts never send an undelivered sign-in push on unrelated evidence") {
  Fixture fixture;
  fixture.failPublish = true;
  co_await fixture.start();
  co_await alerts::record("chatgpt_codex", alerts::Kind::auth, "account").wait();
  co_await alerts::flushNotificationsForTest().wait();
  fixture.failPublish = false;
  for (int i = 0; i < 3; ++i) {
    fixture.now += 61'000;
    co_await alerts::record("chatgpt_codex", alerts::Kind::transient).wait();
  }
  co_await alerts::flushNotificationsForTest().wait();
  EXPECT_EQ(fixture.posts(), 1U);
  co_await alerts::record("chatgpt_codex", alerts::Kind::auth, "account").wait();
  co_await alerts::flushNotificationsForTest().wait();
  EXPECT_EQ(fixture.posts(), 2U);
}

ASYNC_TEST("provider alerts skip the write when a sibling success changes nothing") {
  Fixture fixture;
  co_await fixture.start();
  co_await alerts::record("chatgpt_codex", alerts::Kind::unconfirmed, "broken").wait();
  const auto before = (co_await fixture.kv->get(codexRow)).versionstamp;
  co_await alerts::record("chatgpt_codex", alerts::Kind::success, "sibling").wait();
  EXPECT((co_await fixture.kv->get(codexRow)).versionstamp == before);
}

ASYNC_TEST("provider alerts do not send an undelivered sign-in push after a delivered transient alert") {
  Fixture fixture;
  co_await fixture.start();
  for (int i = 0; i < 5; ++i) {
    fixture.now += 31'000;
    co_await alerts::record("chatgpt_codex", alerts::Kind::transient).wait();
  }
  co_await alerts::flushNotificationsForTest().wait();
  fixture.failPublish = true;
  co_await alerts::record("chatgpt_codex", alerts::Kind::auth, "account").wait();
  co_await alerts::flushNotificationsForTest().wait();
  EXPECT_EQ(fixture.posts(), 2U);
  fixture.failPublish = false;
  fixture.now += 61'000;
  co_await alerts::record("chatgpt_codex", alerts::Kind::transient).wait();
  co_await alerts::flushNotificationsForTest().wait();
  EXPECT_EQ(fixture.posts(), 2U);
  co_await alerts::record("chatgpt_codex", alerts::Kind::auth, "account").wait();
  co_await alerts::flushNotificationsForTest().wait();
  EXPECT_EQ(fixture.posts(), 3U);
  EXPECT_EQ(fixture.bodies.back(), "ChatGPT sign-in required. Run codex login on your Mac.");
}

ASYNC_TEST("provider alerts keep an account's sign-in interval across a transient outage") {
  Fixture fixture;
  co_await fixture.start();
  co_await alerts::record("chatgpt_codex", alerts::Kind::auth, "broken").wait();
  co_await alerts::flushNotificationsForTest().wait();
  co_await alerts::record("chatgpt_codex", alerts::Kind::success, "sibling").wait();
  for (int i = 0; i < 5; ++i) {
    fixture.now += 31'000;
    co_await alerts::record("chatgpt_codex", alerts::Kind::transient).wait();
  }
  co_await alerts::flushNotificationsForTest().wait();
  EXPECT_EQ(fixture.posts(), 3U);
  // The same account fails again during the transient outage and after it.
  co_await alerts::record("chatgpt_codex", alerts::Kind::auth, "broken").wait();
  co_await alerts::record("chatgpt_codex", alerts::Kind::success, "sibling").wait();
  co_await alerts::record("chatgpt_codex", alerts::Kind::auth, "broken").wait();
  co_await alerts::flushNotificationsForTest().wait();
  EXPECT_EQ(fixture.posts(), 4U);
  EXPECT_EQ(fixture.bodies.back(), "ChatGPT is working again.");
  fixture.now += 24 * 60 * 60 * 1000.0;
  co_await alerts::record("chatgpt_codex", alerts::Kind::auth, "broken").wait();
  co_await alerts::flushNotificationsForTest().wait();
  EXPECT_EQ(fixture.posts(), 5U);
}

ASYNC_TEST("provider alerts do not let another account's earlier sign-in push release an undelivered one") {
  Fixture fixture;
  co_await fixture.start();
  co_await alerts::record("chatgpt_codex", alerts::Kind::auth, "first").wait();
  co_await alerts::flushNotificationsForTest().wait();
  co_await alerts::record("chatgpt_codex", alerts::Kind::success, "sibling").wait();
  for (int i = 0; i < 5; ++i) {
    fixture.now += 31'000;
    co_await alerts::record("chatgpt_codex", alerts::Kind::transient).wait();
  }
  co_await alerts::flushNotificationsForTest().wait();
  fixture.failPublish = true;
  co_await alerts::record("chatgpt_codex", alerts::Kind::auth, "second").wait();
  co_await alerts::flushNotificationsForTest().wait();
  const auto sent = fixture.posts();
  fixture.failPublish = false;
  fixture.now += 61'000;
  co_await alerts::record("chatgpt_codex", alerts::Kind::transient).wait();
  co_await alerts::flushNotificationsForTest().wait();
  EXPECT_EQ(fixture.posts(), sent);
}
