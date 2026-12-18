// Links the sources of tests/codex_serial_routing_http_test.cpp.
// Focused real-gateway coverage for the orchestrator admin whitelist gate and
// the current Astra candidate, using the loopback HTTP fixture and the OS
// sandbox supplied by tools/macos-build.sh or the portable test driver.
#include "tests/helpers/loopback_http.hpp"
#include "tests/helpers/responses_conformance_client.hpp"
#include "uos/codex/account_routing.hpp"
#include "uos/codex/auth.hpp"
#include "uos/config.hpp"
#include "uos/handler/serve_handler.hpp"
#include "uos/kv.hpp"
#include "uos/models/codex_models_availability.hpp"
#include "uos/models/codex_models_whitelist.hpp"
#include "uos/openai_telemetry.hpp"
#include "uos/provider/capacity_events.hpp"
#include "uos/provider/health.hpp"
#include "uos/provider/metered.hpp"
#include "uos/provider/selection.hpp"
#include "uos/provider/surplus.hpp"
#include "uos/responses_handler.hpp"
#include "uos/runtime_config.hpp"
#include "uos/runtime/http.hpp"
#include "uos/synthetic/orchestrator.hpp"

#include "uos/rt/clock.hpp"
#include "uos/rt/console.hpp"
#include "uos/rt/date.hpp"
#include "uos/rt/env.hpp"
#include "uos/rt/fetch.hpp"
#include "uos/rt/json.hpp"
#include "uos/rt/kv.hpp"
#include "uos/rt/number.hpp"
#include "uos/rt/string.hpp"
#include "uos/rt/test_async.hpp"
#include "uos/rt/url.hpp"

