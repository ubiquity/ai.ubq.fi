#pragma once
// Gemini/Antigravity subscription roster: arbitrary-N KV-backed accounts with
// sticky serial selection, durable exhaustion/invalid evidence, one-way legacy
// CLI token adoption and gateway-owned refresh persistence.
#include "uos/provider/selection.hpp"
#include "uos/rt/async.hpp"
#include "uos/rt/json.hpp"
#include "uos/rt/kv.hpp"
#include "uos/rt/prelude.hpp"
#include "uos/subscription/types.hpp"

#include <cstddef>
#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

namespace uos::subscription::gemini {
  inline constexpr std::string_view GEMINI_SUBSCRIPTION_ACCOUNT_ID = "cli-shared";
  inline constexpr std::size_t GEMINI_SUBSCRIPTION_MAX_ACCOUNTS = 64;

  /** Canonical roster key: uos_ai / subscription_pool / v1 / gemini / roster. */
  rt::KvKey geminiSubscriptionRosterKey();

  /** Runtime environment for legacy CLI discovery and optional stored OAuth clients. */
  struct GeminiSubscriptionEnvironment {
    std::optional<std::string> home{};
    std::optional<std::string> oauth_client_id{};
    std::optional<std::string> oauth_client_secret{};
  };
  GeminiSubscriptionEnvironment geminiSubscriptionEnvironment();

  struct GeminiSubscriptionCredential {
    std::string access_token;
    std::string refresh_token;
    double expiry_ms = 0;
    std::optional<std::string> oauth_client_id{};
    std::optional<std::string> oauth_client_secret{};
    std::string email;
    std::string label;
    /** "kv" is gateway-owned. "cli-shared" is a legacy pre-adoption account. */
    std::string source = "kv";
    std::optional<std::string> token_file_path{};
  };

  struct GeminiAccountEvidence {
    std::optional<double> exhausted_until_ms{};
    std::optional<std::string> invalid_for_credential_version{};
  };

  struct GeminiSubscriptionAccount {
    std::string account_id;
    std::string account_hash;
    std::string label;
    std::string credential_version;
    GeminiSubscriptionCredential credential{};
    std::uint64_t revision = 0;
    bool disabled = false;
    double updated_at_ms = 0;
    GeminiAccountEvidence evidence{};
    /** Persisted source transition, for example "cli_shared_adopted". */
    std::string source_transition_reason;
    /** Runtime-only non-secret adoption failure; never serialized. */
    std::optional<std::string> availability_reason{};
  };

  struct GeminiSubscriptionRoster {
    std::uint64_t generation = 0;
    std::vector<GeminiSubscriptionAccount> accounts;
    std::optional<std::string> active_account_hash{};
    std::uint64_t active_generation = 0;
    std::string active_transition_reason;
    double updated_at_ms = 0;
    /** False only when the KV roster key is absent and no account was imported. */
    bool initialized = false;
  };

  /** OAuth JSON accepted by the hot-swap upsert. */
  struct GeminiSubscriptionInput {
    std::string account_id;
    std::string access_token;
    std::string refresh_token;
    double expiry_ms = 0;
    std::string email;
    std::string label;
    std::optional<std::string> oauth_client_id{};
    std::optional<std::string> oauth_client_secret{};
  };
  std::optional<GeminiSubscriptionInput> parseGeminiSubscriptionInput(const json::value& value);

  /** Stable secret-free account address. Never derived from a rotating refresh token. */
  rt::Task<std::string> geminiSubscriptionAccountHash(std::string_view account_id);

  /** Secret-bearing account returned only to provider code. */
  struct GeminiSelectedAccount {
    std::string account_id;
    std::string account_hash;
    std::string label;
    std::string credential_version;
    GeminiSubscriptionCredential credential{};
    std::uint64_t revision = 0;
  };

  struct GeminiSubscriptionSelection {
    std::variant<GeminiSelectedAccount, NoAccounts, AllExhausted, AllUnavailable, RoutingUnavailable> outcome = NoAccounts{};
    bool roster_initialized = false;
  };

