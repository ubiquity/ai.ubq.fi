// Standardized Claude Code subscription adapter: zero/one/two/three accounts,
// sticky activation, disable promotion, hot-swap removal, selection pruning,
// exact-provider narrowing, proof states and secret-free AccountViews.
#include "uos/provider/claude_code_accounts.hpp"
#include "uos/provider/claude_code_credentials.hpp"
#include "uos/provider/claude_code_quota.hpp"
#include "uos/provider/selection.hpp"
#include "uos/rt/clock.hpp"
#include "uos/rt/env.hpp"
#include "uos/rt/json.hpp"
#include "uos/rt/kv.hpp"
#include "uos/rt/test_async.hpp"
#include "uos/subscription/claude_code.hpp"
#include "uos/subscription/types.hpp"

#include <algorithm>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace {
  namespace rt = uos::rt;
  namespace json = uos::json;
  namespace accounts = uos::provider::claude_code_accounts;
  namespace credentials = uos::provider::claude_code_credentials;
  namespace quota = uos::provider::claude_code_quota;
  namespace selection = uos::provider::selection;
  namespace subscription = uos::subscription;
  namespace claude = uos::subscription::claude_code;
  using Binding = accounts::ClaudeCodeAccountBinding;

  constexpr double NOW = 1'800'000'000'000;
  const std::string MODEL = "claude-fixture-model";

  uos::provider::claude_code::ClaudeCodeEnvLookup noEnvironment() {
    return [](const std::string&) { return std::optional<std::string>(); };
  }

  struct Fixture {
    std::shared_ptr<rt::MemoryKv> kv = std::make_shared<rt::MemoryKv>([] { return NOW; });
    const uos::provider::claude_code::ClaudeCodeEnvLookup env = noEnvironment();

    rt::Task<Binding> create(std::string secret, std::string label, bool activate = false, std::optional<bool> disabled = std::nullopt) {
      accounts::AccountUpdate input;
      input.createNew = true;
      input.activate = activate;
      input.disabled = disabled;
      input.credential = credentials::ClaudeCodeResolvedCredential{
        .kind = "oauth",
        .secret = std::move(secret),
        .hint = "configured",
        .label = std::move(label),
        .source = "kv",
        .updated_at_ms = NOW,
      };
      return claude::upsertClaudeSubscription(kv, std::move(input), env);
    }

    rt::Task<accounts::ClaudeCodeAccountStore> store() { return accounts::loadClaudeCodeAccountStore(kv, env); }
    rt::Task<std::vector<subscription::AccountView>> views() { return claude::listClaudeSubscriptionViews(kv, env, NOW + 1); }
  };

  std::string viewsJson(const std::vector<subscription::AccountView>& views) {
    json::array rows;
    for (const subscription::AccountView& view : views) rows.push_back(view.toJson());
    return rt::jsonStringify(json::value(std::move(rows)));
  }

  const subscription::AccountView* findView(const std::vector<subscription::AccountView>& views, const std::string& account_id) {
    const auto found = std::find_if(views.begin(), views.end(), [&](const subscription::AccountView& view) { return view.account_id == account_id; });
    return found == views.end() ? nullptr : &*found;
  }

  rt::Task<bool> recordProof(std::shared_ptr<rt::Kv> kv, Binding account, bool auth_invalid, bool exhausted) {
    quota::QuotaOutcome input;
    input.binding = std::move(account);
    input.model_id = MODEL;
    input.response_status = auth_invalid ? 401 : 429;
    input.response_observed_at_ms = NOW;
    input.nowMs = NOW;
    input.auth_invalid = auth_invalid;
    if (exhausted) input.exhaustion = quota::ClaudeCodeQuotaExhaustion{"5h", NOW + 3'600'000};
    auto recording = quota::recordClaudeCodeQuotaOutcome(std::move(kv), std::move(input));
    const auto recorded = co_await std::move(recording);
    co_return recorded.has_value();
  }
}

#define AWAIT(name, expression) auto name##Task = (expression); auto name = co_await std::move(name##Task)

