// Links: tests/gemini_subscription_test.cpp src/admin/api_key_audit.cpp src/admin/api_key_mutations.cpp src/admin/api_keys.cpp src/admin/capacity_observation_sync.cpp src/admin/chart_source_proxy.cpp src/admin/claude_code.cpp
// src/admin/codex.cpp src/admin/codex_reset.cpp src/admin/defaults.cpp src/admin/error_log.cpp src/admin/gemini_quota.cpp src/admin/index.cpp src/admin/kernel.cpp src/admin/sentinel_incident.cpp src/agent_messages.cpp src/analytics.cpp
// src/api_key_policy.cpp src/api_keys.cpp src/auth/index.cpp src/auth/local_admin.cpp src/auth/local_development_key.cpp src/auth/passkeys.cpp src/auth/passport.cpp src/auth/passport_sessions.cpp src/auth/relay.cpp
// src/authority/contracts.cpp src/authority/native_api_key.cpp src/authority/native_api_key_audit.cpp src/authority/native_api_key_policy.cpp src/authority/native_codex.cpp src/authority/native_codex_429.cpp
// src/authority/native_codex_capacity.cpp src/authority/native_codex_contracts.cpp src/authority/native_codex_evaluation.cpp src/authority/native_codex_mutations.cpp src/authority/native_contracts.cpp src/authority/native_kernel.cpp
// src/authority/native_kernel_contracts.cpp src/authority/native_paid.cpp src/authority/native_paid_contracts.cpp src/authority/native_paid_policy.cpp src/bounded_response_body.cpp src/cache/kv_migration_base.cpp
// src/cache/kv_migration_paid_fallback.cpp src/cache/kv_migration_usage.cpp src/cache/kv_migration_validation.cpp src/cache/prompt_analytics_core.cpp src/cache/prompt_analytics_queue.cpp src/cache/prompt_analytics_read.cpp
// src/cache/scope_experiment.cpp src/cache/scope_experiment_model.cpp src/cache/scope_experiment_targets.cpp src/cache/scope_targets.cpp src/cache/telemetry_gate.cpp src/catalog/index.cpp src/catalog/models.cpp src/catalog/promotion.cpp
// src/catalog/store.cpp src/catalog/types.cpp src/chat/completions.cpp src/chat/envelope.cpp src/chat/stream_translation.cpp src/codex/account_routing.cpp src/codex/auth.cpp src/codex/auth_refresh.cpp src/codex/banked_reset.cpp
// src/codex/banked_reset_claim.cpp src/codex/banked_reset_pool.cpp src/codex/banked_reset_provider.cpp src/codex/banked_reset_submission.cpp src/codex/capacity_routing.cpp src/codex/dispatch.cpp src/codex/experiment.cpp
// src/codex/external_auth.cpp src/codex/index.cpp src/codex/manual_reset.cpp src/codex/manual_reset_state.cpp src/codex/native_auth.cpp src/codex/native_auth_transport.cpp src/codex/overage_settings.cpp src/codex/quota.cpp
// src/codex/rate_limit_429.cpp src/codex/reset_settings.cpp src/codex/responses_error.cpp src/codex/responses_operations.cpp src/codex/responses_runners.cpp src/codex/responses_state.cpp src/codex/routing_evaluation.cpp
// src/codex/routing_mutations.cpp src/codex/routing_serial.cpp src/codex/routing_state.cpp src/codex/supervisor.cpp src/codex/supervisor_brief.cpp src/codex/supervisor_config.cpp src/codex/supervisor_follow.cpp
// src/codex/supervisor_inventory.cpp src/codex/supervisor_log.cpp src/codex/supervisor_secret.cpp src/codex/supervisor_transport.cpp src/config.cpp src/debug_routing.cpp src/decisions/handlers.cpp src/deepseek/chat_projection.cpp
// src/deepseek/context_admission_failure.cpp src/deepseek/flash_aliases.cpp src/deepseek/forwarded_payload_policy.cpp src/deepseek/handlers.cpp src/deepseek/index.cpp src/deepseek/responses.cpp src/deepseek/responses_payload.cpp
// src/deepseek/responses_stream.cpp src/deepseek/stream.cpp src/deepseek/waterfall.cpp src/deepseek/waterfall_handler.cpp src/defaults.cpp src/embeddings/handlers.cpp src/embeddings/jobs.cpp src/embeddings/ledger.cpp
// src/embeddings/voyage.cpp src/handler/admission.cpp src/handler/http.cpp src/handler/index.cpp src/handler/terminal_log.cpp src/handler/terminal_route.cpp src/health.cpp src/http.cpp src/images.cpp src/inference_admission.cpp
// src/inference_deadline.cpp src/input_normalization.cpp src/kernel/attestation.cpp src/kernel/policy_queue.cpp src/kernel/quota_reservations.cpp src/kernel/quota_reserve.cpp src/kernel/quota_v2.cpp src/kernel/quota_write.cpp
// src/kernel/usage.cpp src/kv.cpp src/kv_conversion/profile_json.cpp src/lib/jev_compaction/codex_items.cpp src/lib/jev_compaction/compact.cpp src/lib/jev_compaction/request.cpp src/lib/jev_compaction/state.cpp
// src/lib/jev_compaction/types.cpp src/live/calls.cpp src/live/handler.cpp src/live/routes.cpp src/live/sideband.cpp src/live/upstream.cpp src/metered_quota.cpp src/models/catalog.cpp src/models/codex_models.cpp
// src/models/codex_models_availability.cpp src/models/codex_models_fetch.cpp src/models/codex_models_whitelist.cpp src/models/metadata.cpp src/models/openrouter_models.cpp src/openai.cpp src/openai_schema.cpp src/openai_telemetry.cpp
// src/optional_telemetry_queue.cpp src/paid_fallback/claude_code_route.cpp src/paid_fallback/health.cpp src/paid_fallback/index.cpp src/paid_fallback/ledger_admission.cpp src/paid_fallback/ledger_backfill.cpp
// src/paid_fallback/ledger_settlement.cpp src/paid_fallback/ledger_state.cpp src/paid_fallback/ledger_stats.cpp src/paid_fallback/removed_provider.cpp src/paid_fallback/rollups.cpp src/paid_fallback/routing.cpp
// src/provider/anthropic_chat_responses.cpp src/provider/anthropic_chat_stream.cpp src/provider/anthropic_replay.cpp src/provider/anthropic_response_wire.cpp src/provider/anthropic_responses.cpp src/provider/capacity.cpp
// src/provider/capacity_analytics.cpp src/provider/capacity_contract.cpp src/provider/capacity_events.cpp src/provider/capacity_history.cpp src/provider/capacity_parse.cpp src/provider/capacity_rollups.cpp src/provider/cerebras.cpp
// src/provider/cerebras_handlers.cpp src/provider/cerebras_rate_limits.cpp src/provider/cerebras_responses.cpp src/provider/claude_capacity_history.cpp src/provider/claude_capacity_rollups.cpp src/provider/claude_code.cpp
// src/provider/claude_code_access.cpp src/provider/claude_code_accounts.cpp src/provider/claude_code_credentials.cpp src/provider/claude_code_models.cpp src/provider/claude_code_quota.cpp src/provider/claude_code_usage_schema.cpp
// src/provider/gemini.cpp src/provider/health.cpp src/provider/lithos.cpp src/provider/lithos_handlers.cpp src/provider/lithos_models.cpp src/provider/lithos_rate_limits.cpp src/provider/lithos_streams.cpp src/provider/metered.cpp
// src/provider/openrouter.cpp src/provider/openrouter_handlers.cpp src/provider/openrouter_request_controls.cpp src/provider/openrouter_streams.cpp src/provider/openrouter_web_tools.cpp src/provider/presentation.cpp
// src/provider/removed_provider_circuit.cpp src/provider/removed_provider_telemetry.cpp src/provider/selection.cpp src/provider/stream_relay.cpp src/provider/surplus.cpp src/provider/surplus_claude_chat_request.cpp
// src/provider/surplus_claude_request.cpp src/quota_projection.cpp src/recent_model_context.cpp src/release.cpp src/request.cpp src/request_policy.cpp src/responses_attempts.cpp src/responses_buffered.cpp src/responses_failover_stream.cpp
// src/responses_handler.cpp src/responses_native_headers.cpp src/responses_request.cpp src/responses_stream.cpp src/runtime/http.cpp src/runtime/http_body.cpp src/runtime/http_early_sse.cpp src/runtime/http_tasks.cpp
// src/runtime/http_upgrade.cpp src/runtime/websocket.cpp src/runtime_config.cpp src/sentinel/incident_outbox.cpp src/sentinel/replay_admin.cpp src/sentinel/replay_capture.cpp src/sentinel/replay_envelope.cpp src/sentinel/replay_limits.cpp
// src/sentinel/replay_model.cpp src/sentinel/replay_observation.cpp src/sentinel/replay_read.cpp src/sentinel/replay_retention.cpp src/sentinel/replay_retention_bootstrap.cpp src/sentinel/replay_retention_metadata.cpp
// src/sentinel/replay_retention_schema.cpp src/sentinel/replay_store.cpp src/sentinel/upstream_capture.cpp src/static.cpp src/storage/key_compatibility.cpp src/storage/kv.cpp src/storage/native_kv.cpp
// src/storage/sqlite_readonly.cpp src/storage/value_compatibility.cpp src/systemone/handlers.cpp src/types.cpp src/upstream_wire.cpp src/utils.cpp
#include "uos/admin/gemini_quota.hpp"
#include "uos/catalog/models.hpp"
#include "uos/kv.hpp"
#include "uos/models/codex_models_whitelist.hpp"
#include "uos/api_key_policy.hpp"
#include "uos/provider/gemini.hpp"
#include "uos/rt/env.hpp"
#include "uos/rt/fetch.hpp"
#include "uos/rt/fs.hpp"
#include "uos/rt/http.hpp"
#include "uos/rt/json.hpp"
#include "uos/rt/kv.hpp"
#include "uos/rt/process.hpp"
#include "uos/rt/test_async.hpp"
#include "uos/subscription/gemini.hpp"

