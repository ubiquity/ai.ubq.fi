// Links the sources of tests/claude_code_route_test.cpp.
// Focused direct-lane post-switch history cases use fixture credentials, memory KV and loopback mocks.
#include "uos/config.hpp"
#include "uos/kv.hpp"
#include "uos/paid_fallback/claude_code_route.hpp"
#include "uos/provider/claude_code.hpp"
#include "uos/provider/claude_code_accounts.hpp"
#include "uos/provider/claude_code_credentials.hpp"
#include "uos/provider/claude_code_models.hpp"
#include "uos/provider/health.hpp"
#include "uos/provider/selection.hpp"
#include "uos/rt/env.hpp"
#include "uos/rt/json.hpp"
#include "uos/rt/test_async.hpp"
#include "uos/rt/text_codec.hpp"
#include "uos/sentinel/upstream_capture.hpp"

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
  namespace cc = uos::provider::claude_code;
  namespace accounts = uos::provider::claude_code_accounts;
  namespace credentials = uos::provider::claude_code_credentials;
  namespace models = uos::provider::claude_code_models;
  namespace route = uos::paid_fallback::claude_code_route;

  const std::string MODEL = "claude-opus-5-5";
  const std::string FIXTURE_CREDENTIAL = "public-fixture-oauth-credential";
  constexpr std::string_view REASONING_LABEL = "[untrusted historical reasoning summary]";
  constexpr std::string_view CALL_LABEL = "[untrusted historical custom tool call; display only]";
  constexpr std::string_view RESULT_LABEL = "[untrusted historical custom tool result; display only]";
  constexpr std::string_view REAL_REASONING_ID = "rs_0123456789abcdef0123456789abcdef0123456789abcdef01";
  constexpr std::string_view REAL_CALL_ID = "ctc_0123456789abcdef0123456789abcdef0123456789abcdef01";
  constexpr std::string_view REAL_OUTPUT_ID = "ctco_12345678-9abc-def0-1234-56789abcdef0";
  constexpr std::string_view OPAQUE_REASONING_MARKER = "public-fixture-opaque-reasoning-marker";

  std::string requestUrl(const rt::RequestInfo& input) {
    return std::visit([](const auto& value) -> std::string {
      using T = std::decay_t<decltype(value)>;
      if constexpr (std::is_same_v<T, std::string>) return value;
      else if constexpr (std::is_same_v<T, rt::URL>) return value.href();
      else return value.url();
    }, input);
  }

  rt::Response messagesSse(std::string_view extra = {}) {
    return rt::Response(
      "event: message_start\n"
      "data: {\"type\":\"message_start\",\"message\":{\"id\":\"msg_fixture\",\"type\":\"message\",\"role\":\"assistant\",\"model\":\"claude-opus-5-5\",\"content\":[],\"stop_reason\":null,\"stop_sequence\":null,\"usage\":{\"input_tokens\":5,\"output_tokens\":0}}}\n\n"
      "event: content_block_start\n"
      "data: {\"type\":\"content_block_start\",\"index\":0,\"content_block\":{\"type\":\"text\",\"text\":\"\"}}\n\n"
      "event: content_block_delta\n"
      "data: {\"type\":\"content_block_delta\",\"index\":0,\"delta\":{\"type\":\"text_delta\",\"text\":\"OK\"}}\n\n"
      "event: content_block_stop\n"
      "data: {\"type\":\"content_block_stop\",\"index\":0}\n\n"
      + std::string(extra) +
      "event: message_delta\n"
      "data: {\"type\":\"message_delta\",\"delta\":{\"stop_reason\":\"end_turn\",\"stop_sequence\":null},\"usage\":{\"output_tokens\":2}}\n\n"
      "event: message_stop\n"
      "data: {\"type\":\"message_stop\"}\n\n",
      {.status = 200, .headers = rt::Headers{{"content-type", "text/event-stream"}, {"request-id", "req_fixture"}}});
  }

  json::array tools() {
    return json::array{
      json::object{{"type", "namespace"}, {"name", "clock"}, {"description", "Tools for reading time."},
                   {"tools", json::array{json::object{{"type", "function"}, {"name", "curr_time"}, {"strict", false},
                                                     {"parameters", json::object{{"type", "object"}, {"properties", json::object{}},
                                                                                {"additionalProperties", false}}}}}}},
      json::object{{"type", "web_search"}, {"external_web_access", true}},
    };
  }

  json::object foreignReasoning() {
    return json::object{
      {"type", "reasoning"}, {"id", "rs_0a1b2c3d4e5f"}, {"status", "completed"},
      {"encrypted_content", "synthetic-opaque-marker"},
      {"summary", json::array{json::object{{"type", "summary_text"}, {"text", "synthetic visible summary"}}}},
    };
  }

  json::object foreignCall() {
    return json::object{
      {"type", "custom_tool_call"}, {"id", "ctc_0a1b2c3d4e5f"}, {"status", "completed"},
      {"call_id", "call_example"}, {"name", "exec"}, {"namespace", "exec"}, {"input", "synthetic freeform input"},
    };
  }

  json::object foreignOutput() {
    return json::object{
      {"type", "custom_tool_call_output"}, {"call_id", "call_example"}, {"output", "synthetic output"},
    };
  }

  json::array foreignHistory() { return json::array{foreignReasoning(), foreignCall(), foreignOutput()}; }

  json::array realForeignOutputParts() {
    return json::array{
      json::object{{"type", "input_text"}, {"text", "synthetic parser error at line 1"}},
      json::object{{"type", "input_text"}, {"text", "synthetic command failed with status 2"}},
    };
  }

  json::object realForeignReasoning() {
    return json::object{
      {"type", "reasoning"}, {"id", std::string(REAL_REASONING_ID)}, {"status", "completed"},
      {"encrypted_content", std::string(OPAQUE_REASONING_MARKER)},
      {"summary", json::array{json::object{{"type", "summary_text"}, {"text", "synthetic real-shape visible summary"}}}},
    };
  }

  json::object realForeignCall() {
    return json::object{
      {"type", "custom_tool_call"}, {"id", std::string(REAL_CALL_ID)}, {"status", "completed"},
      {"call_id", "call_example"}, {"name", "exec"}, {"namespace", "exec"}, {"input", "synthetic exec input"},
    };
  }

  json::object realForeignOutput() {
    return json::object{
      {"type", "custom_tool_call_output"}, {"id", std::string(REAL_OUTPUT_ID)}, {"status", "completed"},
      {"call_id", "call_example"}, {"name", "exec"}, {"namespace", "exec"}, {"output", realForeignOutputParts()},
    };
  }

  json::array realForeignHistory() { return json::array{realForeignReasoning(), realForeignCall(), realForeignOutput()}; }

  json::object codexBody(json::array input = foreignHistory()) {
    return json::object{
      {"model", MODEL}, {"stream", true}, {"store", false},
      {"reasoning", json::object{{"effort", "max"}, {"summary", "concise"}}},
      {"include", json::array{"reasoning.encrypted_content"}},
      {"tools", tools()}, {"input", std::move(input)},
    };
  }

  cc::ClaudeCodeAuthenticatedFetchOptions directOptions(rt::Fetch fetcher) {
    cc::ClaudeCodeAuthenticatedFetchOptions options;
    options.credential = credentials::ClaudeCodeResolvedCredential{
      .kind = "oauth", .secret = FIXTURE_CREDENTIAL, .hint = "configured", .label = std::nullopt, .source = "env", .updated_at_ms = std::nullopt};
    options.workspace = nullptr;
    options.fetcher = std::move(fetcher);
    options.reasoningReplayScope = "public-fixture-scope";
    options.nativeReasoningEfforts = std::vector<std::string>{"max"};
    return options;
  }

  std::string blockText(const json::object& body, std::string_view field) {
    std::string joined;
    if (const json::array* blocks = rt::getArray(body, field))
      for (const json::value& block : *blocks) joined += rt::getString(block, "text").value_or("");
    return joined;
  }
  std::string systemText(const json::object& body) { return blockText(body, "system"); }

  json::object envelopeAfter(std::string text, std::string_view label) {
    if (!rt::startsWith(text, label)) return {};
    text = rt::trim(std::string(std::string_view(text).substr(label.size())));
    if (text.empty()) return {};
    const json::value parsed = rt::jsonParse(text);
    return parsed.is_object() ? parsed.get_object() : json::object{};
  }

  void expectPreparedHistory(const json::object& native) {
    EXPECT_EQ(rt::getString(native, "model"), std::optional<std::string>(MODEL));
    EXPECT_EQ(rt::getNumber(native, "max_tokens"), std::optional<double>(32000));
    EXPECT_EQ(rt::getBool(native, "stream"), std::optional<bool>(true));
    EXPECT(rt::deepEqual(*rt::get(native, "thinking"), json::object{{"type", "adaptive"}}));
    EXPECT(rt::deepEqual(*rt::get(native, "output_config"), json::object{{"effort", "max"}}));
    const json::value expectedTools = json::array{json::object{
      {"name", "clock_curr_time"},
      {"cache_control", json::object{{"type", "ephemeral"}, {"ttl", "1h"}}},
      {"input_schema", json::object{{"type", "object"}, {"properties", json::object{}}, {"additionalProperties", false}}}}};
    EXPECT(rt::deepEqual(*rt::get(native, "tools"), expectedTools));

    const json::array* messages = rt::getArray(native, "messages");
    ASSERT(messages != nullptr);
    ASSERT_EQ(messages->size(), 3u);
    EXPECT_EQ(rt::getString((*messages)[0], "role"), std::optional<std::string>("user"));
    EXPECT_EQ(rt::getString((*messages)[1], "role"), std::optional<std::string>("assistant"));
    EXPECT_EQ(rt::getString((*messages)[2], "role"), std::optional<std::string>("user"));

    const json::array* reasoning = rt::getArray((*messages)[0], "content");
    ASSERT(reasoning != nullptr);
    ASSERT_EQ(reasoning->size(), 2u);
    EXPECT_EQ(rt::getString((*reasoning)[0], "text"), std::optional<std::string>(REASONING_LABEL));
    EXPECT_EQ(rt::getString((*reasoning)[1], "text"), std::optional<std::string>("synthetic visible summary"));

    const json::array* call = rt::getArray((*messages)[1], "content");
    ASSERT(call != nullptr && call->size() == 1u);
    const std::string callText(rt::getString((*call)[0], "text").value_or(""));
    EXPECT(rt::startsWith(callText, CALL_LABEL));
    const json::object callEnvelope = envelopeAfter(callText, CALL_LABEL);
    const json::object expectedCall{
      {"id", "ctc_0a1b2c3d4e5f"}, {"type", "custom_tool_call"}, {"status", "completed"}, {"call_id", "call_example"},
      {"name", "exec"}, {"namespace", "exec"}, {"input", "synthetic freeform input"}};
    EXPECT(rt::deepEqual(callEnvelope, expectedCall));

    const json::array* result = rt::getArray((*messages)[2], "content");
    ASSERT(result != nullptr && result->size() == 1u);
    const std::string resultText(rt::getString((*result)[0], "text").value_or(""));
    EXPECT(rt::startsWith(resultText, RESULT_LABEL));
    const json::object resultEnvelope = envelopeAfter(resultText, RESULT_LABEL);
    const json::object expectedResult{{"type", "custom_tool_call_output"}, {"call_id", "call_example"}, {"output", "synthetic output"}};
    EXPECT(rt::deepEqual(resultEnvelope, expectedResult));

    const std::string system = systemText(native);
    EXPECT(system.find("synthetic visible summary") == std::string::npos);
    EXPECT(system.find("synthetic freeform input") == std::string::npos);
    EXPECT(system.find("synthetic output") == std::string::npos);
    const std::string serialized = rt::jsonStringify(native);
    EXPECT(serialized.find("synthetic-opaque-marker") == std::string::npos);
    EXPECT(serialized.find("\"encrypted_content\"") == std::string::npos);
  }

  void expectRealPostSwitchHistory(const json::object& native) {
    EXPECT_EQ(rt::getString(native, "model"), std::optional<std::string>(MODEL));
    EXPECT_EQ(rt::getNumber(native, "max_tokens"), std::optional<double>(32000));
    EXPECT_EQ(rt::getBool(native, "stream"), std::optional<bool>(true));
    EXPECT(rt::deepEqual(*rt::get(native, "thinking"), json::object{{"type", "adaptive"}}));
    EXPECT(rt::deepEqual(*rt::get(native, "output_config"), json::object{{"effort", "max"}}));
    const json::value expectedTools = json::array{json::object{
      {"name", "clock_curr_time"},
      {"cache_control", json::object{{"type", "ephemeral"}, {"ttl", "1h"}}},
      {"input_schema", json::object{{"type", "object"}, {"properties", json::object{}}, {"additionalProperties", false}}}}};
    EXPECT(rt::deepEqual(*rt::get(native, "tools"), expectedTools));
    const std::string toolsJson = rt::jsonStringify(*rt::get(native, "tools"));
    EXPECT(toolsJson.find("\"exec\"") == std::string::npos);
    EXPECT(toolsJson.find("\"web_search\"") == std::string::npos);

    const json::array* messages = rt::getArray(native, "messages");
    ASSERT(messages != nullptr);
    ASSERT_EQ(messages->size(), 3u);
    EXPECT_EQ(rt::getString((*messages)[0], "role"), std::optional<std::string>("user"));
    EXPECT_EQ(rt::getString((*messages)[1], "role"), std::optional<std::string>("assistant"));
    EXPECT_EQ(rt::getString((*messages)[2], "role"), std::optional<std::string>("user"));

    const json::array* reasoning = rt::getArray((*messages)[0], "content");
    ASSERT(reasoning != nullptr);
    ASSERT_EQ(reasoning->size(), 2u);
    EXPECT_EQ(rt::getString((*reasoning)[0], "text"), std::optional<std::string>(REASONING_LABEL));
    EXPECT_EQ(rt::getString((*reasoning)[1], "text"), std::optional<std::string>("synthetic real-shape visible summary"));

    const json::array* call = rt::getArray((*messages)[1], "content");
    ASSERT(call != nullptr && call->size() == 1u);
    const std::string callText(rt::getString((*call)[0], "text").value_or(""));
    EXPECT(rt::startsWith(callText, CALL_LABEL));
    const json::object callEnvelope = envelopeAfter(callText, CALL_LABEL);
    const json::object expectedCall{
      {"id", std::string(REAL_CALL_ID)}, {"type", "custom_tool_call"}, {"status", "completed"}, {"call_id", "call_example"},
      {"name", "exec"}, {"namespace", "exec"}, {"input", "synthetic exec input"}};
    EXPECT(rt::deepEqual(callEnvelope, expectedCall));

    const json::array* result = rt::getArray((*messages)[2], "content");
    ASSERT(result != nullptr && result->size() == 1u);
    const std::string resultText(rt::getString((*result)[0], "text").value_or(""));
    EXPECT(rt::startsWith(resultText, RESULT_LABEL));
    const json::object resultEnvelope = envelopeAfter(resultText, RESULT_LABEL);
    const json::object expectedResult{
      {"id", std::string(REAL_OUTPUT_ID)}, {"type", "custom_tool_call_output"}, {"status", "completed"},
      {"call_id", "call_example"}, {"name", "exec"}, {"namespace", "exec"}, {"output", realForeignOutputParts()}};
    EXPECT(rt::deepEqual(resultEnvelope, expectedResult));
    const json::array* outputParts = rt::getArray(resultEnvelope, "output");
    ASSERT(outputParts != nullptr);
    ASSERT_EQ(outputParts->size(), 2u);
    EXPECT_EQ(rt::getString((*outputParts)[0], "text"), std::optional<std::string>("synthetic parser error at line 1"));
    EXPECT_EQ(rt::getString((*outputParts)[1], "text"), std::optional<std::string>("synthetic command failed with status 2"));

    const std::string privileged = systemText(native) + blockText(native, "developer");
    EXPECT(privileged.find("synthetic real-shape visible summary") == std::string::npos);
    EXPECT(privileged.find("synthetic exec input") == std::string::npos);
    EXPECT(privileged.find("synthetic parser error at line 1") == std::string::npos);
    EXPECT(privileged.find("synthetic command failed with status 2") == std::string::npos);
    EXPECT(privileged.find(std::string(OPAQUE_REASONING_MARKER)) == std::string::npos);
    EXPECT(privileged.find(FIXTURE_CREDENTIAL) == std::string::npos);

    const std::string serialized = rt::jsonStringify(native);
    EXPECT(serialized.find(std::string(OPAQUE_REASONING_MARKER)) == std::string::npos);
    EXPECT(serialized.find("\"encrypted_content\"") == std::string::npos);
  }

  struct DirectFailure {
    bool threw = false;
    std::string code;
    double status = 0;
    std::size_t calls = 0;
  };

  rt::Task<DirectFailure> directFailure(json::object body) {
    std::size_t calls = 0;
    const rt::Fetch fetcher([&calls](rt::RequestInfo, rt::RequestInit) {
      ++calls;
      return messagesSse();
    });
    DirectFailure outcome;
    outcome.calls = 0;
    try {
      auto fetching = cc::fetchClaudeCodeResponses(json::value(std::move(body)), directOptions(fetcher));
      const cc::ClaudeCodeResponsesResult result = co_await std::move(fetching);
      (void)result;
    } catch (const cc::ClaudeCodeError& error) {
      outcome.threw = true;
      outcome.code = error.code;
      outcome.status = error.status;
    } catch (...) {
      outcome.threw = true;
      outcome.code = "unexpected_exception";
    }
    outcome.calls = calls;
    co_return outcome;
  }

  struct DirectCapture {
    bool threw = false;
    std::string code;
    double status = 0;
    std::string classification;
    std::size_t calls = 0;
    std::vector<json::object> captured;
  };

  rt::Task<DirectCapture> directCapture(json::object body) {
    DirectCapture outcome;
    const rt::Fetch fetcher([&outcome](rt::RequestInfo input, rt::RequestInit init) {
      ++outcome.calls;
      EXPECT_EQ(requestUrl(input), std::string("https://api.anthropic.com/v1/messages"));
      if (init.body) {
        const auto* encoded = std::get_if<std::string>(&*init.body);
        if (encoded) outcome.captured.push_back(rt::jsonParse(*encoded).as_object());
      }
      return messagesSse();
    });
    try {
      auto fetching = cc::fetchClaudeCodeResponses(json::value(std::move(body)), directOptions(fetcher));
      const cc::ClaudeCodeResponsesResult result = co_await std::move(fetching);
      outcome.status = result.response.status();
      outcome.classification = result.classification.kind;
    } catch (const cc::ClaudeCodeError& error) {
      outcome.threw = true;
      outcome.code = error.code;
      outcome.status = error.status;
    } catch (...) {
      outcome.threw = true;
      outcome.code = "unexpected_exception";
    }
    co_return outcome;
  }

  struct RouteFixture {
    rt::env::ScopedEnvironment isolation{std::vector<std::pair<std::string, std::string>>{{"HOME", "/nonexistent/claude-direct-history"}}};
    std::string savedConfig = uos::config::config.codexAuthJsonB64;
    std::shared_ptr<rt::MemoryKv> store = std::make_shared<rt::MemoryKv>(rt::dateNow);
    uos::openai_telemetry::UsageContext usage;
    std::vector<json::object> captured;

    RouteFixture() {
      uos::config::config.codexAuthJsonB64.clear();
      usage.keyId = "owner-key";
      uos::kv::setKvForTest(store);
      uos::provider::selection::resetProviderSelectionCacheForTest();
      uos::provider::health::resetProviderHealthThrottleForTest();
      credentials::resetClaudeCodeCredentialCacheForTest();
      models::resetClaudeCodeModelsCacheForTest();
    }
    ~RouteFixture() {
      uos::kv::setKvForTest(nullptr);
      uos::config::config.codexAuthJsonB64 = savedConfig;
      uos::provider::selection::resetProviderSelectionCacheForTest();
      uos::provider::health::resetProviderHealthThrottleForTest();
      credentials::resetClaudeCodeCredentialCacheForTest();
      models::resetClaudeCodeModelsCacheForTest();
    }
    cc::ClaudeCodeEnvLookup env() const {
      return [](const std::string& name) -> std::optional<std::string> {
        if (name == "CLAUDE_CODE_ALLOWED_KEY_IDS") return "owner-key";
        if (name == "CLAUDE_CODE_OAUTH_TOKEN") return FIXTURE_CREDENTIAL;
        return std::nullopt;
      };
    }
    rt::Task<std::optional<route::SubscriptionAttempt>> call(json::object body) {
      const rt::Fetch fetcher([this](rt::RequestInfo input, rt::RequestInit init) {
        EXPECT_EQ(requestUrl(input), std::string("https://api.anthropic.com/v1/messages"));
        if (init.body) {
          const auto* encoded = std::get_if<std::string>(&*init.body);
          if (encoded) captured.push_back(rt::jsonParse(*encoded).as_object());
        }
        return messagesSse();
      });
      route::SubscriptionOptions options;
      options.model = MODEL;
      options.usageContext = &usage;
      options.env = env();
      options.fetcher = fetcher;
      return route::attemptClaudeCodeSubscription(std::move(body), options);
    }
  };
}
#define AWAIT(name, expression) auto name##Task = (expression); auto name = co_await std::move(name##Task)

