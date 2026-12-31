// Links the sources of tests/openai_compat_metered_matrix_part1_test.cpp.
#include "tests/helpers/openai_compat_harness.hpp"
#include "uos/chat/envelope.hpp"
#include "uos/config.hpp"
#include "uos/defaults.hpp"
#include "uos/handler/terminal_log.hpp"
#include "uos/models/codex_models_availability.hpp"
#include "uos/provider/alerts.hpp"
#include "uos/provider/claude_code_accounts.hpp"
#include "uos/provider/claude_code_models.hpp"
#include "uos/provider/claude_code_quota.hpp"
#include "uos/provider/metered_access.hpp"
#include "uos/provider/selection.hpp"
#include "uos/provider/surplus.hpp"
#include "uos/responses_handler.hpp"
#include "uos/runtime/http_early_sse.hpp"
#include "uos/rt/crypto.hpp"
#include "uos/rt/kv_sqlite.hpp"
#include "uos/rt/test_async.hpp"

#include <array>
#include <filesystem>

namespace {
  namespace rt = uos::rt;
  namespace json = uos::json;
  namespace h = uos::tests::helpers::openai_compat_harness;
  namespace accounts = uos::provider::claude_code_accounts;
  namespace catalog = uos::provider::claude_code_models;
  namespace metered = uos::provider::metered_access;
  namespace surplus = uos::provider::surplus;
  namespace tel = uos::openai_telemetry;

  const std::string MODEL = "claude-opus-5-5";
  const std::string KEY = "claude-direct-key";
  constexpr std::array ENDPOINTS{"/v1/responses", "/v1/chat/completions"};

  rt::Response claudeSuccess() {
    return rt::Response(
      "event: message_start\ndata: {\"type\":\"message_start\",\"message\":{\"id\":\"msg_test\",\"type\":\"message\",\"role\":\"assistant\",\"model\":\"claude-opus-5-5\",\"content\":[],\"usage\":{\"input_tokens\":5,\"output_tokens\":0}}}\n\n"
      "event: content_block_start\ndata: {\"type\":\"content_block_start\",\"index\":0,\"content_block\":{\"type\":\"text\",\"text\":\"\"}}\n\n"
      "event: content_block_delta\ndata: {\"type\":\"content_block_delta\",\"index\":0,\"delta\":{\"type\":\"text_delta\",\"text\":\"Claude served\"}}\n\n"
      "event: content_block_stop\ndata: {\"type\":\"content_block_stop\",\"index\":0}\n\n"
      "event: message_delta\ndata: {\"type\":\"message_delta\",\"delta\":{\"stop_reason\":\"end_turn\"},\"usage\":{\"output_tokens\":2}}\n\n"
      "event: message_stop\ndata: {\"type\":\"message_stop\"}\n\n",
      {.headers = rt::Headers{{"content-type", "text/event-stream"}}});
  }

  rt::Response claudeLimited(bool durable) {
    rt::Headers headers{{"retry-after", "120"}};
    if (durable) {
      const auto reset = static_cast<long long>(rt::dateNow() / 1000) + 120;
      headers.set("anthropic-ratelimit-unified-5h-status", "limited");
      headers.set("anthropic-ratelimit-unified-5h-utilization", "1");
      headers.set("anthropic-ratelimit-unified-5h-reset", std::to_string(reset));
    }
    return rt::Response::json(json::object{{"error", json::object{{"type", "rate_limit_error"},
      {"message", "Claude fixture quota limited"}}}}, {.status = 429, .headers = std::move(headers)});
  }

  rt::Response codexStyleSuccess(std::string_view model) {
    auto chunks = h::baseSseChunks();
    chunks.back() = rt::replace(chunks.back(), h::DEFAULT_TEST_MODEL, model);
    return h::sseResponse(chunks);
  }

