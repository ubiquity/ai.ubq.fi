#include "uos/provider/liquid.hpp"

#include "uos/kv.hpp"
#include "uos/rt/clock.hpp"
#include "uos/rt/date.hpp"
#include "uos/rt/env.hpp"
#include "uos/rt/json.hpp"
#include "uos/rt/number.hpp"
#include "uos/rt/string.hpp"
#include "uos/utils.hpp"

#include <charconv>
#include <cmath>
#include <cstdint>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <system_error>

namespace uos::provider::liquid {
  namespace {
    std::optional<std::string> nonEmptyKey(std::optional<std::string> value) {
      if (!value || value->empty()) return std::nullopt;
      const std::string trimmed = rt::trim(*value);
      return trimmed.empty() ? std::nullopt : std::optional<std::string>(trimmed);
    }

    rt::Task<void> cancelBody(const rt::Response& response) {
      if (const auto body = response.body()) {
        auto cancellation = body->cancelPromise();
        auto ignoring = cancellation.catch_([](rt::Reason) {});
        co_await ignoring.wait();
      } else {
        co_await rt::microtask();
      }
    }
  }

  std::optional<std::string> readLiquidApiKey() {
    try {
      return nonEmptyKey(rt::env::get(LIQUID_API_KEY_ENV));
    } catch (...) {
      return std::nullopt;
    }
  }

  std::optional<std::string> liquidDecisionModelFor(std::string_view model) {
    const std::string trimmed = rt::trim(model);
    if (trimmed == "~liquid/d1-ultra-latest" || trimmed == "liquid/d1.3-ultra" || trimmed == "liquid/d1.3-ultra-20261130" ||
        trimmed == "d1.3-ultra") {
      return std::string(LIQUID_D1_ULTRA_MODEL);
    }
    return std::nullopt;
  }

  std::uint64_t readLiquidMonthlyUsdCapMicros() {
    std::optional<std::string> raw;
    try {
      raw = rt::env::get(LIQUID_MONTHLY_USD_CAP_ENV);
    } catch (...) {
      raw = std::nullopt;
    }
    if (!raw) return static_cast<std::uint64_t>(std::llround(LIQUID_DEFAULT_MONTHLY_USD_CAP * static_cast<double>(LIQUID_MICRO_USD_PER_USD)));
    const std::string text = rt::trim(*raw);
    if (text.empty()) return static_cast<std::uint64_t>(std::llround(LIQUID_DEFAULT_MONTHLY_USD_CAP * static_cast<double>(LIQUID_MICRO_USD_PER_USD)));
    double dollars = 0;
    const auto parsed = std::from_chars(text.data(), text.data() + text.size(), dollars, std::chars_format::general);
    if (parsed.ec != std::errc{} || parsed.ptr != text.data() + text.size() || !std::isfinite(dollars) || dollars < 0 ||
        dollars > static_cast<double>(std::numeric_limits<std::int64_t>::max()) / static_cast<double>(LIQUID_MICRO_USD_PER_USD)) {
      return static_cast<std::uint64_t>(std::llround(LIQUID_DEFAULT_MONTHLY_USD_CAP * static_cast<double>(LIQUID_MICRO_USD_PER_USD)));
    }
    return static_cast<std::uint64_t>(std::llround(dollars * static_cast<double>(LIQUID_MICRO_USD_PER_USD)));
  }

  rt::KvKey liquidMonthlySpendKey(double nowMs) {
    const double checkedNow = std::isfinite(nowMs) ? nowMs : rt::dateNow();
    const rt::Date date(checkedNow);
    const int year = static_cast<int>(date.getUTCFullYear());
    const int month = static_cast<int>(date.getUTCMonth()) + 1;
    const std::string monthText = std::to_string(year) + "-" + (month < 10 ? "0" : "") + std::to_string(month);
    return rt::KvKey{"uos_ai", "provider_liquid", "v1", "spend_usd_micro", monthText};
  }

  rt::Task<std::optional<std::uint64_t>> readLiquidMonthlySpendMicros() {
    try {
      const auto opening = kv::getKv();
      std::shared_ptr<rt::Kv> store = co_await opening.wait();
      if (!store) co_return std::nullopt;
      rt::Promise<rt::KvEntryMaybe<>> reading(store->get(liquidMonthlySpendKey(rt::dateNow()), rt::KvGetOptions{.consistency = rt::KvConsistencyLevel::strong}));
      const rt::KvEntryMaybe<> entry = co_await reading.wait();
      if (!entry.versionstamp) co_return std::optional<std::uint64_t>(0);
      if (entry.value.isU64()) co_return std::optional<std::uint64_t>(entry.value.asU64().value);
      if (entry.value.isNumber()) {
        const double micros = entry.value.asNumber();
        if (std::isfinite(micros) && micros >= 0 && micros <= static_cast<double>(std::numeric_limits<std::int64_t>::max())) {
          co_return std::optional<std::uint64_t>(static_cast<std::uint64_t>(std::llround(micros)));
        }
      }
      co_return std::nullopt;
    } catch (...) {
      co_return std::nullopt;
    }
  }