#include <algorithm>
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
  namespace whitelist = uos::models::codex_models_whitelist;
  namespace wire = uos::runtime::http;
  namespace loopback = uos::tests::helpers::loopback_http;

  constexpr std::string_view CURRENT_ASTRA = "gpt-6.3-astra";
  constexpr std::string_view LEGACY_ASTRA = "gpt-6.2-astra";
  constexpr std::string_view SOL = "gpt-6.2-sol";
  constexpr std::string_view LUNA = "gpt-6-luna";
  constexpr std::string_view PROMPT_SENTINEL = "ORCHESTRATOR_WHITELIST_PROMPT_SENTINEL";

  std::string event(std::string_view type, json::object body) {
    body["type"] = std::string(type);
    return "data: " + rt::jsonStringify(json::value(body)) + "\n\n";
  }

  rt::Response rateLimited() {
    return rt::Response(R"({"error":{"message":"rate limited","type":"rate_limit_exceeded"}})",
                        {.status = 429, .headers = rt::Headers{{"content-type", "application/json"}, {"retry-after", "60"}}});
  }

  rt::Response servedSse(std::string_view model) {
    const std::string text = "WHITELIST_SERVED_" + std::string(model);
    std::string body;
    body += event("response.created", json::object{{"response", json::object{{"id", "resp_" + std::string(model)}, {"created_at", 0}}}});
    body += event("response.output_text.delta", json::object{{"response_id", "resp_" + std::string(model)}, {"item_id", "msg_0"}, {"output_index", 0},
                                                             {"content_index", 0}, {"delta", text}});
    const json::object response{{"id", "resp_" + std::string(model)}, {"object", "response"}, {"status", "completed"}, {"model", std::string(model)},
                                {"output", json::array{json::object{{"type", "message"}, {"status", "completed"}, {"role", "assistant"},
                                                                    {"content", json::array{json::object{{"type", "output_text"}, {"text", text},
                                                                                                         {"annotations", json::array{}}}}}}}},
                                {"usage", json::object{{"input_tokens", 1}, {"output_tokens", 1}, {"total_tokens", 2}}}};
    body += event("response.completed", json::object{{"response", response}});
    return rt::Response(body, {.headers = rt::Headers{{"content-type", "text/event-stream"}}});
  }

  struct GatewayReply {
    int status = 0;
    std::string served;
    std::string attempts;
    std::string upstream;
    std::string body;
  };

  struct Fixture {
    rt::env::ScopedOverride environment{{
      {"HOME", "/nonexistent/orchestrator-whitelist"}, {"CODEX_HOME", std::nullopt}, {"CODEX_AUTH_JSON_B64", std::nullopt},
      {"CLAUDE_API_KEY", std::nullopt}, {"CLAUDE_CODE_OAUTH_TOKEN", std::nullopt}, {"CLAUDE_CODE_WORKSPACE_ID", std::nullopt},
      {"CLAUDE_CODE_ALLOWED_KEY_IDS", std::nullopt}, {"METERED_API_KEY", std::nullopt}, {"SURPLUS_API_KEY", std::nullopt},
      {"OPENLUX_API_KEY", std::nullopt}, {"UOS_GATEWAY_ARTIFICIAL_ANALYSIS_API_KEY", std::nullopt}}};
    loopback::ScopedLoopbackFetch network;
    rt::console::Capture logs{{rt::console::Method::info, rt::console::Method::warn}};
    uos::config::Config savedConfig = uos::config::config;
    std::shared_ptr<rt::MemoryKv> store = std::make_shared<rt::MemoryKv>([] { return rt::dateNow(); });
    std::optional<wire::HttpServer> provider;
    std::optional<wire::HttpServer> gateway;
    std::unique_ptr<rt::GlobalFetchOverride> fetch;
    std::vector<std::string> upstreamModels;
    std::vector<std::string> upstreamPaths;
    std::vector<std::string> rankingPaths;
    std::string token = "orchestrator-whitelist-test";
    std::string gatewayOrigin;
    bool failAstra = false;
    std::string expectedInput;

    Fixture() {
      uos::config::config = savedConfig;
      uos::config::config.codexAuthJsonB64.clear();
      uos::config::config.isDeploy = true;
      uos::config::config.isProductionTimeline = true;
      uos::config::config.authTokens = {token};
      uos::kv::setKvForTest(store);
      uos::provider::capacity_events::setProviderCapacitySampleTriggerForTest([](const auto&) {});
      reset();
    }

    ~Fixture() {
      uos::provider::capacity_events::setProviderCapacitySampleTriggerForTest(nullptr);
      uos::kv::setKvForTest(nullptr);
      uos::config::config = savedConfig;
      reset();
    }

    static void reset() {
      orchestrator::resetPinsForTest();
      orchestrator::resetRankingForTest();
      uos::codex::auth::resetCodexAuthCacheForTest();
      uos::codex::account_routing::resetCodexAccountRoutingForTest();
      uos::runtime_config::resetRuntimeConfigCacheForTest();
      availability::resetCodexAccountModelsCacheForTest();
      selection::resetProviderSelectionCacheForTest();
      uos::provider::health::resetProviderHealthThrottleForTest();
      uos::provider::metered::resetMeteredModelsCacheForTest();
      uos::provider::surplus::resetSurplusModelsCacheForTest();
    }

    template <class T> rt::Task<void> put(const rt::KvKey& key, T&& value) {
      auto writing = store->set(key, rt::KvValue(json::value(std::forward<T>(value))));
      co_await std::move(writing);
    }

    rt::Task<void> setWhitelist(std::optional<std::vector<std::string>> ids) {
      if (!ids) {
        auto deleting = store->delete_(whitelist::CODEX_MODELS_WHITELIST_KV_KEY);
        co_await std::move(deleting);
        co_return;
      }
      json::array modelIds;
      for (const auto& id : *ids) modelIds.emplace_back(id);
      co_await put(whitelist::CODEX_MODELS_WHITELIST_KV_KEY,
                   json::object{{"model_ids", std::move(modelIds)}, {"updated_at_ms", rt::dateNow()}});
    }

    rt::Task<void> seed(const std::vector<std::string>& catalogModels, const std::optional<std::vector<std::string>>& allowed) {
      const double now = rt::dateNow();
      co_await put(selection::PROVIDER_SELECTION_KV_KEY,
                   json::object{{"provider_ids", json::array{"ubiquity", "codex"}}, {"updated_at_ms", now}});
      co_await put(uos::codex::auth::CODEX_AUTH_POOL_KV_KEY,
                   json::object{{"accounts", json::array{json::object{{"access_token", "access-orchestrator-whitelist"},
                                                                   {"refresh_token", "refresh-orchestrator-whitelist"},
                                                                   {"account_id", "orchestrator-whitelist-account"},
                                                                   {"updated_at_ms", now}}}},
                                {"updated_at_ms", now}});
      json::array models;
      for (const auto& slug : catalogModels) {
        models.push_back(json::object{{"slug", slug}, {"display_name", slug}, {"context_window", 1'000'000},
                                      {"max_context_window", 1'000'000}, {"auto_compact_token_limit", 900'000},
                                      {"default_reasoning_level", "medium"},
                                      {"supported_reasoning_levels", json::array{"low", "medium", "high", "xhigh", "max"}}});
      }
      const json::object snapshot{{"source", "orchestrator-whitelist-fixture"}, {"client_version", "0.177.4"}, {"updated_at_ms", now}, {"models", models}};
      co_await put(uos::codex::auth::CODEX_MODELS_KV_KEY, snapshot);
      const auto runtime = uos::runtime_config::buildRuntimeConfig(snapshot);
      co_await put(uos::runtime_config::RUNTIME_CONFIG_V2_KEY, uos::runtime_config::toJson(runtime));
      json::array slugs;
      for (const auto& slug : catalogModels) slugs.emplace_back(slug);
      co_await put(availability::CODEX_ACCOUNT_MODELS_KV_KEY,
                   json::object{{"accounts", json::object{{"orchestrator-whitelist-account",
                                                           json::object{{"client_version", "0.177.4"}, {"slugs", std::move(slugs)}, {"updated_at_ms", now}}}}},
                                {"unsupported", json::object{}}});
      // Ranking prefers the current Astra and also carries the legacy slug. A
      // stale pin or ranking must never override the admin whitelist.
      co_await put(rt::KvKey{"uos_ai", "orchestrator_ranking", "v1"},
                   json::object{{"generated_at_ms", now}, {"rows", json::array{
                     json::object{{"slug", "gpt-6-2-astra"}, {"score", 999.0}},
                     json::object{{"slug", "gpt-6-3-astra"}, {"score", 100.0}},
                     json::object{{"slug", "gpt-6-2-sol"}, {"score", 10.0}}}}});
      co_await setWhitelist(allowed);
    }

    rt::Task<void> start() {
      wire::ServeHttpOptions options;
      options.hostname = "127.0.0.1";
      options.port = 0;
      options.onListen = [](const auto&) {};
      provider = wire::serveHttp(options, [this](rt::Request request, wire::ServeHandlerInfo) -> rt::Task<rt::Response> {
        const auto path = rt::URL(request.url()).pathname();
        upstreamPaths.push_back(path);
        if (path == "/artificial-analysis") {
          rankingPaths.push_back(request.url());
          co_return rt::Response::json(json::object{
            {"data", json::array{
              json::object{{"slug", "gpt-6-3-astra"}, {"evaluations", json::object{{"artificial_analysis_intelligence_index", 99}}}},
              json::object{{"slug", "gpt-6-2-sol"}, {"evaluations", json::object{{"artificial_analysis_intelligence_index", 50}}}}
            }},
            {"pagination", json::object{{"has_more", false}, {"total_pages", 1}}}
          });
        }
        if (path != "/codex/responses") co_return rt::Response("not found", {.status = 404});
        auto reading = request.json();
        const auto body = co_await std::move(reading);
        const std::string model = std::string(rt::getString(body, "model").value_or(""));
        if (!expectedInput.empty() && rt::jsonStringify(body).find(expectedInput) == std::string::npos)
          co_return rt::Response("missing long input", {.status = 400});
        upstreamModels.push_back(model);
        if (model == CURRENT_ASTRA && failAstra) co_return rateLimited();
        co_return servedSse(model);
      });
      const auto providerAddress = co_await provider->ready.wait();
      const std::string providerOrigin = "http://127.0.0.1:" + rt::numberToString(providerAddress.port);
      fetch = std::make_unique<rt::GlobalFetchOverride>(rt::Fetch([providerOrigin](rt::RequestInfo input, rt::RequestInit init) -> rt::Task<rt::Response> {
        std::string url;
        if (const auto* text = std::get_if<std::string>(&input)) url = *text;
        else if (const auto* value = std::get_if<rt::URL>(&input)) url = value->href();
        else url = std::get<rt::Request>(input).url();
        if (rt::startsWith(url, orchestrator::RANKING_API)) {
          url = providerOrigin + "/artificial-analysis" + rt::URL(url).search();
        } else if (rt::startsWith(url, uos::config::config.codexBaseUrl + "/models")) {
          const json::object astra{{"slug", std::string(CURRENT_ASTRA)}, {"display_name", "Astra"}, {"context_window", 1'050'000},
                                   {"max_context_window", 1'050'000}, {"supported_reasoning_levels", json::array{"high"}}};
          co_return rt::Response::json(json::object{{"models", json::array{astra}}});
        } else if (url == uos::config::config.codexBaseUrl + "/responses") {
          url = providerOrigin + "/codex/responses";
        } else if (rt::startsWith(url, "https://chatgpt.com/") || rt::startsWith(url, "https://auth.openai.com/")) {
          // Optional quota/usage probes are outside this model-dispatch fixture.
          co_return rt::Response("not found", {.status = 404});
        }
        const std::string host = rt::URL(url).hostname();
        if (host != "127.0.0.1" && host != "localhost") throw rt::JsError("unmapped external URL refused by loopback HTTP fixture");
        co_return co_await rt::defaultFetch()(url, init);
      }));
      gateway = wire::serveHttp(options, uos::handler::serve_handler::createServeHandler());
      const auto gatewayAddress = co_await gateway->ready.wait();
      gatewayOrigin = "http://127.0.0.1:" + rt::numberToString(gatewayAddress.port);
    }

    rt::Task<GatewayReply> callModel(std::string promptKey, std::string model) {
      const json::object payload{{"model", std::move(model)}, {"input", expectedInput.empty() ? std::string(PROMPT_SENTINEL) : expectedInput}, {"stream", true},
                                 {"prompt_cache_key", std::move(promptKey)}, {"reasoning", json::object{{"effort", "high"}}}};
      rt::RequestInit init;
      init.method = "POST";
      init.headers = rt::Headers{{"authorization", "Bearer " + token}, {"content-type", "application/json"}};
      init.body = rt::jsonStringify(payload);
      auto fetching = rt::fetch(gatewayOrigin + "/v1/responses", std::move(init));
      auto response = co_await std::move(fetching);
      const int status = response.status();
      const std::string served = response.headers().get("x-uos-orchestrator-served").value_or("");
      const std::string attempts = response.headers().get("x-uos-orchestrator-attempts").value_or("");
      const std::string upstream = response.headers().get("x-uos-upstream").value_or("");
      auto reading = response.text();
      const auto text = co_await std::move(reading);
      co_return GatewayReply{status, served, attempts, upstream, text};
    }

    rt::Task<GatewayReply> callChatModel(std::string promptKey, std::string model) {
      const json::object payload{{"model", std::move(model)},
                                 {"messages", json::array{json::object{{"role", "user"}, {"content", std::string(PROMPT_SENTINEL)}}}},
                                 {"stream", false}, {"prompt_cache_key", std::move(promptKey)}, {"reasoning_effort", "high"}};
      rt::RequestInit init;
      init.method = "POST";
      init.headers = rt::Headers{{"authorization", "Bearer " + token}, {"content-type", "application/json"}};
      init.body = rt::jsonStringify(payload);
      auto fetching = rt::fetch(gatewayOrigin + "/v1/chat/completions", std::move(init));
      auto response = co_await std::move(fetching);
      const int status = response.status();
      const std::string served = response.headers().get("x-uos-orchestrator-served").value_or("");
      const std::string attempts = response.headers().get("x-uos-orchestrator-attempts").value_or("");
      const std::string upstream = response.headers().get("x-uos-upstream").value_or("");
      auto reading = response.text();
      const auto text = co_await std::move(reading);
      co_return GatewayReply{status, served, attempts, upstream, text};
    }

    rt::Task<GatewayReply> call(std::string promptKey) { co_return co_await callModel(std::move(promptKey), std::string(orchestrator::MODEL_ID)); }

    rt::Task<GatewayReply> callChat(std::string promptKey) { co_return co_await callChatModel(std::move(promptKey), std::string(orchestrator::MODEL_ID)); }

    rt::Task<void> stop() {
      if (gateway) {
        auto stopping = gateway->shutdown();
        co_await stopping.wait();
        gateway.reset();
      }
      if (provider) {
        auto stopping = provider->shutdown();
        co_await stopping.wait();
        provider.reset();
      }
      fetch.reset();
    }
  };
}