  rt::Response surplusSuccess() {
    return h::sseResponse({
      "data: {\"id\":\"chatcmpl-paid\",\"object\":\"chat.completion.chunk\",\"created\":1,\"model\":\"claude-opus-5-5\",\"choices\":[{\"index\":0,\"delta\":{\"role\":\"assistant\",\"content\":\"Paid served\"},\"finish_reason\":\"stop\"}]}\n\n",
      "data: {\"choices\":[],\"usage\":{\"prompt_tokens\":1,\"completion_tokens\":1,\"total_tokens\":2,\"buyer_cost_micro\":42}}\n\n",
      "data: [DONE]\n\n",
    });
  }

  struct Fixture {
    h::Fixture harness;
    rt::env::ScopedOverride env{{{"CLAUDE_CODE_ALLOWED_KEY_IDS", KEY}, {"CLAUDE_CODE_OAUTH_TOKEN", "claude-test-primary"},
                                {"SURPLUS_API_KEY", "surplus-test-key"}}};
    h::ProviderSelectionScope selected{std::vector<std::string>{"codex", "claude_code", "surplus"}};
    std::vector<json::object> claudeCalls;
    std::vector<std::string> claudeTokens;
    std::vector<json::object> paidCalls;
    std::size_t paidCatalogCalls = 0;
    std::size_t codexCalls = 0;
    json::object codexBody;
    bool paidCatalogMatch = false;
    bool supportsDisabledThinking = false;
    std::function<rt::Response()> claudeReply = claudeSuccess;
    rt::GlobalFetchOverride fetch{h::createFetchMock([this](std::string url, std::optional<std::string> body, rt::RequestInit init) {
      return rt::fulfilledTask(reply(url, body, init));
    })};

    Fixture() {
      metered::setAllowMeteredForTest(false);
      metered::resetPolicyCacheForTest();
      surplus::resetSurplusModelsCacheForTest();
      catalog::resetClaudeCodeModelsCacheForTest();
      h::seedPaidFallbackKey(KEY, {.limitMicrocredits = -1, .modelIds = std::vector{MODEL}});
    }
    ~Fixture() {
      metered::setAllowMeteredForTest(std::nullopt);
      metered::resetPolicyCacheForTest();
      surplus::resetSurplusModelsCacheForTest();
      catalog::resetClaudeCodeModelsCacheForTest();
    }

    rt::Response reply(const std::string& url, const std::optional<std::string>& text, const rt::RequestInit& init) {
      if (url.starts_with("https://chatgpt.com/") || url.starts_with("https://auth.openai.com/")) ++codexCalls;
      if (url.starts_with("https://api.anthropic.com/v1/models")) {
        const json::object thinkingTypes{{"adaptive", json::object{{"supported", true}}},
                                         {"disabled", json::object{{"supported", supportsDisabledThinking}}}};
        const json::object caps{{"effort", json::object{{"supported", true}, {"high", json::object{{"supported", true}}}}},
          {"thinking", json::object{{"types", thinkingTypes}}}};
        return rt::Response::json(json::object{{"data", json::array{json::object{{"id", MODEL}, {"capabilities", caps}}}},
                                              {"has_more", false}});
      }
      if (url == std::string(surplus::SURPLUS_BASE_URL) + "/v1/models") {
        ++paidCatalogCalls;
        json::array models;
        if (paidCatalogMatch) models.push_back(json::object{{"id", MODEL},
          {"pricing", json::object{{"prompt", 0.000002}, {"completion", 0.000004}}}});
        return rt::Response::json(json::object{{"data", models}});
      }
      ASSERT(text);
      const auto body = rt::jsonParse(*text).as_object();
      if (url == "https://api.anthropic.com/v1/messages") {
        claudeCalls.push_back(body);
        claudeTokens.push_back(init.headers->get("authorization").value_or(""));
        return claudeReply();
      }
      if (url == std::string(surplus::SURPLUS_BASE_URL) + "/v1/chat/completions") {
        paidCalls.push_back(body);
        return surplusSuccess();
      }
      if (url == uos::config::config.codexBaseUrl + "/responses") {
        codexBody = body;
        const auto model = rt::getString(body, "model").value_or("");
        if (model != MODEL) return codexStyleSuccess(model);
        return rt::Response::json(json::object{{"error", json::object{{"type", "invalid_request_error"},
          {"code", "model_not_found"}, {"message", "Codex does not support this Claude model"}}}}, {.status = 404});
      }
      throw rt::JsError("Unexpected fixture request to " + url);
    }
  };

