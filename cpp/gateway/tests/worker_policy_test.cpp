// Links: (none)
#include "uos/synthetic/worker.hpp"
#include "uos/rt/test.hpp"

using namespace uos;
namespace worker = synthetic::worker;

namespace {
  worker::Candidate candidate(std::string model, worker::Funding funding, std::optional<double> capability = std::nullopt) {
    return {{"provider", std::move(model), "medium", funding, "responses:text:9:unknown"}, false, capability};
  }
}

TEST("worker policy: exact benchmark versions and effort suffixes outrank generic scores") {
  const auto row = [](std::string_view slug, double intelligence, double speed) {
    return json::object{{"slug", slug},
      {"evaluations", json::object{{"artificial_analysis_intelligence_index", intelligence}}},
      {"performance", json::object{{"median_output_tokens_per_second", nullptr}}},
      {"performance_v3", json::object{{"mean_output_tokens_per_second", speed}}},
      {"artificial_analysis_intelligence_index_cost", json::object{{"cost_per_task", json::object{{"total_cost", speed / 100}}}}}};
  };
  const auto benchmarks = worker::benchmarksFromPages(json::array{json::object{{"data", json::array{
    row("gpt-9-5-terra", 55, 100), row("gpt-9-5-terra-high", 65, 120),
    row("gpt-9-15-terra", 75, 130), row("deepseek-v8-2-flash", 60, 140),
    row("gpt-9-5-terra-preview", 999, 999), row("deepseek-flash", 999, 999),
  }}}});
  auto value = candidate("gpt-9.5-terra", worker::Funding::subscription);
  auto generic = worker::findBenchmark(benchmarks, value.route);
  ASSERT(generic);
  EXPECT_EQ(generic->intelligence, 55);
  value.route.effort = "high";
  auto exact = worker::findBenchmark(benchmarks, value.route);
  ASSERT(exact);
  EXPECT_EQ(exact->intelligence, 65);
  EXPECT_EQ(exact->outputTokensPerSecond, std::optional<double>(120));
  EXPECT_EQ(exact->costPerTask, std::optional<double>(1.2));
  value.route.model = "deepseek-ai/DeepSeek-V8.2-Flash";
  ASSERT(worker::findBenchmark(benchmarks, value.route));
  EXPECT_EQ(worker::findBenchmark(benchmarks, value.route)->intelligence, 60);
  value.route.model = "deepseek-flash";
  EXPECT(!worker::findBenchmark(benchmarks, value.route));
  value.capability = 55;
  EXPECT(!worker::passesCapabilityFloor(value, 60));
  value.capability.reset();
  EXPECT(worker::passesCapabilityFloor(value, 60));
}

TEST("worker policy: scoped turn samples count retries and do not infer missing charges") {
  auto route = candidate("deepseek-v8.2-flash", worker::Funding::metered).route;
  route.provider = "surplus";
  worker::RecentObservations observations;
  observations.append(route, {1, false, 90, 17, worker::Charge{worker::ChargeUnit::surplus_microcredits, 20}, 6, 4, 0, 7}, "group-one");
  auto largerPrompt = route;
  largerPrompt.requestClass = "responses:text:10:unknown";
  observations.append(largerPrompt, {2, true, 100, 33, worker::Charge{worker::ChargeUnit::surplus_microcredits, 30}, 6, 15, 0, 12}, "group-one");
  auto evidence = observations.comparable(route, 3);
  EXPECT_EQ(evidence.observations, std::size_t{1});
  EXPECT_EQ(evidence.delivered, std::size_t{1});
  EXPECT_EQ(evidence.elapsedMsPerDelivery, std::optional<double>(190));
  EXPECT_EQ(evidence.tokensPerDelivery, std::optional<double>(50));
  EXPECT_EQ(evidence.freshInputTokensPerDelivery, std::optional<double>(12));
  EXPECT_EQ(evidence.cachedInputTokensPerDelivery, std::optional<double>(19));
  EXPECT_EQ(evidence.cacheWriteTokensPerDelivery, std::optional<double>(0));
  EXPECT_EQ(evidence.outputTokensPerDelivery, std::optional<double>(19));
  ASSERT(evidence.chargePerDelivery);
  EXPECT_EQ(evidence.chargePerDelivery->amount, 50);
  observations.append(route, {4, false, 50}, "group-two");
  evidence = observations.comparable(route, 5);
  EXPECT_EQ(evidence.observations, std::size_t{2});
  EXPECT_EQ(evidence.delivered, std::size_t{1});
  EXPECT(!evidence.chargePerDelivery);
  EXPECT(!evidence.tokensPerDelivery);
  auto another = route;
  another.requestClass = "responses:tools:9:unknown";
  EXPECT_EQ(observations.comparable(another, 5).observations, std::size_t{0});
  EXPECT_EQ(observations.comparable(route, 5 + worker::OBSERVATION_TTL_MS).observations, std::size_t{0});
}

TEST("worker policy: published task cost picks an efficient qualified worker over the smartest model") {
  auto smartest = candidate("smartest", worker::Funding::subscription, 59);
  smartest.benchmarkCostPerTask = 1.62;
  smartest.benchmarkOutputTokensPerSecond = 200;
  auto efficient = candidate("efficient", worker::Funding::subscription, 48);
  efficient.benchmarkCostPerTask = 0.47;
  auto unknown = candidate("unknown", worker::Funding::subscription, 65);
  auto routes = std::vector{unknown, smartest, efficient};
  worker::rankCandidates(routes, routes.end());
  EXPECT_EQ(routes.at(0).route.model, std::string("efficient"));
  EXPECT_EQ(routes.at(1).route.model, std::string("smartest"));
  // A fast observed route does not displace a cheaper one that has no samples yet.
  smartest.evidence = {3, 3, 100, 100};
  routes = {smartest, efficient};
  worker::rankCandidates(routes, routes.end());
  EXPECT_EQ(routes.front().route.model, std::string("efficient"));
  // Delivering one turn in four makes the cheaper model cost more per delivery.
  efficient.evidence = {4, 1, 100, 100};
  routes = {efficient, smartest};
  worker::rankCandidates(routes, routes.end());
  EXPECT_EQ(routes.front().route.model, std::string("smartest"));
}

TEST("worker policy: observed cost orders comparable metered tiers and missing data stays unknown") {
  auto low = candidate("one", worker::Funding::metered, 65);
  auto high = candidate("two", worker::Funding::metered, 70);
  low.evidence = {3, 3, 1000, 1500, worker::Charge{worker::ChargeUnit::surplus_microcredits, 10}};
  high.evidence = {3, 3, 700, 1200, worker::Charge{worker::ChargeUnit::surplus_microcredits, 20}};
  auto routes = std::vector{high, low};
  worker::rankCandidates(routes, routes.end());
  EXPECT_EQ(routes.front().route.model, std::string("one"));
  high.route.funding = worker::Funding::subscription;
  high.evidence.chargePerDelivery.reset();
  routes = {low, high};
  worker::rankCandidates(routes, routes.end());
  EXPECT_EQ(routes.front().route.model, std::string("two"));
  auto unavailable = candidate("three", worker::Funding::subscription);
  unavailable.evidence = {3, 0};
  auto unmeasured = candidate("four", worker::Funding::subscription);
  routes = {unavailable, unmeasured};
  worker::rankCandidates(routes, routes.end());
  EXPECT_EQ(routes.front().route.model, std::string("four"));
  EXPECT_EQ(worker::selectionBasisName(worker::selectionBasis(routes.front())), std::string_view("insufficient_evidence"));
}