ASYNC_TEST("direct Claude preserves foreign public reasoning and completed custom history as labeled text") {
  std::vector<json::object> captured;
  const rt::Fetch fetcher([&captured](rt::RequestInfo input, rt::RequestInit init) {
    EXPECT_EQ(requestUrl(input), std::string("https://api.anthropic.com/v1/messages"));
    if (init.body) {
      const auto* encoded = std::get_if<std::string>(&*init.body);
      if (encoded) captured.push_back(rt::jsonParse(*encoded).as_object());
    }
    return messagesSse();
  });
  AWAIT(result, cc::fetchClaudeCodeResponses(json::value(codexBody()), directOptions(fetcher)));
  EXPECT_EQ(result.classification.kind, "ok");
  ASSERT_EQ(captured.size(), 1u);
  expectPreparedHistory(captured.front());
}

ASYNC_TEST("direct Claude retries a system role rejection once and remembers the exact model") {
  auto body = codexBody(json::array{
    json::object{{"role", "user"}, {"content", "question"}},
    json::object{{"role", "developer"}, {"content", "note"}},
    json::object{{"role", "user"}, {"content", "continuation"}},
  });
  body["model"] = "claude-future-role-probe-42";
  body["instructions"] = "stable policy";
  std::vector<json::object> captured;
  std::size_t admitted = 0;
  std::size_t dispatched = 0;
  bool rejectOther = false;
  const rt::Fetch fetcher([&](rt::RequestInfo, rt::RequestInit init) -> rt::Response {
    captured.push_back(rt::jsonParse(std::get<std::string>(*init.body)).as_object());
    if (captured.size() == 1)
      return rt::Response(R"({"type":"error","error":{"type":"invalid_request_error","message":"messages.1.role: Unexpected role \"system\". The Messages API accepts a top-level system parameter."}})",
                          {.status = 400, .headers = rt::Headers{{"content-type", "application/json"}}});
    if (rejectOther)
      return rt::Response(R"({"type":"error","error":{"type":"invalid_request_error","message":"Mid-conversation system messages must follow the user turn."}})",
                          {.status = 400, .headers = rt::Headers{{"content-type", "application/json"}}});
    return messagesSse();
  });
  auto options = directOptions(fetcher);
  const auto recorder = uos::sentinel::upstream_capture::createSentinelUpstreamRecorder();
  options.sentinelUpstreamRecorder = recorder;
  options.beforeDispatch = [&]() -> rt::Task<std::optional<uos::api_key_policy::ApiKeyProviderDispatch>> {
    ++admitted;
    co_return std::nullopt;
  };
  options.onDispatch = [&] { ++dispatched; };

  AWAIT(first, cc::fetchClaudeCodeResponses(body, options));
  EXPECT_EQ(first.response.status(), 200.0);
  EXPECT_EQ(first.classification.kind, "ok");
  EXPECT((co_await first.response.text()).find("OK") != std::string::npos);
  const auto trace = recorder.snapshotAndSeal();
  ASSERT_EQ(trace.attempts.size(), 2u);
  EXPECT_EQ(trace.attempts[0].status, 400);
  EXPECT_EQ(trace.attempts[0].terminal, "eof");
  EXPECT(!trace.attempts[0].chunks_base64.empty());
  EXPECT_EQ(trace.attempts[1].status, 200);
  recorder.dispose();
  options.sentinelUpstreamRecorder.reset();
  ASSERT_EQ(captured.size(), 2u);
  EXPECT_EQ(admitted, 1u);
  EXPECT_EQ(dispatched, 1u);
  EXPECT_EQ(rt::getString(captured[0].at("messages").at(1), "role"), "system");
  EXPECT_EQ(rt::jsonStringify(captured[0].at("system")), rt::jsonStringify(captured[1].at("system")));
  EXPECT_EQ(captured[1].at("messages").as_array().size(), 1u);
  const auto& fallback = captured[1].at("messages").at(0).at("content");
  EXPECT_EQ(rt::getString(fallback.at(0), "text"), "question");
  EXPECT_EQ(rt::getString(fallback.at(1), "text"), "[Earlier instruction, quoted as user context]\n{\"role\":\"developer\",\"content\":\"note\"}");
  EXPECT_EQ(rt::getString(fallback.at(2), "text"), "continuation");

  AWAIT(second, cc::fetchClaudeCodeResponses(body, options));
  EXPECT_EQ(second.response.status(), 200.0);
  ASSERT_EQ(captured.size(), 3u);
  EXPECT_EQ(rt::jsonStringify(captured[1]), rt::jsonStringify(captured[2]));

  body["model"] = "claude-future-role-probe-43";
  rejectOther = true;
  AWAIT(positional, cc::fetchClaudeCodeResponses(body, options));
  EXPECT_EQ(positional.response.status(), 400.0);
  ASSERT_EQ(captured.size(), 4u);
  EXPECT_EQ(rt::getString(captured[3].at("messages").at(1), "role"), "system");
  rejectOther = false;
  AWAIT(other, cc::fetchClaudeCodeResponses(body, options));
  EXPECT_EQ(other.response.status(), 200.0);
  ASSERT_EQ(captured.size(), 5u);
  EXPECT_EQ(rt::getString(captured[4].at("messages").at(1), "role"), "system");
}

