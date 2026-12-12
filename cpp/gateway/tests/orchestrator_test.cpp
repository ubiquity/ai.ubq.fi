// Links the sources of tests/orchestrator_handler_test.cpp.
#include "uos/synthetic/orchestrator.hpp"

#include "uos/rt/date.hpp"
#include "uos/rt/json.hpp"
#include "uos/rt/test.hpp"

using namespace uos;
using namespace uos::synthetic;

TEST("orchestrator: static order and exact aliases are bounded") {
  const std::vector<std::string> expected{"claude-fable-5-2", "gemini-4-neon", "gpt-6.2-astra", "claude-opus-5-5", "gpt-6.2-sol", "gpt-6-luna"};
  EXPECT_EQ(orchestrator::candidateOrder({}), expected);
  EXPECT_EQ(orchestrator::aliasGatewayId("gpt-6-2-astra"), std::optional<std::string>("gpt-6.2-astra"));
  EXPECT_EQ(orchestrator::aliasGatewayId("gpt-6-2-sol"), std::optional<std::string>("gpt-6.2-sol"));
  EXPECT(!orchestrator::aliasGatewayId("gpt-6.2-astra"));
  EXPECT(!orchestrator::candidate("codex-auto-review"));
  EXPECT(!orchestrator::candidate("gpt-reserve"));
  const auto* claude = orchestrator::candidate("claude-fable-5-2");
  const auto* gemini = orchestrator::candidate("gemini-4-neon");
  const auto* gpt = orchestrator::candidate("gpt-6.2-astra");
  ASSERT(claude); ASSERT(gemini); ASSERT(gpt);
  EXPECT_EQ(claude->max_reasoning_level, "max");
  EXPECT_EQ(gemini->max_reasoning_level, "xhigh");
  EXPECT_EQ(gpt->max_reasoning_level, "max");
}

TEST("orchestrator: AA ranking sorts known candidates and ignores unknown slugs") {
  const auto payload = rt::jsonParse(R"json([{"data":[{"slug":"gpt-6-2-sol","evaluations":{"artificial_analysis_intelligence_index":91}},{"slug":"claude-fable-5-2","evaluations":{"artificial_analysis_intelligence_index":99}},{"slug":"unknown-above","evaluations":{"artificial_analysis_intelligence_index":100}}]}])json");
  const auto scores = orchestrator::parseAaRanking(payload.as_array());
  const std::vector<std::string> expected{"claude-fable-5-2", "gpt-6.2-sol", "gemini-4-neon", "gpt-6.2-astra", "claude-opus-5-5", "gpt-6-luna"};
  EXPECT_EQ(orchestrator::candidateOrder(scores), expected);
}

TEST("orchestrator: cooldowns skip without dispatch and auth clears on generation change") {
  const orchestrator::ModelCooldown rate{"gpt-6.2-astra", "rate_limit", 2000, std::nullopt};
  EXPECT(orchestrator::cooldownSuppressed(rate, 1000, std::nullopt));
  EXPECT(!orchestrator::cooldownSuppressed(rate, 2000, std::nullopt));
  const orchestrator::ModelCooldown auth{"claude-opus-5-5", "auth", 9000, std::string("generation-a")};
  EXPECT(orchestrator::cooldownSuppressed(auth, 1000, std::string("generation-a")));
  EXPECT(!orchestrator::cooldownSuppressed(auth, 1000, std::string("generation-b")));
  const rt::Headers headers{{"retry-after", "110572"}};
  EXPECT_EQ(orchestrator::retryAfterMs(headers, 1000), std::optional<double>(110572000));
  const double now = rt::Date::parse("2026-12-10T12:00:00Z");
  const rt::Headers dateHeaders{{"retry-after", rt::Date(now + 60000).toUTCString()}};
  EXPECT_EQ(orchestrator::retryAfterMs(dateHeaders, now), std::optional<double>(60000));
}

TEST("orchestrator: fallback classification stops at commitment and passes client errors") {
  using D = orchestrator::AttemptDisposition;
  EXPECT(orchestrator::attemptDisposition(200, "", false) == D::delivered);
  EXPECT(orchestrator::attemptDisposition(429, "", false) == D::retry);
  EXPECT(orchestrator::attemptDisposition(503, "", false) == D::retry);
  EXPECT(orchestrator::attemptDisposition(404, "", false) == D::retry);
  EXPECT(orchestrator::attemptDisposition(400, "claude_code_request_invalid", false) == D::retry);
  EXPECT(orchestrator::attemptDisposition(400, "gemini_unsupported_content", false) == D::retry);
  EXPECT(orchestrator::attemptDisposition(400, "invalid_request_error", false) == D::client_error);
  EXPECT(orchestrator::attemptDisposition(500, "", true) == D::committed_failure);
  EXPECT(orchestrator::attemptDisposition(200, "", true) == D::delivered);
}

