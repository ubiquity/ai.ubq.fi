// Links the sources of tests/openrouter_serving_test.cpp.
#include "uos/catalog/index.hpp"
#include "uos/catalog/models.hpp"
#include "uos/catalog/store.hpp"
#include "uos/codex/account_routing.hpp"
#include "uos/codex/auth.hpp"
#include "uos/config.hpp"
#include "uos/kv.hpp"
#include "uos/models/catalog.hpp"
#include "uos/models/codex_models_availability.hpp"
#include "uos/openai_telemetry.hpp"
#include "uos/provider/claude_code_access.hpp"
#include "uos/provider/claude_code_accounts.hpp"
#include "uos/provider/claude_code_credentials.hpp"
#include "uos/provider/claude_code_models.hpp"
#include "uos/provider/claude_code_quota.hpp"
#include "uos/provider/health.hpp"
#include "uos/provider/metered.hpp"
#include "uos/provider/selection.hpp"
#include "uos/provider/surplus.hpp"
#include "uos/responses_handler.hpp"
#include "uos/runtime_config.hpp"
#include "uos/subscription/gemini.hpp"
#include "uos/synthetic/orchestrator.hpp"

#include "uos/rt/clock.hpp"
#include "uos/rt/env.hpp"
#include "uos/rt/fetch.hpp"
#include "uos/rt/kv.hpp"
#include "uos/rt/string.hpp"
#include "uos/rt/test_async.hpp"