  rt::Task<bool> recordLiquidMonthlySpendMicros(std::uint64_t micros) {
    if (micros == 0) co_return true;
    try {
      const auto opening = kv::getKv();
      std::shared_ptr<rt::Kv> store = co_await opening.wait();
      if (!store) co_return false;
      std::unique_ptr<rt::AtomicOperation> operation = store->atomic();
      operation->sum(liquidMonthlySpendKey(rt::dateNow()), micros);
      rt::Promise<rt::KvCommitResult> committing(operation->commit());
      const rt::KvCommitResult result = co_await committing.wait();
      co_return result.ok;
    } catch (...) {
      co_return false;
    }
  }

  std::uint64_t liquidUsageCostMicros(const json::value& payload) {
    const auto* usage = rt::get(payload, "usage");
    std::optional<double> cost;
    if (usage) cost = rt::getNumber(*usage, "cost");
    if (!cost || !std::isfinite(*cost) || *cost <= 0) return 0;
    const double micros = *cost * static_cast<double>(LIQUID_MICRO_USD_PER_USD);
    if (!std::isfinite(micros) || micros > static_cast<double>(std::numeric_limits<std::int64_t>::max())) return 0;
    return static_cast<std::uint64_t>(std::llround(micros));
  }

  rt::Task<json::object> fetchLiquidDecisions(const LiquidDecisionInput& input) {
    std::optional<std::string> apiKey;
    if (input.apiKey.isUndefined()) apiKey = readLiquidApiKey();
    else if (input.apiKey.hasValue()) apiKey = nonEmptyKey(std::optional<std::string>(*input.apiKey));
    if (!apiKey) throw LiquidError("liquid_api_key_missing", 503);

    const auto deadline = rt::AbortSignal::timeout(input.timeoutMs.value_or(LIQUID_DECISIONS_TIMEOUT_MS));
    const auto signal = input.signal ? rt::AbortSignal::any({*input.signal, deadline}) : deadline;
    std::optional<api_key_policy::ApiKeyProviderDispatch> dispatch;
    if (input.hooks && input.hooks->beforeDispatch) {
      rt::Promise<std::optional<api_key_policy::ApiKeyProviderDispatch>> admission(input.hooks->beforeDispatch());
      dispatch = co_await admission.wait();
    }
    if (signal.aborted()) {
      if (dispatch) {
        rt::Promise<void> cancellation(dispatch->cancelBeforeTransport());
        co_await cancellation.wait();
      } else {
        co_await rt::microtask();
      }
      throw LiquidError("liquid_upstream_unreachable", 502, std::nullopt, true);
    }
    if (dispatch) dispatch->markTransportStarted();
    if (input.hooks && input.hooks->onDispatch) input.hooks->onDispatch();

    const auto fetcher = input.fetcher ? input.fetcher : rt::globalFetch();
    for (int attempt = 0; attempt < 2; ++attempt) {
      if (signal.aborted()) throw LiquidError("liquid_upstream_unreachable", 502, std::nullopt, true);
      rt::Response response;
      try {
        rt::RequestInit request;
        request.method = "POST";
        request.headers = rt::Headers{{"accept", "application/json"}, {"authorization", "Bearer " + *apiKey}, {"content-type", "application/json"}};
        request.body = rt::jsonStringify(input.body);
        request.signal = signal;
        rt::RequestInfo destination{std::string(LIQUID_DECISIONS_URL)};
        rt::Promise<rt::Response> transport(fetcher(destination, request));
        response = co_await transport.wait();
      } catch (...) {
        if (input.signal && input.signal->aborted()) throw;
        throw LiquidError("liquid_upstream_unreachable", 502);
      }
      if (input.hooks && input.hooks->onHeaders) input.hooks->onHeaders();
      if (!response.ok()) {
        const double upstreamStatus = response.status();
        rt::Promise<void> cancelling(cancelBody(response));
        co_await cancelling.wait();
        if (upstreamStatus >= 500 && upstreamStatus <= 599 && attempt == 0 && !signal.aborted()) continue;
        const double status = upstreamStatus == 400 || upstreamStatus == 413 || upstreamStatus == 422 || upstreamStatus == 429 ? upstreamStatus : 502;
        throw LiquidError("liquid_upstream_error", status, upstreamStatus);
      }
      json::value payload;
      rt::Promise<json::value> decoding(response.json());
      auto ignoring = decoding.catch_([](rt::Reason) { return json::value(nullptr); });
      payload = co_await ignoring.wait();
      if (!utils::isRecord(payload) || payload.is_array()) {
        rt::Promise<void> cancelling(cancelBody(response));
        co_await cancelling.wait();
        throw LiquidError("liquid_upstream_invalid_response", 502);
      }
      co_return payload.as_object();
    }
    throw LiquidError("liquid_upstream_error", 502, 500);
  }
}
