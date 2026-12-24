#include "uos/catalog/index.hpp"
#include "uos/catalog/store.hpp"
#include "uos/models/catalog.hpp"
#include "uos/runtime/http_tasks.hpp"

ASYNC_TEST("worker handler: both inference endpoints select a live tier and preserve client errors") {
  Fixture fixture;
  const std::string earlier = "gpt-8.1-terra";
  const std::string better = "gpt-9.1-astra";
  co_await fixture.seed({earlier, better});
  co_await fixture.setWhitelist(std::vector<std::string>{"ubiquity/worker"});
  const double benchmark_time = rt::dateNow();
  co_await fixture.put(rt::KvKey{"uos_ai", "orchestrator_ranking", "v1"},
    json::object{{"generated_at_ms", benchmark_time},
      {"rows", json::array{
        json::object{{"slug", "gpt-8-1-terra"}, {"score", 70}},
        json::object{{"slug", "gpt-9-1-astra"}, {"score", 51}}}},
      {"worker_benchmarks", json::array{
        json::object{{"id", "gpt-8-1-terra"}, {"intelligence", 70}, {"output_tokens_per_second", 50}},
        json::object{{"id", "gpt-9-1-astra"}, {"intelligence", 51}, {"output_tokens_per_second", 200}}}},
      {"worker_benchmarks_generated_at_ms", benchmark_time},
      {"worker_benchmarks_version", 1.0}});
  bool reject = true;
  FakeUpstream upstream([&](const std::string& model, const json::object&) {
    if (reject && model == better) return providerRequestError(422, "candidate-specific request rejection", "unsupported_input");
    return servedSse(model, "WORKER_OUTPUT");
  });
  const rt::GlobalFetchOverride fetch(upstream.fetch);
  auto context = paid_context("worker-stream");
  context.paidFallbackEnabled = false;
  auto response = co_await uos::responses_handler::handleResponses(request("worker-stream", "high", true, "ubiquity/worker"), &context);
  ASSERT_EQ(response.status(), 200);
  EXPECT_EQ(upstream.models, (std::vector<std::string>{better, earlier}));
  const auto text = co_await response.text();
  EXPECT(text.find("response.completed") != std::string::npos);
  EXPECT(text.find("WORKER_OUTPUT") != std::string::npos);
  const auto telemetry = uos::openai_telemetry::getResponseTelemetry(response);
  ASSERT(telemetry && telemetry->workerDecision);
  EXPECT(!telemetry->orchestratorDecision);
  const auto* served = rt::getObject(*telemetry->workerDecision, "served");
  ASSERT(served);
  EXPECT_EQ(rt::getString(*served, "provider"), std::optional<std::string_view>("chatgpt_codex"));
  EXPECT_EQ(rt::getString(*served, "model"), std::optional<std::string_view>(earlier));
  EXPECT_EQ(rt::getString(*served, "effort"), std::optional<std::string_view>("high"));
  const auto health = co_await fixture.store->get(rt::KvKey{"uos_ai", "orchestrator_model_health", "v1"});
  EXPECT(health.value.isNull());

  reject = false;
  const json::object chatBody{{"model", "ubiquity/worker"},
    {"messages", json::array{json::object{{"role", "user"}, {"content", std::string(PROMPT_SENTINEL)}}}}, {"stream", false}};
  const rt::Request chatRequest("https://ai.ubq.fi/v1/chat/completions",
    {.method = "POST", .headers = rt::Headers{{"content-type", "application/json"}}, .body = rt::jsonStringify(chatBody)});
  auto chat = co_await uos::chat::envelope::handleChatCompletions(chatRequest, &context);
  EXPECT_EQ(chat.status(), 200);
  EXPECT_EQ(upstream.models, (std::vector<std::string>{better, earlier, better}));
  const auto chatText = co_await chat.text();
  EXPECT(chatText.find("WORKER_OUTPUT") != std::string::npos);
  EXPECT(upstream.paid.empty());
  co_await rt::sleep(1);
}