#include <algorithm>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace {
  namespace rt = uos::rt;
  namespace json = uos::json;
  namespace orchestrator = uos::synthetic::orchestrator;
  namespace selection = uos::provider::selection;
  namespace availability = uos::models::codex_models_availability;

  constexpr std::string_view ASTRA = "gpt-6.2-astra";
  constexpr std::string_view SOL = "gpt-6.2-sol";
  constexpr std::string_view CODEX_RESPONSES = "https://chatgpt.com/backend-api/codex/responses";
  constexpr std::string_view PROMPT_SENTINEL = "ORCHESTRATOR_PRIVATE_PROMPT_SENTINEL";

  std::string urlOf(rt::RequestInfo input) {
    if (const auto* text = std::get_if<std::string>(&input)) return *text;
    if (const auto* url = std::get_if<rt::URL>(&input)) return url->href();
    return std::get<rt::Request>(input).url();
  }

  rt::Response rateLimited() {
    return rt::Response(R"({"error":{"message":"rate limited","type":"rate_limit_exceeded"}})",
                        {.status = 429, .headers = rt::Headers{{"content-type", "application/json"}, {"retry-after", "60"}}});
  }

  rt::Response clientError() {
    return rt::Response(R"({"error":{"message":"invalid request","type":"invalid_request_error","code":"invalid_request_error"}})",
                        {.status = 400, .headers = rt::Headers{{"content-type", "application/json"}}});
  }

  std::string event(std::string_view type, json::object body) {
    body["type"] = std::string(type);
    return "data: " + rt::jsonStringify(json::value(body)) + "\n\n";
  }

  rt::Response servedSse(std::string_view model, std::string_view text = "SOL_SERVED") {
    std::string body;
    body += event("response.created", json::object{{"response", json::object{{"id", "resp_" + std::string(model)}, {"created_at", 0}}}});
    body += event("response.output_text.delta", json::object{{"response_id", "resp_" + std::string(model)}, {"item_id", "msg_0"}, {"output_index", 0},
                                                             {"content_index", 0}, {"delta", std::string(text)}});
    const json::object response{{"id", "resp_" + std::string(model)}, {"object", "response"}, {"status", "completed"}, {"model", std::string(model)},
                                {"output", json::array{json::object{{"type", "message"}, {"status", "completed"}, {"role", "assistant"},
                                                                    {"content", json::array{json::object{{"type", "output_text"}, {"text", std::string(text)},
                                                                                                         {"annotations", json::array{}}}}}}}},
                                {"usage", json::object{{"input_tokens", 1}, {"output_tokens", 1}, {"total_tokens", 2}}}};
    body += event("response.completed", json::object{{"response", response}});
    return rt::Response(body, {.headers = rt::Headers{{"content-type", "text/event-stream"}}});
  }

  rt::Response failedAfterCommitSse() {
    std::string body;
    body += event("response.created", json::object{{"response", json::object{{"id", "resp_partial"}, {"created_at", 0}}}});
    body += event("response.output_text.delta", json::object{{"response_id", "resp_partial"}, {"item_id", "msg_0"}, {"output_index", 0},
                                                             {"content_index", 0}, {"delta", "PARTIAL_SEMANTIC"}});
    body += event("response.failed", json::object{{"response", json::object{{"id", "resp_partial"}, {"status", "failed"},
        {"error", json::object{{"code", "upstream_error"}, {"message", "failed after semantic output"}}}}}});
    return rt::Response(body, {.headers = rt::Headers{{"content-type", "text/event-stream"}}});
  }

  struct Fixture {
    rt::env::ScopedOverride environment{{
      {"HOME", "/nonexistent/orchestrator-handler"}, {"CODEX_HOME", std::nullopt}, {"CODEX_AUTH_JSON_B64", std::nullopt},
      {"CLAUDE_API_KEY", std::nullopt}, {"CLAUDE_CODE_OAUTH_TOKEN", std::nullopt}, {"CLAUDE_CODE_WORKSPACE_ID", std::nullopt},
      {"CLAUDE_CODE_ALLOWED_KEY_IDS", "orchestrator-handler-key"},
      // Keep metered unset: Codex capacity sampling would call its quota endpoint. The
      // Surplus key still makes the paid fallback eligible if the orchestrator enables it.
      {"METERED_API_KEY", std::nullopt}, {"SURPLUS_API_KEY", "orchestrator-surplus-test"}, {"OPENLUX_API_KEY", std::nullopt},
      {"UOS_GATEWAY_ARTIFICIAL_ANALYSIS_API_KEY", std::nullopt}}};
    std::shared_ptr<rt::MemoryKv> store = std::make_shared<rt::MemoryKv>([] { return rt::dateNow(); });
    std::string savedAuth = uos::config::config.codexAuthJsonB64;

    Fixture() {
      uos::config::config.codexAuthJsonB64.clear();
      uos::kv::setKvForTest(store);
      reset();
    }
    ~Fixture() {
      uos::kv::setKvForTest(nullptr);
      reset();
      uos::config::config.codexAuthJsonB64 = savedAuth;
    }
    static void reset() {
      orchestrator::resetPinsForTest();
      uos::catalog::store::resetCodexCatalogMemoForTest();
      uos::provider::gemini::setGeminiSubscriptionAvailabilityForTest(false);
      uos::codex::auth::resetCodexAuthCacheForTest();
      uos::codex::account_routing::resetCodexAccountRoutingForTest();
      uos::runtime_config::resetRuntimeConfigCacheForTest();
      availability::resetCodexAccountModelsCacheForTest();
      uos::provider::claude_code_models::resetClaudeCodeModelsCacheForTest();
      uos::provider::claude_code_credentials::resetClaudeCodeCredentialCacheForTest();
      selection::resetProviderSelectionCacheForTest();
      uos::provider::health::resetProviderHealthThrottleForTest();
      uos::provider::metered::resetMeteredModelsCacheForTest();
      uos::provider::surplus::resetSurplusModelsCacheForTest();
    }
    template <class T> rt::Task<void> put(const rt::KvKey& key, T&& value) {
      auto writing = store->set(key, rt::KvValue(json::value(std::forward<T>(value))));
      co_await std::move(writing);
    }
    rt::Task<void> seed(const std::vector<std::string>& catalog_models, bool cooling = false, bool claude = false, bool gemini = false) {
      const double now = rt::dateNow();
      json::array provider_ids{"ubiquity", "codex", "surplus", "openlux"};
      if (claude) provider_ids.push_back("claude_code");
      if (gemini) provider_ids.push_back("gemini");
      co_await put(selection::PROVIDER_SELECTION_KV_KEY,
                   json::object{{"provider_ids", std::move(provider_ids)}, {"updated_at_ms", now}});
      co_await put(uos::codex::auth::CODEX_AUTH_POOL_KV_KEY,
                   json::object{{"accounts", json::array{json::object{{"access_token", "access-orchestrator"},
                                                                   {"refresh_token", "refresh-orchestrator"},
                                                                   {"account_id", "orchestrator-account"},
                                                                   {"updated_at_ms", now}}}},
                                {"updated_at_ms", now}});
      json::array models;
      for (const auto& slug : catalog_models) {
        models.push_back(json::object{{"slug", slug}, {"display_name", slug}, {"context_window", 1'000'000},
                                      {"max_context_window", 1'000'000}, {"auto_compact_token_limit", 900'000},
                                      {"default_reasoning_level", "medium"},
                                      {"supported_reasoning_levels", json::array{"low", "medium", "high", "xhigh", "max"}}});
      }
      const json::object snapshot{{"source", "orchestrator-handler-fixture"}, {"client_version", "0.170.0"}, {"updated_at_ms", now}, {"models", models}};
      co_await put(uos::codex::auth::CODEX_MODELS_KV_KEY, snapshot);
      const auto runtime = uos::runtime_config::buildRuntimeConfig(snapshot);
      co_await put(uos::runtime_config::RUNTIME_CONFIG_V2_KEY, uos::runtime_config::toJson(runtime));
      json::array slugs;
      for (const auto& slug : catalog_models) slugs.push_back(json::value(slug));
      co_await put(availability::CODEX_ACCOUNT_MODELS_KV_KEY,
                   json::object{{"accounts", json::object{{"orchestrator-account",
                                                           json::object{{"client_version", "0.170.0"}, {"slugs", slugs}, {"updated_at_ms", now}}}}},
                                {"unsupported", json::object{}}});
      if (claude) {
        co_await put(uos::provider::claude_code_accounts::CLAUDE_CODE_ACCOUNTS_KEY,
                     json::object{{"v", 1},
                                  {"accounts", json::array{json::object{
                                    {"account_id", "11111111-1111-4111-8111-111111111111"},
                                    {"account_cohort_id", "22222222-2222-4222-8222-222222222222"},
                                    {"credential_fingerprint", std::string(64, 'b')},
                                    {"evidence_generation", "33333333-3333-4333-8333-333333333333"},
                                    {"credential", json::object{{"kind", "oauth"}, {"secret", "claude-orchestrator-token"},
                                                                {"hint", "test"}, {"label", "test"}, {"source", "kv"},
                                                                {"updated_at_ms", now}}},
                                    {"workspace", json::object{{"id", "wrkspc_orchestrator"}, {"name", nullptr}, {"source", "kv"},
                                                                {"discovered_at_ms", now}, {"verified_at_ms", now}, {"last_error", nullptr}}},
                                  }}},
                                  {"active_account_id", "11111111-1111-4111-8111-111111111111"},
                                  {"active_reason", "test"},
                                  {"updated_at_ms", now},
                                  {"active_generation", 1}});
      }
      if (gemini) {
        const std::string hash(64, 'a');
        co_await put(uos::subscription::gemini::geminiSubscriptionRosterKey(),
                     json::object{{"v", 1.0},
                                  {"generation", 1.0},
                                  {"accounts", json::array{json::object{
                                    {"account_id", "gemini-orchestrator"},
                                    {"account_hash", hash},
                                    {"label", "Gemini Orchestrator"},
                                    {"credential_version", "gemini-v1"},
                                    {"credential", json::object{{"access_token", "gemini-access"},
                                                                {"refresh_token", "gemini-refresh"},
                                                                {"expiry_ms", now + 3'600'000},
                                                                {"oauth_client_id", "gemini-client-id"},
                                                                {"oauth_client_secret", "gemini-client-secret"},
                                                                {"email", ""},
                                                                {"label", "Gemini Orchestrator"},
                                                                {"source", "kv"},
                                                                {"token_file_path", nullptr}}},
                                    {"revision", 1.0},
                                    {"disabled", false},
                                    {"updated_at_ms", now},
                                    {"source_transition_reason", "test"},
                                    {"evidence", json::object{{"exhausted_until_ms", nullptr}, {"invalid_for_credential_version", nullptr}}},
                                  }}},
                                  {"active_account_hash", hash},
                                  {"active_generation", 1.0},
                                  {"active_transition_reason", "manual_activation"},
                                  {"updated_at_ms", now}});
      }
      if (cooling) {
        const double until = now + 60'000;
        co_await put(rt::KvKey{"uos_ai", "orchestrator_model_health", "v1"},
                     json::object{{"rows", json::array{
                       json::object{{"model", "gpt-6.2-astra"}, {"failure_class", "rate_limit"}, {"until_ms", until}},
                       json::object{{"model", "gpt-6.2-sol"}, {"failure_class", "rate_limit"}, {"until_ms", until}}}}});
      }
    }
  };

  struct FakeUpstream {
    std::vector<std::string> models;
    std::vector<json::object> bodies;
    std::vector<std::string> paid;
    std::vector<std::string> claude_models;
    int claude_models_status = 200;
    std::function<rt::Response(const std::string&, const json::object&)> handler;
    std::function<rt::Response(const json::object&)> claude_handler;
    rt::Fetch fetch;

    explicit FakeUpstream(std::function<rt::Response(const std::string&, const json::object&)> handler_)
        : handler(std::move(handler_)), fetch(rt::Fetch([this](rt::RequestInfo input, rt::RequestInit init) -> rt::Response {
            const std::string url = urlOf(input);
            if (rt::startsWith(url, "https://api.anthropic.com/v1/models")) {
              if (claude_models_status != 200) return rt::Response("catalog unavailable", {.status = claude_models_status});
              json::array rows;
              for (const auto& id : claude_models) {
                rows.push_back(json::object{
                  {"id", id}, {"display_name", id}, {"created_at", "2026-01-01T00:00:00Z"},
                  {"max_input_tokens", 200'000}, {"max_tokens", 8'192},
                  {"capabilities", json::object{{"effort", json::object{{"supported", true},
                                                                      {"low", json::object{{"supported", true}}},
                                                                      {"medium", json::object{{"supported", true}}},
                                                                      {"high", json::object{{"supported", true}}},
                                                                      {"xhigh", json::object{{"supported", true}}},
                                                                      {"max", json::object{{"supported", true}}}}},
                                               {"thinking", json::object{{"types", json::object{{"adaptive", json::object{{"supported", true}}}}}}}}},
                });
              }
              return rt::Response::json(json::object{{"data", std::move(rows)}, {"has_more", false}}, rt::ResponseInit{.status = 200});
            }
            if (url == "https://api.anthropic.com/v1/messages") {
              std::optional<std::string> text;
              if (init.body) if (const auto* value = std::get_if<std::string>(&*init.body)) text = *value;
              if (!claude_handler) return rt::Response("unexpected Claude request", {.status = 500});
              return claude_handler(text ? rt::jsonParse(*text).as_object() : json::object{});
            }
            if (url == CODEX_RESPONSES) {
              std::optional<std::string> text;
              if (init.body) if (const auto* value = std::get_if<std::string>(&*init.body)) text = *value;
              const auto body = text ? rt::jsonParse(*text) : json::value(json::object{});
              const std::string model = std::string(rt::getString(body, "model").value_or(""));
              models.push_back(model);
              bodies.push_back(body.as_object());
              return handler(model, body.as_object());
            }
            if (rt::startsWith(url, "https://api.openlux.ai") || rt::startsWith(url, "https://api.surplusintelligence.ai")) {
              paid.push_back(url);
              return rt::Response::json(json::object{{"error", json::object{{"message", "paid route must not be selected"}}}}, rt::ResponseInit{.status = 500});
            }
            // Optional Codex quota probes are not the model request under test.
            if (rt::startsWith(url, "https://chatgpt.com/")) return rt::Response("not found", {.status = 404});
            throw rt::JsError("unexpected orchestrator upstream request");
          })) {}
  };

  rt::Request request(std::string prompt_key, std::string effort, bool stream = true) {
    const json::object body{{"model", "ubiquity/orchestrator"}, {"input", std::string(PROMPT_SENTINEL)}, {"stream", stream},
                            {"prompt_cache_key", std::move(prompt_key)}, {"reasoning", json::object{{"effort", std::move(effort)}}}};
    return rt::Request("https://ai.ubq.fi/v1/responses",
                       {.method = "POST", .headers = rt::Headers{{"content-type", "application/json"}}, .body = rt::jsonStringify(body)});
  }

  uos::openai_telemetry::UsageContext paid_context(std::string request_id) {
    uos::openai_telemetry::UsageContext context;
    context.keyId = "orchestrator-handler-key";
    context.paidFallbackEnabled = true;
    context.requestId = std::move(request_id);
    context.startedAtMs = rt::dateNow();
    return context;
  }
}