#include <algorithm>
#include <optional>
#include <string>
#include <unistd.h>
#include <vector>

namespace rt = uos::rt;
namespace json = uos::json;
namespace gemini = uos::provider::gemini;
namespace quota = uos::admin::gemini_quota;
namespace subgem = uos::subscription::gemini;
#define AWAIT(name, expression) auto name##Task = (expression); auto name = co_await std::move(name##Task)

namespace {
  std::string urlOf(const rt::RequestInfo& input) {
    if (const auto* url = std::get_if<std::string>(&input)) return *url;
    return std::get<rt::Request>(input).url();
  }

  rt::Response sse(const std::string& body) {
    rt::ResponseInit init;
    init.status = 200;
    init.headers = rt::Headers{{"content-type", "text/event-stream"}};
    return rt::Response(body, init);
  }

  std::string event(const std::string& payload) { return "data: " + payload + "\n\n"; }

  std::string textStream(const std::string& text, const std::string& id = "upstream-response") {
    json::object first{{"response", json::object{{"candidates", json::array{json::object{{"content", json::object{{"role", "model"},
      {"parts", json::array{json::object{{"text", text}}}}}}}}}, {"modelVersion", "gemini-4-neon"},
      {"usageMetadata", json::object{{"promptTokenCount", 40}, {"candidatesTokenCount", 5}, {"totalTokenCount", 70}, {"thoughtsTokenCount", 25}}},
      {"responseId", id}}}};
    return event(rt::jsonStringify(first));
  }

  // One credential fixture with the documented token document.
  struct CredentialFixture {
    std::string root = rt::fs::mkdtempSync("/tmp/gemini-direct-");
    std::string home = root + "/home";
    std::string state = home + "/.gemini/antigravity-cli";
    std::string path = state + "/antigravity-oauth-token";

