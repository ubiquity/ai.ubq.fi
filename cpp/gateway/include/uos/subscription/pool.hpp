#pragma once
// One standardized, arbitrary-N subscription pool. The adapter owns provider
// credentials and status observation; this class owns only roster ordering,
// sticky serial selection, active-generation fencing and secret-free views.
#include "uos/provider/selection.hpp"
#include "uos/rt/clock.hpp"
#include "uos/subscription/types.hpp"

#include <algorithm>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <optional>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

namespace uos::subscription {
  namespace detail {
    template <class> struct AlwaysFalse : std::false_type {};

    template <class Adapter>
    AccountStatus adapterStatus(const Adapter& adapter, const SubscriptionAccount<typename Adapter::Credential>& account, std::string_view model,
                                double now_ms) {
      if constexpr (requires {
                      { adapter.accountStatus(account, model, now_ms) } -> std::convertible_to<AccountStatus>;
                    })
        return adapter.accountStatus(account, model, now_ms);
      else if constexpr (requires {
                           { adapter.status(account, model, now_ms) } -> std::convertible_to<AccountStatus>;
                         })
        return adapter.status(account, model, now_ms);
      else
        static_assert(AlwaysFalse<Adapter>::value, "SubscriptionPool adapter must provide accountStatus(account, model, now_ms)");
    }

    template <class Adapter>
    std::optional<double> adapterExpiresAtMs(const Adapter& adapter, const SubscriptionAccount<typename Adapter::Credential>& account, double now_ms) {
      if constexpr (requires {
                      { adapter.expiresAtMs(account, now_ms) } -> std::convertible_to<std::optional<double>>;
                    })
        return adapter.expiresAtMs(account, now_ms);
      else
        return std::nullopt;
    }

    template <class Adapter> bool adapterCanRefresh(const Adapter& adapter, const SubscriptionAccount<typename Adapter::Credential>& account) {
      if constexpr (requires {
                      { adapter.canRefresh(account) } -> std::convertible_to<bool>;
                    })
        return adapter.canRefresh(account);
      else
        return false;
    }

    template <class Adapter>
    std::optional<std::string> adapterHint(const Adapter& adapter, const SubscriptionAccount<typename Adapter::Credential>& account) {
      if constexpr (requires {
                      { adapter.hint(account) } -> std::convertible_to<std::optional<std::string>>;
                    })
        return adapter.hint(account);
      else
        return std::nullopt;
    }

    template <class Adapter>
    std::optional<std::string> adapterWorkspaceId(const Adapter& adapter, const SubscriptionAccount<typename Adapter::Credential>& account) {
      if constexpr (requires {
                      { adapter.workspaceId(account) } -> std::convertible_to<std::optional<std::string>>;
                    })
        return adapter.workspaceId(account);
      else
        return std::nullopt;
    }

    template <class Adapter>
    std::optional<std::string> adapterSource(const Adapter& adapter, const SubscriptionAccount<typename Adapter::Credential>& account) {
      if constexpr (requires {
                      { adapter.source(account) } -> std::convertible_to<std::optional<std::string>>;
                    })
        return adapter.source(account);
      else
        return std::nullopt;
    }

    inline std::string versionstampFor(std::uint64_t generation, std::uint64_t activeGeneration) {
      std::uint64_t value = (generation << 20U) ^ activeGeneration;
      std::string text(20, '0');
      constexpr char HEX[] = "0123456789abcdef";
      for (std::size_t index = text.size(); index > 0; --index) {
        text[index - 1] = HEX[value & 0x0fU];
        value >>= 4U;
      }
      return text;
    }
  }

  /**
   * `Adapter` must expose `Credential` and accountStatus(account, model, now_ms).
   * It may additionally expose expiresAtMs(account, now_ms), canRefresh(account),
   * hint(account), workspaceId(account) and source(account) for AccountView.
   */
  template <class Adapter>
  class SubscriptionPool {
  public:
    using Credential = typename Adapter::Credential;
    using Account = SubscriptionAccount<Credential>;
    using Roster = SubscriptionRoster<Credential>;

    explicit SubscriptionPool(SubscriptionProvider provider = SubscriptionProvider::codex, Adapter adapter = {})
        : provider_(provider), adapter_(std::move(adapter)) {
      roster_.provider = provider_;
    }

    SubscriptionProvider provider() const noexcept { return provider_; }
    const Adapter& adapter() const noexcept { return adapter_; }
    Adapter& adapter() noexcept { return adapter_; }
    const Roster& roster() const noexcept { return roster_; }

