#include "uos/subscription/types.hpp"

#include "uos/rt/number.hpp"

#include <utility>

namespace uos::subscription {
  std::string_view toStateString(SubscriptionState state) noexcept {
    switch (state) {
      case SubscriptionState::active: return "active";
      case SubscriptionState::standby: return "standby";
      case SubscriptionState::exhausted: return "exhausted";
      case SubscriptionState::invalid: return "invalid";
      case SubscriptionState::expired: return "expired";
      case SubscriptionState::disabled: return "disabled";
    }
    return "standby";
  }

  SubscriptionState computeSubscriptionState(bool disabled, bool invalid, bool expired, bool exhausted, bool is_active) noexcept {
    if (disabled) return SubscriptionState::disabled;
    if (invalid) return SubscriptionState::invalid;
    if (expired) return SubscriptionState::expired;
    if (exhausted) return SubscriptionState::exhausted;
    return is_active ? SubscriptionState::active : SubscriptionState::standby;
  }

  namespace {
    json::value optionalString(const std::optional<std::string>& value) { return value ? json::value(*value) : json::value(nullptr); }
    json::value optionalNumber(const std::optional<double>& value) { return value ? rt::makeNumber(*value) : json::value(nullptr); }
  }

  json::value AccountStatus::toJson() const {
    json::object out;
    out["state"] = std::string(toStateString(state));
    out["retry_at_ms"] = optionalNumber(retry_at_ms);
    out["reason"] = optionalString(reason);
    out["scope"] = optionalString(scope);
    return json::value(std::move(out));
  }

  json::value AccountView::toJson() const {
    json::object out;
    out["provider"] = std::string(providerId(provider));
    out["account_id"] = account_id;
    out["account_hash"] = account_hash;
    out["selection_id"] = selection_id;
    out["label"] = label;
    out["hint"] = optionalString(hint);
    out["state"] = std::string(toStateString(state));
    out["active"] = active;
    out["disabled"] = disabled;
    out["can_refresh"] = can_refresh;
    out["updated_at_ms"] = rt::makeNumber(updated_at_ms);
    out["expires_at_ms"] = optionalNumber(expires_at_ms);
    out["retry_at_ms"] = optionalNumber(retry_at_ms);
    out["reason"] = optionalString(reason);
    out["workspace_id"] = optionalString(workspace_id);
    out["source"] = optionalString(source);
    return json::value(std::move(out));
  }
}
