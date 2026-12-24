#pragma once

#include "uos/rt/json.hpp"
#include "uos/rt/number.hpp"
#include "uos/rt/regex.hpp"
#include "uos/rt/string.hpp"

#include <algorithm>
#include <deque>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <tuple>
#include <vector>

namespace uos::synthetic::worker {
  enum class Funding { subscription, metered };
  enum class ChargeUnit { surplus_microcredits, usd };

  struct Benchmark {
    double intelligence;
    std::optional<double> outputTokensPerSecond{};
    // Published list-price cost of one benchmark task at this effort. It compares
    // token efficiency between models and is not what the gateway pays.
    std::optional<double> costPerTask{};
  };
  using Benchmarks = std::map<std::string, Benchmark>;

  struct Route {
    std::string provider;
    std::string model;
    std::string effort;
    Funding funding;
    std::string requestClass;
    friend auto operator<=>(const Route&, const Route&) = default;
  };

  struct Charge {
    ChargeUnit unit;
    double amount;
  };

  struct Observation {
    double atMs;
    bool delivered;
    double elapsedMs;
    std::optional<double> totalTokens{};
    std::optional<Charge> charge{};
    std::optional<double> freshInputTokens{};
    std::optional<double> cachedInputTokens{};
    std::optional<double> cacheWriteTokens{};
    std::optional<double> outputTokens{};
    std::optional<std::string> group{};
  };

  struct Evidence {
    std::size_t observations = 0;
    std::size_t delivered = 0;
    std::optional<double> elapsedMsPerDelivery{};
    std::optional<double> tokensPerDelivery{};
    std::optional<Charge> chargePerDelivery{};
    std::optional<double> freshInputTokensPerDelivery{};
    std::optional<double> cachedInputTokensPerDelivery{};
    std::optional<double> cacheWriteTokensPerDelivery{};
    std::optional<double> outputTokensPerDelivery{};
  };

  inline constexpr std::size_t MIN_COMPARABLE_OBSERVATIONS = 3;
  inline constexpr std::size_t MAX_OBSERVATIONS_PER_ROUTE = 16;
  inline constexpr std::size_t MAX_OBSERVED_ROUTES = 128;
  inline constexpr double OBSERVATION_TTL_MS = 6 * 60 * 60'000.0;

  inline bool usableMeasurement(double value) { return rt::Number::isFinite(value) && value >= 0; }

  class RecentObservations {
  public:
    void append(const Route& route, Observation sample, std::optional<std::string> group = std::nullopt) {
      std::lock_guard lock(mutex_);
      auto destination = observations_.find(route);
      sample.group = std::move(group);
      if (sample.group) {
        // Tool turns often grow into a different prompt-size bucket after an
        // earlier request. Keep a provider/model/effort turn in its first
        // observed bucket so its retries do not become new deliveries.
        for (auto it = observations_.begin(); it != observations_.end(); ++it) {
          const auto& key = it->first;
          if (key.provider != route.provider || key.model != route.model || key.effort != route.effort || key.funding != route.funding)
            continue;
          auto& turns = it->second;
          const auto existing = std::find_if(turns.begin(), turns.end(), [&sample](const auto& old) {
            return old.group == sample.group && sample.atMs >= old.atMs && sample.atMs - old.atMs <= OBSERVATION_TTL_MS;
          });
          if (existing == turns.end()) continue;
          sample.delivered = existing->delivered || sample.delivered;
          sample.elapsedMs += existing->elapsedMs;
          sample.totalTokens = combined(sample.totalTokens, existing->totalTokens);
          sample.freshInputTokens = combined(sample.freshInputTokens, existing->freshInputTokens);
          sample.cachedInputTokens = combined(sample.cachedInputTokens, existing->cachedInputTokens);
          sample.cacheWriteTokens = combined(sample.cacheWriteTokens, existing->cacheWriteTokens);
          sample.outputTokens = combined(sample.outputTokens, existing->outputTokens);
          if (sample.charge && existing->charge && sample.charge->unit == existing->charge->unit) {
            sample.charge->amount += existing->charge->amount;
          } else {
            sample.charge.reset();
          }
          turns.erase(existing);
          destination = it;
          break;
        }
      }
      if (destination == observations_.end()) {
        if (observations_.size() >= MAX_OBSERVED_ROUTES) {
          const auto oldest = std::min_element(observations_.begin(), observations_.end(), [](const auto& left, const auto& right) {
            return left.second.back().atMs < right.second.back().atMs;
          });
          observations_.erase(oldest);
        }
        destination = observations_.try_emplace(route).first;
      }
      auto& samples = destination->second;
      samples.push_back(std::move(sample));
      if (samples.size() > MAX_OBSERVATIONS_PER_ROUTE) samples.pop_front();
    }

