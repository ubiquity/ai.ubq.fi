// Standardized Codex subscription adapter: zero through N accounts, hot-swap
// mutations, durable active selection, secret-free views and dynamic capacity.
#include "uos/provider/capacity_contract.hpp"
#include "uos/provider/capacity_parse.hpp"
#include "uos/provider/selection.hpp"
#include "uos/rt/clock.hpp"
#include "uos/rt/json.hpp"
#include "uos/rt/kv.hpp"
#include "uos/rt/test_async.hpp"
#include "uos/subscription/codex.hpp"
#include "uos/subscription/pool.hpp"
#include "uos/utils.hpp"

#include <algorithm>
#include <array>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace rt = uos::rt;
namespace json = uos::json;
namespace sub = uos::subscription;
namespace sel = uos::provider::selection;
namespace cap = uos::provider::capacity_parse;
namespace cc = uos::provider::capacity_contract;
namespace ca = uos::codex::auth;
#define AWAIT(name, expression) auto name##Task = (expression); auto name = co_await std::move(name##Task)

namespace {
  constexpr double NOW = 1'800'000'000'000;

  uos::types::CodexAuthState account(std::string id, std::optional<bool> disabled = std::nullopt) {
    return uos::types::CodexAuthState{
      .access_token = "access-secret-" + id,
      .refresh_token = "refresh-secret-" + id,
      .account_id = std::move(id),
      .updated_at_ms = NOW,
      .native_owner = std::nullopt,
      .disabled = disabled,
    };
  }

  std::string encodeBase64Url(const json::value& value) {
    const std::string text = rt::jsonStringify(value);
    const auto* bytes = reinterpret_cast<const std::uint8_t*>(text.data());
    return uos::utils::base64UrlEncode(std::span<const std::uint8_t>(bytes, text.size()));
  }

  std::string jwtLike(const json::value& payload) {
    return encodeBase64Url(json::value(json::object{{"alg", "none"}, {"typ", "JWT"}})) + "." + encodeBase64Url(payload) + ".signature";
  }

  json::value poolJson(const std::vector<uos::types::CodexAuthState>& accounts) {
    json::array rows;
    for (const auto& row : accounts) rows.push_back(json::value_from(row));
    return json::object{{"accounts", std::move(rows)}, {"updated_at_ms", rt::makeNumber(NOW)}};
  }

  const sub::AccountView* activeView(const std::vector<sub::AccountView>& views) {
    for (const sub::AccountView& view : views) if (view.active) return &view;
    return nullptr;
  }

  std::size_t countState(const std::vector<sub::AccountView>& views, sub::SubscriptionState state) {
    return static_cast<std::size_t>(std::count_if(views.begin(), views.end(), [state](const sub::AccountView& view) { return view.state == state; }));
  }

  std::string jsonText(const std::vector<sub::AccountView>& views) {
    json::array rows;
    for (const auto& view : views) rows.push_back(view.toJson());
    return rt::jsonStringify(json::value(std::move(rows)));
  }

  json::value codexSource(double slot) { return json::value_from(cap::unavailableCodexSource(slot, NOW)); }
  json::value meteredSource() { return json::value_from(cap::unavailableMeteredSource(NOW)); }

  std::size_t codexSources(const cc::ProviderCapacitySnapshot& snapshot) {
    return static_cast<std::size_t>(std::count_if(snapshot.sources.begin(), snapshot.sources.end(), [](const cc::ProviderCapacitySource& source) {
      return std::holds_alternative<cc::ProviderCapacityCodexSource>(source);
    }));
  }
}