ASYNC_TEST("orchestrator handler: 429 falls through and the second turn keeps the served model") {
  Fixture fixture;
  co_await fixture.seed({std::string(ASTRA), std::string(SOL)});
  FakeUpstream upstream([](const std::string& model, const json::object&) {
    if (model == ASTRA) return rateLimited();
    if (model == SOL) return servedSse(model);
    return rt::Response("unexpected model", {.status = 400});
  });
  const rt::GlobalFetchOverride fetch(upstream.fetch);

  auto context = paid_context("orchestrator-first");
  auto first_task = uos::responses_handler::handleResponses(request("orchestrator-conversation", "max"), &context);
  const auto first = co_await std::move(first_task);
  auto first_text_task = first.text();
  const auto first_text = co_await std::move(first_text_task);
  EXPECT_EQ(first.status(), 200);
  EXPECT_EQ(first.headers().get("x-uos-orchestrator-served"), std::optional<std::string>(std::string(SOL)));
  const auto attempts = first.headers().get("x-uos-orchestrator-attempts").value_or("");
  EXPECT_EQ(attempts, std::string(ASTRA) + ":rate_limit," + std::string(SOL) + ":served");
  EXPECT(attempts.find(std::string(PROMPT_SENTINEL)) == std::string::npos);
  EXPECT(first_text.find("SOL_SERVED") != std::string::npos);
  EXPECT(!upstream.models.empty());
  EXPECT_EQ(upstream.models.front(), std::string(ASTRA));
  EXPECT_EQ(upstream.models.back(), std::string(SOL));
  EXPECT(upstream.paid.empty());

  const auto astra_calls = static_cast<std::size_t>(std::count(upstream.models.begin(), upstream.models.end(), std::string(ASTRA)));
  const auto sol_calls = static_cast<std::size_t>(std::count(upstream.models.begin(), upstream.models.end(), std::string(SOL)));

  // A different conversation proves the durable ASTRA cooldown skips candidate 1.
  auto second_context = paid_context("orchestrator-second");
  auto second_task = uos::responses_handler::handleResponses(request("orchestrator-conversation-other", "max"), &second_context);
  const auto second = co_await std::move(second_task);
  EXPECT_EQ(second.status(), 200);
  EXPECT_EQ(second.headers().get("x-uos-orchestrator-served"), std::optional<std::string>(std::string(SOL)));
  auto second_text_task = second.text();
  const auto second_text = co_await std::move(second_text_task);
  EXPECT(second_text.find("SOL_SERVED") != std::string::npos);
  EXPECT_EQ(static_cast<std::size_t>(std::count(upstream.models.begin(), upstream.models.end(), std::string(ASTRA))), astra_calls);
  EXPECT_EQ(static_cast<std::size_t>(std::count(upstream.models.begin(), upstream.models.end(), std::string(SOL))), sol_calls + 1);

  // Remove the cooldown so the original conversation's pin alone keeps it on SOL.
  auto deleting = fixture.store->delete_(rt::KvKey{"uos_ai", "orchestrator_model_health", "v1"});
  co_await std::move(deleting);
  auto third_context = paid_context("orchestrator-third");
  auto third_task = uos::responses_handler::handleResponses(request("orchestrator-conversation", "max"), &third_context);
  const auto third = co_await std::move(third_task);
  EXPECT_EQ(third.status(), 200);
  EXPECT_EQ(third.headers().get("x-uos-orchestrator-served"), std::optional<std::string>(std::string(SOL)));
  auto third_text_task = third.text();
  const auto third_text = co_await std::move(third_text_task);
  EXPECT(third_text.find("SOL_SERVED") != std::string::npos);
  EXPECT_EQ(static_cast<std::size_t>(std::count(upstream.models.begin(), upstream.models.end(), std::string(ASTRA))), astra_calls);
  EXPECT_EQ(static_cast<std::size_t>(std::count(upstream.models.begin(), upstream.models.end(), std::string(SOL))), sol_calls + 2);
  EXPECT(upstream.paid.empty());
  co_await rt::sleep(1);
}

