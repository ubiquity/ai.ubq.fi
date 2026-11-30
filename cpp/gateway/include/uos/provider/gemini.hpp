#pragma once
// Google Antigravity Gemini subscription adapter over the Cloud Code endpoint
// that the official CLI uses: `POST /v1internal:streamGenerateContent` on
// daily-cloudcode-pa.googleapis.com with a Gemini-native request and SSE
// responses. No child process runs. The gateway owns the OAuth access-token
// refresh and writes the shared token file back so the CLI stays signed in.

#include "uos/api_key_policy.hpp"
#include "uos/openai_telemetry.hpp"
#include "uos/rt/async.hpp"
#include "uos/rt/env.hpp"
#include "uos/rt/fs.hpp"
#include "uos/rt/prelude.hpp"
#include "uos/rt/process.hpp"
#include "uos/upstream_auth.hpp"

#include <array>
#include <atomic>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace uos::provider::gemini {
  struct GeminiModelDefinition {
    std::string_view id;
    std::string_view display_name;
    std::string_view reasoning_effort;
    std::string_view thinking_level;
    double context_window_tokens;
    double max_output_tokens;
  };

  inline constexpr std::array<GeminiModelDefinition, 7> GEMINI_MODELS{{
    {"gemini-4-neon-low", "Gemini 4 Neon (Low)", "low", "LOW", 524'288, 262'144},
    {"gemini-4-neon-medium", "Gemini 4 Neon (Medium)", "medium", "MEDIUM", 524'288, 262'144},
    {"gemini-4-neon-high", "Gemini 4 Neon (High)", "high", "HIGH", 524'288, 262'144},
    {"gemini-4-neon-xhigh", "Gemini 4 Neon (XHigh)", "xhigh", "XHIGH", 524'288, 262'144},
    {"gemini-3.8-flash-high", "Gemini 3.8 Flash (High)", "high", "HIGH", 1'048'576, 65'536},
    {"gemini-3.8-flash-medium", "Gemini 3.8 Flash (Medium)", "medium", "MEDIUM", 1'048'576, 65'536},
    {"gemini-3.8-flash-low", "Gemini 3.8 Flash (Low)", "low", "LOW", 1'048'576, 65'536},
  }};
  inline constexpr std::string_view GEMINI_PROVIDER_ID = "gemini";
  inline constexpr std::string_view GEMINI_OPT_IN_ENV = "UOS_GATEWAY_ENABLE_ANTIGRAVITY";
  inline constexpr std::string_view GEMINI_UPSTREAM_ORIGIN = "https://daily-cloudcode-pa.googleapis.com";
  inline constexpr std::string_view GEMINI_CLOUD_PROJECT = "aicode-consumers";
  inline constexpr std::string_view GEMINI_USER_AGENT =
    "antigravity/cli/1.5.20 (aidev_client; os_type=linux; arch=arm64; cl=1031873201; auth_method=consumer)";
  // The refresh client is operator-supplied and never committed:
  // UOS_GATEWAY_GEMINI_OAUTH_CLIENT_ID/_SECRET, or a private
  // $HOME/.gemini/antigravity-cli/oauth-client.json {"client_id","client_secret"}.
  struct GeminiOAuthClient {
    std::string id;
    std::string secret;
  };
  std::optional<GeminiOAuthClient> geminiOAuthClient();
  inline constexpr double GEMINI_REFRESH_MARGIN_MS = 120'000;

  inline const GeminiModelDefinition* geminiModelDefinition(std::string_view model) {
    for (const auto& definition : GEMINI_MODELS) if (definition.id == model) return &definition;
    return nullptr;
  }

  std::optional<std::string> geminiUpstreamModelFor(std::string_view model);
  bool isGeminiModel(std::string_view model);
  inline bool geminiOperatorOptIn() { return !upstream_auth::followerMode() && rt::env::get(GEMINI_OPT_IN_ENV) == "1"; }

  // The CLI state directory that holds the shared OAuth token.
  inline std::optional<std::string> geminiStateDirectory() {
    const auto home = rt::env::get("HOME");
    if (!home || home->empty()) return std::nullopt;
    return rt::path::join(*home, ".gemini/antigravity-cli");
  }
  // Owner-private, parsed credential metadata. Never exposes the token values.
  struct GeminiCredentials {
    std::string path;
    std::string access_token;
    std::string refresh_token;
    double expires_at_ms = 0;
    json::object document;
  };
  std::optional<GeminiCredentials> geminiReadCredentials();

  /** The owner-private legacy CLI token file, without consulting the KV roster. */
  inline bool geminiLegacyCliConfigured() {
    try {
      if (!geminiOperatorOptIn()) return false;
      const auto directory = geminiStateDirectory();
      if (!directory) return false;
      const auto info = rt::fs::lstatSync(*directory);
      if (!info.isDirectory() || info.isSymbolicLink() || info.uid != rt::process::getuid() || (info.mode & 077) != 0) return false;
      const auto credentials = rt::fs::lstatSync(rt::path::join(*directory, "antigravity-oauth-token"));
      return credentials.isFile() && !credentials.isSymbolicLink() && credentials.uid == rt::process::getuid() &&
        (credentials.mode & 077) == 0;
    } catch (...) {
      return false;
    }
  }

  /**
   * A process-local readiness hint refreshed by `geminiSubscriptionReady`.
   * `geminiCliConfigured` remains synchronous for permission and legacy callers;
   * the KV-backed catalog path refreshes this hint before it is consulted.
   */
  inline std::atomic<bool>& geminiSubscriptionAvailabilityHint() {
    static std::atomic<bool> configured{false};
    return configured;
  }
  inline bool geminiCliConfigured() {
    return geminiOperatorOptIn() && (geminiSubscriptionAvailabilityHint().load(std::memory_order_relaxed) || geminiLegacyCliConfigured());
  }
  void setGeminiSubscriptionAvailabilityForTest(bool configured);

  /** Operator opt-in and either one enabled KV account or the legacy CLI token. */
  rt::Task<bool> geminiSubscriptionReady();

  struct GeminiTurnOptions {
    std::string model;
    std::optional<std::string> reasoning_effort{};
    std::optional<rt::AbortSignal> signal{};
    std::optional<std::string> json_schema{};
    std::function<void()> onDispatch{};
    std::function<void()> onLit{};
    bool beenLit = false;
    double timeout_ms = 180'000;
    /** The projected wire request, for the test seam. */
    json::object request;
  };

  struct GeminiTurn {
    std::string text;
    std::vector<json::object> tool_calls;
    json::object usage;
    std::optional<std::string> response_id;
    std::optional<std::string> model_version;
    std::optional<std::string> finish_reason;
    /** Only the quota module's `/usage` seam fills this. */
    json::object rawResult;
  };

  // Test seam. An empty runner selects the real endpoint.
  using GeminiRunner = std::function<rt::Task<GeminiTurn>(const GeminiTurnOptions&)>;

  /** The CLI-shaped seam the quota module and its fixtures still use. */
  struct GeminiCliOptions {
    std::string model;
    std::string prompt;
    std::optional<rt::AbortSignal> signal{};
    std::optional<std::string> jsonSchema{};
    std::string mode = "plan";
    bool disableSlashCommands = true;
    bool streamJson = true;
    std::function<void()> onDispatch{};
    std::function<void()> onInit{};
    double timeoutMs = 120'000;
  };
  using GeminiCliTurn = GeminiTurn;
  using GeminiCliRunner = std::function<rt::Task<GeminiCliTurn>(const GeminiCliOptions&)>;

  /** One `v1internal:{method}` call with the current credential; refreshes transparently. */
  rt::Task<rt::Response> geminiCall(std::string_view method, json::object body, const rt::AbortSignal& signal);

  /**
   * Force-refresh one pooled account through the existing OAuth/lease path.
   * Returns true only when a newly persisted credential was observed.
   */
  rt::Task<bool> refreshGeminiSubscriptionAccount(std::string account_hash, rt::AbortSignal signal);
  rt::Task<GeminiTurn> geminiGenerate(const json::object& request, GeminiTurnOptions options, GeminiRunner runner = {});
  void setGeminiRunnerForTest(GeminiRunner runner);

  struct GeminiHandlerOptions {
    GeminiRunner runner{};
    bool refreshQuota = true;
  };

  rt::Task<rt::Response> handleGeminiChatCompletions(rt::Request req, json::object rawRecord, std::string modelRaw,
    const openai_telemetry::UsageContext* usageContext, GeminiHandlerOptions options = {});
  rt::Task<rt::Response> handleGeminiResponses(rt::Request req, json::object rawRecord, std::string modelRaw,
    const openai_telemetry::UsageContext* usageContext, GeminiHandlerOptions options = {});

  std::optional<openai_telemetry::UsageTokens> geminiUsageTokens(const json::object& usage);
}