TEST("Codex auth pool accepts zero, one, two and three accounts and preserves the legacy shape") {
  for (std::size_t count = 0; count <= 3; ++count) {
    std::vector<uos::types::CodexAuthState> accounts;
    for (std::size_t index = 0; index < count; ++index) accounts.push_back(account("pool-" + std::to_string(index)));
    const json::value encoded = poolJson(accounts);
    const std::optional<uos::types::CodexAuthPoolState> parsed = ca::parseCodexAuthPool(encoded);
    ASSERT(parsed.has_value());
    EXPECT_EQ(parsed->accounts.size(), count);
    EXPECT_EQ(json::value_from(*parsed).at("accounts").as_array().size(), count);
  }

  const json::value empty = json::object{{"accounts", json::array{}}, {"updated_at_ms", rt::makeNumber(NOW)}};
  const auto parsedEmpty = ca::parseCodexAuthPool(empty);
  ASSERT(parsedEmpty.has_value());
  EXPECT(parsedEmpty->accounts.empty());

  auto legacy = account("legacy");
  json::value legacyJson = json::value_from(legacy);
  legacyJson.as_object().erase("disabled");
  const auto parsedLegacy = ca::parseCodexAuthPool(json::object{{"accounts", json::array{legacyJson}}, {"updated_at_ms", rt::makeNumber(NOW)}});
  ASSERT(parsedLegacy.has_value());
  EXPECT(!ca::codexAuthAccountDisabled(parsedLegacy->accounts.front()));

  auto disabled = account("disabled", true);
  const auto parsedDisabled = ca::parseCodexAuthPool(json::object{{"accounts", json::array{json::value_from(disabled)}}, {"updated_at_ms", rt::makeNumber(NOW)}});
  ASSERT(parsedDisabled.has_value());
  EXPECT(ca::codexAuthAccountDisabled(parsedDisabled->accounts.front()));
}

