#include "uos/catalog/index.hpp"
#include "uos/catalog/store.hpp"
#include "uos/models/catalog.hpp"

ASYNC_TEST("worker handler: both inference endpoints select a live tier and preserve client errors") {
  Fixture fixture;
  const std::string earlier = "gpt-8.1-terra";
  const std::string better = "gpt-9.1-astra";
  co_await fixture.seed({earlier, better});
  co_await fixture.setWhitelist(std::vector<std::string>{"ubiquity/worker"});
  co_await seedOrchestratorRanking(fixture, {{"gpt-8-1-terra", 51}, {"gpt-9-1-astra", 70}}, rt::dateNow());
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
  logInput.startedAtMonotonicMs = rt::performanceNow();
  logInput.authenticatedRequest = false;
  auto logging = uos::handler::terminal_log::withTerminalRequestLog(std::move(response), std::move(logInput));
  auto logged = co_await logging.wait();
  const auto text = co_await logged.text();
  EXPECT(text.find("WORKER_DEEPSEEK") != std::string::npos);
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