ASYNC_TEST("worker handler: legacy benchmark cache refreshes once to nested throughput without prices") {
  Fixture fixture;
  co_await fixture.seed({"gpt-6.2-sol", "gpt-6.3-astra"});
  const double now = rt::dateNow();
  co_await fixture.put(rt::KvKey{"uos_ai", "orchestrator_ranking", "v1"},
    json::object{{"generated_at_ms", now},
      {"rows", json::array{
        json::object{{"slug", "gpt-6-2-sol"}, {"score", 48}},
        json::object{{"slug", "gpt-6-3-astra"}, {"score", 54}}}},
      {"worker_benchmarks", json::array{
        json::object{{"id", "gpt-6-3-astra"}, {"intelligence", 61}, {"output_tokens_per_second", 1}, {"cost_per_task", 0.01}}}},
      {"worker_benchmarks_generated_at_ms", now}});
  orchestrator::resetRankingForTest();
  rt::env::ScopedOverride aa_key({{"UOS_GATEWAY_ARTIFICIAL_ANALYSIS_API_KEY", "fixture-aa-key"}});
  int aaCalls = 0;
  FakeUpstream upstream([](const std::string& model, const json::object&) { return servedSse(model, "WORKER_REFRESHED"); });
  upstream.aa_handler = [&](const std::string& url) {
    ++aaCalls;
    EXPECT(rt::includes(url, "page=1"));
    const auto benchmark = [](std::string_view slug, double intelligence, double speed) {
      return json::object{
        {"slug", slug},
        {"evaluations", json::object{{"artificial_analysis_intelligence_index", intelligence}}},
        {"performance", json::object{{"median_output_tokens_per_second", nullptr}}},
        {"performance_v3", json::object{{"mean_output_tokens_per_second", speed}}},
        {"artificial_analysis_intelligence_index_cost", json::object{{"cost_per_task", json::object{{"total_cost", 0.01}}}}}};
    };
    return rt::Response::json(json::object{
      {"data", json::array{benchmark("gpt-6-2-sol-medium", 48, 66), benchmark("gpt-6-3-astra-medium", 54, 52)}},
      {"pagination", json::object{{"has_more", false}, {"total_pages", 1}}}});
  };
  const rt::GlobalFetchOverride fetch(upstream.fetch);

  auto context = paid_context("worker-refresh-first");
  auto first = co_await uos::responses_handler::handleResponses(
    request("worker-refresh-first", "medium", false, "ubiquity/worker"), &context);
  ASSERT_EQ(first.status(), 200);
  co_await first.text();
  EXPECT_EQ(aaCalls, 1);
  EXPECT_EQ(upstream.models, (std::vector<std::string>{"gpt-6.2-sol"}));

  auto reading = fixture.store->get(rt::KvKey{"uos_ai", "orchestrator_ranking", "v1"});
  const auto entry = co_await std::move(reading);
  const auto stored = entry.value.toJson();
  EXPECT_EQ(rt::getNumber(stored, "worker_benchmarks_version"), std::optional<double>(1.0));
  const auto* benchmarks = rt::getArray(stored, "worker_benchmarks");
  ASSERT(benchmarks);
  ASSERT_EQ(benchmarks->size(), std::size_t{2});
  for (const auto& benchmark : *benchmarks) {
    EXPECT(!rt::hasOwn(benchmark.as_object(), "cost_per_task"));
    EXPECT_EQ(rt::getNumber(benchmark, "output_tokens_per_second"), std::optional<double>(
      rt::getString(benchmark, "id") == std::optional<std::string_view>("gpt-6-2-sol-medium") ? 66 : 52));
  }

  context.requestId = "worker-refresh-second";
  auto second = co_await uos::responses_handler::handleResponses(
    request("worker-refresh-second", "medium", false, "ubiquity/worker"), &context);
  ASSERT_EQ(second.status(), 200);
  co_await second.text();
  EXPECT_EQ(aaCalls, 1);
  co_await rt::sleep(1);
}