ASYNC_TEST("Codex subscription hot-swap supports zero through three accounts and prunes stale selections") {
  auto kv = std::make_shared<rt::MemoryKv>([] { return NOW; });

  AWAIT(emptyViews, sub::listCodexSubscriptionViews(kv, {}, NOW));
  EXPECT(emptyViews.empty());

  AWAIT(firstPool, sub::upsertCodexSubscription(kv, account("acct-a"), NOW + 1));
  EXPECT_EQ(firstPool.accounts.size(), std::size_t(1));
  AWAIT(one, sub::listCodexSubscriptionViews(kv, {}, NOW + 2));
  ASSERT_EQ(one.size(), std::size_t(1));
  ASSERT(one.front().active);
  EXPECT_EQ(one.front().state, sub::SubscriptionState::active);
  EXPECT_EQ(one.front().account_id, "acct-a");
  EXPECT_EQ(one.front().selection_id, sel::subscriptionSelectionId("codex", one.front().account_hash));
  EXPECT(!rt::includes(jsonText(one), "access-secret-acct-a"));
  EXPECT(!rt::includes(jsonText(one), "refresh-secret-acct-a"));
  EXPECT(rt::get(one.front().toJson(), "credential") == nullptr);

  AWAIT(secondPool, sub::upsertCodexSubscription(kv, account("acct-b"), NOW + 3));
  EXPECT_EQ(secondPool.accounts.size(), std::size_t(2));
  AWAIT(two, sub::listCodexSubscriptionViews(kv, {}, NOW + 4));
  ASSERT_EQ(two.size(), std::size_t(2));
  ASSERT(activeView(two) != nullptr);
  EXPECT_EQ(activeView(two)->account_id, "acct-a");
  EXPECT_EQ(countState(two, sub::SubscriptionState::standby), std::size_t(1));

  AWAIT(thirdPool, sub::upsertCodexSubscription(kv, account("acct-c"), NOW + 5));
  EXPECT_EQ(thirdPool.accounts.size(), std::size_t(3));
  AWAIT(three, sub::listCodexSubscriptionViews(kv, {}, NOW + 6));
  ASSERT_EQ(three.size(), std::size_t(3));
  EXPECT_EQ(activeView(three)->account_id, "acct-a");
  EXPECT_EQ(countState(three, sub::SubscriptionState::active), std::size_t(1));
  EXPECT_EQ(countState(three, sub::SubscriptionState::standby), std::size_t(2));
  EXPECT(!rt::includes(jsonText(three), "access-secret-"));
  EXPECT(!rt::includes(jsonText(three), "refresh-secret-"));

  EXPECT(co_await sub::activateCodexSubscription(kv, "acct-b", NOW + 7));
  AWAIT(afterActivate, sub::listCodexSubscriptionViews(kv, {}, NOW + 8));
  ASSERT(activeView(afterActivate) != nullptr);
  EXPECT_EQ(activeView(afterActivate)->account_id, "acct-b");
  AWAIT(activatedEntry, kv->get(uos::codex::routing_state::CODEX_ACTIVE_ACCOUNT_SELECTION_KV_KEY));
  const auto activated = uos::codex::routing_state::parseCodexActiveAccountSelection(activatedEntry.value.toJson());
  ASSERT(activated.has_value());
  EXPECT_EQ(activated->transition_reason, std::optional<std::string>("manual_activation"));

  AWAIT(hashA, sel::codexSubscriptionHash("acct-a"));
  AWAIT(hashB, sel::codexSubscriptionHash("acct-b"));
  AWAIT(stored, sel::storeProviderSelection(kv, std::vector<std::string>{"surplus", "codex:" + hashA, "codex:" + hashB}));
  ASSERT(stored.has_value());

  EXPECT(co_await sub::setCodexSubscriptionDisabled(kv, "acct-b", true, NOW + 9));
  AWAIT(afterDisable, sub::listCodexSubscriptionViews(kv, {}, NOW + 10));
  ASSERT_EQ(afterDisable.size(), std::size_t(3));
  ASSERT(activeView(afterDisable) != nullptr);
  EXPECT_EQ(activeView(afterDisable)->account_id, "acct-c");
  for (const auto& view : afterDisable) if (view.account_id == "acct-b") EXPECT_EQ(view.state, sub::SubscriptionState::disabled);

  AWAIT(poolEntry, kv->get(ca::CODEX_AUTH_POOL_KV_KEY, rt::KvGetOptions{.consistency = rt::KvConsistencyLevel::strong}));
  const auto parsedDisabledPool = ca::parseCodexAuthPool(poolEntry.value.toJson());
  ASSERT(parsedDisabledPool.has_value());
  ASSERT_EQ(parsedDisabledPool->accounts.size(), std::size_t(3));
  EXPECT(ca::codexAuthAccountDisabled(parsedDisabledPool->accounts[1]));

  EXPECT(co_await sub::removeCodexSubscription(kv, "acct-b", NOW + 11));
  AWAIT(afterRemove, sub::listCodexSubscriptionViews(kv, {}, NOW + 12));
  ASSERT_EQ(afterRemove.size(), std::size_t(2));
  EXPECT(std::none_of(afterRemove.begin(), afterRemove.end(), [](const sub::AccountView& view) { return view.account_id == "acct-b"; }));
  EXPECT_EQ(activeView(afterRemove)->account_id, "acct-c");

  AWAIT(selection, sel::loadProviderSelection(kv));
  ASSERT(selection.has_value());
  EXPECT(std::find(selection->provider_ids.begin(), selection->provider_ids.end(), "codex:" + hashB) == selection->provider_ids.end());
  EXPECT(std::find(selection->provider_ids.begin(), selection->provider_ids.end(), "codex:" + hashA) != selection->provider_ids.end());

  EXPECT(co_await sub::removeCodexSubscription(kv, "acct-a", NOW + 13));
  EXPECT(co_await sub::removeCodexSubscription(kv, "acct-c", NOW + 14));
  AWAIT(zero, sub::listCodexSubscriptionViews(kv, {}, NOW + 15));
  EXPECT(zero.empty());
  AWAIT(activeEntry, kv->get(uos::codex::routing_state::CODEX_ACTIVE_ACCOUNT_SELECTION_KV_KEY));
  EXPECT(activeEntry.value.isNull() || activeEntry.value.isUndefined());
  AWAIT(emptyPoolEntry, kv->get(ca::CODEX_AUTH_POOL_KV_KEY));
  const auto finalPool = ca::parseCodexAuthPool(emptyPoolEntry.value.toJson());
  ASSERT(finalPool.has_value());
  EXPECT(finalPool->accounts.empty());
  AWAIT(emptySelection, sel::loadProviderSelection(kv));
  ASSERT(emptySelection.has_value());
  EXPECT(std::none_of(emptySelection->provider_ids.begin(), emptySelection->provider_ids.end(),
                      [](const std::string& id) { return sel::isCodexSubscriptionSelectionId(id); }));
}

