#include "uos/provider/metered_access.hpp"

#include "uos/api_keys.hpp"
#include "uos/kv.hpp"
#include "uos/rt/clock.hpp"
#include "uos/rt/json.hpp"
#include "uos/rt/kv_js.hpp"
#include "uos/rt/number.hpp"
#include "uos/rt/record.hpp"
#include "uos/rt/string.hpp"
#include "uos/utils.hpp"

#include <algorithm>
#include <cstdlib>
#include <iterator>
#include <unordered_map>
#include <utility>

namespace uos::provider::metered_access {
  namespace {
    using rt::record::Reader;
    using rt::record::Writer;

    constexpr std::string_view METERED_PROVIDERS[] = {
      "openrouter", "venice", "deepseek", "lithos", "cerebras", "surplus", "metered", "liquid", "voyage",
    };

    struct CachedPolicy {
      std::optional<Policy> policy;
      double expires_at_ms;
    };

    std::unordered_map<std::string, CachedPolicy>& policyCache() {
      static std::unordered_map<std::string, CachedPolicy> cache;
      return cache;
    }

    rt::KvGetOptions strongRead() { return rt::KvGetOptions{.consistency = rt::KvConsistencyLevel::strong}; }

    std::optional<bool>& allowMeteredOverrideForTest() {
      static std::optional<bool> value;
      return value;
    }

    bool allowMeteredForTest() {
      if (const auto overrideValue = allowMeteredOverrideForTest()) return *overrideValue;
      const char* value = std::getenv("UOS_GATEWAY_TEST_ALLOW_METERED");
      return value != nullptr && std::string_view(value) == "1";
    }

    rt::Response errorResponse(double status, const std::string& message, const std::string& code) {
      return rt::Response::json(json::object{{"error", json::object{{"message", message}, {"type", "invalid_request_error"}, {"code", code}}}},
                                rt::ResponseInit{.status = status});
    }

    std::optional<Policy> normalizePolicy(const json::value& value) {
      if (!utils::isRecord(value) || !value.is_object()) return std::nullopt;
      const auto keyId = rt::getString(value, "key_id");
      const auto updatedAtMs = rt::getNumber(value, "updated_at_ms");
      if (!keyId || rt::trim(*keyId).empty() || !updatedAtMs || !rt::Number::isSafeInteger(*updatedAtMs) || *updatedAtMs <= 0) return std::nullopt;
      const auto* entries = rt::getArray(value, "allowlist");
      if (!entries) return std::nullopt;
      Policy policy{.key_id = rt::trim(*keyId), .allowlist = {}, .monthly_limit_microcredits = std::nullopt, .updated_at_ms = *updatedAtMs};
      for (const auto& entry : *entries) {
        if (!utils::isRecord(entry) || !entry.is_object()) return std::nullopt;
        const auto provider = rt::getString(entry, "provider");
        const auto model = rt::getString(entry, "model");
        if (!provider || !model) return std::nullopt;
        const std::string normalizedProvider = canonicalProvider(rt::trim(*provider));
        const std::string normalizedModel = rt::trim(*model);
        if (!isMeteredProvider(normalizedProvider) || normalizedModel.empty() || static_cast<std::size_t>(rt::length(normalizedModel)) > 256) return std::nullopt;
        policy.allowlist.push_back(AllowlistEntry{.provider = normalizedProvider, .model = normalizedModel});
      }
      const auto* limit = rt::get(value, "monthly_limit_microcredits");
      if (limit && !limit->is_null()) {
        const auto number = rt::getNumber(*limit);
        if (!number || !rt::Number::isSafeInteger(*number) || *number < 0) return std::nullopt;
        policy.monthly_limit_microcredits = *number;
      }
      return policy;
    }

    rt::Task<std::shared_ptr<rt::Kv>> database() {
      const rt::Promise<std::shared_ptr<rt::Kv>> opening = kv::getKv();
      co_return co_await opening.wait();
    }
  }

  std::string canonicalProvider(std::string_view provider) {
    const std::string trimmed = rt::toLowerCase(rt::trim(provider));
    return trimmed == "openlux" ? "metered" : trimmed;
  }