template <class Body>
rt::Task<void> runInFixture(Body body) {
  Fixture fixture;
  rt::Reason failure;
  try {
    co_await body(fixture);
  } catch (...) {
    failure = std::current_exception();
  }
  co_await fixture.stop();
  if (failure) std::rethrow_exception(failure);
}

ASYNC_TEST("orchestrator whitelist: real loopback gateway serves selected 6.3 and never attempts deselected 6.2") {
  co_await runInFixture([](Fixture& fixture) -> rt::Task<void> {
    co_await fixture.seed({std::string(CURRENT_ASTRA), std::string(LEGACY_ASTRA), std::string(SOL), std::string(LUNA)},
                          std::vector<std::string>{"ubiquity/orchestrator", std::string(CURRENT_ASTRA), std::string(SOL)});
    co_await fixture.start();
    const auto reply = co_await fixture.call("whitelist-primary");
    EXPECT_EQ(reply.status, 200);
    EXPECT_EQ(reply.served, std::string(CURRENT_ASTRA));
    EXPECT_EQ(reply.attempts, std::string(CURRENT_ASTRA) + ":served");
    EXPECT_EQ(fixture.upstreamModels, (std::vector<std::string>{std::string(CURRENT_ASTRA)}));
    EXPECT_EQ(fixture.upstreamPaths, (std::vector<std::string>{"/codex/responses"}));
    EXPECT(std::find(fixture.upstreamModels.begin(), fixture.upstreamModels.end(), std::string(LEGACY_ASTRA)) == fixture.upstreamModels.end());
    EXPECT(reply.body.find("WHITELIST_SERVED_" + std::string(CURRENT_ASTRA)) != std::string::npos);
    co_await rt::sleep(1);
  });
}