ASYNC_TEST("Claude adapter: zero accounts stays a valid clean tombstone") {
  Fixture f;
  AWAIT(initial, f.views());
  EXPECT(initial.empty());
  AWAIT(removed, claude::removeClaudeSubscription(f.kv));
  EXPECT(!removed);
  AWAIT(store, f.store());
  EXPECT(store.accounts.empty());
  EXPECT(!store.active_account_id);
  EXPECT_EQ(store.active_generation, std::uint64_t(0));
  AWAIT(entry, f.kv->get(accounts::CLAUDE_CODE_ACCOUNTS_KEY));
  EXPECT(!entry.value.isNull());
  AWAIT(clean, f.views());
  EXPECT(clean.empty());
}

ASYNC_TEST("Claude adapter: one account is active with a stable standardized view") {
  Fixture f;
  AWAIT(first, f.create("sk-ant-oat-first-secret", "First"));
  AWAIT(views, f.views());
  ASSERT(views.size() == 1);
  const subscription::AccountView& view = views.front();
  EXPECT_EQ(view.provider, subscription::SubscriptionProvider::claude_code);
  EXPECT_EQ(view.state, subscription::SubscriptionState::active);
  EXPECT(view.active);
  EXPECT(!view.disabled);
  EXPECT_EQ(view.label, "First");
  EXPECT_EQ(view.source, std::optional<std::string>("kv"));
  AWAIT(hash, selection::codexSubscriptionHash(first.account_id));
  EXPECT_EQ(view.account_hash, hash);
  EXPECT_EQ(view.selection_id, selection::subscriptionSelectionId("claude_code", hash));
  AWAIT(store, f.store());
  EXPECT_EQ(store.active_account_id, std::optional<std::string>(first.account_id));
  EXPECT_EQ(store.active_generation, std::uint64_t(1));
  EXPECT_EQ(store.active_transition_reason, "first_configured");
  EXPECT(!rt::includes(viewsJson(views), "sk-ant-oat-first-secret"));
  EXPECT(!rt::includes(viewsJson(views), "credential"));
}