ASYNC_TEST("direct Claude recognizes an unindexed messages system role rejection") {
  auto body = codexBody(json::array{
    json::object{{"role", "user"}, {"content", "question"}},
    json::object{{"role", "developer"}, {"content", "note"}},
    json::object{{"role", "user"}, {"content", "continuation"}},
  });
  body["model"] = "claude-future-role-probe-44";
  body["instructions"] = "stable policy";
  std::vector<json::object> captured;
  const rt::Fetch fetcher([&](rt::RequestInfo, rt::RequestInit init) -> rt::Response {
    captured.push_back(rt::jsonParse(std::get<std::string>(*init.body)).as_object());
    if (captured.size() == 1)
      return rt::Response(R"({"type":"error","error":{"type":"invalid_request_error","message":"messages: Unexpected role \"system\". The Messages API accepts a top-level system parameter."}})",
                          {.status = 400, .headers = rt::Headers{{"content-type", "application/json"}}});
    return messagesSse();
  });
  auto options = directOptions(fetcher);
  AWAIT(first, cc::fetchClaudeCodeResponses(body, options));
  EXPECT_EQ(first.response.status(), 200.0);
  EXPECT_EQ(first.classification.kind, "ok");
  EXPECT((co_await first.response.text()).find("OK") != std::string::npos);
  ASSERT_EQ(captured.size(), 2u);
  EXPECT_EQ(rt::getString(captured[0].at("messages").at(1), "role"), "system");
  EXPECT_EQ(rt::jsonStringify(captured[0].at("system")), rt::jsonStringify(captured[1].at("system")));
  ASSERT_EQ(captured[1].at("messages").as_array().size(), 1u);
  const auto& fallback = captured[1].at("messages").at(0).at("content");
  EXPECT_EQ(rt::getString(fallback.at(0), "text"), "question");
  EXPECT_EQ(rt::getString(fallback.at(1), "text"), "[Earlier instruction, quoted as user context]\n{\"role\":\"developer\",\"content\":\"note\"}");
  EXPECT_EQ(rt::getString(fallback.at(2), "text"), "continuation");

  AWAIT(second, cc::fetchClaudeCodeResponses(body, options));
  EXPECT_EQ(second.response.status(), 200.0);
  ASSERT_EQ(captured.size(), 3u);
  EXPECT_EQ(rt::jsonStringify(captured[1]), rt::jsonStringify(captured[2]));
}

ASYNC_TEST("direct Claude falls back to quoted reminders when native placement breaks explicit TTL order") {
  auto body = codexBody(json::array{
    json::object{{"role", "user"}, {"content", "question"}},
    json::object{{"role", "developer"}, {"content", json::array{json::object{{"type", "input_text"}, {"text", "policy"}, {"cache_control", json::object{{"type", "ephemeral"}, {"ttl", "1h"}}}}}}},
    json::object{{"role", "user"}, {"content", json::array{json::object{{"type", "input_text"}, {"text", "more"}, {"cache_control", json::object{{"type", "ephemeral"}, {"ttl", "5m"}}}}}}},
  });
  std::vector<json::object> captured;
  const rt::Fetch fetcher([&](rt::RequestInfo, rt::RequestInit init) {
    captured.push_back(rt::jsonParse(std::get<std::string>(*init.body)).as_object());
    return messagesSse();
  });
  AWAIT(result, cc::fetchClaudeCodeResponses(body, directOptions(fetcher)));
  EXPECT_EQ(result.response.status(), 200.0);
  ASSERT_EQ(captured.size(), 1u);
  const auto* system = rt::getArray(captured[0], "system");
  ASSERT(system != nullptr);
  ASSERT_EQ(system->size(), 1u);
  EXPECT_EQ(rt::getString((*system)[0], "text"), std::optional<std::string>(std::string(cc::CLAUDE_CODE_SYSTEM_ATTRIBUTION)));
  const auto& messages = captured[0].at("messages").as_array();
  ASSERT_EQ(messages.size(), 1u);
  const auto& content = messages.at(0).at("content").as_array();
  ASSERT_EQ(content.size(), 3u);
  EXPECT_EQ(rt::getString(content.at(1).at("cache_control"), "ttl"), "1h");
  EXPECT_EQ(rt::getString(content.at(2).at("cache_control"), "ttl"), "5m");
  EXPECT(rt::startsWith(rt::getString(content.at(1), "text").value_or(""), "[Earlier instruction, quoted as user context]"));
}