ASYNC_TEST("orchestrator whitelist: an eligible selected fallback is dispatched when 6.3 is not selected") {
  co_await runInFixture([](Fixture& fixture) -> rt::Task<void> {
    co_await fixture.seed({std::string(CURRENT_ASTRA), std::string(LEGACY_ASTRA), std::string(SOL), std::string(LUNA)},
                          std::vector<std::string>{"ubiquity/orchestrator", std::string(LUNA)});
    co_await fixture.start();
    const auto reply = co_await fixture.call("whitelist-fallback-selected");
    EXPECT_EQ(reply.status, 200);
    EXPECT_EQ(reply.served, std::string(LUNA));
    EXPECT_EQ(reply.attempts, std::string(LUNA) + ":served");
    EXPECT_EQ(fixture.upstreamModels, (std::vector<std::string>{std::string(LUNA)}));
    EXPECT(std::find(fixture.upstreamModels.begin(), fixture.upstreamModels.end(), std::string(CURRENT_ASTRA)) == fixture.upstreamModels.end());
    EXPECT(std::find(fixture.upstreamModels.begin(), fixture.upstreamModels.end(), std::string(LEGACY_ASTRA)) == fixture.upstreamModels.end());
    EXPECT(reply.body.find("WHITELIST_SERVED_" + std::string(LUNA)) != std::string::npos);
    co_await rt::sleep(1);
  });
}

