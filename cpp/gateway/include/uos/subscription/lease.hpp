#pragma once
// Cross-isolate refresh leases for one subscription account. The lease is a KV
// CAS guard, not a credential store: it contains an opaque owner, the credential
// lineage the owner observed, and the expiry. Callers must still verify the
// roster/credential lineage before writing a refreshed credential.
#include "uos/rt/kv.hpp"
#include "uos/subscription/types.hpp"

#include <cstdint>
#include <memory>
#include <string>
#include <string_view>

namespace uos::subscription {
  inline constexpr double DEFAULT_REFRESH_LEASE_MS = 15'000;

  /** The standardized key is tuple parts: uos_ai / subscription_refresh / v1 / provider / hash. */
  rt::KvKey refreshLeaseKey(SubscriptionProvider provider, std::string_view account_hash);

  /**
   * Custom-prefix form for an adapter that keeps its historical key. Passing
   * `rt::KvKey{"uos_ai", "codex_auth_refresh", "v1"}` appends only the hash.
   */
  rt::KvKey refreshLeaseKey(const rt::KvKey& prefix, std::string_view account_hash);
  rt::KvKey refreshLeaseKey(std::string_view prefix, std::string_view account_hash);

  /**
   * Claim the lease when the key is absent or its `lease_expires_at_ms` is at or
   * before `now_ms`. A live lease or a lost CAS returns false. The stored row
   * expires after twice the lease duration so an abandoned claim self-cleans.
   */
  rt::Task<bool> claimRefreshLease(std::shared_ptr<rt::Kv> kv, const rt::KvKey& key, std::string owner, std::string credential_version,
                                   double now_ms, double lease_ms = DEFAULT_REFRESH_LEASE_MS);

  /** Delete only a lease whose opaque owner still matches; a stale owner returns false. */
  rt::Task<bool> releaseRefreshLease(std::shared_ptr<rt::Kv> kv, const rt::KvKey& key, std::string owner);
}
