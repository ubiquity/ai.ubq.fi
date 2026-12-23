// Links: (none)
#include "uos/synthetic/orchestrator.hpp"
#include "uos/models/family_latest.hpp"

#include "uos/rt/date.hpp"
#include "uos/rt/json.hpp"
#include "uos/rt/test.hpp"

#include <algorithm>
#include <array>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

using namespace uos;
using namespace uos::synthetic;

TEST("orchestrator: strict family parsing covers dynamic families and exact base slugs") {
  EXPECT_EQ(orchestrator::aliasGatewayId("gpt-6-3-astra"), std::optional<std::string>("gpt-6.3-astra"));
  EXPECT_EQ(orchestrator::aliasGatewayId("gpt-6-10-astra"), std::optional<std::string>("gpt-6.10-astra"));
  EXPECT_EQ(orchestrator::aliasGatewayId("gpt-6-2-astra"), std::optional<std::string>("gpt-6.2-astra"));
  EXPECT_EQ(orchestrator::aliasGatewayId("gpt-6-luna"), std::optional<std::string>("gpt-6-luna"));
  EXPECT_EQ(models::family_latest::canonicalGatewayModelId("gpt-6-luna", true), std::optional<std::string>("gpt-6-luna"));
  EXPECT_EQ(models::family_latest::canonicalGatewayModelId("gpt-6-luna", false), std::optional<std::string>("gpt-6-luna"));
  EXPECT_EQ(models::family_latest::aaSlugForGatewayModelId("gpt-6-luna"), std::optional<std::string>("gpt-6-luna"));
  EXPECT_EQ(orchestrator::aliasGatewayId("gpt-7-5-terra"), std::optional<std::string>("gpt-7.5-terra"));
  EXPECT_EQ(orchestrator::aliasGatewayId("claude-opus-5-6"), std::optional<std::string>("claude-opus-5-6"));
  EXPECT_EQ(orchestrator::aliasGatewayId("claude-sonnet-4-6"), std::optional<std::string>("claude-sonnet-4-6"));
  EXPECT_EQ(orchestrator::aliasGatewayId("claude-opus-5-10"), std::optional<std::string>("claude-opus-5-10"));
  EXPECT_EQ(models::family_latest::gatewayModelIdFromAaSlug("claude-fable-5-3"), std::optional<std::string>("claude-fable-5-3"));
  EXPECT_EQ(models::family_latest::aaSlugForGatewayModelId("gpt-6.10-astra"), std::optional<std::string>("gpt-6-10-astra"));
  EXPECT_EQ(models::family_latest::aaSlugForGatewayModelId("claude-opus-5-10"), std::optional<std::string>("claude-opus-5-10"));
  EXPECT_EQ(models::family_latest::aaSlugForGatewayModelId("gpt-6-10-astra"), std::optional<std::string>("gpt-6-10-astra"));
  EXPECT(!orchestrator::aliasGatewayId("gpt-6.3-astra"));
  EXPECT(!orchestrator::aliasGatewayId("gpt-6-10-astra-preview"));
  EXPECT(!orchestrator::aliasGatewayId("gpt-6-10-astra-high"));
  EXPECT(!orchestrator::aliasGatewayId("gpt-6-10-astra:max"));
  EXPECT(!orchestrator::aliasGatewayId("claude-opus-5-10-beta"));
  EXPECT(!orchestrator::aliasGatewayId("claude-opus-5-6-xhigh"));
  EXPECT(!orchestrator::aliasGatewayId("claude-opus-4-5-20251101"));
  EXPECT(!orchestrator::aliasGatewayId("gemini-4-neon"));
  EXPECT(!orchestrator::aliasGatewayId("gpt-6--10-astra"));
  EXPECT(!orchestrator::aliasGatewayId("gpt-6-10-1a-astra"));

  const auto parsed = models::family_latest::parseStableFamilyId("gpt-7.05-terra");
  ASSERT(parsed.has_value());
  EXPECT_EQ(parsed->provider, std::string("codex"));
  EXPECT_EQ(parsed->family, std::string("terra"));
  EXPECT_EQ(parsed->key, std::string("codex:terra"));
  EXPECT_EQ(parsed->components, (std::vector<std::string>{"7", "05"}));
  EXPECT_EQ(parsed->version, (std::vector<std::string>{"7", "5"}));
  EXPECT_EQ(models::family_latest::canonicalGatewayModelId("gpt-7.05-terra", true), std::optional<std::string>("gpt-7.05-terra"));
  EXPECT_EQ(models::family_latest::canonicalGatewayModelId("gpt-7-05-terra", true), std::optional<std::string>("gpt-7.05-terra"));
  EXPECT_EQ(models::family_latest::canonicalGatewayModelId("gpt-7-05-terra", false), std::optional<std::string>("gpt-7.05-terra"));
  EXPECT(!models::family_latest::canonicalGatewayModelId("gpt-7.05-terra", false).has_value());

  const auto claude = models::family_latest::parseStableFamilyId("  claude-sonnet-9-2  ");
  ASSERT(claude.has_value());
  EXPECT_EQ(claude->provider, std::string("claude_code"));
  EXPECT_EQ(claude->family, std::string("sonnet"));
  EXPECT_EQ(claude->components, (std::vector<std::string>{"9", "2"}));
  EXPECT_EQ(claude->model, std::string("claude-sonnet-9-2"));
  EXPECT(!models::family_latest::parseStableFamilyId("claude-opus-4-5-20251101").has_value());
}