TEST("orchestrator: conversation pins are bounded, expire and switch") {
  orchestrator::resetPinsForTest();
  orchestrator::recordConversationPin("thread", "gpt-6.2-astra", 1000);
  EXPECT_EQ(orchestrator::conversationPin("thread", 1001), std::optional<std::string>("gpt-6.2-astra"));
  orchestrator::recordConversationPin("thread", "gemini-4-neon", 1002);
  EXPECT_EQ(orchestrator::conversationPin("thread", 1003), std::optional<std::string>("gemini-4-neon"));
  EXPECT(!orchestrator::conversationPin("thread", 1000 + static_cast<double>(orchestrator::PIN_TTL_MS) + 10));
  orchestrator::resetPinsForTest();
  for (std::size_t index = 0; index < orchestrator::MAX_PINS + 8; ++index)
    orchestrator::recordConversationPin("thread-" + std::to_string(index), "gpt-6.2-astra", 1000);
  EXPECT_EQ(orchestrator::pinCountForTest(), orchestrator::MAX_PINS);
  orchestrator::resetPinsForTest();
}

TEST("orchestrator: switching strips provider state and keeps user input") {
  const auto raw = rt::jsonParse(R"json({"previous_response_id":"resp_old","prompt_cache_key":"c","input":[{"type":"reasoning","encrypted_content":"opaque"},{"type":"message","role":"user","content":[{"type":"input_text","text":"hello"}]}]})json");
  const auto stripped = orchestrator::withoutProviderState(raw.as_object());
  EXPECT(!rt::get(stripped, "previous_response_id"));
  const auto* input = rt::getArray(stripped, "input");
  ASSERT(input);
  ASSERT_EQ(input->size(), 1u);
  EXPECT_EQ(rt::getString((*input)[0], "type"), std::optional<std::string_view>("message"));
}

TEST("orchestrator: conversation key prefers the Codex cache key and thread metadata") {
  const rt::Request request("http://fixture.invalid/v1/responses",
                            {.headers = rt::Headers{{"x-codex-turn-metadata", R"({"thread_id":"thread-1","session_id":"session-1"})"}}});
  EXPECT_EQ(orchestrator::conversationKey(request, json::object{{"prompt_cache_key", "cache-1"}}), "cache-1");
  EXPECT_EQ(orchestrator::conversationKey(request, json::object{}), "thread-1");
}

TEST("orchestrator: every normal Codex effort is accepted and clamped per candidate") {
  const auto* claude = orchestrator::candidate("claude-fable-5-2");
  const auto* gemini = orchestrator::candidate("gemini-4-neon");
  const auto* gpt = orchestrator::candidate("gpt-6.2-astra");
  ASSERT(claude); ASSERT(gemini); ASSERT(gpt);
  EXPECT_EQ(orchestrator::effortForCandidate(*claude, "max"), "max");
  EXPECT_EQ(orchestrator::effortForCandidate(*claude, "xhigh"), "xhigh");
  EXPECT_EQ(orchestrator::effortForCandidate(*gemini, "max"), "xhigh");
  EXPECT_EQ(orchestrator::effortForCandidate(*gemini, "ultra"), "xhigh");
  EXPECT_EQ(orchestrator::effortForCandidate(*gpt, "ultra"), "max");
  EXPECT_EQ(orchestrator::effortForCandidate(*gpt, "xhigh"), "xhigh");
  EXPECT_EQ(orchestrator::effortForCandidate(*gpt, "minimal"), "low");
  EXPECT_EQ(orchestrator::effortForCandidate(*gpt, "none"), "low");
  for (const auto level : {"none", "minimal", "low", "medium", "high", "xhigh", "max", "ultra"}) EXPECT(orchestrator::isSupportedEffort(level));
  EXPECT(!orchestrator::isSupportedEffort("banana"));
  const auto record = orchestrator::withCandidateEffort(json::object{{"reasoning", json::object{{"effort", "ultra"}, {"summary", "auto"}}}}, "max");
  EXPECT_EQ(rt::getString(*rt::getObject(record, "reasoning"), "effort"), std::optional<std::string_view>("max"));
  EXPECT_EQ(rt::getString(*rt::getObject(record, "reasoning"), "summary"), std::optional<std::string_view>("auto"));
}

TEST("orchestrator: catalog advertises the normal Codex levels and largest enabled window") {
  const auto contract = orchestrator::catalogContract();
  EXPECT_EQ(contract.context_window, 1000000);
  EXPECT_EQ(contract.reasoning_levels, (std::vector<std::string>{"low", "medium", "high", "xhigh", "max", "ultra"}));
  EXPECT_EQ(contract.default_reasoning_level, "medium");
  EXPECT(orchestrator::isAdvertisedEffort("medium"));
  EXPECT(orchestrator::isAdvertisedEffort("max"));
  EXPECT(orchestrator::isAdvertisedEffort("ultra"));
  EXPECT_EQ(orchestrator::normalizeEffort("ultra"), "max");
}