  rt::Task<rt::Response> request(std::string endpoint, std::string id, std::string model = MODEL,
                                std::string key = KEY, bool paidEnabled = true, bool nativeStream = false,
                                std::optional<std::string> effort = "high") {
    const bool chat = endpoint == "/v1/chat/completions";
    json::object body{{"model", model}, {"stream", nativeStream}};
    if (chat) {
      body["messages"] = json::array{json::object{{"role", "user"}, {"content", "hello"}}};
      if (effort) body["reasoning_effort"] = *effort;
    } else {
      body["input"] = "hello";
      if (effort) body["reasoning"] = json::object{{"effort", *effort}};
    }
    rt::Headers headers{{"content-type", "application/json"}};
    if (nativeStream) headers.set("x-codex-turn-metadata", R"({"session_id":"session","thread_id":"thread","turn_id":"turn"})");
    const rt::Request req("https://gateway.test" + endpoint, {.method = "POST", .headers = headers, .body = rt::jsonStringify(body)});
    std::function<void()> clearEarlyHeaders = [] {};
    if (nativeStream)
      clearEarlyHeaders = uos::runtime::http_early_sse::registerEarlySseHeaders(req, [](const auto&) { return true; });
    const auto cleanup = rt::scopeExit(clearEarlyHeaders);
    tel::UsageContext context{};
    context.keyId = std::move(key);
    context.paidFallbackEnabled = paidEnabled;
    context.requestId = std::move(id);
    context.startedAtMs = rt::dateNow();
    auto task = chat ? uos::chat::envelope::handleChatCompletions(req, &context) : uos::responses_handler::handleResponses(req, &context);
    co_return co_await std::move(task);
  }

  void expectTelemetry(const rt::Response& response, std::string_view provider, const std::vector<std::string>& attempts) {
    const auto telemetry = tel::getResponseTelemetry(response);
    ASSERT(telemetry);
    EXPECT_EQ(telemetry->provider, provider);
    EXPECT_EQ(telemetry->attemptedProviders, attempts);
    if (provider != "chatgpt_codex") EXPECT(!telemetry->firstCodexDispatchMs);
  }

  void expectNativeClaude(const json::object& body) {
    EXPECT_EQ(rt::getString(body, "model"), MODEL);
    const auto* config = rt::getObject(body, "output_config");
    ASSERT(config);
    EXPECT_EQ(rt::getString(*config, "effort"), "high");
  }

  void configureDefaultNone() {
    h::kvStore.set(h::keyToString(uos::defaults::DEFAULT_REASONING_EFFORT_KEY), rt::KvValue("none"));
    h::prepareFetchMock();
  }

  rt::Task<json::object> paidSettlement(std::string requestId) {
    for (int attempt = 0; attempt < 100; ++attempt) {
      auto row = h::getStoredPaidFallbackRequest(KEY, requestId);
      if (row && rt::getString(*row, "billing_state") == "settled") co_return *row;
      co_await rt::sleep(1);
    }
    throw rt::JsError("Missing paid settlement for " + requestId);
  }

  void addCodexCatalogModel(std::string_view model) {
    const auto snapshotKey = h::keyToString(h::TEST_CODEX_MODELS_KEY);
    auto snapshot = h::kvStore.get(snapshotKey)->toJson().as_object();
    snapshot["models"].as_array().push_back(json::object{{"slug", model}});
    h::kvStore.set(snapshotKey, rt::KvValue(snapshot));
    h::prepareFetchMock();
  }
}

ASYNC_TEST("direct Claude high is served by the native subscription on both endpoints") {
  Fixture fixture;
  for (const auto* endpoint : ENDPOINTS) {
    const auto response = co_await request(endpoint, endpoint);
    ASSERT_EQ(response.status(), 200);
    EXPECT_EQ(response.headers().get("x-uos-upstream"), "claude_code");
    expectTelemetry(response, "claude_code", {"claude_code"});
    const auto text = co_await response.text();
    EXPECT(text.find("Claude served") != std::string::npos);
    EXPECT(!h::getStoredPaidFallbackRequest(KEY, endpoint));
    ASSERT(!fixture.claudeCalls.empty());
    expectNativeClaude(fixture.claudeCalls.back());
  }
  EXPECT_EQ(fixture.claudeCalls.size(), ENDPOINTS.size());
  EXPECT_EQ(fixture.codexCalls, 0u);
  EXPECT(fixture.paidCalls.empty());
}