TEST("orchestrator: AA ranking accepts only exact stable base slugs and preserves versions") {
  const auto payload = rt::jsonParse(R"json([
    {"data":[
      {"slug":"gpt-6-9-astra","evaluations":{"artificial_analysis_intelligence_index":70}},
      {"slug":"gpt-6-10-astra","evaluations":{"artificial_analysis_intelligence_index":99}},
      {"slug":"gpt-6-10-astra-preview","evaluations":{"artificial_analysis_intelligence_index":1000}},
      {"slug":"gpt-6-10-astra-high","evaluations":{"artificial_analysis_intelligence_index":1000}},
      {"slug":"gpt-6-1-astra","evaluations":{"artificial_analysis_intelligence_index":10}},
      {"slug":"gpt-6-2-astra","evaluations":{"artificial_analysis_intelligence_index":999}},
      {"slug":"gpt-6-10-sol","evaluations":{"artificial_analysis_intelligence_index":95}},
      {"slug":"gpt-6-10-luna","evaluations":{"artificial_analysis_intelligence_index":1000}},
      {"slug":"gpt-7-5-terra","evaluations":{"artificial_analysis_intelligence_index":91}},
      {"slug":"claude-sonnet-4-6","evaluations":{"artificial_analysis_intelligence_index":85}},
      {"slug":"claude-opus-5-10","evaluations":{"artificial_analysis_intelligence_index":90}},
      {"slug":"claude-opus-5-6-xhigh","evaluations":{"artificial_analysis_intelligence_index":1000}},
      {"slug":"gpt-6-luna","evaluations":{"artificial_analysis_intelligence_index":50}}
    ]},
    {"data":[
      {"slug":"gpt-6-10-astra","evaluations":{"artificial_analysis_intelligence_index":101}}
    ]}
  ])json");
  const auto scores = orchestrator::parseAaRanking(payload.as_array());
  EXPECT_EQ(scores.at("gpt-6.10-astra"), 101.0);
  EXPECT_EQ(scores.at("gpt-6.9-astra"), 70.0);
  EXPECT_EQ(scores.at("gpt-6.1-astra"), 10.0);
  EXPECT_EQ(scores.at("gpt-6.2-astra"), 999.0);
  EXPECT_EQ(scores.at("gpt-6.10-sol"), 95.0);
  EXPECT_EQ(scores.at("gpt-6.10-luna"), 1000.0);
  EXPECT_EQ(scores.at("gpt-7.5-terra"), 91.0);
  EXPECT_EQ(scores.at("claude-sonnet-4-6"), 85.0);
  EXPECT_EQ(scores.at("claude-opus-5-10"), 90.0);
  EXPECT_EQ(scores.at("gpt-6-luna"), 50.0);
  EXPECT(!scores.contains("gpt-6.10-astra-preview"));
  EXPECT(!scores.contains("gpt-6.10-astra-high"));
  EXPECT(!scores.contains("claude-opus-5-6-xhigh"));
  EXPECT_EQ(scores.size(), std::size_t{10});
  EXPECT(orchestrator::rankingScoreFor(scores, "gpt-6-10-astra") == std::optional<double>(101.0));
  EXPECT(orchestrator::rankingScoreFor(scores, "gpt-6.10-astra") == std::optional<double>(101.0));
}