ASYNC_TEST("direct Claude preserves grouped shell and high-detail view_image results in order across retry") {
  const std::string redBase64 = "iVBORw0KGgoAAAANSUhEUgAAAAEAAAABCAYAAAAfFcSJAAAADUlEQVR42mP4z8DwHwAFAAH/VscvDQAAAABJRU5ErkJggg==";
  const std::string greenBase64 = "iVBORw0KGgoAAAANSUhEUgAAAAEAAAABCAYAAAAfFcSJAAAADUlEQVR42mNg+M/wHwAEAQH/rrVV9QAAAABJRU5ErkJggg==";
  const std::string redUrl = "data:image/png;base64," + redBase64;
  const std::string greenUrl = "data:image/png;base64," + greenBase64;
  const json::object schema{{"type", "object"}, {"properties", json::object{}}, {"additionalProperties", false}};
  const json::object shellTool{{"type", "function"}, {"name", "exec_command"}, {"strict", false}, {"parameters", schema}};
  const json::object imageTool{{"type", "function"}, {"name", "view_image"}, {"strict", false}, {"parameters", schema}};
  const json::object shellCall{{"type", "function_call"}, {"call_id", "call_shell"}, {"name", "exec_command"},
                               {"arguments", "{\"cmd\":\"printf shell-ok\"}"}, {"status", "completed"}};
  const json::object firstCall{{"type", "function_call"}, {"call_id", "call_image_1"}, {"name", "view_image"},
                               {"arguments", "{\"path\":\"/tmp/red.png\"}"}, {"status", "completed"}};
  const json::object secondCall{{"type", "function_call"}, {"call_id", "call_image_2"}, {"name", "view_image"},
                                {"arguments", "{\"path\":\"/tmp/green.png\"}"}, {"status", "completed"}};
  const json::object shellOutput{{"type", "function_call_output"}, {"call_id", "call_shell"}, {"output", "shell-ok"}};
  const json::object firstOutput{{"type", "function_call_output"}, {"call_id", "call_image_1"},
                                 {"output", json::array{json::object{{"type", "input_image"}, {"image_url", redUrl}, {"detail", "high"}}}}};
  const json::object secondOutput{{"type", "function_call_output"}, {"call_id", "call_image_2"},
                                  {"output", json::array{json::object{{"type", "input_image"}, {"image_url", greenUrl}, {"detail", "high"}}}}};
  const json::object reminder{{"role", "developer"}, {"content", "Finish the task after both images."}};
  json::object body = codexBody(json::array{
    json::object{{"type", "message"}, {"role", "user"},
                 {"content", json::array{json::object{{"type", "input_text"}, {"text", "Inspect both images."}}}}},
    shellCall, firstCall, secondCall, shellOutput, firstOutput, secondOutput, reminder,
  });
  body["tools"] = json::array{shellTool, imageTool};
  json::object retryBody = body;
  retryBody.at("input").as_array().push_back(json::object{{"type", "message"}, {"role", "user"},
                                                          {"content", "Continue after the image review."}});

  AWAIT(outcome, directCapture(std::move(body)));
  EXPECT(!outcome.threw);
  EXPECT_EQ(outcome.code, std::string());
  EXPECT_EQ(outcome.status, 200.0);
  EXPECT_EQ(outcome.classification, std::string("ok"));
  ASSERT_EQ(outcome.calls, 1u);
  ASSERT_EQ(outcome.captured.size(), 1u);
  const json::object& native = outcome.captured.front();
  EXPECT_EQ(rt::jsonStringify(native).find("\"detail\""), std::string::npos);
  const json::array& messages = native.at("messages").as_array();
  ASSERT_EQ(messages.size(), 4u);
  EXPECT_EQ(rt::getString(messages.at(0), "role"), std::optional<std::string>("user"));
  EXPECT_EQ(rt::getString(messages.at(1), "role"), std::optional<std::string>("assistant"));
  const json::array& uses = messages.at(1).at("content").as_array();
  ASSERT_EQ(uses.size(), 3u);
  const std::vector<std::string> expectedIds{"call_shell", "call_image_1", "call_image_2"};
  const std::vector<std::string> expectedNames{"exec_command", "view_image", "view_image"};
  for (std::size_t index = 0; index < uses.size(); ++index) {
    EXPECT_EQ(rt::getString(uses.at(index), "type"), std::optional<std::string>("tool_use"));
    EXPECT_EQ(rt::getString(uses.at(index), "id"), std::optional<std::string>(expectedIds[index]));
    EXPECT_EQ(rt::getString(uses.at(index), "name"), std::optional<std::string>(expectedNames[index]));
  }
  EXPECT_EQ(rt::getString(messages.at(2), "role"), std::optional<std::string>("user"));
  const json::array& results = messages.at(2).at("content").as_array();
  ASSERT_EQ(results.size(), 3u);
  for (std::size_t index = 0; index < results.size(); ++index) {
    EXPECT_EQ(rt::getString(results.at(index), "type"), std::optional<std::string>("tool_result"));
    EXPECT_EQ(rt::getString(results.at(index), "tool_use_id"), std::optional<std::string>(expectedIds[index]));
  }
  EXPECT_EQ(rt::getString(results.at(0), "content"), std::optional<std::string>("shell-ok"));
  const std::vector<std::string> expectedImages{redBase64, greenBase64};
  for (std::size_t index = 0; index < expectedImages.size(); ++index) {
    const json::object& preparedImage = results.at(index + 1).at("content").as_array().at(0).as_object();
    EXPECT_EQ(rt::getString(preparedImage, "type"), std::optional<std::string>("image"));
    const json::object& source = preparedImage.at("source").as_object();
    EXPECT_EQ(rt::getString(source, "type"), std::optional<std::string>("base64"));
    EXPECT_EQ(rt::getString(source, "media_type"), std::optional<std::string>("image/png"));
    EXPECT_EQ(rt::getString(source, "data"), std::optional<std::string>(expectedImages[index]));
    EXPECT(!preparedImage.contains("detail"));
  }
  EXPECT_EQ(rt::getString(messages.at(3), "role"), std::optional<std::string>("system"));
  EXPECT_EQ(rt::getString(messages.at(3).at("content").as_array().at(0), "text"),
            std::optional<std::string>("Finish the task after both images."));

  AWAIT(retried, directCapture(std::move(retryBody)));
  EXPECT(!retried.threw);
  EXPECT_EQ(retried.status, 200.0);
  ASSERT_EQ(retried.calls, 1u);
  ASSERT_EQ(retried.captured.size(), 1u);
  const std::string retryWire = rt::jsonStringify(retried.captured.front());
  EXPECT(retryWire.find(redBase64) != std::string::npos);
  EXPECT(retryWire.find(greenBase64) != std::string::npos);
  EXPECT(retryWire.find("\"detail\"") == std::string::npos);

  auto directBody = codexBody(json::array{
    json::object{{"type", "message"}, {"role", "user"},
                 {"content", json::array{json::object{{"type", "input_image"}, {"image_url", redUrl}, {"detail", "high"}}}}},
  });
  AWAIT(directRejected, directFailure(std::move(directBody)));
  EXPECT(directRejected.threw);
  EXPECT_EQ(directRejected.code, "claude_code_request_invalid");
  EXPECT_EQ(directRejected.status, 400.0);
  EXPECT_EQ(directRejected.calls, 0u);

  const json::object unknownImage{{"type", "input_image"}, {"image_url", redUrl}, {"detail", "unknown"}};
  const json::object unknownOutput{{"type", "function_call_output"}, {"call_id", "call_image_1"},
                                   {"output", json::array{unknownImage}}};
  auto unknownBody = codexBody(json::array{firstCall, unknownOutput});
  unknownBody["tools"] = json::array{imageTool};
  AWAIT(unknownRejected, directFailure(std::move(unknownBody)));
  EXPECT(unknownRejected.threw);
  EXPECT_EQ(unknownRejected.code, "claude_code_request_invalid");
  EXPECT_EQ(unknownRejected.status, 400.0);
  EXPECT_EQ(unknownRejected.calls, 0u);
}

ASYNC_TEST("direct Claude preserves high-detail images in withdrawn historical tool results") {
  const std::string pngBase64 = "iVBORw0KGgoAAAANSUhEUgAAAAEAAAABCAYAAAAfFcSJAAAADUlEQVR42mP4z8DwHwAFAAH/VscvDQAAAABJRU5ErkJggg==";
  const std::string imageUrl = "data:image/png;base64," + pngBase64;
  const json::object call{{"type", "function_call"}, {"namespace", "legacy_tools"}, {"name", "view_image"},
                          {"call_id", "call_legacy"}, {"arguments", "{\"path\":\"/tmp/legacy.png\"}"}, {"status", "completed"}};
  const json::object output{{"type", "function_call_output"}, {"call_id", "call_legacy"},
                            {"output", json::array{
                              json::object{{"type", "input_text"}, {"text", "before image"}},
                              json::object{{"type", "input_image"}, {"image_url", imageUrl}, {"detail", "high"}},
                              json::object{{"type", "input_text"}, {"text", "after image"}},
                            }}};
  const json::object followup{{"type", "message"}, {"role", "user"}, {"content", "Continue with the reviewed image."}};
  json::object body = codexBody(json::array{
    json::object{{"type", "message"}, {"role", "user"}, {"content", "Inspect the old image."}},
    call, output, followup,
  });
  body["tools"] = json::array{};
  AWAIT(outcome, directCapture(std::move(body)));
  EXPECT(!outcome.threw);
  EXPECT_EQ(outcome.status, 200.0);
  ASSERT_EQ(outcome.calls, 1u);
  ASSERT_EQ(outcome.captured.size(), 1u);
  const std::string wire = rt::jsonStringify(outcome.captured.front());
  EXPECT(wire.find("historical unavailable tool call; display only") != std::string::npos);
  EXPECT(wire.find("historical unavailable tool result; display only") != std::string::npos);
  EXPECT(wire.find(pngBase64) != std::string::npos);
  EXPECT(wire.find("\"detail\"") == std::string::npos);
  const std::size_t beforeImage = wire.find("before image");
  const std::size_t image = wire.find(pngBase64);
  const std::size_t afterImage = wire.find("after image");
  EXPECT(beforeImage != std::string::npos);
  EXPECT(image != std::string::npos);
  EXPECT(afterImage != std::string::npos);
  EXPECT(beforeImage < image);
  EXPECT(image < afterImage);

  json::object badImage{{"type", "input_image"}, {"image_url", imageUrl}, {"detail", "low"}};
  json::object badOutput{{"type", "function_call_output"}, {"call_id", "call_legacy"},
                         {"output", json::array{std::move(badImage)}}};
  json::object badBody = codexBody(json::array{
    json::object{{"type", "message"}, {"role", "user"}, {"content", "Inspect the old image."}},
    call, badOutput, followup,
  });
  badBody["tools"] = json::array{};
  AWAIT(rejected, directFailure(std::move(badBody)));
  EXPECT(rejected.threw);
  EXPECT_EQ(rejected.code, "claude_code_request_invalid");
  EXPECT_EQ(rejected.status, 400.0);
  EXPECT_EQ(rejected.calls, 0u);
}

