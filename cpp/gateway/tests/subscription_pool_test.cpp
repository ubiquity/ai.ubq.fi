// Links: tests/subscription_pool_test.cpp src/subscription/types.cpp src/subscription/lease.cpp src/provider/selection.cpp src/kv.cpp src/utils.cpp
// Standardized subscription-pool foundation: arbitrary-N roster, sticky serial
// selection, authoritative failover, hot-swap mutations, refresh leases and
// provider-neutral account selection ids.
#include "uos/provider/selection.hpp"
#include "uos/rt/clock.hpp"
#include "uos/rt/json.hpp"
#include "uos/rt/kv.hpp"
#include "uos/rt/test_async.hpp"
#include "uos/subscription/lease.hpp"
#include "uos/subscription/pool.hpp"
#include "uos/subscription/types.hpp"

#include <algorithm>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <variant>
#include <vector>

namespace rt = uos::rt;
namespace json = uos::json;
namespace sub = uos::subscription;
namespace sel = uos::provider::selection;
#define AWAIT(name, expression) auto name##Task = (expression); auto name = co_await std::move(name##Task)

namespace {
  struct TestCredential {
    std::string access_token;
  };

  struct TestAdapter {
    using Credential = TestCredential;
    using Account = sub::SubscriptionAccount<Credential>;

    std::unordered_map<std::string, sub::AccountStatus> statuses;
    std::unordered_map<std::string, std::optional<double>> expiries;

    sub::AccountStatus accountStatus(const Account& account, std::string_view, double) const {
      const auto found = statuses.find(account.account_hash);
      return found == statuses.end() ? sub::AccountStatus{} : found->second;
    }
    std::optional<double> expiresAtMs(const Account& account, double) const {
      const auto found = expiries.find(account.account_hash);
      return found == expiries.end() ? std::nullopt : found->second;
    }
    bool canRefresh(const Account& account) const { return !account.disabled && !account.credential_version.empty(); }
    std::optional<std::string> hint(const Account& account) const { return "hint:" + account.label; }
    std::optional<std::string> workspaceId(const Account& account) const { return "workspace:" + account.account_id; }
    std::optional<std::string> source(const Account& account) const { return account.credential.access_token.empty() ? std::nullopt : std::optional<std::string>("fixture"); }
  };

  constexpr double NOW = 1'800'000'000'000;

  std::string hashOf(char digit) { return std::string(64, digit); }

  TestAdapter::Account account(std::string hash, std::string id, std::string label = {}, bool disabled = false) {
    return TestAdapter::Account{
      .account_id = std::move(id),
      .account_hash = std::move(hash),
      .label = std::move(label),
      .credential_version = "v1",
      .credential = TestCredential{.access_token = "credential-secret-sentinel"},
      .revision = 1,
      .disabled = disabled,
      .updated_at_ms = NOW,
    };
  }

  const sub::SelectionOutcome* outcomeOf(const sub::SelectionResult& result) { return std::get_if<sub::SelectionOutcome>(&result); }

  void expectJson(const json::value& actual, const json::value& expected, const std::string& label, const char* file, int line) {
    if (!rt::deepEqual(actual, expected))
      rt::test::report(file, line, label + "\n      actual:   " + rt::jsonStringify(actual) + "\n      expected: " + rt::jsonStringify(expected), false);
  }
#define EXPECT_JSON(actual, expected, label) expectJson((actual), (expected), (label), __FILE__, __LINE__)

  json::value eligibilityJson(const sel::SubscriptionAccountEligibility& eligibility) {
    json::object out;
    std::visit([&out](const auto& arm) { out["kind"] = std::string(arm.kind); }, eligibility);
    if (const auto* only = std::get_if<sel::SubscriptionAccountEligibilityOnly>(&eligibility)) out["hashes"] = json::value_from(only->hashes);
    return json::value(std::move(out));
  }

  bool contains(const std::vector<std::string>& values, std::string_view value) {
    return std::find(values.begin(), values.end(), value) != values.end();
  }
}

