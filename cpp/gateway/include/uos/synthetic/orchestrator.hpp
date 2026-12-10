#pragma once
#include "uos/codex/auth.hpp"
#include "uos/config.hpp"
#include "uos/openai_telemetry.hpp"
#include "uos/provider/gemini.hpp"
#include "uos/provider/selection.hpp"
#include "uos/rt/async.hpp"
#include "uos/rt/env.hpp"
#include "uos/rt/http.hpp"
#include "uos/rt/json.hpp"
#include "uos/rt/number.hpp"
#include "uos/rt/prelude.hpp"
#include "uos/rt/string.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <functional>
#include <iterator>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace uos::synthetic::orchestrator {
  inline constexpr std::string_view MODEL_ID = "ubiquity/orchestrator";
  inline constexpr std::string_view DISPLAY_NAME = "Ubiquity Orchestrator";
  inline constexpr std::string_view DESCRIPTION =
    "Most intelligent currently available subscription-backed frontier model, with availability-aware waterfall fallback.";
  inline constexpr double CREATED = 1'796'860'800;
  inline constexpr double EFFECTIVE_CONTEXT_WINDOW_PERCENT = 95;
  inline constexpr double RANKING_TTL_MS = 24 * 60 * 60'000;
  inline constexpr std::size_t MAX_COOLDOWNS = 64;
  inline constexpr std::size_t MAX_PINS = 4096;
  inline constexpr double PIN_TTL_MS = 7 * 24 * 60 * 60'000;
  inline constexpr std::string_view RANKING_API = "https://artificialanalysis.ai/api/v2/language/models/free";
  inline constexpr std::string_view RANKING_ENV = "UOS_GATEWAY_ARTIFICIAL_ANALYSIS_API_KEY";
  inline constexpr std::array<std::string_view, 3> REASONING_LEVELS{"low", "medium", "high"};
  inline constexpr std::string_view DEFAULT_REASONING_LEVEL = "medium";

  struct CandidateDefinition {
    std::string_view id;
    std::string_view provider;  // codex | claude_code | gemini
    double context_window;
    std::array<std::string_view, 3> reasoning_levels;
  };

  inline constexpr std::array<CandidateDefinition, 6> CANDIDATES{{
    {"claude-fable-5-2", "claude_code", 200'000, REASONING_LEVELS},
    {"gemini-4-neon", "gemini", 524'288, REASONING_LEVELS},
    {"gpt-6.2-astra", "codex", 400'000, REASONING_LEVELS},
    {"claude-opus-5-5", "claude_code", 200'000, REASONING_LEVELS},
    {"gpt-6.2-sol", "codex", 400'000, REASONING_LEVELS},
    {"gpt-6-luna", "codex", 400'000, REASONING_LEVELS},
  }};

  inline bool isOrchestratorModel(std::string_view model) { return rt::toLowerCase(rt::trim(model)) == MODEL_ID; }

  inline const CandidateDefinition* candidate(std::string_view id) {
    for (const auto& value : CANDIDATES) if (value.id == id) return &value;
    return nullptr;
  }

  inline std::optional<std::string> aliasGatewayId(std::string_view aaSlug) {
    static constexpr std::array<std::pair<std::string_view, std::string_view>, 6> ALIASES{{
      {"claude-fable-5-2", "claude-fable-5-2"},
      {"gpt-6-2-astra", "gpt-6.2-astra"},
      {"gemini-4-neon", "gemini-4-neon"},
      {"claude-opus-5-5", "claude-opus-5-5"},
      {"gpt-6-2-sol", "gpt-6.2-sol"},
      {"gpt-6-luna", "gpt-6-luna"},
    }};
    for (const auto& alias : ALIASES) if (alias.first == aaSlug) return std::string(alias.second);
    return std::nullopt;
  }

  inline std::string requestedEffort(const json::object& rawRecord) {
    if (const auto* reasoning = rt::getObject(rawRecord, "reasoning")) {
      if (auto effort = rt::getString(*reasoning, "effort"); effort && !rt::trim(*effort).empty()) return rt::trim(*effort);
    }
    if (auto legacy = rt::getString(rawRecord, "reasoning_effort"); legacy && !rt::trim(*legacy).empty()) return rt::trim(*legacy);
    return std::string(DEFAULT_REASONING_LEVEL);
  }

  inline std::string normalizeEffort(std::string_view effort) {
    const auto value = rt::toLowerCase(rt::trim(effort));
    if (value == "ultra") return "max";
    if (value == "minimal") return "low";
    return value;
  }

  inline bool isAdvertisedEffort(std::string_view effort) {
    return std::find(REASONING_LEVELS.begin(), REASONING_LEVELS.end(), effort) != REASONING_LEVELS.end();
  }

  inline std::map<std::string, double> parseAaRanking(const json::array& pages) {
    std::map<std::string, double> scores;
    for (const auto& page : pages) {
      const auto* rows = rt::getArray(page, "data");
      if (!rows) continue;
      for (const auto& row : *rows) {
        const auto slug = rt::getString(row, "slug");
        if (!slug) continue;
        const auto mapped = aliasGatewayId(rt::trim(*slug));
        if (!mapped) continue;
        const auto* evaluations = rt::getObject(row, "evaluations");
        if (!evaluations) continue;
        double score = 0;
        if (const auto number = rt::getNumber(*evaluations, "artificial_analysis_intelligence_index")) score = *number;
        else if (const auto text = rt::getString(*evaluations, "artificial_analysis_intelligence_index")) score = rt::stringToNumber(std::string(*text));
        if (!rt::Number::isFinite(score)) continue;
        auto found = scores.find(*mapped);
        if (found == scores.end() || score > found->second) scores[*mapped] = score;
      }
    }
    return scores;
  }

  inline std::vector<std::string> candidateOrder(const std::map<std::string, double>& ranking) {
    std::vector<std::pair<const CandidateDefinition*, double>> ranked;
    std::vector<const CandidateDefinition*> unranked;
    for (const auto& value : CANDIDATES) {
      const auto found = ranking.find(std::string(value.id));
      if (found == ranking.end()) unranked.push_back(&value);
      else ranked.emplace_back(&value, found->second);
    }
    std::stable_sort(ranked.begin(), ranked.end(), [](const auto& left, const auto& right) {
      if (left.second != right.second) return left.second > right.second;
      return std::distance(CANDIDATES.data(), left.first) < std::distance(CANDIDATES.data(), right.first);
    });
    std::vector<std::string> result;
    result.reserve(CANDIDATES.size());
    for (const auto& [value, score] : ranked) {
      (void)score;
      result.emplace_back(value->id);
    }
    for (const auto* value : unranked) result.emplace_back(value->id);
    return result;
  }

  enum class FailureClass { rate_limit, auth, model_not_found, upstream, translation, transport, stream, client };

  inline std::string failureClassName(FailureClass value) {
    switch (value) {
      case FailureClass::rate_limit: return "rate_limit";
      case FailureClass::auth: return "auth";
      case FailureClass::model_not_found: return "model_not_found";
      case FailureClass::upstream: return "upstream";
      case FailureClass::translation: return "translation";
      case FailureClass::transport: return "transport";
      case FailureClass::stream: return "stream";
      case FailureClass::client: return "client";
    }
    return "upstream";
  }

  inline FailureClass failureClassForStatus(double status, std::string_view errorCode) {
    if (status == 401 || status == 403) return FailureClass::auth;
    if (status == 404) return FailureClass::model_not_found;
    if (status == 402 || status == 429) return FailureClass::rate_limit;
    if (status == 408 || status >= 500) return FailureClass::upstream;
    if (status == 400 && errorCode == "claude_code_request_invalid") return FailureClass::translation;
    return FailureClass::client;
  }

  enum class AttemptDisposition { delivered, retry, client_error, committed_failure };

  inline AttemptDisposition attemptDisposition(double status, std::string_view errorCode, bool committed) {
    if (committed) return status >= 200 && status < 300 ? AttemptDisposition::delivered : AttemptDisposition::committed_failure;
    if (status >= 200 && status < 300) return AttemptDisposition::delivered;
    return failureClassForStatus(status, errorCode) == FailureClass::client ? AttemptDisposition::client_error : AttemptDisposition::retry;
  }

  struct ModelCooldown {
    std::string model;
    std::string failure_class;
    double until_ms = 0;
    std::optional<std::string> generation;
  };

  inline bool cooldownSuppressed(const ModelCooldown& cooldown, double now_ms, const std::optional<std::string>& generation) {
    if (cooldown.until_ms <= now_ms) return false;
    if (cooldown.failure_class != "auth") return true;
    if (!cooldown.generation || !generation) return true;
    return *cooldown.generation == *generation;
  }

  inline std::optional<double> retryAfterMs(const rt::Headers& headers, double now_ms) {
    (void)now_ms;
    const auto raw = headers.get("retry-after");
    if (!raw) return std::nullopt;
    const auto text = rt::trim(*raw);
    if (text.empty()) return std::nullopt;
    const double seconds = rt::stringToNumber(text);
    if (!rt::Number::isFinite(seconds) || seconds <= 0) return std::nullopt;
    return seconds * 1000.0;
  }

  inline double cooldownDurationMs(FailureClass failure_class) {
    if (failure_class == FailureClass::rate_limit) return 6 * 60 * 60'000;
    if (failure_class == FailureClass::model_not_found) return 24 * 60 * 60'000;
    if (failure_class == FailureClass::upstream || failure_class == FailureClass::transport || failure_class == FailureClass::stream) return 60'000;
    return 0;
  }

  namespace detail {
    struct Pin {
      std::string model;
      double expires_at_ms;
      double touched_at_ms;
    };
    inline std::unordered_map<std::string, Pin> pins;
    inline std::optional<std::string> nonEmpty(const std::optional<std::string_view>& value) {
      if (!value) return std::nullopt;
      auto text = rt::trim(*value);
      if (text.empty() || text.size() > 512) return std::nullopt;
      return text;
    }
  }

  inline std::string conversationKey(const rt::Request& req, const json::object& rawRecord) {
    if (auto key = detail::nonEmpty(rt::getString(rawRecord, "prompt_cache_key"))) return *key;
    if (const auto metadata = req.headers().get("x-codex-turn-metadata")) {
      try {
        const auto parsed = rt::jsonParse(*metadata);
        if (auto thread = detail::nonEmpty(rt::getString(parsed, "thread_id"))) return *thread;
        if (auto session = detail::nonEmpty(rt::getString(parsed, "session_id"))) return *session;
      } catch (...) {
      }
    }
    for (const std::string_view name : {"thread-id", "session-id", "conversation_id", "x-client-request-id"}) {
      if (const auto value = req.headers().get(std::string(name)); value && !rt::trim(*value).empty() && value->size() <= 512) return *value;
    }
    return {};
  }

  inline void recordConversationPin(std::string_view key, std::string_view model, double now_ms) {
    if (key.empty() || model.empty()) return;
    for (auto it = detail::pins.begin(); it != detail::pins.end();) {
      if (it->second.expires_at_ms <= now_ms) it = detail::pins.erase(it);
      else ++it;
    }
    if (detail::pins.size() >= MAX_PINS) {
      auto oldest = detail::pins.begin();
      for (auto it = detail::pins.begin(); it != detail::pins.end(); ++it) if (it->second.touched_at_ms < oldest->second.touched_at_ms) oldest = it;
      detail::pins.erase(oldest);
    }
    detail::pins.insert_or_assign(std::string(key), detail::Pin{std::string(model), now_ms + PIN_TTL_MS, now_ms});
  }

  inline std::optional<std::string> conversationPin(std::string_view key, double now_ms) {
    if (key.empty()) return std::nullopt;
    const auto found = detail::pins.find(std::string(key));
    if (found == detail::pins.end()) return std::nullopt;
    if (found->second.expires_at_ms <= now_ms) {
      detail::pins.erase(found);
      return std::nullopt;
    }
    found->second.touched_at_ms = now_ms;
    return found->second.model;
  }

  inline void resetPinsForTest() { detail::pins.clear(); }

  inline json::object withoutProviderState(json::object record) {
    rt::objectDelete(record, "previous_response_id");
    if (const auto* input = rt::getArray(record, "input")) {
      json::array kept;
      for (const auto& item : *input) {
        if (rt::getString(item, "type") == std::optional<std::string_view>("reasoning")) continue;
        kept.push_back(item);
      }
      rt::objectSet(record, "input", json::value(std::move(kept)));
    }
    return record;
  }

  struct CatalogContract {
    double context_window = 0;
    std::vector<std::string> reasoning_levels;
    std::string default_reasoning_level = std::string(DEFAULT_REASONING_LEVEL);
  };

  inline CatalogContract catalogContract() {
    CatalogContract result;
    result.context_window = CANDIDATES.front().context_window;
    for (const auto& value : CANDIDATES) result.context_window = std::min(result.context_window, value.context_window);
    if (!CANDIDATES.front().reasoning_levels.empty()) {
      for (const auto level : CANDIDATES.front().reasoning_levels) {
        const bool everywhere = std::all_of(CANDIDATES.begin() + 1, CANDIDATES.end(), [level](const CandidateDefinition& value) {
          return std::find(value.reasoning_levels.begin(), value.reasoning_levels.end(), level) != value.reasoning_levels.end();
        });
        if (everywhere) result.reasoning_levels.emplace_back(level);
      }
    }
    return result;
  }

  inline bool catalogConfigured() {
    if (codex::auth::cachedAuthPool && !codex::auth::cachedAuthPool->accounts.empty()) return true;
    if (!config::config.codexAuthJsonB64.empty()) return true;
    if (rt::env::get("CODEX_AUTH_JSON_B64") || rt::env::get("CLAUDE_CODE_OAUTH_TOKEN") || rt::env::get("CLAUDE_API_KEY")) return true;
    return provider::gemini::geminiSubscriptionConfigured();
  }

  inline bool catalogEnabled(const std::optional<provider::selection::ProviderSelection>& selection) {
    if (!catalogConfigured()) return false;
    if (!provider::selection::isProviderEnabled("ubiquity", selection)) return false;
    if (provider::selection::isProviderEnabled("codex", selection)) return true;
    if (provider::selection::isProviderEnabled("claude_code", selection)) {
      if (rt::env::get("CLAUDE_CODE_OAUTH_TOKEN") || rt::env::get("CLAUDE_API_KEY")) return true;
    }
    return provider::selection::isProviderEnabled("gemini", selection) && provider::gemini::geminiSubscriptionConfigured();
  }

  struct Ranking {
    double generated_at_ms = 0;
    std::map<std::string, double> scores;
  };

  rt::Task<Ranking> loadRanking();
  rt::Task<std::vector<ModelCooldown>> loadCooldowns();
  rt::Task<void> storeCooldown(const ModelCooldown& cooldown);
  rt::Task<std::optional<std::string>> providerGeneration(const CandidateDefinition& candidate);

  using OrchestratorDispatch = std::function<rt::Task<rt::Response>(rt::Request, const CandidateDefinition&, const std::string&,
                                                                     const json::object&, const openai_telemetry::UsageContext*)>;
  struct OrchestratorOptions {
    OrchestratorDispatch dispatch{};
  };

  rt::Task<rt::Response> handleOrchestratorResponses(rt::Request req, json::object rawRecord,
                                                     const openai_telemetry::UsageContext* usageContext = nullptr,
                                                     OrchestratorOptions options = {});
}