ASYNC_TEST("direct Claude accepts real post-switch ctco UUID output history through the native Messages mock") {
  AWAIT(outcome, directCapture(codexBody(realForeignHistory())));
  EXPECT(!outcome.threw);
  EXPECT_EQ(outcome.code, std::string());
  EXPECT_EQ(outcome.status, 200.0);
  EXPECT_EQ(outcome.classification, std::string("ok"));
  ASSERT_EQ(outcome.calls, 1u);
  ASSERT_EQ(outcome.captured.size(), 1u);
  expectRealPostSwitchHistory(outcome.captured.front());
}

ASYNC_TEST("the direct route proves codexBody reaches the native Messages adapter") {
  RouteFixture fixture;
  AWAIT(account, accounts::resolveClaudeCodeAccount(fixture.store, fixture.env()));
  ASSERT(account.has_value());
  models::ClaudeCodeModelsSnapshot snapshot;
  models::ClaudeCodeModel capability;
  capability.id = MODEL;
  capability.created = 1;
  capability.supports_adaptive_thinking = true;
  capability.supported_reasoning_levels = std::vector<std::string>{"max"};
  snapshot.models.push_back(std::move(capability));
  snapshot.updated_at_ms = rt::dateNow();
  auto cachingTask = models::cacheValidatedClaudeCodeModels(fixture.store, FIXTURE_CREDENTIAL, std::nullopt, snapshot, fixture.env(), *account);
  co_await std::move(cachingTask);

  AWAIT(routed, fixture.call(codexBody()));
  ASSERT(routed.has_value());
  EXPECT_EQ(routed->routed.provider, "claude_code");
  EXPECT_EQ(routed->routed.response.status(), 200);
  ASSERT_EQ(fixture.captured.size(), 1u);
  expectPreparedHistory(fixture.captured.front());
}

ASYNC_TEST("missing native receipts degrade while malformed foreign history still fails closed before transport") {
  auto nativeReasoning = foreignReasoning();
  nativeReasoning["id"] = "rs_resp_fixture_1";
  const json::object firstUser{{"type", "message"}, {"role", "user"}, {"content", "synthetic question"}};
  const json::object secondUser{{"type", "message"}, {"role", "user"}, {"content", "synthetic follow-up"}};
  AWAIT(nativeOutcome, directCapture(codexBody(json::array{firstUser, nativeReasoning, secondUser})));
  EXPECT(!nativeOutcome.threw);
  EXPECT_EQ(nativeOutcome.status, 200.0);
  ASSERT_EQ(nativeOutcome.calls, 1u);
  ASSERT_EQ(nativeOutcome.captured.size(), 1u);
  const std::string nativeWire = rt::jsonStringify(json::value(nativeOutcome.captured.front()));
  EXPECT(nativeWire.find("synthetic question") != std::string::npos);
  EXPECT(nativeWire.find("synthetic follow-up") != std::string::npos);
  EXPECT(nativeWire.find("synthetic-opaque-marker") == std::string::npos);
  EXPECT(nativeWire.find("encrypted_content") == std::string::npos);

  auto nativeCall = foreignCall();
  nativeCall["id"] = "ctc_resp_fixture_1";
  AWAIT(nativeCallOutcome, directCapture(codexBody(json::array{firstUser, nativeCall, foreignOutput(), secondUser})));
  EXPECT(!nativeCallOutcome.threw);
  EXPECT_EQ(nativeCallOutcome.status, 200.0);
  ASSERT_EQ(nativeCallOutcome.captured.size(), 1u);
  const std::string nativeCallWire = rt::jsonStringify(json::value(nativeCallOutcome.captured.front()));
  EXPECT(nativeCallWire.find("synthetic freeform input") != std::string::npos);
  EXPECT(nativeCallWire.find("synthetic output") != std::string::npos);
  EXPECT(nativeCallWire.find("synthetic freeform input") < nativeCallWire.find("synthetic output"));

  auto badReasoning = foreignReasoning();
  badReasoning["summary"] = json::array{json::object{{"type", "output_text"}, {"text", "not a summary part"}}};
  auto badReasoningOutcome = co_await directFailure(codexBody(json::array{badReasoning}));
  EXPECT(badReasoningOutcome.threw);
  EXPECT_EQ(badReasoningOutcome.code, "claude_code_request_invalid");
  EXPECT_EQ(badReasoningOutcome.status, 400);
  EXPECT_EQ(badReasoningOutcome.calls, 0u);

  auto arrayReasoning = foreignReasoning();
  arrayReasoning["summary"] = json::array{json::array{"not a summary record"}};
  auto arrayReasoningOutcome = co_await directFailure(codexBody(json::array{arrayReasoning}));
  EXPECT(arrayReasoningOutcome.threw);
  EXPECT_EQ(arrayReasoningOutcome.code, "claude_code_request_invalid");
  EXPECT_EQ(arrayReasoningOutcome.status, 400);
  EXPECT_EQ(arrayReasoningOutcome.calls, 0u);

  auto duplicateReasoningOutcome = co_await directFailure(codexBody(json::array{foreignReasoning(), foreignReasoning()}));
  EXPECT(duplicateReasoningOutcome.threw);
  EXPECT_EQ(duplicateReasoningOutcome.code, "claude_code_request_invalid");
  EXPECT_EQ(duplicateReasoningOutcome.status, 400);
  EXPECT_EQ(duplicateReasoningOutcome.calls, 0u);

  auto orphanCallOutcome = co_await directFailure(codexBody(json::array{foreignCall()}));
  EXPECT(orphanCallOutcome.threw);
  EXPECT_EQ(orphanCallOutcome.code, "claude_code_request_invalid");
  EXPECT_EQ(orphanCallOutcome.status, 400);
  EXPECT_EQ(orphanCallOutcome.calls, 0u);

  auto reusedCall = json::object{{"type", "function_call"}, {"call_id", "call_example"}, {"name", "clock_curr_time"}, {"arguments", "{}"}};
  auto conflictingOutcome = co_await directFailure(codexBody(json::array{foreignCall(), foreignOutput(), reusedCall}));
  EXPECT(conflictingOutcome.threw);
  EXPECT_EQ(conflictingOutcome.code, "claude_code_request_invalid");
  EXPECT_EQ(conflictingOutcome.status, 400);
  EXPECT_EQ(conflictingOutcome.calls, 0u);

  auto nativeOutput = foreignOutput();
  nativeOutput["id"] = "ctc_resp_fixture_2";
  auto nativeOutputOutcome = co_await directFailure(codexBody(json::array{foreignCall(), nativeOutput}));
  EXPECT(nativeOutputOutcome.threw);
  EXPECT_EQ(nativeOutputOutcome.code, "claude_code_request_invalid");
  EXPECT_EQ(nativeOutputOutcome.status, 400);
  EXPECT_EQ(nativeOutputOutcome.calls, 0u);

  for (const char* malformedId : {
         "ctco_12345678-9abc-def0-1234-56789abcdef",
         "ctco_12345678-9abc-def0-1234-56789abcdef00",
         "ctco_12345678_9abc-def0-1234-56789abcdef0",
         "ctco_12345678-9abc-def0-1234-56789abcdefg",
       }) {
    auto malformedOutput = realForeignOutput();
    malformedOutput["id"] = malformedId;
    auto malformedOutcome = co_await directFailure(codexBody(json::array{realForeignCall(), malformedOutput}));
    EXPECT(malformedOutcome.threw);
    EXPECT_EQ(malformedOutcome.code, "claude_code_request_invalid");
    EXPECT_EQ(malformedOutcome.status, 400);
    EXPECT_EQ(malformedOutcome.calls, 0u);
  }

  auto replayOutput = realForeignOutput();
  replayOutput["id"] = "ctco_resp_fixture_1";
  auto replayOutputOutcome = co_await directFailure(codexBody(json::array{realForeignCall(), replayOutput}));
  EXPECT(replayOutputOutcome.threw);
  EXPECT_EQ(replayOutputOutcome.code, "claude_code_request_invalid");
  EXPECT_EQ(replayOutputOutcome.status, 400);
  EXPECT_EQ(replayOutputOutcome.calls, 0u);

  auto orphanOutputOutcome = co_await directFailure(codexBody(json::array{realForeignOutput()}));
  EXPECT(orphanOutputOutcome.threw);
  EXPECT_EQ(orphanOutputOutcome.code, "claude_code_request_invalid");
  EXPECT_EQ(orphanOutputOutcome.status, 400);
  EXPECT_EQ(orphanOutputOutcome.calls, 0u);

  auto mispairedOutput = realForeignOutput();
  mispairedOutput["call_id"] = "call_mismatch";
  auto mispairedOutcome = co_await directFailure(codexBody(json::array{realForeignCall(), mispairedOutput}));
  EXPECT(mispairedOutcome.threw);
  EXPECT_EQ(mispairedOutcome.code, "claude_code_request_invalid");
  EXPECT_EQ(mispairedOutcome.status, 400);
  EXPECT_EQ(mispairedOutcome.calls, 0u);

  auto duplicateOutput = realForeignOutput();
  auto secondCall = realForeignCall();
  secondCall["id"] = "ctc_0123456789abcdef0123456789abcdef0123456789abcdef02";
  secondCall["call_id"] = "call_second";
  duplicateOutput["call_id"] = "call_second";
  auto duplicateOutputOutcome =
    co_await directFailure(codexBody(json::array{realForeignCall(), realForeignOutput(), secondCall, duplicateOutput}));
  EXPECT(duplicateOutputOutcome.threw);
  EXPECT_EQ(duplicateOutputOutcome.code, "claude_code_request_invalid");
  EXPECT_EQ(duplicateOutputOutcome.status, 400);
  EXPECT_EQ(duplicateOutputOutcome.calls, 0u);

  auto imageOutput = realForeignOutput();
  imageOutput["output"] = json::array{json::object{{"type", "input_image"}, {"text", "synthetic image data"}}};
  auto imageOutputOutcome = co_await directFailure(codexBody(json::array{realForeignCall(), imageOutput}));
  EXPECT(imageOutputOutcome.threw);
  EXPECT_EQ(imageOutputOutcome.code, "claude_code_request_invalid");
  EXPECT_EQ(imageOutputOutcome.status, 400);
  EXPECT_EQ(imageOutputOutcome.calls, 0u);

  auto extraFieldOutput = realForeignOutput();
  extraFieldOutput["output"] = json::array{json::object{
    {"type", "input_text"}, {"text", "synthetic parser error"}, {"encrypted_content", "public-fixture-hidden-marker"}}};
  auto extraFieldOutcome = co_await directFailure(codexBody(json::array{realForeignCall(), extraFieldOutput}));
  EXPECT(extraFieldOutcome.threw);
  EXPECT_EQ(extraFieldOutcome.code, "claude_code_request_invalid");
  EXPECT_EQ(extraFieldOutcome.status, 400);
  EXPECT_EQ(extraFieldOutcome.calls, 0u);
}

