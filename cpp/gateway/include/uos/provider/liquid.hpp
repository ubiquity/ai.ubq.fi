#pragma once
// Liquid AI's native TypeSafe System One decision endpoint.
//
// The provider is deliberately not part of the selectable provider/catalog
// roster. Only the `/v1/decisions` handler may call it, and only for the pinned
// d1.3-ultra gateway alias.
#include "uos/api_key_policy.hpp"
#include "uos/rt/abort.hpp"
#include "uos/rt/async.hpp"
#include "uos/rt/error.hpp"
#include "uos/rt/fetch.hpp"
#include "uos/rt/http.hpp"
#include "uos/rt/kv.hpp"
#include "uos/rt/nullable.hpp"
#include "uos/rt/prelude.hpp"

#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <string_view>

namespace uos::provider::liquid {
  inline constexpr std::string_view LIQUID_API_KEY_ENV = "UOS_GATEWAY_LIQUID_API_KEY";
  inline constexpr std::string_view LIQUID_MONTHLY_USD_CAP_ENV = "UOS_GATEWAY_LIQUID_MONTHLY_USD_CAP";
  inline constexpr std::string_view LIQUID_DECISIONS_URL = "https://api.liquid.ai/decisions/v1/systemone";
  inline constexpr std::string_view LIQUID_D1_ULTRA_MODEL = "d1.3-ultra";
  /** A total deadline across the one retry, comfortably inside the watchdog's 25 seconds. */
  inline constexpr double LIQUID_DECISIONS_TIMEOUT_MS = 20'000;
  inline constexpr double LIQUID_DEFAULT_MONTHLY_USD_CAP = 2;
  inline constexpr std::uint64_t LIQUID_MICRO_USD_PER_USD = 1'000'000;

  using LiquidFetch = rt::Fetch;

  class LiquidError : public rt::JsError {
  public:
    std::string code;
    double status;
    std::optional<double> upstreamStatus;
    bool beforeTransport;
    explicit LiquidError(std::string code_, double status_, std::optional<double> upstreamStatus_ = std::nullopt, bool beforeTransport_ = false)
      : rt::JsError(code_, "LiquidError"), code(std::move(code_)), status(status_), upstreamStatus(upstreamStatus_), beforeTransport(beforeTransport_) {}
  };

  struct LiquidDispatchHooks {
    std::function<rt::Task<std::optional<api_key_policy::ApiKeyProviderDispatch>>()> beforeDispatch{};
    std::function<void()> onDispatch{};
    std::function<void()> onHeaders{};
  };

  struct LiquidDecisionInput {
    json::object body;
    rt::Nullable<std::string> apiKey{};
    LiquidFetch fetcher{};
    std::optional<double> timeoutMs{};
    std::optional<LiquidDispatchHooks> hooks{};
    std::optional<rt::AbortSignal> signal{};
  };

  /** The configured key, or null when the provider is disabled. Never logs the value. */
  std::optional<std::string> readLiquidApiKey();

  /**
   * Resolve only `~liquid/d1-ultra-latest`, its current gateway resolution
   * (`liquid/d1.3-ultra-20261130`), and the exact Liquid ids to `d1.3-ultra`.
   * Every other model returns null; no other Liquid decision model is reachable.
   */
  std::optional<std::string> liquidDecisionModelFor(std::string_view model);

  /** Monthly hard-cap in micro-USD; invalid or absent configuration uses $2. */
  std::uint64_t readLiquidMonthlyUsdCapMicros();

  rt::KvKey liquidMonthlySpendKey(double nowMs);
  /** null means the gateway usage ledger was unavailable or malformed. */
  rt::Task<std::optional<std::uint64_t>> readLiquidMonthlySpendMicros();
  rt::Task<bool> recordLiquidMonthlySpendMicros(std::uint64_t micros);

  /** The response's `usage.cost` rounded to micro-USD. Missing or invalid cost is zero. */
  std::uint64_t liquidUsageCostMicros(const json::value& payload);

  /**
   * POST the native System One body to Liquid. A missing key is a 503, one 5xx
   * response is retried, and the caller's abort signal is preserved.
   */
  rt::Task<json::object> fetchLiquidDecisions(const LiquidDecisionInput& input);
}