ASYNC_TEST("direct Claude defaults to an advertised adaptive effort on both endpoints") {
  Fixture fixture;
  configureDefaultNone();
  for (const auto* endpoint : ENDPOINTS) {
    const auto response = co_await request(endpoint, endpoint, MODEL, KEY, true, false, std::nullopt);
    ASSERT_EQ(response.status(), 200);
    EXPECT_EQ(response.headers().get("x-uos-upstream"), "claude_code");
    EXPECT((co_await response.text()).find("Claude served") != std::string::npos);
    ASSERT(!fixture.claudeCalls.empty());
    const auto& body = fixture.claudeCalls.back();
    expectNativeClaude(body);
    ASSERT(rt::getObject(body, "thinking"));
    EXPECT_EQ(rt::getString(*rt::getObject(body, "thinking"), "type"), "adaptive");
    const auto* messages = rt::getArray(body, "messages");
    ASSERT(messages);
    ASSERT_EQ(messages->size(), 1u);
    EXPECT_EQ(rt::getString(messages->front(), "role"), "user");
    const auto* content = rt::getArray(messages->front(), "content");
    ASSERT(content);
    ASSERT_EQ(content->size(), 1u);
    EXPECT_EQ(rt::getString(content->front(), "type"), "text");
    EXPECT_EQ(rt::getString(content->front(), "text"), "hello");
  }
  EXPECT_EQ(fixture.claudeCalls.size(), ENDPOINTS.size());
}

ASYNC_TEST("direct Claude rejects explicit unsupported efforts on both endpoints") {
  Fixture fixture;
  configureDefaultNone();
  for (const auto* endpoint : ENDPOINTS) {
    for (const auto* effort : {"none", "medium"}) {
      const auto response = co_await request(endpoint, std::string(endpoint) + effort, MODEL, KEY, true, false, effort);
      ASSERT_EQ(response.status(), 400);
      const auto payload = co_await response.json();
      ASSERT(rt::getObject(payload, "error"));
      EXPECT_EQ(rt::getString(*rt::getObject(payload, "error"), "code"), "claude_code_request_invalid");
    }
  }
  EXPECT(fixture.claudeCalls.empty());
}

ASYNC_TEST("direct Claude keeps configured none when disabled thinking is advertised on both endpoints") {
  Fixture fixture;
  fixture.supportsDisabledThinking = true;
  configureDefaultNone();
  for (const auto* endpoint : ENDPOINTS) {
    const auto response = co_await request(endpoint, endpoint, MODEL, KEY, true, false, std::nullopt);
    ASSERT_EQ(response.status(), 200);
    EXPECT_EQ(response.headers().get("x-uos-upstream"), "claude_code");
    EXPECT((co_await response.text()).find("Claude served") != std::string::npos);
    ASSERT(!fixture.claudeCalls.empty());
    const auto& body = fixture.claudeCalls.back();
    ASSERT(rt::getObject(body, "thinking"));
    EXPECT_EQ(rt::getString(*rt::getObject(body, "thinking"), "type"), "disabled");
    EXPECT(!body.contains("output_config"));
  }
  EXPECT_EQ(fixture.claudeCalls.size(), ENDPOINTS.size());
}

