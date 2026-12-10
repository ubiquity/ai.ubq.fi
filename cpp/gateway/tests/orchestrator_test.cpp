// Links: (none)
#include "uos/synthetic/orchestrator.hpp"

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
}

TEST("orchestrator: fallback classification stops at commitment and passes client errors") {
  using D = orchestrator::AttemptDisposition;
  EXPECT(orchestrator::attemptDisposition(200, "", false) == D::delivered);
  EXPECT(orchestrator::attemptDisposition(429, "", false) == D::retry);
  EXPECT(orchestrator::attemptDisposition(503, "", false) == D::retry);
  EXPECT(orchestrator::attemptDisposition(404, "", false) == D::retry);
  EXPECT(orchestrator::attemptDisposition(400, "claude_code_request_invalid", false) == D::retry);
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

TEST("orchestrator: catalog intersection uses the minimum window and common levels") {
  const auto contract = orchestrator::catalogContract();
  EXPECT_EQ(contract.context_window, 200000);
  EXPECT_EQ(contract.reasoning_levels, (std::vector<std::string>{"low", "medium", "high"}));
  EXPECT_EQ(contract.default_reasoning_level, "medium");
  EXPECT(orchestrator::isAdvertisedEffort("medium"));
  EXPECT(!orchestrator::isAdvertisedEffort("max"));
  EXPECT_EQ(orchestrator::normalizeEffort("ultra"), "max");
}