ASYNC_TEST("orchestrator whitelist: removed candidates fail closed without an upstream request") {
  co_await runInFixture([](Fixture& fixture) -> rt::Task<void> {
    co_await fixture.seed({std::string(CURRENT_ASTRA), std::string(LEGACY_ASTRA), std::string(SOL), std::string(LUNA)},
                          std::vector<std::string>{std::string(LEGACY_ASTRA), "gemini-4-neon"});
    co_await fixture.start();
    const auto reply = co_await fixture.call("whitelist-removed-candidates");
    EXPECT_EQ(reply.status, 503);
    EXPECT(reply.body.find("selects no eligible orchestrator candidate") != std::string::npos);
    EXPECT(fixture.rankingPaths.empty());
    EXPECT(fixture.upstreamPaths.empty());
    EXPECT(fixture.upstreamModels.empty());
    co_await rt::sleep(1);
  });
}

ASYNC_TEST("orchestrator whitelist: real loopback chat completions serves only a selected candidate and fails closed") {
  co_await runInFixture([](Fixture& fixture) -> rt::Task<void> {
    co_await fixture.seed({std::string(CURRENT_ASTRA), std::string(LEGACY_ASTRA), std::string(SOL), std::string(LUNA)},
                          std::vector<std::string>{"ubiquity/orchestrator", std::string(CURRENT_ASTRA), std::string(SOL)});
    co_await fixture.start();
    const auto reply = co_await fixture.callChat("whitelist-chat-conversation");
    EXPECT_EQ(reply.status, 200);
    EXPECT(reply.body.find("WHITELIST_SERVED_" + std::string(CURRENT_ASTRA)) != std::string::npos);
    EXPECT_EQ(fixture.upstreamModels, (std::vector<std::string>{std::string(CURRENT_ASTRA)}));
    EXPECT_EQ(fixture.upstreamPaths, (std::vector<std::string>{"/codex/responses"}));
    EXPECT(std::find(fixture.upstreamModels.begin(), fixture.upstreamModels.end(), std::string(LEGACY_ASTRA)) == fixture.upstreamModels.end());

    // Absent, empty and candidate-less whitelists must deny the chat request
    // before any upstream dispatch, including when a prior request pinned 6.3.
    co_await fixture.setWhitelist(std::nullopt);
    const auto absent = co_await fixture.callChat("whitelist-chat-conversation");
    EXPECT_EQ(absent.status, 503);
    EXPECT(absent.body.find("unavailable, absent or invalid") != std::string::npos);
    EXPECT_EQ(fixture.upstreamModels.size(), std::size_t{1});

    co_await fixture.setWhitelist(std::vector<std::string>{});
    const auto empty = co_await fixture.callChat("whitelist-chat-conversation");
    EXPECT_EQ(empty.status, 503);
    EXPECT(empty.body.find("selects no orchestrator candidate") != std::string::npos);
    EXPECT_EQ(fixture.upstreamModels.size(), std::size_t{1});

    co_await fixture.setWhitelist(std::vector<std::string>{"ubiquity/orchestrator"});
    const auto denied = co_await fixture.callChat("whitelist-chat-conversation");
    EXPECT_EQ(denied.status, 503);
    EXPECT(denied.body.find("selects no eligible orchestrator candidate") != std::string::npos);
    EXPECT_EQ(fixture.upstreamModels.size(), std::size_t{1});
    co_await rt::sleep(1);
  });
}