  bool isMeteredProvider(std::string_view provider) {
    const std::string canonical = canonicalProvider(provider);
    return std::find(std::begin(METERED_PROVIDERS), std::end(METERED_PROVIDERS), canonical) != std::end(METERED_PROVIDERS);
  }

  bool isAllowed(const Policy& policy, std::string_view provider, std::string_view model) {
    const std::string canonical = canonicalProvider(provider);
    const std::string requested = rt::trim(model);
    return std::any_of(policy.allowlist.begin(), policy.allowlist.end(), [&](const AllowlistEntry& entry) {
      return entry.provider == canonical && entry.model == requested;
    });
  }

  rt::Response notAllowedResponse(std::string_view provider, std::string_view model) {
    const std::string message = "This API key is not allowed to use metered provider '" + std::string(provider) + "' for model '" + std::string(model) +
                                "'. Add an explicit per-key provider and model allowlist entry before dispatch.";
    return errorResponse(403, message, "metered_route_not_allowed");
  }

  rt::Response capExceededResponse(std::string_view provider, std::string_view model) {
    const std::string message = "This API key's metered-provider cap is exhausted before dispatch to '" + std::string(provider) + "' for model '" +
                                std::string(model) + "'.";
    return errorResponse(403, message, "metered_monthly_cap_exceeded");
  }

  rt::Task<std::optional<Policy>> loadPolicy(std::string_view keyId) {
    const auto store = co_await database();
    co_return co_await loadPolicy(keyId, store);
  }

  rt::Task<std::optional<Policy>> loadPolicy(std::string_view keyId, std::shared_ptr<rt::Kv> store) {
    if (!store || rt::trim(keyId).empty()) co_return std::nullopt;
    const std::string id = rt::trim(keyId);
    const rt::KvKey key{METERED_ACCESS_KV_PREFIX, id};
    const rt::KvEntryMaybe<> entry = co_await store->get(key, strongRead());
    if (entry.value.isNull()) co_return std::nullopt;
    co_return normalizePolicy(rt::storedJsonView(entry.value));
  }

  rt::Task<AccessDecision> authorize(std::string_view keyId, std::string_view provider, std::string_view model) {
    co_return co_await authorize(keyId, provider, model, rt::dateNow(), nullptr);
  }

  rt::Task<AccessDecision> authorize(std::string_view keyId, std::string_view provider, std::string_view model, double nowMs,
                                     std::shared_ptr<rt::Kv> store) {
    if (!isMeteredProvider(provider)) co_return AccessDecision{.ok = true, .response = rt::Response()};
    // Unit tests that exercise provider translation rather than access policy opt in
    // through this test-runner environment variable. Production never sets it.
    if (allowMeteredForTest()) co_return AccessDecision{.ok = true, .response = rt::Response()};
    if (rt::trim(keyId).empty()) co_return AccessDecision{.ok = false, .response = notAllowedResponse(provider, model)};
    if (!store) store = co_await database();
    if (!store) co_return AccessDecision{.ok = false, .response = errorResponse(503, "Metered-provider policy storage is unavailable.", "server_error")};

    const std::string id = rt::trim(keyId);
    std::optional<Policy> policy;
    auto& cache = policyCache();
    bool cacheHit = false;
    if (const auto found = cache.find(id); found != cache.end() && found->second.expires_at_ms > nowMs) {
      policy = found->second.policy;
      cacheHit = true;
    }
    if (!cacheHit) {
      policy = co_await loadPolicy(id, store);
      cache[id] = CachedPolicy{.policy = policy, .expires_at_ms = nowMs + METERED_ACCESS_CACHE_TTL_MS};
    }
    if (!policy || !isAllowed(*policy, provider, model)) co_return AccessDecision{.ok = false, .response = notAllowedResponse(provider, model)};

    if (policy->monthly_limit_microcredits) {
      const rt::KvEntryMaybe<> entry = co_await store->get(api_keys::apiKeyIdKey(id), strongRead());
      const json::value record = entry.value.isNull() ? json::value(nullptr) : rt::storedJsonView(entry.value);
      const double spent = rt::getNumber(record, "paid_fallback_spent_microcredits").value_or(0);
      const double reserved = rt::getNumber(record, "paid_fallback_reserved_microcredits").value_or(0);
      if (spent + reserved >= *policy->monthly_limit_microcredits)
        co_return AccessDecision{.ok = false, .response = capExceededResponse(provider, model)};
    }
    co_return AccessDecision{.ok = true, .response = rt::Response()};
  }