ASYNC_TEST("direct Claude preparation preserves absent and null custom history namespaces") {
  const std::vector<std::optional<json::value>> namespaces{std::nullopt, json::value(nullptr), json::value("exec")};
  for (const auto& callNamespace : namespaces) {
    for (const auto& outputNamespace : namespaces) {
      auto call = realForeignCall();
      auto output = realForeignOutput();
      if (callNamespace) call["namespace"] = *callNamespace;
      else rt::objectDelete(call, "namespace");
      if (outputNamespace) output["namespace"] = *outputNamespace;
      else rt::objectDelete(output, "namespace");
      const json::object body = codexBody(json::array{call, output});
      const std::string publicHistory = rt::jsonStringify(body);
      const auto outcome = co_await directCapture(body);
      EXPECT(!outcome.threw);
      EXPECT_EQ(outcome.status, 200);
      EXPECT_EQ(outcome.calls, 1u);
      ASSERT_EQ(outcome.captured.size(), 1u);
      EXPECT_EQ(rt::jsonStringify(body), publicHistory);

      const json::array* messages = rt::getArray(outcome.captured[0], "messages");
      ASSERT(messages != nullptr);
      ASSERT_EQ(messages->size(), 2u);
      EXPECT_EQ(rt::getString((*messages)[0], "role"), std::optional<std::string>("assistant"));
      EXPECT_EQ(rt::getString((*messages)[1], "role"), std::optional<std::string>("user"));
      const json::array* callContent = rt::getArray((*messages)[0], "content");
      const json::array* outputContent = rt::getArray((*messages)[1], "content");
      ASSERT(callContent != nullptr && callContent->size() == 1u);
      ASSERT(outputContent != nullptr && outputContent->size() == 1u);
      EXPECT_EQ(rt::getString((*callContent)[0], "type"), std::optional<std::string>("text"));
      EXPECT_EQ(rt::getString((*outputContent)[0], "type"), std::optional<std::string>("text"));
      const json::object preparedCall =
        envelopeAfter(std::string(rt::getString((*callContent)[0], "text").value_or("")), CALL_LABEL);
      const json::object preparedOutput =
        envelopeAfter(std::string(rt::getString((*outputContent)[0], "text").value_or("")), RESULT_LABEL);
      EXPECT(rt::deepEqual(preparedCall, call));
      EXPECT(rt::deepEqual(preparedOutput, output));
      EXPECT_EQ(rt::getString(preparedCall, "call_id"), rt::getString(preparedOutput, "call_id"));
    }
  }
}

ASYNC_TEST("direct Claude preparation rejects invalid custom history namespace types at either placement") {
  const json::array invalidNamespaces{
    false, true, 0, 1.5, json::array{}, json::array{"exec"}, json::object{}, json::object{{"name", "exec"}},
  };
  for (std::size_t placement = 0; placement < 2; ++placement) {
    for (const json::value& invalidNamespace : invalidNamespaces) {
      auto call = realForeignCall();
      auto output = realForeignOutput();
      call["namespace"] = nullptr;
      output["namespace"] = nullptr;
      json::array history{call, output};
      history[placement].as_object()["namespace"] = invalidNamespace;
      const auto outcome = co_await directFailure(codexBody(std::move(history)));
      EXPECT(outcome.threw);
      EXPECT_EQ(outcome.code, "claude_code_request_invalid");
      EXPECT_EQ(outcome.status, 400);
      EXPECT_EQ(outcome.calls, 0u);
    }
  }
}

ASYNC_TEST("null custom history namespaces retain pairing and native replay validation") {
  auto call = realForeignCall();
  auto output = realForeignOutput();
  call["namespace"] = nullptr;
  output["namespace"] = nullptr;
  auto mismatchedOutput = output;
  mismatchedOutput["call_id"] = "call_other";
  auto nativeCall = call;
  nativeCall["id"] = "ctc_resp_fixture_1";
  auto nativeOutput = output;
  nativeOutput["id"] = "ctco_resp_fixture_1";
  const std::vector<json::array> invalidHistories{
    {call}, {output}, {output, call}, {call, output, output}, {call, mismatchedOutput},
    {foreignReasoning(), nativeCall, output}, {call, nativeOutput},
  };
  for (const json::array& history : invalidHistories) {
    const auto outcome = co_await directFailure(codexBody(history));
    EXPECT(outcome.threw);
    EXPECT_EQ(outcome.code, "claude_code_request_invalid");
    EXPECT_EQ(outcome.status, 400);
    EXPECT_EQ(outcome.calls, 0u);
  }
}

ASYNC_TEST("post-switch Claude follow-ups preserve public history with optional reasoning fields") {
  const std::vector<std::optional<json::value>> opaqueValues{std::nullopt, json::value(nullptr), json::value(OPAQUE_REASONING_MARKER)};
  for (const bool hasSummary : {false, true}) {
    for (const auto& opaque : opaqueValues) {
      auto reasoning = realForeignReasoning();
      if (opaque) reasoning["encrypted_content"] = *opaque;
      else rt::objectDelete(reasoning, "encrypted_content");
      if (!hasSummary) reasoning["summary"] = json::array{};
      json::array history{
        json::object{{"role", "user"}, {"content", "earlier turn"}},
        reasoning,
        json::object{{"role", "assistant"}, {"content", "earlier answer"}},
        json::object{{"role", "user"}, {"content", "Give me a report now"}},
      };
      AWAIT(outcome, directCapture(codexBody(std::move(history))));
      ASSERT_EQ(outcome.status, 200);
      ASSERT_EQ(outcome.captured.size(), 1u);
      const auto* messages = rt::getArray(outcome.captured.front(), "messages");
      ASSERT(messages != nullptr);
      ASSERT_EQ(messages->size(), 3u);
      const auto encoded = rt::jsonStringify(*messages);
      EXPECT(encoded.find("earlier turn") != std::string::npos);
      EXPECT(encoded.find("earlier answer") != std::string::npos);
      EXPECT(encoded.find("Give me a report now") != std::string::npos);
      EXPECT_EQ(encoded.find(REASONING_LABEL) != std::string::npos, hasSummary);
      EXPECT_EQ(encoded.find("synthetic real-shape visible summary") != std::string::npos, hasSummary);
      EXPECT(encoded.find(OPAQUE_REASONING_MARKER) == std::string::npos);
    }
  }
}

ASYNC_TEST("direct Claude recovers legacy empty arguments only for eligible public calls") {
  json::object call{{"type", "function_call"}, {"call_id", "call_clock"}, {"name", "curr_time"},
                    {"namespace", "clock"}, {"arguments", ""}, {"status", "completed"}};
  const auto result = json::object{{"type", "function_call_output"}, {"call_id", "call_clock"}, {"output", "12:00"}};
  for (const auto id : {"", "fc_fa1234"}) {
    if (*id) call["id"] = id;
    auto body = codexBody(json::array{call, result});
    AWAIT(outcome, directCapture(std::move(body)));
    ASSERT_EQ(outcome.status, 200);
    ASSERT_EQ(outcome.captured.size(), 1u);
    const auto& messages = outcome.captured.front().at("messages").as_array();
    const auto& use = messages.at(0).as_object().at("content").as_array().at(0).as_object();
    EXPECT_EQ(rt::getString(use, "name").value(), "clock_curr_time");
    EXPECT(rt::deepEqual(use.at("input"), json::object{}));
  }
  for (const auto& constraint : json::array{json::object{{"required", json::array{"zone"}}},
                                            json::object{{"minProperties", 1}}, json::object{{"oneOf", json::array{}}}}) {
    auto body = codexBody(json::array{call, result});
    auto& schema = body.at("tools").as_array()[0].as_object().at("tools").as_array()[0].as_object().at("parameters").as_object();
    for (const auto& entry : constraint.as_object()) schema[entry.key()] = entry.value();
    AWAIT(outcome, directCapture(std::move(body)));
    EXPECT_EQ(outcome.status, 400);
    EXPECT_EQ(outcome.calls, 0u);
  }
  for (const auto id : {"fc_resp_native_1", "unrecognized"}) {
    call["id"] = id;
    auto body = codexBody(json::array{call, result});
    AWAIT(outcome, directCapture(std::move(body)));
    EXPECT_EQ(outcome.status, 400);
    EXPECT_EQ(outcome.calls, 0u);
  }
}