ASYNC_TEST("direct Claude quota and cooling survive legacy paid enablement without an exact metered grant") {
  for (const bool durable : {false, true}) {
    for (const bool listed : {false, true}) {
      for (const auto* endpoint : ENDPOINTS) {
        Fixture fixture;
        fixture.paidCatalogMatch = listed;
        fixture.claudeReply = [durable] { return claudeLimited(durable); };
        if (listed) {
          const metered::Policy unrelatedGrant{.key_id = KEY, .allowlist = {{"surplus", "another-model"}},
            .monthly_limit_microcredits = std::nullopt, .updated_at_ms = rt::dateNow()};
          co_await metered::setPolicy(unrelatedGrant, h::kvStub);
        }
        const auto first = co_await request(endpoint, "first");
        EXPECT_EQ(first.status(), 429);
        EXPECT_EQ(first.headers().get("Retry-After"), "120");
        expectTelemetry(first, "claude_code", {"claude_code"});
        const auto body = co_await first.json();
        EXPECT_EQ(rt::getString(*rt::getObject(body, "error"), "message"), "Claude fixture quota limited");

        const auto second = co_await request(endpoint, "second");
        EXPECT_EQ(second.status(), 429);
        const auto retry = second.headers().get("Retry-After");
        ASSERT(retry);
        EXPECT(std::stoi(*retry) >= 115);
        EXPECT(std::stoi(*retry) <= 120 + uos::provider::claude_code_quota::CLAUDE_CODE_RESET_MARGIN_MS / 1000);
        expectTelemetry(second, "claude_code", {});
        const auto cached = co_await second.json();
        EXPECT_EQ(rt::getString(*rt::getObject(cached, "error"), "code"),
                  durable ? "claude_code_quota_exhausted" : "claude_code_cooling_down");
        EXPECT_EQ(fixture.claudeCalls.size(), 1u);
        EXPECT_EQ(fixture.codexCalls, 0u);
        EXPECT(fixture.paidCalls.empty());
        EXPECT_EQ(fixture.paidCatalogCalls, 0u);
        EXPECT(!h::getStoredPaidFallbackRequest(KEY, "first"));
        EXPECT(!h::getStoredPaidFallbackRequest(KEY, "second"));
        EXPECT(!h::kvStore.has(h::keyToString(uos::models::codex_models_availability::CODEX_ACCOUNT_MODELS_KV_KEY)));
      }
    }
  }
}

ASYNC_TEST("direct Claude distinguishes denied keys, disabled providers, and an unknown model") {
  Fixture fixture;
  namespace selection = uos::provider::selection;
  const auto missingHash = co_await selection::codexSubscriptionHash("missing-fixture-account");
  const auto missingId = selection::subscriptionSelectionId("claude_code", missingHash);
  for (const auto* endpoint : ENDPOINTS) {
    const auto denied = co_await request(endpoint, "denied", MODEL, "other-key");
    EXPECT_EQ(denied.status(), 403);
    expectTelemetry(denied, "claude_code", {});
    const auto deniedBody = co_await denied.json();
    EXPECT_EQ(rt::getString(*rt::getObject(deniedBody, "error"), "code"), "claude_code_access_denied");

    {
      h::ProviderSelectionScope disabled{std::vector<std::string>{"codex", "surplus"}};
      const auto unavailable = co_await request(endpoint, "disabled");
      EXPECT_EQ(unavailable.status(), 503);
      expectTelemetry(unavailable, "claude_code", {});
      const auto disabledBody = co_await unavailable.json();
      EXPECT_EQ(rt::getString(*rt::getObject(disabledBody, "error"), "code"), "provider_disabled");
    }
    {
      h::ProviderSelectionScope selected{std::vector<std::string>{"codex", "surplus", missingId}};
      const auto unavailable = co_await request(endpoint, "unavailable");
      EXPECT_EQ(unavailable.status(), 503);
      expectTelemetry(unavailable, "claude_code", {});
      const auto unavailableBody = co_await unavailable.json();
      EXPECT_EQ(rt::getString(*rt::getObject(unavailableBody, "error"), "code"), "claude_code_unavailable");
    }
    const auto unknown = co_await request(endpoint, "unknown", "claude-unknown-fixture");
    EXPECT_EQ(unknown.status(), 404);
    expectTelemetry(unknown, "gateway", {});
    const auto unknownBody = co_await unknown.json();
    EXPECT_EQ(rt::getString(*rt::getObject(unknownBody, "error"), "code"), "model_not_found");
  }
  EXPECT(fixture.claudeCalls.empty());
  EXPECT_EQ(fixture.codexCalls, 0u);
  EXPECT(fixture.paidCalls.empty());
}