    Evidence comparable(const Route& route, double nowMs) const {
      std::lock_guard lock(mutex_);
      const auto found = observations_.find(route);
      if (found == observations_.end()) return {};
      Evidence result;
      std::size_t timeSamples = 0;
      double elapsed = 0;
      double charges = 0;
      std::size_t chargeSamples = 0;
      std::optional<ChargeUnit> chargeUnit;
      std::optional<double> total = 0;
      std::optional<double> fresh = 0;
      std::optional<double> cached = 0;
      std::optional<double> write = 0;
      std::optional<double> output = 0;
      for (const auto& sample : found->second) {
        if (sample.atMs > nowMs || nowMs - sample.atMs > OBSERVATION_TTL_MS) continue;
        ++result.observations;
        if (sample.delivered) ++result.delivered;
        if (usableMeasurement(sample.elapsedMs)) { elapsed += sample.elapsedMs; ++timeSamples; }
        total = combined(total, sample.totalTokens);
        fresh = combined(fresh, sample.freshInputTokens);
        cached = combined(cached, sample.cachedInputTokens);
        write = combined(write, sample.cacheWriteTokens);
        output = combined(output, sample.outputTokens);
        if (route.funding == Funding::metered && sample.charge && usableMeasurement(sample.charge->amount)) {
          if (!chargeUnit) chargeUnit = sample.charge->unit;
          if (*chargeUnit == sample.charge->unit) { charges += sample.charge->amount; ++chargeSamples; }
        }
      }
      if (result.delivered == 0) return result;
      const auto denominator = static_cast<double>(result.delivered);
      if (timeSamples == result.observations) result.elapsedMsPerDelivery = elapsed / denominator;
      const auto perDelivery = [denominator](std::optional<double> value) {
        return value ? std::optional(*value / denominator) : std::nullopt;
      };
      result.tokensPerDelivery = perDelivery(total);
      result.freshInputTokensPerDelivery = perDelivery(fresh);
      result.cachedInputTokensPerDelivery = perDelivery(cached);
      result.cacheWriteTokensPerDelivery = perDelivery(write);
      result.outputTokensPerDelivery = perDelivery(output);
      if (chargeSamples == result.observations && chargeUnit) result.chargePerDelivery = Charge{*chargeUnit, charges / denominator};
      return result;
    }

  private:
    static std::optional<double> combined(std::optional<double> a, std::optional<double> b) {
      if (!a || !b || !usableMeasurement(*a) || !usableMeasurement(*b) || !usableMeasurement(*a + *b)) return std::nullopt;
      return *a + *b;
    }

    mutable std::mutex mutex_;
    std::map<Route, std::deque<Observation>> observations_;
  };

  inline json::value chargeJson(std::optional<Charge> charge) {
    if (!charge) return nullptr;
    return json::object{{"amount", charge->amount},
      {"unit", charge->unit == ChargeUnit::surplus_microcredits ? "surplus_microcredits" : "USD"}};
  }

  inline RecentObservations& recentObservations() {
    static RecentObservations observations;
    return observations;
  }

  // Provider aliases such as "deepseek-flash" and "latest" deliberately do not
  // match a benchmark published for a particular version.
  inline std::optional<std::string> deepSeekBenchmarkId(std::string_view id) {
    auto leaf = rt::toLowerCase(id.substr(id.find_last_of('/') == id.npos ? 0 : id.find_last_of('/') + 1));
    static const rt::Regex exact{R"(^deepseek-v([0-9]+(?:[.-][0-9]+)*)-flash$)"};
    const auto match = exact.exec(leaf);
    if (!match || !(*match)[1]) return std::nullopt;
    auto version = *(*match)[1];
    std::replace(version.begin(), version.end(), '.', '-');
    return "deepseek-v" + version + "-flash";
  }