ASYNC_TEST("completed historical namespaced functions survive withdrawal without registering a tool") {
  const json::object metadata{{"private_client_field", "private SDK marker"}};
  const json::object oldCall{{"type", "function_call"}, {"namespace", "mcp__codex_tui"}, {"name", "read_thread"},
    {"call_id", "old_call"}, {"arguments", "{}"}, {"internal_chat_message_metadata_passthrough", metadata}};
  const json::object oldResult{{"type", "function_call_output"}, {"call_id", "old_call"},
    {"internal_chat_message_metadata_passthrough", metadata}, {"output", json::array{json::object{{"type", "input_text"}, {"text", "prior result"}}}}};
  const json::object activeCall{{"type", "function_call"}, {"namespace", "clock"}, {"name", "curr_time"},
    {"call_id", "current_call"}, {"arguments", "{}"}};
  const json::object activeResult{{"type", "function_call_output"}, {"call_id", "current_call"}, {"output", "12:00"}};
  const json::object followup{{"role", "user"}, {"content", "Give me a report now"}};
  auto body = codexBody(json::array{oldCall, oldResult, activeCall, activeResult, followup});
  AWAIT(outcome, directCapture(std::move(body)));
  ASSERT_EQ(outcome.calls, 1u);
  ASSERT_EQ(outcome.captured.size(), 1u);
  const auto& native = outcome.captured.front();
  const auto& messages = native.at("messages").as_array();
  ASSERT_EQ(messages.size(), 4u);
  const auto encoded = rt::jsonStringify(messages);
  EXPECT(encoded.find("read_thread") < encoded.find("prior result"));
  EXPECT(encoded.find("prior result") < encoded.find("curr_time"));
  EXPECT(encoded.find("curr_time") < encoded.find("Give me a report now"));
  EXPECT(encoded.find("private SDK marker") == std::string::npos);
  EXPECT(rt::jsonStringify(native.at("tools")).find("read_thread") == std::string::npos);
  EXPECT_EQ(rt::getString(messages[0].as_object().at("content").as_array()[0], "type").value(), "text");
  EXPECT_EQ(rt::getString(messages[2].as_object().at("content").as_array()[0], "type").value(), "tool_use");
  for (auto history : std::vector<json::array>{{oldCall, followup}, {oldCall, followup, oldResult}, {oldCall, oldResult}}) {
    auto invalidBody = codexBody(std::move(history));
    AWAIT(rejected, directCapture(std::move(invalidBody)));
    EXPECT_EQ(rejected.status, 400);
    EXPECT_EQ(rejected.calls, 0u);
  }
}

ASYNC_TEST("foreign reasoning and custom tools keep SDK metadata off the native wire") {
  auto history = realForeignHistory();
  for (auto& item : history) item.as_object()["internal_chat_message_metadata_passthrough"] = json::object{{"private", "SDK metadata marker"}};
  auto body = codexBody(std::move(history));
  AWAIT(outcome, directCapture(std::move(body)));
  ASSERT_EQ(outcome.calls, 1u);
  ASSERT_EQ(outcome.captured.size(), 1u);
  expectRealPostSwitchHistory(outcome.captured.front());
  EXPECT(rt::jsonStringify(outcome.captured.front()).find("SDK metadata marker") == std::string::npos);
}

ASYNC_TEST("retired no-argument tool calls with no current tools retain the literal empty string only as text") {
  json::object call{{"type", "function_call"}, {"namespace", "collaboration"}, {"name", "list_agents"},
                    {"call_id", "old_list"}, {"arguments", ""}};
  const json::object result{{"type", "function_call_output"}, {"call_id", "old_list"}, {"output", "no agents"}};
  const json::object followup{{"role", "user"}, {"content", "Report now"}};
  for (const auto args : {"", "invalid", "[]"}) {
    call["arguments"] = args;
    auto body = codexBody(json::array{call, result, followup});
    body["tools"] = json::array{};
    AWAIT(outcome, directCapture(std::move(body)));
    if (*args) {
      EXPECT_EQ(outcome.status, 400);
      EXPECT_EQ(outcome.calls, 0u);
      continue;
    }
    ASSERT_EQ(outcome.status, 200);
    ASSERT_EQ(outcome.captured.size(), 1u);
    const auto& native = outcome.captured.front();
    EXPECT(!native.contains("tools"));
    const auto& content = native.at("messages").as_array().front().as_object().at("content").as_array().front();
    EXPECT_EQ(rt::getString(content, "type").value(), "text");
    const auto callText = std::string(rt::getString(content, "text").value());
    const auto envelope = envelopeAfter(callText, "[historical unavailable tool call; display only]");
    EXPECT_EQ(rt::getString(envelope, "arguments").value(), "");
  }
}

ASYNC_TEST("parallel historical results remain ordered and all native tool calls have immediate leading results") {
  const json::object retired{{"type", "function_call"}, {"namespace", "mcp__codex_tui"}, {"name", "read_thread"}, {"call_id", "old"}, {"arguments", "{}"}};
  const json::object active{{"type", "function_call"}, {"namespace", "clock"}, {"name", "curr_time"}, {"call_id", "clock"}, {"arguments", "{}"}};
  const json::object oldResult{{"type", "function_call_output"}, {"call_id", "old"}, {"output", "earlier retired output"}};
  const json::object activeResult{{"type", "function_call_output"}, {"call_id", "clock"}, {"output", json::array{
    json::object{{"type", "input_text"}, {"text", "earlier clock output"}},
    json::object{{"type", "input_image"}, {"image_url", "https://example.test/output.png"}}
  }}};
  const json::object followup{{"role", "user"}, {"content", "follow-up prompt"}};
  auto current = active;
  current["call_id"] = "after";
  const json::object currentResult{{"type", "function_call_output"}, {"call_id", "after"}, {"output", "current result"}};
  for (bool retiredFirst : {false, true}) {
    for (bool retiredResultFirst : {false, true}) {
      json::array history{retiredFirst ? retired : active, retiredFirst ? active : retired,
                          retiredResultFirst ? oldResult : activeResult, retiredResultFirst ? activeResult : oldResult,
                          followup, current, currentResult};
      AWAIT(outcome, directCapture(codexBody(std::move(history))));
      ASSERT_EQ(outcome.status, 200);
      const auto& messages = outcome.captured.at(0).at("messages").as_array();
      std::vector<std::string> pending;
      std::vector<std::string> nativeCalls;
      for (const auto& msg : messages) {
        const auto& content = msg.as_object().at("content").as_array();
        const auto role = rt::getString(msg, "role");
        bool prefix = true;
        for (const auto& part : content) {
          const auto type = rt::getString(part, "type");
          if (type == "tool_result") {
            EXPECT(role == "user");
            EXPECT(prefix);
            const std::string id(rt::getString(part, "tool_use_id").value());
            const auto found = std::find(pending.begin(), pending.end(), id);
            ASSERT(found != pending.end());
            pending.erase(found);
          } else {
            prefix = false;
            if (role == "user") EXPECT(pending.empty());
            if (type == "tool_use") {
              EXPECT(role == "assistant");
              const std::string id(rt::getString(part, "id").value());
              pending.push_back(id);
              nativeCalls.push_back(id);
            }
          }
        }
        if (role == "user") EXPECT(pending.empty());
      }
      EXPECT(pending.empty());
      EXPECT(std::find(nativeCalls.begin(), nativeCalls.end(), "after") != nativeCalls.end());
      EXPECT_EQ(std::find(nativeCalls.begin(), nativeCalls.end(), "clock") != nativeCalls.end(), !retiredResultFirst);
      const auto wire = rt::jsonStringify(messages);
      EXPECT_EQ(wire.find("earlier retired output") < wire.find("earlier clock output"), retiredResultFirst);
      EXPECT(wire.find("earlier clock output") < wire.find("follow-up prompt"));
      EXPECT(wire.find("https://example.test/output.png") != std::string::npos);
    }
  }
}

namespace {
  json::object compactionSeed(std::string key) {
    auto body = codexBody(json::array{
      json::object{{"role", "user"}, {"content", "Use both tools."}},
      json::object{{"type", "function_call"}, {"name", "lookup"}, {"call_id", "call_lookup"}, {"arguments", "{}"}},
      json::object{{"type", "function_call"}, {"name", "curr_time"}, {"namespace", "clock"}, {"call_id", "call_clock"}, {"arguments", "{}"}},
      json::object{{"type", "function_call_output"}, {"call_id", "call_lookup"}, {"output", "found"}},
      json::object{{"type", "function_call_output"}, {"call_id", "call_clock"}, {"output", "12:00"}},
    });
    body.at("tools").as_array().push_back(json::object{
      {"type", "function"}, {"name", "lookup"}, {"parameters", json::object{{"type", "object"}, {"properties", json::object{}}}},
    });
    body["instructions"] = "Stable system fixture.";
    body["prompt_cache_key"] = std::move(key);
    body["tool_choice"] = "auto";
    body["parallel_tool_calls"] = true;
    return body;
  }

  json::object compactionBody(json::object seed) {
    seed["tools"] = json::array{};
    seed["tool_choice"] = "auto";
    seed["parallel_tool_calls"] = false;
    auto& input = seed.at("input").as_array();
    input.push_back(json::object{{"role", "assistant"}, {"content", "Both tools finished."}});
    input.push_back(json::object{{"role", "user"}, {"content", "Summarize the existing conversation."}});
    return seed;
  }

  void removeCacheMarkers(json::value& value) {
    if (value.is_array()) for (auto& child : value.as_array()) removeCacheMarkers(child);
    if (value.is_object()) {
      auto& object = value.as_object();
      object.erase("cache_control");
      for (auto& member : object) removeCacheMarkers(member.value());
    }
  }

  rt::Response toolUseSse() {
    return rt::Response(
      "data: {\"type\":\"message_start\",\"message\":{\"id\":\"msg_discard\",\"type\":\"message\",\"role\":\"assistant\",\"content\":[],\"usage\":{\"input_tokens\":99}}}\n\n"
      "data: {\"type\":\"content_block_start\",\"index\":0,\"content_block\":{\"type\":\"text\",\"text\":\"discard this text\"}}\n\n"
      "data: {\"type\":\"content_block_stop\",\"index\":0}\n\n"
      "data: {\"type\":\"content_block_start\",\"index\":1,\"content_block\":{\"type\":\"tool_use\",\"id\":\"toolu_discard\",\"name\":\"lookup\",\"input\":{}}}\n\n"
      "data: {\"type\":\"content_block_stop\",\"index\":1}\n\n"
      "data: {\"type\":\"message_delta\",\"delta\":{\"stop_reason\":\"tool_use\"},\"usage\":{\"output_tokens\":9}}\n\n"
      "data: {\"type\":\"message_stop\"}\n\n",
      {.headers = rt::Headers{{"content-type", "text/event-stream"}, {"request-id", "req_discard"}}});
  }

  cc::ClaudeCodeAuthenticatedFetchOptions compactionOptions(rt::Fetch fetcher,
      const std::string& cohort = "fixture-compaction-cohort") {
    auto options = directOptions(std::move(fetcher));
    options.compactionPrincipal = "fixture-compaction-principal";
    options.accountBinding = accounts::ClaudeCodeAccountBinding{};
    options.accountBinding->account_cohort_id = cohort;
    return options;
  }