TEST("orchestrator: AA ranking requires supplied finite scores and caps retained rows deterministically") {
  const auto missing = rt::jsonParse(R"json([{"data":[
    {"slug":"gpt-6-3-astra","evaluations":{}},
    {"slug":"gpt-6-2-astra","evaluations":{"artificial_analysis_intelligence_index":null}},
    {"slug":"gpt-6-2-sol","evaluations":{"artificial_analysis_intelligence_index":""}},
    {"slug":"gpt-6-luna","evaluations":{"artificial_analysis_intelligence_index":"not-a-number"}},
    {"slug":"claude-fable-5-2","evaluations":{"artificial_analysis_intelligence_index":true}},
    {"slug":"claude-opus-5-5"}
  ]}])json");
  EXPECT(orchestrator::parseAaRanking(missing.as_array()).empty());
  const auto supplied = rt::jsonParse(R"json([{"data":[
    {"slug":"gpt-6-3-astra","evaluations":{"artificial_analysis_intelligence_index":0}},
    {"slug":"gpt-6-2-astra","evaluations":{"artificial_analysis_intelligence_index":"12.5"}},
    {"slug":"gemini-4-neon","evaluations":{"artificial_analysis_intelligence_index":99}},
    {"slug":"gpt-6-2-sol","evaluations":{"artificial_analysis_intelligence_index":"Infinity"}},
    {"slug":"gpt-6-luna","evaluations":{"artificial_analysis_intelligence_index":" -3 "}}
  ]}])json");
  const auto scores = orchestrator::parseAaRanking(supplied.as_array());
  EXPECT_EQ(scores.size(), std::size_t{3});
  EXPECT_EQ(scores.at("gpt-6.3-astra"), 0.0);
  EXPECT_EQ(scores.at("gpt-6.2-astra"), 12.5);
  EXPECT_EQ(scores.at("gpt-6-luna"), -3.0);
  EXPECT(!scores.contains("gemini-4-neon"));
  EXPECT(!scores.contains("gpt-6.2-sol"));

  json::array rows;
  for (int version = 1; version <= 90; ++version) {
    rows.push_back(json::object{
      {"slug", "gpt-6-" + std::to_string(version) + "-astra"},
      {"evaluations", json::object{{"artificial_analysis_intelligence_index", static_cast<double>(version)}}},
    });
  }
  const json::array pages{json::object{{"data", std::move(rows)}}};
  const auto bounded = orchestrator::parseAaRanking(pages);
  EXPECT_EQ(bounded.size(), orchestrator::MAX_RANKING_ROWS);
  EXPECT_EQ(orchestrator::MAX_RANKING_ROWS, std::size_t{64});
  EXPECT(bounded.contains("gpt-6.27-astra"));
  EXPECT(bounded.contains("gpt-6.90-astra"));
  EXPECT(!bounded.contains("gpt-6.26-astra"));
  EXPECT(!bounded.contains("gpt-6.1-astra"));
}

TEST("orchestrator: score order precedes unscored release and id order") {
  std::vector<orchestrator::CandidateDefinition> definitions{
    {"gpt-6.10-astra", "codex", 1'050'000, "max", {}, 100},
    {"claude-opus-5-6", "claude_code", 1'000'000, "max", {}, 300},
    {"gpt-7.5-terra", "codex", 1'050'000, "high", {}, 10},
    {"gpt-6-luna", "codex", 1'050'000, "high", {}, 500},
    {"claude-sonnet-4-6", "claude_code", 1'000'000, "high", {}, 400},
    {"gpt-6.9-sol", "codex", 1'050'000, "high", {}, 400},
  };
  std::vector<const orchestrator::CandidateDefinition*> candidates;
  for (const auto& definition : definitions) candidates.push_back(&definition);
  const std::map<std::string, double> ranking{{"gpt-7.5-terra", 99}, {"claude-opus-5-6", 95}, {"gpt-6.10-astra", 95}};
  EXPECT_EQ(orchestrator::candidateOrder(ranking, candidates),
            (std::vector<std::string>{"gpt-7.5-terra", "claude-opus-5-6", "gpt-6.10-astra", "gpt-6-luna",
                                      "claude-sonnet-4-6", "gpt-6.9-sol"}));
  EXPECT_EQ(orchestrator::candidateOrder({}, candidates),
            (std::vector<std::string>{"gpt-6-luna", "claude-sonnet-4-6", "gpt-6.9-sol", "claude-opus-5-6",
                                      "gpt-6.10-astra", "gpt-7.5-terra"}));
}