    explicit CredentialFixture(std::optional<double> expiresAtMs = std::nullopt, std::string refresh = "refresh-token") {
      const double expiry = expiresAtMs.value_or(rt::dateNow() + 3'600'000);
      rt::fs::mkdirSync(state, {.recursive = true, .mode = 0700});
      json::object token{{"access_token", "access-token"}, {"token_type", "Bearer"}, {"refresh_token", refresh},
        {"expiry", rt::Date(expiry).toISOString()}, {"expires_in", 3599}};
      json::object document{{"token", std::move(token)}, {"auth_method", "consumer"}, {"id_token_email", "owner@example.com"}};
      rt::fs::writeFileSync(path, rt::jsonStringify(json::value(document)), {.flag = "wx", .mode = 0600});
    }
    void writeOAuthClient(std::string id = "client.apps.googleusercontent.com", std::string secret = "client-secret") {
      json::object document{{"client_id", std::move(id)}, {"client_secret", std::move(secret)}};
      rt::fs::writeFileSync(state + "/oauth-client.json", rt::jsonStringify(json::value(document)), {.flag = "wx", .mode = 0600});
    }
    void removeState() { rt::fs::rmSync(state, {.recursive = true, .force = true}); }
    ~CredentialFixture() { rt::fs::rmSync(root, {.recursive = true, .force = true}); }
  };

  struct KvFixture {
    std::shared_ptr<rt::MemoryKv> kv = std::make_shared<rt::MemoryKv>([] { return rt::dateNow(); });

    KvFixture() {
      gemini::setGeminiSubscriptionAvailabilityForTest(false);
      uos::kv::setKvForTest(kv);
    }
    ~KvFixture() {
      uos::kv::setKvForTest(nullptr);
      gemini::setGeminiSubscriptionAvailabilityForTest(false);
    }

    rt::Task<bool> configure(std::string id, std::string access, std::string refresh, double expiry,
                             std::string clientId = {}, std::string clientSecret = {}, std::string label = {}) {
      subgem::GeminiSubscriptionInput input{
        .account_id = std::move(id),
        .access_token = std::move(access),
        .refresh_token = std::move(refresh),
        .expiry_ms = expiry,
        .email = {},
        .label = std::move(label),
      };
      if (!clientId.empty()) {
        input.oauth_client_id = std::move(clientId);
        input.oauth_client_secret = std::move(clientSecret);
      }
      auto upserting = subgem::upsertGeminiSubscription(
        kv, subgem::geminiSubscriptionEnvironment(), std::move(input), rt::dateNow());
      const auto account = co_await std::move(upserting);
      if (!account) co_return false;
      co_return co_await gemini::geminiSubscriptionReady();
    }

    rt::Task<void> seedLegacyRoster(const CredentialFixture& fixture) {
      AWAIT(hash, subgem::geminiSubscriptionAccountHash("cli-shared"));
      json::object credential{
        {"access_token", "roster-access"},
        {"refresh_token", "roster-refresh"},
        {"expiry_ms", rt::makeNumber(1000.0)},
        {"oauth_client_id", nullptr},
        {"oauth_client_secret", nullptr},
        {"email", "owner@example.com"},
        {"label", "Legacy Gemini"},
        {"source", "cli-shared"},
        {"token_file_path", fixture.path},
      };
      json::object account{
        {"account_id", "cli-shared"},
        {"account_hash", hash},
        {"label", "Legacy Gemini"},
        {"credential_version", "legacy-v1"},
        {"credential", std::move(credential)},
        {"revision", rt::makeNumber(1.0)},
        {"disabled", false},
        {"updated_at_ms", rt::makeNumber(rt::dateNow())},
        {"source_transition_reason", "cli_shared_imported"},
        {"evidence", json::object{{"exhausted_until_ms", nullptr}, {"invalid_for_credential_version", nullptr}}},
      };
      json::object roster{
        {"v", rt::makeNumber(1.0)},
        {"generation", rt::makeNumber(1.0)},
        {"accounts", json::array{std::move(account)}},
        {"active_account_hash", hash},
        {"active_generation", rt::makeNumber(1.0)},
        {"active_transition_reason", "initial_activation"},
        {"updated_at_ms", rt::makeNumber(rt::dateNow())},
      };
      auto storing = kv->set(subgem::geminiSubscriptionRosterKey(), rt::KvValue(json::value(std::move(roster))));
      co_await std::move(storing);
      co_return;
    }
  };
}

TEST("Gemini exposes one model per family with selectable reasoning levels") {
  EXPECT_EQ(gemini::GEMINI_MODELS.size(), std::size_t(2));
  for (const auto& definition : gemini::GEMINI_MODELS) {
    EXPECT(!definition.levels.empty());
    EXPECT(gemini::geminiReasoningLevel(definition, definition.default_level) != nullptr);
    EXPECT_EQ(gemini::geminiUpstreamModelFor(definition.id),
      std::optional<std::string>(std::string(definition.id) + "-" + std::string(definition.default_level)));
  }
  const auto high = gemini::geminiResolve("gemini-4-neon", "high");
  ASSERT(high.has_value());
  EXPECT_EQ(high->level, "high");
  const auto xhigh = gemini::geminiResolve("gemini-4-neon", "xhigh");
  ASSERT(xhigh.has_value());
  EXPECT_EQ(xhigh->level, "xhigh");
  // Legacy tier ids still resolve, and unavailable levels clamp to the family default.
  const auto legacy = gemini::geminiResolve("gemini-3.8-flash-low", "");
  ASSERT(legacy.has_value());
  EXPECT_EQ(legacy->level, "low");
  const auto clamped = gemini::geminiResolve("gemini-3.8-flash", "xhigh");
  ASSERT(clamped.has_value());
  EXPECT_EQ(clamped->level, "medium");
  EXPECT(!gemini::isGeminiModel("gemini-2.5-pro"));
}