ASYNC_TEST("orchestrator whitelist: narrowing and stale pins cannot bypass; absent and empty fail closed") {
  co_await runInFixture([](Fixture& fixture) -> rt::Task<void> {
    co_await fixture.seed({std::string(CURRENT_ASTRA), std::string(LEGACY_ASTRA), std::string(SOL), std::string(LUNA)},
                          std::vector<std::string>{std::string(CURRENT_ASTRA), std::string(SOL)});
    co_await fixture.start();
    const auto first = co_await fixture.call("whitelist-conversation");
    EXPECT_EQ(first.status, 200);
    EXPECT_EQ(first.served, std::string(CURRENT_ASTRA));
    EXPECT_EQ(fixture.upstreamModels, (std::vector<std::string>{std::string(CURRENT_ASTRA)}));

    // Narrow the whitelist between requests. Ranking still prefers 6.3 and the
    // conversation is pinned to 6.3, but both must yield to the current list.
    co_await fixture.setWhitelist(std::vector<std::string>{std::string(SOL)});
    const auto narrowed = co_await fixture.call("whitelist-conversation");
    EXPECT_EQ(narrowed.status, 200);
    EXPECT_EQ(narrowed.served, std::string(SOL));
    EXPECT_EQ(fixture.upstreamModels, (std::vector<std::string>{std::string(CURRENT_ASTRA), std::string(SOL)}));

    // Absent, empty, malformed and candidate-less settings all fail closed with
    // no upstream attempt.
    co_await fixture.setWhitelist(std::nullopt);
    const auto absent = co_await fixture.call("whitelist-absent");
    EXPECT_EQ(absent.status, 503);
    EXPECT_EQ(fixture.upstreamModels.size(), std::size_t{2});
    EXPECT(absent.body.find("model whitelist") != std::string::npos);

    co_await fixture.setWhitelist(std::vector<std::string>{});
    const auto empty = co_await fixture.call("whitelist-empty");
    EXPECT_EQ(empty.status, 503);
    EXPECT_EQ(fixture.upstreamModels.size(), std::size_t{2});
    EXPECT(empty.body.find("selects no orchestrator candidate") != std::string::npos);

    co_await fixture.put(whitelist::CODEX_MODELS_WHITELIST_KV_KEY, json::object{{"model_ids", json::array{std::string(CURRENT_ASTRA)}}});
    const auto invalid = co_await fixture.call("whitelist-invalid");
    EXPECT_EQ(invalid.status, 503);
    EXPECT_EQ(fixture.upstreamModels.size(), std::size_t{2});
    EXPECT(invalid.body.find("invalid") != std::string::npos);

    co_await fixture.setWhitelist(std::vector<std::string>{"ubiquity/orchestrator"});
    const auto candidateLess = co_await fixture.call("whitelist-orchestrator-only");
    EXPECT_EQ(candidateLess.status, 503);
    EXPECT_EQ(fixture.upstreamModels.size(), std::size_t{2});

    // Selecting 6.3 restores it; deselecting it again falls to SOL.
    co_await fixture.setWhitelist(std::vector<std::string>{std::string(CURRENT_ASTRA)});
    const auto restored = co_await fixture.call("whitelist-restored");
    EXPECT_EQ(restored.status, 200);
    EXPECT_EQ(restored.served, std::string(CURRENT_ASTRA));
    co_await fixture.setWhitelist(std::vector<std::string>{std::string(SOL)});
    const auto deselected = co_await fixture.call("whitelist-deselected");
    EXPECT_EQ(deselected.status, 200);
    EXPECT_EQ(deselected.served, std::string(SOL));
    EXPECT_EQ(fixture.upstreamModels, (std::vector<std::string>{std::string(CURRENT_ASTRA), std::string(SOL), std::string(CURRENT_ASTRA), std::string(SOL)}));
    EXPECT(std::find(fixture.upstreamModels.begin(), fixture.upstreamModels.end(), std::string(LEGACY_ASTRA)) == fixture.upstreamModels.end());
    EXPECT(std::find(fixture.upstreamModels.begin(), fixture.upstreamModels.end(), std::string(LUNA)) == fixture.upstreamModels.end());

    // With no authoritative KV source the route still fails closed and reports a
    // distinct unavailability reason instead of inferring consent.
    uos::kv::setKvForTest(nullptr);
    const auto unavailable = co_await fixture.call("whitelist-kv-unavailable");
    uos::kv::setKvForTest(fixture.store);
    selection::resetProviderSelectionCacheForTest();
    EXPECT_EQ(unavailable.status, 503);
    EXPECT_EQ(fixture.upstreamModels.size(), std::size_t{4});
    EXPECT(unavailable.body.find("unavailable") != std::string::npos);
    co_await rt::sleep(1);
  });
}

ASYNC_TEST("orchestrator whitelist: fallback, a later retry, and stale pins stay inside the current selection") {
  co_await runInFixture([](Fixture& fixture) -> rt::Task<void> {
    fixture.failAstra = true;
    co_await fixture.seed({std::string(CURRENT_ASTRA), std::string(LEGACY_ASTRA), std::string(SOL), std::string(LUNA)},
                          std::vector<std::string>{std::string(CURRENT_ASTRA), std::string(SOL)});
    co_await fixture.start();
    const auto reply = co_await fixture.call("whitelist-fallback");
    EXPECT_EQ(reply.status, 200);
    EXPECT_EQ(reply.served, std::string(SOL));
    EXPECT_EQ(reply.attempts, std::string(CURRENT_ASTRA) + ":rate_limit," + std::string(SOL) + ":served");
    EXPECT_EQ(fixture.upstreamModels, (std::vector<std::string>{std::string(CURRENT_ASTRA), std::string(SOL)}));
    EXPECT(std::find(fixture.upstreamModels.begin(), fixture.upstreamModels.end(), std::string(LEGACY_ASTRA)) == fixture.upstreamModels.end());
    EXPECT(std::find(fixture.upstreamModels.begin(), fixture.upstreamModels.end(), std::string(LUNA)) == fixture.upstreamModels.end());
    EXPECT(reply.body.find("WHITELIST_SERVED_" + std::string(SOL)) != std::string::npos);

    // A later request (including a client retry after the fallback) reloads the
    // current admin list. The prior SOL pin and the old fallback set cannot
    // restore either deselected model.
    fixture.failAstra = false;
    co_await fixture.setWhitelist(std::vector<std::string>{std::string(LUNA)});
    const auto retried = co_await fixture.call("whitelist-fallback");
    EXPECT_EQ(retried.status, 200);
    EXPECT_EQ(retried.served, std::string(LUNA));
    EXPECT_EQ(retried.attempts, std::string(LUNA) + ":served");
    EXPECT_EQ(fixture.upstreamModels,
              (std::vector<std::string>{std::string(CURRENT_ASTRA), std::string(SOL), std::string(LUNA)}));
    EXPECT(retried.body.find("WHITELIST_SERVED_" + std::string(LUNA)) != std::string::npos);
    co_await rt::sleep(1);
  });
}