ASYNC_TEST("worker catalog: an alias-only whitelist publishes both OpenAI and exact Codex rows") {
  Fixture fixture;
  co_await fixture.seed({"gpt-8.1-terra"});
  co_await fixture.setWhitelist(std::vector<std::string>{"ubiquity/worker"});
  FakeUpstream upstream([](const std::string&, const json::object&) {
    return rt::Response("unexpected inference", {.status = 500});
  });
  const rt::GlobalFetchOverride fetch(upstream.fetch);
  auto ordinary = co_await uos::models::catalog::handleModels();
  EXPECT_EQ(ordinary.status(), 200);
  const auto publicBody = co_await ordinary.json();
  const auto* publicRows = rt::getArray(publicBody, "data");
  ASSERT(publicRows);
  ASSERT_EQ(publicRows->size(), std::size_t{1});
  EXPECT_EQ(rt::getString(publicRows->front(), "id"), std::optional<std::string_view>("ubiquity/worker"));
  EXPECT_EQ(rt::getString(publicRows->front(), "object"), std::optional<std::string_view>("model"));

  const std::string version = "0.170.0";
  const rt::Request req("https://ai.ubq.fi/v1/models?client_version=" + version);
  const std::string generation = co_await uos::catalog::store::getAuthGeneration(*fixture.store);
  const auto source = rt::jsonStringify(json::object{{"models", json::array{json::object{{"slug", "gpt-8.1-terra"}}}}});
  const auto stored = co_await uos::catalog::store::storeCodexCatalog(*fixture.store,
    {.clientVersion = version, .authGeneration = generation, .body = source});
  ASSERT(stored);
  auto exact = co_await uos::catalog::index::handleCodexCatalogModels(req, version);
  EXPECT_EQ(exact.status(), 200);
  const auto exactBody = co_await exact.json();
  const auto* rows = rt::getArray(exactBody, "models");
  ASSERT(rows);
  ASSERT_EQ(rows->size(), std::size_t{1});
  EXPECT_EQ(rt::getString(rows->front(), "slug"), std::optional<std::string_view>("ubiquity/worker"));
  EXPECT_EQ(rt::getString(rows->front(), "default_reasoning_level"), std::optional<std::string_view>("medium"));
  EXPECT(upstream.models.empty());
  co_await rt::sleep(1);
}

#include "uos/deepseek/index.hpp"
#include "uos/provider/metered_access.hpp"