ASYNC_TEST("Gemini availability and models come from the KV pool, not the retired opt-in") {
  const std::string home = rt::fs::mkdtempSync("/tmp/gemini-kv-home-");
  const auto cleanup = rt::scopeExit([home] { rt::fs::rmSync(home, {.recursive = true, .force = true}); });
  rt::env::ScopedEnvironment environment{{"HOME", home}};
  KvFixture kv;
  {
    auto ready = gemini::geminiSubscriptionReady();
    EXPECT(!co_await std::move(ready));
    EXPECT(!gemini::geminiSubscriptionConfigured());
    EXPECT(uos::catalog::models::geminiCodexModels().empty());
  }
  for (const auto* value : {"0", "true", "1 "}) {
    const rt::env::ScopedOverride retired{{"UOS_GATEWAY_ENABLE_ANTIGRAVITY", value}};
    auto ready = gemini::geminiSubscriptionReady();
    EXPECT(!co_await std::move(ready));
    EXPECT(!gemini::geminiSubscriptionConfigured());
    EXPECT(uos::catalog::models::geminiCodexModels().empty());
  }
  AWAIT(added, kv.configure("kv-main", "kv-access", "kv-refresh", rt::dateNow() + 3'600'000, "client.apps.googleusercontent.com",
                            "client-secret"));
  ASSERT(added);
  EXPECT(gemini::geminiSubscriptionConfigured());
  EXPECT_EQ(uos::catalog::models::geminiCodexModels().size(), std::size_t(2));
  for (const auto* value : {"0", "1", "true"}) {
    const rt::env::ScopedOverride retired{{"UOS_GATEWAY_ENABLE_ANTIGRAVITY", value}};
    EXPECT(gemini::geminiSubscriptionConfigured());
    EXPECT_EQ(uos::catalog::models::geminiCodexModels().size(), std::size_t(2));
  }
  const rt::env::ScopedOverride follower{{"UOS_GATEWAY_UPSTREAM_AUTH_FOLLOWER", "1"}};
  auto followerReady = gemini::geminiSubscriptionReady();
  EXPECT(!co_await std::move(followerReady));
  EXPECT(!gemini::geminiSubscriptionConfigured());
}

TEST("Gemini strips JSON Schema keywords the endpoint rejects and keeps declared tools") {
  std::optional<gemini::GeminiTurnOptions> captured;
  gemini::GeminiRunner runner = [&captured](const gemini::GeminiTurnOptions& options) {
    captured = options;
    gemini::GeminiTurn turn;
    turn.text = "ok";
    return rt::fulfilledTask(turn);
  };
  const json::object raw{{"model", "gemini-4-neon"}, {"input", "hi"},
    {"tools", json::array{json::object{{"type", "function"}, {"name", "exec_command"},
      {"parameters", json::object{{"$schema", "https://json-schema.org/draft/2020-12/schema"}, {"type", "object"},
        {"properties", json::object{{"cmd", json::object{{"type", "string"}}}}}, {"required", json::array{"cmd"}},
        {"additionalProperties", false}}}}}}};
  gemini::GeminiHandlerOptions options{.runner = runner, .refreshQuota = false};
  rt::Loop loop;
  const rt::Request request("https://ai.ubq.fi/v1/responses", rt::RequestInit{.method = "POST"});
  rt::blockOn(loop, [&]() -> rt::Task<void> {
    AWAIT(response, gemini::handleGeminiResponses(request, raw, "gemini-4-neon", nullptr, options));
    EXPECT_EQ(response.status(), 200);
    co_return;
  }());
  ASSERT(captured.has_value());
  const auto* tools = rt::getArray(captured->request, "tools");
  ASSERT(tools && !tools->empty());
  const auto* declarations = rt::getArray((*tools)[0], "functionDeclarations");
  ASSERT(declarations && declarations->size() == 1);
  const json::object& declaration = (*declarations)[0].as_object();
  EXPECT_EQ(rt::getString(declaration, "name"), "exec_command");
  const auto* parameters = rt::getObject(declaration, "parameters");
  ASSERT(parameters);
  EXPECT(!rt::hasOwn(*parameters, "$schema"));
  EXPECT(!rt::hasOwn(*parameters, "additionalProperties"));
  EXPECT_EQ(rt::getString(*parameters, "type"), "OBJECT");
  const auto* properties = rt::getObject(*parameters, "properties");
  ASSERT(properties);
  EXPECT_EQ(rt::getString(properties->at("cmd").as_object(), "type"), "STRING");
}

TEST("Gemini documents the native endpoint and reads the refresh client from operator configuration") {
  EXPECT_EQ(gemini::GEMINI_UPSTREAM_ORIGIN, "https://daily-cloudcode-pa.googleapis.com");
  EXPECT_EQ(gemini::GEMINI_CLOUD_PROJECT, "aicode-consumers");
  EXPECT(gemini::GEMINI_USER_AGENT.find("antigravity/cli/") != std::string_view::npos);
  rt::env::ScopedOverride id{{"UOS_GATEWAY_GEMINI_OAUTH_CLIENT_ID", "client.apps.googleusercontent.com"}};
  rt::env::ScopedOverride secret{{"UOS_GATEWAY_GEMINI_OAUTH_CLIENT_SECRET", "secret"}};
  const auto client = gemini::geminiOAuthClient();
  ASSERT(client.has_value());
  EXPECT_EQ(client->id, "client.apps.googleusercontent.com");
}

TEST("Gemini quota projection reads the shared quota-summary shape") {
  const double observed = 1796040000000;
  const auto summary = rt::jsonParse(R"({"groups":[{"displayName":"Gemini Models","buckets":[
    {"bucketId":"gemini-weekly","remainingFraction":0.5,"resetTime":"2026-12-07T07:01:08Z"},
    {"bucketId":"gemini-5h","remainingFraction":0.25,"resetTime":"2026-11-30T17:01:08Z"}]},
    {"displayName":"Claude and GPT models","buckets":[{"bucketId":"3p-weekly","remainingFraction":1}]}]})");
  const auto snapshot = quota::projectQuotaSummary(summary, observed);
  ASSERT(snapshot.has_value());
  EXPECT_EQ(snapshot->status, "observed");
  ASSERT(snapshot->quota.get("gemini-weekly"));
  EXPECT_EQ(snapshot->quota.get("gemini-weekly")->remaining_fraction, std::optional<double>(0.5));
  EXPECT_EQ(snapshot->quota.get("gemini-weekly")->reset_time, std::optional<std::string>("2026-12-07T07:01:08.000Z"));
  ASSERT(snapshot->quota.get("3p-weekly"));
  EXPECT_EQ(snapshot->quota.get("3p-weekly")->remaining_fraction, std::optional<double>(1));
}

