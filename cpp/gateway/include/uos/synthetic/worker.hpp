#pragma once

#include "uos/deepseek/waterfall.hpp"
#include "uos/synthetic/orchestrator.hpp"
#include "uos/synthetic/worker_policy.hpp"

namespace uos::synthetic::worker {
  inline constexpr std::string_view MODEL_ID = "ubiquity/worker";
  inline constexpr std::string_view DISPLAY_NAME = "Ubiquity Worker";
  inline constexpr std::string_view DESCRIPTION =
    "Worker model selected from eligible routes using capability and observed request efficiency.";
  inline constexpr double CREATED = 1'798'243'200;

  inline bool isWorkerModel(std::string_view id) { return rt::toLowerCase(rt::trim(id)) == MODEL_ID; }

  inline bool catalogEnabled(const std::optional<provider::selection::ProviderSelection>& selection) {
    return provider::selection::isProviderEnabled("ubiquity", selection) &&
      (orchestrator::catalogEnabled(selection) || deepseek::waterfall::deepSeekWaterfallCatalogEnabled(selection));
  }

  inline orchestrator::CatalogContract catalogContract(bool subscription, bool deepSeek) {
    auto result = subscription ? orchestrator::catalogContract() : orchestrator::CatalogContract{.context_window = 0};
    if (deepSeek) result.context_window = std::max(result.context_window, deepseek::waterfall::DEEPSEEK_WATERFALL_CONTEXT_WINDOW_TOKENS);
    if (result.context_window == 0) result.context_window = orchestrator::ADVERTISED_CONTEXT_WINDOW_CAP;
    if (deepSeek) {
      for (const auto effort : deepseek::waterfall::DEEPSEEK_WATERFALL_REASONING_LEVELS) {
        if (std::find(result.reasoning_levels.begin(), result.reasoning_levels.end(), effort) == result.reasoning_levels.end())
          result.reasoning_levels.emplace_back(effort);
      }
    }
    if (std::find(result.reasoning_levels.begin(), result.reasoning_levels.end(), "max") != result.reasoning_levels.end() &&
        std::find(result.reasoning_levels.begin(), result.reasoning_levels.end(), "ultra") == result.reasoning_levels.end())
      result.reasoning_levels.emplace_back("ultra");
    std::sort(result.reasoning_levels.begin(), result.reasoning_levels.end(), [](const auto& lhs, const auto& rhs) {
      return orchestrator::reasoningLevelRank(lhs) < orchestrator::reasoningLevelRank(rhs);
    });
    result.default_reasoning_level = subscription ? orchestrator::defaultReasoningLevelFor(result.reasoning_levels)
      : std::string(deepseek::waterfall::DEEPSEEK_WATERFALL_DEFAULT_REASONING_LEVEL);
    return result;
  }

  inline std::optional<std::string> explicitEffort(const json::object& record) {
    if (const auto* reasoning = rt::getObject(record, "reasoning")) {
      if (const auto effort = rt::getString(*reasoning, "effort")) return rt::toLowerCase(rt::trim(*effort));
    }
    if (const auto effort = rt::getString(record, "reasoning_effort")) return rt::toLowerCase(rt::trim(*effort));
    return std::nullopt;
  }

  inline std::optional<std::string> benchmarkKey(std::string_view id) {
    if (const auto deepSeek = deepSeekBenchmarkId(id)) return deepSeek;
    return models::family_latest::canonicalGatewayModelId(id, true);
  }

  inline std::optional<std::string> benchmarkKeyFromAaSlug(std::string_view slug) {
    if (const auto exact = benchmarkKey(slug)) return exact;
    for (const auto effort : orchestrator::SUPPORTED_REASONING_LEVELS) {
      const std::string suffix = "-" + std::string(effort);
      if (!slug.ends_with(suffix)) continue;
      if (const auto model = benchmarkKey(slug.substr(0, slug.size() - suffix.size()))) return *model + suffix;
    }
    return std::nullopt;
  }

  inline std::optional<Benchmark> findBenchmark(const Benchmarks& benchmarks, const Route& route) {
    const auto key = benchmarkKey(route.model);
    if (!key) return std::nullopt;
    if (const auto found = benchmarks.find(*key + "-" + route.effort); found != benchmarks.end()) return found->second;
    if (const auto found = benchmarks.find(*key); found != benchmarks.end()) return found->second;
    return std::nullopt;
  }

  inline bool hasTierBenchmark(const Benchmarks& benchmarks, const Route& route) {
    const auto key = benchmarkKey(route.model);
    return key && benchmarks.contains(*key + "-" + route.effort);
  }

  inline void insertBenchmark(Benchmarks& rows, std::string key, Benchmark benchmark) {
    constexpr std::size_t maxRows = 192;
    // Preserve the family benchmark independently of the subscription table's
    // top-score truncation. A DeepSeek score can define the capability floor.
    const auto priority = [](const auto& entry) {
      return std::pair{entry.first.starts_with("deepseek-v"), entry.second.intelligence};
    };
    if (const auto found = rows.find(key); found != rows.end()) {
      if (benchmark.intelligence > found->second.intelligence) found->second = benchmark;
    } else if (rows.size() < maxRows) {
      rows.emplace(std::move(key), benchmark);
    } else {
      const auto weakest = std::min_element(rows.begin(), rows.end(), [&](const auto& left, const auto& right) {
        return priority(left) < priority(right);
      });
      const auto value = std::pair{key.starts_with("deepseek-v"), benchmark.intelligence};
      if (value > priority(*weakest)) {
        rows.erase(weakest);
        rows.emplace(std::move(key), benchmark);
      }
    }
  }

  inline Benchmarks benchmarksFromPages(const json::array& pages) {
    Benchmarks result;
    for (const auto& page : pages) {
      const auto* rows = rt::getArray(page, "data");
      if (!rows) continue;
      for (const auto& row : *rows) {
        const auto slug = rt::getString(row, "slug");
        const auto score = orchestrator::suppliedRankingScore(row);
        if (!slug || !score || *score <= 0) continue;
        const auto key = benchmarkKeyFromAaSlug(*slug);
        if (!key) continue;
        const auto positive = [](const json::object* object, std::string_view field) {
          auto value = object ? rt::getNumber(*object, field) : std::nullopt;
          if (value && (!usableMeasurement(*value) || *value == 0)) value.reset();
          return value;
        };
        auto speed = positive(rt::getObject(row, "performance"), "median_output_tokens_per_second");
        if (!speed) speed = positive(rt::getObject(row, "performance_v3"), "mean_output_tokens_per_second");
        const auto* cost = rt::getObject(row, "artificial_analysis_intelligence_index_cost");
        const auto costPerTask = positive(cost ? rt::getObject(*cost, "cost_per_task") : nullptr, "total_cost");
        insertBenchmark(result, *key, {*score, speed, costPerTask});
      }
    }
    return result;
  }

  rt::Task<rt::Response> handleWorkerResponses(rt::Request req, json::object record,
    const openai_telemetry::UsageContext* context);
}