ASYNC_TEST("orchestrator whitelist: unavailable 6.3 serves the selected eligible fallback") {
  co_await runInFixture([](Fixture& fixture) -> rt::Task<void> {
    co_await fixture.seed({std::string(LEGACY_ASTRA), std::string(SOL), std::string(LUNA)},
                          std::vector<std::string>{std::string(CURRENT_ASTRA), std::string(LUNA)});
    // Rank the unavailable 6.3 ahead of LUNA; the removed 6.2 Astra row is
    // ignored even when it has the highest score.
    co_await fixture.put(rt::KvKey{"uos_ai", "orchestrator_ranking", "v1"},
                         json::object{{"generated_at_ms", rt::dateNow()},
                                      {"rows", json::array{json::object{{"slug", "gpt-6-2-astra"}, {"score", 1000.0}},
                                                           json::object{{"slug", "gpt-6-3-astra"}, {"score", 999.0}},
                                                           json::object{{"slug", "gpt-6-luna"}, {"score", 100.0}}}}});
    co_await fixture.start();
    const auto reply = co_await fixture.call("whitelist-eligible-fallback");
    EXPECT_EQ(reply.status, 200);
    EXPECT_EQ(reply.served, std::string(LUNA));
    EXPECT_EQ(reply.attempts, std::string(LUNA) + ":served");
    EXPECT_EQ(fixture.upstreamModels, (std::vector<std::string>{std::string(LUNA)}));
    EXPECT_EQ(fixture.upstreamPaths, (std::vector<std::string>{"/codex/responses"}));
    EXPECT(reply.body.find("WHITELIST_SERVED_" + std::string(LUNA)) != std::string::npos);
    co_await rt::sleep(1);
  });
}

ASYNC_TEST("orchestrator whitelist: selected but unavailable 6.3 is skipped while direct 6.2 keeps its schema") {
  co_await runInFixture([](Fixture& fixture) -> rt::Task<void> {
    co_await fixture.seed({std::string(LEGACY_ASTRA), std::string(SOL)},
                          std::vector<std::string>{std::string(CURRENT_ASTRA), std::string(SOL)});
    co_await fixture.start();
    const auto orchestratorReply = co_await fixture.call("whitelist-unsupported-astra");
    EXPECT_EQ(orchestratorReply.status, 200);
    EXPECT_EQ(orchestratorReply.served, std::string(SOL));
    EXPECT_EQ(fixture.upstreamModels, (std::vector<std::string>{std::string(SOL)}));

    // Direct model requests stay outside the orchestrator gate: the whitelist is
    // a picker filter for them, so 6.2 remains directly addressable.
    const auto direct = co_await fixture.callModel("whitelist-direct-62", std::string(LEGACY_ASTRA));
    EXPECT_EQ(direct.status, 200);
    EXPECT_EQ(fixture.upstreamModels, (std::vector<std::string>{std::string(SOL), std::string(LEGACY_ASTRA)}));
    EXPECT(direct.body.find("WHITELIST_SERVED_" + std::string(LEGACY_ASTRA)) != std::string::npos);
    co_await rt::sleep(1);
  });
}