ASYNC_TEST("Gemini Responses returns the upstream text and reported usage") {
  uos::openai_telemetry::UsageContext context;
  context.responseTelemetry = uos::openai_telemetry::createResponseTelemetryState();
  std::optional<uos::openai_telemetry::UsageTokens> terminal;
  context.onTerminalUsage = [&terminal](std::optional<uos::openai_telemetry::UsageTokens> usage, bool) { terminal = std::move(usage); };
  const gemini::GeminiHandlerOptions options{.runner = [](const gemini::GeminiTurnOptions&) {
      gemini::GeminiTurn turn;
      turn.text = "GEMINI_DIRECT_OK";
      turn.response_id = "upstream-response";
      turn.usage = json::object{{"promptTokenCount", 40}, {"candidatesTokenCount", 5}, {"totalTokenCount", 70}};
      return rt::fulfilledTask(turn);
    }};
  const rt::Request request("https://ai.ubq.fi/v1/responses", rt::RequestInit{.method = "POST"});
  const json::object raw{{"model", "gemini-4-neon"}, {"input", "Reply exactly GEMINI_DIRECT_OK."}};
  AWAIT(response, gemini::handleGeminiResponses(request, raw, "gemini-4-neon", &context, options));
  EXPECT_EQ(response.status(), 200);
  EXPECT_EQ(response.headers().get("x-uos-upstream"), std::optional<std::string>("gemini"));
  EXPECT_EQ(response.headers().get("x-uos-provider-request-id"), std::optional<std::string>("upstream-response"));
  AWAIT(body, response.json());
  EXPECT_EQ(rt::getString(body, "status"), "completed");
  EXPECT(rt::jsonStringify(body).find("GEMINI_DIRECT_OK") != std::string::npos);
  ASSERT(terminal.has_value());
  EXPECT_EQ(terminal->inputTokens, std::optional<double>(40));
  EXPECT_EQ(terminal->outputTokens, std::optional<double>(5));
}

ASYNC_TEST("Gemini Responses streams typed Responses events") {
  const gemini::GeminiHandlerOptions options{.runner = [](const gemini::GeminiTurnOptions&) {
      gemini::GeminiTurn turn;
      turn.text = "STREAM_DIRECT_OK";
      turn.usage = json::object{{"promptTokenCount", 8}, {"candidatesTokenCount", 3}, {"totalTokenCount", 11}};
      return rt::fulfilledTask(turn);
    }};
  const rt::Request request("https://ai.ubq.fi/v1/responses", rt::RequestInit{.method = "POST"});
  const json::object raw{{"model", "gemini-4-neon"}, {"input", "stream"}, {"stream", true}};
  AWAIT(response, gemini::handleGeminiResponses(request, raw, "gemini-4-neon", nullptr, options));
  EXPECT_EQ(response.status(), 200);
  AWAIT(body, response.text());
  EXPECT(body.find("response.output_text.delta") != std::string::npos);
  EXPECT(body.find("STREAM_DIRECT_OK") != std::string::npos);
  EXPECT(body.find("event: response.completed") != std::string::npos);
}

ASYNC_TEST("Gemini returns a native tool call and replays it with the recorded signature") {
  std::vector<gemini::GeminiTurnOptions> calls;
  gemini::GeminiRunner runner = [&calls](const gemini::GeminiTurnOptions& options) {
    calls.push_back(options);
    gemini::GeminiTurn turn;
    if (calls.size() == 1) {
      turn.tool_calls.push_back(json::object{{"name", "exec_command"}, {"arguments", R"({"cmd":"printf TOOL_OK"})"},
        {"call_id", "call_upstream_1"}, {"signature", "signature-abc"}});
    } else {
      turn.text = "TOOL_DONE";
    }
    return rt::fulfilledTask(turn);
  };
  const json::array tools{json::object{{"type", "function"}, {"name", "exec_command"}, {"description", "Run a command"},
    {"parameters", json::object{{"type", "object"}, {"properties", json::object{{"cmd", json::object{{"type", "string"}}}}}, {"required", json::array{"cmd"}}}}}};
  const rt::Request request("https://ai.ubq.fi/v1/responses", rt::RequestInit{.method = "POST"});
  gemini::GeminiHandlerOptions options{.runner = runner, .refreshQuota = false};
  const json::object firstRaw{{"model", "gemini-4-neon"}, {"input", "Run the fixture tool."}, {"tools", tools}};
  AWAIT(first, gemini::handleGeminiResponses(request, firstRaw, "gemini-4-neon", nullptr, options));
  EXPECT_EQ(first.status(), 200);
  AWAIT(firstBody, first.json());
  const auto* output = rt::getArray(firstBody, "output");
  ASSERT(output);
  const json::object* call = nullptr;
  for (const auto& item : *output) if (rt::getString(item, "type") == "function_call") call = item.if_object();
  ASSERT(call);
  EXPECT_EQ(rt::getString(*call, "name"), "exec_command");
  EXPECT_EQ(rt::getString(*call, "arguments"), R"({"cmd":"printf TOOL_OK"})");
  EXPECT_EQ(rt::getString(*call, "thoughtSignature"), "signature-abc");
  const auto callId = rt::getString(*call, "call_id").value_or("");
  ASSERT(!callId.empty());
  const json::object secondRaw{{"model", "gemini-4-neon"}, {"tools", tools}, {"input", json::array{
    json::object{{"type", "message"}, {"role", "user"}, {"content", json::array{json::object{{"type", "input_text"}, {"text", "Run the fixture tool."}}}}},
    json::object{{"type", "function_call"}, {"call_id", callId}, {"name", "exec_command"}, {"arguments", R"({"cmd":"printf TOOL_OK"})"}},
    json::object{{"type", "function_call_output"}, {"call_id", callId}, {"output", "TOOL_OK"}}}}};
  AWAIT(second, gemini::handleGeminiResponses(request, secondRaw, "gemini-4-neon", nullptr, options));
  EXPECT_EQ(second.status(), 200);
  AWAIT(secondBody, second.json());
  EXPECT(rt::jsonStringify(secondBody).find("TOOL_DONE") != std::string::npos);
  EXPECT_EQ(calls.size(), std::size_t(2));
  // The replay carries the recorded signature and resolves the omitted tool name from the call id.
  const auto* contents = rt::getArray(calls[1].request, "contents");
  ASSERT(contents && contents->size() >= 3);
  const auto* modelParts = rt::getArray((*contents)[1], "parts");
  ASSERT(modelParts && !modelParts->empty());
  const auto* functionCall = rt::getObject((*modelParts)[0], "functionCall");
  ASSERT(functionCall);
  EXPECT_EQ(rt::getString(*functionCall, "name"), "exec_command");
  EXPECT_EQ(rt::getString((*modelParts)[0], "thoughtSignature"), "signature-abc");
  const auto* resultParts = rt::getArray((*contents)[2], "parts");
  ASSERT(resultParts && !resultParts->empty());
  const auto* functionResponse = rt::getObject((*resultParts)[0], "functionResponse");
  ASSERT(functionResponse);
  EXPECT_EQ(rt::getString(*functionResponse, "name"), "exec_command");
}