ASYNC_TEST("a native streaming Claude request commits headers early and reports a limit as response.failed") {
  Fixture fixture;
  fixture.claudeReply = [] { return claudeLimited(true); };
  const auto response = co_await request(ENDPOINTS[0], "native-stream", MODEL, KEY, true, true);
  EXPECT_EQ(response.status(), 200);
  const auto text = co_await response.text();
  EXPECT(text.find("response.failed") != std::string::npos);
  EXPECT(text.find("Claude fixture quota limited") != std::string::npos);
  EXPECT_EQ(fixture.claudeCalls.size(), 1u);
  EXPECT_EQ(fixture.codexCalls, 0u);
  EXPECT(fixture.paidCalls.empty());
}

// A usage or rate limit inside a committed 200 stream is not a provider outage.
ASYNC_TEST("a Claude rate limit inside a stream never pushes an outage alert") {
  for (const auto& [errorType, expected] : std::vector<std::pair<std::string, std::size_t>>{{"rate_limit_error", 0}, {"overloaded_error", 1}}) {
    Fixture fixture;
    fixture.claudeReply = [errorType] {
      return rt::Response(
        "event: message_start\ndata: {\"type\":\"message_start\",\"message\":{\"id\":\"msg_test\",\"type\":\"message\",\"role\":\"assistant\",\"model\":\"claude-opus-5-5\",\"content\":[],\"usage\":{\"input_tokens\":5,\"output_tokens\":1}}}\n\n"
        "event: content_block_start\ndata: {\"type\":\"content_block_start\",\"index\":0,\"content_block\":{\"type\":\"text\",\"text\":\"\"}}\n\n"
        "event: content_block_delta\ndata: {\"type\":\"content_block_delta\",\"index\":0,\"delta\":{\"type\":\"text_delta\",\"text\":\"partial\"}}\n\n"
        "event: error\ndata: {\"type\":\"error\",\"error\":{\"type\":\"" + errorType + "\",\"message\":\"fixture\"}}\n\n",
        {.headers = rt::Headers{{"content-type", "text/event-stream"}}});
    };
    const auto directory = std::filesystem::temp_directory_path() / ("claude-alerts-" + rt::crypto::randomUUID());
    std::filesystem::create_directory(directory);
    auto store = std::make_shared<rt::SqliteKv>((directory / "kv.sqlite").string());
    std::vector<std::string> bodies;
    const rt::Fetch mock([&](rt::RequestInfo, rt::RequestInit init) -> rt::Response {
      if (init.body) if (const auto* text = std::get_if<std::string>(&*init.body)) bodies.push_back(*text);
      return rt::Response(nullptr, {.status = 200});
    });
    const auto realNow = rt::globalDateNow();
    double offset = 0;
    rt::globalDateNow() = [&] { return realNow() + offset; };
    co_await uos::provider::alerts::enableForTest("fixture-topic-only", mock, store);
    for (int i = 0; i < 6; ++i) {
      const std::string id = "stream-limit-" + errorType + std::to_string(i);
      const auto response = co_await request(ENDPOINTS[0], id, MODEL, KEY, false, true);
      EXPECT_EQ(response.status(), 200);
      const auto wrapped = co_await uos::handler::terminal_log::withTerminalRequestLog(
        response, {.route = ENDPOINTS[0], .startedAtMonotonicMs = rt::performanceNow(), .requestId = id}).wait();
      const auto text = co_await wrapped.text();
      EXPECT(text.find("fixture") != std::string::npos);
      co_await rt::sleep(20);
      offset += 31'000;
    }
    co_await uos::provider::alerts::closeNotifications().wait();
    uos::provider::alerts::resetForTest();
    rt::globalDateNow() = realNow;
    store->close();
    std::filesystem::remove_all(directory);
    EXPECT_EQ(bodies.size(), expected);
  }
}

