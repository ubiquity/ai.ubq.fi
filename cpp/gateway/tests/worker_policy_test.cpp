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

TEST("worker policy: exact benchmark versions, effort suffixes, and nested throughput") {
  const auto numberOrNull = [](std::optional<double> value) {
    return value ? json::value(*value) : json::value(nullptr);
  };
  const auto row = [&](std::string_view slug, double intelligence,
                       std::optional<double> median, std::optional<double> mean) {
    return json::object{
      {"slug", slug},
      {"evaluations", json::object{{"artificial_analysis_intelligence_index", intelligence}}},
      {"performance", json::object{{"median_output_tokens_per_second", numberOrNull(median)}}},
      {"performance_v3", json::object{{"mean_output_tokens_per_second", numberOrNull(mean)}}},
      {"artificial_analysis_intelligence_index_cost", json::object{{"cost_per_task", json::object{{"total_cost", 0.01}}}}},
    };
  };
  const auto benchmarks = worker::benchmarksFromPages(json::array{json::object{{"data", json::array{
    row("gpt-9-5-terra", 55, std::nullopt, 100), row("gpt-9-5-terra-high", 65, 120, 999),
    row("gpt-9-15-terra", 75, std::nullopt, 130), row("deepseek-v8-2-flash", 60, std::nullopt, 140),
    row("gpt-9-5-terra-preview", 999, std::nullopt, 999), row("deepseek-flash", 999, std::nullopt, 999),
  }}}});
  auto value = candidate("gpt-9.5-terra", worker::Funding::subscription);
  auto generic = worker::findBenchmark(benchmarks, value.route);
  ASSERT(generic);
  EXPECT_EQ(generic->intelligence, 55);
  EXPECT_EQ(generic->outputTokensPerSecond, std::optional<double>(100));
  value.route.effort = "high";
  auto exact = worker::findBenchmark(benchmarks, value.route);
  ASSERT(exact);
  EXPECT_EQ(exact->intelligence, 65);
  EXPECT_EQ(exact->outputTokensPerSecond, std::optional<double>(120));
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

TEST("worker policy: observed delivery efficiency outranks throughput and worker intelligence") {
  auto observed = candidate("observed", worker::Funding::subscription, 45);
  observed.evidence = {4, 4, 120, 200};
  observed.benchmarkOutputTokensPerSecond = 40;
  auto fast = candidate("fast", worker::Funding::subscription, 50);
  fast.benchmarkOutputTokensPerSecond = 200;
  auto smart = candidate("smart", worker::Funding::subscription, 95);
  smart.benchmarkOutputTokensPerSecond = 80;
  auto routes = std::vector{smart, fast, observed};
  worker::rankCandidates(routes, routes.end());
  EXPECT_EQ(routes.at(0).route.model, std::string("observed"));
  EXPECT_EQ(routes.at(1).route.model, std::string("fast"));
  EXPECT_EQ(routes.at(2).route.model, std::string("smart"));
  auto reliable = candidate("reliable", worker::Funding::subscription, 45);
  reliable.evidence = {4, 4, 300, 900};
  reliable.benchmarkOutputTokensPerSecond = 10;
  auto flaky = candidate("flaky", worker::Funding::subscription, 95);
  flaky.evidence = {4, 2, 10, 50};
  flaky.benchmarkOutputTokensPerSecond = 500;
  routes = {flaky, reliable};
  worker::rankCandidates(routes, routes.end());
  EXPECT_EQ(routes.front().route.model, std::string("reliable"));
  auto failed = candidate("failed", worker::Funding::subscription, 95);
  failed.evidence = {3, 0, 10, 50};
  failed.benchmarkOutputTokensPerSecond = 999;
  auto cold = candidate("cold", worker::Funding::subscription, 45);
  cold.benchmarkOutputTokensPerSecond = 1;
  routes = {failed, cold};
  worker::rankCandidates(routes, routes.end());
  EXPECT_EQ(routes.front().route.model, std::string("cold"));
  // Intelligence never breaks a worker tie; the deterministic route order does.
  auto alpha = candidate("alpha", worker::Funding::subscription, 10);
  alpha.benchmarkOutputTokensPerSecond = 100;
  auto omega = candidate("omega", worker::Funding::subscription, 99);
  omega.benchmarkOutputTokensPerSecond = 100;
  routes = {omega, alpha};
  worker::rankCandidates(routes, routes.end());
  EXPECT_EQ(routes.front().route.model, std::string("alpha"));
}

TEST("worker policy: comparable metered charges order metered routes and subscriptions use throughput") {
  auto one = candidate("one", worker::Funding::metered, 95);
  one.benchmarkOutputTokensPerSecond = 50;
  one.evidence = {3, 3, 1000, 1500, worker::Charge{worker::ChargeUnit::surplus_microcredits, 10}};
  auto two = candidate("two", worker::Funding::metered, 45);
  two.benchmarkOutputTokensPerSecond = 150;
  two.evidence = {3, 3, 700, 1200, worker::Charge{worker::ChargeUnit::surplus_microcredits, 20}};
  auto routes = std::vector{one, two};
  worker::rankCandidates(routes, routes.end());
  EXPECT_EQ(routes.front().route.model, std::string("one"));
  one.route.funding = worker::Funding::subscription;
  one.evidence.chargePerDelivery.reset();
  two.route.funding = worker::Funding::subscription;
  two.evidence.chargePerDelivery.reset();
  routes = {one, two};
  worker::rankCandidates(routes, routes.end());
  EXPECT_EQ(routes.front().route.model, std::string("two"));
  // Different charge units are not comparable, so throughput remains the order.
  one.route.funding = worker::Funding::metered;
  two.route.funding = worker::Funding::metered;
  one.evidence.chargePerDelivery = worker::Charge{worker::ChargeUnit::usd, 1};
  two.evidence.chargePerDelivery = worker::Charge{worker::ChargeUnit::surplus_microcredits, 100};
  routes = {one, two};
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