ASYNC_TEST("Gemini replays a signature-less client call with the documented placeholder") {
  std::optional<gemini::GeminiTurnOptions> captured;
  gemini::GeminiHandlerOptions options{.runner = [&captured](const gemini::GeminiTurnOptions& value) {
      captured = value;
      gemini::GeminiTurn turn;
      turn.text = "ok";
      return rt::fulfilledTask(turn);
    }};
  const json::array tools{json::object{{"type", "function"}, {"name", "exec_command"}, {"parameters", json::object{{"type", "object"}}}}};
  const rt::Request request("https://ai.ubq.fi/v1/responses", rt::RequestInit{.method = "POST"});
  const json::object raw{{"model", "gemini-4-neon"}, {"tools", tools}, {"input", json::array{
    json::object{{"type", "message"}, {"role", "user"}, {"content", json::array{json::object{{"type", "input_text"}, {"text", "run"}}}}},
    json::object{{"type", "function_call"}, {"call_id", "call_1"}, {"name", "exec_command"}, {"arguments", R"({"cmd":"true"})"}},
    json::object{{"type", "function_call_output"}, {"call_id", "call_1"}, {"output", "done"}}}}};
  AWAIT(response, gemini::handleGeminiResponses(request, raw, "gemini-4-neon", nullptr, options));
  EXPECT_EQ(response.status(), 200);
  ASSERT(captured.has_value());
  const auto* contents = rt::getArray(captured->request, "contents");
  ASSERT(contents && contents->size() >= 3);
  const auto* parts = rt::getArray((*contents)[1], "parts");
  ASSERT(parts && !parts->empty());
  EXPECT_EQ(rt::getString((*parts)[0], "thoughtSignature"), "skip_thought_signature_validator");
}

ASYNC_TEST("Gemini Chat Completions streams the provider answer and usage") {
  const gemini::GeminiHandlerOptions options{.runner = [](const gemini::GeminiTurnOptions&) {
      gemini::GeminiTurn turn;
      turn.text = "CHAT_DIRECT_OK";
      turn.usage = json::object{{"promptTokenCount", 6}, {"candidatesTokenCount", 2}, {"totalTokenCount", 8}};
      return rt::fulfilledTask(turn);
    }};
  const rt::Request request("https://ai.ubq.fi/v1/chat/completions", rt::RequestInit{.method = "POST"});
  const json::object raw{{"model", "gemini-3.8-flash"}, {"messages", json::array{json::object{{"role", "user"}, {"content", "hi"}}}},
    {"stream", true}, {"stream_options", json::object{{"include_usage", true}}}};
  AWAIT(response, gemini::handleGeminiChatCompletions(request, raw, "gemini-3.8-flash", nullptr, options));
  EXPECT_EQ(response.status(), 200);
  AWAIT(body, response.text());
  EXPECT(body.find("CHAT_DIRECT_OK") != std::string::npos);
  EXPECT(body.find("\"usage\"") != std::string::npos);
  EXPECT(body.find("[DONE]") != std::string::npos);
}

ASYNC_TEST("Gemini maps prohibited and rate-limited upstream failures") {
  KvFixture kv;
  AWAIT(configured, kv.configure("rate-limited", "access-token", "refresh-token", rt::dateNow() + 3'600'000));
  ASSERT(configured);
  const rt::Request request("https://ai.ubq.fi/v1/responses", rt::RequestInit{.method = "POST"});
  const json::object raw{{"model", "gemini-4-neon"}, {"input", "hi"}};
  const rt::GlobalFetchOverride limited(rt::Fetch([](rt::RequestInfo, rt::RequestInit) -> rt::Task<rt::Response> {
    co_return rt::Response::json(json::object{{"error", json::object{{"message", "Resource exhausted"}}}}, {.status = 429});
  }));
  AWAIT(limitedResponse, gemini::handleGeminiResponses(request, raw, "gemini-4-neon", nullptr, {.refreshQuota = false}));
  EXPECT_EQ(limitedResponse.status(), 429);
  AWAIT(limitedBody, limitedResponse.json());
  EXPECT_EQ(rt::getString(*rt::get(limitedBody, "error"), "code"), "gemini_rate_limited");
  EXPECT_EQ(rt::getString(*rt::get(limitedBody, "error"), "message"), "Resource exhausted");
}

