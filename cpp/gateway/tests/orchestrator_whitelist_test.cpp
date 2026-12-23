// Links the sources of tests/codex_serial_routing_http_test.cpp.
// Focused real-gateway coverage for catalog-derived orchestrator candidates and
// non-gating admin picker whitelists, using the loopback HTTP fixture and the OS
// sandbox supplied by tools/macos-build.sh or the portable test driver. Existing
// test registrations retain the historical whitelist suite names.
#include "tests/helpers/loopback_http.hpp"
#include "tests/helpers/responses_conformance_client.hpp"
#include "uos/api_key_policy.hpp"
#include "uos/codex/account_routing.hpp"
#include "uos/codex/auth.hpp"
#include "uos/config.hpp"
#include "uos/handler/serve_handler.hpp"
#include "uos/kv.hpp"
#include "uos/models/codex_models_availability.hpp"
#include "uos/models/codex_models_whitelist.hpp"
#include "uos/openai_telemetry.hpp"
#include "uos/provider/capacity_events.hpp"
#include "uos/provider/claude_code_accounts.hpp"
#include "uos/provider/claude_code_credentials.hpp"
#include "uos/provider/claude_code_models.hpp"
#include "uos/provider/health.hpp"
#include "uos/provider/metered.hpp"
#include "uos/provider/selection.hpp"
#include "uos/provider/surplus.hpp"
#include "uos/responses_handler.hpp"
#include "uos/runtime_config.hpp"
#include "uos/runtime/http.hpp"
#include "uos/synthetic/orchestrator.hpp"
#include "uos/utils.hpp"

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
  constexpr std::string_view API_KEY_ID = "orchestrator-whitelist-key";
  constexpr std::string_view CLAUDE_OPUS_OLD = "claude-opus-5-10";
  constexpr std::string_view CLAUDE_OPUS_NEW = "claude-opus-5-11";
  constexpr std::string_view CLAUDE_FABLE_OLD = "claude-fable-5-2";
  constexpr std::string_view CLAUDE_FABLE_NEW = "claude-fable-5-3";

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

  json::object modelRecord(std::string_view slug, double contextWindow = 1'000'000) {
    return json::object{{"slug", std::string(slug)}, {"display_name", std::string(slug)}, {"context_window", contextWindow},
                        {"max_context_window", contextWindow}, {"auto_compact_token_limit", contextWindow * 0.9},
                        {"default_reasoning_level", "medium"},
                        {"supported_reasoning_levels", json::array{"low", "medium", "high", "xhigh", "max"}}};
  }

  struct Fixture {
    rt::env::ScopedOverride environment{{
      {"HOME", "/nonexistent/orchestrator-whitelist"}, {"CODEX_HOME", std::nullopt}, {"CODEX_AUTH_JSON_B64", std::nullopt},
      {"CLAUDE_API_KEY", std::nullopt}, {"CLAUDE_CODE_OAUTH_TOKEN", std::nullopt}, {"CLAUDE_CODE_WORKSPACE_ID", std::nullopt},
      {"CLAUDE_CODE_ALLOWED_KEY_IDS", std::string(API_KEY_ID)}, {"METERED_API_KEY", std::nullopt}, {"SURPLUS_API_KEY", std::nullopt},
      {"OPENLUX_API_KEY", std::nullopt}, {"UOS_GATEWAY_ARTIFICIAL_ANALYSIS_API_KEY", std::nullopt}}};
    loopback::ScopedLoopbackFetch network;
    rt::console::Capture logs{{rt::console::Method::info, rt::console::Method::warn}};
    uos::config::Config savedConfig = uos::config::config;
    std::shared_ptr<rt::MemoryKv> store = std::make_shared<rt::MemoryKv>([] { return rt::dateNow(); });
    std::optional<wire::HttpServer> provider;
    std::optional<wire::HttpServer> gateway;
    std::unique_ptr<rt::GlobalFetchOverride> fetch;
    std::vector<std::string> upstreamModels;
    std::optional<json::array> upstreamCatalog;
    std::vector<std::string> upstreamPaths;
    std::vector<std::string> rankingPaths;
    std::vector<std::string> failModels;
    std::vector<std::string> claudeCatalog;
    std::vector<std::string> claudeDispatch;
    std::vector<std::string> paidRoutes;
    std::string token = "orchestrator-whitelist-test";
    std::string apiToken = "u_" + std::string(64, 'c');
    std::string gatewayOrigin;
    bool failAstra = false;
    bool failClaude = false;
    bool durableClaudeLimit = false;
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
      uos::provider::claude_code_models::resetClaudeCodeModelsCacheForTest();
      uos::provider::claude_code_credentials::resetClaudeCodeCredentialCacheForTest();
      uos::api_key_policy::resetApiKeyPolicyCacheForTest();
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

    rt::Task<void> seedModels(const json::array& models, const std::vector<std::string>& catalogModels,
                              const std::optional<std::vector<std::string>>& allowed, bool includeSurplus = false) {
      const double now = rt::dateNow();
      json::array providerIds{"ubiquity", "codex"};
      if (includeSurplus) providerIds.emplace_back("surplus");
      co_await put(selection::PROVIDER_SELECTION_KV_KEY,
                   json::object{{"provider_ids", std::move(providerIds)}, {"updated_at_ms", now}});
      co_await put(uos::codex::auth::CODEX_AUTH_POOL_KV_KEY,
                   json::object{{"accounts", json::array{json::object{{"access_token", "access-orchestrator-whitelist"},
                                                                   {"refresh_token", "refresh-orchestrator-whitelist"},
                                                                   {"account_id", "orchestrator-whitelist-account"},
                                                                   {"updated_at_ms", now}}}},
                                {"updated_at_ms", now}});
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
      selection::resetProviderSelectionCacheForTest();
      uos::codex::auth::resetCodexAuthCacheForTest();
      uos::runtime_config::resetRuntimeConfigCacheForTest();
      availability::resetCodexAccountModelsCacheForTest();
    }

    rt::Task<void> seed(const std::vector<std::string>& catalogModels, const std::optional<std::vector<std::string>>& allowed) {
      json::array models;
      for (const auto& slug : catalogModels) models.push_back(modelRecord(slug));
      co_await seedModels(models, catalogModels, allowed);
    }

    rt::Task<void> seedApiKey(bool paidFallbackEnabled = false, const std::vector<std::string>& paidModels = {}) {
      const double now = rt::dateNow();
      const auto hash = co_await uos::utils::sha256Base64Url(apiToken);
      json::object common{{"id", std::string(API_KEY_ID)}, {"expires_at_ms", -1}, {"revoked_at_ms", nullptr},
                          {"usage_limit_requests", -1}, {"usage_requests", 0}, {"usage_reset_at_ms", now + 3'600'000},
                          {"window_ms", 3'600'000}, {"usage_quota_version", 3},
                          {"paid_fallback_enabled", paidFallbackEnabled},
                          {"paid_fallback_limit_microcredits", paidFallbackEnabled ? -1.0 : 0.0},
                          {"paid_fallback_spent_microcredits", 0.0}, {"paid_fallback_reserved_microcredits", 0.0},
                          {"paid_fallback_reservation_request_id", nullptr}};
      json::object key = common;
      key["name"] = "Orchestrator whitelist key";
      key["prefix"] = apiToken.substr(0, 10);
      key["hash"] = hash;
      key["created_at_ms"] = now;
      json::array modelIds;
      for (const auto& model : paidModels) modelIds.emplace_back(model);
      key["paid_fallback_model_ids"] = std::move(modelIds);
      key["paid_fallback_quota_per_credit"] = 500'000.0;
      json::object exposure;
      for (const auto& model : paidModels) exposure[model] = rt::makeNumber(250'000.0);
      key["paid_fallback_max_exposure_microcredits"] = std::move(exposure);
      key["paid_fallback_pricing_checked_at_ms"] = now;
      co_await put(rt::KvKey{"ubq_ai", "api_keys", "id", std::string(API_KEY_ID)}, key);
      co_await put(rt::KvKey{"ubq_ai", "api_keys", "hash", hash}, common);
      uos::api_key_policy::resetApiKeyPolicyCacheForTest();
    }

    rt::Task<void> seedClaude(const std::vector<std::string>& models, const std::optional<std::vector<std::string>>& allowed,
                              bool includeSurplus = false) {
      const double now = rt::dateNow();
      json::array providerIds{"ubiquity", "claude_code"};
      if (includeSurplus) providerIds.emplace_back("surplus");
      co_await put(selection::PROVIDER_SELECTION_KV_KEY,
                   json::object{{"provider_ids", std::move(providerIds)}, {"updated_at_ms", now}});
      const std::string accountId = "11111111-1111-4111-8111-111111111111";
      co_await put(uos::provider::claude_code_accounts::CLAUDE_CODE_ACCOUNTS_KEY,
                   json::object{{"v", 1},
                                {"accounts", json::array{json::object{
                                  {"account_id", accountId},
                                  {"account_cohort_id", "22222222-2222-4222-8222-222222222222"},
                                  {"credential_fingerprint", std::string(64, 'b')},
                                  {"evidence_generation", "33333333-3333-4333-8333-333333333333"},
                                  {"credential", json::object{{"kind", "oauth"}, {"secret", "claude-orchestrator-token"},
                                                              {"hint", "test"}, {"label", "test"}, {"source", "kv"},
                                                              {"updated_at_ms", now}}},
                                  {"workspace", json::object{{"id", "wrkspc_orchestrator"}, {"name", nullptr}, {"source", "kv"},
                                                              {"discovered_at_ms", now}, {"verified_at_ms", now}, {"last_error", nullptr}}},
                                }}},
                                {"active_account_id", accountId},
                                {"active_reason", "test"},
                                {"updated_at_ms", now},
                                {"active_generation", 1}});
      claudeCatalog = models;
      co_await setWhitelist(allowed);
      uos::provider::claude_code_models::resetClaudeCodeModelsCacheForTest();
      uos::provider::claude_code_credentials::resetClaudeCodeCredentialCacheForTest();
      selection::resetProviderSelectionCacheForTest();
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
        if (path == "/anthropic/models") {
          json::array rows;
          for (const auto& id : claudeCatalog) {
            rows.push_back(json::object{
              {"id", id}, {"display_name", id}, {"created_at", "2026-01-01T00:00:00Z"},
              {"max_input_tokens", 1'000'000}, {"max_tokens", 8'192},
              {"capabilities", json::object{
                {"effort", json::object{{"supported", true},
                  {"low", json::object{{"supported", true}}},
                  {"medium", json::object{{"supported", true}}},
                  {"high", json::object{{"supported", true}}},
                  {"xhigh", json::object{{"supported", true}}},
                  {"max", json::object{{"supported", true}}}}},
                {"thinking", json::object{{"types", json::object{{"adaptive", json::object{{"supported", true}}}}}}}}}
            });
          }
          co_return rt::Response::json(json::object{{"data", std::move(rows)}, {"has_more", false}});
        }
        if (path == "/anthropic/messages") {
          auto reading = request.json();
          const auto body = co_await std::move(reading);
          const std::string model = std::string(rt::getString(body, "model").value_or(""));
          claudeDispatch.push_back(model);
          if (failClaude) {
            rt::Headers headers{{"content-type", "application/json"}, {"retry-after", "120"}};
            if (durableClaudeLimit) {
              const auto reset = static_cast<long long>(rt::dateNow() / 1000.0) + 120;
              headers.set("anthropic-ratelimit-unified-5h-status", "limited");
              headers.set("anthropic-ratelimit-unified-5h-utilization", "1");
              headers.set("anthropic-ratelimit-unified-5h-reset", std::to_string(reset));
            }
            co_return rt::Response(R"({"error":{"message":"Claude fixture quota limited","type":"rate_limit_error"}})",
                                   {.status = 429, .headers = std::move(headers)});
          }
          const std::string text = "CLAUDE_SERVED_" + model;
          std::string output;
          output += "event: message_start\ndata: {\"type\":\"message_start\",\"message\":{\"id\":\"msg_test\",\"type\":\"message\",\"role\":\"assistant\",\"model\":\"" + model + "\",\"content\":[],\"usage\":{\"input_tokens\":5,\"output_tokens\":0}}}\n\n";
          output += "event: content_block_start\ndata: {\"type\":\"content_block_start\",\"index\":0,\"content_block\":{\"type\":\"text\",\"text\":\"\"}}\n\n";
          output += "event: content_block_delta\ndata: {\"type\":\"content_block_delta\",\"index\":0,\"delta\":{\"type\":\"text_delta\",\"text\":\"" + text + "\"}}\n\n";
          output += "event: content_block_stop\ndata: {\"type\":\"content_block_stop\",\"index\":0}\n\n";
          output += "event: message_delta\ndata: {\"type\":\"message_delta\",\"delta\":{\"stop_reason\":\"end_turn\"},\"usage\":{\"output_tokens\":2}}\n\n";
          output += "event: message_stop\ndata: {\"type\":\"message_stop\"}\n\n";
          co_return rt::Response(output, {.headers = rt::Headers{{"content-type", "text/event-stream"}}});
        }
        if (path != "/codex/responses") co_return rt::Response("not found", {.status = 404});
        auto reading = request.json();
        const auto body = co_await std::move(reading);
        const std::string model = std::string(rt::getString(body, "model").value_or(""));
        if (!expectedInput.empty() && rt::jsonStringify(body).find(expectedInput) == std::string::npos)
          co_return rt::Response("missing long input", {.status = 400});
        upstreamModels.push_back(model);
        if (model == CURRENT_ASTRA && failAstra) co_return rateLimited();
        if (std::find(failModels.begin(), failModels.end(), model) != failModels.end()) co_return rateLimited();
        co_return servedSse(model);
      });
      const auto providerAddress = co_await provider->ready.wait();
      const std::string providerOrigin = "http://127.0.0.1:" + rt::numberToString(providerAddress.port);
      fetch = std::make_unique<rt::GlobalFetchOverride>(rt::Fetch([this, providerOrigin](rt::RequestInfo input, rt::RequestInit init) -> rt::Task<rt::Response> {
        std::string url;
        if (const auto* text = std::get_if<std::string>(&input)) url = *text;
        else if (const auto* value = std::get_if<rt::URL>(&input)) url = value->href();
        else url = std::get<rt::Request>(input).url();
        if (rt::startsWith(url, orchestrator::RANKING_API)) {
          url = providerOrigin + "/artificial-analysis" + rt::URL(url).search();
        } else if (rt::startsWith(url, "https://api.anthropic.com/v1/models")) {
          url = providerOrigin + "/anthropic/models" + rt::URL(url).search();
        } else if (url == "https://api.anthropic.com/v1/messages") {
          url = providerOrigin + "/anthropic/messages";
        } else if (rt::startsWith(url, "https://api.anthropic.com/")) {
          co_return rt::Response("not found", {.status = 404});
        } else if (rt::startsWith(url, "https://api.surplusintelligence.ai") || rt::startsWith(url, "https://api.openlux.ai")) {
          paidRoutes.push_back(url);
          if (url.find("/models") != std::string::npos) co_return rt::Response::json(json::object{{"data", json::array{}}});
          co_return rt::Response::json(json::object{{"error", json::object{{"message", "paid route must not be selected"}}}}, rt::ResponseInit{.status = 500});
        } else if (rt::startsWith(url, uos::config::config.codexBaseUrl + "/models")) {
          if (upstreamCatalog) co_return rt::Response::json(json::object{{"models", *upstreamCatalog}});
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

    rt::Task<GatewayReply> callModel(std::string promptKey, std::string model, std::optional<std::string> bearer = std::nullopt) {
      const json::object payload{{"model", std::move(model)}, {"input", expectedInput.empty() ? std::string(PROMPT_SENTINEL) : expectedInput}, {"stream", true},
                                 {"prompt_cache_key", std::move(promptKey)}, {"reasoning", json::object{{"effort", "high"}}}};
      const std::string auth = bearer ? *bearer : token;
      rt::RequestInit init;
      init.method = "POST";
      init.headers = rt::Headers{{"authorization", "Bearer " + auth}, {"content-type", "application/json"}};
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

    rt::Task<GatewayReply> callChatModel(std::string promptKey, std::string model, std::optional<std::string> bearer = std::nullopt) {
      const json::object payload{{"model", std::move(model)},
                                 {"messages", json::array{json::object{{"role", "user"}, {"content", expectedInput.empty() ? std::string(PROMPT_SENTINEL) : expectedInput}}}},
                                 {"stream", false}, {"prompt_cache_key", std::move(promptKey)}, {"reasoning_effort", "high"}};
      const std::string auth = bearer ? *bearer : token;
      rt::RequestInit init;
      init.method = "POST";
      init.headers = rt::Headers{{"authorization", "Bearer " + auth}, {"content-type", "application/json"}};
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

    rt::Task<GatewayReply> callModelsList(std::optional<std::string> bearer = std::nullopt) {
      const std::string auth = bearer ? *bearer : token;
      rt::RequestInit init;
      init.method = "GET";
      init.headers = rt::Headers{{"authorization", "Bearer " + auth}};
      auto fetching = rt::fetch(gatewayOrigin + "/v1/models", std::move(init));
      auto response = co_await std::move(fetching);
      const int status = response.status();
      const std::string upstream = response.headers().get("x-uos-upstream").value_or("");
      auto reading = response.text();
      const auto text = co_await std::move(reading);
      co_return GatewayReply{status, "", "", upstream, text};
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

ASYNC_TEST("orchestrator context: score order, large request fallback and affinity across Responses and Chat") {
  co_await runInFixture([](Fixture& fixture) -> rt::Task<void> {
    json::array models{modelRecord(CURRENT_ASTRA, 872'000), modelRecord(LUNA)};
    models[0].as_object()["context_window"] = 272'000;
    co_await fixture.seedModels(models, {std::string(CURRENT_ASTRA), std::string(LUNA)},
                                std::vector<std::string>{"ubiquity/orchestrator", std::string(LUNA)});
    co_await fixture.put(rt::KvKey{"uos_ai", "orchestrator_ranking", "v1"},
                         json::object{{"generated_at_ms", rt::dateNow()},
                                      {"rows", json::array{
                                        json::object{{"slug", "gpt-6-3-astra"}, {"score", 61.0}},
                                        json::object{{"slug", "gpt-6-luna"}, {"score", 59.0}}}}});
    orchestrator::resetRankingForTest();
    co_await fixture.start();

    const auto small = co_await fixture.call("context-pinned");
    ASSERT_EQ(small.status, 200);
    EXPECT_EQ(small.served, std::string(CURRENT_ASTRA));
    EXPECT_EQ(small.attempts, std::string(CURRENT_ASTRA) + ":served");

    for (int i = 0; i < 900'000; ++i) fixture.expectedInput += " x";
    const auto large = co_await fixture.call("context-pinned");
    EXPECT_EQ(large.status, 200);
    EXPECT_EQ(large.served, std::string(LUNA));
    EXPECT_EQ(large.attempts, std::string(LUNA) + ":served");
    const auto largeChat = co_await fixture.callChat("context-unpinned");
    EXPECT_EQ(largeChat.status, 200);
    EXPECT(largeChat.body.find("WHITELIST_SERVED_" + std::string(LUNA)) != std::string::npos);
    EXPECT_EQ(orchestrator::conversationPin("context-pinned", rt::dateNow()), std::optional<std::string>(std::string(CURRENT_ASTRA)));
    EXPECT(!orchestrator::conversationPin("context-unpinned", rt::dateNow()));

    fixture.expectedInput.clear();
    const auto smallChat = co_await fixture.callChat("context-pinned");
    EXPECT_EQ(smallChat.status, 200);
    EXPECT(smallChat.body.find("WHITELIST_SERVED_" + std::string(CURRENT_ASTRA)) != std::string::npos);
    EXPECT_EQ(fixture.upstreamModels, (std::vector<std::string>{std::string(CURRENT_ASTRA), std::string(LUNA),
                                                               std::string(LUNA), std::string(CURRENT_ASTRA)}));
  });
}

ASYNC_TEST("orchestrator whitelist: removed candidates fail closed without an upstream request") {
  co_await runInFixture([](Fixture& fixture) -> rt::Task<void> {
    json::array models{modelRecord("gpt-6.3-astra-preview"), modelRecord("claude-opus-5-10-beta")};
    co_await fixture.seedModels(models, {"gpt-6.3-astra-preview", "claude-opus-5-10-beta"},
                                std::vector<std::string>{std::string(LEGACY_ASTRA), "gemini-4-neon"});
    co_await fixture.start();
    const auto reply = co_await fixture.call("whitelist-removed-candidates");
    EXPECT_EQ(reply.status, 503);
    EXPECT(reply.body.find("No orchestrator subscription candidate") != std::string::npos);
    EXPECT(fixture.rankingPaths.empty());
    EXPECT(fixture.upstreamPaths.empty());
    EXPECT(fixture.upstreamModels.empty());
    co_await rt::sleep(1);
  });
}

ASYNC_TEST("orchestrator whitelist: exact whitelist selects an approved older family version before numeric newest") {
  co_await runInFixture([](Fixture& fixture) -> rt::Task<void> {
    co_await fixture.seed({"gpt-6.10-astra", "gpt-6.11-astra"},
                          std::vector<std::string>{"gpt-6.10-astra", "gemini-4-neon"});
    co_await fixture.start();
    const auto reply = co_await fixture.call("whitelist-older-approved");
    EXPECT_EQ(reply.status, 200);
    EXPECT_EQ(reply.served, std::string("gpt-6.11-astra"));
    EXPECT_EQ(reply.attempts, std::string("gpt-6.11-astra") + ":served");
    EXPECT_EQ(fixture.upstreamModels, (std::vector<std::string>{"gpt-6.11-astra"}));
    EXPECT(std::find(fixture.upstreamModels.begin(), fixture.upstreamModels.end(), std::string("gpt-6.10-astra")) == fixture.upstreamModels.end());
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

    co_await fixture.setWhitelist(std::nullopt);
    const auto absent = co_await fixture.callChat("whitelist-chat-conversation");
    EXPECT_EQ(absent.status, 200);
    EXPECT(absent.body.find("WHITELIST_SERVED_" + std::string(CURRENT_ASTRA)) != std::string::npos);
    EXPECT_EQ(fixture.upstreamModels.size(), std::size_t{2});

    co_await fixture.setWhitelist(std::vector<std::string>{});
    const auto empty = co_await fixture.callChat("whitelist-chat-conversation");
    EXPECT_EQ(empty.status, 200);
    EXPECT_EQ(fixture.upstreamModels.size(), std::size_t{3});

    co_await fixture.setWhitelist(std::vector<std::string>{"ubiquity/orchestrator"});
    const auto irrelevant = co_await fixture.callChat("whitelist-chat-conversation");
    EXPECT_EQ(irrelevant.status, 200);
    EXPECT_EQ(fixture.upstreamModels.size(), std::size_t{4});
    EXPECT(irrelevant.body.find("WHITELIST_SERVED_" + std::string(CURRENT_ASTRA)) != std::string::npos);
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

    co_await fixture.setWhitelist(std::vector<std::string>{std::string(SOL)});
    const auto narrowed = co_await fixture.call("whitelist-conversation");
    EXPECT_EQ(narrowed.status, 200);
    EXPECT_EQ(narrowed.served, std::string(CURRENT_ASTRA));
    EXPECT_EQ(fixture.upstreamModels, (std::vector<std::string>{std::string(CURRENT_ASTRA), std::string(CURRENT_ASTRA)}));

    co_await fixture.setWhitelist(std::nullopt);
    const auto absent = co_await fixture.call("whitelist-absent");
    EXPECT_EQ(absent.status, 200);
    EXPECT_EQ(absent.served, std::string(CURRENT_ASTRA));
    EXPECT_EQ(fixture.upstreamModels.size(), std::size_t{3});

    co_await fixture.setWhitelist(std::vector<std::string>{});
    const auto empty = co_await fixture.call("whitelist-empty");
    EXPECT_EQ(empty.status, 200);
    EXPECT_EQ(empty.served, std::string(CURRENT_ASTRA));
    EXPECT_EQ(fixture.upstreamModels.size(), std::size_t{4});

    co_await fixture.put(whitelist::CODEX_MODELS_WHITELIST_KV_KEY, json::object{{"model_ids", json::array{std::string(CURRENT_ASTRA)}}});
    const auto invalid = co_await fixture.call("whitelist-invalid");
    EXPECT_EQ(invalid.status, 200);
    EXPECT_EQ(invalid.served, std::string(CURRENT_ASTRA));
    EXPECT_EQ(fixture.upstreamModels.size(), std::size_t{5});

    co_await fixture.setWhitelist(std::vector<std::string>{"ubiquity/orchestrator"});
    const auto candidateLess = co_await fixture.call("whitelist-orchestrator-only");
    EXPECT_EQ(candidateLess.status, 200);
    EXPECT_EQ(candidateLess.served, std::string(CURRENT_ASTRA));
    EXPECT_EQ(fixture.upstreamModels.size(), std::size_t{6});

    co_await fixture.seed({std::string(LUNA)}, std::vector<std::string>{"ubiquity/orchestrator", std::string(LUNA)});
    const auto stale = co_await fixture.call("whitelist-conversation");
    EXPECT_EQ(stale.status, 200);
    EXPECT_EQ(stale.served, std::string(LUNA));
    EXPECT_EQ(fixture.upstreamModels.size(), std::size_t{7});
    EXPECT_EQ(fixture.upstreamModels.back(), std::string(LUNA));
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
    EXPECT(reply.body.find("WHITELIST_SERVED_" + std::string(SOL)) != std::string::npos);

    fixture.failAstra = false;
    co_await fixture.setWhitelist(std::vector<std::string>{std::string(LUNA)});
    const auto pinned = co_await fixture.call("whitelist-fallback");
    EXPECT_EQ(pinned.status, 200);
    EXPECT_EQ(pinned.served, std::string(SOL));
    EXPECT_EQ(fixture.upstreamModels, (std::vector<std::string>{std::string(CURRENT_ASTRA), std::string(SOL), std::string(SOL)}));

    co_await fixture.seed({std::string(CURRENT_ASTRA), std::string(LUNA)},
                          std::vector<std::string>{std::string(CURRENT_ASTRA), std::string(LUNA)});
    const auto stale = co_await fixture.call("whitelist-fallback");
    EXPECT_EQ(stale.status, 200);
    EXPECT_EQ(stale.served, std::string(LUNA));
    EXPECT_EQ(fixture.upstreamModels.size(), std::size_t{4});
    EXPECT_EQ(fixture.upstreamModels.back(), std::string(LUNA));
    EXPECT_EQ(std::count(fixture.upstreamModels.begin(), fixture.upstreamModels.end(), std::string(SOL)), 2);
    co_await rt::sleep(1);
  });
}

ASYNC_TEST("orchestrator whitelist: unavailable 6.3 serves the selected eligible fallback") {
  co_await runInFixture([](Fixture& fixture) -> rt::Task<void> {
    json::array models{modelRecord(CURRENT_ASTRA), modelRecord(SOL), modelRecord(LUNA)};
    co_await fixture.seedModels(models, {std::string(SOL), std::string(LUNA)},
                                std::vector<std::string>{"ubiquity/orchestrator", std::string(LUNA)});
    const double now = rt::dateNow();
    co_await fixture.put(availability::CODEX_ACCOUNT_MODELS_KV_KEY,
                         json::object{{"accounts", json::object{{"orchestrator-whitelist-account",
                              json::object{{"client_version", "0.177.4"},
                                           {"slugs", json::array{std::string(SOL), std::string(LUNA)}},
                                           {"updated_at_ms", now}}}}},
                                      {"unsupported", json::object{{"orchestrator-whitelist-account",
                                           json::object{{std::string(CURRENT_ASTRA), now}}}}}});
    availability::resetCodexAccountModelsCacheForTest();
    co_await fixture.put(rt::KvKey{"uos_ai", "orchestrator_ranking", "v1"},
                         json::object{{"generated_at_ms", now},
                                      {"rows", json::array{
                                        json::object{{"slug", "gpt-6-3-astra"}, {"score", 999.0}},
                                        json::object{{"slug", "gpt-6-2-sol"}, {"score", 10.0}},
                                        json::object{{"slug", "gpt-6-luna"}, {"score", 100.0}}}}});
    orchestrator::resetRankingForTest();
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
    json::array models{modelRecord(CURRENT_ASTRA), modelRecord(LEGACY_ASTRA), modelRecord(SOL)};
    co_await fixture.seedModels(models, {std::string(LEGACY_ASTRA), std::string(SOL)},
                                std::vector<std::string>{std::string(CURRENT_ASTRA), std::string(SOL)});
    const double now = rt::dateNow();
    co_await fixture.put(availability::CODEX_ACCOUNT_MODELS_KV_KEY,
                         json::object{{"accounts", json::object{{"orchestrator-whitelist-account",
                              json::object{{"client_version", "0.177.4"},
                                           {"slugs", json::array{std::string(LEGACY_ASTRA), std::string(SOL)}},
                                           {"updated_at_ms", now}}}}},
                                      {"unsupported", json::object{{"orchestrator-whitelist-account",
                                           json::object{{std::string(CURRENT_ASTRA), now}}}}}});
    availability::resetCodexAccountModelsCacheForTest();
    co_await fixture.start();
    const auto orchestratorReply = co_await fixture.call("whitelist-unsupported-astra");
    EXPECT_EQ(orchestratorReply.status, 200);
    EXPECT_EQ(orchestratorReply.served, std::string(SOL));
    EXPECT_EQ(fixture.upstreamModels, (std::vector<std::string>{std::string(SOL)}));

    const auto direct = co_await fixture.callModel("whitelist-direct-62", std::string(LEGACY_ASTRA));
    EXPECT_EQ(direct.status, 200);
    EXPECT_EQ(fixture.upstreamModels, (std::vector<std::string>{std::string(SOL), std::string(LEGACY_ASTRA)}));
    EXPECT(direct.body.find("WHITELIST_SERVED_" + std::string(LEGACY_ASTRA)) != std::string::npos);
    co_await rt::sleep(1);
  });
}

ASYNC_TEST("orchestrator whitelist: a sub-million ranked pool returns context_length_exceeded when none fit") {
  co_await runInFixture([](Fixture& fixture) -> rt::Task<void> {
    json::array models{modelRecord(CURRENT_ASTRA, 900'000), modelRecord(SOL, 900'000)};
    co_await fixture.seedModels(models, {std::string(CURRENT_ASTRA), std::string(SOL)},
                                std::vector<std::string>{"ubiquity/orchestrator"});
    co_await fixture.put(rt::KvKey{"uos_ai", "orchestrator_ranking", "v1"},
                         json::object{{"generated_at_ms", rt::dateNow() - orchestrator::RANKING_TTL_MS - 60'000},
                                      {"rows", json::array{json::object{{"slug", "gpt-6-3-astra"}, {"score", 100.0}}}}});
    rt::env::ScopedOverride aa_key({{"UOS_GATEWAY_ARTIFICIAL_ANALYSIS_API_KEY", "fixture-aa-key"}});
    orchestrator::resetRankingForTest();
    co_await fixture.start();
    for (int i = 0; i < 910'000; ++i) fixture.expectedInput += " x";
    const auto reply = co_await fixture.call("context-none-fit");
    const auto chat = co_await fixture.callChat("context-none-fit-chat");
    for (const auto* failure : {&reply, &chat}) {
      EXPECT_EQ(failure->status, 400);
      const auto body = rt::jsonParse(failure->body);
      ASSERT(rt::getObject(body, "error"));
      EXPECT_EQ(rt::getString(*rt::getObject(body, "error"), "code"), orchestrator::CONTEXT_LENGTH_EXCEEDED);
    }
    EXPECT(!fixture.rankingPaths.empty());
    EXPECT_EQ(fixture.upstreamPaths, (std::vector<std::string>{"/artificial-analysis"}));
    EXPECT(fixture.upstreamModels.empty());
    co_await rt::sleep(1);
  });
}

ASYNC_TEST("orchestrator whitelist: exact-version HTTP catalog publishes the live pool maximum before inference") {
  uos::tests::helpers::responses_conformance_client::stageGatewayAssets();
  co_await runInFixture([](Fixture& fixture) -> rt::Task<void> {
    fixture.upstreamCatalog = json::array{modelRecord(CURRENT_ASTRA, 920'000), modelRecord(SOL, 872'000)};
    co_await fixture.seedModels(*fixture.upstreamCatalog, {std::string(CURRENT_ASTRA), std::string(SOL)},
                                std::vector<std::string>{"ubiquity/orchestrator", std::string(CURRENT_ASTRA)});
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
    EXPECT_EQ(rt::getNumber(*found, "context_window"), std::optional<double>(920'000));
    EXPECT_EQ(rt::getNumber(*found, "max_context_window"), std::optional<double>(920'000));
    EXPECT_EQ(rt::getNumber(*found, "auto_compact_token_limit"), std::optional<double>(828'000));
    EXPECT_EQ(rt::getNumber(*found, "effective_context_window_percent"), std::optional<double>(95));
    EXPECT(fixture.upstreamModels.empty());
    for (int i = 0; i < 900'000; ++i) fixture.expectedInput += " hello";
    const auto reply = co_await fixture.call("long-orchestrator-request");
    EXPECT_EQ(reply.status, 200);
    EXPECT_EQ(fixture.upstreamModels, (std::vector<std::string>{std::string(CURRENT_ASTRA)}));
  });
}

ASYNC_TEST("orchestrator whitelist: loopback family-latest pins, upgrades, hidden exclusion and exact approval") {
  co_await runInFixture([](Fixture& fixture) -> rt::Task<void> {
    json::array initialModels{modelRecord("gpt-6.9-astra", 900'000), modelRecord("gpt-6.10-astra", 1'000'000),
                              modelRecord("gpt-6.10-sol", 1'050'000)};
    json::object hidden = modelRecord("gpt-6.11-astra", 123);
    hidden["visibility"] = "hide";
    hidden["supported_in_api"] = true;
    initialModels.push_back(hidden);
    co_await fixture.seedModels(initialModels, {"gpt-6.9-astra", "gpt-6.10-astra", "gpt-6.10-sol", "gpt-6.11-astra"},
                                std::vector<std::string>{"ubiquity/astra-latest", "ubiquity/sol-latest", "gpt-6.9-astra", "gpt-6.10-astra",
                                                         "gpt-6.10-sol", "gpt-6.11-astra"});
    co_await fixture.start();
    const auto list = co_await fixture.callModelsList();
    EXPECT_EQ(list.status, 200);
    const auto listPayload = rt::jsonParse(list.body);
    const auto* rows = rt::getArray(listPayload, "data");
    ASSERT(rows);
    const auto has = [&](std::string_view id) {
      return std::any_of(rows->begin(), rows->end(), [&](const auto& row) { return rt::getString(row, "id") == id; });
    };
    EXPECT(has("ubiquity/astra-latest"));
    EXPECT(has("ubiquity/sol-latest"));
    EXPECT(has("gpt-6.11-astra"));

    // The hidden newer model is excluded from alias resolution, while a direct
    // exact request for it keeps working.
    const auto astra = co_await fixture.callModel("codex-astra-pin", "ubiquity/astra-latest");
    EXPECT_EQ(astra.status, 200);
    EXPECT_EQ(fixture.upstreamModels.back(), std::string("gpt-6.10-astra"));
    EXPECT(astra.body.find("WHITELIST_SERVED_gpt-6.10-astra") != std::string::npos);
    const auto hiddenDirect = co_await fixture.callModel("codex-hidden-direct", "gpt-6.11-astra");
    EXPECT_EQ(hiddenDirect.status, 200);
    EXPECT_EQ(fixture.upstreamModels.back(), std::string("gpt-6.11-astra"));

    // The same conversation key keeps independent pins for each alias.
    const auto solShared = co_await fixture.callChatModel("codex-shared", "ubiquity/sol-latest");
    EXPECT_EQ(solShared.status, 200);
    EXPECT_EQ(fixture.upstreamModels.back(), std::string("gpt-6.10-sol"));
    const auto astraShared = co_await fixture.callModel("codex-shared", "ubiquity/astra-latest");
    EXPECT_EQ(astraShared.status, 200);
    EXPECT_EQ(fixture.upstreamModels.back(), std::string("gpt-6.10-astra"));

    // Both versions are now listed and approved. Existing conversations keep
    // their eligible old exact pins; fresh conversations move to the new ones.
    co_await fixture.seed({"gpt-6.10-astra", "gpt-6.11-astra", "gpt-6.10-sol", "gpt-6.11-sol", "gpt-6-luna"},
                          std::vector<std::string>{"ubiquity/astra-latest", "ubiquity/sol-latest", "gpt-6.10-astra", "gpt-6.11-astra",
                                                   "gpt-6.10-sol", "gpt-6.11-sol"});
    const auto pinnedAstra = co_await fixture.callModel("codex-astra-pin", "ubiquity/astra-latest");
    EXPECT_EQ(pinnedAstra.status, 200);
    EXPECT_EQ(fixture.upstreamModels.back(), std::string("gpt-6.10-astra"));
    const auto pinnedSharedAstra = co_await fixture.callModel("codex-shared", "ubiquity/astra-latest");
    EXPECT_EQ(pinnedSharedAstra.status, 200);
    EXPECT_EQ(fixture.upstreamModels.back(), std::string("gpt-6.10-astra"));
    const auto pinnedSharedSol = co_await fixture.callChatModel("codex-shared", "ubiquity/sol-latest");
    EXPECT_EQ(pinnedSharedSol.status, 200);
    EXPECT_EQ(fixture.upstreamModels.back(), std::string("gpt-6.10-sol"));
    const auto freshAstra = co_await fixture.callModel("codex-fresh-astra", "ubiquity/astra-latest");
    EXPECT_EQ(freshAstra.status, 200);
    EXPECT_EQ(fixture.upstreamModels.back(), std::string("gpt-6.11-astra"));
    const auto freshSol = co_await fixture.callChatModel("codex-fresh-sol", "ubiquity/sol-latest");
    EXPECT_EQ(freshSol.status, 200);
    EXPECT_EQ(fixture.upstreamModels.back(), std::string("gpt-6.11-sol"));

    co_await fixture.setWhitelist(std::vector<std::string>{"ubiquity/astra-latest", "gpt-6.10-astra"});
    const auto newerResolved = co_await fixture.callModel("codex-newer-resolved", "ubiquity/astra-latest");
    EXPECT_EQ(newerResolved.status, 200);
    EXPECT_EQ(fixture.upstreamModels.back(), std::string("gpt-6.11-astra"));

    co_await fixture.setWhitelist(std::vector<std::string>{"ubiquity/astra-latest", "gpt-6.11-astra"});
    const auto stalePin = co_await fixture.callModel("codex-astra-pin", "ubiquity/astra-latest");
    EXPECT_EQ(stalePin.status, 200);
    EXPECT_EQ(fixture.upstreamModels.back(), std::string("gpt-6.10-astra"));

    co_await fixture.setWhitelist(std::vector<std::string>{"ubiquity/astra-latest", "gpt-6.9-astra"});
    const auto newestWithoutConcrete = co_await fixture.callModel("codex-no-approved-target", "ubiquity/astra-latest");
    EXPECT_EQ(newestWithoutConcrete.status, 200);
    EXPECT_EQ(fixture.upstreamModels.back(), std::string("gpt-6.11-astra"));
    co_await rt::sleep(1);
  });
}

ASYNC_TEST("orchestrator whitelist: loopback family-latest records pins only after a successful dispatch") {
  co_await runInFixture([](Fixture& fixture) -> rt::Task<void> {
    co_await fixture.seed({"gpt-6.10-astra"},
                          std::vector<std::string>{"ubiquity/astra-latest", "gpt-6.10-astra"});
    co_await fixture.start();
    fixture.failModels = {"gpt-6.10-astra"};
    const auto failed = co_await fixture.callModel("codex-no-pin", "ubiquity/astra-latest");
    EXPECT_EQ(failed.status, 429);
    EXPECT_EQ(fixture.upstreamModels.back(), std::string("gpt-6.10-astra"));
    EXPECT_EQ(orchestrator::pinCountForTest(), std::size_t{0});
    fixture.failModels.clear();
    co_await fixture.seed({"gpt-6.10-astra", "gpt-6.11-astra"},
                          std::vector<std::string>{"ubiquity/astra-latest", "gpt-6.10-astra", "gpt-6.11-astra"});
    const auto succeeded = co_await fixture.callModel("codex-no-pin", "ubiquity/astra-latest");
    EXPECT_EQ(succeeded.status, 200);
    EXPECT_EQ(fixture.upstreamModels.back(), std::string("gpt-6.11-astra"));
    EXPECT_EQ(orchestrator::pinCountForTest(), std::size_t{1});

    // Chat aliases share the same success-only pin rule.
    orchestrator::resetPinsForTest();
    fixture.failModels = {"gpt-6.10-sol"};
    co_await fixture.seed({"gpt-6.10-sol"},
                          std::vector<std::string>{"ubiquity/sol-latest", "gpt-6.10-sol"});
    const auto chatFailed = co_await fixture.callChatModel("codex-chat-no-pin", "ubiquity/sol-latest");
    EXPECT_EQ(chatFailed.status, 429);
    EXPECT_EQ(orchestrator::pinCountForTest(), std::size_t{0});
    fixture.failModels.clear();
    co_await fixture.seed({"gpt-6.10-sol", "gpt-6.11-sol"},
                          std::vector<std::string>{"ubiquity/sol-latest", "gpt-6.10-sol", "gpt-6.11-sol"});
    const auto chatSucceeded = co_await fixture.callChatModel("codex-chat-no-pin", "ubiquity/sol-latest");
    EXPECT_EQ(chatSucceeded.status, 200);
    EXPECT_EQ(fixture.upstreamModels.back(), std::string("gpt-6.11-sol"));
    EXPECT_EQ(orchestrator::pinCountForTest(), std::size_t{1});
    co_await rt::sleep(1);
  });
}

ASYNC_TEST("orchestrator whitelist: loopback Claude Opus and Fable family-latest aliases dispatch and pin exact versions") {
  co_await runInFixture([](Fixture& fixture) -> rt::Task<void> {
    co_await fixture.seedApiKey();
    co_await fixture.seedClaude({std::string(CLAUDE_OPUS_OLD), std::string(CLAUDE_FABLE_OLD)},
                                std::vector<std::string>{"ubiquity/opus-latest", "ubiquity/fable-latest",
                                                         std::string(CLAUDE_OPUS_OLD), std::string(CLAUDE_FABLE_OLD)});
    co_await fixture.start();
    const auto list = co_await fixture.callModelsList(fixture.apiToken);
    EXPECT_EQ(list.status, 200);
    const auto listPayload = rt::jsonParse(list.body);
    const auto* rows = rt::getArray(listPayload, "data");
    ASSERT(rows);
    const auto has = [&](std::string_view id) {
      return std::any_of(rows->begin(), rows->end(), [&](const auto& row) { return rt::getString(row, "id") == id; });
    };
    EXPECT(has("ubiquity/opus-latest"));
    EXPECT(has("ubiquity/fable-latest"));
    EXPECT(has(CLAUDE_OPUS_OLD));
    EXPECT(has(CLAUDE_FABLE_OLD));

    const auto opus = co_await fixture.callModel("claude-opus-pin", "ubiquity/opus-latest", fixture.apiToken);
    EXPECT_EQ(opus.status, 200);
    EXPECT_EQ(opus.upstream, std::string("claude_code"));
    EXPECT_EQ(fixture.claudeDispatch.back(), std::string(CLAUDE_OPUS_OLD));
    EXPECT(opus.body.find("CLAUDE_SERVED_claude-opus-5-10") != std::string::npos);

    const auto fable = co_await fixture.callChatModel("claude-fable-pin", "ubiquity/fable-latest", fixture.apiToken);
    EXPECT_EQ(fable.status, 200);
    EXPECT_EQ(fable.upstream, std::string("claude_code"));
    EXPECT_EQ(fixture.claudeDispatch.back(), std::string(CLAUDE_FABLE_OLD));
    EXPECT(fable.body.find("CLAUDE_SERVED_claude-fable-5-2") != std::string::npos);

    fixture.claudeCatalog = {std::string(CLAUDE_OPUS_OLD), std::string(CLAUDE_OPUS_NEW),
                             std::string(CLAUDE_FABLE_OLD), std::string(CLAUDE_FABLE_NEW)};
    co_await fixture.setWhitelist(std::vector<std::string>{"ubiquity/opus-latest", "ubiquity/fable-latest",
                                                           std::string(CLAUDE_OPUS_OLD), std::string(CLAUDE_OPUS_NEW),
                                                           std::string(CLAUDE_FABLE_OLD), std::string(CLAUDE_FABLE_NEW)});
    uos::provider::claude_code_models::resetClaudeCodeModelsCacheForTest();

    const auto opusPinned = co_await fixture.callModel("claude-opus-pin", "ubiquity/opus-latest", fixture.apiToken);
    EXPECT_EQ(opusPinned.status, 200);
    EXPECT_EQ(fixture.claudeDispatch.back(), std::string(CLAUDE_OPUS_OLD));
    const auto fablePinned = co_await fixture.callChatModel("claude-fable-pin", "ubiquity/fable-latest", fixture.apiToken);
    EXPECT_EQ(fablePinned.status, 200);
    EXPECT_EQ(fixture.claudeDispatch.back(), std::string(CLAUDE_FABLE_OLD));
    const auto opusFresh = co_await fixture.callModel("claude-opus-fresh", "ubiquity/opus-latest", fixture.apiToken);
    EXPECT_EQ(opusFresh.status, 200);
    EXPECT_EQ(fixture.claudeDispatch.back(), std::string(CLAUDE_OPUS_NEW));
    const auto fableFresh = co_await fixture.callChatModel("claude-fable-fresh", "ubiquity/fable-latest", fixture.apiToken);
    EXPECT_EQ(fableFresh.status, 200);
    EXPECT_EQ(fixture.claudeDispatch.back(), std::string(CLAUDE_FABLE_NEW));

    co_await fixture.setWhitelist(std::vector<std::string>{"ubiquity/opus-latest", std::string(CLAUDE_OPUS_OLD)});
    const auto newerResolved = co_await fixture.callModel("claude-opus-newer-resolved", "ubiquity/opus-latest", fixture.apiToken);
    EXPECT_EQ(newerResolved.status, 200);
    EXPECT_EQ(fixture.claudeDispatch.back(), std::string(CLAUDE_OPUS_NEW));

    co_await fixture.setWhitelist(std::vector<std::string>{"ubiquity/opus-latest", std::string(CLAUDE_OPUS_NEW)});
    const auto pinned = co_await fixture.callModel("claude-opus-pin", "ubiquity/opus-latest", fixture.apiToken);
    EXPECT_EQ(pinned.status, 200);
    EXPECT_EQ(fixture.claudeDispatch.back(), std::string(CLAUDE_OPUS_OLD));

    co_await fixture.setWhitelist(std::vector<std::string>{"ubiquity/opus-latest", "claude-opus-5-9"});
    const auto newestWithoutConcrete = co_await fixture.callModel("claude-opus-no-concrete", "ubiquity/opus-latest", fixture.apiToken);
    EXPECT_EQ(newestWithoutConcrete.status, 200);
    EXPECT_EQ(fixture.claudeDispatch.back(), std::string(CLAUDE_OPUS_NEW));
    co_await rt::sleep(1);
  });
}

ASYNC_TEST("orchestrator whitelist: loopback family-latest failures never use paid fallback") {
  co_await runInFixture([](Fixture& fixture) -> rt::Task<void> {
    rt::env::ScopedOverride paidEnv{{{"SURPLUS_API_KEY", "loopback-surplus-test-key"}}};
    co_await fixture.seedApiKey(true, {"gpt-6.10-astra", std::string(CLAUDE_OPUS_OLD)});
    co_await fixture.seedModels({modelRecord("gpt-6.10-astra")}, {"gpt-6.10-astra"},
                                std::vector<std::string>{"ubiquity/astra-latest", "gpt-6.10-astra"}, true);
    fixture.failModels = {"gpt-6.10-astra"};
    co_await fixture.start();
    const auto codex = co_await fixture.callModel("codex-paid-disabled", "ubiquity/astra-latest", fixture.apiToken);
    EXPECT_EQ(codex.status, 429);
    EXPECT(fixture.paidRoutes.empty());
    co_await fixture.stop();

    fixture.failModels.clear();
    fixture.paidRoutes.clear();
    co_await fixture.seedClaude({std::string(CLAUDE_OPUS_OLD)},
                                std::vector<std::string>{"ubiquity/opus-latest", std::string(CLAUDE_OPUS_OLD)}, true);
    fixture.failClaude = true;
    fixture.durableClaudeLimit = true;
    co_await fixture.start();
    const auto claude = co_await fixture.callModel("claude-paid-disabled", "ubiquity/opus-latest", fixture.apiToken);
    EXPECT_EQ(claude.status, 429);
    EXPECT(claude.body.find("Claude fixture quota limited") != std::string::npos);
    EXPECT_EQ(fixture.claudeDispatch, (std::vector<std::string>{std::string(CLAUDE_OPUS_OLD)}));
    EXPECT(fixture.paidRoutes.empty());
    EXPECT_EQ(orchestrator::pinCountForTest(), std::size_t{0});
    co_await rt::sleep(1);
  });
}
