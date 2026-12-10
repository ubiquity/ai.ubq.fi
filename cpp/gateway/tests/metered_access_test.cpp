// Links: tests/metered_access_test.cpp src/provider/metered_access.cpp src/api_keys.cpp src/kv.cpp src/storage/kv.cpp src/storage/key_compatibility.cpp src/storage/native_kv.cpp src/storage/sqlite_readonly.cpp src/storage/value_compatibility.cpp src/utils.cpp
// Metered-provider default-deny and explicit (provider, model) allowlist.
#include "uos/api_keys.hpp"
#include "uos/kv.hpp"
#include "uos/provider/metered_access.hpp"
#include "uos/rt/clock.hpp"
#include "uos/rt/env.hpp"
#include "uos/rt/json.hpp"
#include "uos/rt/test_async.hpp"

#include <array>
#include <memory>
#include <optional>
#include <string>
#include <string_view>

namespace rt = uos::rt;
namespace json = uos::json;
namespace metered = uos::provider::metered_access;

#define AWAIT(name, expression) auto name##Task = (expression); auto name = co_await std::move(name##Task)

namespace {
  constexpr double NOW = 1800000000000;

  metered::Policy policyWith(std::optional<double> limit) {
    return metered::Policy{
      .key_id = "key-1",
      .allowlist = {{.provider = "openrouter", .model = "google/gemini-neo"}},
      .monthly_limit_microcredits = limit,
      .updated_at_ms = NOW,
    };
  }

}

ASYNC_TEST("metered access denies every provider by default and accepts subscription providers") {
  rt::env::ScopedOverride environment({{"UOS_GATEWAY_TEST_ALLOW_METERED", std::nullopt}});
  const auto store = std::make_shared<rt::MemoryKv>([] { return NOW; });
  uos::kv::setKvForTest(store);
  metered::resetPolicyCacheForTest();

  const std::array<std::string_view, 9> providers{"openrouter", "venice", "deepseek", "lithos", "cerebras", "surplus", "metered", "liquid", "voyage"};
  for (const auto provider : providers) {
    AWAIT(denied, metered::authorize("key-1", provider, "some-model", NOW, store));
    EXPECT_FALSE(denied.ok);
    EXPECT_EQ(denied.response.status(), 403);
    AWAIT(body, denied.response.json());
    EXPECT_EQ(rt::getString(*rt::get(body, "error"), "code"), std::optional<std::string_view>("metered_route_not_allowed"));
  }

  AWAIT(subscription, metered::authorize("key-1", "codex", "gpt-6.1-sol", NOW, store));
  EXPECT_TRUE(subscription.ok);
  AWAIT(gemini, metered::authorize("key-1", "gemini", "gemini-4-neon", NOW, store));
  EXPECT_TRUE(gemini.ok);
  uos::kv::setKvForTest(nullptr);
}

ASYNC_TEST("metered access requires the exact provider and model") {
  rt::env::ScopedOverride environment({{"UOS_GATEWAY_TEST_ALLOW_METERED", std::nullopt}});
  const auto store = std::make_shared<rt::MemoryKv>([] { return NOW; });
  uos::kv::setKvForTest(store);
  metered::resetPolicyCacheForTest();
  co_await metered::setPolicy(policyWith(std::nullopt), store);

  AWAIT(allowed, metered::authorize("key-1", "openrouter", "google/gemini-neo", NOW, store));
  EXPECT_TRUE(allowed.ok);
  AWAIT(wrongModel, metered::authorize("key-1", "openrouter", "google/gemini-pro", NOW, store));
  EXPECT_FALSE(wrongModel.ok);
  AWAIT(wrongProvider, metered::authorize("key-1", "venice", "google/gemini-neo", NOW, store));
  EXPECT_FALSE(wrongProvider.ok);
  AWAIT(alias, metered::authorize("key-1", "openlux", "google/gemini-neo", NOW, store));
  EXPECT_FALSE(alias.ok);
  uos::kv::setKvForTest(nullptr);
}

ASYNC_TEST("metered access normalizes openlux to the metered provider") {
  rt::env::ScopedOverride environment({{"UOS_GATEWAY_TEST_ALLOW_METERED", std::nullopt}});
  const auto store = std::make_shared<rt::MemoryKv>([] { return NOW; });
  uos::kv::setKvForTest(store);
  metered::resetPolicyCacheForTest();
  metered::Policy policy = policyWith(std::nullopt);
  policy.allowlist = {{.provider = "metered", .model = "openlux-model"}};
  co_await metered::setPolicy(policy, store);

  AWAIT(allowed, metered::authorize("key-1", "openlux", "openlux-model", NOW, store));
  EXPECT_TRUE(allowed.ok);
  uos::kv::setKvForTest(nullptr);
}

ASYNC_TEST("metered access cap uses the key's settled paid-fallback spend") {
  rt::env::ScopedOverride environment({{"UOS_GATEWAY_TEST_ALLOW_METERED", std::nullopt}});
  const auto store = std::make_shared<rt::MemoryKv>([] { return NOW; });
  uos::kv::setKvForTest(store);
  metered::resetPolicyCacheForTest();
  co_await metered::setPolicy(policyWith(1000), store);
  const json::object keyRecord{{"id", "key-1"}, {"paid_fallback_spent_microcredits", 900}, {"paid_fallback_reserved_microcredits", 100}};
  co_await store->set(uos::api_keys::apiKeyIdKey("key-1"), rt::KvValue(keyRecord));

  AWAIT(denied, metered::authorize("key-1", "openrouter", "google/gemini-neo", NOW, store));
  EXPECT_FALSE(denied.ok);
  EXPECT_EQ(denied.response.status(), 403);
  AWAIT(body, denied.response.json());
  EXPECT_EQ(rt::getString(*rt::get(body, "error"), "code"), std::optional<std::string_view>("metered_monthly_cap_exceeded"));
  uos::kv::setKvForTest(nullptr);
}