TEST("orchestrator: provider codes outrank generic HTTP status classes") {
  using orchestrator::FailureClass;
  EXPECT(orchestrator::failureClassForStatus(429, "gemini_auth_rejected") == FailureClass::auth);
  EXPECT(orchestrator::failureClassForStatus(401, "gemini_auth_rejected") == FailureClass::auth);
  EXPECT(orchestrator::failureClassForStatus(429, "gemini_rate_limited") == FailureClass::rate_limit);
  EXPECT(orchestrator::failureClassForStatus(429, "claude_code_quota_exhausted") == FailureClass::rate_limit);
  EXPECT(orchestrator::failureClassForStatus(429, "claude_code_cooling_down") == FailureClass::rate_limit);
  EXPECT(orchestrator::failureClassForStatus(404, "model_not_found") == FailureClass::upstream);
  EXPECT(orchestrator::failureClassForStatus(400, "claude_code_request_invalid") == FailureClass::translation);
  EXPECT(orchestrator::failureClassForStatus(400, "gemini_upstream_error") == FailureClass::upstream);
  EXPECT(orchestrator::failureClassForStatus(400, "invalid_request_error") == FailureClass::client);
  EXPECT_EQ(orchestrator::failureClassName(FailureClass::model_not_found), std::string("model_not_found"));
  EXPECT_EQ(orchestrator::failureClassName(FailureClass::rate_limit), std::string("rate_limit"));
  const rt::Headers headers{{"retry-after", "3600"}};
  EXPECT_EQ(orchestrator::retryAfterMs(headers, 1'000.0), std::optional<double>(3'600'000.0));
}

TEST("orchestrator: catalog window follows provider selection and caps larger declared windows") {
  using provider::selection::ProviderSelection;
  const auto window = [](std::vector<std::string> ids) {
    return orchestrator::catalogContract(ProviderSelection{std::move(ids), 0}).context_window;
  };
  EXPECT_EQ(window({"ubiquity", "gemini"}), 524288);
  EXPECT_EQ(window({"ubiquity", "codex"}), 1000000);
  EXPECT_EQ(window({"ubiquity", "claude_code"}), 1000000);
  EXPECT_EQ(window({"ubiquity", "codex", "gemini"}), 1000000);
  EXPECT_EQ(window({"ubiquity", "claude_code", "gemini"}), 1000000);
  EXPECT_EQ(window({"ubiquity", "openlux"}), 0);
  for (const auto& value : orchestrator::CANDIDATES) {
    if (value.provider == "claude_code") EXPECT_EQ(value.context_window, 1000000);
    if (value.provider == "codex") EXPECT_EQ(value.context_window, 1050000);
  }
}

TEST("orchestrator: context rejections retry without a shared cooldown") {
  using orchestrator::FailureClass;
  for (const auto code : {"context_length_exceeded", "context_window_exceeded", "prompt_too_long", "input_too_long"}) {
    EXPECT(orchestrator::failureClassForStatus(400, code) == FailureClass::context_window);
    EXPECT(orchestrator::attemptDisposition(400, code, false) == orchestrator::AttemptDisposition::retry);
    EXPECT(orchestrator::attemptDisposition(400, code, true) == orchestrator::AttemptDisposition::committed_failure);
  }
  EXPECT_EQ(orchestrator::failureClassName(FailureClass::context_window), "context_window");
  EXPECT_EQ(orchestrator::cooldownDurationMs(FailureClass::context_window), 0);
  for (const auto message : {
         "The input token count (600000) exceeds the maximum number of tokens allowed (524288).",
         "prompt is too long: 250000 tokens > 200000 maximum",
         "This model's maximum context length is 400000 tokens.",
         "Your input exceeds the context window of this model.",
         "The input (600000 tokens) is too long for the model (max 524288 tokens)."}) {
    EXPECT(orchestrator::isContextWindowError(400, "gemini_upstream_error", message));
  }
  EXPECT(orchestrator::isContextWindowError(413, "context_length_exceeded"));
  EXPECT(orchestrator::isContextWindowError(422, "context_length_exceeded"));
  EXPECT(!orchestrator::isContextWindowError(500, "context_length_exceeded"));
  EXPECT(!orchestrator::isContextWindowError(429, "gemini_rate_limited", "prompt is too long"));
  EXPECT(!orchestrator::isContextWindowError(400, "gemini_upstream_error", "max_output_tokens exceeds the maximum number of tokens allowed"));
  EXPECT(!orchestrator::isContextWindowError(400, "invalid_request_error", "Invalid input: tool call id missing"));
  EXPECT(!orchestrator::isContextWindowError(413, "", "Request body too large"));
}
