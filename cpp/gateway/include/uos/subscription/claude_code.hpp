#pragma once
// Standardized Claude Code subscription adapter. The durable roster keeps the
// provider's v1 schema; this layer projects it onto the shared AccountView and
// SubscriptionState vocabulary without ever exposing the stored credential.
#include "uos/provider/claude_code_accounts.hpp"
#include "uos/provider/selection.hpp"
#include "uos/rt/async.hpp"
#include "uos/rt/kv.hpp"
#include "uos/subscription/types.hpp"

#include <algorithm>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace uos::subscription::claude_code {
  /**
   * The one account-filter rule shared by routing and the adapter tests. The
   * provider umbrella admits every enabled account; an exact provider:hash set
   * admits exactly those hashes; a selection with no Claude Code entry admits
   * none. A disabled account is never eligible, even when explicitly selected.
   */
  inline bool claudeSubscriptionAccountEligible(const provider::selection::SubscriptionAccountEligibility& eligibility,
                                                std::string_view account_hash, bool disabled) {
    if (disabled) return false;
    if (const auto* only = std::get_if<provider::selection::SubscriptionAccountEligibilityOnly>(&eligibility))
      return std::find(only->hashes.begin(), only->hashes.end(), account_hash) != only->hashes.end();
    return std::holds_alternative<provider::selection::SubscriptionAccountEligibilityAll>(eligibility);
  }

  /** Secret-free, roster-ordered views with the exact per-account selection ids. */
  rt::Task<std::vector<AccountView>> listClaudeSubscriptionViews(std::shared_ptr<rt::Kv> kv, provider::claude_code::ClaudeCodeEnvLookup env, double now_ms);
  rt::Task<std::vector<AccountView>> listClaudeSubscriptionViews(std::shared_ptr<rt::Kv> kv, double now_ms);

  /** Create or update one account; input.disabled sets the operator pause. */
  rt::Task<provider::claude_code_accounts::ClaudeCodeAccountBinding> upsertClaudeSubscription(
    std::shared_ptr<rt::Kv> kv, provider::claude_code_accounts::AccountUpdate input, provider::claude_code::ClaudeCodeEnvLookup env);
  rt::Task<provider::claude_code_accounts::ClaudeCodeAccountBinding> upsertClaudeSubscription(
    std::shared_ptr<rt::Kv> kv, provider::claude_code_accounts::AccountUpdate input);

  /** Remove an account and prune its stale claude_code:<hash> provider selection. */
  rt::Task<bool> removeClaudeSubscription(std::shared_ptr<rt::Kv> kv, std::optional<std::string> account_id = std::nullopt);

  /** Make one enabled account sticky-active. */
  rt::Task<bool> activateClaudeSubscription(std::shared_ptr<rt::Kv> kv, std::string account_id);

  /** Pause or resume one account, promoting an enabled sibling when needed. */
  rt::Task<bool> setClaudeSubscriptionDisabled(std::shared_ptr<rt::Kv> kv, std::string account_id, bool disabled);
}
