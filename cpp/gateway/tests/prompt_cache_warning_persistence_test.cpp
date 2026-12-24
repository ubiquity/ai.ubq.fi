// Links: src/cache/prompt_cache_warning.cpp
#include "uos/cache/prompt_cache_warning.hpp"
#include "uos/rt/clock.hpp"
#include "uos/rt/crypto.hpp"
#include "uos/rt/json.hpp"
#include "uos/rt/kv_sqlite.hpp"
#include "uos/rt/test_async.hpp"

#include <filesystem>

namespace rt = uos::rt;
namespace json = uos::json;
namespace warning = uos::cache::prompt_cache_warning;

namespace {
  const rt::KvKey sessionsPrefix{"uos_ai", "prompt_cache_warning", "v1", "sessions"};
  const rt::KvKey identityKey{"uos_ai", "prompt_cache_warning", "v1", "identity"};
  const std::string principal = "private-fixture-principal";
  const std::string session = "private-fixture-session";
  const std::string cache = "41e41fdf-e738-4d28-ad0a-ef58011ac901";
  const warning::Usage miss{"chatgpt_codex", "fixture-model", "reported", 5, 0, 3};
  const warning::Usage hit{"chatgpt_codex", "fixture-model", "reported", 5, 2, std::nullopt};

  struct Fixture {
    std::filesystem::path directory = std::filesystem::temp_directory_path() / ("cache-warning-" + rt::crypto::randomUUID());
    std::shared_ptr<rt::SqliteKv> kv;
    std::size_t posts = 0;

    Fixture() { std::filesystem::create_directory(directory); }
    ~Fixture() {
      warning::resetForTest();
      if (kv) kv->close();
      std::error_code ignored;
      std::filesystem::remove_all(directory, ignored);
    }

    rt::Task<void> start() {
      kv = std::make_shared<rt::SqliteKv>((directory / "kv.sqlite").string());
      const rt::Fetch mock([this](rt::RequestInfo, rt::RequestInit) -> rt::Response {
        ++posts;
        return rt::Response(nullptr, {.status = 200});
      });
      auto enable = warning::enableForTest("fixture-only", mock, kv);
      co_await std::move(enable);
    }

    rt::Task<void> restart() {
      co_await warning::closeNotifications().wait();
      warning::resetForTest();
      kv->close();
      auto enabling = start();
      co_await std::move(enabling);
    }

    rt::Task<std::vector<rt::KvEntry<>>> rows() {
      auto listing = kv->list({.prefix = sessionsPrefix});
      co_return co_await rt::kvListToArray(*listing);
    }
  };

  class PausedReadKv final : public rt::ForwardingKv {
  public:
    explicit PausedReadKv(rt::Kv& inner) : ForwardingKv(inner) {}
    decltype(rt::withResolvers<void>()) arrived = rt::withResolvers<void>();
    decltype(rt::withResolvers<void>()) resume = rt::withResolvers<void>();
    bool armed = false;

    rt::Task<rt::KvEntryMaybe<>> get(rt::KvKey key, rt::KvGetOptions options) override {
      const bool pause = armed && key.size() == sessionsPrefix.size() + 2;
      const auto result = co_await rt::ForwardingKv::get(std::move(key), options);
      if (pause) {
        armed = false;
        arrived.resolve();
        co_await resume.promise.wait();
      }
      co_return result;
    }
  };

  rt::Request request(std::string_view owner, std::string_view identity) {
    const rt::Request request("http://fixture.invalid/v1/responses", {
      .headers = rt::Headers{{"session-id", std::string(identity)}},
    });
    warning::bindPrincipal(request, owner, std::nullopt);
    warning::bindSession(request, json::object{{"prompt_cache_key", cache}});
    return request;
  }

  rt::Promise<void> observe(const warning::Usage& usage, std::string_view owner = principal, std::string_view identity = session) {
    return warning::recordCompleted(request(owner, identity), usage);
  }

  rt::Task<json::object> view() {
    auto snapshot = co_await warning::snapshot();
    ASSERT(snapshot);
    co_return std::move(*snapshot);
  }

  std::string reference(const json::object& view) {
    const auto* warnings = rt::getArray(view, "warnings");
    ASSERT(warnings && !warnings->empty());
    const auto value = rt::getString(warnings->front(), "session_ref");
    ASSERT(value && value->size() == 32);
    return std::string(*value);
  }
}