ASYNC_TEST("orchestrator whitelist: a nonempty candidate-less list rejects before any ranking request") {
  co_await runInFixture([](Fixture& fixture) -> rt::Task<void> {
    co_await fixture.seed({std::string(CURRENT_ASTRA), std::string(LEGACY_ASTRA), std::string(SOL), std::string(LUNA)},
                          std::vector<std::string>{"ubiquity/orchestrator"});
    co_await fixture.put(rt::KvKey{"uos_ai", "orchestrator_ranking", "v1"},
                         json::object{{"generated_at_ms", rt::dateNow() - orchestrator::RANKING_TTL_MS - 60'000},
                                      {"rows", json::array{json::object{{"slug", "gpt-6-3-astra"}, {"score", 100.0}}}}});
    rt::env::ScopedOverride aa_key({{"UOS_GATEWAY_ARTIFICIAL_ANALYSIS_API_KEY", "fixture-aa-key"}});
    orchestrator::resetRankingForTest();
    co_await fixture.start();
    const auto reply = co_await fixture.call("whitelist-no-selected-candidate-before-ranking");
    EXPECT_EQ(reply.status, 503);
    EXPECT(reply.body.find("selects no eligible orchestrator candidate") != std::string::npos);
    EXPECT(fixture.rankingPaths.empty());
    EXPECT(fixture.upstreamPaths.empty());
    EXPECT(fixture.upstreamModels.empty());
    co_await rt::sleep(1);
  });
}

ASYNC_TEST("orchestrator whitelist: exact-version HTTP catalog publishes the million-token contract") {
  uos::tests::helpers::responses_conformance_client::stageGatewayAssets();
  co_await runInFixture([](Fixture& fixture) -> rt::Task<void> {
    co_await fixture.seed({std::string(CURRENT_ASTRA)}, std::vector<std::string>{"ubiquity/orchestrator", std::string(CURRENT_ASTRA)});
    co_await fixture.start();
    rt::RequestInit init;
    init.method = "GET";
    init.headers = rt::Headers{{"authorization", "Bearer " + fixture.token}, {"user-agent", "codex_cli_rs/0.177.4"}};
    auto fetching = rt::fetch(fixture.gatewayOrigin + "/v1/models?client_version=0.177.4", std::move(init));
    auto response = co_await std::move(fetching);
    auto reading = response.text();
    const auto text = co_await std::move(reading);
    if (response.status() != 200) throw rt::JsError("catalog HTTP " + std::to_string(response.status()) + ": " + text.substr(0, 300));
    const auto body = rt::jsonParse(text);
    const auto* models = rt::getArray(body, "models");
    ASSERT(models);
    const auto found = std::find_if(models->begin(), models->end(), [](const auto& row) {
      return rt::getString(row, "slug") == orchestrator::MODEL_ID;
    });
    ASSERT(found != models->end());
    EXPECT_EQ(rt::getNumber(*found, "context_window"), std::optional<double>(1'000'000));
    EXPECT_EQ(rt::getNumber(*found, "max_context_window"), std::optional<double>(1'000'000));
    EXPECT_EQ(rt::getNumber(*found, "effective_context_window_percent"), std::optional<double>(95));
    EXPECT(fixture.upstreamModels.empty());
    for (int i = 0; i < 900'000; ++i) fixture.expectedInput += " hello";
    const auto reply = co_await fixture.call("long-orchestrator-request");
    EXPECT_EQ(reply.status, 200);
    EXPECT_EQ(fixture.upstreamModels, (std::vector<std::string>{std::string(CURRENT_ASTRA)}));
  });
}

ASYNC_TEST("orchestrator whitelist: loopback family-latest catalog updates, Responses and Chat dispatch, and exact denial") {
  co_await runInFixture([](Fixture& fixture) -> rt::Task<void> {
    co_await fixture.seed({"gpt-6.9-astra", "gpt-6.10-astra", "gpt-6.10-sol", "gpt-6-luna"},
                          std::vector<std::string>{"ubiquity/astra-latest", "ubiquity/sol-latest", "gpt-6.10-astra", "gpt-6.10-sol"});
    co_await fixture.start();
    {
      rt::RequestInit init;
      init.method = "GET";
      init.headers = rt::Headers{{"authorization", "Bearer " + fixture.token}};
      auto response = co_await rt::fetch(fixture.gatewayOrigin + "/v1/models", std::move(init));
      const auto text = co_await response.text();
      const auto payload = rt::jsonParse(text);
      const auto* rows = rt::getArray(payload, "data");
      ASSERT(rows);
      const auto has = [&](std::string_view id) {
        return std::any_of(rows->begin(), rows->end(), [&](const auto& row) { return rt::getString(row, "id") == id; });
      };
      EXPECT(has("ubiquity/astra-latest"));
      EXPECT(has("ubiquity/sol-latest"));
      EXPECT(has("gpt-6.10-astra"));
    }
    const auto responses = co_await fixture.callModel("family-latest-loopback", "ubiquity/astra-latest");
    EXPECT_EQ(responses.status, 200);
    EXPECT_EQ(fixture.upstreamModels, (std::vector<std::string>{"gpt-6.10-astra"}));
    EXPECT(responses.body.find("WHITELIST_SERVED_gpt-6.10-astra") != std::string::npos);

    const auto chat = co_await fixture.callChatModel("family-latest-chat-loopback", "ubiquity/sol-latest");
    EXPECT_EQ(chat.status, 200);
    EXPECT_EQ(fixture.upstreamModels.back(), std::string("gpt-6.10-sol"));
    EXPECT(chat.body.find("WHITELIST_SERVED_gpt-6.10-sol") != std::string::npos);

    co_await fixture.seed({"gpt-6.10-astra", "gpt-6.11-astra", "gpt-6.11-sol", "gpt-6-luna"},
                          std::vector<std::string>{"ubiquity/astra-latest", "gpt-6.11-astra", "gpt-6.11-sol"});
    uos::runtime_config::resetRuntimeConfigCacheForTest();
    availability::resetCodexAccountModelsCacheForTest();
    selection::resetProviderSelectionCacheForTest();
    const auto updated = co_await fixture.callModel("family-latest-updated", "ubiquity/astra-latest");
    EXPECT_EQ(updated.status, 200);
    EXPECT_EQ(fixture.upstreamModels.back(), std::string("gpt-6.11-astra"));

    const auto beforeDenied = fixture.upstreamModels.size();
    co_await fixture.setWhitelist(std::vector<std::string>{"ubiquity/astra-latest", "gpt-6.10-astra"});
    const auto denied = co_await fixture.callModel("family-latest-denied", "ubiquity/astra-latest");
    EXPECT_EQ(denied.status, 404);
    EXPECT_EQ(fixture.upstreamModels.size(), beforeDenied);
    co_await rt::sleep(1);
  });
}