ASYNC_TEST("a repeated Claude catalog sign-in failure pushes once while another account serves") {
  Fixture fixture;
  const auto directory = std::filesystem::temp_directory_path() / ("claude-catalog-alerts-" + rt::crypto::randomUUID());
  std::filesystem::create_directory(directory);
  auto store = std::make_shared<rt::SqliteKv>((directory / "kv.sqlite").string());
  std::vector<std::string> bodies;
  const rt::Fetch mock([&](rt::RequestInfo, rt::RequestInit init) -> rt::Response {
    if (init.body) if (const auto* text = std::get_if<std::string>(&*init.body)) bodies.push_back(*text);
    return rt::Response(nullptr, {.status = 200});
  });
  co_await uos::provider::alerts::enableForTest("fixture-topic-only", mock, store);
  catalog::CatalogOptions options;
  options.fetcher = [](rt::RequestInfo, rt::RequestInit) { return rt::fulfilledTask(rt::Response(nullptr, {.status = 401})); };
  for (int i = 0; i < 2; ++i) {
    catalog::resetClaudeCodeModelsCacheForTest();
    co_await catalog::fetchClaudeCodeModels(options);
    co_await rt::sleep(20);
    co_await uos::provider::alerts::record("claude_code", uos::provider::alerts::Kind::success, "another-cohort").wait();
    co_await rt::sleep(20);
  }
  co_await uos::provider::alerts::closeNotifications().wait();
  uos::provider::alerts::resetForTest();
  store->close();
  std::filesystem::remove_all(directory);
  EXPECT_EQ(bodies, (std::vector<std::string>{"Claude sign-in required. Save a new Claude token or API key in gateway admin.", "Claude is working again."}));
}

ASYNC_TEST("direct Claude rotates after an authoritative limit with paid fallback disabled") {
  Fixture fixture;
  const auto primary = co_await accounts::resolveClaudeCodeAccount(h::kvStub);
  ASSERT(primary);
  const accounts::AccountUpdate update{.createNew = true,
    .credential = uos::provider::claude_code_credentials::ClaudeCodeResolvedCredential{
      .kind = "oauth", .secret = "claude-test-secondary", .hint = "test", .label = std::nullopt,
      .source = "kv", .updated_at_ms = rt::dateNow()}};
  const auto alternate = co_await accounts::updateClaudeCodeAccount(h::kvStub, update);
  fixture.claudeReply = [&fixture] { return fixture.claudeCalls.size() == 1 ? claudeLimited(true) : claudeSuccess(); };
  const auto response = co_await request(ENDPOINTS[0], "rotate", MODEL, KEY, false);
  EXPECT_EQ(response.status(), 200);
  expectTelemetry(response, "claude_code", {"claude_code"});
  co_await response.text();
  EXPECT_EQ(fixture.claudeTokens, (std::vector<std::string>{"Bearer claude-test-primary", "Bearer claude-test-secondary"}));
  for (const auto& call : fixture.claudeCalls) expectNativeClaude(call);
  const auto current = co_await accounts::resolveClaudeCodeAccount(h::kvStub);
  ASSERT(current);
  EXPECT_EQ(current->account_id, alternate.account_id);
  EXPECT_EQ(fixture.codexCalls, 0u);
  EXPECT(fixture.paidCalls.empty());
}

ASYNC_TEST("direct Claude keeps the exact authorized paid fallback and settles the request") {
  Fixture fixture;
  fixture.paidCatalogMatch = true;
  fixture.claudeReply = [] { return claudeLimited(true); };
  const metered::Policy grant{.key_id = KEY, .allowlist = {{"surplus", MODEL}}, .monthly_limit_microcredits = std::nullopt,
                              .updated_at_ms = rt::dateNow()};
  co_await metered::setPolicy(grant, h::kvStub);
  for (const auto* endpoint : ENDPOINTS) {
    const auto response = co_await request(endpoint, endpoint);
    EXPECT_EQ(response.status(), 200);
    EXPECT_EQ(response.headers().get("x-uos-upstream"), "surplus");
    if (endpoint == ENDPOINTS.front()) expectTelemetry(response, "surplus", {"claude_code", "surplus"});
    else expectTelemetry(response, "surplus", {"surplus"});
    EXPECT_EQ(tel::getResponseTelemetry(response)->fallbackReason, "primary_quota_blocked");
    co_await response.text();
    const auto paid = co_await paidSettlement(endpoint);
    EXPECT_EQ(rt::getString(paid, "terminal_state"), "completed");
    EXPECT_EQ(rt::getString(paid, "provider"), "surplus");
    EXPECT_EQ(rt::getString(paid, "model"), MODEL);
    EXPECT_EQ(rt::getNumber(paid, "spend_microcredits"), 42);
    ASSERT(!fixture.paidCalls.empty());
    EXPECT_EQ(rt::getString(fixture.paidCalls.back(), "model"), MODEL);
    EXPECT_EQ(rt::getString(fixture.paidCalls.back(), "reasoning_effort"), "high");
  }
  EXPECT_EQ(fixture.claudeCalls.size(), 1u);
  EXPECT_EQ(fixture.paidCalls.size(), ENDPOINTS.size());
  EXPECT_EQ(fixture.codexCalls, 0u);
}