ASYNC_TEST("cache warning restart preserves cold, raised and recovered state without repeating alerts") {
  Fixture fixture;
  co_await fixture.start();
  co_await observe(hit).wait();
  const auto initial = observe(miss);
  co_await fixture.restart();
  co_await initial.wait();
  const auto cold = co_await view();
  EXPECT_EQ(rt::getNumber(cold, "active_count"), 0);
  EXPECT_EQ(fixture.posts, 0U);

  const auto repeated = request(principal, session);
  const auto second = warning::recordCompleted(repeated, miss);
  const auto duplicate = warning::recordCompleted(repeated, miss);
  co_await rt::all(second, duplicate).wait();
  co_await fixture.restart();
  const auto raised = co_await view();
  EXPECT_EQ(rt::getNumber(raised, "active_count"), 1);
  const auto firstRef = reference(raised);
  EXPECT_EQ(rt::getNumber(rt::getArray(raised, "warnings")->front(), "miss_requests"), 2);
  EXPECT_EQ(fixture.posts, 1U);
  const auto rows = co_await fixture.rows();
  ASSERT_EQ(rows.size(), 1U);
  const auto& row = rows.front();
  ASSERT(row.key.back().isString());
  const auto serialized = rt::jsonStringify(raised) + rt::jsonStringify(row.value.toJson()) + row.key.back().string();
  for (const auto& sensitive : {principal, session, cache}) EXPECT(serialized.find(sensitive) == std::string::npos);
  EXPECT(row.key.back().string().size() == 64);

  co_await observe(miss).wait();
  co_await warning::flushNotificationsForTest().wait();
  EXPECT_EQ(fixture.posts, 1U);
  co_await observe(hit, "other-principal").wait();
  EXPECT_EQ(reference(co_await view()), firstRef);
  const auto recovery = observe(hit);
  co_await fixture.restart();
  co_await recovery.wait();
  EXPECT_EQ(rt::getNumber(co_await view(), "active_count"), 0);

  const auto rearmFirst = observe(miss);
  const auto rearmSecond = observe(miss);
  co_await rt::all(rearmFirst, rearmSecond).wait();
  co_await warning::closeNotifications().wait();
  EXPECT_EQ(reference(co_await view()), firstRef);
  EXPECT_EQ(fixture.posts, 2U);
}

