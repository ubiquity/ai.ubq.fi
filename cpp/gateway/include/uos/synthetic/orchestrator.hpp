#pragma once
#include "uos/codex/auth.hpp"
#include "uos/config.hpp"
#include "uos/kv.hpp"
#include "uos/models/family_latest.hpp"
#include "uos/openai_telemetry.hpp"
#include "uos/provider/claude_code_credentials.hpp"
#include "uos/provider/selection.hpp"
#include "uos/rt/async.hpp"
#include "uos/rt/clock.hpp"
#include "uos/rt/date.hpp"
#include "uos/rt/env.hpp"
#include "uos/rt/http.hpp"
#include "uos/rt/json.hpp"
#include "uos/rt/kv_js.hpp"
#include "uos/rt/number.hpp"
#include "uos/rt/prelude.hpp"
#include "uos/synthetic/worker_policy.hpp"
#include "uos/rt/string.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <cstddef>
#include <functional>
#include <iterator>
#include <map>
#include <mutex>
#include <optional>
#include <span>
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
  inline constexpr double ADVERTISED_CONTEXT_WINDOW_CAP = 1'000'000;
  inline constexpr std::string_view CONTEXT_LENGTH_EXCEEDED = "context_length_exceeded";
  inline constexpr double RANKING_TTL_MS = 24 * 60 * 60'000;
  inline constexpr double RANKING_REFRESH_MIN_AGE_MS = 60 * 60'000;
  inline constexpr std::size_t MAX_RANKING_ROWS = 64;
  inline constexpr std::size_t MAX_COOLDOWNS = 64;
  inline constexpr std::size_t MAX_PINS = 4096;
  inline constexpr std::size_t MAX_COOLDOWN_CAS_ATTEMPTS = 4;
  inline constexpr double PIN_TTL_MS = 7 * 24 * 60 * 60'000;
  inline constexpr std::string_view RANKING_API = "https://artificialanalysis.ai/api/v2/language/models/free";
  inline constexpr std::string_view RANKING_ENV = "UOS_GATEWAY_ARTIFICIAL_ANALYSIS_API_KEY";
  // The synthetic model advertises the normal Codex choices. Each candidate
  // receives the closest level it advertises: Claude MAX (including XHIGH) and
  // GPT MAX (XHIGH and MAX are native).
  inline constexpr std::array<std::string_view, 6> REASONING_LEVELS{"low", "medium", "high", "xhigh", "max", "ultra"};
  inline constexpr std::array<std::string_view, 8> SUPPORTED_REASONING_LEVELS{"none", "minimal", "low", "medium", "high", "xhigh", "max", "ultra"};
  inline constexpr std::string_view DEFAULT_REASONING_LEVEL = "medium";

  struct CandidateDefinition {
    std::string_view id;
    std::string_view provider;  // codex | claude_code
    double context_window;  // Zero when the provider does not declare a limit.
    std::string_view max_reasoning_level;
    // Exact advertised tiers for a runtime-resolved candidate. Empty keeps the
    // historical low..max clamp for legacy callers.
    std::span<const std::string_view> reasoning_levels{};
    // Catalog release/created timestamp in epoch seconds when the provider
    // publishes one; zero otherwise. Orders unscored candidates.
    double released_at = 0;
  };

  inline bool isOrchestratorModel(std::string_view model) { return rt::toLowerCase(rt::trim(model)) == MODEL_ID; }

  inline std::optional<std::string> aliasGatewayId(std::string_view aaSlug) {
    return models::family_latest::gatewayModelIdFromAaSlug(aaSlug);
  }

  inline std::string requestedEffort(const json::object& rawRecord) {
    if (const auto* reasoning = rt::getObject(rawRecord, "reasoning")) {
      if (auto effort = rt::getString(*reasoning, "effort"); effort && !rt::trim(*effort).empty()) return rt::trim(*effort);
    }
    if (auto legacy = rt::getString(rawRecord, "reasoning_effort"); legacy && !rt::trim(*legacy).empty()) return rt::trim(*legacy);
    return std::string(DEFAULT_REASONING_LEVEL);
  }

  inline int reasoningLevelRank(std::string_view effort) {
    const auto found = std::find(SUPPORTED_REASONING_LEVELS.begin(), SUPPORTED_REASONING_LEVELS.end(), effort);
    return found == SUPPORTED_REASONING_LEVELS.end() ? -1 : static_cast<int>(found - SUPPORTED_REASONING_LEVELS.begin());
  }

  inline std::string normalizeEffort(std::string_view effort) {
    const auto value = rt::toLowerCase(rt::trim(effort));
    if (value == "ultra") return "max";
    if (value == "minimal" || value == "none") return "low";
    return value;
  }

  /** Closest advertised effort to the normal Codex default, preferring the lower tier on ties. */
  inline std::string defaultReasoningLevelFor(const std::vector<std::string>& levels) {
    const int target = reasoningLevelRank(DEFAULT_REASONING_LEVEL);
    int best_distance = -1;
    int best_rank = -1;
    std::string best;
    for (const auto& level : levels) {
      const int rank = reasoningLevelRank(level);
      if (rank < 0) continue;
      const int distance = rank > target ? rank - target : target - rank;
      if (best_rank < 0 || distance < best_distance || (distance == best_distance && rank < best_rank)) {
        best = level;
        best_rank = rank;
        best_distance = distance;
      }
    }
    return best.empty() ? std::string(DEFAULT_REASONING_LEVEL) : best;
  }

  inline bool isSupportedEffort(std::string_view effort) {
    return reasoningLevelRank(rt::toLowerCase(rt::trim(effort))) >= 0;
  }

  inline bool isAdvertisedEffort(std::string_view effort) {
    return std::find(REASONING_LEVELS.begin(), REASONING_LEVELS.end(), effort) != REASONING_LEVELS.end();
  }

  /** Clamp a normal Codex effort to the closest level this candidate advertises. */
  inline std::string effortForCandidate(const CandidateDefinition& candidate, std::string_view requested) {
    const auto normalized = normalizeEffort(requested);
    const int requested_rank = reasoningLevelRank(normalized);
    if (!candidate.reasoning_levels.empty()) {
      std::string best;
      int best_rank = -1;
      int best_distance = 0;
      for (const auto level : candidate.reasoning_levels) {
        const std::string candidate_level = rt::toLowerCase(rt::trim(level));
        const int rank = reasoningLevelRank(candidate_level);
        if (rank < 0) continue;
        const int distance = requested_rank < 0 ? rank : (rank > requested_rank ? rank - requested_rank : requested_rank - rank);
        if (best_rank < 0 || distance < best_distance || (distance == best_distance && rank < best_rank)) {
          best = candidate_level;
          best_rank = rank;
          best_distance = distance;
        }
      }
      if (best_rank >= 0) return best;
    }
    const int lowest_rank = reasoningLevelRank("low");
    const int highest_rank = reasoningLevelRank(candidate.max_reasoning_level);
    if (requested_rank < lowest_rank) return "low";
    if (requested_rank > highest_rank) return std::string(candidate.max_reasoning_level);
    return normalized;
  }

  /** Apply the per-candidate effort to both Responses and legacy Chat fields. */
  inline json::object withCandidateEffort(json::object record, std::string_view effort) {
    const std::string value(effort);
    bool applied = false;
    if (auto* reasoning = rt::getObject(record, "reasoning")) {
      (*reasoning)["effort"] = value;
      applied = true;
    }
    if (rt::hasOwn(record, "reasoning_effort")) {
      record["reasoning_effort"] = value;
      applied = true;
    }
    if (!applied) record["reasoning"] = json::object{{"effort", value}};
    return record;
  }

  // Only a supplied, finite numeric intelligence index counts as a ranking
  // score. A missing, null, empty or invalid value stays unranked instead of
  // becoming a synthetic zero that would sort ahead of unranked candidates.
  inline std::optional<double> suppliedRankingScore(const json::value& row) {
    const auto* evaluations = rt::getObject(row, "evaluations");
    if (!evaluations) return std::nullopt;
    if (const auto score = rt::getNumber(*evaluations, "artificial_analysis_intelligence_index")) {
      if (!rt::Number::isFinite(*score)) return std::nullopt;
      return score;
    }
    const auto text = rt::getString(*evaluations, "artificial_analysis_intelligence_index");
    if (!text) return std::nullopt;
    const std::string trimmed = rt::trim(*text);
    if (trimmed.empty()) return std::nullopt;
    const double score = rt::stringToNumber(trimmed);
    if (!rt::Number::isFinite(score)) return std::nullopt;
    return score;
  }

  // Keep at most MAX_RANKING_ROWS entries. The retained set is the highest
  // scores, tie-broken by key, so pagination and KV writes stay bounded and
  // deterministic while a dropped lower score still sorts after every
  // retained score.
  inline void insertBoundedRankingScore(std::map<std::string, double>& scores, std::string key, double score) {
    const auto existing = scores.find(key);
    if (existing != scores.end()) {
      if (score > existing->second) existing->second = score;
      return;
    }
    if (scores.size() < MAX_RANKING_ROWS) {
      scores.emplace(std::move(key), score);
      return;
    }
    auto weakest = scores.begin();
    for (auto it = std::next(scores.begin()); it != scores.end(); ++it) {
      if (it->second < weakest->second || (it->second == weakest->second && it->first > weakest->first)) weakest = it;
    }
    if (score > weakest->second || (score == weakest->second && key < weakest->first)) {
      scores.erase(weakest);
      scores.emplace(std::move(key), score);
    }
  }

  inline std::map<std::string, double> parseAaRanking(const json::array& pages) {
    std::map<std::string, double> slugScores;
    for (const auto& page : pages) {
      const auto* rows = rt::getArray(page, "data");
      if (!rows) continue;
      for (const auto& row : *rows) {
        const auto slug = rt::getString(row, "slug");
        if (!slug) continue;
        const std::string trimmed = rt::trim(*slug);
        if (!aliasGatewayId(trimmed)) continue;
        const auto score = suppliedRankingScore(row);
        if (!score) continue;
        insertBoundedRankingScore(slugScores, trimmed, *score);
      }
    }
    std::map<std::string, double> scores;
    for (const auto& [slug, score] : slugScores) {
      const auto mapped = aliasGatewayId(slug);
      if (!mapped) continue;
      auto found = scores.find(*mapped);
      if (found == scores.end() || score > found->second) scores[*mapped] = score;
    }
    return scores;
  }

  // Resolve a concrete candidate id to its exact score. Exact matches win;
  // otherwise compare canonical family ids so dotted and dashed gateway ids
  // for the same version share a score without crossing versions or families.
  inline std::optional<double> rankingScoreFor(const std::map<std::string, double>& ranking, std::string_view modelId) {
    if (const auto exact = ranking.find(std::string(modelId)); exact != ranking.end()) return exact->second;
    const auto canonical = models::family_latest::canonicalGatewayModelId(modelId, true);
    if (!canonical) return std::nullopt;
    std::optional<double> best;
    for (const auto& [key, score] : ranking) {
      const auto candidate_key = models::family_latest::canonicalGatewayModelId(key, true);
      if (!candidate_key || *candidate_key != *canonical) continue;
      if (!best || score > *best) best = score;
    }
    return best;
  }

  // Deterministic pool order without a named candidate list: scored candidates
  // by Artificial Analysis intelligence index descending, then unscored
  // candidates by newest catalog release/created timestamp descending and id.
  inline std::vector<std::string> candidateOrder(const std::map<std::string, double>& ranking,
                                                 const std::vector<const CandidateDefinition*>& candidates) {
    std::vector<const CandidateDefinition*> ordered;
    ordered.reserve(candidates.size());
    for (const auto* value : candidates) if (value) ordered.push_back(value);
    const auto timestamp_then_id = [](const CandidateDefinition* left, const CandidateDefinition* right) {
      if (left->released_at != right->released_at) return left->released_at > right->released_at;
      return left->id < right->id;
    };
    std::stable_sort(ordered.begin(), ordered.end(), [&](const CandidateDefinition* left, const CandidateDefinition* right) {
      const auto left_score = rankingScoreFor(ranking, left->id);
      const auto right_score = rankingScoreFor(ranking, right->id);
      if (left_score && right_score) {
        if (*left_score != *right_score) return *left_score > *right_score;
        return timestamp_then_id(left, right);
      }
      if (left_score.has_value() != right_score.has_value()) return left_score.has_value();
      return timestamp_then_id(left, right);
    });
    std::vector<std::string> result;
    result.reserve(ordered.size());
    for (const auto* value : ordered) result.emplace_back(value->id);
    return result;
  }

  enum class FailureClass { rate_limit, auth, model_not_found, upstream, context_window, translation, request_rejected, transport, stream, client };

  inline std::string failureClassName(FailureClass value) {
    switch (value) {
      case FailureClass::rate_limit: return "rate_limit";
      case FailureClass::auth: return "auth";
      case FailureClass::model_not_found: return "model_not_found";
      case FailureClass::upstream: return "upstream";
      case FailureClass::context_window: return "context_window";
      case FailureClass::translation: return "translation";
      case FailureClass::request_rejected: return "request_rejected";
      case FailureClass::transport: return "transport";
      case FailureClass::stream: return "stream";
      case FailureClass::client: return "client";
    }
    return "upstream";
  }

  inline bool isTranslationErrorCode(std::string_view errorCode) {
    return errorCode == "claude_code_request_invalid" || errorCode == "unsupported_input" ||
           errorCode == "unsupported_content" || errorCode == "unsupported_value" ||
           errorCode == "unsupported_parameter" || errorCode == "unsupported_model_capability" ||
           errorCode == "unsupported_reasoning_effort";
  }

  inline std::optional<std::string_view> requestFailureCode(const json::object& error) {
    const auto code = rt::getString(error, "code").value_or("");
    if (code == CONTEXT_LENGTH_EXCEEDED || isTranslationErrorCode(code)) return code;
    const auto type = rt::getString(error, "type").value_or("");
    if (type == CONTEXT_LENGTH_EXCEEDED || isTranslationErrorCode(type)) return type;
    // Messages can carry only a generic invalid_request_error and a message.
    // Keep arbitrary validation failures and availability errors distinct.
    if (code != "invalid_request_error" && code != "upstream_error" && !code.empty() && type != "invalid_request_error")
      return std::nullopt;
    const auto message = rt::toLowerCase(rt::getString(error, "message").value_or(""));
    if (message.starts_with("prompt is too long") || message.starts_with("input is too long") ||
        message.starts_with("maximum context length") || message.starts_with("this model's maximum context length") ||
        rt::includes(message, "exceeds the context window") ||
        rt::includes(message, "exceeds the maximum context length") || rt::includes(message, "exceeds the context limit"))
      return CONTEXT_LENGTH_EXCEEDED;
    if (message.starts_with("unsupported input") || message.starts_with("unsupported content") ||
        rt::includes(message, "not support image") || rt::includes(message, "not support this input") ||
        rt::includes(message, "not supported by this model"))
      return "unsupported_input";
    return std::nullopt;
  }

  inline bool isRequestRejectionStatus(double status) {
    return status == 400 || status == 413 || status == 422;
  }

  inline std::optional<double> streamRequestRejectionStatus(const json::object& error, const json::object& event) {
    for (const auto* record : {&error, &event}) {
      for (const auto* field : {"status", "status_code"}) {
        if (const auto status = rt::getNumber(*record, field))
          return isRequestRejectionStatus(*status) ? status : std::nullopt;
      }
    }
    if (requestFailureCode(error) || rt::getString(error, "code") == "invalid_request_error" ||
        rt::getString(error, "type") == "invalid_request_error") return 400;
    return std::nullopt;
  }

  inline FailureClass failureClassForStatus(double status, std::string_view errorCode) {
    // The provider error code is authoritative when a provider maps a sign-in
    // or quota failure onto an HTTP status that would otherwise look generic.
    if (errorCode == "claude_code_quota_exhausted" || errorCode == "claude_code_cooling_down" ||
        errorCode == "codex_quota_blocked" ||
        errorCode == "codex_capacity_unavailable") return FailureClass::rate_limit;
    if (status == 401 || status == 403) return FailureClass::auth;
    // A dispatch-time 404 is provider-scoped and not authoritative: the same
    // model id can be rejected by a fallback transport that does not serve it.
    // Only catalog prevalidation, which proves the provider catalog definitively
    // lacks the id, may store model_not_found.
    if (status == 404) return FailureClass::upstream;
    if (status == 402 || status == 429) return FailureClass::rate_limit;
    if (status == 408 || status >= 500) return FailureClass::upstream;
    if (isRequestRejectionStatus(status)) {
      if (errorCode == CONTEXT_LENGTH_EXCEEDED) return FailureClass::context_window;
      if (isTranslationErrorCode(errorCode)) return FailureClass::translation;
      return FailureClass::request_rejected;
    }
    return FailureClass::client;
  }

  inline bool isRequestFailure(FailureClass failure) {
    return failure == FailureClass::context_window || failure == FailureClass::translation || failure == FailureClass::request_rejected;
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
    const auto raw = headers.get("retry-after");
    if (!raw) return std::nullopt;
    const auto text = rt::trim(*raw);
    if (text.empty()) return std::nullopt;
    const bool digits = std::all_of(text.begin(), text.end(), [](char value) { return value >= '0' && value <= '9'; });
    if (digits) {
      const double seconds = rt::stringToNumber(text);
      if (rt::Number::isFinite(seconds) && seconds > 0) return seconds * 1000.0;
      return std::nullopt;
    }
    // HTTP-date form used by subscription providers. Date::parse returns NaN
    // for a non-date, and a past deadline is not a useful cooldown.
    const double deadline = rt::Date::parse(text);
    if (!rt::Number::isFinite(deadline) || deadline <= now_ms) return std::nullopt;
    return deadline - now_ms;
  }

  inline double cooldownDurationMs(FailureClass failure_class) {
    if (failure_class == FailureClass::rate_limit) return 6 * 60 * 60'000;
    if (failure_class == FailureClass::model_not_found) return 24 * 60 * 60'000;
    if (failure_class == FailureClass::upstream || failure_class == FailureClass::transport || failure_class == FailureClass::stream) return 60'000;
    return 0;
  }

  namespace detail {
    inline constexpr std::size_t PIN_SHARD_COUNT = 64;
    inline constexpr std::size_t PINS_PER_SHARD = MAX_PINS / PIN_SHARD_COUNT;
    inline constexpr std::size_t PIN_KEY_MAX_LENGTH = 1024;
    inline constexpr std::size_t PIN_MODEL_MAX_LENGTH = 256;
    inline constexpr std::size_t PIN_MAX_CAS_ATTEMPTS = 16;
    inline constexpr double PIN_REFRESH_INTERVAL_MS = 60 * 60'000;
    inline double pinKvBudgetMs = 100;

    struct Pin {
      std::string model;
      double expires_at_ms;
      double touched_at_ms;
      std::uint64_t local_sequence = 0;
      double durable_at_ms = 0;
    };
    inline std::unordered_map<std::string, Pin> pins;
    inline std::mutex pinsMutex;
    inline std::uint64_t pinSequence = 0;

    inline std::optional<std::string> nonEmpty(const std::optional<std::string_view>& value) {
      if (!value) return std::nullopt;
      auto text = rt::trim(*value);
      if (text.empty() || text.size() > 512) return std::nullopt;
      return text;
    }

    inline std::size_t pinShard(std::string_view key) {
      std::uint64_t hash = 14695981039346656037ull;
      for (const char byte : key) {
        hash ^= static_cast<unsigned char>(byte);
        hash *= 1099511628211ull;
      }
      return static_cast<std::size_t>(hash % static_cast<std::uint64_t>(PIN_SHARD_COUNT));
    }

    inline rt::KvKey pinShardPrefix(std::size_t shard) {
      return rt::KvKey{"uos_ai", "orchestrator_pins", "v1", "pins", static_cast<double>(shard)};
    }

    inline rt::KvKey pinRowKey(std::size_t shard, std::string_view key) {
      return rt::KvKey{pinShardPrefix(shard), std::string(key)};
    }

    inline rt::KvKey pinRevisionKey(std::size_t shard) {
      return rt::KvKey{"uos_ai", "orchestrator_pins", "v1", "shard_revision", static_cast<double>(shard)};
    }

    inline std::optional<Pin> decodePersistedPin(const rt::KvValue& value) {
      if (!value.isObject()) return std::nullopt;
      const auto& model = value["model"];
      const auto& expires = value["expires_at_ms"];
      const auto& touched = value["touched_at_ms"];
      if (!model.isString() || model.asString().empty() || model.asString().size() > PIN_MODEL_MAX_LENGTH) return std::nullopt;
      if (!expires.isNumber() || !touched.isNumber()) return std::nullopt;
      const double expires_at_ms = expires.asNumber();
      const double touched_at_ms = touched.asNumber();
      if (!rt::Number::isFinite(expires_at_ms) || !rt::Number::isFinite(touched_at_ms)) return std::nullopt;
      return Pin{model.asString(), expires_at_ms, touched_at_ms};
    }

    inline rt::KvValue encodePersistedPin(const Pin& pin) {
      return rt::KvValue(json::object{{"model", pin.model}, {"expires_at_ms", pin.expires_at_ms}, {"touched_at_ms", pin.touched_at_ms}});
    }

    inline void prunePinsLocked(double now_ms) {
      for (auto it = pins.begin(); it != pins.end();) {
        if (it->second.expires_at_ms <= now_ms) it = pins.erase(it);
        else ++it;
      }
    }

    inline std::uint64_t rememberPinLocked(std::string_view key, Pin pin, double now_ms) {
      prunePinsLocked(now_ms);
      pin.local_sequence = ++pinSequence;
      const auto sequence = pin.local_sequence;
      std::string owned(key);
      auto found = pins.find(owned);
      if (found != pins.end()) {
        if (found->second.model == pin.model) pin.durable_at_ms = found->second.durable_at_ms;
        pins.erase(found);
      }
      if (pins.size() >= MAX_PINS) {
        auto oldest = pins.begin();
        for (auto it = pins.begin(); it != pins.end(); ++it)
          if (it->second.touched_at_ms < oldest->second.touched_at_ms) oldest = it;
        if (oldest != pins.end()) pins.erase(oldest);
      }
      pins.insert_or_assign(std::move(owned), std::move(pin));
      return sequence;
    }

    inline std::uint64_t rememberConversationPin(std::string_view key, Pin pin, double now_ms) {
      if (key.empty() || key.size() > PIN_KEY_MAX_LENGTH || pin.model.empty() || pin.model.size() > PIN_MODEL_MAX_LENGTH) return 0;
      const std::lock_guard<std::mutex> lock(pinsMutex);
      return rememberPinLocked(key, std::move(pin), now_ms);
    }

    inline std::optional<std::string> restoreConversationPin(std::string_view key, const Pin& persisted, double now_ms) {
      if (key.empty() || key.size() > PIN_KEY_MAX_LENGTH || persisted.model.empty() || persisted.model.size() > PIN_MODEL_MAX_LENGTH) return std::nullopt;
      const std::lock_guard<std::mutex> lock(pinsMutex);
      prunePinsLocked(now_ms);
      const std::string owned(key);
      if (const auto found = pins.find(owned); found != pins.end()) return found->second.model;
      if (pins.size() >= MAX_PINS) {
        auto oldest = pins.begin();
        for (auto it = pins.begin(); it != pins.end(); ++it)
          if (it->second.touched_at_ms < oldest->second.touched_at_ms) oldest = it;
        if (oldest != pins.end()) pins.erase(oldest);
      }
      Pin restored = persisted;
      restored.touched_at_ms = now_ms;
      restored.local_sequence = 0;
      restored.durable_at_ms = persisted.touched_at_ms;
      const auto model = restored.model;
      pins.insert_or_assign(owned, std::move(restored));
      return model;
    }

    inline bool pinWasSuperseded(std::string_view key, std::uint64_t sequence) {
      const std::lock_guard<std::mutex> lock(pinsMutex);
      const auto found = pins.find(std::string(key));
      return found != pins.end() && found->second.local_sequence > sequence;
    }

    inline bool pinOperationCancelled(std::string_view key, std::uint64_t sequence, const std::shared_ptr<std::atomic<bool>>& expired) {
      return expired->load(std::memory_order_relaxed) || pinWasSuperseded(key, sequence);
    }

    inline void markPinDurable(std::string_view key, std::uint64_t sequence, double durable_at_ms) {
      const std::lock_guard<std::mutex> lock(pinsMutex);
      const auto found = pins.find(std::string(key));
      if (found != pins.end() && found->second.local_sequence == sequence) found->second.durable_at_ms = durable_at_ms;
    }

    inline bool pinDurableRecent(std::string_view key, double now_ms) {
      const std::lock_guard<std::mutex> lock(pinsMutex);
      const auto found = pins.find(std::string(key));
      return found != pins.end() && found->second.durable_at_ms > 0 &&
             found->second.durable_at_ms + PIN_REFRESH_INTERVAL_MS > now_ms;
    }

    template <class T>
    rt::Task<std::optional<T>> withinPinBudget(std::shared_ptr<std::atomic<bool>> expired, rt::Task<T> task) {
      auto timeout = rt::withResolvers<T>();
      rt::Timeout timer;
      try {
        timer = rt::setTimeout([expired, reject = timeout.reject] {
          expired->store(true, std::memory_order_relaxed);
          reject(rt::makeReason(rt::JsError("Orchestrator pin KV budget expired")));
        }, pinKvBudgetMs);
      } catch (...) {
        expired->store(true, std::memory_order_relaxed);
        co_return std::nullopt;
      }
      std::vector<rt::Promise<T>> racers;
      racers.emplace_back(std::move(task));
      racers.push_back(timeout.promise);
      auto pending = rt::race(std::move(racers)).finally_([timer, reject = timeout.reject] {
        rt::clearTimeout(timer);
        reject();
      });
      try {
        co_return co_await pending.wait();
      } catch (...) {
        co_return std::nullopt;
      }
    }

    inline rt::Task<bool> addPersistedPin(std::shared_ptr<rt::Kv> database, std::size_t shard, rt::KvKey rowKey,
                                          const rt::KvEntryMaybe<>& entry, const Pin& pin, std::string key,
                                          std::uint64_t sequence, std::shared_ptr<std::atomic<bool>> expired) {
      if (pinOperationCancelled(key, sequence, expired)) co_return false;
      const rt::KvGetOptions readOptions{.consistency = rt::KvConsistencyLevel::strong};
      auto revisionRead = database->get(pinRevisionKey(shard), readOptions);
      const auto revision = co_await std::move(revisionRead);
      if (pinOperationCancelled(key, sequence, expired)) co_return false;
      rt::KvListOptions listOptions;
      listOptions.limit = static_cast<double>(PINS_PER_SHARD + 1);
      listOptions.consistency = rt::KvConsistencyLevel::strong;
      auto listing = database->list(rt::KvListSelector{.prefix = pinShardPrefix(shard)}, listOptions);
      const auto rows = co_await rt::kvListToArray(*listing);
      if (pinOperationCancelled(key, sequence, expired)) co_return false;
      auto operation = database->atomic();
      operation->check(revision).check(entry).set(pinRevisionKey(shard), rt::KvValue(true));
      if (rows.size() >= PINS_PER_SHARD) {
        const rt::KvEntry<>* oldest = nullptr;
        double oldestAt = 0;
        for (const auto& candidate : rows) {
          const auto decoded = decodePersistedPin(candidate.value);
          const double at = decoded ? decoded->touched_at_ms : 0;
          if (!oldest || at < oldestAt) { oldest = &candidate; oldestAt = at; }
        }
        if (oldest) operation->check(*oldest).delete_(oldest->key);
      }
      operation->set(rowKey, encodePersistedPin(pin), rt::KvSetOptions{.expireIn = PIN_TTL_MS});
      const auto saved = co_await operation->commit();
      co_return saved.ok;
    }

    inline rt::Task<bool> persistConversationPinKv(std::string key, Pin pin, std::uint64_t sequence,
                                                   std::shared_ptr<std::atomic<bool>> expired) {
      try {
        if (pinOperationCancelled(key, sequence, expired)) co_return false;
        auto opening = kv::getKv();
        std::shared_ptr<rt::Kv> database = co_await opening.wait();
        if (!database || pinOperationCancelled(key, sequence, expired)) co_return false;
        const auto shard = pinShard(key);
        const auto rowKey = pinRowKey(shard, key);
        const rt::KvGetOptions readOptions{.consistency = rt::KvConsistencyLevel::strong};
        for (std::size_t attempt = 0; attempt < PIN_MAX_CAS_ATTEMPTS; ++attempt) {
          if (pinOperationCancelled(key, sequence, expired)) co_return false;
          auto reading = database->get(rowKey, readOptions);
          const auto entry = co_await std::move(reading);
          if (pinOperationCancelled(key, sequence, expired)) co_return false;
          if (!entry.versionstamp) {
            if (co_await addPersistedPin(database, shard, rowKey, entry, pin, key, sequence, expired)) {
              markPinDurable(key, sequence, pin.touched_at_ms);
              co_return true;
            }
            continue;
          }
          const auto existing = decodePersistedPin(entry.value);
          if (existing) {
            if (existing->model == pin.model && existing->touched_at_ms + PIN_REFRESH_INTERVAL_MS > pin.touched_at_ms) {
              markPinDurable(key, sequence, existing->touched_at_ms);
              co_return true;
            }
            if (existing->touched_at_ms > pin.touched_at_ms) co_return false;
          }
          auto operation = database->atomic();
          operation->check(entry).set(rowKey, encodePersistedPin(pin), rt::KvSetOptions{.expireIn = PIN_TTL_MS});
          const auto saved = co_await operation->commit();
          if (saved.ok) {
            markPinDurable(key, sequence, pin.touched_at_ms);
            co_return true;
          }
        }
        co_return false;
      } catch (...) {
        // Pins are affinity hints; a KV failure must not fail or delay inference.
        co_return false;
      }
    }

    inline rt::Task<std::optional<Pin>> readPersistedPin(std::string key, double now_ms) {
      try {
        auto opening = kv::getKv();
        std::shared_ptr<rt::Kv> database = co_await opening.wait();
        if (!database) co_return std::nullopt;
        const auto shard = pinShard(key);
        const rt::KvGetOptions readOptions{.consistency = rt::KvConsistencyLevel::strong};
        auto reading = database->get(pinRowKey(shard, key), readOptions);
        const auto entry = co_await std::move(reading);
        const auto decoded = decodePersistedPin(entry.value);
        if (!decoded || decoded->expires_at_ms <= now_ms) co_return std::nullopt;
        co_return *decoded;
      } catch (...) {
        co_return std::nullopt;
      }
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

  inline std::optional<std::string> conversationPin(std::string_view key, double now_ms);

  /** Process-local first-level pin cache update. Use persistConversationPin for durable affinity. */
  inline void recordConversationPin(std::string_view key, std::string_view model, double now_ms) {
    detail::rememberConversationPin(key, detail::Pin{std::string(model), now_ms + PIN_TTL_MS, now_ms}, now_ms);
  }

  inline rt::Task<void> persistConversationPinOwned(std::string key, std::string model, double now_ms) {
    if (key.empty() || key.size() > detail::PIN_KEY_MAX_LENGTH || model.empty() || model.size() > detail::PIN_MODEL_MAX_LENGTH) co_return;
    detail::Pin pin{std::string(model), now_ms + PIN_TTL_MS, now_ms};
    const auto sequence = detail::rememberConversationPin(key, pin, now_ms);
    if (!sequence || detail::pinDurableRecent(key, now_ms)) co_return;
    try {
      // Stay inside the request task: handoff drain does not await detached KV work,
      // and the bounded await prevents slow storage from stalling the response.
      auto expired = std::make_shared<std::atomic<bool>>(false);
      auto work = detail::persistConversationPinKv(std::move(key), std::move(pin), sequence, expired);
      (void)co_await detail::withinPinBudget(std::move(expired), std::move(work));
    } catch (...) {
      // Pins are affinity hints; a KV failure must not fail or delay inference.
    }
  }

  inline rt::Task<std::optional<std::string>> resolveConversationPinOwned(std::string key, double now_ms) {
    if (key.empty() || key.size() > detail::PIN_KEY_MAX_LENGTH) co_return std::nullopt;
    if (const auto cached = conversationPin(key, now_ms)) co_return cached;
    auto expired = std::make_shared<std::atomic<bool>>(false);
    auto work = detail::readPersistedPin(key, now_ms);
    auto outcome = co_await detail::withinPinBudget(std::move(expired), std::move(work));
    if (!outcome || !*outcome) co_return std::nullopt;
    co_return detail::restoreConversationPin(key, **outcome, now_ms);
  }

  inline rt::Task<void> persistConversationPin(std::string_view key, std::string_view model, double now_ms) {
    return persistConversationPinOwned(std::string(key), std::string(model), now_ms);
  }

  inline rt::Task<std::optional<std::string>> resolveConversationPin(std::string_view key, double now_ms) {
    return resolveConversationPinOwned(std::string(key), now_ms);
  }

  inline std::optional<std::string> conversationPin(std::string_view key, double now_ms) {
    if (key.empty()) return std::nullopt;
    const std::lock_guard<std::mutex> lock(detail::pinsMutex);
    const auto found = detail::pins.find(std::string(key));
    if (found == detail::pins.end()) return std::nullopt;
    if (found->second.expires_at_ms <= now_ms) {
      detail::pins.erase(found);
      return std::nullopt;
    }
    found->second.touched_at_ms = now_ms;
    return found->second.model;
  }

  inline void resetPinsForTest() {
    const std::lock_guard<std::mutex> lock(detail::pinsMutex);
    detail::pins.clear();
    detail::pinSequence = 0;
  }

  inline void setPinKvBudgetMsForTest(std::optional<double> budget_ms) {
    detail::pinKvBudgetMs = budget_ms.value_or(100);
  }

  inline std::size_t pinCountForTest() {
    const std::lock_guard<std::mutex> lock(detail::pinsMutex);
    return detail::pins.size();
  }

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
    double context_window = ADVERTISED_CONTEXT_WINDOW_CAP;
    std::vector<std::string> reasoning_levels{};
    std::string default_reasoning_level = std::string(DEFAULT_REASONING_LEVEL);
    friend bool operator==(const CatalogContract&, const CatalogContract&) = default;
  };

  inline std::optional<CatalogContract>& catalogContractMemoStorage() {
    static std::optional<CatalogContract> value;
    return value;
  }

  inline std::optional<CatalogContract> resolvedCatalogContract() { return catalogContractMemoStorage(); }
  inline void rememberCatalogContract(const CatalogContract& contract) { catalogContractMemoStorage() = contract; }
  inline void resetCatalogContractForTest() { catalogContractMemoStorage().reset(); }

  inline std::optional<CatalogContract> parseCatalogContract(const json::value& raw) {
    if (!raw.is_object()) return std::nullopt;
    const auto window = rt::getNumber(raw, "context_window");
    if (!window || !rt::Number::isSafeInteger(*window) || *window <= 0) return std::nullopt;
    std::vector<std::string> levels;
    if (const auto* rawLevels = rt::getArray(raw, "reasoning_levels")) {
      for (const auto& row : *rawLevels) {
        const auto level = rt::getString(row);
        if (!level) continue;
        const std::string normalized = rt::toLowerCase(rt::trim(*level));
        if (reasoningLevelRank(normalized) < 0) continue;
        if (std::find(levels.begin(), levels.end(), normalized) == levels.end()) levels.push_back(normalized);
      }
    }
    if (levels.empty()) return std::nullopt;
    std::sort(levels.begin(), levels.end(), [](const auto& left, const auto& right) { return reasoningLevelRank(left) < reasoningLevelRank(right); });
    std::string defaultEffort = defaultReasoningLevelFor(levels);
    if (const auto rawDefault = rt::getString(raw, "default_reasoning_level")) {
      const std::string normalized = rt::toLowerCase(rt::trim(*rawDefault));
      if (std::find(levels.begin(), levels.end(), normalized) != levels.end()) defaultEffort = normalized;
    }
    CatalogContract result;
    result.context_window = std::min(*window, ADVERTISED_CONTEXT_WINDOW_CAP);
    result.reasoning_levels = std::move(levels);
    result.default_reasoning_level = std::move(defaultEffort);
    return result;
  }

  /** Load the persisted contract from the ranking record when the process has none. */
  inline rt::Task<void> restoreCatalogContract() {
    if (catalogContractMemoStorage()) co_return;
    try {
      auto kvPromise = kv::getKv();
      std::shared_ptr<rt::Kv> kv = co_await kvPromise.wait();
      if (!kv) co_return;
      const rt::KvGetOptions options{.consistency = rt::KvConsistencyLevel::strong};
      auto reading = kv->get(rt::KvKey{"uos_ai", "orchestrator_ranking", "v1"}, options);
      const auto entry = co_await std::move(reading);
      const auto raw = rt::storedJsonView(entry.value);
      if (!raw.is_object()) co_return;
      if (const auto* contractRaw = rt::get(raw, "contract")) {
        if (auto parsed = parseCatalogContract(*contractRaw)) rememberCatalogContract(*parsed);
      }
    } catch (...) {
    }
  }

  inline CatalogContract defaultCatalogContract() {
    CatalogContract result;
    for (const auto level : REASONING_LEVELS) result.reasoning_levels.emplace_back(level);
    return result;
  }

  inline CatalogContract catalogContract() {
    if (const auto stored = resolvedCatalogContract()) return *stored;
    return defaultCatalogContract();
  }

  inline bool codexCatalogConfigured() {
    if (codex::auth::cachedAuthPool && !codex::auth::cachedAuthPool->accounts.empty()) return true;
    if (!config::config.codexAuthJsonB64.empty()) return true;
    return rt::env::get("CODEX_AUTH_JSON_B64").has_value();
  }

  inline rt::Task<bool> claudeCatalogConfigured() {
    if (provider::claude_code_credentials::readClaudeCodeEnvCredential()) co_return true;
    try {
      auto opening = kv::getKv();
      std::shared_ptr<rt::Kv> database = co_await opening.wait();
      if (!database) co_return false;
      auto resolving = provider::claude_code_credentials::resolveClaudeCodeCredential(database);
      co_return (co_await std::move(resolving)).has_value();
    } catch (...) {
      co_return false;
    }
  }

  /** One resolved configuration check for readiness views and catalog projections. */
  inline rt::Task<bool> catalogConfiguredResolved() {
    if (codexCatalogConfigured()) co_return true;
    co_return co_await claudeCatalogConfigured();
  }

  inline rt::Task<bool> catalogEnabled(std::optional<provider::selection::ProviderSelection> selection) {
    if (!provider::selection::isProviderEnabled("ubiquity", selection)) co_return false;
    if (provider::selection::isProviderEnabled("codex", selection) && codexCatalogConfigured()) co_return true;
    if (provider::selection::isProviderEnabled("claude_code", selection)) co_return co_await claudeCatalogConfigured();
    co_return false;
  }

  struct Ranking {
    double generated_at_ms = 0;
    std::map<std::string, double> scores;
    /** Where the effective scores came from: "artificial_analysis", "kv" or "builtin". */
    std::string source = "builtin";
    std::optional<CatalogContract> contract;
    worker::Benchmarks workerBenchmarks{};
    double workerBenchmarksGeneratedAtMs = 0;
    double workerBenchmarksVersion = 0;
    std::string workerBenchmarkSource = "unavailable";
  };

  rt::Task<Ranking> loadRanking(const std::vector<std::string>& knownStableIds = {}, bool wantsWorkerBenchmarks = false);
  /** Test seam: forget the process-local ranking memo so the next request re-reads KV. */
  void resetRankingForTest();
  rt::Task<std::vector<ModelCooldown>> loadCooldowns(const std::vector<const CandidateDefinition*>* candidates = nullptr);
  rt::Task<void> storeCooldown(ModelCooldown cooldown);
  rt::Task<std::optional<std::string>> providerGeneration(const CandidateDefinition& candidate);

  using OrchestratorDispatch = std::function<rt::Task<rt::Response>(rt::Request, const CandidateDefinition&, std::string,
                                                                     json::object, const openai_telemetry::UsageContext*)>;
  struct OrchestratorOptions {
    OrchestratorDispatch dispatch{};
  };

  rt::Task<rt::Response> handleOrchestratorResponses(rt::Request req, json::object rawRecord,
                                                     const openai_telemetry::UsageContext* usageContext = nullptr,
                                                     OrchestratorOptions options = {});
}