TEST("subscription vocabulary and state precedence are deterministic") {
  EXPECT_EQ(sub::providerId(sub::SubscriptionProvider::codex), "codex");
  EXPECT_EQ(sub::providerId(sub::SubscriptionProvider::claude_code), "claude_code");
  EXPECT_EQ(sub::providerId(sub::SubscriptionProvider::gemini), "gemini");
  EXPECT_EQ(sub::parseSubscriptionProvider("gemini"), sub::SubscriptionProvider::gemini);
  EXPECT(!sub::parseSubscriptionProvider("openai"));
  EXPECT(sub::isSubscriptionProvider("claude_code"));
  EXPECT(!sub::isSubscriptionProvider("Codex"));
  EXPECT_EQ(sub::toStateString(sub::SubscriptionState::standby), "standby");
  EXPECT_EQ(sub::computeSubscriptionState(true, true, true, true, true), sub::SubscriptionState::disabled);
  EXPECT_EQ(sub::computeSubscriptionState(false, true, true, true, true), sub::SubscriptionState::invalid);
  EXPECT_EQ(sub::computeSubscriptionState(false, false, true, true, true), sub::SubscriptionState::expired);
  EXPECT_EQ(sub::computeSubscriptionState(false, false, false, true, true), sub::SubscriptionState::exhausted);
  EXPECT_EQ(sub::computeSubscriptionState(false, false, false, false, true), sub::SubscriptionState::active);
  EXPECT_EQ(sub::computeSubscriptionState(false, false, false, false, false), sub::SubscriptionState::standby);
}