    /**
     * Install a roster loaded from durable storage. Account order is preserved;
     * an absent, removed or disabled active account promotes the first enabled
     * sibling. A valid active hash is never moved by reordering.
     */
    void replaceRoster(Roster roster, double now_ms = rt::dateNow()) {
      roster_ = std::move(roster);
      provider_ = roster_.provider;
      const bool activeUsable = roster_.active_account_hash.has_value() && activeAccountUsable(*roster_.active_account_hash);
      if (roster_.accounts.empty()) {
        if (roster_.active_account_hash) {
          roster_.active_account_hash.reset();
          roster_.active_transition_reason = "account_removed_or_replaced";
          markActiveMutation(now_ms);
        }
      } else if (!activeUsable) {
        promoteFirstEnabled(roster_.active_account_hash ? "account_removed_or_replaced" : "initial_activation", now_ms);
      }
    }

    /** Insert a new account or replace the one with the same hash or account id. Returns true when inserted. */
    bool addOrUpdate(Account account, double now_ms = rt::dateNow()) {
      if (account.account_hash.empty()) return false;
      const bool wasEmpty = roster_.accounts.empty();
      const std::optional<std::size_t> existing = accountIndex(account.account_hash);
      const std::optional<std::size_t> byId = account.account_id.empty() ? std::nullopt : accountIndex(account.account_id);
      const std::optional<std::size_t> index = existing ? existing : byId;
      bool activeReplaced = false;
      if (index) {
        const std::string previousHash = roster_.accounts[*index].account_hash;
        roster_.accounts[*index] = std::move(account);
        if (roster_.active_account_hash && *roster_.active_account_hash == previousHash &&
            roster_.accounts[*index].account_hash != previousHash)
          activeReplaced = true;
        markRosterMutation(now_ms);
      } else {
        roster_.accounts.push_back(std::move(account));
        markRosterMutation(now_ms);
      }
      if (activeReplaced) {
        promoteFirstEnabled("account_removed_or_replaced", now_ms);
      } else if (!roster_.active_account_hash || !activeAccountUsable(*roster_.active_account_hash)) {
        promoteFirstEnabled(wasEmpty ? "initial_activation" : "account_removed_or_replaced", now_ms);
      }
      return !index.has_value();
    }

    /** Remove by account hash or account id. Returns true when an account was removed. */
    bool remove(std::string_view account_id_or_hash, double now_ms = rt::dateNow()) {
      const std::optional<std::size_t> index = accountIndex(account_id_or_hash);
      if (!index) return false;
      const std::string removedHash = roster_.accounts[*index].account_hash;
      roster_.accounts.erase(roster_.accounts.begin() + static_cast<std::ptrdiff_t>(*index));
      markRosterMutation(now_ms);
      if (roster_.active_account_hash && *roster_.active_account_hash == removedHash) promoteFirstEnabled("account_removed_or_replaced", now_ms);
      return true;
    }

    /** Manually select an enabled account. Returns false when the target is absent or disabled. */
    bool activate(std::string_view account_id_or_hash, double now_ms = rt::dateNow()) {
      const std::optional<std::size_t> index = accountIndex(account_id_or_hash);
      if (!index || roster_.accounts[*index].disabled) return false;
      roster_.active_account_hash = roster_.accounts[*index].account_hash;
      roster_.active_transition_reason = "manual_activation";
      markActiveMutation(now_ms);
      return true;
    }

    /** Enable or disable one account. Returns false when the target is absent or already in that state. */
    bool setEnabled(std::string_view account_id_or_hash, bool enabled, double now_ms = rt::dateNow()) {
      const std::optional<std::size_t> index = accountIndex(account_id_or_hash);
      if (!index || roster_.accounts[*index].disabled == !enabled) return false;
      const std::string changedHash = roster_.accounts[*index].account_hash;
      roster_.accounts[*index].disabled = !enabled;
      markRosterMutation(now_ms);
      if (!enabled && roster_.active_account_hash && *roster_.active_account_hash == changedHash) {
        promoteFirstEnabled("account_disabled", now_ms);
      } else if (enabled && (!roster_.active_account_hash || !activeAccountUsable(*roster_.active_account_hash))) {
        promoteFirstEnabled("account_enabled", now_ms);
      }
      return true;
    }

