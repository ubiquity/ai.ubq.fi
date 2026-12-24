// Links the sources of tests/openrouter_serving_test.cpp.
#include "uos/catalog/index.hpp"
#include "uos/catalog/models.hpp"
#include "uos/catalog/store.hpp"
#include "uos/codex/account_routing.hpp"
#include "uos/codex/auth.hpp"
#include "uos/config.hpp"
#include "uos/handler/terminal_log.hpp"
#include "uos/kv.hpp"
#include "uos/models/catalog.hpp"
#include "uos/models/codex_models_availability.hpp"
#include "uos/models/codex_models_whitelist.hpp"
#include "uos/openai_telemetry.hpp"
#include "uos/paid_fallback/health.hpp"
#include "uos/provider/anthropic_replay.hpp"
#include "uos/provider/anthropic_responses.hpp"
#include "uos/provider/claude_code_access.hpp"
#include "uos/provider/claude_code_accounts.hpp"
#include "uos/provider/claude_code.hpp"
#include "uos/provider/claude_code_credentials.hpp"
#include "uos/provider/surplus_claude_request.hpp"
#include "uos/responses_request.hpp"
#include "uos/provider/claude_code_models.hpp"
#include "uos/provider/claude_code_quota.hpp"
#include "uos/provider/gemini.hpp"
#include "uos/provider/health.hpp"
#include "uos/provider/metered.hpp"
#include "uos/provider/selection.hpp"
#include "uos/provider/surplus.hpp"
#include "uos/responses_handler.hpp"
#include "uos/chat/envelope.hpp"
#include "uos/responses_stream.hpp"
#include "uos/runtime/http_early_sse.hpp"
#include "uos/runtime_config.hpp"
#include "uos/subscription/gemini.hpp"
#include "uos/synthetic/orchestrator.hpp"

#include "uos/rt/clock.hpp"
#include "uos/rt/console.hpp"
#include "uos/rt/crypto.hpp"
#include "uos/rt/env.hpp"
#include "uos/rt/fetch.hpp"
#include "uos/rt/kv.hpp"
#include "uos/rt/string.hpp"
#include "uos/rt/test_async.hpp"
#include "uos/rt/text_codec.hpp"

