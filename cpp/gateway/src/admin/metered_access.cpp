#include "uos/admin/metered_access.hpp"

#include "uos/api_keys.hpp"
#include "uos/http.hpp"
#include "uos/kv.hpp"
#include "uos/provider/metered_access.hpp"
#include "uos/request.hpp"
#include "uos/rt/clock.hpp"
#include "uos/rt/json.hpp"
#include "uos/rt/kv_js.hpp"
#include "uos/rt/number.hpp"
#include "uos/rt/string.hpp"
#include "uos/rt/url.hpp"
#include "uos/utils.hpp"

#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace uos::admin::metered_access {
  namespace {
    namespace policy = provider::metered_access;

    rt::Response invalid(const std::string& message, const std::optional<std::string>& param = std::nullopt, double status = 400) {
      http::OpenaiErrorOptions options;
      options.param = param;
      return http::openaiError(status, message, "invalid_request_error", options);
    }

    rt::Task<std::shared_ptr<rt::Kv>> database() {
      const rt::Promise<std::shared_ptr<rt::Kv>> opening = kv::getKv();
      co_return co_await opening.wait();
    }

    std::optional<std::string> queryValue(const rt::URL& url, std::string_view name) {
      const auto value = url.searchParams().get(std::string(name));
      if (!value || rt::trim(*value).empty()) return std::nullopt;
      return rt::trim(*value);
    }

    rt::Task<bool> keyExists(std::shared_ptr<rt::Kv> store, const std::string& keyId) {
      if (!store) co_return false;
      const rt::KvEntryMaybe<> entry = co_await store->get(api_keys::apiKeyIdKey(keyId), rt::KvGetOptions{.consistency = rt::KvConsistencyLevel::strong});
      if (entry.value.isNull()) co_return false;
      const json::value record = rt::storedJsonView(entry.value);
      co_return rt::getString(record, "id").has_value();
    }

    rt::Task<rt::Response> list(std::shared_ptr<rt::Kv> store, const std::optional<std::string>& keyId) {
      if (keyId) {
        const auto one = co_await policy::loadPolicy(*keyId, store);
        if (!one) co_return http::openaiError(404, "No metered-provider access policy is stored for this API key.", "not_found");
        co_return http::json(200, json::object{{"object", "metered_access"}, {"data", json::value_from(*one)}}, rt::Headers{{"Cache-Control", "no-store"}});
      }
      const auto all = co_await policy::listPolicies(store);
      json::array data;
      for (const auto& entry : all) data.push_back(json::value_from(entry));
      co_return http::json(200, json::object{{"object", "list"}, {"data", std::move(data)}}, rt::Headers{{"Cache-Control", "no-store"}});
    }

    rt::Task<rt::Response> set(std::shared_ptr<rt::Kv> store, rt::Request request) {
      const auto parsed = co_await request::readJsonBody(request);
      if (!rt::truthy(parsed) || !parsed.is_object()) co_return invalid("Expected a JSON object.");
      const auto keyId = rt::getString(parsed, "key_id");
      if (!keyId || rt::trim(*keyId).empty()) co_return invalid("key_id must be a non-empty string.", "key_id");
      const std::string id = rt::trim(*keyId);
      if (!(co_await keyExists(store, id))) co_return invalid("Unknown API key id: " + id, "key_id", 404);

      const auto* entries = rt::getArray(parsed, "allowlist");
      if (!entries) co_return invalid("allowlist must be an array of {provider, model} entries.", "allowlist");
      std::vector<policy::AllowlistEntry> allowlist;
      for (const auto& entry : *entries) {
        if (!utils::isRecord(entry) || !entry.is_object()) co_return invalid("Each allowlist entry must be an object.", "allowlist");
        const auto provider = rt::getString(entry, "provider");
        const auto model = rt::getString(entry, "model");
        if (!provider || !model) co_return invalid("Each allowlist entry needs provider and model strings.", "allowlist");
        const std::string normalizedProvider = policy::canonicalProvider(rt::trim(*provider));
        const std::string normalizedModel = rt::trim(*model);
        if (!policy::isMeteredProvider(normalizedProvider))
          co_return invalid("Unknown or non-metered provider: " + std::string(*provider), "allowlist");
        if (normalizedModel.empty() || static_cast<std::size_t>(rt::length(normalizedModel)) > 256)
          co_return invalid("model must be a non-empty string of at most 256 characters.", "allowlist");
        allowlist.push_back(policy::AllowlistEntry{.provider = normalizedProvider, .model = normalizedModel});
      }

      std::optional<double> monthlyLimit;
      if (const auto* rawLimit = rt::get(parsed, "monthly_limit_usd"); rawLimit && !rawLimit->is_null()) {
        const auto number = rt::getNumber(*rawLimit);
        if (!number || !rt::Number::isSafeInteger(*number) || *number < 0)
          co_return invalid("monthly_limit_usd must be a non-negative number or null.", "monthly_limit_usd");
        const double microcredits = rt::Math::round(*number * policy::MICROCREDITS_PER_USD);
        if (!rt::Number::isSafeInteger(microcredits))
          co_return invalid("monthly_limit_usd is too large.", "monthly_limit_usd");
        monthlyLimit = microcredits;
      }

      const policy::Policy next{.key_id = id, .allowlist = std::move(allowlist), .monthly_limit_microcredits = monthlyLimit, .updated_at_ms = rt::dateNow()};
      co_await policy::setPolicy(next, store);
      co_return http::json(200, json::object{{"object", "metered_access"}, {"data", json::value_from(next)}}, rt::Headers{{"Cache-Control", "no-store"}});
    }

    rt::Task<rt::Response> remove(std::shared_ptr<rt::Kv> store, const std::optional<std::string>& keyId) {
      if (!keyId) co_return invalid("key_id query parameter is required.", "key_id");
      const bool removed = co_await policy::deletePolicy(*keyId, store);
      co_return http::json(200, json::object{{"object", "metered_access"}, {"deleted", removed}, {"key_id", *keyId}});
    }
  }

  rt::Task<rt::Response> handleAdminMeteredAccess(rt::Request request) {
    const auto store = co_await database();
    if (!store) co_return http::openaiError(503, "KV is unavailable; metered-provider policy cannot be read or written.", "server_error");
    const rt::URL url(request.url());
    const auto keyId = queryValue(url, "key_id");
    if (request.method() == "GET") co_return co_await list(store, keyId);
    if (request.method() == "POST" || request.method() == "PUT") co_return co_await set(store, std::move(request));
    if (request.method() == "DELETE") co_return co_await remove(store, keyId);
    co_return http::openaiError(405, "Method not allowed.", "method_not_allowed");
  }
}
