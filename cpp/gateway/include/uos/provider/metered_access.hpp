#pragma once
// Paid-provider access policy for API keys.
//
// Metered upstreams are off by default. An API key reaches one only through an
// explicit admin-managed (provider, model) allowlist. Subscription upstreams
// (Codex, Claude Code and Gemini) do not pass through this policy.
#include "uos/rt/async.hpp"
#include "uos/rt/http.hpp"
#include "uos/rt/kv.hpp"
#include "uos/rt/prelude.hpp"

#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace uos::provider::metered_access {
  inline const rt::KvKey METERED_ACCESS_KV_PREFIX{"uos_ai", "metered_access", "v1"};
  inline constexpr double METERED_ACCESS_CACHE_TTL_MS = 5'000;
  inline constexpr double MICROCREDITS_PER_USD = 1'000'000;

  struct AllowlistEntry {
    std::string provider;
    std::string model;
    friend bool operator==(const AllowlistEntry&, const AllowlistEntry&) = default;
  };

  struct Policy {
    std::string key_id;
    std::vector<AllowlistEntry> allowlist;
    // Absent or null means no cap. The cap is checked against the API key's
    // settled paid-fallback spend (paid_fallback_spent_microcredits +
    // paid_fallback_reserved_microcredits), which is the gateway's own
    // metered/surplus usage accounting.
    std::optional<double> monthly_limit_microcredits;
    double updated_at_ms;
    friend bool operator==(const Policy&, const Policy&) = default;
  };

  struct AccessDecision {
    bool ok;
    rt::Response response;
  };

  /** Metered provider names after normalizing aliases such as openlux -> metered. */
  std::string canonicalProvider(std::string_view provider);
  bool isMeteredProvider(std::string_view provider);
  bool isAllowed(const Policy& policy, std::string_view provider, std::string_view model);

  rt::Response notAllowedResponse(std::string_view provider, std::string_view model);
  rt::Response capExceededResponse(std::string_view provider, std::string_view model);

  rt::Task<std::optional<Policy>> loadPolicy(std::string_view keyId);
  rt::Task<std::optional<Policy>> loadPolicy(std::string_view keyId, std::shared_ptr<rt::Kv> kv);
  rt::Task<AccessDecision> authorize(std::string_view keyId, std::string_view provider, std::string_view model);
  rt::Task<AccessDecision> authorize(std::string_view keyId, std::string_view provider, std::string_view model, double nowMs,
                                     std::shared_ptr<rt::Kv> kv);

  rt::Task<void> setPolicy(const Policy& policy, std::shared_ptr<rt::Kv> kv);
  rt::Task<bool> deletePolicy(std::string_view keyId, std::shared_ptr<rt::Kv> kv);
  rt::Task<std::vector<Policy>> listPolicies(std::shared_ptr<rt::Kv> kv);

  /** Test-only override; std::nullopt falls back to the test-runner environment. */
  void setAllowMeteredForTest(std::optional<bool> value);

  void invalidatePolicyCache();
  void invalidatePolicyCache(std::string_view keyId);
  void resetPolicyCacheForTest();

  void tag_invoke(const json::value_from_tag&, json::value& out, const AllowlistEntry& value);
  AllowlistEntry tag_invoke(const json::value_to_tag<AllowlistEntry>&, const json::value& value);
  void tag_invoke(const json::value_from_tag&, json::value& out, const Policy& value);
  Policy tag_invoke(const json::value_to_tag<Policy>&, const json::value& value);
}
