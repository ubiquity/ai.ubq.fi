#include "uos/subscription/lease.hpp"

#include "uos/rt/json.hpp"
#include "uos/rt/number.hpp"

#include <utility>

namespace uos::subscription {
  namespace {
    constexpr rt::KvGetOptions STRONG_READ{.consistency = rt::KvConsistencyLevel::strong};

    struct StoredLease {
      std::string owner;
      std::string credential_version;
      double claimed_at_ms = 0;
      double lease_expires_at_ms = 0;
    };

    std::optional<StoredLease> storedLease(const rt::KvEntryMaybe<>& entry) {
      if (!entry.versionstamp) return std::nullopt;
      const json::value value = entry.value.toJson();
      const std::optional<std::string_view> owner = rt::getString(value, "owner");
      const std::optional<std::string_view> credentialVersion = rt::getString(value, "credential_version");
      const std::optional<double> claimedAtMs = rt::getNumber(value, "claimed_at_ms");
      const std::optional<double> leaseExpiresAtMs = rt::getNumber(value, "lease_expires_at_ms");
      if (!owner || !credentialVersion || !claimedAtMs || !leaseExpiresAtMs) return std::nullopt;
      return StoredLease{
        .owner = std::string(*owner),
        .credential_version = std::string(*credentialVersion),
        .claimed_at_ms = *claimedAtMs,
        .lease_expires_at_ms = *leaseExpiresAtMs,
      };
    }
  }

  rt::KvKey refreshLeaseKey(SubscriptionProvider provider, std::string_view account_hash) {
    return rt::KvKey{std::string_view("uos_ai"), std::string_view("subscription_refresh"), std::string_view("v1"), providerId(provider), account_hash};
  }

  rt::KvKey refreshLeaseKey(const rt::KvKey& prefix, std::string_view account_hash) { return rt::KvKey{prefix, account_hash}; }

  rt::KvKey refreshLeaseKey(std::string_view prefix, std::string_view account_hash) { return rt::KvKey{prefix, account_hash}; }

  rt::Task<bool> claimRefreshLease(std::shared_ptr<rt::Kv> kv, const rt::KvKey& key, std::string owner, std::string credential_version,
                                   double now_ms, double lease_ms) {
    if (!kv || owner.empty() || lease_ms <= 0) co_return false;
    for (int attempt = 0; attempt < 3; ++attempt) {
      auto reading = kv->get(key, STRONG_READ);
      const rt::KvEntryMaybe<> entry = co_await std::move(reading);
      const std::optional<StoredLease> current = storedLease(entry);
      if (current && current->lease_expires_at_ms > now_ms) co_return false;
      const json::object stored{
        {"owner", owner},
        {"credential_version", credential_version},
        {"claimed_at_ms", rt::makeNumber(now_ms)},
        {"lease_expires_at_ms", rt::makeNumber(now_ms + lease_ms)},
      };
      auto operation = kv->atomic();
      operation->check(entry).set(key, rt::KvValue(stored), rt::KvSetOptions{.expireIn = lease_ms * 2});
      auto committing = operation->commit();
      const rt::KvCommitResult result = co_await std::move(committing);
      if (result.ok) co_return true;
    }
    co_return false;
  }

  rt::Task<bool> releaseRefreshLease(std::shared_ptr<rt::Kv> kv, const rt::KvKey& key, std::string owner) {
    if (!kv || owner.empty()) co_return false;
    auto reading = kv->get(key, STRONG_READ);
    const rt::KvEntryMaybe<> entry = co_await std::move(reading);
    const std::optional<StoredLease> current = storedLease(entry);
    if (!current || current->owner != owner) co_return false;
    auto operation = kv->atomic();
    operation->check(entry).delete_(key);
    auto committing = operation->commit();
    const rt::KvCommitResult result = co_await std::move(committing);
    co_return result.ok;
  }
}