    /**
     * Sticky serial selection. The current active account remains selected while
     * it is eligible and usable. A move occurs only for an authoritative state
     * or because the account is not in the caller's eligible set.
     */
    SelectionResult select(const std::vector<std::string>& eligible_hashes, std::string_view model, double now_ms) {
      try {
        if (roster_.accounts.empty()) return NoAccounts{};
        const auto eligible = [&eligible_hashes](std::string_view hash) {
          return std::find(eligible_hashes.begin(), eligible_hashes.end(), hash) != eligible_hashes.end();
        };

        std::string reason;
        if (const Account* active = activeAccount()) {
          const Evaluation current = evaluate(*active, model, now_ms, true);
          const bool isEligible = eligible(active->account_hash);
          if (isEligible && (current.state == SubscriptionState::active || current.state == SubscriptionState::standby))
            return outcome(*active, false);
          reason = transitionReason(current.state, isEligible);
        } else if (roster_.active_account_hash) {
          reason = "account_removed_or_replaced";
        } else {
          reason = "initial_activation";
        }

        for (const Account& candidate : roster_.accounts) {
          if (!eligible(candidate.account_hash)) continue;
          const Evaluation evaluated = evaluate(candidate, model, now_ms, false);
          if (evaluated.state != SubscriptionState::standby) continue;
          roster_.active_account_hash = candidate.account_hash;
          roster_.active_transition_reason = reason;
          markActiveMutation(now_ms);
          return outcome(candidate, true);
        }

        bool anyKnown = false;
        std::size_t exhaustedCount = 0, disabledCount = 0, invalidCount = 0, expiredCount = 0;
        std::optional<double> earliestRetry;
        for (const Account& account : roster_.accounts) {
          if (!eligible(account.account_hash)) continue;
          anyKnown = true;
          const Evaluation evaluated = evaluate(account, model, now_ms, false);
          switch (evaluated.state) {
            case SubscriptionState::exhausted:
              ++exhaustedCount;
              if (evaluated.status.retry_at_ms && (!earliestRetry || *evaluated.status.retry_at_ms < *earliestRetry))
                earliestRetry = evaluated.status.retry_at_ms;
              break;
            case SubscriptionState::disabled: ++disabledCount; break;
            case SubscriptionState::invalid: ++invalidCount; break;
            case SubscriptionState::expired: ++expiredCount; break;
            case SubscriptionState::active:
            case SubscriptionState::standby: break;
          }
        }
        if (!anyKnown) return ModelUnavailable{.model = std::string(model)};
        if (exhaustedCount > 0 && disabledCount == 0 && invalidCount == 0 && expiredCount == 0) return AllExhausted{.earliest_retry_at_ms = earliestRetry};
        if (exhaustedCount == 0) {
          if (disabledCount > 0 && invalidCount == 0 && expiredCount == 0) return AllUnavailable{.reason = "all_accounts_disabled"};
          if (invalidCount > 0 && disabledCount == 0 && expiredCount == 0) return AllUnavailable{.reason = "all_accounts_invalid"};
          if (expiredCount > 0 && disabledCount == 0 && invalidCount == 0) return AllUnavailable{.reason = "all_accounts_expired"};
        }
        return AllUnavailable{.reason = "all_accounts_unavailable"};
      } catch (const std::exception& error) {
        return RoutingUnavailable{.reason = error.what()};
      } catch (...) {
        return RoutingUnavailable{.reason = "subscription routing status failed"};
      }
    }

    std::optional<ActiveSelection> currentActiveSelection() const {
      const Account* active = activeAccount();
      if (!active) return std::nullopt;
      return activeSelection(*active);
    }

    AccountView view(const Account& account, double now_ms = rt::dateNow()) const {
      const AccountStatus status = detail::adapterStatus(adapter_, account, std::string_view{}, now_ms);
      const bool active = roster_.active_account_hash && *roster_.active_account_hash == account.account_hash;
      const bool disabled = account.disabled || status.state == SubscriptionState::disabled;
      const SubscriptionState state = computeSubscriptionState(disabled, status.state == SubscriptionState::invalid,
                                                               status.state == SubscriptionState::expired, status.state == SubscriptionState::exhausted, active);
      std::optional<std::string> hint = detail::adapterHint(adapter_, account);
      if (!hint) hint = status.reason;
      return AccountView{
        .provider = provider_,
        .account_id = account.account_id,
        .account_hash = account.account_hash,
        .selection_id = provider::selection::subscriptionSelectionId(providerId(provider_), account.account_hash),
        .label = account.label,
        .hint = std::move(hint),
        .state = state,
        .active = active,
        .disabled = disabled,
        .can_refresh = !disabled && detail::adapterCanRefresh(adapter_, account),
        .updated_at_ms = account.updated_at_ms,
        .expires_at_ms = detail::adapterExpiresAtMs(adapter_, account, now_ms),
        .retry_at_ms = status.retry_at_ms,
        .reason = status.reason,
        .workspace_id = detail::adapterWorkspaceId(adapter_, account),
        .source = detail::adapterSource(adapter_, account),
      };
    }