  struct Candidate {
    Route route;
    bool deepSeek = false;
    std::optional<double> capability{};
    Evidence evidence{};
    bool defaultEffort = false;
    std::optional<double> benchmarkOutputTokensPerSecond{};
    std::optional<double> benchmarkCostPerTask{};
  };

  inline bool measured(const Candidate& candidate) { return candidate.evidence.observations >= MIN_COMPARABLE_OBSERVATIONS; }
  inline bool hasDeliveryEvidence(const Candidate& candidate) { return measured(candidate) && candidate.evidence.delivered > 0; }

  enum class SelectionBasis { delivery_proxy, benchmark_proxy, unmeasured };

  inline SelectionBasis selectionBasis(const Candidate& candidate) {
    if (hasDeliveryEvidence(candidate)) return SelectionBasis::delivery_proxy;
    if (candidate.capability) return SelectionBasis::benchmark_proxy;
    return SelectionBasis::unmeasured;
  }

  inline std::string_view selectionBasisName(SelectionBasis basis) {
    if (basis == SelectionBasis::delivery_proxy) return "delivery_proxy";
    if (basis == SelectionBasis::benchmark_proxy) return "artificial_analysis_proxy";
    return "insufficient_evidence";
  }

  inline bool passesCapabilityFloor(const Candidate& candidate, std::optional<double> floor) {
    return !floor || !candidate.capability || *candidate.capability >= *floor;
  }

  // Derive a strict ordering for the entire comparison set. Using a
  // pairwise choice of metric for candidates with missing data would allow
  // cycles, e.g. speed on one pair and cost on another.
  inline void rankCandidates(std::vector<Candidate>& candidates, std::vector<Candidate>::iterator end,
                             std::optional<std::vector<Candidate>::iterator> start = std::nullopt) {
    const auto begin = start.value_or(candidates.begin());
    const auto eligibleCost = [](const Candidate& row) {
      return row.route.funding == Funding::metered && hasDeliveryEvidence(row) && row.evidence.chargePerDelivery.has_value();
    };
    const bool canCompareCost = begin != end && eligibleCost(*begin) &&
      std::all_of(begin, end, [&](const auto& row) {
        return eligibleCost(row) && row.evidence.chargePerDelivery->unit == begin->evidence.chargePerDelivery->unit;
      });
    std::stable_sort(begin, end, [&](const auto& left, const auto& right) {
      const auto key = [&](const Candidate& row) {
        const bool enough = measured(row);
        const bool delivered = hasDeliveryEvidence(row);
        const bool observedUnreliable = enough && row.evidence.delivered == 0;
        const double ratio = enough ? static_cast<double>(row.evidence.delivered) / static_cast<double>(row.evidence.observations) : 0;
        const double cost = canCompareCost ? row.evidence.chargePerDelivery->amount : 0;
        // Failed deliveries repeat the work, so they raise the expected task cost.
        const double taskCost = row.benchmarkCostPerTask ? *row.benchmarkCostPerTask / (delivered ? ratio : 1) : 0;
        return std::tuple{
          observedUnreliable,
          cost,
          !row.benchmarkCostPerTask.has_value(),
          taskCost,
          !delivered,
          -ratio,
          delivered ? row.evidence.elapsedMsPerDelivery.value_or(rt::Number::POSITIVE_INFINITY) : rt::Number::POSITIVE_INFINITY,
          delivered ? row.evidence.tokensPerDelivery.value_or(rt::Number::POSITIVE_INFINITY) : rt::Number::POSITIVE_INFINITY,
          // Within cold alternatives prefer a benchmark-backed efficient worker.
          !row.capability.has_value(),
          -row.benchmarkOutputTokensPerSecond.value_or(0),
          !(row.deepSeek && row.capability.has_value()),
          -row.capability.value_or(0),
          !row.defaultEffort,
          row.route.model, row.route.provider, row.route.effort
        };
      };
      return key(left) < key(right);
    });
  }
}