ASYNC_TEST("Claude adapter: two accounts stick, activate, disable-promote, prune and clear") {
  Fixture f;
  AWAIT(first, f.create("sk-ant-oat-first-secret", "First"));
  AWAIT(second, f.create("sk-ant-oat-second-secret", "Second"));
  AWAIT(hashFirst, selection::codexSubscriptionHash(first.account_id));
  AWAIT(hashSecond, selection::codexSubscriptionHash(second.account_id));

  AWAIT(initial, f.views());
  ASSERT(initial.size() == 2);
  EXPECT_EQ(initial[0].state, subscription::SubscriptionState::active);
  EXPECT_EQ(initial[1].state, subscription::SubscriptionState::standby);
  EXPECT(!rt::includes(viewsJson(initial), "sk-ant-oat-first-secret"));
  EXPECT(!rt::includes(viewsJson(initial), "sk-ant-oat-second-secret"));

  const std::string narrowedId = selection::subscriptionSelectionId("claude_code", hashSecond);
  const std::string geminiId = selection::subscriptionSelectionId("gemini", std::string(64, 'a'));
  const std::vector<std::string> stored = {narrowedId, geminiId};
  AWAIT(storedSelection, selection::storeProviderSelection(f.kv, stored));
  ASSERT(storedSelection);
  const auto eligibility = selection::subscriptionAccountEligibility(storedSelection, "claude_code");
  EXPECT(!claude::claudeSubscriptionAccountEligible(eligibility, hashFirst, false));
  EXPECT(claude::claudeSubscriptionAccountEligible(eligibility, hashSecond, false));
  EXPECT(!claude::claudeSubscriptionAccountEligible(eligibility, hashSecond, true));
  const auto all = selection::subscriptionAccountEligibility(selection::ProviderSelection{{"claude_code"}, NOW}, "claude_code");
  EXPECT(claude::claudeSubscriptionAccountEligible(all, hashFirst, false));
  EXPECT(!claude::claudeSubscriptionAccountEligible(all, hashFirst, true));

  AWAIT(activated, claude::activateClaudeSubscription(f.kv, second.account_id));
  EXPECT(activated);
  AWAIT(afterActivate, f.store());
  EXPECT_EQ(afterActivate.active_account_id, std::optional<std::string>(second.account_id));
  EXPECT_EQ(afterActivate.active_generation, std::uint64_t(2));
  EXPECT_EQ(afterActivate.active_transition_reason, "admin_selection");
  AWAIT(selectedViews, f.views());
  ASSERT(findView(selectedViews, second.account_id));
  EXPECT_EQ(findView(selectedViews, second.account_id)->state, subscription::SubscriptionState::active);
  EXPECT_EQ(findView(selectedViews, first.account_id)->state, subscription::SubscriptionState::standby);

  AWAIT(disabled, claude::setClaudeSubscriptionDisabled(f.kv, second.account_id, true));
  EXPECT(disabled);
  AWAIT(afterDisable, f.store());
  EXPECT_EQ(afterDisable.active_account_id, std::optional<std::string>(first.account_id));
  EXPECT_EQ(afterDisable.active_generation, std::uint64_t(3));
  EXPECT_EQ(afterDisable.active_transition_reason, "account_disabled");
  AWAIT(disabledViews, f.views());
  ASSERT(findView(disabledViews, second.account_id));
  EXPECT_EQ(findView(disabledViews, second.account_id)->state, subscription::SubscriptionState::disabled);
  EXPECT(findView(disabledViews, second.account_id)->disabled);

  const std::string liveFirst = selection::subscriptionSelectionId("claude_code", hashFirst);
  const std::vector<std::string> beforeRemoval = {liveFirst, narrowedId, geminiId};
  AWAIT(reselected, selection::storeProviderSelection(f.kv, beforeRemoval));
  EXPECT(reselected);

  AWAIT(removedSecond, claude::removeClaudeSubscription(f.kv, second.account_id));
  EXPECT(removedSecond);
  AWAIT(afterSecondRemoval, f.store());
  ASSERT(afterSecondRemoval.accounts.size() == 1);
  EXPECT_EQ(afterSecondRemoval.accounts.front().account_id, first.account_id);
  EXPECT_EQ(afterSecondRemoval.active_account_id, std::optional<std::string>(first.account_id));
  EXPECT_EQ(afterSecondRemoval.active_generation, std::uint64_t(3));
  AWAIT(pruned, selection::loadProviderSelection(f.kv));
  ASSERT(pruned);
  EXPECT(std::find(pruned->provider_ids.begin(), pruned->provider_ids.end(), narrowedId) == pruned->provider_ids.end());
  EXPECT(std::find(pruned->provider_ids.begin(), pruned->provider_ids.end(), liveFirst) != pruned->provider_ids.end());
  EXPECT(std::find(pruned->provider_ids.begin(), pruned->provider_ids.end(), geminiId) != pruned->provider_ids.end());

  AWAIT(removedFirst, claude::removeClaudeSubscription(f.kv, first.account_id));
  EXPECT(removedFirst);
  AWAIT(emptyStore, f.store());
  EXPECT(emptyStore.accounts.empty());
  EXPECT(!emptyStore.active_account_id);
  EXPECT_EQ(emptyStore.active_generation, std::uint64_t(4));
  EXPECT_EQ(emptyStore.active_transition_reason, "account_removed");
  AWAIT(emptyViews, f.views());
  EXPECT(emptyViews.empty());
  AWAIT(finalSelection, selection::loadProviderSelection(f.kv));
  ASSERT(finalSelection);
  EXPECT(std::find(finalSelection->provider_ids.begin(), finalSelection->provider_ids.end(), liveFirst) == finalSelection->provider_ids.end());
  EXPECT(std::find(finalSelection->provider_ids.begin(), finalSelection->provider_ids.end(), geminiId) != finalSelection->provider_ids.end());
}