TEST("account views are standardized and never expose the credential") {
  const sub::AccountView view{
    .provider = sub::SubscriptionProvider::gemini,
    .account_id = "account-1",
    .account_hash = hashOf('a'),
    .selection_id = "gemini:" + hashOf('a'),
    .label = "Gemini account",
    .hint = "signed in",
    .state = sub::SubscriptionState::active,
    .active = true,
    .disabled = false,
    .can_refresh = true,
    .updated_at_ms = NOW,
    .expires_at_ms = NOW + 60'000,
    .retry_at_ms = std::nullopt,
    .reason = std::nullopt,
    .workspace_id = "workspace-1",
    .source = "oauth",
  };
  const json::value encoded = view.toJson();
  EXPECT_EQ(rt::getString(encoded, "provider"), "gemini");
  EXPECT_EQ(rt::getString(encoded, "selection_id"), "gemini:" + hashOf('a'));
  EXPECT_EQ(rt::getString(encoded, "state"), "active");
  EXPECT_EQ(rt::getBool(encoded, "active"), true);
  EXPECT_EQ(rt::getNumber(encoded, "expires_at_ms"), std::optional<double>(NOW + 60'000));
  EXPECT(!rt::includes(rt::jsonStringify(encoded), "credential-secret-sentinel"));
  EXPECT(rt::get(encoded, "credential") == nullptr);
}

TEST("zero, one, two and three-account pools select without fixed slots") {
  sub::SubscriptionPool<TestAdapter> empty;
  EXPECT(std::holds_alternative<sub::NoAccounts>(empty.select({}, "model", NOW)));

  const std::string first = hashOf('a'), second = hashOf('b'), third = hashOf('c');
  empty.addOrUpdate(account(first, "one", "First"), NOW);
  EXPECT_EQ(empty.roster().accounts.size(), std::size_t(1));
  const sub::SelectionResult single = empty.select({first}, "model", NOW);
  const sub::SelectionOutcome* singleOutcome = outcomeOf(single);
  ASSERT(singleOutcome != nullptr);
  EXPECT_EQ(singleOutcome->account_hash, first);
  EXPECT(!singleOutcome->transitioned);
  EXPECT_EQ(singleOutcome->active.active_generation, std::uint64_t(1));

  sub::SubscriptionPool<TestAdapter> pool(sub::SubscriptionProvider::codex, TestAdapter{});
  pool.addOrUpdate(account(first, "one", "First"), NOW);
  pool.addOrUpdate(account(second, "two", "Second"), NOW);
  pool.addOrUpdate(account(third, "three", "Third"), NOW);
  EXPECT_EQ(pool.roster().accounts.size(), std::size_t(3));
  const sub::SelectionResult firstResult = pool.select({first, second, third}, "model", NOW);
  const sub::SelectionOutcome* firstSelection = outcomeOf(firstResult);
  ASSERT(firstSelection != nullptr);
  EXPECT_EQ(firstSelection->account_hash, first);
  EXPECT(!firstSelection->transitioned);
  const sub::SelectionResult secondResult = pool.select({third, second, first}, "model", NOW + 1);
  const sub::SelectionOutcome* secondSelection = outcomeOf(secondResult);
  ASSERT(secondSelection != nullptr);
  EXPECT_EQ(secondSelection->account_hash, first);
  EXPECT(!secondSelection->transitioned);
  EXPECT_EQ(secondSelection->active.active_generation, std::uint64_t(1));
}

TEST("reordering a roster never moves a valid active account") {
  const std::string first = hashOf('a'), second = hashOf('b'), third = hashOf('c');
  sub::SubscriptionPool<TestAdapter> pool;
  pool.addOrUpdate(account(first, "one"), NOW);
  pool.addOrUpdate(account(second, "two"), NOW);
  pool.addOrUpdate(account(third, "three"), NOW);
  const std::uint64_t generation = pool.roster().active_generation;
  auto reordered = pool.roster();
  std::reverse(reordered.accounts.begin(), reordered.accounts.end());
  pool.replaceRoster(std::move(reordered), NOW + 10);
  const sub::SelectionResult reorderedResult = pool.select({first, second, third}, "model", NOW + 11);
  const sub::SelectionOutcome* selection = outcomeOf(reorderedResult);
  ASSERT(selection != nullptr);
  EXPECT_EQ(selection->account_hash, first);
  EXPECT(!selection->transitioned);
  EXPECT_EQ(selection->active.active_generation, generation);
}

TEST("hot-swap add, update, activate, disable and remove preserve one active pointer") {
  const std::string first = hashOf('a'), second = hashOf('b');
  sub::SubscriptionPool<TestAdapter> pool;
  EXPECT(pool.addOrUpdate(account(first, "one", "First"), NOW));
  EXPECT(pool.addOrUpdate(account(second, "two", "Second"), NOW));
  EXPECT_EQ(pool.roster().active_account_hash, first);
  const std::uint64_t beforeUpdate = pool.roster().generation;
  EXPECT(!pool.addOrUpdate(account(first, "one", "First renamed"), NOW + 1));
  EXPECT_EQ(pool.roster().accounts.size(), std::size_t(2));
  EXPECT(pool.roster().generation > beforeUpdate);
  EXPECT_EQ(pool.roster().accounts.front().label, "First renamed");

  EXPECT(pool.activate("two", NOW + 2));
  EXPECT_EQ(pool.roster().active_account_hash, second);
  EXPECT_EQ(pool.roster().active_transition_reason, "manual_activation");
  EXPECT(!pool.activate("missing", NOW + 2));

  EXPECT(pool.setEnabled(second, false, NOW + 3));
  EXPECT_EQ(pool.roster().active_account_hash, first);
  EXPECT_EQ(pool.roster().active_transition_reason, "account_disabled");
  EXPECT(!pool.activate(second, NOW + 3));
  EXPECT(pool.setEnabled(second, true, NOW + 4));
  EXPECT_EQ(pool.roster().active_account_hash, first);

  EXPECT(pool.remove(first, NOW + 5));
  EXPECT_EQ(pool.roster().active_account_hash, second);
  EXPECT_EQ(pool.roster().active_transition_reason, "account_removed_or_replaced");
  EXPECT(pool.remove(second, NOW + 6));
  EXPECT(pool.roster().accounts.empty());
  EXPECT(!pool.roster().active_account_hash);
  EXPECT(std::holds_alternative<sub::NoAccounts>(pool.select({}, "model", NOW + 7)));
}

TEST("replacing the active hash promotes the first enabled sibling") {
  const std::string first = hashOf('a'), replacement = hashOf('d'), second = hashOf('b');
  sub::SubscriptionPool<TestAdapter> pool;
  pool.addOrUpdate(account(first, "one"), NOW);
  pool.addOrUpdate(account(second, "two"), NOW);
  pool.addOrUpdate(account(replacement, "one", "replacement"), NOW + 1);
  EXPECT_EQ(pool.roster().accounts.size(), std::size_t(2));
  EXPECT_EQ(pool.roster().active_account_hash, replacement);
  EXPECT_EQ(pool.roster().active_transition_reason, "account_removed_or_replaced");
}

TEST("authoritative exhausted, invalid, expired and disabled states fail over") {
  const std::string first = hashOf('a'), second = hashOf('b');
  const std::vector<std::pair<sub::SubscriptionState, std::string>> cases{
    {sub::SubscriptionState::exhausted, "exhausted"},
    {sub::SubscriptionState::invalid, "invalid"},
    {sub::SubscriptionState::expired, "expired"},
    {sub::SubscriptionState::disabled, "disabled"},
  };
  for (const auto& [state, reason] : cases) {
    TestAdapter adapter;
    adapter.statuses[first] = sub::AccountStatus{.state = state, .retry_at_ms = NOW + 5'000, .reason = reason};
    sub::SubscriptionPool<TestAdapter> pool(sub::SubscriptionProvider::codex, adapter);
    pool.addOrUpdate(account(first, "one"), NOW);
    pool.addOrUpdate(account(second, "two"), NOW);
    const sub::SelectionResult selectionResult = pool.select({first, second}, "model", NOW + 1);
    const sub::SelectionOutcome* selection = outcomeOf(selectionResult);
    ASSERT(selection != nullptr);
    EXPECT_EQ(selection->account_hash, second);
    EXPECT(selection->transitioned);
    EXPECT_EQ(pool.roster().active_transition_reason, reason);
    EXPECT_EQ(selection->active.active_generation, std::uint64_t(2));
  }
}

TEST("all exhausted returns the earliest retry and unavailable states stay distinct") {
  const std::string first = hashOf('a'), second = hashOf('b');
  TestAdapter exhausted;
  exhausted.statuses[first] = sub::AccountStatus{.state = sub::SubscriptionState::exhausted, .retry_at_ms = NOW + 9'000};
  exhausted.statuses[second] = sub::AccountStatus{.state = sub::SubscriptionState::exhausted, .retry_at_ms = NOW + 2'000};
  sub::SubscriptionPool<TestAdapter> pool(sub::SubscriptionProvider::codex, exhausted);
  pool.addOrUpdate(account(first, "one"), NOW);
  pool.addOrUpdate(account(second, "two"), NOW);
  const sub::SelectionResult result = pool.select({first, second}, "model", NOW + 1);
  const sub::AllExhausted* allExhausted = std::get_if<sub::AllExhausted>(&result);
  ASSERT(allExhausted != nullptr);
  EXPECT_EQ(allExhausted->earliest_retry_at_ms, std::optional<double>(NOW + 2'000));

  TestAdapter unavailable;
  unavailable.statuses[first] = sub::AccountStatus{.state = sub::SubscriptionState::invalid};
  unavailable.statuses[second] = sub::AccountStatus{.state = sub::SubscriptionState::expired};
  sub::SubscriptionPool<TestAdapter> blocked(sub::SubscriptionProvider::codex, unavailable);
  blocked.addOrUpdate(account(first, "one"), NOW);
  blocked.addOrUpdate(account(second, "two"), NOW);
  const sub::SelectionResult blockedResult = blocked.select({first, second}, "model", NOW + 1);
  const sub::AllUnavailable* allUnavailable = std::get_if<sub::AllUnavailable>(&blockedResult);
  ASSERT(allUnavailable != nullptr);
  EXPECT_EQ(allUnavailable->reason, std::optional<std::string>("all_accounts_unavailable"));
  EXPECT(std::holds_alternative<sub::ModelUnavailable>(blocked.select({hashOf('f')}, "unknown-model", NOW + 1)));
}

TEST("pool views expose adapter metadata and the computed active state") {
  const std::string first = hashOf('a');
  TestAdapter adapter;
  adapter.expiries[first] = NOW + 120'000;
  sub::SubscriptionPool<TestAdapter> pool(sub::SubscriptionProvider::claude_code, adapter);
  pool.addOrUpdate(account(first, "one", "Claude one"), NOW);
  const std::vector<sub::AccountView> views = pool.views(NOW + 1);
  ASSERT(views.size() == 1);
  EXPECT_EQ(views.front().provider, sub::SubscriptionProvider::claude_code);
  EXPECT_EQ(views.front().selection_id, "claude_code:" + first);
  EXPECT_EQ(views.front().state, sub::SubscriptionState::active);
  EXPECT(views.front().active);
  EXPECT(views.front().can_refresh);
  EXPECT_EQ(views.front().hint, std::optional<std::string>("hint:Claude one"));
  EXPECT_EQ(views.front().workspace_id, std::optional<std::string>("workspace:one"));
  EXPECT_EQ(views.front().source, std::optional<std::string>("fixture"));
  EXPECT_EQ(views.front().expires_at_ms, std::optional<double>(NOW + 120'000));
  EXPECT(!rt::includes(rt::jsonStringify(views.front().toJson()), "credential-secret-sentinel"));
  pool.setEnabled(first, false, NOW + 2);
  const std::vector<sub::AccountView> disabledViews = pool.views(NOW + 3);
  ASSERT(disabledViews.size() == 1);
  EXPECT_EQ(disabledViews.front().state, sub::SubscriptionState::disabled);
  EXPECT(disabledViews.front().disabled);
  EXPECT(!disabledViews.front().can_refresh);
}

TEST("generalized selection ids cover codex, claude_code and gemini") {
  const std::string first = hashOf('a'), second = hashOf('b'), third = hashOf('c');
  const std::string codex = sel::subscriptionSelectionId("codex", first);
  const std::string claude = sel::subscriptionSelectionId("claude_code", second);
  const std::string gemini = sel::subscriptionSelectionId("gemini", third);
  EXPECT_EQ(codex, "codex:" + first);
  EXPECT_EQ(claude, "claude_code:" + second);
  EXPECT_EQ(gemini, "gemini:" + third);
  EXPECT_EQ(sel::codexSubscriptionSelectionId(first), codex);
  EXPECT_EQ(sel::parseSubscriptionSelectionId(claude), (std::pair<std::string, std::string>{"claude_code", second}));
  EXPECT_EQ(sel::parseSubscriptionSelectionId(gemini), (std::pair<std::string, std::string>{"gemini", third}));
  EXPECT(!sel::parseSubscriptionSelectionId("openai:" + first));
  EXPECT(!sel::parseSubscriptionSelectionId("gemini:" + std::string(64, 'A')));
  EXPECT(!sel::parseSubscriptionSelectionId("gemini:" + std::string(63, 'a')));
  EXPECT(sel::isProviderSelectionId(codex));
  EXPECT(sel::isProviderSelectionId(claude));
  EXPECT(sel::isProviderSelectionId(gemini));
  EXPECT(!sel::isProviderSelectionId(std::string_view("unknown:" + first)));
  EXPECT_EQ(sel::codexSubscriptionHashFromSelectionId(codex), std::optional<std::string>(first));
  EXPECT(!sel::codexSubscriptionHashFromSelectionId(claude));
}

TEST("provider umbrellas, enablement and eligibility generalize across subscriptions") {
  const std::string first = hashOf('a'), second = hashOf('b'), third = hashOf('c');
  const std::string codex = sel::subscriptionSelectionId("codex", first);
  const std::string claude = sel::subscriptionSelectionId("claude_code", second);
  const std::string gemini = sel::subscriptionSelectionId("gemini", third);
  const sel::ProviderSelection narrowed{{codex, gemini}, 1};
  EXPECT(sel::isProviderEnabled("codex", narrowed));
  EXPECT(sel::isProviderEnabled("gemini", narrowed));
  EXPECT(!sel::isProviderEnabled("claude_code", narrowed));
  EXPECT(!sel::isProviderEnabled("surplus", narrowed));
  EXPECT_JSON(eligibilityJson(sel::subscriptionAccountEligibility(narrowed, "codex")), (json::object{{"kind", "only"}, {"hashes", json::array{first}}}), "codex account eligibility");
  EXPECT_JSON(eligibilityJson(sel::subscriptionAccountEligibility(narrowed, "gemini")), (json::object{{"kind", "only"}, {"hashes", json::array{third}}}), "gemini account eligibility");
  EXPECT_JSON(eligibilityJson(sel::subscriptionAccountEligibility(narrowed, "claude_code")), (json::object{{"kind", "none"}}), "claude account eligibility");
  EXPECT_JSON(eligibilityJson(sel::codexAccountEligibility(narrowed)), (json::object{{"kind", "only"}, {"hashes", json::array{first}}}), "codex compatibility alias");

  EXPECT_EQ(sel::normalizeSelectedProviderIds(json::array{gemini, "gemini", claude, codex}), (std::vector<std::string>{"gemini", codex, claude}));
  EXPECT_EQ(sel::normalizeSelectedProviderIds(json::array{gemini, "gemini", claude, "claude_code", codex, "codex"}),
            (std::vector<std::string>{"codex", "claude_code", "gemini"}));
  EXPECT_EQ(sel::normalizeSelectedProviderIds(json::array{gemini, "surplus", codex}), (std::vector<std::string>{"surplus", codex, gemini}));
}

TEST("stale subscription ids are pruned only for the named provider") {
  const std::string first = hashOf('a'), second = hashOf('b'), third = hashOf('c');
  const std::string liveCodex = sel::subscriptionSelectionId("codex", first);
  const std::string staleCodex = sel::subscriptionSelectionId("codex", second);
  const std::string liveGemini = sel::subscriptionSelectionId("gemini", third);
  const std::vector<std::string> selected{liveCodex, staleCodex, liveGemini, "surplus", "codex", "gemini"};
  const std::vector<std::string> pruned = sel::pruneStaleSubscriptionSelectionIds(selected, "codex", {first});
  EXPECT_EQ(pruned, (std::vector<std::string>{liveCodex, liveGemini, "surplus", "codex", "gemini"}));
  EXPECT(contains(pruned, liveGemini));
}

ASYNC_TEST("refresh leases claim by CAS, block contention, reclaim expiry and require the owner") {
  double now = NOW;
  const auto kv = std::make_shared<rt::MemoryKv>([&now] { return now; });
  const std::string hash = hashOf('a');
  const rt::KvKey key = sub::refreshLeaseKey(sub::SubscriptionProvider::codex, hash);
  EXPECT_EQ(key.size(), std::size_t(5));

  AWAIT(first, sub::claimRefreshLease(kv, key, "owner-a", "v1", now, 100));
  EXPECT(first);
  AWAIT(contended, sub::claimRefreshLease(kv, key, "owner-b", "v1", now + 50, 100));
  EXPECT(!contended);
  now += 101;
  AWAIT(reclaimed, sub::claimRefreshLease(kv, key, "owner-b", "v2", now, 100));
  EXPECT(reclaimed);
  AWAIT(wrongOwner, sub::releaseRefreshLease(kv, key, "owner-a"));
  EXPECT(!wrongOwner);
  AWAIT(released, sub::releaseRefreshLease(kv, key, "owner-b"));
  EXPECT(released);
  AWAIT(afterRelease, kv->get(key));
  EXPECT(!afterRelease.versionstamp);

  const rt::KvKey custom = sub::refreshLeaseKey(rt::KvKey{std::string_view("uos_ai"), std::string_view("codex_auth_refresh"), std::string_view("v1")}, hash);
  EXPECT_EQ(custom.size(), std::size_t(4));
  AWAIT(customClaim, sub::claimRefreshLease(kv, custom, "codex-owner", "v3", now, 100));
  EXPECT(customClaim);
}