TEST("orchestrator: cold contract defaults to the 1M cap with normal Codex choices") {
  const auto contract = orchestrator::defaultCatalogContract();
  EXPECT_EQ(contract.context_window, 1'000'000);
  EXPECT_EQ(orchestrator::EFFECTIVE_CONTEXT_WINDOW_PERCENT, 95);
  EXPECT_EQ(contract.context_window * orchestrator::EFFECTIVE_CONTEXT_WINDOW_PERCENT / 100, 950'000);
  EXPECT_EQ(contract.reasoning_levels, (std::vector<std::string>{"low", "medium", "high", "xhigh", "max", "ultra"}));
  EXPECT_EQ(contract.default_reasoning_level, "medium");
  EXPECT(orchestrator::isAdvertisedEffort("medium"));
  EXPECT(orchestrator::isAdvertisedEffort("max"));
  EXPECT(orchestrator::isAdvertisedEffort("ultra"));
  EXPECT_EQ(orchestrator::normalizeEffort("ultra"), "max");
  EXPECT_EQ(orchestrator::RANKING_REFRESH_MIN_AGE_MS, 60 * 60'000.0);
  EXPECT_EQ(orchestrator::MAX_RANKING_ROWS, std::size_t{64});
}

TEST("orchestrator: sparse advertised reasoning levels never emit an unsupported effort") {
  const std::array<std::string_view, 2> low_high{"low", "high"};
  const std::array<std::string_view, 1> high_only{"high"};
  const orchestrator::CandidateDefinition sparse{"gpt-7.5-terra", "codex", 1'000'000, "high",
                                                 std::span<const std::string_view>(low_high)};
  EXPECT_EQ(orchestrator::effortForCandidate(sparse, "medium"), "low");
  EXPECT_EQ(orchestrator::effortForCandidate(sparse, "xhigh"), "high");
  EXPECT_EQ(orchestrator::effortForCandidate(sparse, "max"), "high");
  EXPECT_EQ(orchestrator::effortForCandidate(sparse, "ultra"), "high");
  EXPECT_EQ(orchestrator::effortForCandidate(sparse, "minimal"), "low");
  EXPECT_EQ(orchestrator::effortForCandidate(sparse, "none"), "low");
  const orchestrator::CandidateDefinition only_high{"gpt-7.5-terra", "codex", 1'000'000, "high",
                                                    std::span<const std::string_view>(high_only)};
  EXPECT_EQ(orchestrator::effortForCandidate(only_high, "low"), "high");
  EXPECT_EQ(orchestrator::effortForCandidate(only_high, "medium"), "high");
  const auto record = orchestrator::withCandidateEffort(json::object{{"reasoning", json::object{{"effort", "ultra"}, {"summary", "auto"}}}}, "high");
  EXPECT_EQ(rt::getString(*rt::getObject(record, "reasoning"), "effort"), std::optional<std::string_view>("high"));
  EXPECT_EQ(rt::getString(*rt::getObject(record, "reasoning"), "summary"), std::optional<std::string_view>("auto"));
}

TEST("orchestrator: provider codes outrank generic HTTP status classes") {
  using orchestrator::FailureClass;
  EXPECT(orchestrator::failureClassForStatus(429, "claude_code_quota_exhausted") == FailureClass::rate_limit);
  EXPECT(orchestrator::failureClassForStatus(429, "claude_code_cooling_down") == FailureClass::rate_limit);
  EXPECT(orchestrator::failureClassForStatus(404, "model_not_found") == FailureClass::upstream);
  EXPECT(orchestrator::failureClassForStatus(400, "claude_code_request_invalid") == FailureClass::translation);
  EXPECT(orchestrator::failureClassForStatus(422, "unsupported_input") == FailureClass::translation);
  EXPECT(orchestrator::failureClassForStatus(400, "context_length_exceeded") == FailureClass::context_window);
  EXPECT(orchestrator::failureClassForStatus(429, "context_length_exceeded") == FailureClass::rate_limit);
  EXPECT_EQ(orchestrator::cooldownDurationMs(FailureClass::context_window), 0.0);
  EXPECT(orchestrator::failureClassForStatus(400, "invalid_request_error") == FailureClass::request_rejected);
  EXPECT_EQ(orchestrator::failureClassName(FailureClass::model_not_found), std::string("model_not_found"));
  EXPECT_EQ(orchestrator::failureClassName(FailureClass::rate_limit), std::string("rate_limit"));
  const rt::Headers headers{{"retry-after", "3600"}};
  EXPECT_EQ(orchestrator::retryAfterMs(headers, 1'000.0), std::optional<double>(3'600'000.0));
  for (const auto level : {"none", "minimal", "low", "medium", "high", "xhigh", "max", "ultra"}) EXPECT(orchestrator::isSupportedEffort(level));
  EXPECT(!orchestrator::isSupportedEffort("banana"));
}

TEST("orchestrator: cooldowns skip without dispatch and auth clears on generation change") {
  const orchestrator::ModelCooldown rate{"gpt-7.5-terra", "rate_limit", 2000, std::nullopt};
  EXPECT(orchestrator::cooldownSuppressed(rate, 1000, std::nullopt));
  EXPECT(!orchestrator::cooldownSuppressed(rate, 2000, std::nullopt));
  const orchestrator::ModelCooldown auth{"claude-sonnet-4-6", "auth", 9000, std::string("generation-a")};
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
  EXPECT(orchestrator::attemptDisposition(400, "invalid_request_error", false) == D::retry);
  EXPECT(orchestrator::attemptDisposition(413, "opaque_error", false) == D::retry);
  EXPECT(orchestrator::attemptDisposition(422, "opaque_error", false) == D::retry);
  EXPECT(orchestrator::attemptDisposition(409, "", false) == D::client_error);
  EXPECT(orchestrator::attemptDisposition(400, "opaque_error", true) == D::committed_failure);
  EXPECT(orchestrator::attemptDisposition(500, "", true) == D::committed_failure);
  EXPECT(orchestrator::attemptDisposition(200, "", true) == D::delivered);
}

TEST("orchestrator: conversation pins are bounded, expire and switch") {
  orchestrator::resetPinsForTest();
  orchestrator::recordConversationPin("thread", "gpt-6.10-astra", 1000);
  EXPECT_EQ(orchestrator::conversationPin("thread", 1001), std::optional<std::string>("gpt-6.10-astra"));
  orchestrator::recordConversationPin("thread", "claude-sonnet-4-6", 1002);
  EXPECT_EQ(orchestrator::conversationPin("thread", 1003), std::optional<std::string>("claude-sonnet-4-6"));
  EXPECT(!orchestrator::conversationPin("thread", 1000 + static_cast<double>(orchestrator::PIN_TTL_MS) + 10));
  orchestrator::resetPinsForTest();
  for (std::size_t index = 0; index < orchestrator::MAX_PINS + 8; ++index)
    orchestrator::recordConversationPin("thread-" + std::to_string(index), "gpt-6.10-astra", 1000);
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

TEST("family latest: numeric versions sort within each public alias family") {
  using namespace uos::models;
  const std::vector<std::string> opus{"claude-opus-5-9", "claude-opus-5-10", "claude-opus-5-10-beta", "claude-opus-5-10-20251201"};
  EXPECT_EQ(family_latest::latestStable(family_latest::Family::claude_opus, opus), std::optional<std::string>("claude-opus-5-10"));
  const std::vector<std::string> astra{"gpt-6.2-astra", "gpt-6.9-astra", "gpt-6.10-astra", "gpt-6.10-astra-preview", "gpt-6.10-sol", "gpt-6.10-astra-pro"};
  EXPECT_EQ(family_latest::latestStable(family_latest::Family::gpt_astra, astra), std::optional<std::string>("gpt-6.10-astra"));
  const std::vector<std::string> sol{"gpt-6.2-sol", "gpt-6.10-sol", "gpt-6.10-astra"};
  EXPECT_EQ(family_latest::latestStable(family_latest::Family::gpt_sol, sol), std::optional<std::string>("gpt-6.10-sol"));
  EXPECT(!family_latest::latestStable(family_latest::Family::claude_fable, opus));
  EXPECT_EQ(family_latest::latestStable(family_latest::Family::claude_fable, std::vector<std::string>{"claude-fable-6-0", "claude-opus-9-0"}), std::optional<std::string>("claude-fable-6-0"));
  EXPECT(family_latest::isAlias(" ubiquity/opus-latest "));
  EXPECT(!family_latest::isAlias("ubiquity/luna-latest"));
  const auto alias = family_latest::aliasDefinition("ubiquity/astra-latest");
  ASSERT(alias);
  EXPECT_EQ(alias->provider, "codex");
}

TEST("family latest: only the alias identifier controls catalog visibility") {
  using namespace uos::models;
  using family_latest::isAliasCatalogVisible;
  using family_latest::isExactWhitelistApproved;
  using Whitelist = codex_models_whitelist::CodexModelsWhitelist;
  const Whitelist exactOnly{{"gpt-6.10-astra"}, 1000};
  const Whitelist aliasOnly{{"ubiquity/astra-latest"}, 1000};
  const Whitelist both{{"ubiquity/astra-latest", "gpt-6.10-astra"}, 1000};
  EXPECT(isExactWhitelistApproved(exactOnly, "gpt-6.10-astra"));
  EXPECT(!isAliasCatalogVisible(exactOnly, "ubiquity/astra-latest"));
  EXPECT(isAliasCatalogVisible(aliasOnly, "ubiquity/astra-latest"));
  EXPECT(isAliasCatalogVisible(both, "ubiquity/astra-latest"));
  EXPECT(!isAliasCatalogVisible(std::nullopt, "ubiquity/astra-latest"));
  EXPECT(!isAliasCatalogVisible(Whitelist{{}, 1000}, "ubiquity/astra-latest"));
  EXPECT(!isExactWhitelistApproved(std::nullopt, "gpt-6.10-astra"));
}

TEST("family latest: pins require an eligible visible family member without a concrete whitelist") {
  using namespace uos::models;
  const std::vector<std::string> astra{"gpt-6.9-astra", "gpt-6.10-astra", "gpt-6.11-astra"};
  EXPECT(family_latest::isEligiblePinnedModel("codex", family_latest::Family::gpt_astra, "gpt-6.10-astra", astra));
  EXPECT(!family_latest::isEligiblePinnedModel("codex", family_latest::Family::gpt_astra, "gpt-6.10-astra", {"gpt-6.11-astra"}));
  EXPECT(!family_latest::isEligiblePinnedModel("codex", family_latest::Family::gpt_sol, "gpt-6.10-astra", astra));
  EXPECT(!family_latest::isEligiblePinnedModel("codex", family_latest::Family::gpt_astra, "gpt-6.10-astra-preview", astra));
  EXPECT(family_latest::conversationPinKey("ubiquity/astra-latest", "same") != family_latest::conversationPinKey("ubiquity/sol-latest", "same"));
}

TEST("family latest: hidden Codex records are excluded from alias candidate ids") {
  using namespace uos::models;
  auto row = [](std::string_view slug, std::optional<std::string> visibility = std::nullopt, std::optional<bool> supported = std::nullopt) {
    json::object value{{"slug", std::string(slug)}};
    if (visibility) value["visibility"] = *visibility;
    if (supported) value["supported_in_api"] = *supported;
    return json::value(std::move(value));
  };
  const json::object snapshot{{"models", json::array{row("gpt-6.9-astra"), row("gpt-6.10-astra", " HIDE ", true), row("gpt-6.11-astra", "list", false)}}};
  EXPECT_EQ(family_latest::snapshotModelIds(snapshot), (std::vector<std::string>{"gpt-6.9-astra", "gpt-6.11-astra"}));
  EXPECT_EQ(family_latest::hiddenCodexModelIds(snapshot), (std::vector<std::string>{"gpt-6.10-astra"}));
  std::vector<std::string> ids{"gpt-6.9-astra", "gpt-6.10-astra", "gpt-6.11-astra"};
  family_latest::excludeModelIds(ids, family_latest::hiddenCodexModelIds(snapshot));
  EXPECT_EQ(ids, (std::vector<std::string>{"gpt-6.9-astra", "gpt-6.11-astra"}));
}
