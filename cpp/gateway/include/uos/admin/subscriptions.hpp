#pragma once
// Unified admin surface for the provider subscription pools. Reads project the
// secret-free AccountView; mutations delegate to each provider's existing pool
// and validation path so the legacy admin routes keep the same state.
#include "uos/rt/async.hpp"
#include "uos/rt/http.hpp"
#include "uos/rt/kv.hpp"
#include "uos/subscription/types.hpp"

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace uos::admin::subscriptions {
  struct ProviderState {
    subscription::SubscriptionProvider provider = subscription::SubscriptionProvider::codex;
    std::vector<subscription::AccountView> accounts;
    std::optional<std::string> active_account_hash{};
    std::uint64_t generation = 0;
  };

  /** Every provider object is present, including a valid zero-account pool. */
  rt::Task<std::vector<ProviderState>> loadProviderStates(std::shared_ptr<rt::Kv> kv, double now_ms);
  rt::Task<std::vector<ProviderState>> loadProviderStates(std::shared_ptr<rt::Kv> kv);

  /** Compact picker rows: provider:hash id, label, state and active flag. */
  json::array selectionRows(const ProviderState& state);

  rt::Task<rt::Response> handleAdminSubscriptions();
  rt::Task<rt::Response> handleAdminSubscriptionsAdd(rt::Request req, std::string provider_id);
  rt::Task<rt::Response> handleAdminSubscriptionsDelete(std::string provider_id, std::string account_id);
  rt::Task<rt::Response> handleAdminSubscriptionsActivate(std::string provider_id, std::string account_id);
  rt::Task<rt::Response> handleAdminSubscriptionsEnabled(rt::Request req, std::string provider_id, std::string account_id);
  rt::Task<rt::Response> handleAdminSubscriptionsRefresh(rt::Request req, std::string provider_id, std::string account_id);
}