ASYNC_TEST("orchestrator handler: a generic client error is returned once") {
  Fixture fixture;
  co_await fixture.seed({std::string(ASTRA), std::string(SOL)});
  FakeUpstream upstream([](const std::string& model, const json::object&) {
    if (model == ASTRA) return clientError();
    if (model == SOL) return servedSse(model);
    return rt::Response("unexpected model", {.status = 400});
  });
  const rt::GlobalFetchOverride fetch(upstream.fetch);

  auto context = paid_context("orchestrator-client-error");
  auto task = uos::responses_handler::handleResponses(request("orchestrator-client-error", "medium"), &context);
  const auto response = co_await std::move(task);
  EXPECT_EQ(response.status(), 400);
  EXPECT_EQ(upstream.models, (std::vector<std::string>{std::string(ASTRA)}));
  EXPECT(upstream.paid.empty());
  co_await rt::sleep(1);
}

ASYNC_TEST("orchestrator handler: a model absent from the full catalog is skipped with a model_not_found cooldown") {
  Fixture fixture;
  co_await fixture.seed({std::string(SOL)});
  FakeUpstream upstream([](const std::string& model, const json::object&) {
    if (model == SOL) return servedSse(model);
    return rt::Response("unexpected model", {.status = 400});
  });
  const rt::GlobalFetchOverride fetch(upstream.fetch);

  const json::object body{{"model", "ubiquity/orchestrator"}, {"stream", true}, {"prompt_cache_key", "orchestrator-missing"},
                          {"previous_response_id", "resp_from_removed_candidate"}, {"reasoning", json::object{{"effort", "high"}}},
                          {"input", json::array{json::object{{"type", "reasoning"}, {"encrypted_content", "opaque"}},
                                                json::object{{"type", "message"}, {"role", "user"},
                                                             {"content", json::array{json::object{{"type", "input_text"}, {"text", std::string(PROMPT_SENTINEL)}}}}}}}};
  const rt::Request provider_state_request("https://ai.ubq.fi/v1/responses",
                                           {.method = "POST", .headers = rt::Headers{{"content-type", "application/json"}}, .body = rt::jsonStringify(body)});
  auto context = paid_context("orchestrator-missing");
  auto task = uos::responses_handler::handleResponses(provider_state_request, &context);
  const auto response = co_await std::move(task);
  EXPECT_EQ(response.status(), 200);
  EXPECT_EQ(response.headers().get("x-uos-orchestrator-served"), std::optional<std::string>(std::string(SOL)));
  EXPECT_EQ(upstream.models, (std::vector<std::string>{std::string(SOL)}));
  EXPECT(upstream.paid.empty());
  ASSERT_EQ(upstream.bodies.size(), std::size_t{1});
  EXPECT(!rt::get(upstream.bodies.front(), "previous_response_id"));
  const auto* forwarded_input = rt::getArray(upstream.bodies.front(), "input");
  ASSERT(forwarded_input);
  EXPECT(std::none_of(forwarded_input->begin(), forwarded_input->end(),
                      [](const json::value& item) { return rt::getString(item, "type") == std::optional<std::string_view>("reasoning"); }));
  auto reading = fixture.store->get(rt::KvKey{"uos_ai", "orchestrator_model_health", "v1"});
  const auto entry = co_await std::move(reading);
  ASSERT(!entry.value.isNull());
  const auto payload = entry.value.toJson();
  const auto* rows = rt::getArray(payload, "rows");
  ASSERT(rows);
  bool saw_astra = false;
  for (const auto& row : *rows) {
    if (rt::getString(row, "model") != std::optional<std::string_view>(ASTRA)) continue;
    saw_astra = true;
    EXPECT_EQ(rt::getString(row, "failure_class"), std::optional<std::string_view>("model_not_found"));
    const auto until = rt::getNumber(row, "until_ms");
    ASSERT(until.has_value());
    EXPECT(*until > rt::dateNow() + 23 * 60 * 60'000.0);
  }
  EXPECT(saw_astra);
  co_await rt::sleep(1);
}

ASYNC_TEST("orchestrator handler: every cooling candidate returns 503 before upstream") {
  Fixture fixture;
  co_await fixture.seed({std::string(ASTRA), std::string(SOL)}, true);
  const auto seeded_cooldowns = co_await orchestrator::loadCooldowns();
  EXPECT_EQ(seeded_cooldowns.size(), std::size_t{2});
  FakeUpstream upstream([](const std::string&, const json::object&) {
    return rt::Response("must not dispatch", {.status = 500});
  });
  const rt::GlobalFetchOverride fetch(upstream.fetch);

  auto context = paid_context("orchestrator-cooling");
  auto task = uos::responses_handler::handleResponses(request("orchestrator-cooling", "medium"), &context);
  const auto response = co_await std::move(task);
  EXPECT_EQ(response.status(), 503);
  EXPECT(response.headers().get("retry-after").has_value());
  EXPECT(upstream.models.empty());
  EXPECT(upstream.paid.empty());
  co_await rt::sleep(1);
}

ASYNC_TEST("orchestrator handler: a post-commit stream failure is not retried") {
  Fixture fixture;
  co_await fixture.seed({std::string(ASTRA), std::string(SOL)});
  FakeUpstream upstream([](const std::string& model, const json::object&) {
    if (model == ASTRA) return failedAfterCommitSse();
    if (model == SOL) return servedSse(model);
    return rt::Response("unexpected model", {.status = 400});
  });
  const rt::GlobalFetchOverride fetch(upstream.fetch);

  auto context = paid_context("orchestrator-post-commit");
  auto task = uos::responses_handler::handleResponses(request("orchestrator-post-commit", "high"), &context);
  const auto response = co_await std::move(task);
  EXPECT_EQ(response.status(), 200);
  auto text_task = response.text();
  const auto text = co_await std::move(text_task);
  EXPECT(text.find("PARTIAL_SEMANTIC") != std::string::npos);
  EXPECT_EQ(std::count(upstream.models.begin(), upstream.models.end(), std::string(ASTRA)), 1);
  EXPECT(std::find(upstream.models.begin(), upstream.models.end(), std::string(SOL)) == upstream.models.end());
  EXPECT(upstream.paid.empty());
  co_await rt::sleep(1);
}

TEST("orchestrator catalog: tool and reasoning contract stays conservative") {
  const auto row = uos::catalog::models::buildOrchestratorCodexRecord();
  EXPECT_EQ(rt::getString(row, "shell_type"), std::optional<std::string_view>("shell_command"));
  EXPECT(rt::get(row, "apply_patch_tool_type") && rt::get(row, "apply_patch_tool_type")->is_null());
  EXPECT_EQ(rt::getString(row, "web_search_tool_type"), std::optional<std::string_view>("text"));
  EXPECT_EQ(rt::getBool(row, "supports_parallel_tool_calls"), std::optional<bool>(false));
  const auto* levels = rt::getArray(row, "supported_reasoning_levels");
  ASSERT(levels);
  std::vector<std::string> names;
  for (const auto& level : *levels) names.push_back(std::string(rt::getString(level, "effort").value_or("")));
  EXPECT_EQ(names, (std::vector<std::string>{"low", "medium", "high", "xhigh", "max", "ultra"}));
  EXPECT(rt::deepEqual(row.at("apply_patch_tool_type"), json::value(nullptr)));
  EXPECT(rt::deepEqual(row.at("experimental_supported_tools"), json::array{}));
}

ASYNC_TEST("orchestrator handler: a dispatch 404 never becomes a model_not_found cooldown") {
  Fixture fixture;
  co_await fixture.seed({std::string(ASTRA), std::string(SOL)}, false, true);
  FakeUpstream upstream([](const std::string& model, const json::object&) {
    if (model == ASTRA) return servedSse(model);
    return rt::Response(R"({"error":{"message":"missing","code":"model_not_found","param":"model"}})",
                        {.status = 404, .headers = rt::Headers{{"content-type", "application/json"}}});
  });
  upstream.claude_models = {"claude-fable-5-2", "claude-opus-5-5"};
  const rt::GlobalFetchOverride fetch(upstream.fetch);

  std::vector<std::string> dispatched;
  orchestrator::OrchestratorOptions options;
  options.dispatch = [&dispatched](rt::Request, const orchestrator::CandidateDefinition& candidate, std::string model, json::object,
                                   const uos::openai_telemetry::UsageContext*) -> rt::Task<rt::Response> {
    dispatched.push_back(model);
    if (candidate.provider == "claude_code")
      co_return rt::Response(R"({"error":{"message":"missing","code":"model_not_found","param":"model"}})",
                             {.status = 404, .headers = rt::Headers{{"content-type", "application/json"}}});
    co_return servedSse(model);
  };
  const json::object body{{"model", "ubiquity/orchestrator"}, {"input", std::string(PROMPT_SENTINEL)}, {"stream", true},
                          {"prompt_cache_key", "orchestrator-dispatch-404"}, {"reasoning", json::object{{"effort", "high"}}}};
  const rt::Request provider_request("https://ai.ubq.fi/v1/responses",
                                     {.method = "POST", .headers = rt::Headers{{"content-type", "application/json"}},
                                      .body = rt::jsonStringify(body)});
  auto context = paid_context("orchestrator-dispatch-404");
  const auto response = co_await orchestrator::handleOrchestratorResponses(provider_request, body, &context, options);
  EXPECT_EQ(response.status(), 200);
  EXPECT_EQ(response.headers().get("x-uos-orchestrator-attempts"),
            std::optional<std::string>(std::string("claude-fable-5-2:upstream,") + std::string(ASTRA) + ":served"));
  ASSERT_EQ(dispatched.size(), std::size_t{2});
  EXPECT_EQ(dispatched[0], std::string("claude-fable-5-2"));
  EXPECT_EQ(dispatched[1], std::string(ASTRA));
  EXPECT(upstream.models.empty());
  EXPECT(upstream.paid.empty());

  auto reading = fixture.store->get(rt::KvKey{"uos_ai", "orchestrator_model_health", "v1"});
  const auto entry = co_await std::move(reading);
  ASSERT(!entry.value.isNull());
  const auto payload = entry.value.toJson();
  const auto* rows = rt::getArray(payload, "rows");
  ASSERT(rows);
  bool saw_fable = false;
  for (const auto& row : *rows) {
    if (rt::getString(row, "model") != std::optional<std::string_view>("claude-fable-5-2")) continue;
    saw_fable = true;
    EXPECT_EQ(rt::getString(row, "failure_class"), std::optional<std::string_view>("upstream"));
    const auto until = rt::getNumber(row, "until_ms");
    ASSERT(until.has_value());
    EXPECT(*until < rt::dateNow() + 5 * 60'000.0);
  }
  EXPECT(saw_fable);
}

ASYNC_TEST("orchestrator handler: a cold or failed Claude catalog does not erase a candidate") {
  for (const int models_status : {500, 200}) {
    Fixture fixture;
    co_await fixture.seed({std::string(ASTRA)}, false, true);
    FakeUpstream upstream([](const std::string& model, const json::object&) {
      if (model == ASTRA) return servedSse(model);
      return rt::Response(R"({"error":{"message":"missing","code":"model_not_found"}})",
                          {.status = 404, .headers = rt::Headers{{"content-type", "application/json"}}});
    });
    upstream.claude_models_status = models_status;
    const rt::GlobalFetchOverride fetch(upstream.fetch);

    std::vector<std::string> dispatched;
    orchestrator::OrchestratorOptions options;
    options.dispatch = [&dispatched](rt::Request, const orchestrator::CandidateDefinition& candidate, std::string model, json::object,
                                     const uos::openai_telemetry::UsageContext*) -> rt::Task<rt::Response> {
      dispatched.push_back(model);
      if (candidate.provider == "claude_code")
        co_return rt::Response(R"({"error":{"message":"missing","code":"model_not_found"}})",
                               {.status = 404, .headers = rt::Headers{{"content-type", "application/json"}}});
      co_return servedSse(model);
    };
    const json::object body{{"model", "ubiquity/orchestrator"}, {"input", std::string(PROMPT_SENTINEL)}, {"stream", true},
                            {"prompt_cache_key", "orchestrator-cold-catalog"}, {"reasoning", json::object{{"effort", "medium"}}}};
    const rt::Request provider_request("https://ai.ubq.fi/v1/responses",
                                       {.method = "POST", .headers = rt::Headers{{"content-type", "application/json"}},
                                        .body = rt::jsonStringify(body)});
    auto context = paid_context("orchestrator-cold-catalog");
    const auto response = co_await orchestrator::handleOrchestratorResponses(provider_request, body, &context, options);
    EXPECT_EQ(response.status(), 200);
    EXPECT_EQ(dispatched.front(), std::string("claude-fable-5-2"));
    EXPECT_EQ(response.headers().get("x-uos-orchestrator-attempts"),
              std::optional<std::string>(std::string("claude-fable-5-2:upstream,") + std::string(ASTRA) + ":served"));

    auto reading = fixture.store->get(rt::KvKey{"uos_ai", "orchestrator_model_health", "v1"});
    const auto entry = co_await std::move(reading);
    if (!entry.value.isNull()) {
      const auto payload = entry.value.toJson();
      if (const auto* rows = rt::getArray(payload, "rows"))
        for (const auto& row : *rows)
          if (rt::getString(row, "model") == std::optional<std::string_view>("claude-fable-5-2"))
            EXPECT(rt::getString(row, "failure_class") != std::optional<std::string_view>("model_not_found"));
    }
  }
}

ASYNC_TEST("orchestrator handler: a definitive catalog miss records model_not_found before dispatch") {
  Fixture fixture;
  co_await fixture.seed({std::string(ASTRA)}, false, true);
  FakeUpstream upstream([](const std::string& model, const json::object&) {
    if (model == ASTRA) return servedSse(model);
    return rt::Response("unexpected model", {.status = 400});
  });
  upstream.claude_models = {"claude-opus-5-5"};
  const rt::GlobalFetchOverride fetch(upstream.fetch);

  std::vector<std::string> dispatched;
  orchestrator::OrchestratorOptions options;
  options.dispatch = [&dispatched](rt::Request, const orchestrator::CandidateDefinition& candidate, std::string model, json::object,
                                   const uos::openai_telemetry::UsageContext*) -> rt::Task<rt::Response> {
    dispatched.push_back(model);
    if (candidate.provider == "claude_code") co_return rt::Response("must not dispatch", {.status = 500});
    co_return servedSse(model);
  };
  const json::object body{{"model", "ubiquity/orchestrator"}, {"input", std::string(PROMPT_SENTINEL)}, {"stream", true},
                          {"prompt_cache_key", "orchestrator-definitive-miss"}, {"reasoning", json::object{{"effort", "low"}}}};
  const rt::Request provider_request("https://ai.ubq.fi/v1/responses",
                                     {.method = "POST", .headers = rt::Headers{{"content-type", "application/json"}},
                                      .body = rt::jsonStringify(body)});
  auto context = paid_context("orchestrator-definitive-miss");
  const auto response = co_await orchestrator::handleOrchestratorResponses(provider_request, body, &context, options);
  EXPECT_EQ(response.status(), 200);
  EXPECT(!dispatched.empty());
  EXPECT(std::find(dispatched.begin(), dispatched.end(), std::string("claude-fable-5-2")) == dispatched.end());

  auto reading = fixture.store->get(rt::KvKey{"uos_ai", "orchestrator_model_health", "v1"});
  const auto entry = co_await std::move(reading);
  ASSERT(!entry.value.isNull());
  const auto payload = entry.value.toJson();
  const auto* rows = rt::getArray(payload, "rows");
  ASSERT(rows);
  bool saw_fable = false;
  for (const auto& row : *rows) {
    if (rt::getString(row, "model") != std::optional<std::string_view>("claude-fable-5-2")) continue;
    saw_fable = true;
    EXPECT_EQ(rt::getString(row, "failure_class"), std::optional<std::string_view>("model_not_found"));
    const auto until = rt::getNumber(row, "until_ms");
    ASSERT(until.has_value());
    EXPECT(*until > rt::dateNow() + 23 * 60 * 60'000.0);
  }
  EXPECT(saw_fable);
}

ASYNC_TEST("orchestrator handler: a durable Claude 429 returns rate_limit with the provider retry deadline") {
  Fixture fixture;
  co_await fixture.seed({std::string(ASTRA)}, false, true);
  FakeUpstream upstream([](const std::string& model, const json::object&) {
    if (model == ASTRA) return servedSse(model);
    return rt::Response(R"({"error":{"message":"missing","code":"model_not_found"}})",
                        {.status = 404, .headers = rt::Headers{{"content-type", "application/json"}}});
  });
  upstream.claude_models = {"claude-fable-5-2", "claude-opus-5-5"};
  upstream.claude_handler = [](const json::object&) {
    const auto reset = std::to_string(static_cast<long long>(rt::dateNow() / 1000.0) + 6 * 3600);
    rt::Headers headers{{"content-type", "application/json"},
                        {"anthropic-ratelimit-unified-7d-status", "allowed_warning"},
                        {"anthropic-ratelimit-unified-7d-utilization", "0.8"},
                        {"anthropic-ratelimit-unified-7d-reset", reset}};
    return rt::Response(R"({"type":"error","error":{"type":"rate_limit_error","message":"rate limited"}})",
                        {.status = 429, .headers = std::move(headers)});
  };
  const rt::GlobalFetchOverride fetch(upstream.fetch);

  auto context = paid_context("orchestrator-claude-429");
  const auto response = co_await uos::responses_handler::handleResponses(request("orchestrator-claude-429", "high"), &context);
  EXPECT_EQ(response.status(), 200);
  EXPECT_EQ(response.headers().get("x-uos-orchestrator-attempts"),
            std::optional<std::string>(std::string("claude-fable-5-2:rate_limit,") + std::string(ASTRA) + ":served"));
  EXPECT(std::find(upstream.models.begin(), upstream.models.end(), std::string("claude-fable-5-2")) == upstream.models.end());
  EXPECT(upstream.paid.empty());

  auto reading = fixture.store->get(rt::KvKey{"uos_ai", "orchestrator_model_health", "v1"});
  const auto entry = co_await std::move(reading);
  ASSERT(!entry.value.isNull());
  const auto payload = entry.value.toJson();
  const auto* rows = rt::getArray(payload, "rows");
  ASSERT(rows);
  bool saw_fable = false;
  for (const auto& row : *rows) {
    if (rt::getString(row, "model") != std::optional<std::string_view>("claude-fable-5-2")) continue;
    saw_fable = true;
    EXPECT_EQ(rt::getString(row, "failure_class"), std::optional<std::string_view>("rate_limit"));
    const auto until = rt::getNumber(row, "until_ms");
    ASSERT(until.has_value());
    EXPECT(*until > rt::dateNow() + 3 * 60 * 60'000.0);
  }
  EXPECT(saw_fable);
}

ASYNC_TEST("orchestrator handler: a Claude principal denial cannot suppress the model for other keys") {
  Fixture fixture;
  co_await fixture.seed({std::string(ASTRA)}, false, true);
  FakeUpstream upstream([](const std::string& model, const json::object&) { return servedSse(model); });
  upstream.claude_models = {"claude-fable-5-2", "claude-opus-5-5"};
  int claudeCalls = 0;
  upstream.claude_handler = [&](const json::object& body) {
    ++claudeCalls;
    EXPECT_EQ(rt::getString(body, "model"), "claude-fable-5-2");
    return rt::Response(
      "event: message_start\ndata: {\"type\":\"message_start\",\"message\":{\"id\":\"msg_fable\",\"type\":\"message\",\"role\":\"assistant\",\"model\":\"claude-fable-5-2\",\"content\":[],\"usage\":{\"input_tokens\":1,\"output_tokens\":0}}}\n\n"
      "event: content_block_start\ndata: {\"type\":\"content_block_start\",\"index\":0,\"content_block\":{\"type\":\"text\",\"text\":\"Allowed key\"}}\n\n"
      "event: content_block_stop\ndata: {\"type\":\"content_block_stop\",\"index\":0}\n\n"
      "event: message_delta\ndata: {\"type\":\"message_delta\",\"delta\":{\"stop_reason\":\"end_turn\"},\"usage\":{\"output_tokens\":1}}\n\n"
      "event: message_stop\ndata: {\"type\":\"message_stop\"}\n\n",
      {.headers = rt::Headers{{"content-type", "text/event-stream"}}});
  };
  const rt::GlobalFetchOverride fetch(upstream.fetch);

  auto context = paid_context("orchestrator-principal-denied");
  context.keyId.reset();
  const auto response = co_await uos::responses_handler::handleResponses(request("orchestrator-principal-denied", "high"), &context);
  EXPECT_EQ(response.status(), 200);
  EXPECT_EQ(response.headers().get("x-uos-orchestrator-attempts"), std::string("claude-fable-5-2:auth,") + std::string(ASTRA) + ":served");
  co_await response.text();
  EXPECT_EQ(claudeCalls, 0);
  EXPECT_EQ(upstream.models, (std::vector<std::string>{std::string(ASTRA)}));
  const auto cooldowns = co_await orchestrator::loadCooldowns();
  EXPECT(std::none_of(cooldowns.begin(), cooldowns.end(), [](const auto& row) { return row.model == "claude-fable-5-2"; }));

  auto allowedContext = paid_context("orchestrator-principal-allowed");
  const auto allowed = co_await uos::responses_handler::handleResponses(request("orchestrator-principal-allowed", "high"), &allowedContext);
  EXPECT_EQ(allowed.status(), 200);
  EXPECT_EQ(allowed.headers().get("x-uos-orchestrator-served"), "claude-fable-5-2");
  const auto text = co_await allowed.text();
  EXPECT(text.find("Allowed key") != std::string::npos);
  EXPECT_EQ(claudeCalls, 1);
}

ASYNC_TEST("orchestrator handler: gemini_auth_rejected stays auth on a 429") {
  Fixture fixture;
  co_await fixture.seed({std::string(ASTRA)}, false, false, true);
  FakeUpstream upstream([](const std::string& model, const json::object&) {
    if (model == ASTRA) return servedSse(model);
    return rt::Response("unexpected model", {.status = 400});
  });
  const rt::GlobalFetchOverride fetch(upstream.fetch);

  std::vector<std::string> dispatched;
  orchestrator::OrchestratorOptions options;
  options.dispatch = [&dispatched](rt::Request, const orchestrator::CandidateDefinition& candidate, std::string model, json::object,
                                   const uos::openai_telemetry::UsageContext*) -> rt::Task<rt::Response> {
    dispatched.push_back(model);
    if (candidate.provider == "gemini")
      co_return rt::Response(R"({"error":{"message":"The Antigravity session was rejected","code":"gemini_auth_rejected"}})",
                             {.status = 429, .headers = rt::Headers{{"content-type", "application/json"}}});
    co_return servedSse(model);
  };
  const json::object body{{"model", "ubiquity/orchestrator"}, {"input", std::string(PROMPT_SENTINEL)}, {"stream", true},
                          {"prompt_cache_key", "orchestrator-gemini-auth"}, {"reasoning", json::object{{"effort", "medium"}}}};
  const rt::Request provider_request("https://ai.ubq.fi/v1/responses",
                                     {.method = "POST", .headers = rt::Headers{{"content-type", "application/json"}},
                                      .body = rt::jsonStringify(body)});
  auto context = paid_context("orchestrator-gemini-auth");
  const auto response = co_await orchestrator::handleOrchestratorResponses(provider_request, body, &context, options);
  EXPECT_EQ(response.status(), 200);
  EXPECT_EQ(response.headers().get("x-uos-orchestrator-attempts"),
            std::optional<std::string>(std::string("gemini-4-neon:auth,") + std::string(ASTRA) + ":served"));
  ASSERT_EQ(dispatched.size(), std::size_t{2});
  EXPECT_EQ(dispatched[0], std::string("gemini-4-neon"));

  auto reading = fixture.store->get(rt::KvKey{"uos_ai", "orchestrator_model_health", "v1"});
  const auto entry = co_await std::move(reading);
  ASSERT(!entry.value.isNull());
  const auto payload = entry.value.toJson();
  const auto* rows = rt::getArray(payload, "rows");
  ASSERT(rows);
  bool saw_gemini = false;
  for (const auto& row : *rows) {
    if (rt::getString(row, "model") != std::optional<std::string_view>("gemini-4-neon")) continue;
    saw_gemini = true;
    EXPECT_EQ(rt::getString(row, "failure_class"), std::optional<std::string_view>("auth"));
    EXPECT(rt::getString(row, "generation").has_value());
  }
  EXPECT(saw_gemini);
}

ASYNC_TEST("orchestrator handler: Gemini context rejection falls through without cooling, ordinary 400 still cools") {
  for (const bool context_error : {true, false}) {
    Fixture fixture;
    co_await fixture.seed({std::string(ASTRA), std::string(SOL), "gpt-6-luna"}, false, false, true);
    FakeUpstream upstream([](const std::string& model, const json::object&) { return servedSse(model); });
    const rt::GlobalFetchOverride fetch(upstream.fetch);
    std::vector<std::string> dispatched;
    orchestrator::OrchestratorOptions options;
    options.dispatch = [context_error, &dispatched](rt::Request, const orchestrator::CandidateDefinition& candidate, std::string model,
                                                   json::object, const uos::openai_telemetry::UsageContext*) -> rt::Task<rt::Response> {
      dispatched.push_back(model);
      if (candidate.provider == "gemini") {
        const auto message = context_error ? "The input token count (600000) exceeds the maximum number of tokens allowed (524288)." : "Invalid tool declaration";
        co_return rt::Response::json(json::object{{"error", json::object{{"code", "gemini_upstream_error"}, {"message", message}}}}, {.status = 400});
      }
      co_return servedSse(model);
    };
    const json::object body{{"model", "ubiquity/orchestrator"}, {"input", std::string(PROMPT_SENTINEL)}, {"stream", true}};
    const auto response = co_await orchestrator::handleOrchestratorResponses(request("context-fallback", "medium"), body, nullptr, options);
    EXPECT_EQ(response.status(), 200);
    EXPECT_EQ(dispatched, (std::vector<std::string>{"gemini-4-neon", std::string(ASTRA)}));
    EXPECT(orchestrator::candidate(ASTRA)->context_window > orchestrator::candidate("gemini-4-neon")->context_window);
    EXPECT_EQ(response.headers().get("x-uos-orchestrator-attempts"),
              std::optional<std::string>(std::string("gemini-4-neon:") + (context_error ? "context_window," : "upstream,") + std::string(ASTRA) + ":served"));
    EXPECT_EQ(response.headers().get("x-uos-orchestrator-served"), std::optional<std::string>(std::string(ASTRA)));
    (void)co_await response.text();
    const auto cooldowns = co_await orchestrator::loadCooldowns();
    if (context_error) EXPECT(cooldowns.empty());
    else {
      ASSERT_EQ(cooldowns.size(), std::size_t{1});
      EXPECT_EQ(cooldowns.front().model, "gemini-4-neon");
      EXPECT_EQ(cooldowns.front().failure_class, "upstream");
    }
  }
}

ASYNC_TEST("orchestrator handler: Gemini context rejection reaches the larger Claude window") {
  Fixture fixture;
  co_await fixture.seed({}, false, true, true);
  (void)co_await selection::storeProviderSelection(fixture.store, {"ubiquity", "claude_code", "gemini"});
  FakeUpstream upstream([](const std::string& model, const json::object&) { return servedSse(model); });
  upstream.claude_models = {"claude-fable-5-2", "claude-opus-5-5"};
  const rt::GlobalFetchOverride fetch(upstream.fetch);
  orchestrator::OrchestratorOptions options;
  options.dispatch = [](rt::Request, const orchestrator::CandidateDefinition& candidate, std::string model, json::object,
                        const uos::openai_telemetry::UsageContext*) -> rt::Task<rt::Response> {
    if (candidate.provider == "gemini") {
      const auto message = "The input token count (600000) exceeds the maximum number of tokens allowed (524288).";
      co_return rt::Response::json(json::object{{"error", json::object{{"code", "gemini_upstream_error"}, {"message", message}}}}, {.status = 400});
    }
    co_return servedSse(model);
  };
  const json::object body{{"model", "ubiquity/orchestrator"}, {"input", std::string(PROMPT_SENTINEL)}, {"stream", true},
                          {"prompt_cache_key", "larger-window"}};
  const auto provider_request = request("larger-window", "medium");
  orchestrator::recordConversationPin(orchestrator::conversationKey(provider_request, body), "gemini-4-neon", rt::dateNow());
  const auto response = co_await orchestrator::handleOrchestratorResponses(provider_request, body, nullptr, options);
  EXPECT_EQ(response.status(), 200);
  EXPECT(orchestrator::candidate("claude-fable-5-2")->context_window > orchestrator::candidate("gemini-4-neon")->context_window);
  EXPECT_EQ(response.headers().get("x-uos-orchestrator-attempts"),
            std::optional<std::string>("gemini-4-neon:context_window,claude-fable-5-2:served"));
  EXPECT_EQ(response.headers().get("x-uos-orchestrator-served"), std::optional<std::string>("claude-fable-5-2"));
  (void)co_await response.text();
  EXPECT((co_await orchestrator::loadCooldowns()).empty());
}

ASYNC_TEST("orchestrator handler: Gemini-only context rejection is a typed input error without cooldown or served candidate") {
  for (const auto& error : std::vector<json::object>{
         {{"stream_failure", true}, {"code", "context_length_exceeded"}, {"message", "input does not fit"}},
         {{"code", "gemini_upstream_error"}, {"message", "The input token count (600000) exceeds the maximum number of tokens allowed (524288)."}},
         {{"code", "context_length_exceeded"}, {"message", "input does not fit"}},
         {{"type", "context_length_exceeded"}, {"message", "input does not fit"}}}) {
    Fixture fixture;
    co_await fixture.seed({}, false, false, true);
    (void)co_await selection::storeProviderSelection(fixture.store, {"ubiquity", "gemini"});
    const rt::GlobalFetchOverride fetch(rt::Fetch([](rt::RequestInfo, rt::RequestInit) {
      return rt::Response("unexpected upstream request", {.status = 500});
    }));
    int calls = 0;
    orchestrator::OrchestratorOptions options;
    options.dispatch = [&error, &calls](rt::Request, const orchestrator::CandidateDefinition&, std::string, json::object,
                                      const uos::openai_telemetry::UsageContext*) -> rt::Task<rt::Response> {
      ++calls;
      if (rt::getBool(error, "stream_failure").value_or(false)) {
        co_return rt::Response(event("response.failed", json::object{{"response", json::object{{"id", "resp_context"}, {"status", "failed"}, {"error", error}}}}),
                               {.headers = rt::Headers{{"content-type", "text/event-stream"}}});
      }
      co_return rt::Response::json(json::object{{"error", error}}, {.status = 400});
    };
    const json::object body{{"model", "ubiquity/orchestrator"}, {"input", std::string(PROMPT_SENTINEL)}};
    const auto response = co_await orchestrator::handleOrchestratorResponses(request("context-exhausted", "medium", false), body, nullptr, options);
    EXPECT_EQ(calls, 1);
    EXPECT_EQ(response.status(), 400);
    EXPECT_EQ(response.headers().get("x-uos-orchestrator-attempts"), std::optional<std::string>("gemini-4-neon:context_window"));
    EXPECT(!response.headers().get("x-uos-orchestrator-served"));
    EXPECT(!response.headers().get("retry-after"));
    const auto payload = co_await response.json();
    EXPECT_EQ(rt::getString(payload.at("error"), "code"), std::optional<std::string_view>("orchestrator_context_window_exceeded"));
    EXPECT_EQ(rt::getString(payload.at("error"), "param"), std::optional<std::string_view>("input"));
    EXPECT((co_await orchestrator::loadCooldowns()).empty());
  }
}

ASYNC_TEST("orchestrator catalog: selection bounds exact-version, public, capabilities and admin snapshot windows") {
  Fixture fixture;
  co_await fixture.seed({std::string(ASTRA)}, false, false, true);
  const rt::env::ScopedOverride claude_environment{{{"CLAUDE_CODE_OAUTH_TOKEN", "orchestrator-catalog-fixture"}}};
  FakeUpstream upstream([](const std::string& model, const json::object&) { return servedSse(model); });
  const rt::GlobalFetchOverride fetch(upstream.fetch);
  const auto generation = co_await uos::catalog::store::getAuthGeneration(*fixture.store);
  const auto body = rt::jsonStringify(json::object{{"client_version", "0.170.0"},
    {"models", json::array{json::object{{"slug", ASTRA}, {"context_window", 400000}, {"max_context_window", 400000}}}}});
  const auto stored = co_await uos::catalog::store::storeCodexCatalog(*fixture.store,
    {.clientVersion = "0.170.0", .authGeneration = generation, .body = body, .fetchedAtMs = rt::dateNow()});
  ASSERT(stored);

  struct Case {
    std::vector<std::string> providers;
    double window;
    double compact;
  };
  const std::vector<Case> cases{
    {{"ubiquity", "gemini"}, 524288, 471859},
    {{"ubiquity", "codex"}, 1000000, 900000},
    {{"ubiquity", "claude_code"}, 1000000, 900000},
    {{"ubiquity", "gemini", "codex"}, 1000000, 900000},
    {{"ubiquity", "gemini", "claude_code"}, 1000000, 900000},
    {{"ubiquity", "openlux"}, 0, 0},
    {{"codex"}, 0, 0},
  };
  for (const auto& item : cases) {
    (void)co_await selection::storeProviderSelection(fixture.store, item.providers);
    const auto check = [&](const json::array& rows, bool codex) {
      bool found = false;
      for (const auto& row : rows) {
        if (rt::getString(row, codex ? "slug" : "id") != std::optional<std::string_view>(orchestrator::MODEL_ID)) continue;
        found = true;
        EXPECT_EQ(rt::getNumber(row, codex ? "context_window" : "context_window_tokens"), std::optional<double>(item.window));
        EXPECT_EQ(rt::getNumber(row, codex ? "max_context_window" : "max_context_window_tokens"), std::optional<double>(item.window));
        EXPECT_EQ(rt::getNumber(row, codex ? "auto_compact_token_limit" : "auto_compact_token_limit_tokens"), std::optional<double>(item.compact));
      }
      EXPECT_EQ(found, item.window > 0);
    };

    const rt::Request catalog_request("https://ai.ubq.fi/v1/models?client_version=0.170.0");
    const auto exact = co_await uos::catalog::index::handleCodexCatalogModels(catalog_request, "0.170.0");
    EXPECT_EQ(exact.status(), 200);
    const auto exact_payload = co_await exact.json();
    check(exact_payload.at("models").as_array(), true);

    const auto public_catalog = co_await uos::models::catalog::handlePublicModelCatalog();
    EXPECT_EQ(public_catalog.status(), 200);
    const auto public_payload = co_await public_catalog.json();
    check(public_payload.at("data").as_array(), false);

    const auto capabilities = co_await uos::models::catalog::handleModelCapabilities();
    EXPECT_EQ(capabilities.status(), 200);
    const auto capabilities_payload = co_await capabilities.json();
    check(capabilities_payload.at("data").as_array(), false);

    const auto snapshot = co_await uos::models::catalog::buildModelCatalogSnapshot();
    const auto snapshot_payload = json::value_from(snapshot);
    check(snapshot_payload.at("models").as_array(), false);
  }
}