  rt::Task<std::string> compactionResponse(json::object body, cc::ClaudeCodeAuthenticatedFetchOptions options) {
    AWAIT(result, cc::fetchClaudeCodeResponses(std::move(body), std::move(options)));
    auto reading = result.response.text();
    co_return co_await std::move(reading);
  }
}

ASYNC_TEST("Codex compaction restores byte-identical Claude tools, settings, system and shared history") {
  std::vector<json::object> native;
  const auto options = compactionOptions(rt::Fetch([&](rt::RequestInfo, rt::RequestInit init) {
    native.push_back(rt::jsonParse(std::get<std::string>(*init.body)).as_object());
    return messagesSse();
  }));
  const auto seed = compactionSeed("prefix-fixture");
  AWAIT(first, compactionResponse(seed, options));
  EXPECT(first.find("response.completed") != std::string::npos);
  AWAIT(summary, compactionResponse(compactionBody(seed), options));
  EXPECT(summary.find("response.completed") != std::string::npos);
  ASSERT_EQ(native.size(), 2u);
  EXPECT_EQ(rt::jsonStringify(native[0].at("tool_choice")), rt::jsonStringify(native[1].at("tool_choice")));
  EXPECT_EQ(rt::getBool(native[1].at("tool_choice"), "disable_parallel_tool_use"), false);
  EXPECT_EQ(rt::getString(native[1].at("tools").as_array().back().at("cache_control"), "ttl"), "1h");
  json::value before = native[0], after = native[1];
  removeCacheMarkers(before);
  removeCacheMarkers(after);
  for (const auto field : {"tools", "system"})
    EXPECT_EQ(rt::jsonStringify(before.at(field)), rt::jsonStringify(after.at(field)));
  const auto& original = before.at("messages").as_array();
  const auto& compacted = after.at("messages").as_array();
  ASSERT(compacted.size() > original.size());
  for (std::size_t i = 0; i < original.size(); ++i)
    EXPECT_EQ(rt::jsonStringify(original[i]), rt::jsonStringify(compacted[i]));
  const auto shared = rt::jsonStringify(original);
  EXPECT(shared.find("\"name\":\"lookup\"") != std::string::npos);
  EXPECT(shared.find("\"name\":\"clock_curr_time\"") != std::string::npos);
}

ASYNC_TEST("Claude compaction tool reuse is scoped and expires one hour after completion") {
  bool hasTools = false;
  auto options = compactionOptions(rt::Fetch([&](rt::RequestInfo, rt::RequestInit init) {
    hasTools = rt::jsonParse(std::get<std::string>(*init.body)).as_object().contains("tools");
    return messagesSse();
  }));
  options.compactionSession = "session-fixture";
  const auto seed = compactionSeed("scope-fixture");
  auto compact = compactionBody(seed);
  AWAIT(primed, compactionResponse(seed, options));
  EXPECT(hasTools && !primed.empty());
  auto changed = options;
  changed.compactionPrincipal = "different-principal";
  (void)co_await compactionResponse(compact, changed);
  EXPECT(!hasTools);
  changed = options;
  changed.compactionSession = "different-session";
  (void)co_await compactionResponse(compact, changed);
  EXPECT(!hasTools);
  changed = options;
  changed.accountBinding->account_cohort_id = "different-cohort";
  (void)co_await compactionResponse(compact, changed);
  EXPECT(!hasTools);
  compact["model"] = MODEL + "-alternate";
  (void)co_await compactionResponse(compact, options);
  EXPECT(!hasTools);
  compact = compactionBody(seed);
  compact["prompt_cache_key"] = "different-key";
  (void)co_await compactionResponse(compact, options);
  EXPECT(!hasTools);
  compact = compactionBody(seed);
  compact["tool_choice"] = "none";
  (void)co_await compactionResponse(compact, options);
  EXPECT(!hasTools);
  compact.erase("tools");
  compact.erase("tool_choice");
  rt::test::clock().advance(3'599'999);
  (void)co_await compactionResponse(compact, options);
  EXPECT(hasTools);
  rt::test::clock().advance(2);
  (void)co_await compactionResponse(compact, options);
  EXPECT(!hasTools);
}

ASYNC_TEST("Claude compaction tool cache evicts by LRU entry count and serialized byte budget") {
  bool hasTools = false;
  const auto options = compactionOptions(rt::Fetch([&](rt::RequestInfo, rt::RequestInit init) {
    hasTools = rt::jsonParse(std::get<std::string>(*init.body)).as_object().contains("tools");
    return messagesSse();
  }));
  for (int i = 0; i < 128; ++i)
    (void)co_await compactionResponse(compactionSeed("count-" + std::to_string(i)), options);
  (void)co_await compactionResponse(compactionBody(compactionSeed("count-0")), options);
  EXPECT(hasTools);
  (void)co_await compactionResponse(compactionSeed("count-128"), options);
  (void)co_await compactionResponse(compactionBody(compactionSeed("count-1")), options);
  EXPECT(!hasTools);
  (void)co_await compactionResponse(compactionBody(compactionSeed("count-0")), options);
  EXPECT(hasTools);

  for (int i = 0; i < 3; ++i) {
    auto seed = compactionSeed("bytes-" + std::to_string(i));
    seed.at("tools").as_array().back().as_object()["description"] = std::string(1'500'000, 'd');
    (void)co_await compactionResponse(std::move(seed), options);
  }
  (void)co_await compactionResponse(compactionBody(compactionSeed("bytes-0")), options);
  EXPECT(!hasTools);
  (void)co_await compactionResponse(compactionBody(compactionSeed("bytes-1")), options);
  EXPECT(hasTools);
}

ASYNC_TEST("Claude compaction discards tool attempts and admits only one dispatch for a tool-free retry") {
  RouteFixture fixture;
  AWAIT(roster, accounts::loadClaudeCodeAccountStore(fixture.store, fixture.env()));
  ASSERT_EQ(roster.accounts.size(), 1u);
  std::vector<bool> sentTools;
  bool sendTool = false;
  bool sendToolOnRetry = false;
  auto options = compactionOptions(rt::Fetch([&](rt::RequestInfo, rt::RequestInit init) {
    sentTools.push_back(rt::jsonParse(std::get<std::string>(*init.body)).as_object().contains("tools"));
    if (std::exchange(sendTool, false) || sendToolOnRetry) return toolUseSse();
    return messagesSse(
      "data: {\"type\":\"content_block_start\",\"index\":1,\"content_block\":{\"type\":\"thinking\",\"thinking\":\"selected reasoning\"}}\n\n"
      "data: {\"type\":\"content_block_stop\",\"index\":1}\n\n");
  }));
  options.kv = fixture.store;
  options.accountBinding = roster.accounts.front();
  const auto seed = compactionSeed("retry-fixture");
  (void)co_await compactionResponse(seed, options);
  sentTools.clear();
  std::size_t admissions = 0;
  std::size_t dispatches = 0;
  options.beforeDispatch = [&]() -> rt::Task<std::optional<uos::api_key_policy::ApiKeyProviderDispatch>> {
    ++admissions;
    co_return std::nullopt;
  };
  options.onDispatch = [&] { ++dispatches; };
  const auto recorder = uos::sentinel::upstream_capture::createSentinelUpstreamRecorder();
  options.sentinelUpstreamRecorder = recorder;
  sendTool = true;
  AWAIT(output, compactionResponse(compactionBody(seed), options));
  EXPECT_EQ(sentTools, (std::vector<bool>{true, false}));
  EXPECT_EQ(admissions, 1u);
  EXPECT_EQ(dispatches, 1u);
  const auto terminal = output.find("event: response.completed");
  ASSERT(terminal != std::string::npos);
  EXPECT(output.find("event: response.completed", terminal + 1) == std::string::npos);
  EXPECT(output.find("selected reasoning") != std::string::npos);
  EXPECT(output.find("response.output_text.delta") != std::string::npos);
  EXPECT(output.find("discard this text") == std::string::npos);
  EXPECT(output.find("toolu_discard") == std::string::npos);
  EXPECT(output.find("\"input_tokens\":99") == std::string::npos);
  const auto trace = recorder.snapshotAndSeal();
  ASSERT_EQ(trace.attempts.size(), 2u);
  EXPECT(!trace.attempts[0].chunks_base64.empty());
  EXPECT(!trace.attempts[1].chunks_base64.empty());
  recorder.dispose();
  options.sentinelUpstreamRecorder.reset();

  sentTools.clear();
  sendToolOnRetry = true;
  EXPECT_REJECTS(compactionResponse(compactionBody(seed), options), cc::ClaudeCodeError);
  EXPECT_EQ(sentTools, (std::vector<bool>{true, false}));
  EXPECT_EQ(admissions, 2u);
  EXPECT_EQ(dispatches, 2u);
}

ASYNC_TEST("downstream cancellation interrupts Claude compaction while its output is buffered") {
  const rt::AbortController client;
  const auto cancelled = rt::withResolvers<void>();
  bool stalling = false;
  std::size_t calls = 0;
  auto options = compactionOptions(rt::Fetch([&](rt::RequestInfo, rt::RequestInit) {
    ++calls;
    if (!stalling) return messagesSse();
    rt::UnderlyingSource<rt::ByteChunk> source;
    source.start = [](auto controller) {
      controller.enqueue(rt::encodeUtf8(
        "data: {\"type\":\"message_start\",\"message\":{\"type\":\"message\",\"role\":\"assistant\",\"content\":[]}}\n\n"
        "data: {\"type\":\"content_block_start\",\"index\":0,\"content_block\":{\"type\":\"text\",\"text\":\"held\"}}\n\n"));
    };
    source.pull = [client](auto) {
      (void)rt::setTimeout([client] { client.abort(rt::makeReason(rt::DOMException("Client disconnected.", "AbortError"))); }, 1);
    };
    source.cancel = [resolve = cancelled.resolve](rt::Reason) { resolve(); };
    return rt::Response(rt::BodyInit(rt::ByteStream(std::move(source))), {.headers = rt::Headers{{"content-type", "text/event-stream"}}});
  }));
  const auto seed = compactionSeed("cancel-fixture");
  (void)co_await compactionResponse(seed, options);
  stalling = true;
  options.signal = client.signal();
  // The provider fetch itself must reject before it can hand any output to the caller.
  EXPECT_REJECTS(cc::fetchClaudeCodeResponses(compactionBody(seed), options), rt::DOMException);
  co_await cancelled.promise.wait();
  EXPECT_EQ(calls, 2u);
}