ASYNC_TEST("worker handler: authorized DeepSeek waterfall serves and terminal metrics omit private turn metadata") {
  Fixture fixture;
  const rt::env::ScopedOverride providerKeys({{"DEEPSEEK_API_KEY", "fixture-deepseek-token"}, {"SURPLUS_API_KEY", std::nullopt}});
  co_await fixture.put(selection::PROVIDER_SELECTION_KV_KEY,
    json::object{{"provider_ids", json::array{"ubiquity", "deepseek"}}, {"updated_at_ms", rt::dateNow()}});
  namespace metered = uos::provider::metered_access;
  metered::setAllowMeteredForTest(false);
  const auto restorePolicy = rt::scopeExit([] {
    metered::setAllowMeteredForTest(std::nullopt);
    metered::resetPolicyCacheForTest();
  });
  std::size_t calls = 0;
  const rt::GlobalFetchOverride fetch(rt::Fetch([&calls](rt::RequestInfo info, rt::RequestInit) {
    if (urlOf(info) != uos::deepseek::index::DEEPSEEK_CHAT_COMPLETIONS_URL) return rt::Response("fixture unavailable", {.status = 404});
    ++calls;
    return rt::Response::json(json::object{{"id", "ds_test"}, {"object", "chat.completion"}, {"created", 1'798'243'200},
      {"model", "deepseek-flash"}, {"choices", json::array{json::object{
        {"index", 0}, {"message", json::object{{"role", "assistant"}, {"content", "WORKER_DEEPSEEK"}}}, {"finish_reason", "stop"}}}},
      {"usage", json::object{{"prompt_tokens", 12}, {"completion_tokens", 5}, {"total_tokens", 17}}}});
  }));

  auto context = paid_context("worker-deepseek-authority");
  context.keyId = "worker-test-principal";
  const auto denied = co_await uos::responses_handler::handleResponses(request("worker-denied", "high", false, "ubiquity/worker"), &context);
  EXPECT_EQ(denied.status(), 503);
  EXPECT_EQ(calls, std::size_t{0});

  const metered::Policy policy{*context.keyId, {{"deepseek", "deepseek-flash"}}, std::nullopt, rt::dateNow()};
  co_await metered::setPolicy(policy, fixture.store);
  const json::object body{{"model", "ubiquity/worker"}, {"input", std::string(PROMPT_SENTINEL)}, {"stream", false}};
  const std::string privateTurn = R"({"session_id":"private-worker-session","turn_id":"private-worker-turn"})";
  const rt::Request req("https://ai.ubq.fi/v1/responses",
    {.method = "POST", .headers = rt::Headers{{"content-type", "application/json"}, {"x-codex-turn-metadata", privateTurn}}, .body = rt::jsonStringify(body)});
  auto response = co_await uos::responses_handler::handleResponses(req, &context);
  ASSERT_EQ(response.status(), 200);
  EXPECT_EQ(calls, std::size_t{1});
  const auto telemetry = uos::openai_telemetry::getResponseTelemetry(response);
  ASSERT(telemetry && telemetry->workerDecision);
  const auto* served = rt::getObject(*telemetry->workerDecision, "served");
  ASSERT(served);
  EXPECT_EQ(rt::getString(*served, "provider"), std::optional<std::string_view>("deepseek"));
  EXPECT_EQ(rt::getString(*served, "model"), std::optional<std::string_view>("deepseek-flash"));
  EXPECT_EQ(rt::getString(*served, "effort"), std::optional<std::string_view>("high"));
  EXPECT_EQ(rt::getBool(*served, "route_verified"), std::optional<bool>(true));

  rt::console::Capture logs({rt::console::Method::info});
  uos::handler::terminal_log::WithTerminalRequestLogInput logInput;
  logInput.route = "responses";
  logInput.requestId = "worker-deepseek-terminal";
  const auto delivery = rt::withResolvers<void>();
  const auto drain = uos::runtime::http_tasks::createRequestTaskDrain(delivery.promise);
  logInput.deliveryCompleted = delivery.promise;
  logInput.startedAtMonotonicMs = rt::performanceNow();
  logInput.authenticatedRequest = false;
  auto logging = uos::handler::terminal_log::withTerminalRequestLog(std::move(response), std::move(logInput));
  auto logged = co_await logging.wait();
  const auto text = co_await logged.text();
  EXPECT(text.find("WORKER_DEEPSEEK") != std::string::npos);
  delivery.resolve();
  const auto drained = drain();
  co_await drained.wait();
  std::size_t terminals = 0;
  for (const auto& call : logs.calls()) {
    if (call.args.size() < 2 || call.args[0] != "[ai.ubq.fi] request_terminal") continue;
    ++terminals;
    const auto& message = call.args[1].string();
    EXPECT(message.find("private-worker-session") == std::string::npos);
    EXPECT(message.find("private-worker-turn") == std::string::npos);
    EXPECT(message.find("worker-test-principal") == std::string::npos);
    const auto record = rt::jsonParse(message);
    const auto* worker = rt::getObject(record, "worker");
    ASSERT(worker);
    EXPECT_EQ(rt::getString(*worker, "grouping"), std::optional<std::string_view>("codex_turn"));
    EXPECT_EQ(rt::getBool(*worker, "delivery_observed"), std::optional<bool>(true));
    const auto* billed = rt::get(*worker, "billed_charge");
    ASSERT(billed);
    EXPECT(billed->is_null());
  }
  EXPECT_EQ(terminals, std::size_t{1});
  co_await rt::sleep(1);
}

ASYNC_TEST("worker handler: Console credentials never serve a worker subscription attempt") {
  Fixture fixture;
  co_await fixture.seed({"gpt-8.1-terra"}, false, true);
  namespace accounts = uos::provider::claude_code_accounts;
  const auto entry = co_await fixture.store->get(accounts::CLAUDE_CODE_ACCOUNTS_KEY);
  auto roster = entry.value.toJson();
  auto& credential = roster.as_object().at("accounts").as_array()[0].as_object().at("credential").as_object();
  credential["kind"] = "api_key";
  credential["secret"] = "sk-ant-api-worker-fixture";
  co_await fixture.put(accounts::CLAUDE_CODE_ACCOUNTS_KEY, roster);
  const auto configured = co_await accounts::loadClaudeCodeAccountStore(fixture.store);
  ASSERT_EQ(configured.accounts.size(), std::size_t{1});
  EXPECT_EQ(configured.accounts.front().credential.kind, std::string("api_key"));
  co_await seedOrchestratorRanking(fixture, {{"claude-fable-8-1", 80}, {"gpt-8-1-terra", 50}}, rt::dateNow());

  FakeUpstream upstream([](const std::string& model, const json::object&) { return servedSse(model, "WORKER_OAUTH_GUARD"); });
  upstream.claude_models = {"claude-fable-8-1"};
  std::size_t consoleCalls = 0;
  upstream.claude_handler = [&](const json::object&) {
    ++consoleCalls;
    return rt::Response("Console should not be called", {.status = 500});
  };
  const rt::GlobalFetchOverride fetch(upstream.fetch);
  auto context = paid_context("worker-claude-guard");
  context.paidFallbackEnabled = false;
  auto response = co_await uos::responses_handler::handleResponses(request("worker-claude-guard", "high", true, "ubiquity/worker"), &context);
  EXPECT_EQ(response.status(), 200);
  const auto text = co_await response.text();
  EXPECT(text.find("WORKER_OAUTH_GUARD") != std::string::npos);
  EXPECT_EQ(consoleCalls, std::size_t{0});
  EXPECT_EQ(upstream.models, (std::vector<std::string>{"gpt-8.1-terra"}));
  EXPECT(upstream.paid.empty());
  co_await rt::sleep(1);
}

ASYNC_TEST("worker handler: mixed Claude pool uses OAuth and preserves the global activation rules") {
  Fixture fixture;
  const std::string claudeModel = "claude-fable-8-2";
  const std::string codexModel = "gpt-8.2-terra";
  co_await fixture.seed({codexModel}, false, true);
  namespace accounts = uos::provider::claude_code_accounts;
  auto roster = co_await accounts::loadClaudeCodeAccountStore(fixture.store);
  ASSERT_EQ(roster.accounts.size(), std::size_t{1});
  const auto first = roster.accounts.front();
  auto console = first;
  console.account_id = "44444444-4444-4444-8444-444444444444";
  console.account_cohort_id = "55555555-5555-4555-8555-555555555555";
  console.evidence_generation = "66666666-6666-4666-8666-666666666666";
  console.credential_fingerprint = std::string(64, 'c');
  console.credential.kind = "api_key";
  console.credential.secret = "sk-ant-api-worker-mixed-fixture";
  console.workspace = std::nullopt;
  auto second = first;
  second.account_id = "77777777-7777-4777-8777-777777777777";
  second.account_cohort_id = "88888888-8888-4888-8888-888888888888";
  second.evidence_generation = "99999999-9999-4999-8999-999999999999";
  second.credential_fingerprint = std::string(64, 'd');
  second.credential.secret = "worker-fixture-second-oauth";
  second.workspace->id = "wrkspc_worker_second";
  // Put Console first among standby accounts so an unfiltered rollover would select it.
  roster.accounts.push_back(console);
  roster.accounts.push_back(second);
  co_await fixture.put(accounts::CLAUDE_CODE_ACCOUNTS_KEY, json::value_from(roster));
  const auto selectedConsole = co_await accounts::selectClaudeCodeAccount(fixture.store, console.account_id,
    "authoritative_unavailability", first, roster.active_generation);
  EXPECT(!selectedConsole);
  const auto staleGeneration = co_await accounts::selectClaudeCodeAccount(fixture.store, second.account_id,
    "authoritative_unavailability", first, roster.active_generation + 1);
  EXPECT(!staleGeneration);
  const double benchmark_time = rt::dateNow();
  co_await fixture.put(rt::KvKey{"uos_ai", "orchestrator_ranking", "v1"},
    json::object{{"generated_at_ms", benchmark_time},
      {"rows", json::array{
        json::object{{"slug", "claude-fable-8-2"}, {"score", 90}},
        json::object{{"slug", "gpt-8-2-terra"}, {"score", 45}}}},
      {"worker_benchmarks", json::array{
        json::object{{"id", "claude-fable-8-2"}, {"intelligence", 90}, {"output_tokens_per_second", 200}},
        json::object{{"id", "gpt-8-2-terra"}, {"intelligence", 45}, {"output_tokens_per_second", 50}}}},
      {"worker_benchmarks_generated_at_ms", benchmark_time},
      {"worker_benchmarks_version", 1.0}});

  FakeUpstream upstream([](const std::string& model, const json::object&) { return servedSse(model, "WORKER_CODEX"); });
  upstream.claude_models = {claudeModel};
  bool exhaustFirst = false;
  std::vector<std::string> seen;
  const rt::GlobalFetchOverride fetch(rt::Fetch([&](rt::RequestInfo info, rt::RequestInit init) -> rt::Task<rt::Response> {
    if (urlOf(info) != "https://api.anthropic.com/v1/messages") co_return co_await upstream.fetch(std::move(info), std::move(init));
    const auto bearer = init.headers ? init.headers->get("authorization") : std::nullopt;
    if (bearer == "Bearer " + first.credential.secret) {
      seen.emplace_back("first-oauth");
      if (exhaustFirst) co_return claudeLimited(true);
      co_return claudeServedSse(claudeModel, "WORKER_FIRST_OAUTH");
    }
    if (bearer == "Bearer " + second.credential.secret) {
      seen.emplace_back("second-oauth");
      co_return claudeServedSse(claudeModel, "WORKER_SECOND_OAUTH");
    }
    seen.emplace_back("unexpected-credential");
    co_return rt::Response("unexpected Claude credential", {.status = 500});
  }));

  auto context = paid_context("worker-mixed-active");
  context.paidFallbackEnabled = false;
  auto firstResponse = co_await uos::responses_handler::handleResponses(
    request("worker-mixed-active", "high", true, "ubiquity/worker"), &context);
  EXPECT_EQ(firstResponse.status(), 200);
  const auto firstText = co_await firstResponse.text();
  EXPECT(firstText.find("WORKER_FIRST_OAUTH") != std::string::npos);
  auto current = co_await accounts::loadClaudeCodeAccountStore(fixture.store);
  EXPECT_EQ(current.active_account_id, std::optional<std::string>(first.account_id));
  EXPECT_EQ(current.active_generation, roster.active_generation);
  EXPECT_EQ(seen, (std::vector<std::string>{"first-oauth"}));

  exhaustFirst = true;
  context.requestId = "worker-mixed-exhausted";
  auto rollover = co_await uos::responses_handler::handleResponses(
    request("worker-mixed-exhausted", "high", true, "ubiquity/worker"), &context);
  EXPECT_EQ(rollover.status(), 200);
  const auto rolloverText = co_await rollover.text();
  EXPECT(rolloverText.find("WORKER_SECOND_OAUTH") != std::string::npos);
  current = co_await accounts::loadClaudeCodeAccountStore(fixture.store);
  EXPECT_EQ(current.active_account_id, std::optional<std::string>(second.account_id));
  EXPECT_EQ(current.active_generation, roster.active_generation + 1);
  EXPECT_EQ(seen, (std::vector<std::string>{"first-oauth", "first-oauth", "second-oauth"}));

  const auto manual = co_await accounts::selectClaudeCodeAccount(fixture.store, console.account_id);
  ASSERT(manual);
  context.requestId = "worker-mixed-console-active";
  auto fallback = co_await uos::responses_handler::handleResponses(
    request("worker-mixed-console-active", "high", true, "ubiquity/worker"), &context);
  EXPECT_EQ(fallback.status(), 200);
  const auto fallbackText = co_await fallback.text();
  EXPECT(fallbackText.find("WORKER_CODEX") != std::string::npos);
  current = co_await accounts::loadClaudeCodeAccountStore(fixture.store);
  EXPECT_EQ(current.active_account_id, std::optional<std::string>(console.account_id));
  EXPECT_EQ(current.active_generation, roster.active_generation + 2);
  EXPECT_EQ(seen, (std::vector<std::string>{"first-oauth", "first-oauth", "second-oauth"}));
  EXPECT(upstream.paid.empty());
  co_await rt::sleep(1);
}

ASYNC_TEST("worker handler: subscriptions precede metered routes and transient or request errors cannot authorize spend") {
  Fixture fixture;
  co_await fixture.seed({"gpt-8.3-terra"}, false, true);
  const auto setProviders = [&fixture](std::string_view providerId) -> rt::Task<void> {
    co_await fixture.put(selection::PROVIDER_SELECTION_KV_KEY, json::object{
      {"provider_ids", json::array{"ubiquity", "deepseek", providerId}}, {"updated_at_ms", rt::dateNow()}});
    selection::resetProviderSelectionCacheForTest();
  };
  co_await setProviders("codex");
  const rt::env::ScopedOverride providerKeys({{"DEEPSEEK_API_KEY", "fixture-deepseek-key"}, {"SURPLUS_API_KEY", std::nullopt}});
  namespace metered = uos::provider::metered_access;
  metered::setAllowMeteredForTest(false);
  const auto restorePolicy = rt::scopeExit([] {
    metered::setAllowMeteredForTest(std::nullopt);
    metered::resetPolicyCacheForTest();
  });
  auto context = paid_context("worker-funding");
  const metered::Policy policy{*context.keyId, {{"deepseek", "deepseek-flash"}}, std::nullopt, rt::dateNow()};
  co_await metered::setPolicy(policy, fixture.store);

  int refusal = 0;
  std::size_t meteredCalls = 0;
  FakeUpstream upstream([&](const std::string& model, const json::object&) {
    if (refusal == 503) return providerRequestError(503, "transient", "provider_overloaded");
    if (refusal == 422) return providerRequestError(422, "unsupported input", "unsupported_input");
    return servedSse(model, "WORKER_SUBSCRIPTION");
  });
  upstream.claude_models = {"claude-fable-8-3"};
  upstream.claude_handler = [](const json::object&) { return claudeLimited(true); };
  const rt::GlobalFetchOverride fetch(rt::Fetch([&](rt::RequestInfo info, rt::RequestInit init) -> rt::Task<rt::Response> {
    if (urlOf(info) != uos::deepseek::index::DEEPSEEK_CHAT_COMPLETIONS_URL) co_return co_await upstream.fetch(std::move(info), std::move(init));
    ++meteredCalls;
    co_return rt::Response::json(json::object{{"id", "ds_funding"}, {"object", "chat.completion"}, {"created", 1'798'243'200},
      {"model", "deepseek-flash"}, {"choices", json::array{json::object{
        {"index", 0}, {"message", json::object{{"role", "assistant"}, {"content", "WORKER_AUTHORIZED_METERED"}}}, {"finish_reason", "stop"}}}},
      {"usage", json::object{{"prompt_tokens", 12}, {"completion_tokens", 5}, {"total_tokens", 17}}}});
  }));

  for (const int status : {0, 503, 422}) {
    refusal = status;
    const auto key = "worker-funding-" + std::to_string(status);
    context.requestId = key;
    auto response = co_await uos::responses_handler::handleResponses(request(key, "high", false, "ubiquity/worker"), &context);
    const auto text = co_await response.text();
    if (status == 0) {
      EXPECT_EQ(response.status(), 200);
      EXPECT(text.find("WORKER_SUBSCRIPTION") != std::string::npos);
    } else {
      EXPECT(response.status() >= 400);
      const auto telemetry = uos::openai_telemetry::getResponseTelemetry(response);
      ASSERT(telemetry && telemetry->workerDecision);
      const auto* candidates = rt::getArray(*telemetry->workerDecision, "candidates");
      ASSERT(candidates && candidates->size() == 2);
      EXPECT_EQ(rt::getString(candidates->back(), "reason"), std::optional<std::string_view>("subscription_unavailability_unproven"));
    }
    EXPECT_EQ(meteredCalls, std::size_t{0});
  }

  co_await setProviders("claude_code");
  upstream.claude_models_status = 503;
  context.requestId = "worker-funding-catalog-unavailable";
  auto unknown = co_await uos::responses_handler::handleResponses(
    request("worker-funding-catalog-unavailable", "high", false, "ubiquity/worker"), &context);
  EXPECT_EQ(unknown.status(), 503);
  EXPECT_EQ(meteredCalls, std::size_t{0});

  upstream.claude_models_status = 200;
  uos::provider::claude_code_models::resetClaudeCodeModelsCacheForTest();
  context.requestId = "worker-funding-authoritative";
  auto paid = co_await uos::responses_handler::handleResponses(
    request("worker-funding-authoritative", "high", false, "ubiquity/worker"), &context);
  EXPECT_EQ(paid.status(), 200);
  const auto text = co_await paid.text();
  EXPECT(text.find("WORKER_AUTHORIZED_METERED") != std::string::npos);
  EXPECT_EQ(meteredCalls, std::size_t{1});
  co_await rt::sleep(1);
}