ASYNC_TEST("Claude adapter: three accounts preserve one enabled active pointer") {
  Fixture f;
  AWAIT(first, f.create("sk-ant-oat-a", "A"));
  AWAIT(second, f.create("sk-ant-oat-b", "B"));
  AWAIT(third, f.create("sk-ant-oat-c", "C"));
  AWAIT(initial, f.store());
  EXPECT_EQ(initial.accounts.size(), std::size_t(3));
  EXPECT_EQ(initial.active_account_id, std::optional<std::string>(first.account_id));
  EXPECT_EQ(initial.active_generation, std::uint64_t(1));

  AWAIT(disableFirst, claude::setClaudeSubscriptionDisabled(f.kv, first.account_id, true));
  EXPECT(disableFirst);
  AWAIT(secondActive, f.store());
  EXPECT_EQ(secondActive.active_account_id, std::optional<std::string>(second.account_id));
  EXPECT_EQ(secondActive.active_generation, std::uint64_t(2));
  AWAIT(disableSecond, claude::setClaudeSubscriptionDisabled(f.kv, second.account_id, true));
  EXPECT(disableSecond);
  AWAIT(thirdActive, f.store());
  EXPECT_EQ(thirdActive.active_account_id, std::optional<std::string>(third.account_id));
  EXPECT_EQ(thirdActive.active_generation, std::uint64_t(3));
  AWAIT(disableThird, claude::setClaudeSubscriptionDisabled(f.kv, third.account_id, true));
  EXPECT(disableThird);
  AWAIT(noActive, f.store());
  EXPECT(!noActive.active_account_id);
  EXPECT_EQ(noActive.active_generation, std::uint64_t(4));
  EXPECT(std::all_of(noActive.accounts.begin(), noActive.accounts.end(), [](const auto& account) { return account.disabled; }));
  AWAIT(disabledActivation, claude::activateClaudeSubscription(f.kv, first.account_id));
  EXPECT(!disabledActivation);

  AWAIT(enableFirst, claude::setClaudeSubscriptionDisabled(f.kv, first.account_id, false));
  EXPECT(enableFirst);
  AWAIT(firstActive, f.store());
  EXPECT_EQ(firstActive.active_account_id, std::optional<std::string>(first.account_id));
  EXPECT_EQ(firstActive.active_generation, std::uint64_t(5));
  EXPECT_EQ(firstActive.active_transition_reason, "account_enabled");

  AWAIT(enableThird, claude::setClaudeSubscriptionDisabled(f.kv, third.account_id, false));
  EXPECT(enableThird);
  AWAIT(stillFirst, f.store());
  EXPECT_EQ(stillFirst.active_account_id, std::optional<std::string>(first.account_id));
  EXPECT_EQ(stillFirst.active_generation, std::uint64_t(5));
  AWAIT(activateThird, claude::activateClaudeSubscription(f.kv, third.account_id));
  EXPECT(activateThird);
  AWAIT(thirdSelected, f.views());
  ASSERT(findView(thirdSelected, third.account_id));
  EXPECT_EQ(findView(thirdSelected, first.account_id)->state, subscription::SubscriptionState::standby);
  EXPECT_EQ(findView(thirdSelected, second.account_id)->state, subscription::SubscriptionState::disabled);
  EXPECT_EQ(findView(thirdSelected, third.account_id)->state, subscription::SubscriptionState::active);
}

ASYNC_TEST("Claude adapter: auth-invalid and quota proofs map to standardized states") {
  Fixture f;
  AWAIT(first, f.create("sk-ant-oat-invalid", "Invalid"));
  AWAIT(second, f.create("sk-ant-oat-exhausted", "Exhausted"));
  AWAIT(invalidRecorded, recordProof(f.kv, first, true, false));
  EXPECT(invalidRecorded);
  AWAIT(exhaustedRecorded, recordProof(f.kv, second, false, true));
  EXPECT(exhaustedRecorded);
  AWAIT(views, f.views());
  ASSERT(views.size() >= 2);
  const subscription::AccountView* invalid = findView(views, first.account_id);
  const subscription::AccountView* exhausted = findView(views, second.account_id);
  ASSERT(invalid != nullptr);
  ASSERT(exhausted != nullptr);
  EXPECT_EQ(invalid->state, subscription::SubscriptionState::invalid);
  EXPECT_EQ(invalid->reason, std::optional<std::string>("auth_invalid"));
  EXPECT_EQ(exhausted->state, subscription::SubscriptionState::exhausted);
  EXPECT_EQ(exhausted->reason, std::optional<std::string>("quota_exhausted"));
  EXPECT_EQ(exhausted->retry_at_ms,
            std::optional<double>(NOW + 3'600'000 + quota::CLAUDE_CODE_RESET_MARGIN_MS));

  AWAIT(disabled, claude::setClaudeSubscriptionDisabled(f.kv, first.account_id, true));
  EXPECT(disabled);
  AWAIT(disabledViews, f.views());
  const subscription::AccountView* disabledInvalid = findView(disabledViews, first.account_id);
  ASSERT(disabledInvalid != nullptr);
  EXPECT_EQ(disabledInvalid->state, subscription::SubscriptionState::disabled);
  EXPECT_EQ(disabledInvalid->reason, std::optional<std::string>("disabled"));
  EXPECT(!rt::includes(viewsJson(disabledViews), "sk-ant-oat-invalid"));
  EXPECT(!rt::includes(viewsJson(disabledViews), "sk-ant-oat-exhausted"));
}