  rt::Task<void> setPolicy(const Policy& policy, std::shared_ptr<rt::Kv> store) {
    if (!store || rt::trim(policy.key_id).empty()) co_return;
    const rt::KvKey key{METERED_ACCESS_KV_PREFIX, rt::trim(policy.key_id)};
    const rt::KvValue value(json::value_from(policy));
    co_await store->set(key, value);
    invalidatePolicyCache(policy.key_id);
  }

  rt::Task<bool> deletePolicy(std::string_view keyId, std::shared_ptr<rt::Kv> store) {
    if (!store || rt::trim(keyId).empty()) co_return false;
    const rt::KvKey key{METERED_ACCESS_KV_PREFIX, rt::trim(keyId)};
    const rt::KvEntryMaybe<> existing = co_await store->get(key, strongRead());
    if (existing.value.isNull()) co_return false;
    co_await store->delete_(key);
    invalidatePolicyCache(keyId);
    co_return true;
  }

  rt::Task<std::vector<Policy>> listPolicies(std::shared_ptr<rt::Kv> store) {
    std::vector<Policy> policies;
    if (!store) co_return policies;
    const rt::KvListSelector selector{.prefix = METERED_ACCESS_KV_PREFIX};
    const std::unique_ptr<rt::KvListIterator> iterator = store->list(selector);
    while (std::optional<rt::KvEntry<>> entry = co_await iterator->next()) {
      if (entry->value.isNull()) continue;
      if (auto policy = normalizePolicy(rt::storedJsonView(entry->value))) policies.push_back(std::move(*policy));
    }
    co_return policies;
  }

  void setAllowMeteredForTest(std::optional<bool> value) { allowMeteredOverrideForTest() = value; }

  void invalidatePolicyCache() { policyCache().clear(); }

  void invalidatePolicyCache(std::string_view keyId) {
    if (auto found = policyCache().find(rt::trim(keyId)); found != policyCache().end()) policyCache().erase(found);
  }

  void resetPolicyCacheForTest() { policyCache().clear(); }

  void tag_invoke(const json::value_from_tag&, json::value& out, const AllowlistEntry& value) {
    out = Writer().required("provider", value.provider).required("model", value.model).done();
  }

  AllowlistEntry tag_invoke(const json::value_to_tag<AllowlistEntry>&, const json::value& value) {
    const Reader in(value, "AllowlistEntry");
    return AllowlistEntry{.provider = in.required<std::string>("provider"), .model = in.required<std::string>("model")};
  }

  void tag_invoke(const json::value_from_tag&, json::value& out, const Policy& value) {
    json::array entries;
    for (const auto& entry : value.allowlist) entries.push_back(json::value_from(entry));
    json::object object{{"v", 1}, {"key_id", value.key_id}, {"allowlist", std::move(entries)}, {"updated_at_ms", value.updated_at_ms}};
    if (value.monthly_limit_microcredits) object["monthly_limit_microcredits"] = *value.monthly_limit_microcredits;
    else object["monthly_limit_microcredits"] = nullptr;
    out = std::move(object);
  }

  Policy tag_invoke(const json::value_to_tag<Policy>&, const json::value& value) {
    const Reader in(value, "Policy");
    Policy policy;
    policy.key_id = in.required<std::string>("key_id");
    policy.allowlist = in.required<std::vector<AllowlistEntry>>("allowlist");
    policy.monthly_limit_microcredits = in.orNull<double>("monthly_limit_microcredits");
    policy.updated_at_ms = in.required<double>("updated_at_ms");
    return policy;
  }
}
