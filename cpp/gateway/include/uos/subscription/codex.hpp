#pragma once
// Standardized Codex subscription adapter over the durable auth pool. Account
// views are secret-free projections; mutations preserve the one global active
// account and write the existing routing fences rather than a parallel state.
#include "uos/codex/auth.hpp"
#include "uos/provider/selection.hpp"
#include "uos/rt/async.hpp"
#include "uos/rt/kv.hpp"
#include "uos/subscription/types.hpp"
#include "uos/types.hpp"

#include <cstddef>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace uos::subscription {
  /** Caller-supplied fallback used by local/follower paths when no KV pool exists. */
  struct CodexSubscriptionEnv {
    std::optional<::uos::types::CodexAuthPoolState> fallback_pool{};
  };

  /**
   * Codex status observation for SubscriptionPool. Routing slots are matched by
   * the same salted account hash the durable active row uses; the public
   * AccountView keeps the unsalted provider-selection hash.
   */
  struct CodexAdapter {
    using Credential = ::uos::types::CodexAuthState;
    using Account = SubscriptionAccount<Credential>;

    std::unordered_map<std::string, AccountStatus> statuses;
    std::unordered_map<std::string, std::optional<double>> expiries;
    std::unordered_map<std::string, std::string> sources;

    AccountStatus accountStatus(const Account& account, std::string_view model, double now_ms) const;
    std::optional<double> expiresAtMs(const Account& account, double now_ms) const;
    bool canRefresh(const Account& account) const;
    std::optional<std::string> hint(const Account& account) const;
    std::optional<std::string> source(const Account& account) const;
  };

  class CodexSubscriptionService {
  public:
    explicit CodexSubscriptionService(std::shared_ptr<rt::Kv> kv) : kv_(std::move(kv)) {}

    [[nodiscard]] rt::Task<std::vector<AccountView>> list(CodexSubscriptionEnv env, double now_ms) const;
    [[nodiscard]] rt::Task<::uos::types::CodexAuthPoolState> upsert(::uos::types::CodexAuthState auth, double now_ms) const;
    [[nodiscard]] rt::Task<bool> remove(std::string_view account_id_or_hash, double now_ms) const;
    [[nodiscard]] rt::Task<bool> activate(std::string_view account_id_or_hash, double now_ms) const;
    [[nodiscard]] rt::Task<bool> setDisabled(std::string_view account_id_or_hash, bool disabled, double now_ms) const;

  private:
    std::shared_ptr<rt::Kv> kv_;
  };

  /** List every configured Codex account, including a valid empty pool. */
  [[nodiscard]] rt::Task<std::vector<AccountView>> listCodexSubscriptionViews(std::shared_ptr<rt::Kv> kv, CodexSubscriptionEnv env, double now_ms);

  /** Add or rotate one account without restarting the gateway. */
  [[nodiscard]] rt::Task<::uos::types::CodexAuthPoolState> upsertCodexSubscription(std::shared_ptr<rt::Kv> kv, ::uos::types::CodexAuthState auth_state,
                                                                                  double now_ms);

  /** Remove one account, promote a sibling if it was active, and prune its selection id. */
  [[nodiscard]] rt::Task<bool> removeCodexSubscription(std::shared_ptr<rt::Kv> kv, std::string_view account_id_or_hash, double now_ms);

  /** Manually activate one enabled account. */
  [[nodiscard]] rt::Task<bool> activateCodexSubscription(std::shared_ptr<rt::Kv> kv, std::string_view account_id_or_hash, double now_ms);

  /** Disable or enable one account without losing its credential record. */
  [[nodiscard]] rt::Task<bool> setCodexSubscriptionDisabled(std::shared_ptr<rt::Kv> kv, std::string_view account_id_or_hash, bool disabled, double now_ms);
}
