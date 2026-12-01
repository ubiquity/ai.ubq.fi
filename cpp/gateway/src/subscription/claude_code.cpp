#include "uos/subscription/claude_code.hpp"

#include "uos/provider/claude_code_quota.hpp"
#include "uos/rt/clock.hpp"

#include <algorithm>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace uos::subscription::claude_code {
  namespace accounts = provider::claude_code_accounts;
  namespace quota = provider::claude_code_quota;
  namespace selection = provider::selection;

  rt::Task<std::vector<AccountView>> listClaudeSubscriptionViews(std::shared_ptr<rt::Kv> kv, provider::claude_code::ClaudeCodeEnvLookup env,
                                                                 double now_ms) {
    const accounts::ClaudeCodeAccountStore store = co_await accounts::loadClaudeCodeAccountStore(kv, std::move(env));
    std::vector<AccountView> views;
    views.reserve(store.accounts.size());
    for (const accounts::ClaudeCodeAccountBinding& account : store.accounts) {
      rt::Promise<std::string> hashing(selection::codexSubscriptionHash(account.account_id));
      const std::string account_hash = co_await hashing.wait();
      rt::Promise<std::optional<quota::ClaudeCodeQuotaState>> loading(quota::loadClaudeCodeQuotaState(
        kv, std::optional<accounts::ClaudeCodeAccountBinding>(account)));
      const std::optional<quota::ClaudeCodeQuotaState> quota_state = co_await loading.wait();

      bool invalid = false;
      bool exhausted = false;
      std::optional<double> retry_at_ms;
      if (quota_state && quota_state->pool_proofs) {
        for (const quota::ClaudeCodePoolProof* proof : quota_state->pool_proofs->values()) {
          if (proof->evidence_generation != account.evidence_generation || proof->observed_at_ms > now_ms || proof->expires_at_ms <= now_ms) continue;
          if (proof->kind == "auth_invalid") invalid = true;
          if (proof->kind == "quota_exhausted") {
            exhausted = true;
            if (!retry_at_ms || proof->expires_at_ms < *retry_at_ms) retry_at_ms = proof->expires_at_ms;
          }
        }
      }

      const bool active = store.active_account_id == std::optional<std::string>(account.account_id) && !account.disabled;
      const SubscriptionState state = computeSubscriptionState(account.disabled, invalid, false, exhausted, active);
      std::optional<std::string> reason;
      if (account.disabled) reason = "disabled";
      else if (invalid) reason = "auth_invalid";
      else if (exhausted) reason = "quota_exhausted";
      std::optional<std::string> hint;
      if (!account.credential.hint.empty()) hint = account.credential.hint;
      views.push_back(AccountView{
        .provider = SubscriptionProvider::claude_code,
        .account_id = account.account_id,
        .account_hash = account_hash,
        .selection_id = selection::subscriptionSelectionId("claude_code", account_hash),
        .label = account.credential.label.value_or(std::string()),
        .hint = std::move(hint),
        .state = state,
        .active = active,
        .disabled = account.disabled,
        .can_refresh = false,
        .updated_at_ms = account.credential.updated_at_ms.value_or(store.updated_at_ms),
        .expires_at_ms = std::nullopt,
        .retry_at_ms = std::move(retry_at_ms),
        .reason = std::move(reason),
        .workspace_id = account.workspace ? std::optional<std::string>(account.workspace->id) : std::nullopt,
        .source = account.credential.source,
      });
    }
    co_return views;
  }

  rt::Task<std::vector<AccountView>> listClaudeSubscriptionViews(std::shared_ptr<rt::Kv> kv, double now_ms) {
    return listClaudeSubscriptionViews(std::move(kv), provider::claude_code::ClaudeCodeEnvLookup(), now_ms);
  }

  rt::Task<accounts::ClaudeCodeAccountBinding> upsertClaudeSubscription(std::shared_ptr<rt::Kv> kv, accounts::AccountUpdate input,
                                                                        provider::claude_code::ClaudeCodeEnvLookup env) {
    return accounts::updateClaudeCodeAccount(std::move(kv), std::move(input), std::move(env));
  }

  rt::Task<accounts::ClaudeCodeAccountBinding> upsertClaudeSubscription(std::shared_ptr<rt::Kv> kv, accounts::AccountUpdate input) {
    return upsertClaudeSubscription(std::move(kv), std::move(input), provider::claude_code::ClaudeCodeEnvLookup());
  }

  rt::Task<bool> removeClaudeSubscription(std::shared_ptr<rt::Kv> kv, std::optional<std::string> account_id) {
    return accounts::removeClaudeCodeAccount(std::move(kv), std::move(account_id));
  }

  rt::Task<bool> activateClaudeSubscription(std::shared_ptr<rt::Kv> kv, std::string account_id) {
    return accounts::selectClaudeCodeAccount(std::move(kv), std::move(account_id));
  }

  rt::Task<bool> setClaudeSubscriptionDisabled(std::shared_ptr<rt::Kv> kv, std::string account_id, bool disabled) {
    return accounts::setClaudeCodeAccountDisabled(std::move(kv), std::move(account_id), disabled);
  }
}
