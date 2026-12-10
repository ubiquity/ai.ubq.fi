// Links the sources of tests/openrouter_serving_test.cpp.
#include "uos/catalog/models.hpp"
#include "uos/codex/account_routing.hpp"
#include "uos/codex/auth.hpp"
#include "uos/config.hpp"
#include "uos/kv.hpp"
#include "uos/models/codex_models_availability.hpp"
#include "uos/openai_telemetry.hpp"
#include "uos/provider/claude_code_models.hpp"
#include "uos/provider/health.hpp"
#include "uos/provider/metered.hpp"
#include "uos/provider/selection.hpp"
#include "uos/provider/surplus.hpp"
#include "uos/responses_handler.hpp"
#include "uos/runtime_config.hpp"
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
      uos::codex::auth::resetCodexAuthCacheForTest();
      uos::codex::account_routing::resetCodexAccountRoutingForTest();
      uos::runtime_config::resetRuntimeConfigCacheForTest();
      availability::resetCodexAccountModelsCacheForTest();
      uos::provider::claude_code_models::resetClaudeCodeModelsCacheForTest();
      selection::resetProviderSelectionCacheForTest();
      uos::provider::health::resetProviderHealthThrottleForTest();
      uos::provider::metered::resetMeteredModelsCacheForTest();
      uos::provider::surplus::resetSurplusModelsCacheForTest();
    }
    template <class T> rt::Task<void> put(const rt::KvKey& key, T&& value) {
      auto writing = store->set(key, rt::KvValue(json::value(std::forward<T>(value))));
      co_await std::move(writing);
    }
    rt::Task<void> seed(const std::vector<std::string>& catalog_models, bool cooling = false) {
      const double now = rt::dateNow();
      co_await put(selection::PROVIDER_SELECTION_KV_KEY,
                   json::object{{"provider_ids", json::array{"ubiquity", "codex", "surplus", "openlux"}}, {"updated_at_ms", now}});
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
    std::function<rt::Response(const std::string&, const json::object&)> handler;
    rt::Fetch fetch;

    explicit FakeUpstream(std::function<rt::Response(const std::string&, const json::object&)> handler_)
        : handler(std::move(handler_)), fetch(rt::Fetch([this](rt::RequestInfo input, rt::RequestInit init) -> rt::Response {
            const std::string url = urlOf(input);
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

ASYNC_TEST("orchestrator handler: a model absent from the current account catalog is skipped without cooldown") {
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
  if (!entry.value.isNull()) {
    const auto payload = entry.value.toJson();
    const auto* rows = rt::getArray(payload, "rows");
    if (rows) for (const auto& row : *rows) EXPECT(rt::getString(row, "model") != std::optional<std::string_view>(ASTRA));
  }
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
  EXPECT(rt::get(row, "web_search_tool_type") && rt::get(row, "web_search_tool_type")->is_null());
  EXPECT_EQ(rt::getBool(row, "supports_parallel_tool_calls"), std::optional<bool>(false));
  const auto* levels = rt::getArray(row, "supported_reasoning_levels");
  ASSERT(levels);
  std::vector<std::string> names;
  for (const auto& level : *levels) names.push_back(std::string(rt::getString(level, "effort").value_or("")));
  EXPECT_EQ(names, (std::vector<std::string>{"low", "medium", "high", "xhigh", "max", "ultra"}));
  EXPECT(rt::deepEqual(row.at("apply_patch_tool_type"), json::value(nullptr)));
  EXPECT(rt::deepEqual(row.at("experimental_supported_tools"), json::array{}));
}
