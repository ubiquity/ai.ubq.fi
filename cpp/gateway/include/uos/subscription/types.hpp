#pragma once
// Standardized subscription-pool vocabulary shared by Codex, Claude Code and
// Gemini/Antigravity. Credentials stay in the adapter's Account record; the
// AccountView is the secret-free projection used by admin and UI code.
#include "uos/rt/json.hpp"
#include "uos/rt/prelude.hpp"

#include <array>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

namespace uos::subscription {
  // ── Provider and state vocabulary ────────────────────────────────────────────

  enum class SubscriptionProvider : std::uint8_t { codex, claude_code, gemini };

  inline constexpr std::array<std::string_view, 3> SUBSCRIPTION_PROVIDER_IDS = {"codex", "claude_code", "gemini"};

  constexpr std::string_view providerId(SubscriptionProvider provider) noexcept {
    switch (provider) {
      case SubscriptionProvider::codex: return "codex";
      case SubscriptionProvider::claude_code: return "claude_code";
      case SubscriptionProvider::gemini: return "gemini";
    }
    return {};
  }

  constexpr std::optional<SubscriptionProvider> parseSubscriptionProvider(std::string_view id) noexcept {
    if (id == "codex") return SubscriptionProvider::codex;
    if (id == "claude_code") return SubscriptionProvider::claude_code;
    if (id == "gemini") return SubscriptionProvider::gemini;
    return std::nullopt;
  }

  constexpr bool isSubscriptionProvider(std::string_view id) noexcept { return parseSubscriptionProvider(id).has_value(); }

  enum class SubscriptionState : std::uint8_t { active, standby, exhausted, invalid, expired, disabled };

  std::string_view toStateString(SubscriptionState state) noexcept;

  /**
   * One deterministic state from the independent facts an adapter observes.
   * Precedence is disabled > invalid > expired > exhausted > active > standby.
   * The active flag never outranks an authoritative failure.
   */
  SubscriptionState computeSubscriptionState(bool disabled, bool invalid, bool expired, bool exhausted, bool is_active) noexcept;

  // ── Adapter status and secret-free admin projection ─────────────────────────

  struct AccountStatus {
    SubscriptionState state = SubscriptionState::standby;
    std::optional<double> retry_at_ms{};
    std::optional<std::string> reason{};
    std::optional<std::string> scope{};

    json::value toJson() const;
  };

  struct AccountView {
    SubscriptionProvider provider = SubscriptionProvider::codex;
    std::string account_id;
    std::string account_hash;
    std::string selection_id;
    std::string label;
    std::optional<std::string> hint{};
    SubscriptionState state = SubscriptionState::standby;
    bool active = false;
    bool disabled = false;
    bool can_refresh = false;
    double updated_at_ms = 0;
    std::optional<double> expires_at_ms{};
    std::optional<double> retry_at_ms{};
    std::optional<std::string> reason{};
    std::optional<std::string> workspace_id{};
    std::optional<std::string> source{};

    json::value toJson() const;
  };

  // ── Generic in-memory roster ─────────────────────────────────────────────────

  template <class Credential>
  struct SubscriptionAccount {
    std::string account_id;
    std::string account_hash;
    std::string label;
    std::string credential_version;
    Credential credential{};
    std::uint64_t revision = 0;
    bool disabled = false;
    double updated_at_ms = 0;
  };

  template <class Credential>
  struct SubscriptionRoster {
    SubscriptionProvider provider = SubscriptionProvider::codex;
    std::uint64_t generation = 0;
    std::vector<SubscriptionAccount<Credential>> accounts;
    std::optional<std::string> active_account_hash{};
    std::uint64_t active_generation = 0;
    std::string active_transition_reason;
    std::string versionstamp;
    double updated_at_ms = 0;
  };

  struct ActiveSelection {
    std::string account_hash;
    std::string credential_version;
    std::string roster_versionstamp;
    std::uint64_t roster_generation = 0;
    std::uint64_t active_generation = 0;
    std::optional<std::string> transition_reason{};
    friend bool operator==(const ActiveSelection&, const ActiveSelection&) = default;
  };

  // ── Selection outcomes ───────────────────────────────────────────────────────

  struct NoAccounts {
    friend bool operator==(const NoAccounts&, const NoAccounts&) = default;
  };
  struct AllExhausted {
    std::optional<double> earliest_retry_at_ms{};
    friend bool operator==(const AllExhausted&, const AllExhausted&) = default;
  };
  struct AllUnavailable {
    std::optional<std::string> reason{};
    friend bool operator==(const AllUnavailable&, const AllUnavailable&) = default;
  };
  struct ModelUnavailable {
    std::string model;
    friend bool operator==(const ModelUnavailable&, const ModelUnavailable&) = default;
  };
  struct RoutingUnavailable {
    std::string reason;
    friend bool operator==(const RoutingUnavailable&, const RoutingUnavailable&) = default;
  };

  struct SelectionOutcome {
    std::string account_id;
    std::string account_hash;
    ActiveSelection active;
    bool transitioned = false;
    friend bool operator==(const SelectionOutcome&, const SelectionOutcome&) = default;
  };

  using SelectionResult = std::variant<SelectionOutcome, NoAccounts, AllExhausted, AllUnavailable, ModelUnavailable, RoutingUnavailable>;
}