#include <algorithm>
#include <cstddef>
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
  namespace whitelist = uos::models::codex_models_whitelist;

  constexpr std::string_view ASTRA = "gpt-6.3-astra";
  constexpr std::string_view SOL = "gpt-6.2-sol";
  constexpr std::string_view CODEX_RESPONSES = "https://chatgpt.com/backend-api/codex/responses";
  constexpr std::string_view PROMPT_SENTINEL = "ORCHESTRATOR_PRIVATE_PROMPT_SENTINEL";

  std::string urlOf(rt::RequestInfo input) {
    if (const auto* text = std::get_if<std::string>(&input)) return *text;
    if (const auto* url = std::get_if<rt::URL>(&input)) return url->href();
    return std::get<rt::Request>(input).url();
  }

  struct ScopedDateNow {
    std::function<double()> previous;
    double now_ms;
    explicit ScopedDateNow(double value)
        : previous(rt::globalDateNow()), now_ms(value) {
      rt::globalDateNow() = [this] { return now_ms; };
    }
    ~ScopedDateNow() { rt::globalDateNow() = std::move(previous); }
    void advance(double delta_ms) { now_ms += delta_ms; }
  };

  rt::Response rateLimited() {
    return rt::Response(R"({"error":{"message":"rate limited","type":"rate_limit_exceeded"}})",
                        {.status = 429, .headers = rt::Headers{{"content-type", "application/json"}, {"retry-after", "60"}}});
  }

  rt::Response providerRequestError(int status, std::string message, std::string code) {
    return rt::Response::json(json::object{{"error", json::object{
      {"message", std::move(message)}, {"type", "invalid_request_error"}, {"code", std::move(code)}, {"param", "input"}}}},
      rt::ResponseInit{.status = status});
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

  rt::Response claudeServedSse(std::string_view model, std::string_view text) {
    const std::string value(model);
    const std::string output(text);
    std::string body;
    body += "event: message_start\ndata: {\"type\":\"message_start\",\"message\":{\"id\":\"msg_" + value +
            "\",\"type\":\"message\",\"role\":\"assistant\",\"model\":\"" + value +
            "\",\"content\":[],\"usage\":{\"input_tokens\":1,\"output_tokens\":0}}}\n\n";
    body += "event: content_block_start\ndata: {\"type\":\"content_block_start\",\"index\":0,\"content_block\":{\"type\":\"text\",\"text\":\"" +
            output + "\"}}\n\n";
    body += "event: content_block_stop\ndata: {\"type\":\"content_block_stop\",\"index\":0}\n\n";
    body += "event: message_delta\ndata: {\"type\":\"message_delta\",\"delta\":{\"stop_reason\":\"end_turn\"},\"usage\":{\"output_tokens\":1}}\n\n";
    body += "event: message_stop\ndata: {\"type\":\"message_stop\"}\n\n";
    return rt::Response(body, {.headers = rt::Headers{{"content-type", "text/event-stream"}}});
  }

  rt::Response claudeLimited(bool durable) {
    rt::Headers headers{{"retry-after", "120"}};
    if (durable) {
      const auto reset = static_cast<long long>(rt::dateNow() / 1000.0) + 120;
      headers.set("anthropic-ratelimit-unified-5h-status", "limited");
      headers.set("anthropic-ratelimit-unified-5h-utilization", "1");
      headers.set("anthropic-ratelimit-unified-5h-reset", std::to_string(reset));
    }
    return rt::Response::json(json::object{{"error", json::object{{"type", "rate_limit_error"}, {"message", "Claude fixture quota limited"}}}}, {.status = 429, .headers = std::move(headers)});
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
      orchestrator::resetRankingForTest();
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
      uos::provider::gemini::setGeminiSubscriptionAvailabilityForTest(false);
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
      json::array model_ids;
      for (const auto& id : *ids) model_ids.emplace_back(id);
      co_await put(whitelist::CODEX_MODELS_WHITELIST_KV_KEY,
                   json::object{{"model_ids", std::move(model_ids)}, {"updated_at_ms", rt::dateNow()}});
    }
    rt::Task<void> seed(const std::vector<std::string>& catalog_models, bool cooling = false, bool claude = false, bool gemini = false) {
      const double now = rt::dateNow();
      json::array provider_ids{"ubiquity", "codex", "surplus", "openlux"};
      if (claude) provider_ids.push_back("claude_code");
      if (gemini) provider_ids.push_back("gemini");
      co_await put(selection::PROVIDER_SELECTION_KV_KEY,
                   json::object{{"provider_ids", std::move(provider_ids)}, {"updated_at_ms", now}});
      co_await put(uos::codex::auth::CODEX_AUTH_POOL_KV_KEY,
                   json::object{{"accounts", json::array{json::object{{"access_token", "eyJhbGciOiJub25lIiwidHlwIjoiSldUIn0.eyJleHAiOjQxMDI0NDQ4MDB9.sig"},
                                                                   {"refresh_token", "refresh-orchestrator"},
                                                                   {"account_id", "orchestrator-account"},
                                                                   {"updated_at_ms", now}}}},
                                {"updated_at_ms", now}});
      json::array models;
      for (std::size_t index = 0; index < catalog_models.size(); ++index) {
        const auto& slug = catalog_models[index];
        models.push_back(json::object{{"slug", slug}, {"display_name", slug},
                                      {"created", 1'735'689'600.0 - static_cast<double>(index)},
                                      {"context_window", 1'000'000},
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
                       json::object{{"model", std::string(ASTRA)}, {"failure_class", "rate_limit"}, {"until_ms", until}},
                       json::object{{"model", "gpt-6.2-sol"}, {"failure_class", "rate_limit"}, {"until_ms", until}}}}});
      }
    }
  };

  /** Delegates to MemoryKv but rejects every orchestrator-pin KV operation. */
  class PinFailureKv final : public rt::Kv {
  public:
    explicit PinFailureKv(std::shared_ptr<rt::MemoryKv> backing) : backing(std::move(backing)) {}
    rt::Task<rt::KvEntryMaybe<>> get(rt::KvKey key, rt::KvGetOptions options = {}) override {
      if (isPinKey(key)) throw rt::JsError("orchestrator pin KV unavailable");
      return backing->get(std::move(key), options);
    }
    rt::Task<std::vector<rt::KvEntryMaybe<>>> getMany(std::vector<rt::KvKey> keys, rt::KvGetOptions options = {}) override {
      return backing->getMany(std::move(keys), options);
    }
    rt::Task<rt::KvCommitResult> set(rt::KvKey key, rt::KvValue value, rt::KvSetOptions options = {}) override {
      if (isPinKey(key)) throw rt::JsError("orchestrator pin KV unavailable");
      return backing->set(std::move(key), std::move(value), options);
    }
    rt::Task<void> delete_(rt::KvKey key) override { return backing->delete_(std::move(key)); }
    std::unique_ptr<rt::KvListIterator> list(rt::KvListSelector selector, rt::KvListOptions options = {}) override {
      return backing->list(std::move(selector), options);
    }
    std::unique_ptr<rt::AtomicOperation> atomic() override { return backing->atomic(); }
    void close() override { backing->close(); }

  private:
    std::shared_ptr<rt::MemoryKv> backing;
    static bool isPinKey(const rt::KvKey& key) {
      return key.size() >= 2 && key[0].isString() && key[0].string() == "uos_ai" && key[1].isString() && key[1].string() == "orchestrator_pins";
    }
  };

  /** Delegates to MemoryKv and can hold the next sharded pin-row read after it snapshots the value. */
  class PinGateKv final : public rt::Kv {
  public:
    explicit PinGateKv(std::shared_ptr<rt::MemoryKv> backing)
        : entered(rt::withResolvers<void>()), release(rt::withResolvers<void>()),
          completed(rt::withResolvers<void>()), backing(std::move(backing)) {}
    rt::Task<rt::KvEntryMaybe<>> get(rt::KvKey key, rt::KvGetOptions options = {}) override {
      if (isPinRowKey(key)) ++pinRowReads;
      const bool blocked = blockNextPinRow && isPinRowKey(key);
      if (blocked) blockNextPinRow = false;
      auto value = co_await backing->get(std::move(key), options);
      if (blocked) {
        entered.resolve();
        co_await release.promise.wait();
        completed.resolve();
      }
      co_return value;
    }
    rt::Task<std::vector<rt::KvEntryMaybe<>>> getMany(std::vector<rt::KvKey> keys, rt::KvGetOptions options = {}) override {
      return backing->getMany(std::move(keys), options);
    }
    rt::Task<rt::KvCommitResult> set(rt::KvKey key, rt::KvValue value, rt::KvSetOptions options = {}) override {
      return backing->set(std::move(key), std::move(value), options);
    }
    rt::Task<void> delete_(rt::KvKey key) override { return backing->delete_(std::move(key)); }
    std::unique_ptr<rt::KvListIterator> list(rt::KvListSelector selector, rt::KvListOptions options = {}) override {
      return backing->list(std::move(selector), options);
    }
    std::unique_ptr<rt::AtomicOperation> atomic() override {
      ++pinAtomicCalls;
      return backing->atomic();
    }
    void close() override { backing->close(); }

    bool blockNextPinRow = false;
    std::size_t pinRowReads = 0;
    std::size_t pinAtomicCalls = 0;
    rt::Resolvers<void> entered;
    rt::Resolvers<void> release;
    rt::Resolvers<void> completed;

  private:
    std::shared_ptr<rt::MemoryKv> backing;
    static bool isPinRowKey(const rt::KvKey& key) {
      return key.size() >= 6 && key[0].isString() && key[0].string() == "uos_ai" &&
             key[1].isString() && key[1].string() == "orchestrator_pins" &&
             key[2].isString() && key[2].string() == "v1" &&
             key[3].isString() && key[3].string() == "pins";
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
    std::function<rt::Response(const std::string&)> aa_handler;
    rt::Fetch fetch;

    explicit FakeUpstream(std::function<rt::Response(const std::string&, const json::object&)> handler_)
        : handler(std::move(handler_)), fetch(rt::Fetch([this](rt::RequestInfo input, rt::RequestInit init) -> rt::Response {
            const std::string url = urlOf(input);
            if (rt::startsWith(url, "https://artificialanalysis.ai/api/v2/language/models/free")) {
              if (!aa_handler) return rt::Response("unexpected Artificial Analysis request", {.status = 500});
              return aa_handler(url);
            }
            if (rt::startsWith(url, "https://api.anthropic.com/v1/models")) {
              if (claude_models_status != 200) return rt::Response("catalog unavailable", {.status = claude_models_status});
              json::array rows;
              for (const auto& id : claude_models) {
                rows.push_back(json::object{
                  {"id", id}, {"display_name", id}, {"created_at", "2026-01-01T00:00:00Z"},
                  {"max_input_tokens", 1'000'000}, {"max_tokens", 8'192},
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

  rt::Request request(std::string prompt_key, std::string effort, bool stream = true, std::string model = "ubiquity/orchestrator") {
    const json::object body{{"model", std::move(model)}, {"input", std::string(PROMPT_SENTINEL)}, {"stream", stream},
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

  rt::Task<void> seedOrchestratorRanking(Fixture& fixture, const std::vector<std::pair<std::string, double>>& scores, double generated_at_ms) {
    json::array rows;
    for (const auto& [slug, score] : scores) rows.push_back(json::object{{"slug", slug}, {"score", score}});
    co_await fixture.put(rt::KvKey{"uos_ai", "orchestrator_ranking", "v1"},
                         json::object{{"generated_at_ms", generated_at_ms}, {"rows", std::move(rows)}});
  }

  rt::Task<void> rewriteCodexSnapshot(Fixture& fixture, const std::function<void(json::array&)>& mutate) {
    auto reading = fixture.store->get(uos::codex::auth::CODEX_MODELS_KV_KEY);
    const auto entry = co_await std::move(reading);
    auto snapshot = entry.value.toJson();
    auto* models = rt::getArray(snapshot.as_object(), "models");
    if (!models) throw rt::JsError("missing codex models snapshot");
    mutate(*models);
    co_await fixture.put(uos::codex::auth::CODEX_MODELS_KV_KEY, snapshot);
    const auto runtime = uos::runtime_config::buildRuntimeConfig(snapshot.as_object());
    co_await fixture.put(uos::runtime_config::RUNTIME_CONFIG_V2_KEY, uos::runtime_config::toJson(runtime));
    uos::runtime_config::resetRuntimeConfigCacheForTest();
  }

  using ResponsesEvent = uos::responses_stream::ResponsesStreamEvent;
  using ScriptedNext = rt::IteratorResult<ResponsesEvent>;

  struct ScriptedSse {
    std::vector<std::string> frames;
    std::size_t next = 0;
    std::size_t pulled = 0;
    std::size_t cancelled = 0;
    std::optional<std::size_t> semanticIndex;
    std::optional<std::size_t> postSemanticIndex;
    std::size_t delayedFrom = 0;
    std::size_t delayedTo = 0;
    double delayedMs = 0;
    bool semanticReached = false;
    bool postSemanticReached = false;
    rt::Resolvers<void> semanticGate = rt::withResolvers<void>();
    rt::Resolvers<void> postSemanticGate = rt::withResolvers<void>();
    rt::Resolvers<void> semanticHit = rt::withResolvers<void>();
    rt::Resolvers<void> postSemanticHit = rt::withResolvers<void>();
  };

  rt::ByteStream scriptedSseStream(std::shared_ptr<ScriptedSse> state) {
    rt::UnderlyingSource<rt::ByteChunk> source;
    source.pull = [state](rt::ReadableStreamDefaultController<rt::ByteChunk> controller) -> rt::Task<void> {
      if (state->semanticIndex && state->next == *state->semanticIndex && !state->semanticReached) {
        state->semanticReached = true;
        state->semanticHit.resolve();
        co_await state->semanticGate.promise.wait();
      }
      if (state->postSemanticIndex && state->next == *state->postSemanticIndex && !state->postSemanticReached) {
        state->postSemanticReached = true;
        state->postSemanticHit.resolve();
        co_await state->postSemanticGate.promise.wait();
      }
      if (state->delayedMs > 0 && state->next >= state->delayedFrom && state->next < state->delayedTo) co_await rt::sleep(state->delayedMs);
      if (state->next >= state->frames.size()) {
        controller.close();
        co_return;
      }
      controller.enqueue(rt::encodeUtf8(state->frames[state->next]));
      state->next += 1;
      state->pulled += 1;
    };
    source.cancel = [state](rt::Reason) { ++state->cancelled; };
    return rt::ByteStream(std::move(source));
  }

  struct DelayedStreamFrames {
    std::vector<std::string> frames;
    std::vector<std::string> types;
    std::size_t semanticIndex = 0;
    std::size_t postSemanticIndex = 0;
    std::size_t precommitEvents = 0;
    std::size_t bufferedAtCommit = 0;
    std::size_t totalEvents = 0;
    std::size_t reasoningDeltaCount = 1000;
    std::string reasoningText;
    std::string visibleText = "VISIBLE_DONE";
  };

  DelayedStreamFrames buildDelayedReasoningFrames(std::string_view model, std::string_view responseId, bool failPresemantic = false) {
    DelayedStreamFrames output;
    output.reasoningText = std::string(output.reasoningDeltaCount, 'r');
    const std::string id(responseId);
    const std::string modelName(model);
    double sequence = 0;
    const auto add = [&](std::string_view type, json::object body) {
      body["type"] = std::string(type);
      body["sequence_number"] = rt::makeNumber(sequence);
      sequence += 1;
      output.types.emplace_back(std::string(type));
      output.frames.push_back("data: " + rt::jsonStringify(json::value(body)) + "\n\n");
    };
    add("response.created", json::object{{"response", json::object{{"id", id}, {"object", "response"}, {"created_at", 0}, {"model", modelName}}}});
    add("response.output_item.added", json::object{{"response_id", id}, {"output_index", 0},
        {"item", json::object{{"id", "rs_1"}, {"type", "reasoning"}, {"summary", json::array{}}}}});
    add("response.reasoning_summary_part.added", json::object{{"response_id", id}, {"item_id", "rs_1"}, {"output_index", 0},
        {"summary_index", 0}, {"part", json::object{{"type", "summary_text"}, {"text", ""}}}});
    for (std::size_t index = 0; index < output.reasoningDeltaCount; ++index) {
      add("response.reasoning_summary_text.delta", json::object{{"response_id", id}, {"item_id", "rs_1"}, {"output_index", 0},
          {"summary_index", 0}, {"delta", "r"}});
    }
    add("response.reasoning_summary_text.done", json::object{{"response_id", id}, {"item_id", "rs_1"}, {"output_index", 0},
        {"summary_index", 0}, {"text", output.reasoningText}});
    add("response.reasoning_summary_part.done", json::object{{"response_id", id}, {"item_id", "rs_1"}, {"output_index", 0},
        {"summary_index", 0}, {"part", json::object{{"type", "summary_text"}, {"text", output.reasoningText}}}});
    const json::object reasoningItem{{"id", "rs_1"}, {"type", "reasoning"},
                                     {"summary", json::array{json::object{{"type", "summary_text"}, {"text", output.reasoningText}}}}};
    add("response.output_item.done", json::object{{"response_id", id}, {"output_index", 0}, {"item", reasoningItem}});
    if (failPresemantic) {
      add("response.failed", json::object{{"response", json::object{{"id", id}, {"object", "response"}, {"status", "failed"},
          {"error", json::object{{"code", "upstream_error"}, {"message", "failed before semantic output"}}}}}});
      output.totalEvents = output.frames.size();
      output.precommitEvents = output.totalEvents;
      output.bufferedAtCommit = 0;
      return output;
    }
    add("response.output_item.added", json::object{{"response_id", id}, {"output_index", 1},
        {"item", json::object{{"id", "msg_1"}, {"type", "message"}, {"status", "in_progress"}, {"role", "assistant"}, {"content", json::array{}}}}});
    add("response.content_part.added", json::object{{"response_id", id}, {"item_id", "msg_1"}, {"output_index", 1}, {"content_index", 0},
        {"part", json::object{{"type", "output_text"}, {"text", ""}, {"annotations", json::array{}}}}});
    output.semanticIndex = output.frames.size();
    add("response.output_text.delta", json::object{{"response_id", id}, {"item_id", "msg_1"}, {"output_index", 1}, {"content_index", 0}, {"delta", "VISIBLE"}});
    output.postSemanticIndex = output.frames.size();
    add("response.output_text.delta", json::object{{"response_id", id}, {"item_id", "msg_1"}, {"output_index", 1}, {"content_index", 0}, {"delta", "_DONE"}});
    add("response.output_text.done", json::object{{"response_id", id}, {"item_id", "msg_1"}, {"output_index", 1}, {"content_index", 0}, {"text", output.visibleText}});
    const json::object messagePart{{"type", "output_text"}, {"text", output.visibleText}, {"annotations", json::array{}}};
    add("response.content_part.done", json::object{{"response_id", id}, {"item_id", "msg_1"}, {"output_index", 1}, {"content_index", 0}, {"part", messagePart}});
    const json::object messageItem{{"id", "msg_1"}, {"type", "message"}, {"status", "completed"}, {"role", "assistant"}, {"content", json::array{messagePart}}};
    add("response.output_item.done", json::object{{"response_id", id}, {"output_index", 1}, {"item", messageItem}});
    add("response.completed", json::object{{"response", json::object{{"id", id}, {"object", "response"}, {"status", "completed"}, {"model", modelName},
        {"output", json::array{reasoningItem, messageItem}}, {"usage", json::object{{"input_tokens", 1}, {"output_tokens", 2}, {"total_tokens", 3}}}}}});
    output.totalEvents = output.frames.size();
    output.precommitEvents = output.semanticIndex;
    output.bufferedAtCommit = output.semanticIndex + 1;
    return output;
  }

  void verifyDelayedReasoningEvents(const std::vector<ResponsesEvent>& events, const DelayedStreamFrames& scripted, std::string_view model,
                                    std::string_view responseId, bool coalesced) {
    const std::size_t expectedReasoningDeltas = coalesced ? std::size_t{1} : scripted.reasoningDeltaCount;
    std::vector<std::string> expectedTypes;
    if (coalesced) {
      expectedTypes.insert(expectedTypes.end(), scripted.types.begin(), scripted.types.begin() + 3);
      expectedTypes.emplace_back("response.reasoning_summary_text.delta");
      expectedTypes.insert(expectedTypes.end(), scripted.types.begin() + static_cast<std::ptrdiff_t>(3 + scripted.reasoningDeltaCount), scripted.types.end());
    } else {
      expectedTypes = scripted.types;
    }
    ASSERT_EQ(events.size(), expectedTypes.size());
    ASSERT_EQ(expectedTypes.size(), scripted.totalEvents - scripted.reasoningDeltaCount + expectedReasoningDeltas);
    ASSERT_EQ(scripted.totalEvents, std::size_t{1014});
    ASSERT_EQ(scripted.precommitEvents, std::size_t{1008});
    ASSERT_EQ(scripted.bufferedAtCommit, std::size_t{1009});
    std::string visibleText;
    std::string reasoningText;
    std::size_t reasoningDeltas = 0;
    std::size_t visibleDeltas = 0;
    std::size_t terminals = 0;
    for (std::size_t index = 0; index < events.size(); ++index) {
      const ResponsesEvent& item = events[index];
      EXPECT_EQ(item.type, expectedTypes[index]);
      EXPECT_EQ(rt::getNumber(item.value, "sequence_number"), std::optional<double>(static_cast<double>(index)));
      EXPECT_EQ(item.terminal, item.type == "response.completed");
      if (item.terminal) {
        terminals += 1;
        EXPECT_EQ(index + 1, events.size());
      }
      if (item.type == "response.reasoning_summary_text.delta") {
        reasoningDeltas += 1;
        const auto delta = rt::getString(item.value, "delta");
        ASSERT(delta.has_value());
        reasoningText += *delta;
        if (coalesced) EXPECT_EQ(delta, std::optional<std::string_view>(scripted.reasoningText));
        else EXPECT_EQ(delta, std::optional<std::string_view>("r"));
        EXPECT_EQ(rt::getString(item.value, "response_id"), std::optional<std::string_view>(responseId));
        EXPECT_EQ(rt::getString(item.value, "item_id"), std::optional<std::string_view>("rs_1"));
        EXPECT_EQ(rt::getNumber(item.value, "output_index"), std::optional<double>(0));
        EXPECT_EQ(rt::getNumber(item.value, "summary_index"), std::optional<double>(0));
      }
      if (item.type == "response.reasoning_summary_text.done") {
        EXPECT_EQ(rt::getString(item.value, "text"), std::optional<std::string_view>(scripted.reasoningText));
        EXPECT_EQ(rt::getNumber(item.value, "output_index"), std::optional<double>(0));
      }
      if (item.type == "response.output_text.delta") {
        visibleDeltas += 1;
        visibleText += rt::getString(item.value, "delta").value_or("");
        EXPECT_EQ(rt::getString(item.value, "item_id"), std::optional<std::string_view>("msg_1"));
        EXPECT_EQ(rt::getNumber(item.value, "output_index"), std::optional<double>(1));
        EXPECT_EQ(rt::getNumber(item.value, "content_index"), std::optional<double>(0));
      }
      if (item.type == "response.output_text.done") {
        EXPECT_EQ(rt::getString(item.value, "text"), std::optional<std::string_view>(scripted.visibleText));
        EXPECT_EQ(rt::getNumber(item.value, "output_index"), std::optional<double>(1));
      }
      if (item.type == "response.output_item.done") {
        const auto* outputItem = rt::getObject(item.value, "item");
        ASSERT(outputItem);
        const std::string_view outputItemId = rt::getString(*outputItem, "id").value_or("");
        if (outputItemId == "rs_1") EXPECT_EQ(rt::getNumber(item.value, "output_index"), std::optional<double>(0));
        if (outputItemId == "msg_1") {
          EXPECT_EQ(rt::getNumber(item.value, "output_index"), std::optional<double>(1));
          EXPECT_EQ(rt::getString(*outputItem, "status"), std::optional<std::string_view>("completed"));
        }
      }
    }
    EXPECT_EQ(reasoningDeltas, expectedReasoningDeltas);
    EXPECT_EQ(reasoningText, scripted.reasoningText);
    EXPECT_EQ(visibleDeltas, std::size_t{2});
    EXPECT_EQ(visibleText, scripted.visibleText);
    EXPECT_EQ(terminals, std::size_t{1});
    const ResponsesEvent& completed = events.back();
    EXPECT_EQ(completed.type, std::string("response.completed"));
    const auto* responseValue = rt::getObject(completed.value, "response");
    ASSERT(responseValue);
    EXPECT_EQ(rt::getString(*responseValue, "id"), std::optional<std::string_view>(responseId));
    EXPECT_EQ(rt::getString(*responseValue, "status"), std::optional<std::string_view>("completed"));
    EXPECT_EQ(rt::getString(*responseValue, "model"), std::optional<std::string_view>(model));
    const auto* outputItems = rt::getArray(*responseValue, "output");
    ASSERT(outputItems);
    ASSERT_EQ(outputItems->size(), std::size_t{2});
    const auto* reasoningSummary = rt::getArray((*outputItems)[0], "summary");
    ASSERT(reasoningSummary);
    ASSERT_EQ(reasoningSummary->size(), std::size_t{1});
    EXPECT_EQ(rt::getString((*reasoningSummary)[0], "text"), std::optional<std::string_view>(scripted.reasoningText));
    const auto* messageContent = rt::getArray((*outputItems)[1], "content");
    ASSERT(messageContent);
    ASSERT_EQ(messageContent->size(), std::size_t{1});
    EXPECT_EQ(rt::getString((*messageContent)[0], "text"), std::optional<std::string_view>(scripted.visibleText));
    EXPECT_EQ(rt::getString((*outputItems)[1], "id"), std::optional<std::string_view>("msg_1"));
    const auto* usage = rt::getObject(*responseValue, "usage");
    ASSERT(usage);
    EXPECT_EQ(rt::getNumber(*usage, "input_tokens"), std::optional<double>(1));
    EXPECT_EQ(rt::getNumber(*usage, "output_tokens"), std::optional<double>(2));
    EXPECT_EQ(rt::getNumber(*usage, "total_tokens"), std::optional<double>(3));
  }
}

#include "worker_handler_vectors.inc"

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

ASYNC_TEST("orchestrator handler: unrecognized request errors fall through on Responses and Chat") {
  Fixture fixture;
  co_await fixture.seed({std::string(ASTRA), std::string(SOL)});
  int rejectionStatus = 400;
  FakeUpstream upstream([&](const std::string& model, const json::object&) {
    if (model == ASTRA) return providerRequestError(rejectionStatus, "fixture refusal", "unclassified_fixture");
    return servedSse(model);
  });
  const rt::GlobalFetchOverride fetch(upstream.fetch);

  for (const int status : {400, 413, 422}) {
    rejectionStatus = status;
    for (const bool chat : {false, true}) {
      const auto key = std::string(chat ? "chat-" : "responses-") + std::to_string(status);
      auto context = paid_context(key);
      const json::object body{{"model", orchestrator::MODEL_ID}, {"prompt_cache_key", key},
                              {"messages", json::array{json::object{{"role", "user"}, {"content", "hello"}}}}};
      const rt::Request chatRequest("https://ai.ubq.fi/v1/chat/completions",
        {.method = "POST", .headers = rt::Headers{{"content-type", "application/json"}}, .body = rt::jsonStringify(body)});
      upstream.models.clear();
      auto task = chat ? uos::chat::envelope::handleChatCompletions(chatRequest, &context)
                       : uos::responses_handler::handleResponses(request(key, "medium"), &context);
      const auto response = co_await std::move(task);
      ASSERT_EQ(response.status(), 200);
      EXPECT((co_await response.text()).find("SOL_SERVED") != std::string::npos);
      EXPECT_EQ(upstream.models, (std::vector<std::string>{std::string(ASTRA), std::string(SOL)}));
      const auto telemetry = uos::openai_telemetry::getResponseTelemetry(response);
      ASSERT(telemetry && telemetry->orchestratorDecision);
      EXPECT_EQ(telemetry->orchestratorDecision->candidates[0].reason, "request_rejected");
      EXPECT(!orchestrator::conversationPin(key, rt::dateNow()));
    }
  }
  EXPECT((co_await orchestrator::loadCooldowns()).empty());
  EXPECT(upstream.paid.empty());
}

ASYNC_TEST("orchestrator handler: all client rejections return the original highest-ranked error") {
  Fixture fixture;
  co_await fixture.seed({std::string(ASTRA), std::string(SOL)});
  FakeUpstream upstream([](const std::string& model, const json::object&) {
    return model == ASTRA ? providerRequestError(413, "astra refusal", "astra_original")
                          : providerRequestError(422, "sol refusal", "sol_original");
  });
  const rt::GlobalFetchOverride fetch(upstream.fetch);
  auto context = paid_context("all-client-errors");
  orchestrator::recordConversationPin("all-client-errors", SOL, rt::dateNow());
  const auto response = co_await uos::responses_handler::handleResponses(request("all-client-errors", "medium"), &context);
  EXPECT_EQ(response.status(), 413);
  const auto body = co_await response.json();
  const auto* error = rt::getObject(body, "error");
  ASSERT(error);
  EXPECT_EQ(rt::getString(*error, "message"), "astra refusal");
  EXPECT_EQ(rt::getString(*error, "code"), "astra_original");
  EXPECT_EQ(rt::getString(*error, "type"), "invalid_request_error");
  EXPECT_EQ(rt::getString(*error, "param"), "input");
  EXPECT_EQ(upstream.models, (std::vector<std::string>{std::string(SOL), std::string(ASTRA)}));
  EXPECT_EQ(orchestrator::conversationPin("all-client-errors", rt::dateNow()), std::optional<std::string>(SOL));
  EXPECT((co_await orchestrator::loadCooldowns()).empty());
  EXPECT(upstream.paid.empty());
}

ASYNC_TEST("orchestrator handler: malformed request input stops at gateway validation") {
  Fixture fixture;
  co_await fixture.seed({std::string(ASTRA), std::string(SOL)});
  FakeUpstream upstream([](const std::string& model, const json::object&) { return servedSse(model); });
  const rt::GlobalFetchOverride fetch(upstream.fetch);
  const json::object body{{"model", orchestrator::MODEL_ID}, {"input", false}, {"stream", true}};
  const rt::Request req("https://ai.ubq.fi/v1/responses",
    {.method = "POST", .headers = rt::Headers{{"content-type", "application/json"}}, .body = rt::jsonStringify(body)});
  auto context = paid_context("malformed");
  const auto response = co_await uos::responses_handler::handleResponses(req, &context);
  EXPECT_EQ(response.status(), 400);
  EXPECT(!response.headers().get("x-uos-orchestrator-attempts"));
  EXPECT(upstream.models.empty());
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
  const auto cooldowns = co_await orchestrator::loadCooldowns();
  EXPECT(std::none_of(cooldowns.begin(), cooldowns.end(), [](const auto& row) {
    return row.model == ASTRA;
  }));
  co_await rt::sleep(1);
}

ASYNC_TEST("orchestrator handler: native headers commit before the first upstream request and fallback still works") {
  for (const bool all_fail : {false, true}) {
    Fixture fixture;
    co_await fixture.seed({std::string(ASTRA), std::string(SOL)});
    auto req = request("orchestrator-early-headers", "medium");
    req.headers().set("x-codex-turn-metadata", R"({"session_id":"session","thread_id":"thread","turn_id":"turn"})");
    int commits = 0;
    const auto remove = uos::runtime::http_early_sse::registerEarlySseHeaders(req, [&commits](const auto&) { ++commits; return true; });
    const auto cleanup = rt::scopeExit(remove);
    std::vector<bool> committed_at_dispatch;
    FakeUpstream upstream([&](const std::string& model, const json::object&) {
      committed_at_dispatch.push_back(uos::runtime::http_early_sse::earlySseHeadersCommitted(req));
      return !all_fail && model == SOL ? servedSse(model) : rateLimited();
    });
    const rt::GlobalFetchOverride fetch(upstream.fetch);
    auto context = paid_context("orchestrator-early-headers");
    context.responseTelemetry = uos::openai_telemetry::createResponseTelemetryState();
    auto response = co_await uos::responses_handler::handleResponses(req, &context);
    const auto text = co_await response.text();
    ASSERT_EQ(committed_at_dispatch.size(), std::size_t{2});
    EXPECT(committed_at_dispatch.front());
    EXPECT_EQ(commits, 1);
    EXPECT_EQ(response.status(), 200);
    EXPECT_EQ(rt::includes(text, "SOL_SERVED"), !all_fail);
    EXPECT_EQ(rt::includes(text, "response.failed"), all_fail);
    EXPECT(upstream.paid.empty());
    co_await rt::sleep(1);
  }
}

ASYNC_TEST("orchestrator handler: native headers commit before a Claude candidate responds") {
  Fixture fixture;
  co_await fixture.seed({std::string(ASTRA)}, false, true);
  auto req = request("orchestrator-early-headers-claude", "medium");
  req.headers().set("x-codex-turn-metadata", R"({"session_id":"session","thread_id":"thread","turn_id":"turn"})");
  const auto remove = uos::runtime::http_early_sse::registerEarlySseHeaders(req, [](const auto&) { return true; });
  const auto cleanup = rt::scopeExit(remove);
  FakeUpstream upstream([](const std::string&, const json::object&) { return rateLimited(); });
  upstream.claude_models = {"claude-opus-5-6"};
  bool committed_at_dispatch = false;
  upstream.claude_handler = [&](const json::object&) {
    committed_at_dispatch = uos::runtime::http_early_sse::earlySseHeadersCommitted(req);
    return claudeServedSse("claude-opus-5-6", "OPUS_SERVED");
  };
  const rt::GlobalFetchOverride fetch(upstream.fetch);
  auto context = paid_context("orchestrator-early-headers-claude");
  auto response = co_await uos::responses_handler::handleResponses(req, &context);
  const auto text = co_await response.text();
  EXPECT(committed_at_dispatch);
  EXPECT(rt::includes(text, "OPUS_SERVED"));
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

  for (const bool streaming : {true, false}) {
    auto req = request("orchestrator-cooling", "medium", streaming);
    req.headers().set("x-codex-turn-metadata", R"({"session_id":"s","thread_id":"t","turn_id":"u"})");
    auto context = paid_context("orchestrator-cooling");
    const auto response = co_await uos::responses_handler::handleResponses(req, &context);
    EXPECT_EQ(response.status(), 503);
    EXPECT(response.headers().get("retry-after").has_value());
    const auto body = co_await response.json();
    const auto* error = rt::getObject(body, "error");
    ASSERT(error);
    EXPECT_EQ(rt::getString(*error, "code"), "orchestrator_cooling_down");
  }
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
  orchestrator::resetRankingForTest();
  const auto row = uos::catalog::models::buildOrchestratorCodexRecord();
  EXPECT_EQ(rt::getNumber(row, "context_window"), std::optional<double>(1'000'000));
  EXPECT_EQ(rt::getNumber(row, "max_context_window"), std::optional<double>(1'000'000));
  EXPECT_EQ(rt::getNumber(row, "auto_compact_token_limit"), std::optional<double>(900'000));
  EXPECT_EQ(rt::getNumber(row, "effective_context_window_percent"), std::optional<double>(95));
  EXPECT_EQ(*rt::getNumber(row, "context_window") * *rt::getNumber(row, "effective_context_window_percent") / 100, 950'000);
  EXPECT_EQ(rt::getString(row, "shell_type"), std::optional<std::string_view>("shell_command"));
  EXPECT(rt::get(row, "apply_patch_tool_type") && rt::get(row, "apply_patch_tool_type")->is_null());
  EXPECT(!rt::get(row, "web_search_tool_type"));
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
  upstream.claude_models = {"claude-fable-5-2"};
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
    EXPECT_EQ(dispatched, (std::vector<std::string>{std::string(ASTRA)}));
    EXPECT_EQ(response.headers().get("x-uos-orchestrator-attempts"),
              std::optional<std::string>(std::string(ASTRA) + ":served"));
    const auto cooldowns = co_await orchestrator::loadCooldowns();
    EXPECT(std::none_of(cooldowns.begin(), cooldowns.end(), [](const auto& row) {
      return row.model == "claude-fable-5-2" && row.failure_class == "model_not_found";
    }));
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
  EXPECT_EQ(response.headers().get("x-uos-orchestrator-attempts"),
            std::optional<std::string>(std::string("claude-opus-5-5:upstream,") + std::string(ASTRA) + ":served"));
  EXPECT_EQ(dispatched, (std::vector<std::string>{"claude-opus-5-5", std::string(ASTRA)}));
  EXPECT(std::find(dispatched.begin(), dispatched.end(), std::string("claude-fable-5-2")) == dispatched.end());

  const auto cooldowns = co_await orchestrator::loadCooldowns();
  EXPECT(std::none_of(cooldowns.begin(), cooldowns.end(), [](const auto& row) { return row.model == "claude-fable-5-2"; }));
  const auto opus = std::find_if(cooldowns.begin(), cooldowns.end(), [](const auto& row) { return row.model == "claude-opus-5-5"; });
  ASSERT(opus != cooldowns.end());
  EXPECT_EQ(opus->failure_class, std::string("upstream"));
}

ASYNC_TEST("orchestrator handler: a durable Claude 429 retains the account proof without globally blocking Fable") {
  Fixture fixture;
  co_await fixture.seed({std::string(ASTRA)}, false, true);
  FakeUpstream upstream([](const std::string& model, const json::object&) {
    if (model == ASTRA) return servedSse(model);
    return rt::Response(R"({"error":{"message":"missing","code":"model_not_found"}})",
                        {.status = 404, .headers = rt::Headers{{"content-type", "application/json"}}});
  });
  upstream.claude_models = {"claude-fable-5-2"};
  upstream.claude_handler = [](const json::object&) {
    const auto reset = std::to_string(static_cast<long long>(rt::dateNow() / 1000.0) + 6 * 3600);
    rt::Headers headers{{"content-type", "application/json"},
                        {"anthropic-ratelimit-unified-7d-status", "rejected"},
                        {"anthropic-ratelimit-unified-7d-utilization", "1.0"},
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

  co_await response.text();
  const auto cooldowns = co_await orchestrator::loadCooldowns();
  EXPECT(std::none_of(cooldowns.begin(), cooldowns.end(), [](const auto& row) { return row.model == "claude-fable-5-2"; }));
  const auto roster = co_await uos::provider::claude_code_accounts::readClaudeCodeAccountStore(fixture.store);
  ASSERT(roster && !roster->accounts.empty());
  const auto& account = roster->accounts.front();
  namespace quota = uos::provider::claude_code_quota;
  const auto state = co_await quota::loadClaudeCodeQuotaState(fixture.store, account);
  const auto proof = quota::claudeCodePoolProofForModel(state, account, "claude-fable-5-2", rt::dateNow());
  ASSERT(proof);
  EXPECT_EQ(proof->kind, "quota_exhausted");
  EXPECT(proof->expires_at_ms > rt::dateNow() + 3 * 60 * 60'000.0);
  EXPECT(!quota::claudeCodePoolProofForModel(state, account, "claude-opus-5-5", rt::dateNow()));
}

ASYNC_TEST("orchestrator handler: a Claude principal denial cannot suppress the model for other keys") {
  Fixture fixture;
  co_await fixture.seed({std::string(ASTRA)}, false, true);
  // A legacy rate-limit row must not mask current account eligibility.
  const json::object legacy{{"model", "claude-fable-5-2"}, {"failure_class", "rate_limit"}, {"until_ms", rt::dateNow() + 86'400'000.0}};
  co_await fixture.put(rt::KvKey{"uos_ai", "orchestrator_model_health", "v1"}, json::object{{"rows", json::array{legacy}}});
  FakeUpstream upstream([](const std::string& model, const json::object&) { return servedSse(model); });
  upstream.claude_models = {"claude-fable-5-2"};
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

ASYNC_TEST("orchestrator handler: Gemini and removed Astra never enter a plan, pin or dispatch") {
  Fixture fixture;
  co_await fixture.seed({std::string(ASTRA), std::string(SOL)}, false, false, true);
  co_await fixture.setWhitelist(std::vector<std::string>{std::string(ASTRA), "gemini-4-neon", "gpt-6.2-astra"});
  uos::provider::gemini::setGeminiSubscriptionAvailabilityForTest(false);
  orchestrator::recordConversationPin("orchestrator-gemini-stale-pin", "gemini-4-neon", rt::dateNow());
  orchestrator::recordConversationPin("orchestrator-astra-stale-pin", "gpt-6.2-astra", rt::dateNow());
  FakeUpstream upstream([](const std::string& model, const json::object&) {
    if (model == ASTRA) return servedSse(model);
    return rt::Response("unexpected model", {.status = 400});
  });
  const rt::GlobalFetchOverride fetch(upstream.fetch);

  {
    auto context = paid_context("orchestrator-gemini-stale-pin");
    auto response = co_await uos::responses_handler::handleResponses(request("orchestrator-gemini-stale-pin", "medium"), &context);
    EXPECT_EQ(response.status(), 200);
    EXPECT_EQ(response.headers().get("x-uos-orchestrator-served"), std::optional<std::string>(std::string(ASTRA)));
    EXPECT_EQ(upstream.models, (std::vector<std::string>{std::string(ASTRA)}));
    EXPECT(!uos::provider::gemini::geminiSubscriptionConfigured());
    const auto telemetry = uos::openai_telemetry::getResponseTelemetry(response);
    ASSERT(telemetry && telemetry->orchestratorDecision);
    const auto& decision = *telemetry->orchestratorDecision;
    EXPECT_EQ(decision.pinState, std::string("not_in_plan"));
    EXPECT_EQ(decision.pinModel, std::optional<std::string>("gemini-4-neon"));
    ASSERT_EQ(decision.candidates.size(), std::size_t{2});
    EXPECT(std::none_of(decision.candidates.begin(), decision.candidates.end(), [](const auto& entry) {
      return entry.model == "gemini-4-neon" || entry.model == "gpt-6.2-astra";
    }));
    co_await response.text();
  }

  {
    auto context = paid_context("orchestrator-astra-stale-pin");
    auto response = co_await uos::responses_handler::handleResponses(request("orchestrator-astra-stale-pin", "medium"), &context);
    EXPECT_EQ(response.status(), 200);
    EXPECT_EQ(response.headers().get("x-uos-orchestrator-served"), std::optional<std::string>(std::string(ASTRA)));
    EXPECT_EQ(upstream.models, (std::vector<std::string>{std::string(ASTRA), std::string(ASTRA)}));
    const auto telemetry = uos::openai_telemetry::getResponseTelemetry(response);
    ASSERT(telemetry && telemetry->orchestratorDecision);
    EXPECT_EQ(telemetry->orchestratorDecision->pinState, std::string("not_in_plan"));
    EXPECT_EQ(telemetry->orchestratorDecision->pinModel, std::optional<std::string>("gpt-6.2-astra"));
    co_await response.text();
  }
}

ASYNC_TEST("orchestrator handler: a whitelist naming only removed candidates fails closed without Gemini readiness or ranking") {
  Fixture fixture;
  co_await fixture.seed({std::string(ASTRA)}, false, false, true);
  co_await fixture.setWhitelist(std::vector<std::string>{"gemini-4-neon", "gpt-6.2-astra"});
  co_await seedOrchestratorRanking(fixture, {{"gpt-6-3-astra", 99}}, rt::dateNow());
  rt::env::ScopedOverride aa_key({{"UOS_GATEWAY_ARTIFICIAL_ANALYSIS_API_KEY", "fixture-aa-key"}});
  orchestrator::resetRankingForTest();
  uos::provider::gemini::setGeminiSubscriptionAvailabilityForTest(false);
  int aa_calls = 0;
  FakeUpstream upstream([](const std::string& model, const json::object&) {
    if (model == ASTRA) return servedSse(model);
    return rt::Response("unexpected model", {.status = 400});
  });
  upstream.aa_handler = [&aa_calls](const std::string&) {
    ++aa_calls;
    return rt::Response::json(json::object{{"data", json::array{}}});
  };
  const rt::GlobalFetchOverride fetch(upstream.fetch);

  // The orchestrator no longer treats the admin picker whitelist as an
  // execution allowlist. Gemini and the absent legacy Astra still never enter
  // the catalog-derived plan, while the fresh cached ranking avoids an AA call.
  auto context = paid_context("orchestrator-removed-candidates-only");
  auto response = co_await uos::responses_handler::handleResponses(request("orchestrator-removed-candidates-only", "medium"), &context);
  EXPECT_EQ(response.status(), 200);
  EXPECT_EQ(response.headers().get("x-uos-orchestrator-served"), std::optional<std::string>(std::string(ASTRA)));
  EXPECT_EQ(aa_calls, 0);
  EXPECT_EQ(upstream.models, (std::vector<std::string>{std::string(ASTRA)}));
  EXPECT(upstream.paid.empty());
  EXPECT(!uos::provider::gemini::geminiSubscriptionConfigured());
  const auto telemetry = uos::openai_telemetry::getResponseTelemetry(response);
  ASSERT(telemetry && telemetry->orchestratorDecision);
  const auto& decision = *telemetry->orchestratorDecision;
  EXPECT_EQ(decision.rankingScored, std::size_t{1});
  EXPECT_EQ(decision.pinState, std::string("none"));
  ASSERT_EQ(decision.candidates.size(), std::size_t{1});
  EXPECT_EQ(decision.candidates.front().model, std::string(ASTRA));
  EXPECT(std::none_of(decision.candidates.begin(), decision.candidates.end(), [](const auto& entry) {
    return entry.model == "gemini-4-neon" || entry.model == "gpt-6.2-astra";
  }));
  co_await response.text();
}

ASYNC_TEST("orchestrator handler: a late developer reminder preserves the Claude prefix and logs the actual cache policy") {
  constexpr std::string_view model = "claude-opus-5-6";
  Fixture fixture;
  co_await fixture.seed({std::string(ASTRA)}, false, true);
  co_await fixture.setWhitelist(std::vector<std::string>{std::string(model)});
  FakeUpstream upstream([](const std::string&, const json::object&) { return rt::Response("unexpected provider", {.status = 500}); });
  upstream.claude_models = {std::string(model)};
  // Compare synthetic wire prefixes only in the mock. The moving marker
  // itself is metadata and is excluded from the message content hash.
  const auto digest = [](const json::value& value) {
    return rt::crypto::createHash("sha256").update(rt::jsonStringify(value)).digest("hex");
  };
  std::vector<std::vector<std::string>> prefixes;
  upstream.claude_handler = [&](const json::object& native) {
    EXPECT(!rt::get(native, "prompt_cache_key"));
    auto messages = native.at("messages").as_array();
    const bool first = prefixes.empty();
    EXPECT_EQ(messages.size(), first ? 2u : 5u);
    EXPECT_EQ(rt::getString(messages.back(), "role"), "system");
    EXPECT(!rt::get(messages.back().at("content").at(0), "cache_control"));
    EXPECT_EQ(messages.at(0).at("content").at(0).as_object().erase("cache_control"), first ? 1u : 0u);
    if (!first) messages.resize(2);
    prefixes.push_back({digest(native.at("tools")), digest(native.at("system")), digest(messages)});
    auto response = claudeServedSse(std::string(model), "OK");
    response.headers().set("request-id", first ? "req_first" : "req_next");
    return response;
  };
  const rt::GlobalFetchOverride fetch(upstream.fetch);
  auto body = rt::jsonParse(R"({
    "model":"ubiquity/orchestrator","instructions":"private-rules","reasoning":{"effort":"low"},
    "prompt_cache_key":"private-conversation","tools":[{"type":"function","name":"private_tool","parameters":{"type":"object"}}],
    "input":[{"role":"user","content":"private-question"},{"role":"developer","content":"private-reminder"}]
  })").as_object();
  for (const bool first : {true, false}) {
    body["stream"] = first;
    if (!first) {
      auto& input = body.at("input").as_array();
      input.emplace_back(json::object{{"role", "assistant"}, {"content", "OK"}});
      input.emplace_back(json::object{{"role", "user"}, {"content", "again"}});
      input.emplace_back(json::object{{"role", "developer"}, {"content", "private-next"}});
    }
    auto context = paid_context(first ? "first" : "next");
    rt::Request turn("https://ai.ubq.fi/v1/responses",
                     {.method = "POST", .headers = rt::Headers{{"content-type", "application/json"}}, .body = rt::jsonStringify(body)});
    auto response = co_await uos::responses_handler::handleResponses(turn, &context);
    ASSERT_EQ(response.status(), 200);
    rt::console::Capture logs({rt::console::Method::info});
    uos::handler::terminal_log::WithTerminalRequestLogInput log;
    log.route = "responses";
    log.requestId = *context.requestId;
    log.requestStartedAtMs = context.startedAtMs;
    log.startedAtMonotonicMs = rt::performanceNow();
    log.authenticatedRequest = false;
    auto logging = uos::handler::terminal_log::withTerminalRequestLog(std::move(response), std::move(log));
    auto logged = co_await logging.wait();
    auto reading = logged.text();
    const auto text = co_await std::move(reading);
    EXPECT(text.find("OK") != std::string::npos);
    std::size_t count = 0;
    for (const auto& call : logs.calls()) {
      if (call.args.size() < 2 || call.args[0] != "[ai.ubq.fi] request_terminal") continue;
      ++count;
      const auto line = call.args[1].string();
      for (const auto secret : {"private-", "private_tool", "claude-orchestrator-token", "wrkspc_orchestrator"})
        EXPECT(line.find(secret) == std::string::npos);
      const auto record = rt::jsonParse(line);
      EXPECT_EQ(rt::getNumber(record, "request_started_at_ms"), context.startedAtMs);
      EXPECT_EQ(rt::getString(record, "account_cohort_id"), "22222222-2222-4222-8222-222222222222");
      EXPECT_EQ(rt::getString(record, "provider_request_id"), first ? "req_first" : "req_next");
      EXPECT_EQ(rt::getString(record, "prompt_cache_mode"), "implicit");
      EXPECT_EQ(rt::getNumber(record, "explicit_breakpoint_count"), 0);
      EXPECT_EQ(rt::getNumber(record, "cache_breakpoint_count"), 3);
      const auto& markers = record.at("cache_breakpoints").as_array();
      ASSERT_EQ(markers.size(), 3u);
      EXPECT_EQ(rt::getString(markers[0], "path"), "tools[0]");
      EXPECT_EQ(rt::getString(markers[1], "path"), "system[1]");
      EXPECT_EQ(rt::getString(markers[2], "path"), first ? "messages[0].content[0]" : "messages[3].content[0]");
      for (const auto& marker : markers) EXPECT_EQ(rt::getString(marker, "ttl"), "1h");
    }
    EXPECT_EQ(count, 1u);
  }
  ASSERT_EQ(prefixes.size(), 2u);
  EXPECT_EQ(prefixes.front(), prefixes.back());
  EXPECT(upstream.models.empty() && upstream.paid.empty());
}

ASYNC_TEST("orchestrator handler: decision telemetry reaches request_terminal without private keys") {
  Fixture fixture;
  co_await fixture.seed({std::string(ASTRA), std::string(SOL), std::string("gpt-6-luna")}, false, true, false);
  const double now = rt::dateNow();
  co_await seedOrchestratorRanking(fixture,
                                   {{"gpt-6-3-astra", 99}, {"gpt-6-2-astra", 98}, {"gpt-6-luna", 95}, {"gpt-6-2-sol", 90},
                                    {"claude-fable-5-2", 80}, {"claude-opus-5-5", 70}, {"gemini-4-neon", 60}},
                                   now);
  co_await fixture.put(rt::KvKey{"uos_ai", "orchestrator_model_health", "v1"},
                       json::object{{"rows", json::array{json::object{{"model", "gpt-6-luna"}, {"failure_class", "rate_limit"},
                                                                   {"until_ms", now + 60'000}}}}});

  FakeUpstream upstream([](const std::string& model, const json::object&) {
    if (model == ASTRA) return rateLimited();
    if (model == SOL) return servedSse(model);
    return rt::Response("unexpected model", {.status = 400});
  });
  upstream.claude_models = {"claude-fable-5-2", "claude-opus-5-5"};
  const rt::GlobalFetchOverride fetch(upstream.fetch);

  const std::string private_key = "orchestrator-private-cache-key";
  auto context = paid_context("orchestrator-decision-trace");
  auto response = co_await uos::responses_handler::handleResponses(request(private_key, "max"), &context);
  EXPECT_EQ(response.status(), 200);
  EXPECT_EQ(response.headers().get("x-uos-orchestrator-requested"), std::optional<std::string>(std::string(orchestrator::MODEL_ID)));
  EXPECT_EQ(response.headers().get("x-uos-orchestrator-served"), std::optional<std::string>(std::string(SOL)));
  const std::string expected_attempts = std::string(ASTRA) + ":rate_limit," + std::string(SOL) + ":served";
  EXPECT_EQ(response.headers().get("x-uos-orchestrator-attempts"), std::optional<std::string>(expected_attempts));
  ASSERT_EQ(upstream.bodies.size(), 2u);
  for (const auto& dispatched : upstream.bodies) {
    EXPECT_EQ(rt::getString(dispatched, "prompt_cache_key"), private_key);
    EXPECT(!rt::get(dispatched, "cache_control"));
  }
  for (const auto& [name, value] : response.headers().entries()) {
    EXPECT(value.find(private_key) == std::string_view::npos);
    if (rt::startsWith(name, "x-uos-orchestrator-")) {
      EXPECT(name == "x-uos-orchestrator-requested" || name == "x-uos-orchestrator-attempts" || name == "x-uos-orchestrator-served");
    }
  }

  const auto telemetry = uos::openai_telemetry::getResponseTelemetry(response);
  ASSERT(telemetry && telemetry->orchestratorDecision);
  const auto& decision = *telemetry->orchestratorDecision;
  EXPECT_EQ(decision.rankingSource, std::string("kv"));
  EXPECT_EQ(decision.rankingScored, std::size_t{5});
  EXPECT_EQ(decision.pinState, std::string("none"));
  EXPECT(!decision.pinModel);
  EXPECT(!decision.pinPreviousIndex);
  EXPECT_EQ(decision.servedModel, std::optional<std::string>(std::string(SOL)));
  ASSERT_EQ(decision.candidates.size(), std::size_t{5});
  const auto expect_candidate = [&decision](std::size_t index, std::string_view model, std::string_view provider,
                                            std::string_view outcome, std::string_view reason) {
    const auto& entry = decision.candidates.at(index);
    EXPECT_EQ(entry.model, std::string(model));
    EXPECT_EQ(entry.provider, std::string(provider));
    EXPECT_EQ(entry.outcome, std::string(outcome));
    EXPECT_EQ(entry.reason, std::string(reason));
  };
  expect_candidate(0, ASTRA, "codex", "attempted", "rate_limit");
  expect_candidate(1, "gpt-6-luna", "codex", "skipped", "cooldown");
  expect_candidate(2, SOL, "codex", "served", "");
  expect_candidate(3, "claude-fable-5-2", "claude_code", "not_reached", "");
  expect_candidate(4, "claude-opus-5-5", "claude_code", "not_reached", "");

  rt::console::Capture logs({rt::console::Method::info});
  uos::handler::terminal_log::WithTerminalRequestLogInput log_input;
  log_input.route = "responses";
  log_input.requestId = "orchestrator-decision-trace-request";
  log_input.startedAtMonotonicMs = rt::performanceNow();
  log_input.authenticatedRequest = false;
  auto logging = uos::handler::terminal_log::withTerminalRequestLog(std::move(response), std::move(log_input));
  auto logged = co_await logging.wait();
  auto text_task = logged.text();
  const auto body_text = co_await std::move(text_task);
  EXPECT(body_text.find("SOL_SERVED") != std::string::npos);

  std::optional<json::object> terminal;
  std::size_t terminal_count = 0;
  for (const auto& call : logs.calls()) {
    if (call.args.size() > 1 && call.args[0] == "[ai.ubq.fi] request_terminal") {
      ++terminal_count;
      terminal = rt::jsonParse(call.args[1].string()).as_object();
    }
  }
  EXPECT_EQ(terminal_count, std::size_t{1});
  ASSERT(terminal.has_value());
  EXPECT_EQ(rt::getString(*terminal, "request_id"), std::optional<std::string_view>("orchestrator-decision-trace-request"));
  // The candidate's ordinary Responses tail already overwrites `model` with the dispatched model.
  EXPECT_EQ(rt::getString(*terminal, "model"), std::optional<std::string_view>(SOL));
  EXPECT(!rt::get(*terminal, "cache_breakpoints"));
  const auto* orchestrator_record = rt::getObject(*terminal, "orchestrator");
  ASSERT(orchestrator_record);
  EXPECT_EQ(rt::getString(*orchestrator_record, "ranking_source"), std::optional<std::string_view>("kv"));
  EXPECT_EQ(rt::getNumber(*orchestrator_record, "ranking_scored"), std::optional<double>(5));
  const auto* pin = rt::getObject(*orchestrator_record, "pin");
  ASSERT(pin);
  EXPECT_EQ(rt::getString(*pin, "state"), std::optional<std::string_view>("none"));
  const auto* pin_model = rt::get(*pin, "model");
  ASSERT(pin_model);
  EXPECT(pin_model->is_null());
  const auto* pin_previous = rt::get(*pin, "previous_index");
  ASSERT(pin_previous);
  EXPECT(pin_previous->is_null());
  const auto* rows = rt::getArray(*orchestrator_record, "candidates");
  ASSERT(rows);
  ASSERT_EQ(rows->size(), std::size_t{5});
  const auto expect_row = [&rows](std::size_t index, std::string_view model, std::string_view outcome, std::string_view reason) {
    const auto& row = (*rows)[index];
    EXPECT_EQ(rt::getString(row, "model"), std::optional<std::string_view>(model));
    EXPECT_EQ(rt::getString(row, "outcome"), std::optional<std::string_view>(outcome));
    const auto actual_reason = rt::getString(row, "reason");
    if (reason.empty()) EXPECT(!actual_reason.has_value());
    else EXPECT_EQ(actual_reason, std::optional<std::string_view>(reason));
  };
  expect_row(0, ASTRA, "attempted", "rate_limit");
  expect_row(1, "gpt-6-luna", "skipped", "cooldown");
  expect_row(2, SOL, "served", "");
  expect_row(3, "claude-fable-5-2", "not_reached", "");
  expect_row(4, "claude-opus-5-5", "not_reached", "");
  EXPECT_EQ(rt::getString(*orchestrator_record, "served_model"), std::optional<std::string_view>(SOL));
  const auto* attempted = rt::getArray(*terminal, "attempted_providers");
  ASSERT(attempted);
  ASSERT(attempted->size() >= 2);
  const std::string first_attempt = std::string(ASTRA) + ":rate_limit";
  const std::string second_attempt = std::string(SOL) + ":served";
  // Candidate dispatch also adds its provider label; the orchestrator tokens stay last and ordered.
  EXPECT_EQ(rt::getString((*attempted)[attempted->size() - 2]), std::optional<std::string_view>(first_attempt));
  EXPECT_EQ(rt::getString((*attempted)[attempted->size() - 1]), std::optional<std::string_view>(second_attempt));
  EXPECT(rt::jsonStringify(*terminal).find(private_key) == std::string::npos);
}

ASYNC_TEST("orchestrator handler: decision telemetry reports the actual ranking source") {
  Fixture fixture;
  co_await fixture.seed({std::string(ASTRA), std::string(SOL)});
  FakeUpstream upstream([](const std::string& model, const json::object&) {
    if (model == ASTRA || model == SOL) return servedSse(model);
    return rt::Response("unexpected model", {.status = 400});
  });
  const rt::GlobalFetchOverride fetch(upstream.fetch);

  auto context_builtin = paid_context("orchestrator-source-builtin");
  auto builtin_response = co_await uos::responses_handler::handleResponses(request("source-builtin", "medium"), &context_builtin);
  EXPECT_EQ(builtin_response.status(), 200);
  EXPECT_EQ(builtin_response.headers().get("x-uos-orchestrator-served"), std::optional<std::string>(std::string(ASTRA)));
  {
    const auto telemetry = uos::openai_telemetry::getResponseTelemetry(builtin_response);
    ASSERT(telemetry && telemetry->orchestratorDecision);
    EXPECT_EQ(telemetry->orchestratorDecision->rankingSource, std::string("builtin"));
    EXPECT_EQ(telemetry->orchestratorDecision->rankingScored, std::size_t{0});
    ASSERT_EQ(telemetry->orchestratorDecision->candidates.size(), std::size_t{2});
    EXPECT_EQ(telemetry->orchestratorDecision->candidates.front().model, std::string(ASTRA));
    EXPECT_EQ(telemetry->orchestratorDecision->candidates.front().outcome, std::string("served"));
  }
  co_await builtin_response.text();

  co_await seedOrchestratorRanking(fixture, {{"gpt-6-2-sol", 99}, {"gpt-6-3-astra", 80}}, rt::dateNow());
  orchestrator::resetRankingForTest();
  auto context_kv = paid_context("orchestrator-source-kv");
  auto kv_response = co_await uos::responses_handler::handleResponses(request("source-kv", "medium"), &context_kv);
  EXPECT_EQ(kv_response.status(), 200);
  EXPECT_EQ(kv_response.headers().get("x-uos-orchestrator-served"), std::optional<std::string>(std::string(SOL)));
  {
    const auto telemetry = uos::openai_telemetry::getResponseTelemetry(kv_response);
    ASSERT(telemetry && telemetry->orchestratorDecision);
    EXPECT_EQ(telemetry->orchestratorDecision->rankingSource, std::string("kv"));
    EXPECT_EQ(telemetry->orchestratorDecision->rankingScored, std::size_t{2});
    ASSERT_EQ(telemetry->orchestratorDecision->candidates.size(), std::size_t{2});
    EXPECT_EQ(telemetry->orchestratorDecision->candidates.front().model, std::string(SOL));
  }
  co_await kv_response.text();

  rt::env::ScopedOverride aa_key({{"UOS_GATEWAY_ARTIFICIAL_ANALYSIS_API_KEY", "fixture-aa-key"}});
  upstream.aa_handler = [](const std::string& url) {
    EXPECT(rt::includes(url, "page=1"));
    return rt::Response::json(json::object{
      {"data", json::array{
        json::object{{"slug", "gpt-6-3-astra"}, {"evaluations", json::object{{"artificial_analysis_intelligence_index", 99}}}},
        json::object{{"slug", "gpt-6-2-astra"}, {"evaluations", json::object{{"artificial_analysis_intelligence_index", 98}}}},
        json::object{{"slug", "gpt-6-2-sol"}, {"evaluations", json::object{{"artificial_analysis_intelligence_index", 90}}}},
        json::object{{"slug", "gpt-6-luna"}, {"evaluations", json::object{{"artificial_analysis_intelligence_index", 85}}}},
        json::object{{"slug", "claude-fable-5-2"}, {"evaluations", json::object{{"artificial_analysis_intelligence_index", 80}}}},
        json::object{{"slug", "claude-opus-5-5"}, {"evaluations", json::object{{"artificial_analysis_intelligence_index", 70}}}},
        json::object{{"slug", "gemini-4-neon"}, {"evaluations", json::object{{"artificial_analysis_intelligence_index", 60}}}}}},
      {"pagination", json::object{{"has_more", false}, {"total_pages", 1}}}});
  };
  co_await seedOrchestratorRanking(fixture, {{"gpt-6-2-sol", 95}, {"gpt-6-2-astra", 80}},
                                   rt::dateNow() - orchestrator::RANKING_TTL_MS - 60'000);
  orchestrator::resetRankingForTest();
  auto context_aa = paid_context("orchestrator-source-aa");
  auto aa_response = co_await uos::responses_handler::handleResponses(request("source-aa", "medium"), &context_aa);
  EXPECT_EQ(aa_response.status(), 200);
  EXPECT_EQ(aa_response.headers().get("x-uos-orchestrator-served"), std::optional<std::string>(std::string(ASTRA)));
  const auto aa_telemetry = uos::openai_telemetry::getResponseTelemetry(aa_response);
  ASSERT(aa_telemetry && aa_telemetry->orchestratorDecision);
  EXPECT_EQ(aa_telemetry->orchestratorDecision->rankingSource, std::string("artificial_analysis"));
  EXPECT_EQ(aa_telemetry->orchestratorDecision->rankingScored, std::size_t{2});
  ASSERT_EQ(aa_telemetry->orchestratorDecision->candidates.size(), std::size_t{2});
  EXPECT_EQ(aa_telemetry->orchestratorDecision->candidates.front().model, std::string(ASTRA));
  EXPECT_EQ(aa_telemetry->orchestratorDecision->servedModel, std::optional<std::string>(std::string(ASTRA)));
  co_await aa_response.text();
}

ASYNC_TEST("orchestrator handler: decision telemetry ignores unprovided ranking scores and keeps explicit zero") {
  Fixture fixture;
  co_await fixture.seed({std::string(ASTRA), std::string(SOL)});
  int aa_calls = 0;
  FakeUpstream upstream([](const std::string& model, const json::object&) {
    if (model == ASTRA || model == SOL) return servedSse(model);
    return rt::Response("unexpected model", {.status = 400});
  });
  upstream.aa_handler = [&aa_calls](const std::string& url) {
    ++aa_calls;
    EXPECT(rt::includes(url, "page=1"));
    return rt::Response::json(json::object{
      {"data", json::array{
        json::object{{"slug", "gpt-6-2-sol"}, {"evaluations", json::object{{"artificial_analysis_intelligence_index", 0}}}},
        json::object{{"slug", "gpt-6-3-astra"}, {"evaluations", json::object{}}},
        json::object{{"slug", "gpt-6-2-astra"}, {"evaluations", json::object{{"artificial_analysis_intelligence_index", nullptr}}}},
        json::object{{"slug", "gpt-6-luna"}, {"evaluations", json::object{{"artificial_analysis_intelligence_index", ""}}}},
        json::object{{"slug", "claude-fable-5-2"}, {"evaluations", json::object{{"artificial_analysis_intelligence_index", "not-a-number"}}}},
        json::object{{"slug", "claude-opus-5-5"}, {"evaluations", json::object{{"artificial_analysis_intelligence_index", true}}}},
        json::object{{"slug", "gemini-4-neon"}}
      }},
      {"pagination", json::object{{"has_more", false}, {"total_pages", 1}}}
    });
  };
  const rt::GlobalFetchOverride fetch(upstream.fetch);
  rt::env::ScopedOverride aa_key({{"UOS_GATEWAY_ARTIFICIAL_ANALYSIS_API_KEY", "fixture-aa-key"}});
  orchestrator::resetRankingForTest();
  auto context = paid_context("orchestrator-ranking-valid-zero");
  auto response = co_await uos::responses_handler::handleResponses(request("ranking-valid-zero", "medium"), &context);
  EXPECT_EQ(response.status(), 200);
  EXPECT_EQ(response.headers().get("x-uos-orchestrator-served"), std::optional<std::string>(std::string(SOL)));
  const auto telemetry = uos::openai_telemetry::getResponseTelemetry(response);
  ASSERT(telemetry && telemetry->orchestratorDecision);
  EXPECT_EQ(telemetry->orchestratorDecision->rankingSource, std::string("artificial_analysis"));
  EXPECT_EQ(telemetry->orchestratorDecision->rankingScored, std::size_t{1});
  ASSERT_EQ(telemetry->orchestratorDecision->candidates.size(), std::size_t{2});
  EXPECT_EQ(telemetry->orchestratorDecision->candidates.front().model, std::string(SOL));
  EXPECT_EQ(telemetry->orchestratorDecision->candidates.front().outcome, std::string("served"));
  EXPECT_EQ(telemetry->orchestratorDecision->servedModel, std::optional<std::string>(std::string(SOL)));
  EXPECT_EQ(aa_calls, 1);
  co_await response.text();
}

ASYNC_TEST("orchestrator handler: decision telemetry stays builtin when AA supplies no valid scores") {
  Fixture fixture;
  co_await fixture.seed({std::string(ASTRA), std::string(SOL)});
  int aa_calls = 0;
  FakeUpstream upstream([](const std::string& model, const json::object&) {
    if (model == ASTRA || model == SOL) return servedSse(model);
    return rt::Response("unexpected model", {.status = 400});
  });
  upstream.aa_handler = [&aa_calls](const std::string&) {
    ++aa_calls;
    return rt::Response::json(json::object{
      {"data", json::array{
        json::object{{"slug", "gpt-6-3-astra"}, {"evaluations", json::object{}}},
        json::object{{"slug", "gpt-6-2-sol"}, {"evaluations", json::object{{"artificial_analysis_intelligence_index", nullptr}}}},
        json::object{{"slug", "gpt-6-2-astra"}, {"evaluations", json::object{{"artificial_analysis_intelligence_index", ""}}}},
        json::object{{"slug", "gpt-6-luna"}, {"evaluations", json::object{{"artificial_analysis_intelligence_index", "not-a-number"}}}}
      }},
      {"pagination", json::object{{"has_more", false}, {"total_pages", 1}}}
    });
  };
  const rt::GlobalFetchOverride fetch(upstream.fetch);
  rt::env::ScopedOverride aa_key({{"UOS_GATEWAY_ARTIFICIAL_ANALYSIS_API_KEY", "fixture-aa-key"}});
  orchestrator::resetRankingForTest();
  auto context = paid_context("orchestrator-ranking-invalid");
  auto response = co_await uos::responses_handler::handleResponses(request("ranking-invalid-only", "medium"), &context);
  EXPECT_EQ(response.status(), 200);
  EXPECT_EQ(response.headers().get("x-uos-orchestrator-served"), std::optional<std::string>(std::string(ASTRA)));
  const auto telemetry = uos::openai_telemetry::getResponseTelemetry(response);
  ASSERT(telemetry && telemetry->orchestratorDecision);
  EXPECT_EQ(telemetry->orchestratorDecision->rankingSource, std::string("builtin"));
  EXPECT_EQ(telemetry->orchestratorDecision->rankingScored, std::size_t{0});
  ASSERT_EQ(telemetry->orchestratorDecision->candidates.size(), std::size_t{2});
  EXPECT_EQ(telemetry->orchestratorDecision->candidates.front().model, std::string(ASTRA));
  EXPECT_EQ(aa_calls, 1);
  co_await response.text();
}

ASYNC_TEST("orchestrator handler: stored ranking counts valid zero and ignores invalid score fields") {
  Fixture fixture;
  co_await fixture.seed({std::string(ASTRA), std::string(SOL)});
  co_await fixture.put(rt::KvKey{"uos_ai", "orchestrator_ranking", "v1"},
                       json::object{{"generated_at_ms", rt::dateNow()},
                                    {"rows", json::array{
                                      json::object{{"slug", "gpt-6-2-sol"}, {"score", 0}},
                                      json::object{{"slug", "gpt-6-3-astra"}, {"score", nullptr}},
                                      json::object{{"slug", "gpt-6-2-astra"}},
                                      json::object{{"slug", "gpt-6-luna"}, {"score", "invalid"}},
                                      json::object{{"slug", "claude-fable-5-2"}, {"score", true}}
                                    }}});
  FakeUpstream upstream([](const std::string& model, const json::object&) {
    if (model == ASTRA || model == SOL) return servedSse(model);
    return rt::Response("unexpected model", {.status = 400});
  });
  const rt::GlobalFetchOverride fetch(upstream.fetch);
  orchestrator::resetRankingForTest();
  auto context = paid_context("orchestrator-ranking-stored-zero");
  auto response = co_await uos::responses_handler::handleResponses(request("ranking-stored-zero", "medium"), &context);
  EXPECT_EQ(response.status(), 200);
  EXPECT_EQ(response.headers().get("x-uos-orchestrator-served"), std::optional<std::string>(std::string(SOL)));
  const auto telemetry = uos::openai_telemetry::getResponseTelemetry(response);
  ASSERT(telemetry && telemetry->orchestratorDecision);
  EXPECT_EQ(telemetry->orchestratorDecision->rankingSource, std::string("kv"));
  EXPECT_EQ(telemetry->orchestratorDecision->rankingScored, std::size_t{1});
  ASSERT_EQ(telemetry->orchestratorDecision->candidates.size(), std::size_t{2});
  EXPECT_EQ(telemetry->orchestratorDecision->candidates.front().model, std::string(SOL));
  EXPECT_EQ(telemetry->orchestratorDecision->candidates.front().outcome, std::string("served"));
  co_await response.text();
}

TEST("orchestrator handler: aggregate telemetry requires compatible decisions from every source") {
  using namespace uos::openai_telemetry;
  const auto make_source = [](std::optional<OrchestratorDecisionTelemetry> decision, bool with_telemetry = true) {
    rt::Response response(rt::BodyInit(std::string("source")));
    if (!with_telemetry) return response;
    auto state = createResponseTelemetryState();
    state->orchestratorDecision = std::move(decision);
    return attachResponseTelemetry(std::move(response), std::move(state));
  };
  OrchestratorDecisionTelemetry decision;
  decision.rankingSource = "kv";
  decision.rankingScored = 2;
  decision.pinState = "none";
  decision.candidates.push_back(OrchestratorCandidateTelemetry{std::string(SOL), "codex", "served", ""});
  decision.servedModel = std::string(SOL);
  OrchestratorDecisionTelemetry other = decision;
  other.servedModel = std::string(ASTRA);

  {
    auto first = make_source(decision);
    auto second = make_source(decision);
    auto target = rt::Response(rt::BodyInit(std::string("target")));
    const auto aggregate = aggregateResponseTelemetry({first, second}, std::move(target));
    const auto telemetry = getResponseTelemetry(aggregate);
    ASSERT(telemetry);
    ASSERT(telemetry->orchestratorDecision);
    EXPECT_EQ(telemetry->orchestratorDecision->servedModel, std::optional<std::string>(std::string(SOL)));
  }
  {
    auto first = make_source(decision);
    auto missing = make_source(std::nullopt, false);
    auto target = rt::Response(rt::BodyInit(std::string("target")));
    const auto aggregate = aggregateResponseTelemetry({first, missing}, std::move(target));
    const auto telemetry = getResponseTelemetry(aggregate);
    ASSERT(telemetry);
    EXPECT(!telemetry->orchestratorDecision);
  }
  {
    auto first = make_source(decision);
    auto without_decision = make_source(std::nullopt);
    auto target = rt::Response(rt::BodyInit(std::string("target")));
    const auto aggregate = aggregateResponseTelemetry({first, without_decision}, std::move(target));
    const auto telemetry = getResponseTelemetry(aggregate);
    ASSERT(telemetry);
    EXPECT(!telemetry->orchestratorDecision);
  }
  {
    auto first = make_source(decision);
    auto second = make_source(other);
    auto target = rt::Response(rt::BodyInit(std::string("target")));
    const auto aggregate = aggregateResponseTelemetry({first, second}, std::move(target));
    const auto telemetry = getResponseTelemetry(aggregate);
    ASSERT(telemetry);
    EXPECT(!telemetry->orchestratorDecision);
  }
}

ASYNC_TEST("orchestrator handler: decision telemetry exposes pin influence without the conversation key") {
  Fixture fixture;
  co_await fixture.seed({std::string(ASTRA), std::string(SOL)});
  bool rate_limit_astra = true;
  FakeUpstream upstream([&rate_limit_astra](const std::string& model, const json::object&) {
    if (model == ASTRA) return rate_limit_astra ? rateLimited() : servedSse(model);
    if (model == SOL) return servedSse(model);
    return rt::Response("unexpected model", {.status = 400});
  });
  const rt::GlobalFetchOverride fetch(upstream.fetch);

  const std::string conversation = "orchestrator-pin-conversation-private";
  auto first_context = paid_context("orchestrator-pin-first");
  auto first = co_await uos::responses_handler::handleResponses(request(conversation, "max"), &first_context);
  EXPECT_EQ(first.headers().get("x-uos-orchestrator-served"), std::optional<std::string>(std::string(SOL)));
  {
    const auto telemetry = uos::openai_telemetry::getResponseTelemetry(first);
    ASSERT(telemetry && telemetry->orchestratorDecision);
    EXPECT_EQ(telemetry->orchestratorDecision->pinState, std::string("none"));
    EXPECT_EQ(telemetry->orchestratorDecision->servedModel, std::optional<std::string>(std::string(SOL)));
  }
  co_await first.text();

  auto deleting = fixture.store->delete_(rt::KvKey{"uos_ai", "orchestrator_model_health", "v1"});
  co_await std::move(deleting);
  co_await seedOrchestratorRanking(fixture, {{"gpt-6-3-astra", 99}, {"gpt-6-2-sol", 80}}, rt::dateNow());
  orchestrator::resetRankingForTest();

  const std::size_t astra_calls_before = static_cast<std::size_t>(std::count(upstream.models.begin(), upstream.models.end(), std::string(ASTRA)));
  auto second_context = paid_context("orchestrator-pin-second");
  auto second = co_await uos::responses_handler::handleResponses(request(conversation, "max"), &second_context);
  EXPECT_EQ(second.status(), 200);
  EXPECT_EQ(second.headers().get("x-uos-orchestrator-served"), std::optional<std::string>(std::string(SOL)));
  {
    const auto telemetry = uos::openai_telemetry::getResponseTelemetry(second);
    ASSERT(telemetry && telemetry->orchestratorDecision);
    const auto& decision = *telemetry->orchestratorDecision;
    EXPECT_EQ(decision.pinState, std::string("applied"));
    EXPECT_EQ(decision.pinModel, std::optional<std::string>(std::string(SOL)));
    EXPECT_EQ(decision.pinPreviousIndex, std::optional<double>(1));
    ASSERT_EQ(decision.candidates.size(), std::size_t{2});
    EXPECT_EQ(decision.candidates[0].model, std::string(SOL));
    EXPECT_EQ(decision.candidates[0].outcome, std::string("served"));
    EXPECT_EQ(decision.candidates[1].model, std::string(ASTRA));
    EXPECT_EQ(decision.candidates[1].outcome, std::string("not_reached"));
  }
  co_await second.text();
  EXPECT_EQ(static_cast<std::size_t>(std::count(upstream.models.begin(), upstream.models.end(), std::string(ASTRA))), astra_calls_before);

  co_await fixture.seed({std::string(ASTRA)});
  uos::codex::auth::resetCodexAuthCacheForTest();
  uos::runtime_config::resetRuntimeConfigCacheForTest();
  availability::resetCodexAccountModelsCacheForTest();
  selection::resetProviderSelectionCacheForTest();
  rate_limit_astra = false;
  auto third_context = paid_context("orchestrator-pin-third");
  auto third = co_await uos::responses_handler::handleResponses(request(conversation, "max"), &third_context);
  EXPECT_EQ(third.status(), 200);
  EXPECT_EQ(third.headers().get("x-uos-orchestrator-served"), std::optional<std::string>(std::string(ASTRA)));
  const auto third_telemetry = uos::openai_telemetry::getResponseTelemetry(third);
  ASSERT(third_telemetry && third_telemetry->orchestratorDecision);
  const auto& third_decision = *third_telemetry->orchestratorDecision;
  EXPECT_EQ(third_decision.pinState, std::string("not_in_plan"));
  EXPECT_EQ(third_decision.pinModel, std::optional<std::string>(std::string(SOL)));
  EXPECT(!third_decision.pinPreviousIndex);
  ASSERT_EQ(third_decision.candidates.size(), std::size_t{1});
  EXPECT_EQ(third_decision.candidates[0].model, std::string(ASTRA));
  EXPECT_EQ(third_decision.candidates[0].outcome, std::string("served"));
  EXPECT(std::none_of(third_decision.candidates.begin(), third_decision.candidates.end(),
                      [](const auto& entry) { return entry.model == "gpt-6.2-sol"; }));
  co_await third.text();
}

ASYNC_TEST("orchestrator handler: decision telemetry explains cooling-down and plan-empty 503 responses") {
  {
    Fixture fixture;
    co_await fixture.seed({std::string(ASTRA), std::string(SOL)}, true);
    FakeUpstream upstream([](const std::string&, const json::object&) {
      return rt::Response("must not dispatch", {.status = 500});
    });
    const rt::GlobalFetchOverride fetch(upstream.fetch);
    auto context = paid_context("orchestrator-cooling-telemetry");
    auto response = co_await uos::responses_handler::handleResponses(request("orchestrator-cooling-telemetry", "medium"), &context);
    EXPECT_EQ(response.status(), 503);
    EXPECT(response.headers().get("retry-after").has_value());
    const auto telemetry = uos::openai_telemetry::getResponseTelemetry(response);
    ASSERT(telemetry && telemetry->orchestratorDecision);
    const auto& decision = *telemetry->orchestratorDecision;
    EXPECT_EQ(decision.rankingSource, std::string("builtin"));
    EXPECT_EQ(decision.rankingScored, std::size_t{0});
    EXPECT_EQ(decision.pinState, std::string("none"));
    EXPECT(!decision.servedModel);
    const auto find = [&decision](std::string_view model) -> const uos::openai_telemetry::OrchestratorCandidateTelemetry* {
      for (const auto& entry : decision.candidates) if (entry.model == model) return &entry;
      return nullptr;
    };
    const auto* astra = find(ASTRA);
    ASSERT(astra);
    EXPECT_EQ(astra->outcome, std::string("skipped"));
    EXPECT_EQ(astra->reason, std::string("cooldown"));
    const auto* sol = find(SOL);
    ASSERT(sol);
    EXPECT_EQ(sol->outcome, std::string("skipped"));
    EXPECT_EQ(sol->reason, std::string("cooldown"));
    EXPECT_EQ(decision.candidates.size(), std::size_t{2});
    co_await response.text();
  }
  {
    Fixture fixture;
    co_await fixture.seed({std::string(ASTRA), std::string(SOL)});
    co_await fixture.put(selection::PROVIDER_SELECTION_KV_KEY,
                         json::object{{"provider_ids", json::array{"ubiquity"}}, {"updated_at_ms", rt::dateNow()}});
    selection::resetProviderSelectionCacheForTest();
    FakeUpstream upstream([](const std::string&, const json::object&) {
      return rt::Response("must not dispatch", {.status = 500});
    });
    const rt::GlobalFetchOverride fetch(upstream.fetch);
    auto context = paid_context("orchestrator-plan-empty");
    auto response = co_await uos::responses_handler::handleResponses(request("orchestrator-plan-empty", "medium"), &context);
    EXPECT_EQ(response.status(), 503);
    const auto telemetry = uos::openai_telemetry::getResponseTelemetry(response);
    ASSERT(telemetry && telemetry->orchestratorDecision);
    const auto& decision = *telemetry->orchestratorDecision;
    EXPECT_EQ(decision.pinState, std::string("not_evaluated"));
    EXPECT(!decision.servedModel);
    EXPECT(decision.candidates.empty());
    EXPECT(upstream.models.empty());
    co_await response.text();
  }
}

ASYNC_TEST("orchestrator handler: whitelist exclusions and fail-closed denials reach decision telemetry") {
  Fixture fixture;
  co_await fixture.seed({std::string(ASTRA), std::string(SOL)});
  FakeUpstream upstream([](const std::string& model, const json::object&) {
    if (model == ASTRA || model == SOL) return servedSse(model);
    return rt::Response("unexpected model", {.status = 400});
  });
  const rt::GlobalFetchOverride fetch(upstream.fetch);
  const auto verify = [&](rt::Response& response, std::size_t expected_upstream) {
    EXPECT_EQ(response.status(), 200);
    EXPECT_EQ(response.headers().get("x-uos-orchestrator-requested"), std::optional<std::string>(std::string(orchestrator::MODEL_ID)));
    EXPECT_EQ(response.headers().get("x-uos-orchestrator-served"), std::optional<std::string>(std::string(ASTRA)));
    EXPECT_EQ(upstream.models.size(), expected_upstream);
    EXPECT_EQ(upstream.models.back(), std::string(ASTRA));
    for (const auto& [name, value] : response.headers().entries()) {
      EXPECT(value.find("orchestrator-whitelist-") == std::string_view::npos);
      if (rt::startsWith(name, "x-uos-orchestrator-")) {
        EXPECT(name == "x-uos-orchestrator-requested" || name == "x-uos-orchestrator-attempts" || name == "x-uos-orchestrator-served");
      }
    }
    const auto telemetry = uos::openai_telemetry::getResponseTelemetry(response);
    if (!telemetry || !telemetry->orchestratorDecision) return;
    const auto& decision = *telemetry->orchestratorDecision;
    EXPECT_EQ(decision.candidates.size(), std::size_t{2});
    EXPECT_EQ(decision.candidates.front().model, std::string(ASTRA));
    EXPECT_EQ(decision.candidates.front().outcome, std::string("served"));
    EXPECT_EQ(decision.servedModel, std::optional<std::string>(std::string(ASTRA)));
    EXPECT(std::none_of(decision.candidates.begin(), decision.candidates.end(), [](const auto& entry) {
      return entry.reason.find("whitelist") != std::string::npos;
    }));
  };

  co_await fixture.setWhitelist(std::vector<std::string>{std::string(SOL)});
  {
    auto context = paid_context("orchestrator-whitelist-excluded");
    auto response = co_await uos::responses_handler::handleResponses(request("orchestrator-whitelist-excluded", "medium"), &context);
    verify(response, 1);
    co_await response.text();
  }

  co_await fixture.setWhitelist(std::nullopt);
  {
    auto context = paid_context("orchestrator-whitelist-absent");
    auto response = co_await uos::responses_handler::handleResponses(request("orchestrator-whitelist-absent", "medium"), &context);
    verify(response, 2);
    co_await response.text();
  }

  co_await fixture.setWhitelist(std::vector<std::string>{});
  {
    auto context = paid_context("orchestrator-whitelist-empty");
    auto response = co_await uos::responses_handler::handleResponses(request("orchestrator-whitelist-empty", "medium"), &context);
    verify(response, 3);
    co_await response.text();
  }

  co_await fixture.put(whitelist::CODEX_MODELS_WHITELIST_KV_KEY,
                       json::object{{"model_ids", json::array{std::string(ASTRA)}}});
  {
    auto context = paid_context("orchestrator-whitelist-invalid");
    auto response = co_await uos::responses_handler::handleResponses(request("orchestrator-whitelist-invalid", "medium"), &context);
    verify(response, 4);
    co_await response.text();
  }

  co_await fixture.setWhitelist(std::vector<std::string>{"ubiquity/orchestrator"});
  {
    auto context = paid_context("orchestrator-whitelist-no-candidate");
    auto response = co_await uos::responses_handler::handleResponses(request("orchestrator-whitelist-no-candidate", "medium"), &context);
    verify(response, 5);
    co_await response.text();
  }
}

ASYNC_TEST("orchestrator handler: a Gemini whitelist entry never probes readiness or enters telemetry") {
  Fixture fixture;
  co_await fixture.seed({std::string(ASTRA)});
  // Gemini is enabled without an account, so a readiness probe would clear
  // the process hint. The orchestrator must not touch that provider even when
  // the effective whitelist names its model.
  co_await fixture.put(selection::PROVIDER_SELECTION_KV_KEY,
                       json::object{{"provider_ids", json::array{"ubiquity", "codex", "gemini"}}, {"updated_at_ms", rt::dateNow()}});
  selection::resetProviderSelectionCacheForTest();
  co_await fixture.setWhitelist(std::vector<std::string>{std::string(ASTRA), "gemini-4-neon"});
  uos::provider::gemini::setGeminiSubscriptionAvailabilityForTest(true);
  FakeUpstream upstream([](const std::string& model, const json::object&) {
    if (model == ASTRA) return servedSse(model);
    return rt::Response("unexpected model", {.status = 400});
  });
  const rt::GlobalFetchOverride fetch(upstream.fetch);

  auto context = paid_context("orchestrator-codex-only-gemini");
  auto response = co_await uos::responses_handler::handleResponses(request("codex-only-gemini", "medium"), &context);
  EXPECT_EQ(response.status(), 200);
  EXPECT_EQ(response.headers().get("x-uos-orchestrator-served"), std::optional<std::string>(std::string(ASTRA)));
  EXPECT_EQ(upstream.models, (std::vector<std::string>{std::string(ASTRA)}));
  EXPECT(uos::provider::gemini::geminiSubscriptionConfigured());
  const auto telemetry = uos::openai_telemetry::getResponseTelemetry(response);
  ASSERT(telemetry && telemetry->orchestratorDecision);
  const auto& decision = *telemetry->orchestratorDecision;
  ASSERT_EQ(decision.candidates.size(), std::size_t{1});
  EXPECT_EQ(decision.candidates.front().model, std::string(ASTRA));
  EXPECT(std::none_of(decision.candidates.begin(), decision.candidates.end(), [](const auto& entry) {
    return entry.model == "gemini-4-neon" || entry.model == "gpt-6.2-astra";
  }));
  co_await response.text();
}

ASYNC_TEST("orchestrator handler: disabled selected providers reject before any stale ranking request") {
  Fixture fixture;
  co_await fixture.seed({std::string(ASTRA), std::string(SOL)});
  co_await fixture.put(selection::PROVIDER_SELECTION_KV_KEY,
                       json::object{{"provider_ids", json::array{"ubiquity", "gemini"}}, {"updated_at_ms", rt::dateNow()}});
  selection::resetProviderSelectionCacheForTest();
  co_await seedOrchestratorRanking(fixture, {{"gpt-6-3-astra", 99}, {"gpt-6-2-astra", 98}},
                                   rt::dateNow() - orchestrator::RANKING_TTL_MS - 60'000);
  rt::env::ScopedOverride aa_key({{"UOS_GATEWAY_ARTIFICIAL_ANALYSIS_API_KEY", "fixture-aa-key"}});
  orchestrator::resetRankingForTest();
  int aa_calls = 0;
  FakeUpstream upstream([](const std::string&, const json::object&) {
    return rt::Response("must not dispatch", {.status = 500});
  });
  upstream.aa_handler = [&aa_calls](const std::string&) {
    ++aa_calls;
    return rt::Response::json(json::object{{"data", json::array{}}, {"pagination", json::object{{"has_more", false}}}});
  };
  const rt::GlobalFetchOverride fetch(upstream.fetch);

  auto context = paid_context("orchestrator-disabled-selected");
  auto response = co_await uos::responses_handler::handleResponses(request("disabled-selected", "medium"), &context);
  EXPECT_EQ(response.status(), 503);
  EXPECT_EQ(aa_calls, 0);
  EXPECT(upstream.models.empty());
  EXPECT(upstream.paid.empty());
  const auto telemetry = uos::openai_telemetry::getResponseTelemetry(response);
  ASSERT(telemetry && telemetry->orchestratorDecision);
  const auto& decision = *telemetry->orchestratorDecision;
  EXPECT_EQ(decision.rankingSource, std::string("builtin"));
  EXPECT_EQ(decision.rankingScored, std::size_t{0});
  EXPECT_EQ(decision.pinState, std::string("not_evaluated"));
  EXPECT(!decision.servedModel);
  EXPECT(decision.candidates.empty());
  co_await response.text();
}

ASYNC_TEST("orchestrator handler: a disabled ubiquity route records a pre-ranking denial") {
  Fixture fixture;
  co_await fixture.seed({std::string(ASTRA), std::string(SOL)}, false, true, true);
  // Disable only the synthetic gateway identity; candidate providers remain
  // enabled so only the route gate can explain the 503.
  co_await fixture.put(selection::PROVIDER_SELECTION_KV_KEY,
                       json::object{{"provider_ids", json::array{"codex", "claude_code", "gemini", "surplus", "openlux"}},
                                    {"updated_at_ms", rt::dateNow()}});
  selection::resetProviderSelectionCacheForTest();
  co_await seedOrchestratorRanking(fixture, {{"gpt-6-3-astra", 99}, {"gpt-6-2-sol", 90}},
                                   rt::dateNow() - orchestrator::RANKING_TTL_MS - 60'000);
  rt::env::ScopedOverride aa_key({{"UOS_GATEWAY_ARTIFICIAL_ANALYSIS_API_KEY", "fixture-aa-key"}});
  orchestrator::resetRankingForTest();
  // The seeded Gemini roster contains an enabled account. Start with the
  // readiness hint cleared so any provider probe would flip it to true.
  uos::provider::gemini::setGeminiSubscriptionAvailabilityForTest(false);
  int aa_calls = 0;
  FakeUpstream upstream([](const std::string&, const json::object&) {
    return rt::Response("must not dispatch", {.status = 500});
  });
  upstream.aa_handler = [&aa_calls](const std::string&) {
    ++aa_calls;
    return rt::Response::json(json::object{{"data", json::array{}}, {"pagination", json::object{{"has_more", false}}}});
  };
  const rt::GlobalFetchOverride fetch(upstream.fetch);

  auto context = paid_context("orchestrator-ubiquity-disabled");
  auto response = co_await uos::responses_handler::handleResponses(request("ubiquity-disabled", "medium"), &context);
  EXPECT_EQ(response.status(), 503);
  EXPECT_EQ(aa_calls, 0);
  EXPECT(upstream.models.empty());
  EXPECT(upstream.paid.empty());
  EXPECT(!uos::provider::gemini::geminiSubscriptionConfigured());
  const auto telemetry = uos::openai_telemetry::getResponseTelemetry(response);
  ASSERT(telemetry && telemetry->orchestratorDecision);
  const auto& decision = *telemetry->orchestratorDecision;
  EXPECT_EQ(decision.rankingSource, std::string("builtin"));
  EXPECT_EQ(decision.rankingScored, std::size_t{0});
  EXPECT_EQ(decision.pinState, std::string("not_evaluated"));
  EXPECT(!decision.servedModel);
  EXPECT(decision.candidates.empty());
  const auto body = co_await response.text();
  EXPECT(body.find("The ubiquity gateway identity is disabled.") != std::string::npos);
}


ASYNC_TEST("orchestrator handler: 1000 reasoning summary deltas drain at semantic commit after a delayed stream") {
  Fixture fixture;
  co_await fixture.seed({std::string(ASTRA), std::string(SOL)});
  const auto scripted = buildDelayedReasoningFrames(ASTRA, "resp_ios_stall");
  auto state = std::make_shared<ScriptedSse>();
  state->frames = scripted.frames;
  state->semanticIndex = scripted.semanticIndex;
  state->postSemanticIndex = scripted.postSemanticIndex;
  state->delayedFrom = 3;
  state->delayedTo = 3 + scripted.reasoningDeltaCount;
  state->delayedMs = 1;
  FakeUpstream upstream([state](const std::string& model, const json::object&) {
    if (model == ASTRA) return rt::Response(rt::BodyInit{scriptedSseStream(state)}, {.headers = rt::Headers{{"content-type", "text/event-stream"}}});
    return rt::Response("unexpected model", {.status = 400});
  });
  const rt::GlobalFetchOverride fetch(upstream.fetch);

  auto context = paid_context("orchestrator-ios-stall");
  auto responseResolvers = rt::withResolvers<rt::Response>();
  rt::spawn(rt::async([&context, responseResolvers, req = request("orchestrator-ios-stall", "high")]() mutable -> rt::Task<void> {
    try {
      responseResolvers.resolve(co_await uos::responses_handler::handleResponses(std::move(req), &context));
    } catch (...) {
      responseResolvers.reject(std::current_exception());
    }
  }));

  co_await state->semanticHit.promise.wait();
  const double semanticGateHitAt = rt::performanceNow();
  EXPECT(responseResolvers.promise.pending());
  EXPECT_EQ(state->pulled, scripted.precommitEvents);
  EXPECT(semanticGateHitAt >= 1000.0);
  EXPECT_EQ(upstream.models, (std::vector<std::string>{std::string(ASTRA)}));
  EXPECT(upstream.paid.empty());

  state->semanticGate.resolve();
  rt::Response response = co_await responseResolvers.promise.wait();
  const double responseResolvedAt = rt::performanceNow();
  EXPECT(responseResolvedAt >= semanticGateHitAt);
  EXPECT_EQ(response.status(), 200);
  EXPECT_EQ(response.headers().get("x-uos-orchestrator-served"), std::optional<std::string>(std::string(ASTRA)));
  EXPECT_EQ(response.headers().get("x-uos-orchestrator-attempts"), std::optional<std::string>(std::string(ASTRA) + ":served"));

  auto body = response.body();
  ASSERT(body.has_value());
  auto iterator = uos::responses_stream::readResponsesStream(*body);
  const std::size_t replayBufferedEvents = scripted.bufferedAtCommit - scripted.reasoningDeltaCount + 1;
  const std::size_t replayTotalEvents = scripted.totalEvents - scripted.reasoningDeltaCount + 1;
  std::vector<ResponsesEvent> events;
  for (std::size_t index = 0; index < replayBufferedEvents; ++index) {
    ScriptedNext next = co_await iterator.next();
    ASSERT(!next.done && next.value.has_value());
    events.push_back(std::move(*next.value));
  }
  EXPECT_EQ(events.size(), replayBufferedEvents);
  EXPECT_EQ(state->pulled, scripted.bufferedAtCommit);

  rt::Promise<ScriptedNext> pendingTail(iterator.next());
  co_await state->postSemanticHit.promise.wait();
  EXPECT_EQ(state->pulled, scripted.bufferedAtCommit);
  EXPECT(pendingTail.pending());
  state->postSemanticGate.resolve();
  ScriptedNext firstTail = co_await pendingTail.wait();
  ASSERT(!firstTail.done && firstTail.value.has_value());
  events.push_back(std::move(*firstTail.value));
  while (events.size() < replayTotalEvents) {
    ScriptedNext next = co_await iterator.next();
    ASSERT(!next.done && next.value.has_value());
    events.push_back(std::move(*next.value));
  }
  ScriptedNext end = co_await iterator.next();
  EXPECT(end.done);
  verifyDelayedReasoningEvents(events, scripted, ASTRA, "resp_ios_stall", true);
  co_await rt::sleep(1);
}

ASYNC_TEST("orchestrator handler: reader cancellation during buffered replay tail settles without trailing output") {
  Fixture fixture;
  co_await fixture.seed({std::string(ASTRA), std::string(SOL)});
  const auto scripted = buildDelayedReasoningFrames(ASTRA, "resp_ios_cancel");
  auto state = std::make_shared<ScriptedSse>();
  state->frames = scripted.frames;
  state->semanticIndex = scripted.semanticIndex;
  state->postSemanticIndex = scripted.postSemanticIndex;
  FakeUpstream upstream([state](const std::string& model, const json::object&) {
    if (model == ASTRA) return rt::Response(rt::BodyInit{scriptedSseStream(state)}, {.headers = rt::Headers{{"content-type", "text/event-stream"}}});
    return rt::Response("unexpected model", {.status = 400});
  });
  const rt::GlobalFetchOverride fetch(upstream.fetch);

  auto context = paid_context("orchestrator-ios-cancel");
  auto responseResolvers = rt::withResolvers<rt::Response>();
  rt::spawn(rt::async([&context, responseResolvers, req = request("orchestrator-ios-cancel", "high")]() mutable -> rt::Task<void> {
    try {
      responseResolvers.resolve(co_await uos::responses_handler::handleResponses(std::move(req), &context));
    } catch (...) {
      responseResolvers.reject(std::current_exception());
    }
  }));

  co_await state->semanticHit.promise.wait();
  state->semanticGate.resolve();
  rt::Response response = co_await responseResolvers.promise.wait();
  EXPECT_EQ(response.status(), 200);

  auto body = response.body();
  ASSERT(body.has_value());
  const auto reader = body->getReader();
  const std::size_t replayBufferedFrames = scripted.bufferedAtCommit - scripted.reasoningDeltaCount + 1;
  for (std::size_t index = 0; index < replayBufferedFrames; ++index) {
    auto read = co_await reader.read();
    ASSERT(!read.done && read.value.has_value());
  }
  co_await state->postSemanticHit.promise.wait();
  EXPECT(state->postSemanticReached);
  EXPECT_EQ(state->pulled, scripted.postSemanticIndex);

  auto pendingRead = reader.readPromise();
  EXPECT(pendingRead.pending());
  co_await reader.cancel();
  auto cancelledRead = co_await pendingRead.wait();
  EXPECT(cancelledRead.done);
  EXPECT(!cancelledRead.value.has_value());
  co_await reader.closed().wait();

  state->postSemanticGate.resolve();
  co_await rt::sleep(1);
  const std::size_t pulledAfterCancel = state->pulled;
  co_await rt::sleep(1);
  auto afterCancel = co_await reader.read();
  EXPECT(afterCancel.done);
  EXPECT(!afterCancel.value.has_value());
  EXPECT_EQ(state->pulled, pulledAfterCancel);
  EXPECT(state->pulled < scripted.totalEvents);
  EXPECT_EQ(state->cancelled, std::size_t{1});
  EXPECT(upstream.paid.empty());
}

ASYNC_TEST("orchestrator handler: 1000 precommit reasoning deltas still fail over before semantic output") {
  Fixture fixture;
  co_await fixture.seed({std::string(ASTRA), std::string(SOL)});
  const auto failing = buildDelayedReasoningFrames(ASTRA, "resp_astra_precommit_failover", true);
  std::string failingBody;
  for (const std::string& frame : failing.frames) failingBody += frame;
  FakeUpstream upstream([&failingBody](const std::string& model, const json::object&) {
    if (model == ASTRA) return rt::Response(failingBody, {.headers = rt::Headers{{"content-type", "text/event-stream"}}});
    if (model == SOL) return servedSse(model);
    return rt::Response("unexpected model", {.status = 400});
  });
  const rt::GlobalFetchOverride fetch(upstream.fetch);

  auto context = paid_context("orchestrator-ios-precommit-failover");
  auto response = co_await uos::responses_handler::handleResponses(request("orchestrator-ios-precommit-failover", "high"), &context);
  EXPECT_EQ(response.status(), 200);
  EXPECT_EQ(response.headers().get("x-uos-orchestrator-served"), std::optional<std::string>(std::string(SOL)));
  EXPECT_EQ(response.headers().get("x-uos-orchestrator-attempts"), std::optional<std::string>(std::string(ASTRA) + ":stream," + std::string(SOL) + ":served"));
  EXPECT_EQ(upstream.models, (std::vector<std::string>{std::string(ASTRA), std::string(SOL)}));
  const std::string text = co_await response.text();
  EXPECT(text.find("SOL_SERVED") != std::string::npos);
  EXPECT(text.find("resp_astra_precommit_failover") == std::string::npos);
  EXPECT(text.find("response.reasoning_summary_text.delta") == std::string::npos);
  EXPECT(text.find("response.completed") != std::string::npos);
  EXPECT(upstream.paid.empty());
  co_await rt::sleep(1);
}

ASYNC_TEST("ordinary responses control: 1000 reasoning summary deltas stream before delayed visible output") {
  Fixture fixture;
  co_await fixture.seed({std::string(ASTRA), std::string(SOL)});
  const auto scripted = buildDelayedReasoningFrames(ASTRA, "resp_ios_stall");
  auto state = std::make_shared<ScriptedSse>();
  state->frames = scripted.frames;
  state->semanticIndex = scripted.semanticIndex;
  state->postSemanticIndex = scripted.postSemanticIndex;
  state->delayedFrom = 3;
  state->delayedTo = 3 + scripted.reasoningDeltaCount;
  state->delayedMs = 1;
  FakeUpstream upstream([state](const std::string& model, const json::object&) {
    if (model == ASTRA) return rt::Response(rt::BodyInit{scriptedSseStream(state)}, {.headers = rt::Headers{{"content-type", "text/event-stream"}}});
    return rt::Response("unexpected model", {.status = 400});
  });
  const rt::GlobalFetchOverride fetch(upstream.fetch);

  auto context = paid_context("ios-stall-direct-control");
  context.paidFallbackEnabled = false;
  auto responseResolvers = rt::withResolvers<rt::Response>();
  rt::spawn(rt::async([&context, responseResolvers, req = request("ios-stall-direct-control", "high", true, std::string(ASTRA))]() mutable -> rt::Task<void> {
    try {
      responseResolvers.resolve(co_await uos::responses_handler::handleResponses(std::move(req), &context));
    } catch (...) {
      responseResolvers.reject(std::current_exception());
    }
  }));

  rt::Response response = co_await responseResolvers.promise.wait();
  const double responseResolvedAt = rt::performanceNow();
  EXPECT_EQ(response.status(), 200);
  EXPECT_EQ(upstream.models, (std::vector<std::string>{std::string(ASTRA)}));
  EXPECT(upstream.paid.empty());
  EXPECT(!response.headers().get("x-uos-orchestrator-served").has_value());
  EXPECT(!state->semanticReached);
  EXPECT(responseResolvedAt < 100.0);

  auto body = response.body();
  ASSERT(body.has_value());
  auto iterator = uos::responses_stream::readResponsesStream(*body);
  std::vector<ResponsesEvent> events;
  for (std::size_t index = 0; index < scripted.precommitEvents; ++index) {
    ScriptedNext next = co_await iterator.next();
    ASSERT(!next.done && next.value.has_value());
    events.push_back(std::move(*next.value));
  }
  EXPECT_EQ(events.size(), scripted.precommitEvents);
  EXPECT_EQ(state->pulled, scripted.precommitEvents);
  // The reader may prefetch the gated semantic frame to fill its queue; no semantic event is delivered before the gate opens.

  rt::Promise<ScriptedNext> pendingNext(iterator.next());
  co_await state->semanticHit.promise.wait();
  const double semanticGateHitAt = rt::performanceNow();
  EXPECT(state->semanticReached);
  EXPECT(semanticGateHitAt >= 1000.0);
  EXPECT(semanticGateHitAt > responseResolvedAt);
  EXPECT(pendingNext.pending());
  state->semanticGate.resolve();
  ScriptedNext semantic = co_await pendingNext.wait();
  ASSERT(!semantic.done && semantic.value.has_value());
  EXPECT_EQ(semantic.value->type, std::string("response.output_text.delta"));
  EXPECT_EQ(rt::getString(semantic.value->value, "delta"), std::optional<std::string_view>("VISIBLE"));
  events.push_back(std::move(*semantic.value));

  rt::Promise<ScriptedNext> pendingTail(iterator.next());
  co_await state->postSemanticHit.promise.wait();
  EXPECT(pendingTail.pending());
  state->postSemanticGate.resolve();
  ScriptedNext firstTail = co_await pendingTail.wait();
  ASSERT(!firstTail.done && firstTail.value.has_value());
  events.push_back(std::move(*firstTail.value));
  while (events.size() < scripted.totalEvents) {
    ScriptedNext next = co_await iterator.next();
    ASSERT(!next.done && next.value.has_value());
    events.push_back(std::move(*next.value));
  }
  ScriptedNext end = co_await iterator.next();
  EXPECT(end.done);
  verifyDelayedReasoningEvents(events, scripted, ASTRA, "resp_ios_stall", false);
  co_await rt::sleep(1);
}


namespace {
  struct SimpleSse {
    std::string body;
    double sequence = 0;
    void add(std::string_view type, json::object fields, bool numbered = true) {
      fields["type"] = std::string(type);
      if (numbered) fields["sequence_number"] = rt::makeNumber(sequence++);
      body += "data: " + rt::jsonStringify(json::value(fields)) + "\n\n";
    }
  };

  json::object reasoningDeltaFields(std::string_view responseId, std::string_view delta, std::string_view itemId = "rs_1", double summaryIndex = 0,
                                    std::optional<json::object> extension = std::nullopt) {
    json::object fields{{"response_id", std::string(responseId)},
                        {"item_id", std::string(itemId)},
                        {"output_index", rt::makeNumber(0.0)},
                        {"summary_index", rt::makeNumber(summaryIndex)},
                        {"delta", std::string(delta)}};
    if (extension) rt::objectDefine(fields, "extra", json::value(std::move(*extension)));
    return fields;
  }

  rt::Task<void> collectOrchestratorSse(Fixture& fixture, std::string requestId, std::string sse, std::vector<ResponsesEvent>& events) {
    co_await fixture.seed({std::string(ASTRA)});
    FakeUpstream upstream([&sse](const std::string& model, const json::object&) {
      if (model == ASTRA) return rt::Response(sse, {.headers = rt::Headers{{"content-type", "text/event-stream"}}});
      return rt::Response("unexpected model", {.status = 400});
    });
    const rt::GlobalFetchOverride fetch(upstream.fetch);
    auto context = paid_context(requestId);
    rt::Response response = co_await uos::responses_handler::handleResponses(request(requestId, "high"), &context);
    ASSERT_EQ(response.status(), 200);
    auto body = response.body();
    ASSERT(body.has_value());
    auto iterator = uos::responses_stream::readResponsesStream(*body);
    for (;;) {
      ScriptedNext next = co_await iterator.next();
      if (next.done) break;
      ASSERT(next.value.has_value());
      events.push_back(std::move(*next.value));
    }
  }

}

ASYNC_TEST("orchestrator handler: coalesced reasoning replay stays bounded to 8KiB") {
  Fixture fixture;
  const std::string id = "resp_replay_bound";
  SimpleSse sse;
  sse.add("response.created", json::object{{"response", json::object{{"id", id}, {"object", "response"}, {"model", std::string(ASTRA)}}}});
  sse.add("response.output_item.added", json::object{{"response_id", id}, {"output_index", 0},
      {"item", json::object{{"id", "rs_1"}, {"type", "reasoning"}, {"summary", json::array{}}}}});
  sse.add("response.reasoning_summary_part.added", json::object{{"response_id", id}, {"item_id", "rs_1"}, {"output_index", 0},
      {"summary_index", 0}, {"part", json::object{{"type", "summary_text"}, {"text", ""}}}});
  const std::string first(4096, 'a');
  const std::string second(4096, 'b');
  const std::string oversized(8193, 'd');
  sse.add("response.reasoning_summary_text.delta", reasoningDeltaFields(id, first));
  sse.add("response.reasoning_summary_text.delta", reasoningDeltaFields(id, second));
  sse.add("response.reasoning_summary_text.delta", reasoningDeltaFields(id, "c"));
  sse.add("response.reasoning_summary_text.delta", reasoningDeltaFields(id, oversized));
  sse.add("response.reasoning_summary_text.delta", reasoningDeltaFields(id, "e"));
  sse.add("response.output_text.delta", json::object{{"response_id", id}, {"item_id", "msg_1"}, {"output_index", 1},
      {"content_index", 0}, {"delta", "OK"}});
  sse.add("response.completed", json::object{{"response", json::object{{"id", id}, {"object", "response"}, {"status", "completed"},
      {"model", std::string(ASTRA)}, {"output", json::array{}}}}});

  std::vector<ResponsesEvent> events;
  co_await collectOrchestratorSse(fixture, "orchestrator-replay-bound", std::move(sse.body), events);
  std::vector<std::string> deltas;
  for (std::size_t index = 0; index < events.size(); ++index) {
    EXPECT_EQ(rt::getNumber(events[index].value, "sequence_number"), std::optional<double>(static_cast<double>(index)));
    if (events[index].type == "response.reasoning_summary_text.delta")
      deltas.emplace_back(rt::getString(events[index].value, "delta").value_or(""));
  }
  ASSERT_EQ(deltas.size(), std::size_t{4});
  EXPECT_EQ(deltas[0], first + second);
  EXPECT_EQ(deltas[1], std::string("c"));
  EXPECT_EQ(deltas[2], oversized);
  EXPECT_EQ(deltas[3], std::string("e"));
  EXPECT_EQ(events.back().type, std::string("response.completed"));
  co_await rt::sleep(1);
}

ASYNC_TEST("orchestrator handler: reasoning replay coalesces only contiguous identical chunks") {
  Fixture fixture;
  const std::string id = "resp_replay_negative";
  SimpleSse sse;
  sse.add("response.created", json::object{{"response", json::object{{"id", id}, {"object", "response"}, {"model", std::string(ASTRA)}}}});
  sse.add("response.output_item.added", json::object{{"response_id", id}, {"output_index", 0},
      {"item", json::object{{"id", "rs_1"}, {"type", "reasoning"}, {"summary", json::array{}}}}});
  sse.add("response.reasoning_summary_part.added", json::object{{"response_id", id}, {"item_id", "rs_1"}, {"output_index", 0},
      {"summary_index", 0}, {"part", json::object{{"type", "summary_text"}, {"text", ""}}}});
  const json::object groupOne{{"group", 1}};
  const json::object groupTwo{{"group", 2}};
  sse.add("response.reasoning_summary_text.delta", reasoningDeltaFields(id, "A", "rs_1", 0, groupOne));
  sse.add("response.reasoning_summary_text.delta", reasoningDeltaFields(id, "B", "rs_1", 0, groupOne));
  sse.add("response.reasoning_summary_text.delta", reasoningDeltaFields(id, "C", "rs_1", 0, groupTwo));
  sse.add("response.reasoning_summary_text.delta", reasoningDeltaFields(id, "D", "rs_1", 0, groupTwo));
  sse.add("response.reasoning_summary_text.delta", reasoningDeltaFields(id, "E", "rs_2", 0, groupOne));
  sse.add("response.reasoning_summary_text.delta", reasoningDeltaFields(id, "F", "rs_2", 0, groupOne));
  sse.add("response.reasoning_summary_text.delta", reasoningDeltaFields(id, "G", "rs_1", 1));
  sse.add("response.reasoning_summary_text.delta", reasoningDeltaFields(id, "H", "rs_1", 1));
  sse.add("response.reasoning_summary_text.delta", reasoningDeltaFields(id, "I", "rs_1", 0), false);
  sse.add("response.reasoning_summary_text.delta", reasoningDeltaFields(id, "J", "rs_1", 0), false);
  sse.add("response.reasoning_summary_text.delta", reasoningDeltaFields(id, ""));
  sse.add("response.reasoning_summary_text.delta", reasoningDeltaFields(id, ""));
  sse.add("response.reasoning_summary_text.delta", reasoningDeltaFields(id, "K"));
  sse.add("response.reasoning_summary_text.delta", reasoningDeltaFields(id, "L"));
  sse.add("response.reasoning_summary_part.done", json::object{{"response_id", id}, {"item_id", "rs_1"}, {"output_index", 0},
      {"summary_index", 0}, {"part", json::object{{"type", "summary_text"}, {"text", "KL"}}}});
  sse.add("response.reasoning_summary_text.delta", reasoningDeltaFields(id, "M"));
  sse.add("response.reasoning_summary_text.delta", reasoningDeltaFields(id, "N"));
  sse.add("response.output_text.delta", json::object{{"response_id", id}, {"item_id", "msg_1"}, {"output_index", 1},
      {"content_index", 0}, {"delta", "OK"}});
  sse.add("response.completed", json::object{{"response", json::object{{"id", id}, {"object", "response"}, {"status", "completed"},
      {"model", std::string(ASTRA)}, {"output", json::array{}}}}});

  std::vector<ResponsesEvent> events;
  co_await collectOrchestratorSse(fixture, "orchestrator-replay-negative", std::move(sse.body), events);
  std::vector<std::string> tokens;
  double expectedSequence = 0;
  std::size_t numbered = 0;
  for (const ResponsesEvent& event : events) {
    if (event.type == "response.reasoning_summary_text.delta") {
      const std::string delta(rt::getString(event.value, "delta").value_or(""));
      tokens.push_back("delta:" + delta);
      if (delta == "IJ") EXPECT(!rt::hasOwn(event.value, "sequence_number"));
      if (delta == "AB") EXPECT(rt::getObject(event.value, "extra") && rt::getNumber(*rt::getObject(event.value, "extra"), "group") == std::optional<double>(1));
      if (delta == "CD") EXPECT(rt::getObject(event.value, "extra") && rt::getNumber(*rt::getObject(event.value, "extra"), "group") == std::optional<double>(2));
    }
    if (event.type == "response.reasoning_summary_part.done") tokens.emplace_back("part.done");
    if (rt::hasOwn(event.value, "sequence_number")) {
      EXPECT_EQ(rt::getNumber(event.value, "sequence_number"), std::optional<double>(expectedSequence));
      expectedSequence += 1;
      numbered += 1;
    }
  }
  const std::vector<std::string> expected{"delta:AB", "delta:CD", "delta:EF", "delta:GH", "delta:IJ", "delta:", "delta:", "delta:KL", "part.done", "delta:MN"};
  EXPECT_EQ(tokens, expected);
  EXPECT_EQ(numbered, std::size_t{14});
  EXPECT_EQ(events.back().type, std::string("response.completed"));
  co_await rt::sleep(1);
}


namespace {
  rt::Task<std::vector<ResponsesEvent>> collectResponsesEvents(rt::Response response) {
    const std::optional<rt::ByteStream> body = response.body();
    ASSERT(body.has_value());
    auto iterator = uos::responses_stream::readResponsesStream(*body);
    std::vector<ResponsesEvent> events;
    for (;;) {
      ScriptedNext next = co_await iterator.next();
      if (next.done) break;
      ASSERT(next.value.has_value());
      events.push_back(std::move(*next.value));
    }
    co_return events;
  }
}

ASYNC_TEST("orchestrator handler: real Claude translated thinking delta frames coalesce after response id inheritance") {
  constexpr std::string_view CLAUDE_MODEL = "claude-fable-5-2";
  constexpr std::string_view CLAUDE_RESPONSE_ID = "resp_msgclaudethink";
  constexpr std::size_t THINKING_DELTAS = 64;

  std::vector<std::string> chunks;
  chunks.reserve(THINKING_DELTAS);
  for (std::size_t index = 0; index < THINKING_DELTAS; ++index) {
    if (index == 0) chunks.emplace_back("思考é");
    else if (index + 1 == THINKING_DELTAS) chunks.emplace_back("🧠 end");
    else chunks.emplace_back("思" + std::to_string(index) + "é ");
  }
  std::string expectedReasoning;
  for (const std::string& chunk : chunks) expectedReasoning += chunk;
  const std::string visibleText = "VISIBLE_ANSWER";

  std::string anthropicSse;
  const auto emit = [&anthropicSse](std::string_view type, json::object fields) {
    fields["type"] = std::string(type);
    anthropicSse += "event: " + std::string(type) + "\ndata: " + rt::jsonStringify(json::value(fields)) + "\n\n";
  };
  emit("message_start", json::object{{"message", json::object{{"id", "msg_claude_think"}, {"type", "message"}, {"role", "assistant"},
      {"model", std::string(CLAUDE_MODEL)}, {"content", json::array{}},
      {"usage", json::object{{"input_tokens", 15}, {"output_tokens", 0}}}}}});
  emit("content_block_start", json::object{{"index", 0}, {"content_block", json::object{{"type", "thinking"}, {"thinking", ""}}}});
  for (const std::string& chunk : chunks)
    emit("content_block_delta", json::object{{"index", 0}, {"delta", json::object{{"type", "thinking_delta"}, {"thinking", chunk}}}});
  emit("content_block_stop", json::object{{"index", 0}});
  emit("content_block_start", json::object{{"index", 1}, {"content_block", json::object{{"type", "text"}, {"text", ""}}}});
  emit("content_block_delta", json::object{{"index", 1}, {"delta", json::object{{"type", "text_delta"}, {"text", "VISIBLE_"}}}});
  emit("content_block_delta", json::object{{"index", 1}, {"delta", json::object{{"type", "text_delta"}, {"text", "ANSWER"}}}});
  emit("content_block_stop", json::object{{"index", 1}});
  emit("message_delta", json::object{{"delta", json::object{{"stop_reason", "end_turn"}, {"stop_sequence", nullptr}}}, {"usage", json::object{{"output_tokens", 42}}}});
  emit("message_stop", json::object{});

  // Observe the real translator output before the orchestrator replay coalesces it.
  uos::provider::anthropic_responses::AnthropicResponsesOptions probeOptions;
  probeOptions.model = std::string(CLAUDE_MODEL);
  rt::Response probeInput(anthropicSse, {.headers = rt::Headers{{"content-type", "text/event-stream"}}});
  const rt::Response translated = co_await uos::provider::anthropic_responses::normalizeAnthropicResponsesResponse(std::move(probeInput), std::move(probeOptions));
  const std::vector<ResponsesEvent> translatedEvents = co_await collectResponsesEvents(translated);
  std::size_t reasoningDeltasBefore = 0;
  std::size_t reasoningDeltasWithResponseId = 0;
  std::string translatedReasoning;
  for (const ResponsesEvent& event : translatedEvents) {
    if (event.type == "response.created") {
      const auto* responseValue = rt::getObject(event.value, "response");
      ASSERT(responseValue);
      EXPECT_EQ(rt::getString(*responseValue, "id"), std::optional<std::string_view>(CLAUDE_RESPONSE_ID));
    }
    if (event.type != "response.reasoning_summary_text.delta") continue;
    ++reasoningDeltasBefore;
    if (rt::hasOwn(event.value, "response_id")) ++reasoningDeltasWithResponseId;
    translatedReasoning += rt::getString(event.value, "delta").value_or("");
  }
  EXPECT_EQ(reasoningDeltasBefore, THINKING_DELTAS);
  EXPECT_EQ(reasoningDeltasWithResponseId, std::size_t{0});
  EXPECT_EQ(translatedReasoning, expectedReasoning);

  // Replay the same Anthropic Messages SSE through the real Claude Code provider and orchestrator.
  Fixture fixture;
  co_await fixture.seed({std::string(ASTRA)}, false, true);
  FakeUpstream upstream([](const std::string& model, const json::object&) {
    if (model == ASTRA) return servedSse(model);
    return rt::Response("unexpected model", {.status = 400});
  });
  upstream.claude_models = {std::string(CLAUDE_MODEL), "claude-opus-5-5"};
  int claudeCalls = 0;
  upstream.claude_handler = [&](const json::object& body) {
    ++claudeCalls;
    EXPECT_EQ(rt::getString(body, "model"), std::optional<std::string_view>(CLAUDE_MODEL));
    return rt::Response(anthropicSse, {.headers = rt::Headers{{"content-type", "text/event-stream"}}});
  };
  const rt::GlobalFetchOverride fetch(upstream.fetch);
  auto context = paid_context("orchestrator-claude-thinking");
  const rt::Response response = co_await uos::responses_handler::handleResponses(request("orchestrator-claude-thinking", "high"), &context);
  ASSERT_EQ(response.status(), 200);
  EXPECT_EQ(response.headers().get("x-uos-orchestrator-served"), std::optional<std::string>(std::string(CLAUDE_MODEL)));
  EXPECT_EQ(response.headers().get("x-uos-orchestrator-attempts"), std::optional<std::string>(std::string(CLAUDE_MODEL) + ":served"));
  EXPECT_EQ(claudeCalls, 1);
  EXPECT(upstream.models.empty());
  EXPECT(upstream.paid.empty());

  const std::vector<ResponsesEvent> events = co_await collectResponsesEvents(response);
  std::size_t reasoningDeltasAfter = 0;
  std::size_t visibleDeltas = 0;
  std::size_t terminals = 0;
  std::string mergedReasoning;
  std::string visible;
  std::optional<std::string_view> createdId;
  std::optional<std::string_view> completedId;
  for (std::size_t index = 0; index < events.size(); ++index) {
    const ResponsesEvent& event = events[index];
    EXPECT_EQ(rt::getNumber(event.value, "sequence_number"), std::optional<double>(static_cast<double>(index)));
    if (event.type == "response.created") {
      const auto* responseValue = rt::getObject(event.value, "response");
      ASSERT(responseValue);
      createdId = rt::getString(*responseValue, "id");
    }
    if (event.type == "response.reasoning_summary_text.delta") {
      ++reasoningDeltasAfter;
      mergedReasoning += rt::getString(event.value, "delta").value_or("");
      EXPECT(!rt::hasOwn(event.value, "response_id"));
      EXPECT_EQ(rt::getString(event.value, "item_id"), std::optional<std::string_view>("rs_resp_msgclaudethink_0"));
      EXPECT_EQ(rt::getNumber(event.value, "output_index"), std::optional<double>(0));
      EXPECT_EQ(rt::getNumber(event.value, "summary_index"), std::optional<double>(0));
    }
    if (event.type == "response.reasoning_summary_text.done")
      EXPECT_EQ(rt::getString(event.value, "text"), std::optional<std::string_view>(expectedReasoning));
    if (event.type == "response.output_text.delta") {
      ++visibleDeltas;
      visible += rt::getString(event.value, "delta").value_or("");
    }
    if (event.type == "response.output_text.done")
      EXPECT_EQ(rt::getString(event.value, "text"), std::optional<std::string_view>(visibleText));
    if (event.terminal) {
      ++terminals;
      EXPECT_EQ(event.type, std::string("response.completed"));
      EXPECT_EQ(index + 1, events.size());
      const auto* responseValue = rt::getObject(event.value, "response");
      ASSERT(responseValue);
      completedId = rt::getString(*responseValue, "id");
      EXPECT_EQ(rt::getString(*responseValue, "status"), std::optional<std::string_view>("completed"));
      EXPECT_EQ(rt::getString(*responseValue, "model"), std::optional<std::string_view>(CLAUDE_MODEL));
      const auto* output = rt::getArray(*responseValue, "output");
      ASSERT(output);
      ASSERT_EQ(output->size(), std::size_t{2});
      const auto* summary = rt::getArray((*output)[0], "summary");
      ASSERT(summary);
      ASSERT_EQ(summary->size(), std::size_t{1});
      EXPECT_EQ(rt::getString((*summary)[0], "text"), std::optional<std::string_view>(expectedReasoning));
      const auto* content = rt::getArray((*output)[1], "content");
      ASSERT(content);
      ASSERT_EQ(content->size(), std::size_t{1});
      EXPECT_EQ(rt::getString((*content)[0], "text"), std::optional<std::string_view>(visibleText));
    }
  }
  EXPECT_EQ(events.size(), std::size_t{17});
  EXPECT_EQ(reasoningDeltasBefore, std::size_t{64});
  EXPECT_EQ(reasoningDeltasAfter, std::size_t{1});
  EXPECT_EQ(mergedReasoning, expectedReasoning);
  EXPECT_EQ(visibleDeltas, std::size_t{2});
  EXPECT_EQ(visible, visibleText);
  EXPECT_EQ(terminals, std::size_t{1});
  EXPECT_EQ(createdId, std::optional<std::string_view>(CLAUDE_RESPONSE_ID));
  EXPECT_EQ(completedId, std::optional<std::string_view>(CLAUDE_RESPONSE_ID));
  co_await rt::sleep(1);
}

ASYNC_TEST("orchestrator handler: family-latest aliases dispatch exact IDs and never use paid fallback") {
  Fixture fixture;
  co_await fixture.seed({"gpt-6.10-astra", "gpt-6.10-sol", "gpt-6.10-astra-preview"});
  co_await fixture.setWhitelist(std::vector<std::string>{"gpt-6.10-astra", "gpt-6.10-sol"});
  bool failAll = false;
  FakeUpstream upstream([&](const std::string& model, const json::object&) {
    if (failAll) return rateLimited();
    if (model == "gpt-6.10-astra" || model == "gpt-6.10-sol") return servedSse(model);
    return rt::Response("unexpected model", {.status = 400});
  });
  const rt::GlobalFetchOverride fetch(upstream.fetch);

  const auto responseBody = [](std::string model, std::string effort) {
    return json::object{{"model", std::move(model)}, {"input", std::string(PROMPT_SENTINEL)}, {"stream", true},
                        {"prompt_cache_key", "family-alias-responses"}, {"reasoning", json::object{{"effort", std::move(effort)}}}};
  };
  const auto makeResponseRequest = [&](std::string model) {
    const auto body = responseBody(std::move(model), "ultra");
    return rt::Request("https://ai.ubq.fi/v1/responses", {.method = "POST", .headers = rt::Headers{{"content-type", "application/json"}}, .body = rt::jsonStringify(body)});
  };
  auto context = paid_context("family-alias-responses");
  {
    auto response = co_await uos::responses_handler::handleResponses(makeResponseRequest("ubiquity/astra-latest"), &context);
    EXPECT_EQ(response.status(), 200);
    EXPECT_EQ(upstream.models, (std::vector<std::string>{"gpt-6.10-astra"}));
    EXPECT(upstream.paid.empty());
    co_await response.text();
  }
  failAll = true;
  {
    auto response = co_await uos::responses_handler::handleResponses(makeResponseRequest("ubiquity/astra-latest"), &context);
    EXPECT_EQ(response.status(), 429);
    EXPECT_EQ(upstream.models, (std::vector<std::string>{"gpt-6.10-astra", "gpt-6.10-astra"}));
    EXPECT(upstream.paid.empty());
    co_await response.text();
  }
  failAll = false;
  {
    const json::object chatBody{{"model", "ubiquity/sol-latest"}, {"messages", json::array{json::object{{"role", "user"}, {"content", "hello"}}}},
                                {"stream", true}, {"prompt_cache_key", "family-alias-chat"}, {"reasoning_effort", "high"}};
    const rt::Request chatRequest("https://ai.ubq.fi/v1/chat/completions",
                                  {.method = "POST", .headers = rt::Headers{{"content-type", "application/json"}}, .body = rt::jsonStringify(chatBody)});
    auto chatContext = paid_context("family-alias-chat");
    auto response = co_await uos::chat::envelope::handleChatCompletions(chatRequest, &chatContext);
    EXPECT_EQ(response.status(), 200);
    EXPECT_EQ(upstream.models.back(), std::string("gpt-6.10-sol"));
    EXPECT(upstream.paid.empty());
    const auto text = co_await response.text();
    EXPECT(text.find("SOL_SERVED") != std::string::npos);
  }
  const auto beforeResolved = upstream.models.size();
  co_await fixture.setWhitelist(std::vector<std::string>{"ubiquity/astra-latest", "gpt-6.9-astra"});
  {
    auto response = co_await uos::responses_handler::handleResponses(makeResponseRequest("ubiquity/astra-latest"), &context);
    EXPECT_EQ(response.status(), 200);
    EXPECT_EQ(upstream.models.size(), beforeResolved + 1);
    EXPECT_EQ(upstream.models.back(), std::string("gpt-6.10-astra"));
    EXPECT(upstream.paid.empty());
    co_await response.text();
  }
  co_await rt::sleep(1);
}

ASYNC_TEST("orchestrator handler: dynamic resolution keeps pins, update fallback and exact whitelist denial") {
  Fixture fixture;
  co_await fixture.seed({"gpt-6.9-astra", "gpt-6.10-astra", "gpt-6.10-sol", "gpt-6-luna"});
  co_await fixture.setWhitelist(std::vector<std::string>{"gpt-6.10-astra", "gpt-6.10-sol", "gpt-6-luna"});
  FakeUpstream upstream([](const std::string&, const json::object&) { return rt::Response("must not fetch", {.status = 500}); });
  const rt::GlobalFetchOverride fetch(upstream.fetch);

  std::vector<std::string> dispatched;
  bool failAstra = true;
  bool failSol = false;
  orchestrator::OrchestratorOptions options;
  options.dispatch = [&](rt::Request, const orchestrator::CandidateDefinition&, std::string model, json::object,
                         const uos::openai_telemetry::UsageContext*) -> rt::Task<rt::Response> {
    dispatched.push_back(model);
    if (model == "gpt-6.10-astra" && failAstra) co_return rateLimited();
    if (model == "gpt-6.11-sol" && failSol) co_return rateLimited();
    co_return servedSse(model);
  };
  const auto bodyFor = [&](std::string key) {
    return json::object{{"model", "ubiquity/orchestrator"}, {"input", std::string(PROMPT_SENTINEL)}, {"stream", true},
                        {"prompt_cache_key", std::move(key)}, {"reasoning", json::object{{"effort", "high"}}}};
  };
  const auto requestFor = [&](const json::object& body) {
    return rt::Request("https://ai.ubq.fi/v1/responses", {.method = "POST", .headers = rt::Headers{{"content-type", "application/json"}}, .body = rt::jsonStringify(body)});
  };
  auto context = paid_context("dynamic-order");
  context.responseTelemetry = std::make_shared<uos::openai_telemetry::ResponseTelemetryState>();
  {
    auto body = bodyFor("dynamic-pin");
    auto response = co_await orchestrator::handleOrchestratorResponses(requestFor(body), body, &context, options);
    EXPECT_EQ(response.status(), 200);
    EXPECT_EQ(response.headers().get("x-uos-orchestrator-served"), std::optional<std::string>("gpt-6.10-sol"));
    EXPECT_EQ(dispatched, (std::vector<std::string>{"gpt-6.10-astra", "gpt-6.10-sol"}));
    co_await response.text();
  }
  failAstra = false;
  {
    auto body = bodyFor("dynamic-pin");
    auto response = co_await orchestrator::handleOrchestratorResponses(requestFor(body), body, &context, options);
    EXPECT_EQ(response.status(), 200);
    EXPECT_EQ(response.headers().get("x-uos-orchestrator-served"), std::optional<std::string>("gpt-6.10-sol"));
    EXPECT_EQ(dispatched, (std::vector<std::string>{"gpt-6.10-astra", "gpt-6.10-sol", "gpt-6.10-sol"}));
    co_await response.text();
  }
  co_await fixture.seed({"gpt-6.10-astra", "gpt-6.11-sol", "gpt-6-luna"});
  co_await fixture.setWhitelist(std::vector<std::string>{"gpt-6.10-astra", "gpt-6.11-sol", "gpt-6-luna"});
  uos::runtime_config::resetRuntimeConfigCacheForTest();
  availability::resetCodexAccountModelsCacheForTest();
  selection::resetProviderSelectionCacheForTest();
  auto deletingHealth = fixture.store->delete_(rt::KvKey{"uos_ai", "orchestrator_model_health", "v1"});
  co_await std::move(deletingHealth);
  failAstra = true;
  failSol = true;
  {
    auto body = bodyFor("dynamic-pin");
    auto response = co_await orchestrator::handleOrchestratorResponses(requestFor(body), body, &context, options);
    EXPECT_EQ(response.status(), 200);
    EXPECT_EQ(response.headers().get("x-uos-orchestrator-served"), std::optional<std::string>("gpt-6-luna"));
    ASSERT_EQ(dispatched.size(), std::size_t{6});
    EXPECT_EQ(dispatched[3], "gpt-6.10-astra");
    EXPECT_EQ(dispatched[4], "gpt-6.11-sol");
    EXPECT_EQ(dispatched[5], "gpt-6-luna");
    EXPECT(std::find(dispatched.begin() + 3, dispatched.end(), "gpt-6.10-sol") == dispatched.end());
    ASSERT(context.responseTelemetry && context.responseTelemetry->orchestratorDecision);
    EXPECT_EQ(context.responseTelemetry->orchestratorDecision->pinState, std::string("not_in_plan"));
    co_await response.text();
  }
  auto deletingCooldowns = fixture.store->delete_(rt::KvKey{"uos_ai", "orchestrator_model_health", "v1"});
  co_await std::move(deletingCooldowns);
  failAstra = false;
  failSol = false;
  co_await fixture.setWhitelist(std::vector<std::string>{"ubiquity/sol-latest", "gpt-6.10-sol"});
  {
    auto body = bodyFor("dynamic-whitelist-ignored");
    auto response = co_await orchestrator::handleOrchestratorResponses(requestFor(body), body, &context, options);
    EXPECT_EQ(response.status(), 200);
    EXPECT_EQ(response.headers().get("x-uos-orchestrator-served"), std::optional<std::string>("gpt-6.10-astra"));
    EXPECT_EQ(dispatched.back(), std::string("gpt-6.10-astra"));
    co_await response.text();
  }
  co_await rt::sleep(1);
}

ASYNC_TEST("orchestrator handler: dynamic candidates keep an eligible old pin and select approved older versions") {
  Fixture fixture;
  co_await fixture.seed({"gpt-6.10-astra", "gpt-6.10-sol"});
  co_await fixture.setWhitelist(std::vector<std::string>{"gpt-6.10-astra", "gpt-6.10-sol"});
  FakeUpstream upstream([](const std::string& model, const json::object&) { return servedSse(model); });
  const rt::GlobalFetchOverride fetch(upstream.fetch);

  auto firstContext = paid_context("orchestrator-family-pin-first");
  auto first = co_await uos::responses_handler::handleResponses(request("orchestrator-family-pin", "high"), &firstContext);
  EXPECT_EQ(first.status(), 200);
  EXPECT_EQ(first.headers().get("x-uos-orchestrator-served"), std::optional<std::string>("gpt-6.10-astra"));
  co_await first.text();

  co_await fixture.seed({"gpt-6.10-astra", "gpt-6.11-astra", "gpt-6.10-sol", "gpt-6.11-sol"});
  co_await fixture.setWhitelist(std::vector<std::string>{"gpt-6.10-astra", "gpt-6.11-astra", "gpt-6.10-sol", "gpt-6.11-sol"});
  uos::runtime_config::resetRuntimeConfigCacheForTest();
  availability::resetCodexAccountModelsCacheForTest();
  selection::resetProviderSelectionCacheForTest();
  uos::codex::auth::resetCodexAuthCacheForTest();

  auto secondContext = paid_context("orchestrator-family-pin-second");
  auto second = co_await uos::responses_handler::handleResponses(request("orchestrator-family-pin", "high"), &secondContext);
  EXPECT_EQ(second.status(), 200);
  EXPECT_EQ(second.headers().get("x-uos-orchestrator-served"), std::optional<std::string>("gpt-6.10-astra"));
  const auto secondTelemetry = uos::openai_telemetry::getResponseTelemetry(second);
  ASSERT(secondTelemetry && secondTelemetry->orchestratorDecision);
  EXPECT(secondTelemetry->orchestratorDecision->pinState != "not_in_plan");
  EXPECT_EQ(secondTelemetry->orchestratorDecision->servedModel, std::optional<std::string>("gpt-6.10-astra"));
  co_await second.text();

  co_await rewriteCodexSnapshot(fixture, [](json::array& models) {
    auto& old = models.front().as_object();
    old["context_window"] = 500;
    old["max_context_window"] = 500;
  });
  std::string longInput;
  for (int i = 0; i < 600; ++i) longInput += " hello";
  const json::object body{{"model", orchestrator::MODEL_ID}, {"input", std::move(longInput)}, {"stream", true},
                          {"prompt_cache_key", "orchestrator-family-pin"}};
  const rt::Request largeRequest("https://ai.ubq.fi/v1/responses",
    {.method = "POST", .headers = rt::Headers{{"content-type", "application/json"}}, .body = rt::jsonStringify(body)});
  auto largeContext = paid_context("orchestrator-family-pin-long");
  const auto large = co_await uos::responses_handler::handleResponses(largeRequest, &largeContext);
  ASSERT_EQ(large.status(), 200);
  EXPECT_EQ(large.headers().get("x-uos-orchestrator-served"), std::optional<std::string>("gpt-6.11-astra"));
  const auto largeTelemetry = uos::openai_telemetry::getResponseTelemetry(large);
  ASSERT(largeTelemetry && largeTelemetry->orchestratorDecision);
  EXPECT_EQ(largeTelemetry->orchestratorDecision->candidates[0].model, std::string("gpt-6.10-astra"));
  EXPECT_EQ(largeTelemetry->orchestratorDecision->candidates[0].outcome, std::string("skipped"));
  EXPECT_EQ(largeTelemetry->orchestratorDecision->candidates[0].reason, std::string("context_window"));
  EXPECT_EQ(orchestrator::conversationPin("orchestrator-family-pin", rt::dateNow()), std::optional<std::string>("gpt-6.10-astra"));
  co_await large.text();

  auto freshContext = paid_context("orchestrator-family-pin-fresh");
  auto fresh = co_await uos::responses_handler::handleResponses(request("orchestrator-family-pin-fresh", "high"), &freshContext);
  EXPECT_EQ(fresh.status(), 200);
  EXPECT_EQ(fresh.headers().get("x-uos-orchestrator-served"), std::optional<std::string>("gpt-6.11-astra"));
  co_await fresh.text();

  // A concrete-only whitelist no longer pins the picker to an older version;
  // fresh conversations resolve the newest eligible live catalog version.
  co_await fixture.setWhitelist(std::vector<std::string>{"gpt-6.10-astra"});
  auto newerContext = paid_context("orchestrator-family-pin-newer");
  auto newer = co_await uos::responses_handler::handleResponses(request("orchestrator-family-pin-newer", "high"), &newerContext);
  EXPECT_EQ(newer.status(), 200);
  EXPECT_EQ(newer.headers().get("x-uos-orchestrator-served"), std::optional<std::string>("gpt-6.11-astra"));
  co_await newer.text();

  // Once the pinned exact model disappears from the catalog, the stale pin
  // cannot reintroduce it; the same conversation advances to the live newest.
  co_await fixture.seed({"gpt-6.11-astra", "gpt-6.11-sol"});
  uos::runtime_config::resetRuntimeConfigCacheForTest();
  availability::resetCodexAccountModelsCacheForTest();
  selection::resetProviderSelectionCacheForTest();
  uos::codex::auth::resetCodexAuthCacheForTest();
  upstream.models.clear();
  auto staleContext = paid_context("orchestrator-family-pin-stale");
  auto stale = co_await uos::responses_handler::handleResponses(request("orchestrator-family-pin", "high"), &staleContext);
  EXPECT_EQ(stale.status(), 200);
  EXPECT_EQ(stale.headers().get("x-uos-orchestrator-served"), std::optional<std::string>("gpt-6.11-astra"));
  EXPECT_EQ(upstream.models, (std::vector<std::string>{"gpt-6.11-astra"}));
  const auto staleTelemetry = uos::openai_telemetry::getResponseTelemetry(stale);
  ASSERT(staleTelemetry && staleTelemetry->orchestratorDecision);
  EXPECT_EQ(staleTelemetry->orchestratorDecision->pinState, std::string("not_in_plan"));
  EXPECT_EQ(staleTelemetry->orchestratorDecision->pinModel, std::optional<std::string>("gpt-6.10-astra"));
  EXPECT_EQ(staleTelemetry->orchestratorDecision->servedModel, std::optional<std::string>("gpt-6.11-astra"));
  co_await stale.text();
  co_await rt::sleep(1);
}

ASYNC_TEST("orchestrator handler: direct Claude family-latest alias failure never uses paid fallback") {
  Fixture fixture;
  co_await fixture.seed({std::string(ASTRA), std::string(SOL)}, false, true);
  co_await fixture.setWhitelist(std::vector<std::string>{"ubiquity/opus-latest", "claude-opus-5-10"});
  std::vector<std::string> claudeModels;
  FakeUpstream upstream([](const std::string&, const json::object&) { return rt::Response("must not fetch", {.status = 500}); });
  upstream.claude_models = {"claude-opus-5-10", "claude-opus-5-11"};
  upstream.claude_handler = [&claudeModels](const json::object& body) {
    claudeModels.push_back(std::string(rt::getString(body, "model").value_or("")));
    return claudeLimited(true);
  };
  const rt::GlobalFetchOverride fetch(upstream.fetch);
  const json::object requestBody{{"model", "ubiquity/opus-latest"}, {"input", std::string(PROMPT_SENTINEL)}, {"stream", true},
                                 {"prompt_cache_key", "claude-alias-paid-off"}, {"reasoning", json::object{{"effort", "high"}}}};
  const rt::Request req("https://ai.ubq.fi/v1/responses",
                        {.method = "POST", .headers = rt::Headers{{"content-type", "application/json"}}, .body = rt::jsonStringify(requestBody)});
  auto context = paid_context("claude-alias-paid-off");
  auto response = co_await uos::responses_handler::handleResponses(req, &context);
  EXPECT_EQ(response.status(), 429);
  EXPECT_EQ(claudeModels, (std::vector<std::string>{"claude-opus-5-11"}));
  EXPECT(upstream.paid.empty());
  const auto body = co_await response.text();
  EXPECT(body.find("Claude fixture quota limited") != std::string::npos);
  co_await rt::sleep(1);
}

ASYNC_TEST("orchestrator handler: dynamic AA ranking paginates, persists and reloads ahead of the static first fallback") {
  Fixture fixture;
  co_await fixture.seed({"gpt-6.10-astra", "gpt-6.10-sol", "gpt-6-luna"}, false, true);
  co_await fixture.setWhitelist(std::vector<std::string>{"gpt-6.10-astra", "gpt-6.10-sol", "gpt-6-luna",
                                                         "claude-fable-6-0", "claude-opus-6-0"});
  bool failAstra = false;
  std::vector<std::string> claudeDispatched;
  FakeUpstream upstream([&](const std::string& model, const json::object&) {
    if (failAstra && model == "gpt-6.10-astra") return rateLimited();
    if (model == "gpt-6.10-astra" || model == "gpt-6.10-sol" || model == "gpt-6-luna")
      return servedSse(model, "ASTRA_SERVED");
    return rt::Response("unexpected model", {.status = 400});
  });
  upstream.claude_models = {"claude-fable-6-0", "claude-opus-6-0"};
  upstream.claude_handler = [&](const json::object& body) {
    const std::string model = std::string(rt::getString(body, "model").value_or(""));
    claudeDispatched.push_back(model);
    if (model == "claude-fable-6-0" || model == "claude-opus-6-0") return claudeServedSse(model, "FABLE_SERVED");
    return rt::Response("unexpected Claude model", {.status = 400});
  };
  int aaCalls = 0;
  upstream.aa_handler = [&](const std::string& url) {
    ++aaCalls;
    if (rt::includes(url, "page=1")) {
      return rt::Response::json(json::object{
        {"data", json::array{
          json::object{{"slug", "gpt-6-3-astra"}, {"evaluations", json::object{{"artificial_analysis_intelligence_index", 80}}}},
          json::object{{"slug", "gpt-6-2-sol"}, {"evaluations", json::object{{"artificial_analysis_intelligence_index", 70}}}},
          json::object{{"slug", "claude-fable-5-2"}, {"evaluations", json::object{{"artificial_analysis_intelligence_index", 85}}}},
          json::object{{"slug", "claude-opus-5-5"}, {"evaluations", json::object{{"artificial_analysis_intelligence_index", 60}}}},
          json::object{{"slug", "gpt-6-luna"}, {"evaluations", json::object{{"artificial_analysis_intelligence_index", 50}}}},
        }},
        {"pagination", json::object{{"has_more", true}, {"total_pages", 2}}},
      });
    }
    EXPECT(rt::includes(url, "page=2"));
    return rt::Response::json(json::object{
      {"data", json::array{
        json::object{{"slug", "gpt-6-10-astra"}, {"evaluations", json::object{{"artificial_analysis_intelligence_index", 99}}}},
        json::object{{"slug", "claude-fable-6-0"}, {"evaluations", json::object{{"artificial_analysis_intelligence_index", 92}}}},
        json::object{{"slug", "claude-opus-6-0"}, {"evaluations", json::object{{"artificial_analysis_intelligence_index", 91}}}},
        json::object{{"slug", "gpt-6-10-sol"}, {"evaluations", json::object{{"artificial_analysis_intelligence_index", 88}}}},
        json::object{{"slug", "gpt-6-10-astra-preview"}, {"evaluations", json::object{{"artificial_analysis_intelligence_index", 1000}}}},
      }},
      {"pagination", json::object{{"has_more", false}, {"total_pages", 2}}},
    });
  };
  const rt::GlobalFetchOverride fetch(upstream.fetch);
  rt::env::ScopedOverride aa_key({{"UOS_GATEWAY_ARTIFICIAL_ANALYSIS_API_KEY", "fixture-aa-key"}});
  orchestrator::resetRankingForTest();

  auto firstContext = paid_context("dynamic-aa-first");
  auto first = co_await uos::responses_handler::handleResponses(request("dynamic-aa-first", "medium"), &firstContext);
  EXPECT_EQ(first.status(), 200);
  EXPECT_EQ(first.headers().get("x-uos-orchestrator-served"), std::optional<std::string>("gpt-6.10-astra"));
  EXPECT_EQ(upstream.models, (std::vector<std::string>{"gpt-6.10-astra"}));
  EXPECT(upstream.paid.empty());
  EXPECT_EQ(aaCalls, 2);
  const auto firstTelemetry = uos::openai_telemetry::getResponseTelemetry(first);
  ASSERT(firstTelemetry && firstTelemetry->orchestratorDecision);
  EXPECT_EQ(firstTelemetry->orchestratorDecision->rankingSource, std::string("artificial_analysis"));
  EXPECT_EQ(firstTelemetry->orchestratorDecision->rankingScored, std::size_t{5});
  ASSERT_EQ(firstTelemetry->orchestratorDecision->candidates.size(), std::size_t{5});
  EXPECT_EQ(firstTelemetry->orchestratorDecision->candidates.front().model, std::string("gpt-6.10-astra"));
  co_await first.text();

  auto reading = fixture.store->get(rt::KvKey{"uos_ai", "orchestrator_ranking", "v1"});
  const auto entry = co_await std::move(reading);
  const auto stored = entry.value.toJson();
  const auto* storedRows = rt::getArray(stored, "rows");
  ASSERT(storedRows);
  EXPECT(!storedRows->empty());
  EXPECT(storedRows->size() <= orchestrator::MAX_RANKING_ROWS);
  const auto hasSlug = [&](std::string_view slug) {
    return std::any_of(storedRows->begin(), storedRows->end(), [&](const auto& row) {
      const auto stored_slug = rt::getString(row, "slug");
      return stored_slug && *stored_slug == slug;
    });
  };
  EXPECT(hasSlug("gpt-6-10-astra"));
  EXPECT(hasSlug("claude-fable-6-0"));
  EXPECT(!hasSlug("gpt-6-10-astra-preview"));
  EXPECT(!hasSlug("gpt-6-2-astra"));

  // Simulate a process restart: the memo is gone and the fresh KV cache is
  // authoritative. The upgraded family still outranks the static first
  // fallback, so Astra is attempted before Fable.
  orchestrator::resetRankingForTest();
  failAstra = true;
  upstream.models.clear();
  claudeDispatched.clear();
  auto secondContext = paid_context("dynamic-aa-reload");
  auto second = co_await uos::responses_handler::handleResponses(request("dynamic-aa-reload", "medium"), &secondContext);
  EXPECT_EQ(second.status(), 200);
  EXPECT_EQ(second.headers().get("x-uos-orchestrator-served"), std::optional<std::string>("claude-fable-6-0"));
  EXPECT_EQ(second.headers().get("x-uos-orchestrator-attempts"),
            std::optional<std::string>("gpt-6.10-astra:rate_limit,claude-fable-6-0:served"));
  EXPECT_EQ(upstream.models, (std::vector<std::string>{"gpt-6.10-astra"}));
  EXPECT_EQ(claudeDispatched, (std::vector<std::string>{"claude-fable-6-0"}));
  EXPECT(upstream.paid.empty());
  EXPECT_EQ(aaCalls, 2);
  const auto secondTelemetry = uos::openai_telemetry::getResponseTelemetry(second);
  ASSERT(secondTelemetry && secondTelemetry->orchestratorDecision);
  EXPECT_EQ(secondTelemetry->orchestratorDecision->rankingSource, std::string("kv"));
  EXPECT_EQ(secondTelemetry->orchestratorDecision->rankingScored, std::size_t{5});
  co_await second.text();
  co_await rt::sleep(1);
}

ASYNC_TEST("orchestrator handler: newest stable candidate with an unknown limit is tried") {
  Fixture fixture;
  co_await fixture.seed({"gpt-6.7-astra", "gpt-6.8-astra", "gpt-6.9-astra", "gpt-6.10-astra", "gpt-6.11-astra"});
  co_await fixture.setWhitelist(std::vector<std::string>{"gpt-6.7-astra", "gpt-6.8-astra", "gpt-6.9-astra", "gpt-6.10-astra", "gpt-6.11-astra"});
  co_await rewriteCodexSnapshot(fixture, [](json::array& models) {
    for (auto& row : models) {
      if (!row.is_object()) continue;
      auto& record = row.as_object();
      const std::string id(rt::getString(record, "slug").value_or(""));
      if (id == "gpt-6.7-astra") {
        record["context_window"] = true;
        record["max_context_window"] = false;
      } else if (id == "gpt-6.9-astra") {
        record["context_window"] = "invalid";
        record["max_context_window"] = "invalid";
      } else if (id == "gpt-6.10-astra") {
        rt::objectDelete(record, "context_window");
        rt::objectDelete(record, "max_context_window");
      } else if (id == "gpt-6.11-astra") {
        record["context_window"] = 0;
        record["max_context_window"] = -1;
      }
    }
  });
  FakeUpstream upstream([](const std::string& model, const json::object&) { return servedSse(model); });
  const rt::GlobalFetchOverride fetch(upstream.fetch);

  auto context = paid_context("dynamic-capacity");
  auto response = co_await uos::responses_handler::handleResponses(request("dynamic-capacity", "medium"), &context);
  EXPECT_EQ(response.status(), 200);
  EXPECT_EQ(response.headers().get("x-uos-orchestrator-served"), std::optional<std::string>("gpt-6.11-astra"));
  EXPECT_EQ(upstream.models, (std::vector<std::string>{"gpt-6.11-astra"}));
  EXPECT(upstream.paid.empty());
  co_await response.text();
}

ASYNC_TEST("orchestrator handler: a cold Codex catalog restores the legacy contract at the cap") {
  Fixture fixture;
  co_await fixture.seed({"gpt-6.3-astra"});
  co_await fixture.put(rt::KvKey{"uos_ai", "orchestrator_ranking", "v1"},
                       json::object{{"generated_at_ms", rt::dateNow()},
                                    {"rows", json::array{json::object{{"slug", "gpt-6-3-astra"}, {"score", 99}}}},
                                    {"contract", json::object{{"context_window", 1'050'000.0},
                                                              {"reasoning_levels", json::array{"high", "max"}},
                                                              {"default_reasoning_level", "high"}}}});
  orchestrator::resetRankingForTest();
  auto deletingModels = fixture.store->delete_(uos::codex::auth::CODEX_MODELS_KV_KEY);
  co_await std::move(deletingModels);
  auto deletingRuntime = fixture.store->delete_(uos::runtime_config::RUNTIME_CONFIG_V2_KEY);
  co_await std::move(deletingRuntime);
  uos::runtime_config::resetRuntimeConfigCacheForTest();
  rt::env::ScopedOverride no_paid({{"SURPLUS_API_KEY", std::nullopt}});
  FakeUpstream upstream([](const std::string& model, const json::object&) { return servedSse(model); });
  const rt::GlobalFetchOverride fetch(upstream.fetch);

  EXPECT_EQ(orchestrator::catalogContract().context_window, 1'000'000.0);
  co_await orchestrator::restoreCatalogContract();
  const auto contract = orchestrator::catalogContract();
  EXPECT_EQ(contract.context_window, 1'000'000.0);
  EXPECT_EQ(contract.reasoning_levels, (std::vector<std::string>{"high", "max"}));
  EXPECT_EQ(contract.default_reasoning_level, std::string("high"));
  const auto coldRecord = uos::catalog::models::buildOrchestratorCodexRecord();
  EXPECT_EQ(rt::getNumber(coldRecord, "context_window"), std::optional<double>(1'000'000.0));

  auto context = paid_context("cold-codex-fallback");
  auto response = co_await uos::responses_handler::handleResponses(request("cold-codex-fallback", "medium"), &context);
  EXPECT_EQ(response.status(), 503);
  EXPECT(upstream.models.empty());
  EXPECT(upstream.paid.empty());
  const auto telemetry = uos::openai_telemetry::getResponseTelemetry(response);
  ASSERT(telemetry && telemetry->orchestratorDecision);
  EXPECT(telemetry->orchestratorDecision->candidates.empty());
  co_await response.text();
}

ASYNC_TEST("orchestrator handler: sparse advertised reasoning tiers never dispatch an unsupported effort") {
  Fixture fixture;
  co_await fixture.seed({"gpt-6.10-astra"});
  co_await fixture.setWhitelist(std::vector<std::string>{"gpt-6.10-astra"});
  co_await rewriteCodexSnapshot(fixture, [](json::array& models) {
    for (auto& row : models) {
      if (!row.is_object()) continue;
      auto& record = row.as_object();
      if (rt::getString(record, "slug") != std::optional<std::string_view>("gpt-6.10-astra")) continue;
      record["supported_reasoning_levels"] = json::array{"low", "high"};
      record["default_reasoning_level"] = "high";
    }
  });
  FakeUpstream upstream([](const std::string& model, const json::object&) { return servedSse(model); });
  const rt::GlobalFetchOverride fetch(upstream.fetch);

  auto mediumContext = paid_context("sparse-medium");
  auto medium = co_await uos::responses_handler::handleResponses(request("sparse-medium", "medium"), &mediumContext);
  EXPECT_EQ(medium.status(), 200);
  ASSERT_EQ(upstream.bodies.size(), std::size_t{1});
  {
    const auto* reasoning = rt::getObject(upstream.bodies[0], "reasoning");
    ASSERT(reasoning);
    EXPECT_EQ(rt::getString(*reasoning, "effort"), std::optional<std::string_view>("low"));
  }
  co_await medium.text();

  auto xhighContext = paid_context("sparse-xhigh");
  auto xhigh = co_await uos::responses_handler::handleResponses(request("sparse-xhigh", "xhigh"), &xhighContext);
  EXPECT_EQ(xhigh.status(), 200);
  ASSERT_EQ(upstream.bodies.size(), std::size_t{2});
  {
    const auto* reasoning = rt::getObject(upstream.bodies[1], "reasoning");
    ASSERT(reasoning);
    EXPECT_EQ(rt::getString(*reasoning, "effort"), std::optional<std::string_view>("high"));
  }
  EXPECT(upstream.paid.empty());
  co_await xhigh.text();
}

ASYNC_TEST("orchestrator handler: new catalog families compete by AA score across responses and chat") {
  Fixture fixture;
  co_await fixture.seed({"gpt-6.10-astra", "gpt-7.5-terra", "gpt-7.9-terra", "gpt-7.9-terra-preview"}, false, true);
  bool failTerra = false;
  FakeUpstream upstream([&](const std::string& model, const json::object&) {
    if (model == "gpt-7.9-terra" && failTerra) return rateLimited();
    if (model == "gpt-6.10-astra" || model == "gpt-7.9-terra") return servedSse(model, "TERRA_SERVED");
    return rt::Response("unexpected model", {.status = 400});
  });
  upstream.claude_models = {"claude-sonnet-7-2", "claude-sonnet-7-10"};
  int claudeCalls = 0;
  upstream.claude_handler = [&](const json::object& body) {
    const std::string model = std::string(rt::getString(body, "model").value_or(""));
    EXPECT_EQ(model, std::string("claude-sonnet-7-10"));
    ++claudeCalls;
    return claudeServedSse(model, "SONNET_SERVED");
  };
  int aaCalls = 0;
  upstream.aa_handler = [&](const std::string& url) {
    ++aaCalls;
    EXPECT(rt::includes(url, "page=1"));
    return rt::Response::json(json::object{
      {"data", json::array{
        json::object{{"slug", "gpt-7-9-terra"}, {"evaluations", json::object{{"artificial_analysis_intelligence_index", 99}}}},
        json::object{{"slug", "claude-sonnet-7-10"}, {"evaluations", json::object{{"artificial_analysis_intelligence_index", 98}}}},
        json::object{{"slug", "gpt-6-10-astra"}, {"evaluations", json::object{{"artificial_analysis_intelligence_index", 90}}}},
        json::object{{"slug", "gpt-7-9-terra-preview"}, {"evaluations", json::object{{"artificial_analysis_intelligence_index", 1000}}}},
        json::object{{"slug", "gpt-7-5-terra"}, {"evaluations", json::object{{"artificial_analysis_intelligence_index", 97}}}},
        json::object{{"slug", "claude-sonnet-7-2"}, {"evaluations", json::object{{"artificial_analysis_intelligence_index", 96}}}}
      }},
      {"pagination", json::object{{"has_more", false}, {"total_pages", 1}}}});
  };
  const rt::GlobalFetchOverride fetch(upstream.fetch);
  rt::env::ScopedOverride aa_key({{"UOS_GATEWAY_ARTIFICIAL_ANALYSIS_API_KEY", "fixture-aa-key"}});
  orchestrator::resetRankingForTest();

  auto context = paid_context("new-family-responses");
  auto response = co_await uos::responses_handler::handleResponses(request("new-family-responses", "high"), &context);
  ASSERT_EQ(response.status(), 200);
  EXPECT_EQ(response.headers().get("x-uos-orchestrator-served"), std::optional<std::string>("gpt-7.9-terra"));
  EXPECT_EQ(upstream.models, (std::vector<std::string>{"gpt-7.9-terra"}));
  EXPECT(upstream.paid.empty());
  EXPECT_EQ(aaCalls, 1);
  const auto telemetry = uos::openai_telemetry::getResponseTelemetry(response);
  ASSERT(telemetry && telemetry->orchestratorDecision);
  EXPECT_EQ(telemetry->orchestratorDecision->rankingSource, std::string("artificial_analysis"));
  EXPECT_EQ(telemetry->orchestratorDecision->rankingScored, std::size_t{3});
  ASSERT_EQ(telemetry->orchestratorDecision->candidates.size(), std::size_t{3});
  EXPECT_EQ(telemetry->orchestratorDecision->candidates[0].model, std::string("gpt-7.9-terra"));
  EXPECT_EQ(telemetry->orchestratorDecision->candidates[1].model, std::string("claude-sonnet-7-10"));
  EXPECT_EQ(telemetry->orchestratorDecision->candidates[2].model, std::string("gpt-6.10-astra"));
  co_await response.text();

  failTerra = true;
  const json::object chatBody{{"model", "ubiquity/orchestrator"},
                              {"messages", json::array{json::object{{"role", "user"}, {"content", std::string(PROMPT_SENTINEL)}}}},
                              {"stream", false}, {"prompt_cache_key", "new-family-chat"}, {"reasoning_effort", "high"}};
  const rt::Request chatRequest("https://ai.ubq.fi/v1/chat/completions",
                                {.method = "POST", .headers = rt::Headers{{"content-type", "application/json"}}, .body = rt::jsonStringify(chatBody)});
  auto chatContext = paid_context("new-family-chat");
  auto chat = co_await uos::chat::envelope::handleChatCompletions(chatRequest, &chatContext);
  EXPECT_EQ(chat.status(), 200);
  EXPECT_EQ(claudeCalls, 1);
  EXPECT_EQ(upstream.models.size(), std::size_t{2});
  EXPECT_EQ(upstream.models.back(), std::string("gpt-7.9-terra"));
  const auto chatText = co_await chat.text();
  EXPECT(chatText.find("SONNET_SERVED") != std::string::npos);
  EXPECT(upstream.paid.empty());
  co_await rt::sleep(1);
}

ASYNC_TEST("orchestrator handler: AA pagination stops at eight pages") {
  Fixture fixture;
  co_await fixture.seed({"gpt-6.10-astra", "gpt-6.10-sol"});
  FakeUpstream upstream([](const std::string& model, const json::object&) { return servedSse(model); });
  int aaCalls = 0;
  upstream.aa_handler = [&](const std::string& url) {
    ++aaCalls;
    const int page = aaCalls;
    EXPECT(rt::includes(url, "page=" + std::to_string(page)));
    json::array data;
    if (page == 8) {
      data.push_back(json::object{{"slug", "gpt-6-10-astra"}, {"evaluations", json::object{{"artificial_analysis_intelligence_index", 99}}}});
      data.push_back(json::object{{"slug", "gpt-6-10-sol"}, {"evaluations", json::object{{"artificial_analysis_intelligence_index", 88}}}});
    } else {
      data.push_back(json::object{{"slug", "gpt-6-10-astra-preview"}, {"evaluations", json::object{{"artificial_analysis_intelligence_index", 1000}}}});
    }
    return rt::Response::json(json::object{
      {"data", std::move(data)},
      {"pagination", json::object{{"has_more", true}, {"total_pages", 9}}}});
  };
  const rt::GlobalFetchOverride fetch(upstream.fetch);
  rt::env::ScopedOverride aa_key({{"UOS_GATEWAY_ARTIFICIAL_ANALYSIS_API_KEY", "fixture-aa-key"}});
  orchestrator::resetRankingForTest();

  auto context = paid_context("aa-eight-pages");
  auto response = co_await uos::responses_handler::handleResponses(request("aa-eight-pages", "medium"), &context);
  ASSERT_EQ(response.status(), 200);
  EXPECT_EQ(aaCalls, 8);
  EXPECT_EQ(response.headers().get("x-uos-orchestrator-served"), std::optional<std::string>("gpt-6.10-astra"));
  const auto telemetry = uos::openai_telemetry::getResponseTelemetry(response);
  ASSERT(telemetry && telemetry->orchestratorDecision);
  EXPECT_EQ(telemetry->orchestratorDecision->rankingSource, std::string("artificial_analysis"));
  EXPECT_EQ(telemetry->orchestratorDecision->rankingScored, std::size_t{2});
  EXPECT_EQ(telemetry->orchestratorDecision->candidates.front().model, std::string("gpt-6.10-astra"));
  co_await response.text();

  auto reading = fixture.store->get(rt::KvKey{"uos_ai", "orchestrator_ranking", "v1"});
  const auto entry = co_await std::move(reading);
  const auto stored = entry.value.toJson();
  const auto* rows = rt::getArray(stored, "rows");
  ASSERT(rows);
  EXPECT_EQ(rows->size(), std::size_t{2});
  const auto hasSlug = [&](std::string_view slug) {
    return std::any_of(rows->begin(), rows->end(), [&](const auto& row) {
      return rt::getString(row, "slug") == std::optional<std::string_view>(slug);
    });
  };
  EXPECT(hasSlug("gpt-6-10-astra"));
  EXPECT(hasSlug("gpt-6-10-sol"));
  EXPECT(!hasSlug("gpt-6-10-astra-preview"));
  co_await rt::sleep(1);
}

ASYNC_TEST("orchestrator handler: AA freshness refreshes new IDs after an hour and preserves last-good on failure") {
  const double start_ms = 1'790'000'000'000.0;
  ScopedDateNow clock(start_ms);
  Fixture fixture;
  co_await fixture.seed({"gpt-6.10-astra", "gpt-6.11-astra"});
  co_await fixture.put(rt::KvKey{"uos_ai", "orchestrator_ranking", "v1"},
                       json::object{{"generated_at_ms", start_ms - 30 * 60'000.0},
                                    {"rows", json::array{json::object{{"slug", "gpt-6-10-astra"}, {"score", 90.0}}}}});
  orchestrator::resetRankingForTest();
  rt::env::ScopedOverride aa_key({{"UOS_GATEWAY_ARTIFICIAL_ANALYSIS_API_KEY", "fixture-aa-key"}});
  int aaCalls = 0;
  bool failSecondPage = true;
  FakeUpstream upstream([](const std::string& model, const json::object&) { return servedSse(model); });
  upstream.aa_handler = [&](const std::string& url) {
    ++aaCalls;
    if (rt::includes(url, "page=2")) {
      if (failSecondPage) return rt::Response("AA page unavailable", {.status = 500});
      return rt::Response::json(json::object{{"data", json::array{}}, {"pagination", json::object{{"has_more", false}}}});
    }
    EXPECT(rt::includes(url, "page=1"));
    if (failSecondPage) {
      return rt::Response::json(json::object{
        {"data", json::array{
          json::object{{"slug", "gpt-6-10-astra"}, {"evaluations", json::object{{"artificial_analysis_intelligence_index", 99}}}}
        }},
        {"pagination", json::object{{"has_more", true}, {"total_pages", 2}}}});
    }
    return rt::Response::json(json::object{
      {"data", json::array{
        json::object{{"slug", "gpt-6-10-astra"}, {"evaluations", json::object{{"artificial_analysis_intelligence_index", 100}}}},
        json::object{{"slug", "gpt-6-11-astra"}, {"evaluations", json::object{{"artificial_analysis_intelligence_index", 120}}}}
      }},
      {"pagination", json::object{{"has_more", false}, {"total_pages", 1}}}});
  };
  const rt::GlobalFetchOverride fetch(upstream.fetch);

  auto firstContext = paid_context("freshness-first");
  auto first = co_await uos::responses_handler::handleResponses(request("freshness-first", "medium"), &firstContext);
  EXPECT_EQ(first.status(), 200);
  EXPECT_EQ(first.headers().get("x-uos-orchestrator-served"), std::optional<std::string>("gpt-6.11-astra"));
  EXPECT_EQ(aaCalls, 0);
  const auto firstTelemetry = uos::openai_telemetry::getResponseTelemetry(first);
  ASSERT(firstTelemetry && firstTelemetry->orchestratorDecision);
  EXPECT_EQ(firstTelemetry->orchestratorDecision->rankingSource, std::string("kv"));
  co_await first.text();

  clock.advance(40 * 60'000.0);
  auto failedContext = paid_context("freshness-failed");
  auto failed = co_await uos::responses_handler::handleResponses(request("freshness-failed", "medium"), &failedContext);
  EXPECT_EQ(failed.status(), 200);
  EXPECT_EQ(aaCalls, 2);
  const auto failedTelemetry = uos::openai_telemetry::getResponseTelemetry(failed);
  ASSERT(failedTelemetry && failedTelemetry->orchestratorDecision);
  EXPECT_EQ(failedTelemetry->orchestratorDecision->rankingSource, std::string("kv"));
  co_await failed.text();
  {
    auto reading = fixture.store->get(rt::KvKey{"uos_ai", "orchestrator_ranking", "v1"});
    const auto entry = co_await std::move(reading);
    const auto stored = entry.value.toJson();
    const auto* rows = rt::getArray(stored, "rows");
    ASSERT(rows);
    ASSERT_EQ(rows->size(), std::size_t{1});
    EXPECT_EQ(rt::getString((*rows)[0], "slug"), std::optional<std::string_view>("gpt-6-10-astra"));
    EXPECT_EQ(rt::getNumber((*rows)[0], "score"), std::optional<double>(90.0));
  }

  clock.advance(10 * 60'000.0);
  auto retryContext = paid_context("freshness-retry-within-hour");
  auto retry = co_await uos::responses_handler::handleResponses(request("freshness-retry-within-hour", "medium"), &retryContext);
  EXPECT_EQ(retry.status(), 200);
  EXPECT_EQ(aaCalls, 2);
  const auto retryTelemetry = uos::openai_telemetry::getResponseTelemetry(retry);
  ASSERT(retryTelemetry && retryTelemetry->orchestratorDecision);
  EXPECT_EQ(retryTelemetry->orchestratorDecision->rankingSource, std::string("kv"));
  co_await retry.text();

  failSecondPage = false;
  clock.advance(55 * 60'000.0);
  auto successContext = paid_context("freshness-refreshed");
  auto success = co_await uos::responses_handler::handleResponses(request("freshness-refreshed", "medium"), &successContext);
  EXPECT_EQ(success.status(), 200);
  EXPECT_EQ(aaCalls, 3);
  EXPECT_EQ(success.headers().get("x-uos-orchestrator-served"), std::optional<std::string>("gpt-6.11-astra"));
  const auto successTelemetry = uos::openai_telemetry::getResponseTelemetry(success);
  ASSERT(successTelemetry && successTelemetry->orchestratorDecision);
  EXPECT_EQ(successTelemetry->orchestratorDecision->rankingSource, std::string("artificial_analysis"));
  EXPECT_EQ(successTelemetry->orchestratorDecision->rankingScored, std::size_t{1});
  co_await success.text();
  co_await rt::sleep(1);
}

ASYNC_TEST("orchestrator handler: pool-derived catalog contract caps the maximum window and unions reasoning tiers") {
  Fixture fixture;
  co_await fixture.seed({"gpt-6.10-astra", "gpt-6.10-sol", "gpt-6.10-luna"});
  co_await rewriteCodexSnapshot(fixture, [](json::array& models) {
    for (auto& row : models) {
      if (!row.is_object()) continue;
      auto& record = row.as_object();
      const std::string id(rt::getString(record, "slug").value_or(""));
      if (id == "gpt-6.10-astra") {
        record["context_window"] = 1'050'000.0;
        record["max_context_window"] = 1'050'000.0;
        record["supported_reasoning_levels"] = json::array{"medium", "max"};
        record["default_reasoning_level"] = "medium";
      } else if (id == "gpt-6.10-sol") {
        record["context_window"] = 1'000'000.0;
        record["max_context_window"] = 1'000'000.0;
        record["supported_reasoning_levels"] = json::array{"high", "max"};
        record["default_reasoning_level"] = "high";
      } else if (id == "gpt-6.10-luna") {
        record["context_window"] = 900'000.0;
        record["max_context_window"] = 900'000.0;
        record["supported_reasoning_levels"] = json::array{"low"};
        record["default_reasoning_level"] = "low";
      }
    }
  });
  FakeUpstream upstream([](const std::string& model, const json::object&) { return servedSse(model); });
  const rt::GlobalFetchOverride fetch(upstream.fetch);

  auto context = paid_context("contract-resolution");
  auto response = co_await uos::responses_handler::handleResponses(request("contract-resolution", "medium"), &context);
  ASSERT_EQ(response.status(), 200);
  co_await response.text();

  auto reading = fixture.store->get(rt::KvKey{"uos_ai", "orchestrator_ranking", "v1"});
  const auto entry = co_await std::move(reading);
  const auto stored = entry.value.toJson();
  const auto* contract = rt::getObject(stored, "contract");
  ASSERT(contract);
  EXPECT_EQ(rt::getNumber(*contract, "context_window"), std::optional<double>(1'000'000.0));
  const auto* savedLevels = rt::get(*contract, "reasoning_levels");
  ASSERT(savedLevels);
  EXPECT(rt::deepEqual(*savedLevels, json::value(json::array{"low", "medium", "high", "max"})));
  EXPECT_EQ(rt::getString(*contract, "default_reasoning_level"), std::optional<std::string_view>("medium"));

  orchestrator::resetRankingForTest();
  EXPECT_EQ(orchestrator::catalogContract().context_window, 1'000'000.0);
  co_await orchestrator::restoreCatalogContract();
  const auto restored = orchestrator::catalogContract();
  EXPECT_EQ(restored.context_window, 1'000'000.0);
  EXPECT_EQ(restored.reasoning_levels, (std::vector<std::string>{"low", "medium", "high", "max"}));
  EXPECT_EQ(restored.default_reasoning_level, std::string("medium"));
  const auto record = uos::catalog::models::buildOrchestratorCodexRecord();
  EXPECT_EQ(rt::getNumber(record, "context_window"), std::optional<double>(1'000'000.0));
  EXPECT_EQ(rt::getString(record, "default_reasoning_level"), std::optional<std::string_view>("medium"));
  co_await rt::sleep(1);
}

ASYNC_TEST("orchestrator handler: a sub-million family is served and publishes its smaller window") {
  Fixture fixture;
  co_await fixture.seed({"gpt-6-luna"});
  FakeUpstream upstream([](const std::string& model, const json::object&) { return servedSse(model); });
  const rt::GlobalFetchOverride fetch(upstream.fetch);

  auto context = paid_context("luna-generic");
  auto response = co_await uos::responses_handler::handleResponses(request("luna-generic", "medium"), &context);
  ASSERT_EQ(response.status(), 200);
  EXPECT_EQ(response.headers().get("x-uos-orchestrator-served"), std::optional<std::string>("gpt-6-luna"));
  EXPECT_EQ(upstream.models, (std::vector<std::string>{"gpt-6-luna"}));
  const auto telemetry = uos::openai_telemetry::getResponseTelemetry(response);
  ASSERT(telemetry && telemetry->orchestratorDecision);
  ASSERT_EQ(telemetry->orchestratorDecision->candidates.size(), std::size_t{1});
  EXPECT_EQ(telemetry->orchestratorDecision->candidates[0].provider, std::string("codex"));
  co_await response.text();

  co_await rewriteCodexSnapshot(fixture, [](json::array& models) {
    for (auto& row : models) {
      if (!row.is_object()) continue;
      auto& record = row.as_object();
      if (rt::getString(record, "slug") != std::optional<std::string_view>("gpt-6-luna")) continue;
      record["context_window"] = 900'000.0;
      record["max_context_window"] = 900'000.0;
    }
  });
  orchestrator::resetPinsForTest();
  auto smallContext = paid_context("luna-small");
  auto small = co_await uos::responses_handler::handleResponses(request("luna-small", "medium"), &smallContext);
  EXPECT_EQ(small.status(), 200);
  EXPECT_EQ(upstream.models.size(), std::size_t{2});
  const auto smallTelemetry = uos::openai_telemetry::getResponseTelemetry(small);
  ASSERT(smallTelemetry && smallTelemetry->orchestratorDecision);
  ASSERT_EQ(smallTelemetry->orchestratorDecision->candidates.size(), std::size_t{1});
  EXPECT_EQ(smallTelemetry->orchestratorDecision->servedModel, std::optional<std::string>("gpt-6-luna"));
  const auto row = uos::catalog::models::buildOrchestratorCodexRecord();
  EXPECT_EQ(rt::getNumber(row, "context_window"), std::optional<double>(900'000));
  EXPECT_EQ(rt::getNumber(row, "max_context_window"), std::optional<double>(900'000));
  EXPECT_EQ(rt::getNumber(row, "auto_compact_token_limit"), std::optional<double>(810'000));
  EXPECT_EQ(rt::getNumber(row, "effective_context_window_percent"), std::optional<double>(95));
  co_await small.text();
}

  rt::Response syntheticClaudeShapeSse() {
    return rt::Response(
      "event: message_start\ndata: {\"type\":\"message_start\",\"message\":{\"id\":\"msg_fixture\",\"type\":\"message\",\"role\":\"assistant\",\"model\":\"claude-opus-5-6\",\"content\":[],\"stop_reason\":null,\"stop_sequence\":null,\"usage\":{\"input_tokens\":5,\"output_tokens\":0}}}\n\n"
      "event: content_block_start\ndata: {\"type\":\"content_block_start\",\"index\":0,\"content_block\":{\"type\":\"text\",\"text\":\"\"}}\n\n"
      "event: content_block_delta\ndata: {\"type\":\"content_block_delta\",\"index\":0,\"delta\":{\"type\":\"text_delta\",\"text\":\"CLAUDE_OK\"}}\n\n"
      "event: content_block_stop\ndata: {\"type\":\"content_block_stop\",\"index\":0}\n\n"
      "event: message_delta\ndata: {\"type\":\"message_delta\",\"delta\":{\"stop_reason\":\"end_turn\",\"stop_sequence\":null},\"usage\":{\"output_tokens\":2}}\n\n"
      "event: message_stop\ndata: {\"type\":\"message_stop\"}\n\n",
      {.status = 200, .headers = rt::Headers{{"content-type", "text/event-stream"}, {"request-id", "req_fixture"}}});
  }

  struct Step3ClaudeOutcome {
    bool threw = false;
    std::string code;
    std::string translation_reason;
    double status = 0;
    std::size_t calls = 0;
    std::vector<json::object> captured;
  };

  rt::Task<Step3ClaudeOutcome> runStep3ClaudeBody(json::object body) {
    Step3ClaudeOutcome outcome;
    uos::provider::claude_code::ClaudeCodeAuthenticatedFetchOptions options;
    options.credential = uos::provider::claude_code_credentials::ClaudeCodeResolvedCredential{
      .kind = "oauth", .secret = "fixture-credential", .hint = "configured", .label = std::nullopt, .source = "env", .updated_at_ms = std::nullopt};
    options.workspace = nullptr;
    options.fetcher = rt::Fetch([&outcome](rt::RequestInfo, rt::RequestInit init) {
      ++outcome.calls;
      if (init.body) if (const auto* encoded = std::get_if<std::string>(&*init.body))
        outcome.captured.push_back(rt::jsonParse(*encoded).as_object());
      return syntheticClaudeShapeSse();
    });
    options.reasoningReplayScope = "synthetic-step3-scope";
    options.nativeReasoningEfforts = std::vector<std::string>{"max"};
    try {
      auto task = uos::provider::claude_code::fetchClaudeCodeResponses(json::value(body), options);
      auto result = co_await std::move(task);
      outcome.status = result.response.status();
    } catch (const uos::provider::claude_code::ClaudeCodeError& error) {
      outcome.threw = true;
      outcome.code = error.code;
      outcome.translation_reason = error.translation_reason;
      outcome.status = error.status;
    } catch (...) {
      outcome.threw = true;
      outcome.code = "unexpected_exception";
    }
    co_return outcome;
  }

  json::object step3Tools() {
    return json::object{{"type", "function"}, {"name", "exec_command"}, {"description", "run"},
                        {"parameters", json::object{{"type", "object"}, {"properties", json::object{}}, {"additionalProperties", false}}}};
  }

  json::object step3ViewImageTool() {
    return json::object{{"type", "function"}, {"name", "view_image"}, {"description", "view"},
                        {"parameters", json::object{{"type", "object"}, {"properties", json::object{}}, {"additionalProperties", false}}}};
  }

  json::object step3CollaborationTool() {
    return json::object{{"type", "namespace"}, {"name", "collaboration"}, {"description", "agents"},
                        {"tools", json::array{json::object{{"type", "function"}, {"name", "send_message"},
                                                          {"parameters", json::object{{"type", "object"}, {"properties", json::object{}}}}}}}};
  }

  json::array step3RecordedShapeInput(std::string_view detail, bool nativeReasoningEncrypted, bool mixedForeign) {
    json::array input;
    input.push_back(json::object{{"type", "message"}, {"role", "user"},
                                 {"content", json::array{json::object{{"type", "input_text"}, {"text", "synthetic start"}}}}});
    input.push_back(json::object{{"type", "reasoning"}, {"id", "rs_resp_msg011CiH1kZoWJWYFTQouc7T5n_0"},
                                 {"summary", json::array{json::object{{"type", "summary_text"}, {"text", "synthetic thought"}}}},
                                 {"encrypted_content", nativeReasoningEncrypted ? json::value("synthetic-opaque") : json::value(nullptr)},
                                 {"content", json::array{}}});
    input.push_back(json::object{{"type", "message"}, {"id", "msg_resp_msg011CiH1kZoWJWYFTQouc7T5n_1"}, {"status", "completed"}, {"role", "assistant"},
                                 {"content", json::array{json::object{{"type", "output_text"}, {"text", "synthetic answer"}, {"annotations", json::array{}}}}}});
    input.push_back(json::object{{"type", "function_call"}, {"id", "fc_resp_msg011CiH1kZoWJWYFTQouc7T5n_2"}, {"status", "completed"},
                                 {"call_id", "call_synthetic_1"}, {"name", "exec_command"}, {"arguments", "{\"cmd\":\"true\"}"}});
    input.push_back(json::object{{"type", "function_call_output"}, {"id", "fco_synthetic_1"}, {"call_id", "call_synthetic_1"}, {"output", "ok"}});
    input.push_back(json::object{{"type", "function_call"}, {"id", "fc_resp_msg011CiH1kZoWJWYFTQouc7T5n_4"}, {"status", "completed"},
                                 {"namespace", "collaboration"}, {"name", "send_message"}, {"call_id", "call_send_1"},
                                 {"arguments", "{\"message\":\"synthetic\"}"}});
    input.push_back(json::object{{"type", "function_call_output"}, {"id", "fco_send_1"}, {"call_id", "call_send_1"}, {"output", "{\"ok\":true}"}});
    if (mixedForeign) {
      input.push_back(json::object{{"type", "reasoning"}, {"id", "rs_07493b5fe1e39e26016b2acb0480c51b1f8aadf8b9cf76ac9940a4e8d04c2e"},
                                   {"encrypted_content", "synthetic-foreign-opaque"},
                                   {"summary", json::array{json::object{{"type", "summary_text"}, {"text", "foreign thought"}}}}});
      input.push_back(json::object{{"type", "function_call"}, {"id", "fc_07493b5fe1e39e26016b2acb0480c51b1f8aadf8b9cf76ac9940a4e8d04c2e"},
                                   {"status", "completed"}, {"call_id", "call_foreign_1"}, {"name", "exec_command"}, {"arguments", "{\"cmd\":\"echo foreign\"}"}});
      input.push_back(json::object{{"type", "function_call_output"}, {"call_id", "call_foreign_1"}, {"output", "foreign ok"}});
    }
    input.push_back(json::object{{"type", "function_call"}, {"id", "fc_resp_msg011CiH1kZoWJWYFTQouc7T5n_3"}, {"status", "completed"},
                                 {"call_id", "toolu_synthetic_1"}, {"name", "view_image"}, {"arguments", "{\"path\":\"synthetic.png\"}"}});
    input.push_back(json::object{{"type", "function_call_output"}, {"id", "fco_synthetic_2"}, {"call_id", "toolu_synthetic_1"},
                                 {"output", json::array{json::object{{"type", "input_image"}, {"image_url", "data:image/png;base64,aGVsbG8="}, {"detail", std::string(detail)}}}}});
    input.push_back(json::object{{"type", "message"}, {"role", "user"},
                                 {"content", json::array{json::object{{"type", "input_text"}, {"text", "synthetic follow-up"}}}}});
    return input;
  }

  json::object step3RawRequest(json::array input) {
    return json::object{{"model", "claude-opus-5-6"},
                        {"tools", json::array{step3Tools(), step3ViewImageTool(), step3CollaborationTool()}},
                        {"include", json::array{"reasoning.encrypted_content"}},
                        {"reasoning", json::object{{"effort", "max"}}},
                        {"input", std::move(input)}};
  }

  std::optional<json::object> step3CodexBody(json::object raw) {
    auto normalized = uos::responses_request::normalizeResponsesInput(rt::get(raw, "input"));
    if (!std::holds_alternative<uos::responses_request::ResponsesStepOk<std::vector<uos::types::ResponseInputItem>>>(normalized))
      return std::nullopt;
    auto items = std::get<uos::responses_request::ResponsesStepOk<std::vector<uos::types::ResponseInputItem>>>(std::move(normalized)).value;
    auto bodies = uos::responses_request::buildResponsesUpstreamBodies("claude-opus-5-6", items, std::nullopt,
                                                                        json::object{{"effort", "max"}}, raw);
    return bodies.codexBody;
  }

ASYNC_TEST("step3 repro: normalized Responses history branches") {
  {
    auto codexBody = step3CodexBody(step3RawRequest(step3RecordedShapeInput("high", false, false)));
    ASSERT(codexBody.has_value());
    const auto* input = rt::getArray(*codexBody, "input");
    ASSERT(input);
    bool sawReasoning = false, sawNativeId = false, sawHighDetail = false;
    for (const auto& item : *input) {
      const auto type = rt::getString(item, "type");
      if (type == std::optional<std::string_view>("reasoning")) sawReasoning = true;
      const auto id = rt::getString(item, "id");
      if (id && id->starts_with("fc_resp_")) sawNativeId = true;
      if (type == std::optional<std::string_view>("function_call_output"))
        if (const auto* output = rt::getArray(item, "output"))
          for (const auto& part : *output) if (rt::getString(part, "detail") == std::optional<std::string_view>("high")) sawHighDetail = true;
    }
    EXPECT(!sawReasoning);
    EXPECT(!sawNativeId);
    EXPECT(sawHighDetail);
    auto outcome = co_await runStep3ClaudeBody(*codexBody);
    rt::console::info("step3 high outcome", rt::jsonStringify(json::object{{"threw", outcome.threw}, {"code", outcome.code},
                                                                          {"reason", outcome.translation_reason}, {"status", outcome.status},
                                                                          {"calls", static_cast<double>(outcome.calls)}}));
    EXPECT(!outcome.threw);
    EXPECT_EQ(outcome.status, 200.0);
    EXPECT_EQ(outcome.calls, std::size_t{1});
    ASSERT_EQ(outcome.captured.size(), std::size_t{1});
    const std::string sent = rt::jsonStringify(json::value(outcome.captured.front()));
    EXPECT(sent.find("input_image") == std::string::npos);
    EXPECT(sent.find("\"type\":\"image\"") != std::string::npos);
    EXPECT(sent.find("synthetic answer") != std::string::npos);
    EXPECT(sent.find("collaboration_send_message") != std::string::npos);
  }
  {
    auto codexBody = step3CodexBody(step3RawRequest(step3RecordedShapeInput("auto", false, false)));
    ASSERT(codexBody.has_value());
    auto outcome = co_await runStep3ClaudeBody(*codexBody);
    EXPECT(!outcome.threw);
    EXPECT_EQ(outcome.status, 200.0);
    EXPECT_EQ(outcome.calls, std::size_t{1});
  }
  {
    auto codexBody = step3CodexBody(step3RawRequest(step3RecordedShapeInput("high", true, false)));
    ASSERT(codexBody.has_value());
    const auto* input = rt::getArray(*codexBody, "input");
    ASSERT(input);
    bool sawReasoning = false, sawReasoningId = false;
    for (const auto& item : *input) {
      if (rt::getString(item, "type") == std::optional<std::string_view>("reasoning")) {
        sawReasoning = true;
        if (rt::getString(item, "id")) sawReasoningId = true;
      }
    }
    EXPECT(sawReasoning);
    EXPECT(!sawReasoningId);
    auto outcome = co_await runStep3ClaudeBody(*codexBody);
    rt::console::info("step3 encrypted reasoning outcome",
                      rt::jsonStringify(json::object{{"threw", outcome.threw}, {"code", outcome.code}, {"reason", outcome.translation_reason},
                                                     {"status", outcome.status}, {"calls", static_cast<double>(outcome.calls)}}));
    EXPECT(!outcome.threw);
    EXPECT_EQ(outcome.status, 200.0);
    ASSERT_EQ(outcome.captured.size(), std::size_t{1});
    const std::string sent = rt::jsonStringify(json::value(outcome.captured.front()));
    EXPECT(sent.find("synthetic-opaque") == std::string::npos);
    EXPECT(sent.find("\"type\":\"reasoning\"") == std::string::npos);
  }
  for (const bool strip : {false, true}) {
    auto raw = step3RawRequest(step3RecordedShapeInput("high", false, true));
    if (strip) raw = orchestrator::withoutProviderState(std::move(raw));
    auto codexBody = step3CodexBody(raw);
    ASSERT(codexBody.has_value());
    auto outcome = co_await runStep3ClaudeBody(*codexBody);
    rt::console::info("step3 mixed outcome", rt::jsonStringify(json::object{{"strip", strip}, {"threw", outcome.threw}, {"code", outcome.code},
                                                                          {"reason", outcome.translation_reason}, {"status", outcome.status},
                                                                          {"calls", static_cast<double>(outcome.calls)}}));
    EXPECT(!outcome.threw);
    EXPECT_EQ(outcome.status, 200.0);
  }
  {
    json::array input;
    input.push_back(json::object{{"type", "message"}, {"role", "user"},
                                 {"content", json::array{json::object{{"type", "input_image"}, {"image_url", "data:image/png;base64,aGVsbG8="},
                                                                      {"detail", "high"}}}}});
    auto codexBody = step3CodexBody(step3RawRequest(std::move(input)));
    ASSERT(codexBody.has_value());
    auto outcome = co_await runStep3ClaudeBody(*codexBody);
    EXPECT(outcome.threw);
    EXPECT_EQ(outcome.code, std::string("claude_code_request_invalid"));
    EXPECT_EQ(outcome.translation_reason, std::string("message:content_unsupported"));
  }
  co_await rt::sleep(1);
}

  rt::Request step3OrchestratorRequest(std::string prompt_key, json::array input) {
    const json::object body{{"model", "ubiquity/orchestrator"}, {"input", std::move(input)}, {"stream", true},
                            {"prompt_cache_key", std::move(prompt_key)},
                            {"reasoning", json::object{{"effort", "high"}}},
                            {"tools", json::array{step3Tools(), step3ViewImageTool(), step3CollaborationTool()}}};
    return rt::Request("https://ai.ubq.fi/v1/responses",
                       {.method = "POST", .headers = rt::Headers{{"content-type", "application/json"}}, .body = rt::jsonStringify(body)});
  }

ASYNC_TEST("step3 orchestrator: Claude-only pool serves high-detail view_image and mixed history on the top candidate") {
  Fixture fixture;
  co_await fixture.seed({"claude-opus-5-6", "claude-fable-5-2", "claude-sonnet-5-6", "claude-haiku-5-5"}, false, true);
  FakeUpstream upstream([](const std::string& model, const json::object&) { return servedSse(model); });
  upstream.claude_models = {"claude-opus-5-6", "claude-fable-5-2", "claude-sonnet-5-6", "claude-haiku-5-5"};
  std::vector<json::object> claudeBodies;
  upstream.claude_handler = [&](const json::object& body) {
    claudeBodies.push_back(body);
    return claudeServedSse(std::string(rt::getString(body, "model").value_or("")), "CLAUDE_SERVED");
  };
  const rt::GlobalFetchOverride fetch(upstream.fetch);
  co_await seedOrchestratorRanking(fixture,
                                   {{"claude-opus-5-6", 99}, {"claude-fable-5-2", 98}, {"claude-sonnet-5-6", 97}, {"claude-haiku-5-5", 96}},
                                   rt::dateNow());
  orchestrator::resetRankingForTest();
  orchestrator::resetPinsForTest();

  for (const bool mixed : {false, true}) {
    if (mixed) orchestrator::resetPinsForTest();
    auto context = paid_context(mixed ? "step3-orchestrator-mixed" : "step3-orchestrator-native");
    auto response = co_await uos::responses_handler::handleResponses(
      step3OrchestratorRequest(mixed ? "step3-shape-mixed" : "step3-shape", step3RecordedShapeInput("high", false, mixed)), &context);
    ASSERT_EQ(response.status(), 200);
    EXPECT_EQ(response.headers().get("x-uos-orchestrator-served"), std::optional<std::string>("claude-opus-5-6"));
    EXPECT(upstream.models.empty());
    EXPECT(upstream.paid.empty());
    const auto telemetry = uos::openai_telemetry::getResponseTelemetry(response);
    ASSERT(telemetry && telemetry->orchestratorDecision);
    EXPECT_EQ(telemetry->orchestratorDecision->servedModel, std::optional<std::string>("claude-opus-5-6"));
    ASSERT_EQ(telemetry->orchestratorDecision->candidates.size(), std::size_t{4});
    for (const auto& candidate : telemetry->orchestratorDecision->candidates)
      EXPECT_EQ(candidate.provider, std::string("claude_code"));
    EXPECT_EQ(telemetry->orchestratorDecision->candidates.front().model, std::string("claude-opus-5-6"));
    EXPECT_EQ(telemetry->translationFailureReason, std::nullopt);
    ASSERT_EQ(claudeBodies.size(), mixed ? std::size_t{2} : std::size_t{1});
    const std::string sent = rt::jsonStringify(json::value(claudeBodies.back()));
    EXPECT(sent.find("\"name\":\"view_image\"") != std::string::npos);
    EXPECT(sent.find("\"type\":\"image\"") != std::string::npos);
    EXPECT(sent.find("aGVsbG8=") != std::string::npos);
    EXPECT(sent.find("\"detail\"") == std::string::npos);
    if (mixed) {
      EXPECT(sent.find("echo foreign") != std::string::npos);
      EXPECT(sent.find("foreign ok") != std::string::npos);
    }
    co_await response.text();
  }
  co_await rt::sleep(1);
}

ASYNC_TEST("step3 orchestrator: expired native receipts serve on the top Claude candidate") {
  Fixture fixture;
  co_await fixture.seed({"claude-opus-5-6", "claude-fable-5-2", "claude-sonnet-5-6", "claude-haiku-5-5"}, false, true);
  FakeUpstream upstream([](const std::string& model, const json::object&) { return servedSse(model); });
  upstream.claude_models = {"claude-opus-5-6", "claude-fable-5-2", "claude-sonnet-5-6", "claude-haiku-5-5"};
  std::vector<json::object> claudeBodies;
  upstream.claude_handler = [&](const json::object& body) {
    claudeBodies.push_back(body);
    return claudeServedSse(std::string(rt::getString(body, "model").value_or("")), "CLAUDE_SERVED");
  };
  const rt::GlobalFetchOverride fetch(upstream.fetch);
  co_await seedOrchestratorRanking(fixture,
                                   {{"claude-opus-5-6", 99}, {"claude-fable-5-2", 98}, {"claude-sonnet-5-6", 97}, {"claude-haiku-5-5", 96}},
                                   rt::dateNow());
  orchestrator::resetRankingForTest();
  orchestrator::resetPinsForTest();

  auto context = paid_context("step3-expired-receipt");
  const std::string replayScope = uos::paid_fallback::health::codexCacheScopeForUsageContext(&context).value_or("undefined") +
                                  ":11111111-1111-4111-8111-111111111111:22222222-2222-4222-8222-222222222222";
  uos::provider::anthropic_replay::ReplayPublication publication;
  publication.scope = replayScope;
  publication.provider = "claude_code";
  publication.model = "claude-opus-5-6";
  publication.nativeBlocks = json::array{
    json::object{{"type", "thinking"}, {"thinking", "expired synthetic thought"}, {"signature", "expired-signature"}},
    json::object{{"type", "text"}, {"text", "expired synthetic answer"}},
    json::object{{"type", "tool_use"}, {"id", "call_expired_step3"}, {"name", "exec_command"}, {"input", json::object{{"cmd", "true"}}}},
  };
  publication.output = json::array{
    json::object{{"type", "reasoning"}, {"id", "rs_resp_expired_step3_0"}, {"status", "completed"},
                 {"summary", json::array{json::object{{"type", "summary_text"}, {"text", "expired synthetic thought"}}}}},
    json::object{{"type", "message"}, {"id", "msg_resp_expired_step3_1"}, {"status", "completed"}, {"role", "assistant"},
                 {"content", json::array{json::object{{"type", "output_text"}, {"text", "expired synthetic answer"}, {"annotations", json::array{}}}}}},
    json::object{{"type", "function_call"}, {"id", "fc_resp_expired_step3_2"}, {"status", "completed"},
                 {"call_id", "call_expired_step3"}, {"name", "exec_command"}, {"arguments", "{\"cmd\":\"true\"}"}},
  };
  const uos::provider::anthropic_replay::AnthropicReplayContext replayContext{replayScope, "claude_code", "claude-opus-5-6"};
  ASSERT(uos::provider::anthropic_replay::rememberAnthropicReplay(publication));
  ASSERT(uos::provider::anthropic_replay::restoreAnthropicReplay(publication.output, replayContext).has_value());
  rt::test::clock().advance(31 * 60 * 1000);

  json::array input;
  input.push_back(json::object{{"type", "message"}, {"role", "user"}, {"content", "expired receipt prompt"}});
  for (const auto& item : publication.output) input.push_back(item);
  input.push_back(json::object{{"type", "function_call_output"}, {"call_id", "call_expired_step3"}, {"output", "expired synthetic output"}});
  input.push_back(json::object{{"type", "message"}, {"role", "user"}, {"content", "expired receipt follow-up"}});
  auto response = co_await uos::responses_handler::handleResponses(
    step3OrchestratorRequest("step3-expired-receipt", std::move(input)), &context);
  ASSERT_EQ(response.status(), 200);
  EXPECT_EQ(response.headers().get("x-uos-orchestrator-served"), std::optional<std::string>("claude-opus-5-6"));
  EXPECT(upstream.models.empty());
  EXPECT(upstream.paid.empty());
  const auto telemetry = uos::openai_telemetry::getResponseTelemetry(response);
  ASSERT(telemetry && telemetry->orchestratorDecision);
  EXPECT_EQ(telemetry->orchestratorDecision->servedModel, std::optional<std::string>("claude-opus-5-6"));
  ASSERT_EQ(telemetry->orchestratorDecision->candidates.size(), std::size_t{4});
  for (const auto& candidate : telemetry->orchestratorDecision->candidates)
    EXPECT_EQ(candidate.provider, std::string("claude_code"));
  EXPECT_EQ(telemetry->translationFailureReason, std::nullopt);
  ASSERT_EQ(claudeBodies.size(), std::size_t{1});
  const std::string sent = rt::jsonStringify(json::value(claudeBodies.front()));
  EXPECT(sent.find("expired synthetic answer") != std::string::npos);
  EXPECT(sent.find("expired synthetic output") != std::string::npos);
  EXPECT(sent.find("expired synthetic thought") == std::string::npos);
  EXPECT(sent.find("expired receipt follow-up") != std::string::npos);
  co_await response.text();
  co_await rt::sleep(1);
}

ASYNC_TEST("step3 orchestrator: translation fallback does not pin a lower-ranked model") {
  Fixture fixture;
  co_await fixture.seed({std::string(ASTRA), std::string(SOL)});
  co_await seedOrchestratorRanking(fixture, {{"gpt-6-3-astra", 99}, {"gpt-6-2-sol", 98}}, rt::dateNow());
  orchestrator::resetRankingForTest();
  orchestrator::resetPinsForTest();

  bool fail_astra = true;
  std::vector<std::string> dispatched;
  orchestrator::OrchestratorOptions options;
  options.dispatch = [&](rt::Request, const orchestrator::CandidateDefinition&, std::string model, json::object,
                         const uos::openai_telemetry::UsageContext*) -> rt::Task<rt::Response> {
    dispatched.push_back(model);
    if (model == ASTRA && fail_astra)
      co_return rt::Response(R"({"error":{"message":"no lossless representation","type":"invalid_request_error","code":"claude_code_request_invalid"}})",
                             {.status = 400, .headers = rt::Headers{{"content-type", "application/json"}}});
    co_return servedSse(model);
  };
  const json::object body{{"model", "ubiquity/orchestrator"}, {"input", std::string(PROMPT_SENTINEL)}, {"stream", true},
                          {"prompt_cache_key", "step3-translation-pin"}, {"reasoning", json::object{{"effort", "medium"}}}};
  const rt::Request req("https://ai.ubq.fi/v1/responses",
                        {.method = "POST", .headers = rt::Headers{{"content-type", "application/json"}}, .body = rt::jsonStringify(body)});

  {
    auto context = paid_context("step3-translation-pin-first");
    auto response = co_await orchestrator::handleOrchestratorResponses(req, body, &context, options);
    EXPECT_EQ(response.status(), 200);
    EXPECT_EQ(response.headers().get("x-uos-orchestrator-served"), std::optional<std::string>(std::string(SOL)));
    EXPECT_EQ(dispatched, (std::vector<std::string>{std::string(ASTRA), std::string(SOL)}));
    EXPECT(!orchestrator::conversationPin("step3-translation-pin", rt::dateNow()));
    EXPECT_EQ(orchestrator::pinCountForTest(), std::size_t{0});
    co_await response.text();
  }
  {
    fail_astra = false;
    dispatched.clear();
    auto context = paid_context("step3-translation-pin-second");
    auto response = co_await orchestrator::handleOrchestratorResponses(req, body, &context, options);
    EXPECT_EQ(response.status(), 200);
    EXPECT_EQ(response.headers().get("x-uos-orchestrator-served"), std::optional<std::string>(std::string(ASTRA)));
    EXPECT_EQ(dispatched, (std::vector<std::string>{std::string(ASTRA)}));
    EXPECT_EQ(orchestrator::pinCountForTest(), std::size_t{1});
    EXPECT_EQ(orchestrator::conversationPin("step3-translation-pin", rt::dateNow()), std::optional<std::string>(std::string(ASTRA)));
    co_await response.text();
  }
  {
    dispatched.clear();
    auto context = paid_context("step3-translation-pin-third");
    auto response = co_await orchestrator::handleOrchestratorResponses(req, body, &context, options);
    EXPECT_EQ(response.status(), 200);
    EXPECT_EQ(response.headers().get("x-uos-orchestrator-served"), std::optional<std::string>(std::string(ASTRA)));
    EXPECT_EQ(dispatched, (std::vector<std::string>{std::string(ASTRA)}));
    EXPECT_EQ(orchestrator::pinCountForTest(), std::size_t{1});
    EXPECT_EQ(orchestrator::conversationPin("step3-translation-pin", rt::dateNow()), std::optional<std::string>(std::string(ASTRA)));
    co_await response.text();
  }
  co_await rt::sleep(1);
}

ASYNC_TEST("step3 orchestrator: residual translation failures report a content-free reason") {
  Fixture fixture;
  co_await fixture.seed({"claude-opus-5-6", "claude-fable-5-2", "claude-sonnet-5-6", "claude-haiku-5-5"}, false, true);
  FakeUpstream upstream([](const std::string& model, const json::object&) { return servedSse(model); });
  upstream.claude_models = {"claude-opus-5-6", "claude-fable-5-2", "claude-sonnet-5-6", "claude-haiku-5-5"};
  upstream.claude_handler = [](const json::object& body) { return claudeServedSse(std::string(rt::getString(body, "model").value_or("")), "CLAUDE_SERVED"); };
  const rt::GlobalFetchOverride fetch(upstream.fetch);
  co_await seedOrchestratorRanking(fixture, {{"claude-opus-5-6", 99}, {"claude-fable-5-2", 98}, {"claude-sonnet-5-6", 97}, {"claude-haiku-5-5", 96}}, rt::dateNow());
  orchestrator::resetRankingForTest();
  orchestrator::resetPinsForTest();
  json::array input;
  input.push_back(json::object{{"type", "message"}, {"role", "user"},
                               {"content", json::array{json::object{{"type", "input_image"}, {"image_url", "data:image/png;base64,aGVsbG8="}, {"detail", "high"}}}}});
  auto context = paid_context("step3-residual-translation");
  auto response = co_await uos::responses_handler::handleResponses(step3OrchestratorRequest("step3-residual", std::move(input)), &context);
  EXPECT_EQ(response.status(), 400);
  EXPECT(upstream.models.empty());
  const auto telemetry = uos::openai_telemetry::getResponseTelemetry(response);
  ASSERT(telemetry);
  EXPECT_EQ(telemetry->translationFailureReason, std::optional<std::string>("message:content_unsupported"));
  co_await response.text();
  co_await rt::sleep(1);
}

ASYNC_TEST("orchestrator handler: Codex context and unsupported-input rejections fall through before semantic output") {
  Fixture fixture;
  co_await fixture.seed({std::string(ASTRA), std::string(SOL)});
  const auto rejected = buildDelayedReasoningFrames(ASTRA, "resp_context_rejected", true);
  std::string stream;
  for (std::size_t i = 0; i + 1 < rejected.frames.size(); ++i) stream += rejected.frames[i];
  stream += event("error", {{"code", "context_length_exceeded"}, {"message", "Context length exceeded."}, {"param", nullptr}});
  bool unsupported = false;
  FakeUpstream upstream([&](const std::string& model, const json::object&) {
    if (model == SOL) return servedSse(model);
    if (unsupported) return rt::Response::json(json::object{{"error", json::object{
      {"code", "unsupported_input"}, {"message", "Unsupported input on this candidate."}}}}, rt::ResponseInit{.status = 400});
    return rt::Response(stream, {.headers = rt::Headers{{"content-type", "text/event-stream"}}});
  });
  const rt::GlobalFetchOverride fetch(upstream.fetch);
  for (const bool chat : {false, true}) {
    const std::string key = chat ? "codex-unsupported-input" : "codex-context-rejected";
    auto context = paid_context(key);
    const json::object body{{"model", orchestrator::MODEL_ID}, {"prompt_cache_key", key},
                            {"messages", json::array{json::object{{"role", "user"}, {"content", "hello"}}}}};
    const rt::Request chatRequest("https://ai.ubq.fi/v1/chat/completions",
      {.method = "POST", .headers = rt::Headers{{"content-type", "application/json"}}, .body = rt::jsonStringify(body)});
    auto task = chat ? uos::chat::envelope::handleChatCompletions(chatRequest, &context)
                     : uos::responses_handler::handleResponses(request(key, "medium"), &context);
    const auto response = co_await std::move(task);
    ASSERT_EQ(response.status(), 200);
    EXPECT((co_await response.text()).find("SOL_SERVED") != std::string::npos);
    const auto telemetry = uos::openai_telemetry::getResponseTelemetry(response);
    ASSERT(telemetry && telemetry->orchestratorDecision);
    EXPECT_EQ(telemetry->orchestratorDecision->candidates[0].reason, chat ? "translation" : "context_window");
    EXPECT(!orchestrator::conversationPin(key, rt::dateNow()));
    unsupported = true;
  }
  EXPECT_EQ(upstream.models, (std::vector<std::string>{std::string(ASTRA), std::string(SOL), std::string(ASTRA), std::string(SOL)}));
  EXPECT((co_await orchestrator::loadCooldowns()).empty());
  EXPECT(upstream.paid.empty());
}

ASYNC_TEST("orchestrator handler: Claude Messages context and unsupported input fall through without cooldown") {
  Fixture fixture;
  co_await fixture.seed({std::string(ASTRA)}, false, true);
  co_await seedOrchestratorRanking(fixture, {{"claude-opus-5-6", 60}, {"gpt-6-3-astra", 50}}, rt::dateNow());
  FakeUpstream upstream([](const std::string& model, const json::object&) { return servedSse(model, "CODEX_SERVED"); });
  upstream.claude_models = {"claude-opus-5-6"};
  std::size_t attempts = 0;
  upstream.claude_handler = [&](const json::object&) {
    const bool http = attempts++ == 0;
    const json::object body{{"type", "error"}, {"error", json::object{{"type", "invalid_request_error"},
      {"message", http ? "prompt is too long: 1100000 tokens > 1000000 maximum" : "Unsupported input for this model."}}}};
    if (http) return rt::Response::json(body, rt::ResponseInit{.status = 400});
    return rt::Response("event: error\ndata: " + rt::jsonStringify(body) + "\n\n",
                        {.headers = rt::Headers{{"content-type", "text/event-stream"}}});
  };
  const rt::GlobalFetchOverride fetch(upstream.fetch);
  for (const auto* reason : {"context_window", "translation"}) {
    auto context = paid_context(reason);
    const auto response = co_await uos::responses_handler::handleResponses(request(reason, "high"), &context);
    ASSERT_EQ(response.status(), 200);
    EXPECT((co_await response.text()).find("CODEX_SERVED") != std::string::npos);
    EXPECT_EQ(response.headers().get("x-uos-orchestrator-attempts"),
              std::optional<std::string>("claude-opus-5-6:" + std::string(reason) + "," + std::string(ASTRA) + ":served"));
    EXPECT(!orchestrator::conversationPin(reason, rt::dateNow()));
  }
  EXPECT_EQ(attempts, std::size_t{2});
  EXPECT_EQ(upstream.models, (std::vector<std::string>{std::string(ASTRA), std::string(ASTRA)}));
  EXPECT((co_await orchestrator::loadCooldowns()).empty());
  EXPECT(upstream.paid.empty());
}

ASYNC_TEST("orchestrator handler: native Codex receives one compaction terminal after every candidate exceeds context") {
  Fixture fixture;
  co_await fixture.seed({std::string(ASTRA), std::string(SOL)});
  FakeUpstream upstream([](const std::string&, const json::object&) {
    return rt::Response::json(json::object{{"error", json::object{{"code", "context_length_exceeded"}, {"message", "Too long"}}}},
                              rt::ResponseInit{.status = 400});
  });
  const rt::GlobalFetchOverride fetch(upstream.fetch);
  const json::object body{{"model", orchestrator::MODEL_ID}, {"input", "hello"}, {"stream", true}};
  const rt::Request request("https://ai.ubq.fi/v1/responses", {.method = "POST", .headers = rt::Headers{
    {"content-type", "application/json"}, {"x-codex-turn-metadata", R"({"session_id":"s","thread_id":"t","turn_id":"u"})"}},
    .body = rt::jsonStringify(body)});
  auto context = paid_context("native-compaction");
  std::size_t terminals = 0;
  context.onTerminalUsage = [&](std::optional<uos::openai_telemetry::UsageTokens> usage, bool completed) {
    EXPECT(!usage);
    EXPECT(!completed);
    ++terminals;
  };
  const auto response = co_await uos::responses_handler::handleResponses(request, &context);
  ASSERT_EQ(response.status(), 200);
  ASSERT(response.body());
  auto iterator = uos::responses_stream::readResponsesStream(*response.body());
  const auto created = co_await iterator.next();
  const auto failed = co_await iterator.next();
  ASSERT(created.value && failed.value);
  EXPECT_EQ(created.value->type, "response.created");
  EXPECT_EQ(failed.value->type, "response.failed");
  const auto* error = uos::responses_stream::responsesFailurePayload(*failed.value);
  ASSERT(error);
  EXPECT_EQ(rt::getString(*error, "code"), orchestrator::CONTEXT_LENGTH_EXCEEDED);
  EXPECT((co_await iterator.next()).done);
  EXPECT_EQ(terminals, std::size_t{1});
  EXPECT_EQ(upstream.models, (std::vector<std::string>{std::string(ASTRA), std::string(SOL)}));
  EXPECT((co_await orchestrator::loadCooldowns()).empty());
  EXPECT(!response.headers().get("x-uos-orchestrator-served"));
  EXPECT(upstream.paid.empty());
}

ASYNC_TEST("orchestrator handler: cooldown skips allow compaction after local or upstream context overflow") {
  Fixture fixture;
  co_await fixture.seed({std::string(ASTRA), std::string(SOL)});
  co_await rewriteCodexSnapshot(fixture, [](json::array& models) {
    auto& astra = models.front().as_object();
    astra["context_window"] = 500;
    astra["max_context_window"] = 500;
  });
  const double until = rt::dateNow() + 60'000;
  co_await fixture.put(rt::KvKey{"uos_ai", "orchestrator_model_health", "v1"},
                       json::object{{"rows", json::array{json::object{{"model", SOL}, {"failure_class", "rate_limit"}, {"until_ms", until}}}}});

  FakeUpstream upstream([](const std::string& model, const json::object&) {
    EXPECT_EQ(model, ASTRA);
    return providerRequestError(400, "Provider context rejection", "context_length_exceeded");
  });
  const rt::GlobalFetchOverride fetch(upstream.fetch);
  const std::string key = "context-with-cooldown";
  orchestrator::recordConversationPin(key, ASTRA, rt::dateNow());
  std::string longInput;
  for (int i = 0; i < 600; ++i) longInput += " hello";

  for (const bool local : {true, false}) {
    for (const bool streaming : {true, false}) {
      upstream.models.clear();
      const json::object body{{"model", orchestrator::MODEL_ID}, {"input", local ? longInput : "hello"}, {"stream", streaming},
                              {"prompt_cache_key", key}};
      const rt::Request req("https://ai.ubq.fi/v1/responses", {.method = "POST", .headers = rt::Headers{
        {"content-type", "application/json"}, {"x-codex-turn-metadata", R"({"session_id":"s","thread_id":"t","turn_id":"u"})"}},
        .body = rt::jsonStringify(body)});
      auto context = paid_context(key);
      std::size_t terminals = 0;
      context.onTerminalUsage = [&](std::optional<uos::openai_telemetry::UsageTokens> usage, bool completed) {
        EXPECT(!usage);
        EXPECT(!completed);
        ++terminals;
      };
      const auto response = co_await uos::responses_handler::handleResponses(req, &context);
      EXPECT(!response.headers().get("retry-after"));
      EXPECT(!response.headers().get("x-uos-orchestrator-served"));
      if (streaming) {
        ASSERT_EQ(response.status(), 200);
        ASSERT(response.body());
        auto iterator = uos::responses_stream::readResponsesStream(*response.body());
        const auto created = co_await iterator.next();
        const auto failed = co_await iterator.next();
        ASSERT(created.value && failed.value);
        EXPECT_EQ(created.value->type, "response.created");
        EXPECT_EQ(failed.value->type, "response.failed");
        const auto* error = uos::responses_stream::responsesFailurePayload(*failed.value);
        ASSERT(error);
        EXPECT_EQ(rt::getString(*error, "code"), orchestrator::CONTEXT_LENGTH_EXCEEDED);
        EXPECT((co_await iterator.next()).done);
        EXPECT_EQ(terminals, std::size_t{1});
      } else {
        ASSERT_EQ(response.status(), 400);
        const auto payload = co_await response.json();
        const auto* error = rt::getObject(payload, "error");
        ASSERT(error);
        EXPECT_EQ(rt::getString(*error, "code"), orchestrator::CONTEXT_LENGTH_EXCEEDED);
        EXPECT_EQ(rt::getString(*error, "message"),
                  "The input exceeds the context window of every available orchestrator candidate.");
      }
      const auto telemetry = uos::openai_telemetry::getResponseTelemetry(response);
      ASSERT(telemetry && telemetry->orchestratorDecision);
      const auto& candidates = telemetry->orchestratorDecision->candidates;
      ASSERT_EQ(candidates.size(), std::size_t{2});
      EXPECT_EQ(candidates[0].reason, "context_window");
      EXPECT_EQ(candidates[0].outcome, local ? "skipped" : "attempted");
      EXPECT_EQ(candidates[1].reason, "cooldown");
      EXPECT_EQ(candidates[1].outcome, "skipped");
      EXPECT_EQ(upstream.models.size(), local ? std::size_t{0} : std::size_t{1});
      EXPECT_EQ(orchestrator::conversationPin(key, rt::dateNow()), std::optional<std::string>(ASTRA));
    }
  }
  const auto cooldowns = co_await orchestrator::loadCooldowns();
  ASSERT_EQ(cooldowns.size(), std::size_t{1});
  EXPECT_EQ(cooldowns.front().model, SOL);
  EXPECT_EQ(cooldowns.front().failure_class, "rate_limit");
  EXPECT_EQ(cooldowns.front().until_ms, until);
  EXPECT(upstream.paid.empty());
}

ASYNC_TEST("orchestrator handler: a non-context rejection prevents compaction alongside overflow and cooldown") {
  constexpr std::string_view LUNA = "gpt-6-luna";
  Fixture fixture;
  co_await fixture.seed({std::string(ASTRA), std::string(SOL), std::string(LUNA)});
  const double now = rt::dateNow();
  co_await seedOrchestratorRanking(fixture, {{"gpt-6-2-sol", 99}, {"gpt-6-3-astra", 98}, {"gpt-6-luna", 97}}, now);
  co_await fixture.put(rt::KvKey{"uos_ai", "orchestrator_model_health", "v1"},
                       json::object{{"rows", json::array{json::object{{"model", LUNA}, {"failure_class", "rate_limit"},
                                                                     {"until_ms", now + 60'000}}}}});
  FakeUpstream upstream([](const std::string& model, const json::object&) {
    if (model == SOL) return providerRequestError(422, "Original refusal", "original_refusal");
    return providerRequestError(400, "Provider context rejection", "context_length_exceeded");
  });
  const rt::GlobalFetchOverride fetch(upstream.fetch);

  for (const bool streaming : {true, false}) {
    upstream.models.clear();
    auto req = request("mixed-orchestrator-rejection", "medium", streaming);
    req.headers().set("x-codex-turn-metadata", R"({"session_id":"s","thread_id":"t","turn_id":"u"})");
    auto context = paid_context("mixed-orchestrator-rejection");
    const auto response = co_await uos::responses_handler::handleResponses(req, &context);
    EXPECT_EQ(response.status(), 422);
    const auto payload = co_await response.json();
    const auto* error = rt::getObject(payload, "error");
    ASSERT(error);
    EXPECT_EQ(rt::getString(*error, "code"), "original_refusal");
    EXPECT_EQ(upstream.models, (std::vector<std::string>{std::string(SOL), std::string(ASTRA)}));
  }
  const auto cooldowns = co_await orchestrator::loadCooldowns();
  ASSERT_EQ(cooldowns.size(), std::size_t{1});
  EXPECT_EQ(cooldowns.front().model, LUNA);
  EXPECT(orchestrator::pinCountForTest() == std::size_t{0});
  EXPECT(upstream.paid.empty());
}

ASYNC_TEST("orchestrator handler: buffered Responses never retries a context failure after semantic output") {
  Fixture fixture;
  co_await fixture.seed({std::string(ASTRA), std::string(SOL)});
  FakeUpstream upstream([](const std::string& model, const json::object&) {
    if (model == SOL) return servedSse(model);
    return rt::Response(event("response.created", {{"response", json::object{{"id", "resp_partial"}}}}) +
      event("response.output_text.delta", {{"response_id", "resp_partial"}, {"item_id", "msg_0"},
        {"output_index", 0}, {"content_index", 0}, {"delta", "VISIBLE"}}) +
      event("error", {{"code", "context_length_exceeded"}, {"message", "Too long after visible output"}, {"param", nullptr}}),
      {.headers = rt::Headers{{"content-type", "text/event-stream"}}});
  });
  const rt::GlobalFetchOverride fetch(upstream.fetch);
  auto context = paid_context("buffered-context-committed");
  const auto response = co_await uos::responses_handler::handleResponses(request("buffered-context-committed", "high", false), &context);
  EXPECT_EQ(response.status(), 502);
  EXPECT((co_await response.text()).find("context_length_exceeded") != std::string::npos);
  EXPECT_EQ(upstream.models, (std::vector<std::string>{std::string(ASTRA)}));
  EXPECT(upstream.paid.empty());
}

ASYNC_TEST("Claude Chat omits empty system blocks for direct and orchestrated requests") {
  static constexpr std::string_view MODEL = "claude-opus-5-6";
  Fixture fixture;
  co_await fixture.seed({std::string(ASTRA)}, false, true);
  co_await seedOrchestratorRanking(fixture, {{"claude-opus-5-6", 65}, {"gpt-6-3-astra", 61}}, rt::dateNow());
  FakeUpstream upstream([](const std::string& model, const json::object&) { return servedSse(model); });
  upstream.claude_models = {std::string(MODEL)};
  std::vector<json::object> nativeBodies;
  upstream.claude_handler = [&](const json::object& body) {
    nativeBodies.push_back(body);
    if (const auto* system = rt::getArray(body, "system")) {
      for (const auto& block : *system) if (rt::getString(block, "text") == "")
        return providerRequestError(400, "system: text content blocks must be non-empty", "invalid_request_error");
    }
    return claudeServedSse(MODEL, "CLAUDE_CHAT_OK");
  };
  const rt::GlobalFetchOverride fetch(upstream.fetch);
  for (const auto model : {MODEL, orchestrator::MODEL_ID}) {
    for (const bool emptySystem : {false, true}) {
      json::array messages;
      if (emptySystem) messages.push_back(json::object{{"role", "system"}, {"content", ""}});
      messages.push_back(json::object{{"role", "user"}, {"content", "hello"}});
      const json::object body{{"model", model}, {"messages", std::move(messages)}};
      const rt::Request req("https://ai.ubq.fi/v1/chat/completions",
        {.method = "POST", .headers = rt::Headers{{"content-type", "application/json"}}, .body = rt::jsonStringify(body)});
      auto context = paid_context("claude-chat-no-system-text");
      const auto response = co_await uos::chat::envelope::handleChatCompletions(req, &context);
      ASSERT_EQ(response.status(), 200);
      EXPECT((co_await response.text()).find("CLAUDE_CHAT_OK") != std::string::npos);
      ASSERT(!nativeBodies.empty());
      EXPECT_EQ(rt::getString(nativeBodies.back(), "model"), MODEL);
      if (const auto* system = rt::getArray(nativeBodies.back(), "system")) {
        EXPECT(!system->empty());
        for (const auto& block : *system) EXPECT(!rt::getString(block, "text").value_or("").empty());
      }
    }
  }
  EXPECT_EQ(nativeBodies.size(), std::size_t{4});
  EXPECT(upstream.models.empty());
  EXPECT(upstream.paid.empty());
}

ASYNC_TEST("direct Claude Chat rejects an explicitly requested unsupported none effort before transport") {
  Fixture fixture;
  co_await fixture.seed({std::string(ASTRA)}, false, true);
  FakeUpstream upstream([](const std::string& model, const json::object&) { return servedSse(model); });
  upstream.claude_models = {"claude-opus-5-6"};
  int claudeDispatches = 0;
  upstream.claude_handler = [&](const json::object&) {
    ++claudeDispatches;
    return claudeServedSse("claude-opus-5-6", "UNEXPECTED_DISPATCH");
  };
  const rt::GlobalFetchOverride fetch(upstream.fetch);
  const json::object body{{"model", "claude-opus-5-6"},
                          {"reasoning_effort", "none"},
                          {"messages", json::array{json::object{{"role", "user"}, {"content", "hello"}}}}};
  const rt::Request req("https://ai.ubq.fi/v1/chat/completions",
    {.method = "POST", .headers = rt::Headers{{"content-type", "application/json"}}, .body = rt::jsonStringify(body)});
  auto context = paid_context("claude-chat-default-none");
  const auto response = co_await uos::chat::envelope::handleChatCompletions(req, &context);
  EXPECT_EQ(response.status(), 400);
  const auto payload = co_await response.json();
  ASSERT(rt::getObject(payload, "error"));
  EXPECT_EQ(rt::getString(*rt::getObject(payload, "error"), "code"), "claude_code_request_invalid");
  const auto telemetry = uos::openai_telemetry::getResponseTelemetry(response);
  ASSERT(telemetry);
  EXPECT_EQ(telemetry->translationFailureReason, std::optional<std::string>("reasoning:unsupported_configuration"));
  EXPECT_EQ(claudeDispatches, 0);
  EXPECT(upstream.models.empty());
  EXPECT(upstream.paid.empty());
}


ASYNC_TEST("orchestrator catalog: live pool window and visibility agree across exact, public, capabilities and admin shapes") {
  Fixture fixture;
  co_await fixture.seed({"gpt-6-luna"});
  FakeUpstream upstream([](const std::string& model, const json::object&) { return servedSse(model); });
  const rt::GlobalFetchOverride fetch(upstream.fetch);
  const rt::Request catalog_request("https://ai.ubq.fi/v1/models?client_version=0.170.0");
  const auto generation = co_await uos::catalog::store::getAuthGeneration(*fixture.store);

  const auto setWindow = [](json::array& models, double window) {
    for (auto& row : models) {
      if (!row.is_object()) continue;
      auto& record = row.as_object();
      if (rt::getString(record, "slug") != std::optional<std::string_view>("gpt-6-luna")) continue;
      record["context_window"] = window;
      record["max_context_window"] = window;
    }
  };
  const auto storeExactCatalog = [&](double window) -> rt::Task<void> {
    const json::array models{json::object{
      {"slug", "gpt-6-luna"}, {"display_name", "gpt-6-luna"}, {"owned_by", "openai"},
      {"created", 1'735'689'600.0}, {"context_window", window}, {"max_context_window", window},
      {"default_reasoning_level", "medium"},
      {"supported_reasoning_levels", json::array{"low", "medium", "high", "xhigh", "max"}}}};
    const std::string body = rt::jsonStringify(json::object{{"client_version", "0.170.0"}, {"models", models}});
    const bool stored = co_await uos::catalog::store::storeCodexCatalog(*fixture.store,
      {.clientVersion = "0.170.0", .authGeneration = generation, .body = body, .fetchedAtMs = rt::dateNow()});
    EXPECT(stored);
    uos::catalog::store::resetCodexCatalogMemoForTest();
  };
  const auto findRow = [](const json::value& payload, std::string_view field, std::string_view key, std::string_view id) -> const json::object* {
    const auto* rows = rt::getArray(payload, field);
    if (!rows) return nullptr;
    for (const auto& row : *rows) {
      if (rt::getString(row, key) == std::optional<std::string_view>(id)) return row.if_object();
    }
    return nullptr;
  };
  const auto checkAdvertised = [&](double window, double compact) -> rt::Task<void> {
    auto exactResponse = co_await uos::catalog::index::handleCodexCatalogModels(catalog_request, "0.170.0");
    EXPECT_EQ(exactResponse.status(), 200);
    const auto exactPayload = co_await exactResponse.json();
    const auto* exactRow = findRow(exactPayload, "models", "slug", orchestrator::MODEL_ID);
    ASSERT(exactRow);
    EXPECT_EQ(rt::getNumber(*exactRow, "context_window"), std::optional<double>(window));
    EXPECT_EQ(rt::getNumber(*exactRow, "max_context_window"), std::optional<double>(window));
    EXPECT_EQ(rt::getNumber(*exactRow, "auto_compact_token_limit"), std::optional<double>(compact));

    auto publicResponse = co_await uos::models::catalog::handlePublicModelCatalog();
    EXPECT_EQ(publicResponse.status(), 200);
    const auto publicPayload = co_await publicResponse.json();
    const auto* publicRow = findRow(publicPayload, "data", "id", orchestrator::MODEL_ID);
    ASSERT(publicRow);
    EXPECT_EQ(rt::getNumber(*publicRow, "context_window_tokens"), std::optional<double>(window));
    EXPECT_EQ(rt::getNumber(*publicRow, "max_context_window_tokens"), std::optional<double>(window));
    EXPECT_EQ(rt::getNumber(*publicRow, "auto_compact_token_limit_tokens"), std::optional<double>(compact));

    auto capabilitiesResponse = co_await uos::models::catalog::handleModelCapabilities();
    EXPECT_EQ(capabilitiesResponse.status(), 200);
    const auto capabilitiesPayload = co_await capabilitiesResponse.json();
    const auto* capabilitiesRow = findRow(capabilitiesPayload, "data", "id", orchestrator::MODEL_ID);
    ASSERT(capabilitiesRow);
    EXPECT_EQ(rt::getNumber(*capabilitiesRow, "context_window_tokens"), std::optional<double>(window));
    EXPECT_EQ(rt::getNumber(*capabilitiesRow, "max_context_window_tokens"), std::optional<double>(window));
    EXPECT_EQ(rt::getNumber(*capabilitiesRow, "auto_compact_token_limit_tokens"), std::optional<double>(compact));

    const auto snapshot = co_await uos::models::catalog::buildModelCatalogSnapshot();
    const auto snapshotPayload = json::value_from(snapshot);
    const auto* adminRow = findRow(snapshotPayload, "models", "id", orchestrator::MODEL_ID);
    ASSERT(adminRow);
    EXPECT_EQ(rt::getNumber(*adminRow, "context_window_tokens"), std::optional<double>(window));
    EXPECT_EQ(rt::getNumber(*adminRow, "max_context_window_tokens"), std::optional<double>(window));
    EXPECT_EQ(rt::getNumber(*adminRow, "auto_compact_token_limit_tokens"), std::optional<double>(compact));
  };
  const auto checkHidden = [&]() -> rt::Task<void> {
    auto exactResponse = co_await uos::catalog::index::handleCodexCatalogModels(catalog_request, "0.170.0");
    EXPECT_EQ(exactResponse.status(), 200);
    const auto exactPayload = co_await exactResponse.json();
    EXPECT(!findRow(exactPayload, "models", "slug", orchestrator::MODEL_ID));

    auto publicResponse = co_await uos::models::catalog::handlePublicModelCatalog();
    EXPECT_EQ(publicResponse.status(), 200);
    const auto publicPayload = co_await publicResponse.json();
    EXPECT(!findRow(publicPayload, "data", "id", orchestrator::MODEL_ID));

    auto capabilitiesResponse = co_await uos::models::catalog::handleModelCapabilities();
    EXPECT_EQ(capabilitiesResponse.status(), 200);
    const auto capabilitiesPayload = co_await capabilitiesResponse.json();
    EXPECT(!findRow(capabilitiesPayload, "data", "id", orchestrator::MODEL_ID));

    // The admin configuration snapshot keeps the configured route even when the
    // saved provider selection cannot serve it.
    const auto snapshot = co_await uos::models::catalog::buildModelCatalogSnapshot();
    const auto snapshotPayload = json::value_from(snapshot);
    EXPECT(findRow(snapshotPayload, "models", "id", orchestrator::MODEL_ID));
  };

  co_await rewriteCodexSnapshot(fixture, [&](json::array& models) { setWindow(models, 900'000.0); });
  co_await storeExactCatalog(900'000.0);
  orchestrator::resetRankingForTest();
  co_await checkAdvertised(900'000.0, 810'000.0);

  co_await rewriteCodexSnapshot(fixture, [&](json::array& models) { setWindow(models, 1'050'000.0); });
  co_await storeExactCatalog(1'050'000.0);
  orchestrator::resetRankingForTest();
  co_await checkAdvertised(1'000'000.0, 900'000.0);

  using SelectionIds = std::vector<std::string>;
  for (const SelectionIds& providers : {SelectionIds{"ubiquity", "openlux"}, SelectionIds{"ubiquity", "gemini"}, SelectionIds{"codex"}}) {
    (void)co_await selection::storeProviderSelection(fixture.store, providers);
    selection::resetProviderSelectionCacheForTest();
    orchestrator::resetRankingForTest();
    co_await checkHidden();
  }
}

ASYNC_TEST("orchestrator catalog: a KV-backed Claude selection keeps the route visible across catalog shapes") {
  Fixture fixture;
  co_await fixture.seed({std::string(ASTRA)}, false, true);
  // Remove the Codex account so the deployment has Claude credentials only.
  auto deleting = fixture.store->delete_(uos::codex::auth::CODEX_AUTH_POOL_KV_KEY);
  co_await std::move(deleting);
  uos::codex::auth::resetCodexAuthCacheForTest();
  FakeUpstream upstream([](const std::string& model, const json::object&) { return servedSse(model); });
  upstream.claude_models = {"claude-opus-5-6"};
  const rt::GlobalFetchOverride fetch(upstream.fetch);
  (void)co_await selection::storeProviderSelection(fixture.store, {"ubiquity", "claude_code"});
  selection::resetProviderSelectionCacheForTest();
  orchestrator::resetRankingForTest();

  const rt::Request catalog_request("https://ai.ubq.fi/v1/models?client_version=0.170.0");
  const auto generation = co_await uos::catalog::store::getAuthGeneration(*fixture.store);
  const json::array models{json::object{
    {"slug", "gpt-6-luna"}, {"display_name", "gpt-6-luna"}, {"owned_by", "openai"},
    {"created", 1'735'689'600.0}, {"context_window", 1'000'000.0}, {"max_context_window", 1'000'000.0},
    {"default_reasoning_level", "medium"},
    {"supported_reasoning_levels", json::array{"low", "medium", "high", "xhigh", "max"}}}};
  const std::string body = rt::jsonStringify(json::object{{"client_version", "0.170.0"}, {"models", models}});
  const bool stored = co_await uos::catalog::store::storeCodexCatalog(*fixture.store,
    {.clientVersion = "0.170.0", .authGeneration = generation, .body = body, .fetchedAtMs = rt::dateNow()});
  EXPECT(stored);
  uos::catalog::store::resetCodexCatalogMemoForTest();

  const auto findRow = [](const json::value& payload, std::string_view field, std::string_view key, std::string_view id) -> const json::object* {
    const auto* rows = rt::getArray(payload, field);
    if (!rows) return nullptr;
    for (const auto& row : *rows) {
      if (rt::getString(row, key) == std::optional<std::string_view>(id)) return row.if_object();
    }
    return nullptr;
  };

  auto exactResponse = co_await uos::catalog::index::handleCodexCatalogModels(catalog_request, "0.170.0");
  EXPECT_EQ(exactResponse.status(), 200);
  const auto exactPayload = co_await exactResponse.json();
  const auto* exactRow = findRow(exactPayload, "models", "slug", orchestrator::MODEL_ID);
  ASSERT(exactRow);
  EXPECT_EQ(rt::getNumber(*exactRow, "context_window"), std::optional<double>(1'000'000.0));
  EXPECT_EQ(rt::getNumber(*exactRow, "auto_compact_token_limit"), std::optional<double>(900'000.0));

  auto listResponse = co_await uos::models::catalog::handleModels();
  EXPECT_EQ(listResponse.status(), 200);
  const auto listPayload = co_await listResponse.json();
  ASSERT(findRow(listPayload, "data", "id", orchestrator::MODEL_ID));

  auto publicResponse = co_await uos::models::catalog::handlePublicModelCatalog();
  EXPECT_EQ(publicResponse.status(), 200);
  const auto publicPayload = co_await publicResponse.json();
  ASSERT(findRow(publicPayload, "data", "id", orchestrator::MODEL_ID));

  auto capabilitiesResponse = co_await uos::models::catalog::handleModelCapabilities();
  EXPECT_EQ(capabilitiesResponse.status(), 200);
  const auto capabilitiesPayload = co_await capabilitiesResponse.json();
  ASSERT(findRow(capabilitiesPayload, "data", "id", orchestrator::MODEL_ID));

  const auto snapshot = co_await uos::models::catalog::buildModelCatalogSnapshot();
  const auto snapshotPayload = json::value_from(snapshot);
  ASSERT(findRow(snapshotPayload, "models", "id", orchestrator::MODEL_ID));

  // Issue #1640: the admin snapshot retains the configured route even when the
  // saved selection disables both providers that can serve the orchestrator.
  (void)co_await selection::storeProviderSelection(fixture.store, {"openlux"});
  selection::resetProviderSelectionCacheForTest();
  orchestrator::resetRankingForTest();
  const auto hiddenSnapshot = co_await uos::models::catalog::buildModelCatalogSnapshot();
  const auto hiddenSnapshotPayload = json::value_from(hiddenSnapshot);
  ASSERT(findRow(hiddenSnapshotPayload, "models", "id", orchestrator::MODEL_ID));

  auto hiddenExact = co_await uos::catalog::index::handleCodexCatalogModels(catalog_request, "0.170.0");
  EXPECT_EQ(hiddenExact.status(), 200);
  const auto hiddenExactPayload = co_await hiddenExact.json();
  EXPECT(!findRow(hiddenExactPayload, "models", "slug", orchestrator::MODEL_ID));
  auto hiddenPublic = co_await uos::models::catalog::handlePublicModelCatalog();
  EXPECT_EQ(hiddenPublic.status(), 200);
  const auto hiddenPublicPayload = co_await hiddenPublic.json();
  EXPECT(!findRow(hiddenPublicPayload, "data", "id", orchestrator::MODEL_ID));
  auto hiddenCapabilities = co_await uos::models::catalog::handleModelCapabilities();
  EXPECT_EQ(hiddenCapabilities.status(), 200);
  const auto hiddenCapabilitiesPayload = co_await hiddenCapabilities.json();
  EXPECT(!findRow(hiddenCapabilitiesPayload, "data", "id", orchestrator::MODEL_ID));
}


ASYNC_TEST("orchestrator handler: durable conversation pin preserves provider state across a restart") {
  Fixture fixture;
  co_await fixture.seed({std::string(ASTRA), std::string(SOL)});
  co_await seedOrchestratorRanking(fixture, {{"gpt-6-3-astra", 99}, {"gpt-6-2-sol", 98}}, rt::dateNow());
  orchestrator::resetRankingForTest();
  FakeUpstream upstream([](const std::string& model, const json::object&) { return servedSse(model); });
  const rt::GlobalFetchOverride fetch(upstream.fetch);
  const json::object body{{"model", orchestrator::MODEL_ID}, {"stream", true}, {"prompt_cache_key", "durable-conversation"},
                          {"reasoning", json::object{{"effort", "high"}}},
                          {"input", json::array{json::object{{"type", "reasoning"}, {"encrypted_content", "opaque"}},
                                                json::object{{"type", "message"}, {"role", "user"},
                                                             {"content", json::array{json::object{{"type", "input_text"}, {"text", std::string(PROMPT_SENTINEL)}}}}}}}};
  co_await orchestrator::persistConversationPin("durable-conversation", SOL, rt::dateNow());

  const auto send = [&](const char* request_id) -> rt::Task<std::optional<std::string>> {
    const rt::Request req("https://ai.ubq.fi/v1/responses",
                          {.method = "POST", .headers = rt::Headers{{"content-type", "application/json"}}, .body = rt::jsonStringify(body)});
    auto context = paid_context(request_id);
    auto response = co_await uos::responses_handler::handleResponses(req, &context);
    EXPECT_EQ(response.status(), 200);
    EXPECT_EQ(response.headers().get("x-uos-orchestrator-served"), std::optional<std::string>(std::string(SOL)));
    const auto telemetry = uos::openai_telemetry::getResponseTelemetry(response);
    if (!telemetry || !telemetry->orchestratorDecision) co_return std::nullopt;
    EXPECT_EQ(telemetry->orchestratorDecision->pinState, std::string("applied"));
    EXPECT_EQ(telemetry->orchestratorDecision->pinModel, std::optional<std::string>(std::string(SOL)));
    co_await response.text();
    if (upstream.bodies.empty()) co_return std::nullopt;
    const auto& forwarded = upstream.bodies.back();
    const auto* input = rt::getArray(forwarded, "input");
    if (!input) co_return std::nullopt;
    bool kept_reasoning = false;
    for (const auto& item : *input) {
      if (rt::getString(item, "type") == std::optional<std::string_view>("reasoning")) kept_reasoning = true;
    }
    EXPECT(kept_reasoning);
    co_return rt::jsonStringify(forwarded);
  };

  auto baselineTask = send("durable-pin-baseline");
  auto baseline = co_await std::move(baselineTask);
  ASSERT(baseline.has_value());
  orchestrator::resetPinsForTest();
  upstream.bodies.clear();
  upstream.models.clear();
  auto restartedTask = send("durable-pin-restarted");
  auto restarted = co_await std::move(restartedTask);
  ASSERT(restarted.has_value());
  EXPECT_EQ(*restarted, *baseline);
}

ASYNC_TEST("orchestrator handler: a blocked pin KV read cannot delay persistence or drop local affinity") {
  Fixture fixture;
  auto gated = std::make_shared<PinGateKv>(fixture.store);
  uos::kv::setKvForTest(gated);
  orchestrator::setPinKvBudgetMsForTest(50);
  const auto restoreBudget = rt::scopeExit([] { orchestrator::setPinKvBudgetMsForTest(std::nullopt); });
  gated->blockNextPinRow = true;
  auto persistTask = orchestrator::persistConversationPin("blocked-pin", SOL, rt::dateNow());
  co_await std::move(persistTask);
  EXPECT(!gated->blockNextPinRow);
  EXPECT_EQ(orchestrator::conversationPin("blocked-pin", rt::dateNow()), std::optional<std::string>(std::string(SOL)));
  gated->release.resolve();
  co_await gated->completed.promise.wait();
  co_await rt::microtask();
  co_await rt::microtask();
}

ASYNC_TEST("orchestrator handler: a late durable pin read keeps a newer local pin") {
  Fixture fixture;
  const double now = rt::dateNow();
  auto persistTask = orchestrator::persistConversationPin("late-read", SOL, now);
  co_await std::move(persistTask);
  orchestrator::resetPinsForTest();
  auto gated = std::make_shared<PinGateKv>(fixture.store);
  uos::kv::setKvForTest(gated);
  orchestrator::setPinKvBudgetMsForTest(5'000);
  const auto restoreBudget = rt::scopeExit([] { orchestrator::setPinKvBudgetMsForTest(std::nullopt); });
  gated->blockNextPinRow = true;
  rt::Promise<std::optional<std::string>> reading(orchestrator::resolveConversationPin("late-read", now + 1));
  co_await gated->entered.promise.wait();
  orchestrator::recordConversationPin("late-read", ASTRA, now + 1);
  gated->release.resolve();
  auto resolved = co_await reading.wait();
  EXPECT_EQ(resolved, std::optional<std::string>(std::string(ASTRA)));
  EXPECT_EQ(orchestrator::conversationPin("late-read", now + 1), std::optional<std::string>(std::string(ASTRA)));
  co_await gated->completed.promise.wait();
}

ASYNC_TEST("orchestrator handler: an older pin write cannot overwrite a newer durable pin") {
  Fixture fixture;
  const double now = rt::dateNow();
  auto gated = std::make_shared<PinGateKv>(fixture.store);
  uos::kv::setKvForTest(gated);
  orchestrator::setPinKvBudgetMsForTest(5'000);
  const auto restoreBudget = rt::scopeExit([] { orchestrator::setPinKvBudgetMsForTest(std::nullopt); });
  gated->blockNextPinRow = true;
  rt::Promise<void> oldWrite(orchestrator::persistConversationPin("stale-order", SOL, now));
  co_await gated->entered.promise.wait();
  rt::Promise<void> newerWrite(orchestrator::persistConversationPin("stale-order", ASTRA, now + 1'000));
  co_await newerWrite.wait();
  orchestrator::resetPinsForTest();
  gated->release.resolve();
  co_await oldWrite.wait();
  orchestrator::resetPinsForTest();
  auto resolved = co_await orchestrator::resolveConversationPin("stale-order", now + 1'001);
  EXPECT_EQ(resolved, std::optional<std::string>(std::string(ASTRA)));
  co_await gated->completed.promise.wait();
}

ASYNC_TEST("orchestrator handler: repeated pin turns reuse a recent durable row and a model change writes immediately") {
  Fixture fixture;
  auto counting = std::make_shared<PinGateKv>(fixture.store);
  uos::kv::setKvForTest(counting);
  orchestrator::setPinKvBudgetMsForTest(5'000);
  const auto restoreBudget = rt::scopeExit([] { orchestrator::setPinKvBudgetMsForTest(std::nullopt); });
  const double now = rt::dateNow();

  auto firstTask = orchestrator::persistConversationPin("repeated-pin", SOL, now);
  co_await std::move(firstTask);
  EXPECT_EQ(counting->pinRowReads, 1u);
  EXPECT_EQ(counting->pinAtomicCalls, 1u);

  auto repeatTask = orchestrator::persistConversationPin("repeated-pin", SOL, now + 60'000);
  co_await std::move(repeatTask);
  EXPECT_EQ(counting->pinRowReads, 1u);
  EXPECT_EQ(counting->pinAtomicCalls, 1u);

  auto switchTask = orchestrator::persistConversationPin("repeated-pin", ASTRA, now + 60'001);
  co_await std::move(switchTask);
  EXPECT_EQ(counting->pinRowReads, 2u);
  EXPECT_EQ(counting->pinAtomicCalls, 2u);

  orchestrator::resetPinsForTest();
  auto restartedRepeatTask = orchestrator::persistConversationPin("repeated-pin", ASTRA, now + 120'000);
  co_await std::move(restartedRepeatTask);
  EXPECT_EQ(counting->pinRowReads, 3u);
  EXPECT_EQ(counting->pinAtomicCalls, 2u);

  orchestrator::resetPinsForTest();
  auto restartedSwitchTask = orchestrator::persistConversationPin("repeated-pin", SOL, now + 120'001);
  co_await std::move(restartedSwitchTask);
  EXPECT_EQ(counting->pinRowReads, 4u);
  EXPECT_EQ(counting->pinAtomicCalls, 3u);
}

ASYNC_TEST("orchestrator handler: durable conversation pins expire after seven days") {
  Fixture fixture;
  const double now = rt::dateNow();
  auto persistTask = orchestrator::persistConversationPin("durable-expiry", SOL, now);
  co_await std::move(persistTask);
  orchestrator::resetPinsForTest();
  auto liveTask = orchestrator::resolveConversationPin("durable-expiry", now + 1'000);
  auto live = co_await std::move(liveTask);
  EXPECT_EQ(live, std::optional<std::string>(std::string(SOL)));
  orchestrator::resetPinsForTest();
  auto expiredTask = orchestrator::resolveConversationPin("durable-expiry", now + orchestrator::PIN_TTL_MS + 1);
  auto expired = co_await std::move(expiredTask);
  EXPECT(!expired);
}

ASYNC_TEST("orchestrator handler: pin KV failures fail open without losing the response") {
  auto backing = std::make_shared<rt::MemoryKv>([] { return rt::dateNow(); });
  auto failing = std::make_shared<PinFailureKv>(backing);
  Fixture fixture;
  fixture.store = backing;
  co_await fixture.seed({std::string(ASTRA), std::string(SOL)});
  co_await seedOrchestratorRanking(fixture, {{"gpt-6-3-astra", 99}, {"gpt-6-2-sol", 98}}, rt::dateNow());
  orchestrator::resetRankingForTest();
  uos::kv::setKvForTest(failing);
  FakeUpstream upstream([](const std::string& model, const json::object&) { return servedSse(model); });
  const rt::GlobalFetchOverride fetch(upstream.fetch);

  auto persistTask = orchestrator::persistConversationPin("durable-failure", SOL, rt::dateNow());
  co_await std::move(persistTask);
  orchestrator::resetPinsForTest();
  auto resolvedTask = orchestrator::resolveConversationPin("durable-failure", rt::dateNow());
  auto resolved = co_await std::move(resolvedTask);
  EXPECT(!resolved);

  const json::object body{{"model", orchestrator::MODEL_ID}, {"stream", true}, {"prompt_cache_key", "durable-failure"},
                          {"previous_response_id", "resp_failure_prior"}, {"reasoning", json::object{{"effort", "high"}}},
                          {"input", json::array{json::object{{"type", "reasoning"}, {"encrypted_content", "opaque"}},
                                                json::object{{"type", "message"}, {"role", "user"},
                                                             {"content", json::array{json::object{{"type", "input_text"}, {"text", std::string(PROMPT_SENTINEL)}}}}}}}};
  const rt::Request req("https://ai.ubq.fi/v1/responses",
                        {.method = "POST", .headers = rt::Headers{{"content-type", "application/json"}}, .body = rt::jsonStringify(body)});
  auto context = paid_context("durable-failure-request");
  auto response = co_await uos::responses_handler::handleResponses(req, &context);
  EXPECT_EQ(response.status(), 200);
  EXPECT_EQ(response.headers().get("x-uos-orchestrator-served"), std::optional<std::string>(std::string(ASTRA)));
  const auto telemetry = uos::openai_telemetry::getResponseTelemetry(response);
  ASSERT(telemetry && telemetry->orchestratorDecision);
  EXPECT_EQ(telemetry->orchestratorDecision->pinState, std::string("none"));
  co_await response.text();
  ASSERT(!upstream.bodies.empty());
  EXPECT(!rt::get(upstream.bodies.back(), "previous_response_id"));
  const auto* input = rt::getArray(upstream.bodies.back(), "input");
  ASSERT(input);
  EXPECT(std::none_of(input->begin(), input->end(), [](const json::value& item) {
    return rt::getString(item, "type") == std::optional<std::string_view>("reasoning");
  }));
}

ASYNC_TEST("orchestrator handler: a real model switch strips provider state and replaces the durable pin") {
  Fixture fixture;
  co_await fixture.seed({std::string(ASTRA), std::string(SOL)});
  co_await seedOrchestratorRanking(fixture, {{"gpt-6-3-astra", 99}, {"gpt-6-2-sol", 98}}, rt::dateNow());
  orchestrator::resetRankingForTest();
  FakeUpstream upstream([](const std::string& model, const json::object&) { return servedSse(model); });
  const rt::GlobalFetchOverride fetch(upstream.fetch);
  auto persistTask = orchestrator::persistConversationPin("durable-switch", SOL, rt::dateNow());
  co_await std::move(persistTask);

  co_await fixture.seed({std::string(ASTRA)});
  uos::runtime_config::resetRuntimeConfigCacheForTest();
  availability::resetCodexAccountModelsCacheForTest();
  selection::resetProviderSelectionCacheForTest();
  uos::codex::auth::resetCodexAuthCacheForTest();

  const json::object body{{"model", orchestrator::MODEL_ID}, {"stream", true}, {"prompt_cache_key", "durable-switch"},
                          {"previous_response_id", "resp_switch_prior"}, {"reasoning", json::object{{"effort", "high"}}},
                          {"input", json::array{json::object{{"type", "reasoning"}, {"encrypted_content", "opaque"}},
                                                json::object{{"type", "message"}, {"role", "user"},
                                                             {"content", json::array{json::object{{"type", "input_text"}, {"text", std::string(PROMPT_SENTINEL)}}}}}}}};
  const rt::Request req("https://ai.ubq.fi/v1/responses",
                        {.method = "POST", .headers = rt::Headers{{"content-type", "application/json"}}, .body = rt::jsonStringify(body)});
  auto context = paid_context("durable-switch-request");
  auto response = co_await uos::responses_handler::handleResponses(req, &context);
  EXPECT_EQ(response.status(), 200);
  EXPECT_EQ(response.headers().get("x-uos-orchestrator-served"), std::optional<std::string>(std::string(ASTRA)));
  const auto telemetry = uos::openai_telemetry::getResponseTelemetry(response);
  ASSERT(telemetry && telemetry->orchestratorDecision);
  EXPECT_EQ(telemetry->orchestratorDecision->pinState, std::string("not_in_plan"));
  co_await response.text();
  ASSERT(!upstream.bodies.empty());
  EXPECT(!rt::get(upstream.bodies.back(), "previous_response_id"));
  const auto* input = rt::getArray(upstream.bodies.back(), "input");
  ASSERT(input);
  EXPECT(std::none_of(input->begin(), input->end(), [](const json::value& item) {
    return rt::getString(item, "type") == std::optional<std::string_view>("reasoning");
  }));

  orchestrator::resetPinsForTest();
  auto replacedTask = orchestrator::resolveConversationPin("durable-switch", rt::dateNow());
  auto replaced = co_await std::move(replacedTask);
  EXPECT_EQ(replaced, std::optional<std::string>(std::string(ASTRA)));
}