ASYNC_TEST("Codex subscription state precedence covers invalid, expired and exhausted routing") {
  auto kv = std::make_shared<rt::MemoryKv>([] { return NOW; });
  AWAIT(pool, sub::upsertCodexSubscription(kv, account("acct-state"), NOW + 1));
  ASSERT_EQ(pool.accounts.size(), std::size_t(1));

  rt::Promise<std::string> hashPromise(uos::utils::sha256Hex(std::string("uos_ai") + '\0' + "codex_routing_account" + '\0' + "acct-state"));
  const std::string routingHash = co_await hashPromise.wait();
  AWAIT(credentialHash, uos::utils::sha256Hex("acct-state" + std::string(1, '\0') + "access-secret-acct-state" + std::string(1, '\0') +
                                            "refresh-secret-acct-state"));
  uos::codex::routing_state::CodexAccountRoutingState routing;
  routing.updated_at_ms = NOW;
  uos::codex::routing_state::CodexRoutingSlot slot;
  slot.account_id_hash = routingHash;
  slot.credential_version = credentialHash;
  slot.invalid_credential_version = credentialHash;
  slot.generation = 0;
  routing.slots.push_back(slot);
  AWAIT(writing, kv->set(uos::codex::routing_state::CODEX_ACCOUNT_ROUTING_KV_KEY,
                         rt::KvValue(uos::codex::routing_state::toJson(routing))));
  (void)writing;
  AWAIT(invalidViews, sub::listCodexSubscriptionViews(kv, {}, NOW + 2));
  ASSERT_EQ(invalidViews.size(), std::size_t(1));
  EXPECT_EQ(invalidViews.front().state, sub::SubscriptionState::invalid);

  routing.slots[0].invalid_credential_version.reset();
  routing.slots[0].quota_blocked_until_ms = NOW + 60'000;
  routing.slots[0].quota_block_source = "body_resets_at";
  routing.updated_at_ms = NOW + 3;
  AWAIT(rewriting, kv->set(uos::codex::routing_state::CODEX_ACCOUNT_ROUTING_KV_KEY,
                           rt::KvValue(uos::codex::routing_state::toJson(routing))));
  (void)rewriting;
  AWAIT(exhaustedViews, sub::listCodexSubscriptionViews(kv, {}, NOW + 4));
  ASSERT_EQ(exhaustedViews.size(), std::size_t(1));
  EXPECT_EQ(exhaustedViews.front().state, sub::SubscriptionState::exhausted);
  EXPECT_EQ(exhaustedViews.front().retry_at_ms, std::optional<double>(NOW + 60'000));

  auto expiredKv = std::make_shared<rt::MemoryKv>([] { return NOW; });
  auto expired = account("acct-expired");
  expired.access_token = jwtLike(json::object{{"exp", rt::makeNumber((NOW / 1000) - 1)}});
  AWAIT(expiredPool, sub::upsertCodexSubscription(expiredKv, expired, NOW + 5));
  ASSERT_EQ(expiredPool.accounts.size(), std::size_t(1));
  AWAIT(expiredViews, sub::listCodexSubscriptionViews(expiredKv, {}, NOW + 6));
  ASSERT_EQ(expiredViews.size(), std::size_t(1));
  EXPECT_EQ(expiredViews.front().state, sub::SubscriptionState::expired);
}

TEST("dynamic capacity snapshots emit only configured Codex sources plus metered") {
  for (std::size_t count = 0; count <= 3; ++count) {
    json::array sources;
    for (std::size_t index = 0; index < count; ++index) sources.push_back(codexSource(static_cast<double>(index) + 1));
    sources.push_back(meteredSource());
    const json::value raw = json::object{{"snapshot_at_ms", rt::makeNumber(NOW)},
                                         {"stale_after_ms", rt::makeNumber(cc::PROVIDER_CAPACITY_SOURCE_STALE_MS)},
                                         {"sources", std::move(sources)}};
    const std::optional<cc::ProviderCapacitySnapshot> parsed = cap::readStoredSnapshot(rt::KvValue(raw));
    ASSERT(parsed.has_value());
    EXPECT_EQ(parsed->sources.size(), count + 1);
    EXPECT_EQ(codexSources(*parsed), count);
    const json::value encoded = json::value_from(*parsed);
    EXPECT_EQ(encoded.at("sources").as_array().size(), count + 1);
    std::vector<double> slots;
    for (const json::value& source : encoded.at("sources").as_array()) {
      if (rt::getString(source, "source") == std::optional<std::string_view>("codex")) slots.push_back(*rt::getNumber(source, "slot"));
    }
    ASSERT_EQ(slots.size(), count);
    for (std::size_t index = 0; index < count; ++index) EXPECT_EQ(slots[index], static_cast<double>(index) + 1);
    if (count == 0) EXPECT_EQ(rt::jsonStringify(encoded).find("not_configured"), std::string::npos);
  }

  const json::value third = json::value_from(cap::unavailableCodexSource(3, NOW));
  const auto parsedThird = cap::readStoredCodexSource(rt::KvValue(third), NOW);
  ASSERT(parsedThird.has_value());
  EXPECT_EQ(parsedThird->slot, 3);
}