  /**
   * Load the durable roster. A missing key can import one valid legacy CLI
   * token for migration. A loaded "cli-shared" account is adopted to "kv" when
   * its token file and an OAuth client are readable and valid.
   */
  rt::Task<GeminiSubscriptionRoster> loadGeminiSubscriptionRoster(std::shared_ptr<rt::Kv> kv, GeminiSubscriptionEnvironment environment,
                                                                 double now_ms);

  /** Secret-free admin projection. */
  rt::Task<std::vector<AccountView>> listGeminiSubscriptionViews(std::shared_ptr<rt::Kv> kv, GeminiSubscriptionEnvironment environment,
                                                                double now_ms);

  rt::Task<std::optional<AccountView>> upsertGeminiSubscription(std::shared_ptr<rt::Kv> kv, GeminiSubscriptionEnvironment environment,
                                                               GeminiSubscriptionInput input, double now_ms);
  rt::Task<std::optional<AccountView>> upsertGeminiSubscription(std::shared_ptr<rt::Kv> kv, GeminiSubscriptionEnvironment environment,
                                                               json::value input, double now_ms);

  rt::Task<bool> removeGeminiSubscription(std::shared_ptr<rt::Kv> kv, GeminiSubscriptionEnvironment environment,
                                          std::string_view account_id_or_hash, double now_ms);
  rt::Task<bool> activateGeminiSubscription(std::shared_ptr<rt::Kv> kv, GeminiSubscriptionEnvironment environment,
                                            std::string_view account_id_or_hash, double now_ms);
  rt::Task<bool> setGeminiSubscriptionDisabled(std::shared_ptr<rt::Kv> kv, GeminiSubscriptionEnvironment environment,
                                               std::string_view account_id_or_hash, bool disabled, double now_ms);

  rt::Task<bool> markGeminiAccountExhausted(std::shared_ptr<rt::Kv> kv, GeminiSubscriptionEnvironment environment,
                                            std::string_view account_id_or_hash, double exhausted_until_ms, double now_ms);
  rt::Task<bool> markGeminiAccountInvalid(std::shared_ptr<rt::Kv> kv, GeminiSubscriptionEnvironment environment,
                                          std::string_view account_id_or_hash, double now_ms);
  rt::Task<bool> clearGeminiAccountEvidence(std::shared_ptr<rt::Kv> kv, GeminiSubscriptionEnvironment environment,
                                            std::string_view account_id_or_hash, double now_ms);

  /**
   * Sticky serial selection within the provider-selection eligibility set.
   * Evidence is never cleared by this read, so failover remains durable.
   */
  rt::Task<GeminiSubscriptionSelection> selectGeminiSubscription(std::shared_ptr<rt::Kv> kv, GeminiSubscriptionEnvironment environment,
                                                                 std::optional<provider::selection::ProviderSelection> selection, double now_ms);

  rt::Task<std::optional<GeminiSelectedAccount>> findGeminiSubscription(std::shared_ptr<rt::Kv> kv,
                                                                        GeminiSubscriptionEnvironment environment, std::string_view account_hash,
                                                                        double now_ms);

  /** Any enabled roster account. Legacy CLI fallback is intentionally not consulted here. */
  rt::Task<bool> geminiSubscriptionPoolConfigured(std::shared_ptr<rt::Kv> kv, GeminiSubscriptionEnvironment environment, double now_ms);

  struct GeminiRefreshCompletion {
    bool updated = false;
  };

  /**
   * Durable completion of a refresh already won under the per-account lease.
   * The rotated access token, expiry and any rotated refresh token are written
   * to the KV roster for every account source. No CLI file is touched.
   */
  rt::Task<GeminiRefreshCompletion> finishGeminiSubscriptionRefresh(std::shared_ptr<rt::Kv> kv, GeminiSubscriptionEnvironment environment,
                                                                    std::string_view account_hash, std::string_view expected_credential_version,
                                                                    std::string access_token, std::optional<std::string> refresh_token,
                                                                    double expiry_ms, double now_ms);
}