ASYNC_TEST("an exhausted metered cap preserves the Claude rejection despite an exact grant") {
  Fixture fixture;
  fixture.paidCatalogMatch = true;
  fixture.claudeReply = [] { return claudeLimited(true); };
  const metered::Policy grant{.key_id = KEY, .allowlist = {{"surplus", MODEL}}, .monthly_limit_microcredits = 0,
                              .updated_at_ms = rt::dateNow()};
  co_await metered::setPolicy(grant, h::kvStub);
  const auto response = co_await request(ENDPOINTS[0], "metered-cap");
  EXPECT_EQ(response.status(), 429);
  EXPECT_EQ(response.headers().get("Retry-After"), "120");
  expectTelemetry(response, "claude_code", {"claude_code"});
  co_await response.text();
  EXPECT_EQ(fixture.claudeCalls.size(), 1u);
  EXPECT_EQ(fixture.codexCalls, 0u);
  EXPECT(fixture.paidCalls.empty());
  EXPECT_EQ(fixture.paidCatalogCalls, 0u);
  EXPECT(!h::getStoredPaidFallbackRequest(KEY, "metered-cap"));
}

ASYNC_TEST("a Claude grant does not relax the legacy priced model roster") {
  Fixture fixture;
  fixture.paidCatalogMatch = true;
  fixture.claudeReply = [] { return claudeLimited(true); };
  addCodexCatalogModel(MODEL);
  h::seedPaidFallbackKey(KEY, {.limitMicrocredits = -1});
  const metered::Policy grant{.key_id = KEY, .allowlist = {{"surplus", MODEL}}, .monthly_limit_microcredits = std::nullopt,
                              .updated_at_ms = rt::dateNow()};
  co_await metered::setPolicy(grant, h::kvStub);
  const auto response = co_await request(ENDPOINTS[0], "unpriced");
  EXPECT_EQ(response.status(), 429);
  EXPECT_EQ(response.headers().get("Retry-After"), "120");
  expectTelemetry(response, "claude_code", {"claude_code"});
  co_await response.text();
  EXPECT_EQ(fixture.claudeCalls.size(), 1u);
  EXPECT_EQ(fixture.codexCalls, 0u);
  EXPECT(fixture.paidCalls.empty());
  EXPECT(!h::getStoredPaidFallbackRequest(KEY, "unpriced"));
}

ASYNC_TEST("direct Codex routing still serves regular and unrelated qualified model IDs") {
  Fixture fixture;
  const std::string qualified = "claude-company/gpt-fixture";
  addCodexCatalogModel(qualified);
  for (const auto* endpoint : ENDPOINTS) {
    for (const auto model : {h::DEFAULT_TEST_MODEL, std::string_view(qualified)}) {
      const auto response = co_await request(endpoint, endpoint, std::string(model));
      EXPECT_EQ(response.status(), 200);
      expectTelemetry(response, "chatgpt_codex", {"chatgpt_codex"});
      co_await response.text();
      EXPECT_EQ(rt::getString(fixture.codexBody, "model"), model);
    }
  }
  EXPECT_EQ(fixture.codexCalls, 4u);
  EXPECT(fixture.claudeCalls.empty());
  EXPECT(fixture.paidCalls.empty());
}