ASYNC_TEST("Gemini refreshes an expired KV credential and persists the rotated token") {
  KvFixture kv;
  AWAIT(configured, kv.configure("expired", "expired-token", "refresh-token", 1000.0,
                                 "client.apps.googleusercontent.com", "client-secret"));
  ASSERT(configured);
  std::vector<std::string> urls;
  const rt::GlobalFetchOverride fetch(rt::Fetch([&urls](rt::RequestInfo input, rt::RequestInit init) -> rt::Task<rt::Response> {
    const std::string url = urlOf(input);
    urls.push_back(url);
    if (url == "https://oauth2.googleapis.com/token") {
      const rt::Response reader(init.body.value_or(rt::BodyInit(nullptr)));
      const std::string form = co_await reader.text();
      EXPECT(form.find("grant_type=refresh_token") != std::string::npos);
      co_return rt::Response::json(json::object{{"access_token", "refreshed-token"}, {"expires_in", 3599}, {"token_type", "Bearer"}});
    }
    co_return sse(textStream("REFRESHED_OK", "refreshed-response"));
  }));
  const rt::Request request("https://ai.ubq.fi/v1/responses", rt::RequestInit{.method = "POST"});
  const json::object raw{{"model", "gemini-4-neon"}, {"input", "hi"}};
  AWAIT(response, gemini::handleGeminiResponses(request, raw, "gemini-4-neon", nullptr, {.refreshQuota = false}));
  EXPECT_EQ(response.status(), 200);
  AWAIT(body, response.json());
  EXPECT(rt::jsonStringify(body).find("REFRESHED_OK") != std::string::npos);
  EXPECT_EQ(urls.size(), std::size_t(2));
  EXPECT_EQ(urls[0], "https://oauth2.googleapis.com/token");
  EXPECT(urls[1].rfind("https://daily-cloudcode-pa.googleapis.com/v1internal:streamGenerateContent", 0) == 0);
  AWAIT(roster, subgem::loadGeminiSubscriptionRoster(kv.kv, subgem::geminiSubscriptionEnvironment(), rt::dateNow()));
  ASSERT_EQ(roster.accounts.size(), std::size_t(1));
  EXPECT_EQ(roster.accounts[0].credential.source, "kv");
  EXPECT_EQ(roster.accounts[0].credential.access_token, "refreshed-token");
  EXPECT(roster.accounts[0].credential.expiry_ms > rt::dateNow());
}

ASYNC_TEST("Gemini retries once with a renewed credential after an upstream 401") {
  KvFixture kv;
  AWAIT(configured, kv.configure("retry", "initial-token", "refresh-token", rt::dateNow() + 3'600'000,
                                 "client.apps.googleusercontent.com", "client-secret"));
  ASSERT(configured);
  int upstreamCalls = 0;
  const rt::GlobalFetchOverride fetch(rt::Fetch([&upstreamCalls](rt::RequestInfo input, rt::RequestInit) -> rt::Task<rt::Response> {
    const std::string url = urlOf(input);
    if (url == "https://oauth2.googleapis.com/token")
      co_return rt::Response::json(json::object{{"access_token", "renewed-token"}, {"expires_in", 3599}});
    ++upstreamCalls;
    if (upstreamCalls == 1) co_return rt::Response::json(json::object{{"error", json::object{{"message", "auth"}}}}, {.status = 401});
    co_return sse(textStream("RETRIED_OK", "retried-response"));
  }));
  const rt::Request request("https://ai.ubq.fi/v1/responses", rt::RequestInit{.method = "POST"});
  const json::object raw{{"model", "gemini-4-neon"}, {"input", "hi"}};
  AWAIT(response, gemini::handleGeminiResponses(request, raw, "gemini-4-neon", nullptr, {.refreshQuota = false}));
  EXPECT_EQ(response.status(), 200);
  AWAIT(body, response.json());
  EXPECT(rt::jsonStringify(body).find("RETRIED_OK") != std::string::npos);
  EXPECT_EQ(upstreamCalls, 2);
  AWAIT(roster, subgem::loadGeminiSubscriptionRoster(kv.kv, subgem::geminiSubscriptionEnvironment(), rt::dateNow()));
  ASSERT_EQ(roster.accounts.size(), std::size_t(1));
  EXPECT_EQ(roster.accounts[0].credential.access_token, "renewed-token");
}

ASYNC_TEST("Gemini adopts a cli-shared account and refreshes after the legacy files are removed") {
  CredentialFixture fixture(1000.0, "file-refresh");
  fixture.writeOAuthClient();
  rt::env::ScopedEnvironment environment{{"HOME", fixture.home}};
  KvFixture kv;
  auto seeding = kv.seedLegacyRoster(fixture);
  co_await std::move(seeding);
  auto ready = gemini::geminiSubscriptionReady();
  ASSERT(co_await std::move(ready));
  AWAIT(adopted, subgem::loadGeminiSubscriptionRoster(kv.kv, subgem::geminiSubscriptionEnvironment(), rt::dateNow()));
  ASSERT_EQ(adopted.accounts.size(), std::size_t(1));
  EXPECT_EQ(adopted.accounts[0].credential.source, "kv");
  EXPECT_EQ(adopted.accounts[0].credential.refresh_token, "file-refresh");
  EXPECT_EQ(adopted.accounts[0].credential.oauth_client_id, std::optional<std::string>("client.apps.googleusercontent.com"));
  EXPECT_EQ(adopted.accounts[0].credential.oauth_client_secret, std::optional<std::string>("client-secret"));
  EXPECT(!adopted.accounts[0].credential.token_file_path.has_value());
  EXPECT_EQ(adopted.accounts[0].source_transition_reason, "cli_shared_adopted");

  fixture.removeState();
  EXPECT(!rt::fs::existsSync(fixture.state));
  std::vector<std::string> urls;
  const rt::GlobalFetchOverride fetch(rt::Fetch([&urls](rt::RequestInfo input, rt::RequestInit init) -> rt::Task<rt::Response> {
    const std::string url = urlOf(input);
    urls.push_back(url);
    if (url == "https://oauth2.googleapis.com/token") {
      const rt::Response reader(init.body.value_or(rt::BodyInit(nullptr)));
      const std::string form = co_await reader.text();
      EXPECT(form.find("client_id=client.apps.googleusercontent.com") != std::string::npos);
      EXPECT(form.find("client_secret=client-secret") != std::string::npos);
      co_return rt::Response::json(json::object{{"access_token", "adopted-refreshed-token"}, {"expires_in", 3599}});
    }
    co_return sse(textStream("ADOPTED_OK", "adopted-response"));
  }));
  const rt::Request request("https://ai.ubq.fi/v1/responses", rt::RequestInit{.method = "POST"});
  const json::object raw{{"model", "gemini-4-neon"}, {"input", "hi"}};
  AWAIT(response, gemini::handleGeminiResponses(request, raw, "gemini-4-neon", nullptr, {.refreshQuota = false}));
  EXPECT_EQ(response.status(), 200);
  AWAIT(body, response.json());
  EXPECT(rt::jsonStringify(body).find("ADOPTED_OK") != std::string::npos);
  ASSERT_EQ(urls.size(), std::size_t(2));
  EXPECT_EQ(urls[0], "https://oauth2.googleapis.com/token");
  EXPECT(urls[1].rfind("https://daily-cloudcode-pa.googleapis.com/v1internal:streamGenerateContent", 0) == 0);
  AWAIT(refreshed, subgem::loadGeminiSubscriptionRoster(kv.kv, subgem::geminiSubscriptionEnvironment(), rt::dateNow()));
  ASSERT_EQ(refreshed.accounts.size(), std::size_t(1));
  EXPECT_EQ(refreshed.accounts[0].credential.access_token, "adopted-refreshed-token");
  EXPECT_EQ(refreshed.accounts[0].credential.source, "kv");
  EXPECT(!rt::fs::existsSync(fixture.path));
}