ASYNC_TEST("cache warning counts loss of a previously written prefix across restarts") {
  Fixture fixture;
  co_await fixture.start();
  const warning::Usage warm{"fixture-provider", "fixture-model", "reported", 150'000, 148'372, 1'628, "account-a"};
  const warning::Usage partial{"fixture-provider", "fixture-model", "reported", 156'888, 8'945, 147'943, "account-a"};
  const warning::Usage recovered{"fixture-provider", "fixture-model", "reported", 156'888, 148'372, 8'516, "account-a"};
  co_await observe(warm).wait();
  co_await fixture.restart();
  co_await observe(partial).wait();
  EXPECT_EQ(rt::getNumber(co_await view(), "active_count"), 0);
  co_await fixture.restart();
  co_await observe(partial).wait();
  co_await fixture.restart();
  const auto raised = co_await view();
  const auto* warnings = rt::getArray(raised, "warnings");
  ASSERT(warnings && warnings->size() == 1);
  const auto& row = warnings->front();
  EXPECT_EQ(rt::getNumber(row, "miss_requests"), 2);
  EXPECT_EQ(rt::getNumber(row, "input_tokens"), 156'888);
  EXPECT_EQ(rt::getNumber(row, "cached_input_tokens"), 8'945);
  EXPECT_EQ(rt::getNumber(row, "cache_write_input_tokens"), 147'943);
  EXPECT_EQ(fixture.posts, 1U);

  co_await observe(partial).wait();
  co_await warning::flushNotificationsForTest().wait();
  EXPECT_EQ(fixture.posts, 1U);
  co_await observe(recovered).wait();
  co_await fixture.restart();
  EXPECT_EQ(rt::getNumber(co_await view(), "active_count"), 0);
}

ASYNC_TEST("cache warnings count a cold zero and context shrink on the second confirmed zero") {
  Fixture fixture;
  co_await fixture.start();
  const warning::Usage cold{"fixture-provider", "fixture-model", "reported", 156'888, 0, 156'888, "account-a"};
  const warning::Usage compacted{"fixture-provider", "fixture-model", "reported", 10'000, 0, 10'000, "account-a"};
  co_await observe(cold).wait();
  EXPECT_EQ(rt::getNumber(co_await view(), "active_count"), 0);
  co_await observe(compacted).wait();
  const auto raised = co_await view();
  EXPECT_EQ(rt::getNumber(raised, "active_count"), 1);
  const auto* warnings = rt::getArray(raised, "warnings");
  ASSERT(warnings && warnings->size() == 1);
  EXPECT_EQ(rt::getNumber(warnings->front(), "miss_requests"), 2);
  EXPECT_EQ(rt::getNumber(warnings->front(), "input_tokens"), 10'000);
  EXPECT_EQ(rt::getNumber(warnings->front(), "cached_input_tokens"), 0);
  const auto firstRef = reference(raised);
  auto switched = compacted;
  switched.model = "other-model";
  co_await observe(switched).wait();
  switched.accountCohortId = "account-b";
  co_await observe(switched).wait();
  co_await warning::flushNotificationsForTest().wait();
  EXPECT_EQ(rt::getNumber(co_await view(), "active_count"), 1);
  EXPECT_EQ(reference(co_await view()), firstRef);
  EXPECT_EQ(fixture.posts, 1U);
  const warning::Usage recovered{"fixture-provider", "other-model", "reported", 10'000, 8'000, 2'000, "account-b"};
  co_await observe(recovered).wait();
  EXPECT_EQ(rt::getNumber(co_await view(), "active_count"), 0);
}

ASYNC_TEST("cache warnings keep near-total nonzero misses within the same cohort baseline") {
  Fixture fixture;
  co_await fixture.start();
  const warning::Usage warm{"fixture-provider", "fixture-model", "reported", 150'000, 148'372, 1'628, "account-a"};
  const warning::Usage shrunk{"fixture-provider", "fixture-model", "reported", 10'000, 1'000, 9'000, "account-a"};
  co_await observe(warm).wait();
  co_await observe(shrunk).wait();
  EXPECT_EQ(rt::getNumber(co_await view(), "active_count"), 0);
  co_await observe(shrunk).wait();
  EXPECT_EQ(rt::getNumber(co_await view(), "active_count"), 0);
  auto switched = shrunk;
  switched.accountCohortId = "account-b";
  co_await observe(switched).wait();
  EXPECT_EQ(rt::getNumber(co_await view(), "active_count"), 0);
  co_await observe(switched).wait();
  co_await warning::flushNotificationsForTest().wait();
  EXPECT_EQ(rt::getNumber(co_await view(), "active_count"), 1);
  EXPECT_EQ(fixture.posts, 1U);
}

ASYNC_TEST("cache warnings load and recover episodes from the old row format") {
  Fixture fixture;
  co_await fixture.start();
  co_await observe(hit).wait();
  const auto rows = co_await fixture.rows();
  ASSERT_EQ(rows.size(), 1U);
  const auto now = rt::Math::trunc(rt::dateNow());
  auto writing = fixture.kv->set(rows.front().key, rt::KvValue::object({
    {"misses", 2}, {"warning_at_ms", now}, {"last_miss_at_ms", now},
    {"provider", "fixture-provider"}, {"model", "fixture-model"}, {"written", 3},
  }));
  EXPECT((co_await std::move(writing)).ok);
  co_await fixture.restart();
  const auto legacy = co_await view();
  const auto* warnings = rt::getArray(legacy, "warnings");
  ASSERT(warnings && warnings->size() == 1);
  EXPECT_EQ(rt::getNumber(warnings->front(), "miss_requests"), 2);
  EXPECT_EQ(rt::getNumber(warnings->front(), "cached_input_tokens"), 0);
  EXPECT(!rt::getNumber(warnings->front(), "input_tokens"));
  co_await observe(hit).wait();
  EXPECT_EQ(rt::getNumber(co_await view(), "active_count"), 0);
  EXPECT_EQ(fixture.posts, 0U);
}

ASYNC_TEST("cache warning storage ignores malformed state and never replaces a corrupt identity key") {
  Fixture fixture;
  co_await fixture.start();
  co_await observe(miss).wait();
  const auto rows = co_await fixture.rows();
  ASSERT_EQ(rows.size(), 1U);
  const auto key = rows.front().key;
  auto corrupting = fixture.kv->set(key, rt::KvValue("corrupt row"));
  EXPECT((co_await std::move(corrupting)).ok);
  co_await fixture.restart();
  EXPECT_EQ(rt::getNumber(co_await view(), "active_count"), 0);
  co_await observe(miss).wait();
  EXPECT_EQ(rt::getNumber(co_await view(), "active_count"), 0);
  co_await observe(miss).wait();
  co_await warning::closeNotifications().wait();
  EXPECT_EQ(rt::getNumber(co_await view(), "active_count"), 1);
  EXPECT_EQ(fixture.posts, 1U);

  auto corruptingKey = fixture.kv->set(identityKey, rt::KvValue("corrupt key"));
  EXPECT((co_await std::move(corruptingKey)).ok);
  co_await fixture.restart();
  EXPECT(!(co_await warning::snapshot()));
  const auto retained = co_await fixture.kv->get(identityKey);
  EXPECT_EQ(retained.value.asString(), "corrupt key");
  co_await observe(miss).wait();
  EXPECT_EQ(fixture.posts, 1U);
}

ASYNC_TEST("cache warning shards evict the oldest row and cap the admin list") {
  Fixture fixture;
  co_await fixture.start();
  co_await observe(miss).wait();
  const auto rows = co_await fixture.rows();
  ASSERT_EQ(rows.size(), 1U);
  const auto nextKey = rows.front().key;
  co_await fixture.kv->delete_(nextKey);
  auto prefix = nextKey;
  prefix.pop_back();
  rt::KvKey oldest;
  const auto now = rt::Math::trunc(rt::dateNow());
  for (int i = 0; i < 64; ++i) {
    auto key = prefix;
    auto number = std::to_string(i);
    auto digest = nextKey.back().string().substr(0, 2) + std::string(62 - number.size(), '0') + number;
    key.emplace_back(digest);
    if (i == 0) oldest = key;
    const auto observed = now - 90'000 + i;
    auto writing = fixture.kv->set(key, rt::KvValue::object({
      {"misses", 2}, {"warning_at_ms", observed}, {"last_miss_at_ms", observed},
      {"provider", "fixture-provider"}, {"model", "fixture-model"}, {"written", nullptr},
    }));
    EXPECT((co_await std::move(writing)).ok);
  }
  const auto full = co_await view();
  EXPECT_EQ(rt::getNumber(full, "active_count"), 64);
  ASSERT(rt::getArray(full, "warnings"));
  EXPECT_EQ(rt::getArray(full, "warnings")->size(), 32U);
  co_await observe(miss).wait();
  const auto retained = co_await fixture.rows();
  EXPECT_EQ(retained.size(), 64U);
  EXPECT(!(co_await fixture.kv->get(oldest)).versionstamp);
  EXPECT((co_await fixture.kv->get(nextKey)).versionstamp.has_value());
  EXPECT_EQ(rt::getNumber(co_await view(), "active_count"), 63);
}

ASYNC_TEST("cache warning episodes expire after seven days without a miss") {
  Fixture fixture;
  co_await fixture.start();
  const auto platformClock = rt::globalDateNow();
  const auto before = rt::dateNow();
  const auto restore = rt::scopeExit([platformClock] { rt::globalDateNow() = platformClock; });
  rt::globalDateNow() = [before] { return before; };
  co_await observe(hit).wait();
  co_await observe(miss).wait();
  co_await observe(miss).wait();
  co_await warning::flushNotificationsForTest().wait();
  EXPECT_EQ(rt::getNumber(co_await view(), "active_count"), 1);
  rt::globalDateNow() = [before] { return before + 7 * 24 * 60 * 60 * 1000 + 1; };
  EXPECT_EQ(rt::getNumber(co_await view(), "active_count"), 0);
  co_await observe(miss).wait();
  EXPECT_EQ(rt::getNumber(co_await view(), "active_count"), 0);
  EXPECT_EQ(fixture.posts, 1U);
}

ASYNC_TEST("overlapping cache warning trackers publish only for the winning CAS transition") {
  Fixture fixture;
  co_await fixture.start();
  co_await observe(hit).wait();
  co_await observe(miss).wait();
  co_await warning::closeNotifications().wait();
  warning::resetForTest();

  const auto priorKv = fixture.kv;
  const auto paused = std::make_shared<PausedReadKv>(*priorKv);
  const rt::Fetch oldPublisher([&fixture](rt::RequestInfo, rt::RequestInit) -> rt::Response {
    ++fixture.posts;
    return rt::Response(nullptr, {.status = 200});
  });
  auto oldTracker = warning::enableForTest("fixture-only", oldPublisher, paused);
  co_await std::move(oldTracker);
  paused->armed = true;
  const auto previous = observe(miss);
  const auto release = rt::scopeExit([paused] { paused->resume.resolve(); });
  co_await paused->arrived.promise.wait();

  warning::resetForTest();
  co_await fixture.start();
  co_await observe(miss).wait();
  paused->resume.resolve();
  co_await previous.wait();
  co_await warning::flushNotificationsForTest().wait();

  const auto latest = co_await view();
  EXPECT_EQ(rt::getNumber(latest, "active_count"), 1);
  const auto* warnings = rt::getArray(latest, "warnings");
  ASSERT(warnings && warnings->size() == 1);
  EXPECT_EQ(rt::getNumber(warnings->front(), "miss_requests"), 3);
  EXPECT_EQ(fixture.posts, 1U);
  priorKv->close();
}