    std::vector<AccountView> views(double now_ms = rt::dateNow()) const {
      std::vector<AccountView> result;
      result.reserve(roster_.accounts.size());
      for (const Account& account : roster_.accounts) result.push_back(view(account, now_ms));
      return result;
    }

  private:
    struct Evaluation {
      AccountStatus status;
      SubscriptionState state = SubscriptionState::standby;
    };

    const Account* activeAccount() const {
      if (!roster_.active_account_hash) return nullptr;
      const std::optional<std::size_t> index = accountIndex(*roster_.active_account_hash);
      return index ? &roster_.accounts[*index] : nullptr;
    }

    bool activeAccountUsable(std::string_view hash) const {
      const std::optional<std::size_t> index = accountIndex(hash);
      return index && !roster_.accounts[*index].disabled;
    }

    std::optional<std::size_t> accountIndex(std::string_view account_id_or_hash) const {
      for (std::size_t index = 0; index < roster_.accounts.size(); ++index) {
        const Account& account = roster_.accounts[index];
        if (!account_id_or_hash.empty() && (account.account_hash == account_id_or_hash || account.account_id == account_id_or_hash)) return index;
      }
      return std::nullopt;
    }

    Evaluation evaluate(const Account& account, std::string_view model, double now_ms, bool isActive) const {
      const AccountStatus status = detail::adapterStatus(adapter_, account, model, now_ms);
      const bool isDisabled = account.disabled || status.state == SubscriptionState::disabled;
      return Evaluation{
        .status = status,
        .state = computeSubscriptionState(isDisabled, status.state == SubscriptionState::invalid, status.state == SubscriptionState::expired,
                                          status.state == SubscriptionState::exhausted, isActive),
      };
    }

    void promoteFirstEnabled(std::string_view reason, double now_ms) {
      const auto first = std::find_if(roster_.accounts.begin(), roster_.accounts.end(), [](const Account& account) { return !account.disabled; });
      if (first == roster_.accounts.end())
        roster_.active_account_hash.reset();
      else
        roster_.active_account_hash = first->account_hash;
      roster_.active_transition_reason = std::string(reason);
      markActiveMutation(now_ms);
    }

    void markRosterMutation(double now_ms) {
      ++roster_.generation;
      roster_.updated_at_ms = now_ms;
      roster_.versionstamp = detail::versionstampFor(roster_.generation, roster_.active_generation);
    }

    void markActiveMutation(double now_ms) {
      ++roster_.active_generation;
      roster_.updated_at_ms = now_ms;
      roster_.versionstamp = detail::versionstampFor(roster_.generation, roster_.active_generation);
    }

    static std::string transitionReason(SubscriptionState state, bool eligible) {
      switch (state) {
        case SubscriptionState::disabled: return "disabled";
        case SubscriptionState::invalid: return "invalid";
        case SubscriptionState::expired: return "expired";
        case SubscriptionState::exhausted: return "exhausted";
        case SubscriptionState::active:
        case SubscriptionState::standby: break;
      }
      return eligible ? "routing_unavailable" : "account_not_eligible";
    }

    ActiveSelection activeSelection(const Account& account) const {
      ActiveSelection active{
        .account_hash = account.account_hash,
        .credential_version = account.credential_version,
        .roster_versionstamp = roster_.versionstamp,
        .roster_generation = roster_.generation,
        .active_generation = roster_.active_generation,
      };
      if (!roster_.active_transition_reason.empty()) active.transition_reason = roster_.active_transition_reason;
      return active;
    }

    SelectionOutcome outcome(const Account& account, bool transitioned) const {
      return SelectionOutcome{
        .account_id = account.account_id,
        .account_hash = account.account_hash,
        .active = activeSelection(account),
        .transitioned = transitioned,
      };
    }

    SubscriptionProvider provider_ = SubscriptionProvider::codex;
    Adapter adapter_;
    Roster roster_{};
  };
}