ASYNC_TEST("Gemini maps an already-cancelled request to 499") {
  const rt::AbortController controller;
  controller.abort();
  const rt::Request request("https://ai.ubq.fi/v1/responses", rt::RequestInit{.method = "POST", .signal = controller.signal()});
  const json::object raw{{"model", "gemini-4-neon"}, {"input", "hi"}};
  AWAIT(response, gemini::handleGeminiResponses(request, raw, "gemini-4-neon", nullptr, {.refreshQuota = false}));
  EXPECT_EQ(response.status(), 499);
}

ASYNC_TEST("Gemini fails closed without any configured account") {
  KvFixture kv;
  const rt::Request request("https://ai.ubq.fi/v1/responses", rt::RequestInit{.method = "POST"});
  const json::object raw{{"model", "gemini-4-neon"}, {"input", "hi"}};
  AWAIT(response, gemini::handleGeminiResponses(request, raw, "gemini-4-neon", nullptr, {.refreshQuota = false}));
  EXPECT_EQ(response.status(), 503);
  AWAIT(body, response.json());
  EXPECT_EQ(rt::getString(*rt::get(body, "error"), "code"), "gemini_account_unavailable");
}

ASYNC_TEST("Gemini rejects an unknown model before dispatching") {
  const rt::Request request("https://ai.ubq.fi/v1/responses", rt::RequestInit{.method = "POST"});
  const json::object raw{{"input", "hi"}};
  AWAIT(response, gemini::handleGeminiResponses(request, raw, "gemini-2.5-pro", nullptr, {.refreshQuota = false}));
  EXPECT_EQ(response.status(), 400);
  AWAIT(body, response.json());
  EXPECT_EQ(rt::getString(*rt::get(body, "error"), "code"), "gemini_model_unknown");
}

ASYNC_TEST("Gemini selects the upstream tier from the requested reasoning effort") {
  std::vector<gemini::GeminiTurnOptions> calls;
  gemini::GeminiRunner runner = [&calls](const gemini::GeminiTurnOptions& options) {
    calls.push_back(options);
    gemini::GeminiTurn turn;
    turn.text = "ok";
    return rt::fulfilledTask(turn);
  };
  const rt::Request request("https://ai.ubq.fi/v1/responses", rt::RequestInit{.method = "POST"});
  gemini::GeminiHandlerOptions options{.runner = runner, .refreshQuota = false};
  const json::object responses{{"model", "gemini-4-neon"}, {"input", "hi"},
    {"reasoning", json::object{{"effort", "xhigh"}}}};
  AWAIT(first, gemini::handleGeminiResponses(request, responses, "gemini-4-neon", nullptr, options));
  EXPECT_EQ(first.status(), 200);
  ASSERT(calls.size() == 1);
  EXPECT_EQ(calls[0].model, "gemini-4-neon-xhigh");
  const auto* config = rt::getObject(calls[0].request, "generationConfig");
  ASSERT(config);
  const auto* thinking = rt::getObject(*config, "thinkingConfig");
  ASSERT(thinking);
  EXPECT_EQ(rt::getString(*thinking, "thinkingLevel"), "XHIGH");

  const json::object chat{{"model", "gemini-3.8-flash"}, {"messages", json::array{json::object{{"role", "user"}, {"content", "hi"}}}},
    {"reasoning_effort", "high"}};
  AWAIT(second, gemini::handleGeminiChatCompletions(request, chat, "gemini-3.8-flash", nullptr, options));
  EXPECT_EQ(second.status(), 200);
  ASSERT(calls.size() == 2);
  EXPECT_EQ(calls[1].model, "gemini-3.8-flash-high");
}

TEST("stored Gemini tier ids whitelist the merged family model") {
  using uos::models::codex_models_whitelist::CodexModelsWhitelist;
  using uos::models::codex_models_whitelist::normalizeWhitelistModelIds;
  using uos::models::codex_models_whitelist::filterWhitelistedModelList;
  const auto normalized = normalizeWhitelistModelIds(std::vector<std::string>{"gemini-4-neon-low", "gemini-3.8-flash-high", "gpt-6.2-sol"});
  EXPECT(std::find(normalized.begin(), normalized.end(), "gemini-4-neon") != normalized.end());
  EXPECT(std::find(normalized.begin(), normalized.end(), "gemini-3.8-flash") != normalized.end());
  EXPECT(std::find(normalized.begin(), normalized.end(), "gpt-6.2-sol") != normalized.end());
  const CodexModelsWhitelist whitelist{normalized, 1796060000000};
  const json::array models{json::object{{"id", "gemini-4-neon"}}, json::object{{"id", "gemini-3.8-flash"}},
    json::object{{"id", "gpt-6.2-sol"}}, json::object{{"id", "gemini-2.5-pro"}}};
  const auto filtered = filterWhitelistedModelList(models, whitelist);
  EXPECT_EQ(filtered.size(), std::size_t(3));
}
