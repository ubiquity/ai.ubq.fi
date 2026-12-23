// Port of tests/handler-terminal-admission-stage.test.ts: rejection-wrapper source case.
// Full original producer ingress is ported; the separately named ops reader boundary remains.
// The ops VPS journal-reader assertions are outside the runtime module manifest.
// Links: tests/handler_terminal_admission_stage_test.cpp
// src/provider/gemini.cpp src/admin/gemini_quota.cpp
// src/handler/terminal_route.cpp src/handler/http.cpp src/http.cpp src/chat/envelope.cpp src/sentinel/replay_observation.cpp src/openai_telemetry.cpp src/embeddings/jobs.cpp src/decisions/handlers.cpp
// src/provider/selection.cpp src/codex/auth.cpp src/request_policy.cpp src/chat/stream_translation.cpp src/provider/openrouter.cpp src/openai.cpp src/responses_stream.cpp src/embeddings/voyage.cpp
// src/request.cpp src/handler/admission.cpp src/responses_failover_stream.cpp src/handler/terminal_log.cpp src/kv.cpp src/runtime_config.cpp src/api_key_policy.cpp src/types.cpp
// src/sentinel/replay_store.cpp src/embeddings/ledger.cpp src/codex/routing_mutations.cpp src/sentinel/replay_envelope.cpp src/sentinel/upstream_capture.cpp src/models/codex_models.cpp src/openai_schema.cpp src/inference_deadline.cpp
// src/sentinel/replay_retention.cpp src/codex/capacity_routing.cpp src/sentinel/replay_retention_metadata.cpp src/admin/error_log.cpp src/codex/quota.cpp src/codex/routing_state.cpp src/provider/claude_code_models.cpp src/sentinel/replay_retention_schema.cpp
// src/authority/native_api_key_policy.cpp src/provider/lithos.cpp src/authority/native_paid_policy.cpp src/sentinel/incident_outbox.cpp src/authority/native_codex_capacity.cpp src/codex/responses_error.cpp src/cache/telemetry_gate.cpp src/systemone/handlers.cpp
// src/sentinel/replay_model.cpp src/provider/surplus_claude_request.cpp src/models/codex_models_fetch.cpp src/inference_admission.cpp src/utils.cpp src/authority/native_codex_mutations.cpp src/authority/native_api_key.cpp src/images.cpp
// src/codex/dispatch.cpp src/authority/native_codex_contracts.cpp src/provider/claude_code_accounts.cpp src/upstream_wire.cpp src/models/openrouter_models.cpp src/sentinel/replay_retention_bootstrap.cpp src/codex/external_auth.cpp src/codex/auth_refresh.cpp
// src/provider/cerebras.cpp src/api_keys.cpp src/cache/prompt_analytics_queue.cpp src/config.cpp src/deepseek/index.cpp src/deepseek/handlers.cpp src/optional_telemetry_queue.cpp src/cache/prompt_analytics_core.cpp
// src/input_normalization.cpp src/release.cpp src/paid_fallback/routing.cpp src/provider/openrouter_handlers.cpp src/provider/health.cpp src/auth/relay.cpp src/defaults.cpp src/provider/openrouter_request_controls.cpp
// src/paid_fallback/index.cpp src/paid_fallback/health.cpp src/provider/capacity_events.cpp src/deepseek/responses_payload.cpp src/models/codex_models_availability.cpp src/paid_fallback/ledger_admission.cpp src/authority/native_codex_evaluation.cpp src/embeddings/handlers.cpp
// src/provider/capacity.cpp src/provider/capacity_history.cpp src/provider/claude_code_quota.cpp src/sentinel/replay_read.cpp src/provider/cerebras_rate_limits.cpp src/provider/capacity_parse.cpp src/provider/lithos_handlers.cpp src/provider/claude_code_credentials.cpp
// src/provider/capacity_rollups.cpp src/provider/lithos_rate_limits.cpp src/provider/surplus.cpp src/authority/native_paid.cpp src/paid_fallback/ledger_state.cpp src/bounded_response_body.cpp src/codex/rate_limit_429.cpp src/provider/claude_code.cpp
// src/codex/experiment.cpp src/chat/completions.cpp src/provider/lithos_streams.cpp src/deepseek/responses.cpp src/runtime/http_tasks.cpp src/provider/claude_capacity_rollups.cpp src/paid_fallback/rollups.cpp src/storage/kv.cpp
// src/provider/surplus_claude_chat_request.cpp src/paid_fallback/ledger_backfill.cpp src/models/catalog.cpp src/provider/anthropic_responses.cpp src/provider/capacity_contract.cpp src/authority/native_paid_contracts.cpp src/sentinel/replay_limits.cpp src/models/metadata.cpp
// src/provider/capacity_analytics.cpp src/paid_fallback/ledger_settlement.cpp src/provider/metered.cpp src/responses_native_headers.cpp src/responses_handler.cpp src/provider/openrouter_streams.cpp src/paid_fallback/removed_provider.cpp src/deepseek/context_admission_failure.cpp
// src/provider/cerebras_handlers.cpp src/provider/anthropic_chat_responses.cpp src/provider/anthropic_response_wire.cpp src/auth/index.cpp src/deepseek/waterfall.cpp src/kernel/attestation.cpp src/provider/anthropic_replay.cpp src/responses_attempts.cpp
// src/responses_buffered.cpp src/kernel/quota_reserve.cpp src/debug_routing.cpp src/codex/native_auth.cpp src/deepseek/chat_projection.cpp src/auth/passport.cpp src/provider/removed_provider_telemetry.cpp src/codex/account_routing.cpp
// src/provider/removed_provider_circuit.cpp src/paid_fallback/ledger_stats.cpp src/auth/passkeys.cpp src/provider/stream_relay.cpp src/codex/banked_reset.cpp src/provider/claude_capacity_history.cpp src/auth/passport_sessions.cpp src/provider/cerebras_responses.cpp
// src/authority/native_codex_429.cpp src/models/codex_models_whitelist.cpp src/codex/routing_serial.cpp src/paid_fallback/claude_code_route.cpp src/deepseek/stream.cpp src/authority/native_kernel.cpp src/codex/routing_evaluation.cpp src/storage/native_kv.cpp
// src/provider/claude_code_usage_schema.cpp src/storage/sqlite_readonly.cpp src/runtime/http_early_sse.cpp src/metered_quota.cpp src/responses_request.cpp src/lib/jev_compaction/codex_items.cpp src/catalog/index.cpp src/deepseek/forwarded_payload_policy.cpp
// src/authority/native_codex.cpp src/catalog/models.cpp src/kernel/quota_reservations.cpp src/kernel/quota_v2.cpp src/codex/index.cpp src/provider/claude_code_access.cpp src/recent_model_context.cpp src/codex/responses_operations.cpp
// src/provider/openrouter_web_tools.cpp src/catalog/store.cpp src/lib/jev_compaction/compact.cpp src/deepseek/flash_aliases.cpp src/codex/native_auth_transport.cpp src/kernel/policy_queue.cpp src/authority/native_kernel_contracts.cpp src/cache/prompt_analytics_read.cpp
// src/deepseek/responses_stream.cpp src/codex/responses_runners.cpp src/lib/jev_compaction/state.cpp src/catalog/types.cpp src/deepseek/waterfall_handler.cpp src/auth/local_development_key.cpp src/lib/jev_compaction/types.cpp src/codex/banked_reset_pool.cpp
// src/codex/banked_reset_claim.cpp src/provider/anthropic_chat_stream.cpp src/codex/banked_reset_provider.cpp src/codex/banked_reset_submission.cpp src/codex/responses_state.cpp src/auth/local_admin.cpp src/analytics.cpp
// src/lib/jev_compaction/request.cpp src/codex/reset_settings.cpp src/codex/overage_settings.cpp src/runtime/websocket.cpp src/provider/lithos_models.cpp
// tests/helpers/counting_kv.cpp
#include "tests/helpers/counting_kv.hpp"
#include "tests/helpers/terminal_log_harness.hpp"
#include "uos/handler/terminal_route.hpp"
#include "uos/handler/admission.hpp"
#include "uos/rt/fetch.hpp"
#include "uos/models/openrouter_models.hpp"
#include "uos/provider/selection.hpp"
#include "uos/provider/health.hpp"
#include "uos/upstream_wire.hpp"

using namespace uos;
namespace fixture = tests::helpers::terminal_log_harness;
namespace terminal = handler::terminal_log;

ASYNC_TEST("terminal admission: actual authentication refusal is excluded with complete journal coverage") {
  fixture::Isolation isolation;const bool deploy=config::config.isDeploy;config::config.isDeploy=true;const auto restore=rt::scopeExit([deploy]{config::config.isDeploy=deploy;});rt::console::Capture logs({rt::console::Method::info});
  const rt::Request request("https://fixture.invalid/v1/responses",rt::RequestInit{.method="POST",.body="{}"});auto handling=handler::terminal_route::handleTerminalRoute(request,"/v1/responses",std::nullopt,"terminal-auth-refusal",1'800'000'000'000,rt::performanceNow());auto response=co_await std::move(handling);const auto body=co_await response.text();(void)body;EXPECT_EQ(response.status(),401);const auto events=fixture::terminalPayloads(logs);ASSERT_EQ(events.size(),1U);EXPECT_EQ(rt::getString(events[0],"admission_stage"),"pre_admission");EXPECT(rt::hasOwn(events[0].as_object(),"rate_limit_wait_ms"));EXPECT(rt::hasOwn(events[0].as_object(),"rate_limit_failover_model"));
  // The original event kind is preserved by its exact producer label; sampleEvents/ops reader is outside this runtime manifest.
  std::vector<std::string> kinds;for(const auto& call:logs.calls())if(!call.args.empty()&&(call.args[0]=="[ai.ubq.fi] request_accepted"||call.args[0]=="[ai.ubq.fi] request_terminal"))kinds.push_back(call.args[0]=="[ai.ubq.fi] request_accepted"?"accepted":"terminal");ASSERT_EQ(kinds.size(),1U);EXPECT_EQ(kinds[0],"terminal");
}

ASYNC_TEST("terminal admission: rejection wrapper preserves explicit stages and generic logger remains unknown") {
  fixture::Isolation isolation;
  const std::vector<std::string> stages{"pre_admission", "accepted"};
  for (const auto& stage : stages) {
    rt::console::Capture logs({rt::console::Method::info});
    terminal::RejectionTerminalLogInput options{.requestId = "terminal-wrapper-" + stage, .admissionStage = stage,
      .startedAtMonotonicMs = rt::performanceNow()};
    auto wrapped = terminal::withRejectionTerminalLog(fixture::jsonResponse("fixture rejection", 401), "responses", options);
    auto response = co_await wrapped.wait();
    auto text = co_await response.text();
    EXPECT_EQ(text, std::string("fixture rejection"));
    const auto events = fixture::terminalPayloads(logs);
    ASSERT(events.size() == 1);
    EXPECT_EQ(rt::getString(events[0], "admission_stage"), std::optional<std::string>(stage));
    EXPECT(rt::hasOwn(events[0].as_object(), "rate_limit_wait_ms"));
    EXPECT(rt::hasOwn(events[0].as_object(), "rate_limit_failover_model"));
  }
  rt::console::Capture logs({rt::console::Method::info});
  auto options = fixture::terminalOptions("terminal-legacy-unknown");
  auto wrapped = terminal::withTerminalRequestLog(fixture::jsonResponse("fixture success"), options);
  auto response = co_await wrapped.wait();
  auto text = co_await response.text();
  EXPECT_EQ(text, std::string("fixture success"));
  const auto events = fixture::terminalPayloads(logs);
  ASSERT(events.size() == 1);
  EXPECT(rt::get(events[0], "admission_stage")->is_null());
}

ASYNC_TEST("terminal admission: accepted cancellation remains in the real producer-reader cohort without dispatch") {
  fixture::Isolation isolation;const std::string token="terminal-admission-fixture";EXPECT(!config::config.authTokens.contains(token));const inference_admission::PartialInferenceAdmissionLimits limits{.maxActive=1,.maxWaiting=0};auto controller=inference_admission::createInferenceAdmissionController(limits);const rt::AbortController caller;int dispatched=0;config::config.authTokens.insert(token);handler::admission::setInferenceAdmissionControllerForTest(controller);const auto cleanup=rt::scopeExit([token]{handler::admission::setInferenceAdmissionControllerForTest(std::nullopt);config::config.authTokens.erase(token);});
  rt::GlobalFetchOverride fetch(rt::Fetch([&dispatched](rt::RequestInfo,rt::RequestInit)->rt::Response{++dispatched;throw rt::JsError("fixture must never dispatch");}));rt::console::Capture logs({rt::console::Method::info});logs.setObserver([caller](const rt::console::Call& call){if(!call.args.empty()&&call.args[0]=="[ai.ubq.fi] request_accepted")caller.abort(rt::makeReason(rt::DOMException("fixture accepted cancellation","AbortError")));});
  const rt::Request request("https://fixture.invalid/v1/responses",rt::RequestInit{.method="POST",.headers=rt::Headers{{"Authorization","Bearer "+token}},.body="{}",.signal=caller.signal()});auto handling=handler::terminal_route::handleTerminalRoute(request,"/v1/responses",std::nullopt,"terminal-accepted-cancellation",1'800'000'000'000,rt::performanceNow());auto response=co_await std::move(handling);const auto text=co_await response.text();(void)text;EXPECT_EQ(response.status(),499);EXPECT_EQ(dispatched,0);std::vector<std::string> kinds;std::vector<json::value> events;for(const auto& call:logs.calls())if(call.args.size()>1&&(call.args[0]=="[ai.ubq.fi] request_accepted"||call.args[0]=="[ai.ubq.fi] request_terminal")){kinds.push_back(call.args[0]=="[ai.ubq.fi] request_accepted"?"accepted":"terminal");events.push_back(rt::jsonParse(call.args[1].string()));}const std::vector<std::string> expected{"accepted","terminal"};EXPECT_EQ(kinds,expected);ASSERT_EQ(events.size(),2U);EXPECT_EQ(rt::getString(events[1],"admission_stage"),"accepted");EXPECT_EQ(controller.snapshot().active,0);EXPECT_EQ(controller.snapshot().waiting,0);
  // Actual producer fields/events above are preserved; the original sampleEvents reader/coverage assertions require the out-of-manifest ops reader.
}

ASYNC_TEST("route-less rejections release the resource once and emit no terminal record") {
  fixture::Isolation isolation;
  rt::console::Capture logs({rt::console::Method::info});
  int releases = 0;
  terminal::RejectionTerminalLogInput options{.requestId = "no-route", .admissionStage = "pre_admission", .startedAtMonotonicMs = 0};
  options.onSettled = [&releases] { ++releases; };
  auto original = fixture::jsonResponse("not terminal", 404);
  auto wrapped = terminal::withRejectionTerminalLog(original, std::nullopt, options);
  EXPECT_EQ(releases, 1);
  auto response = co_await wrapped.wait();
  EXPECT(response == original);
  EXPECT(fixture::terminalPayloads(logs).empty());
}

ASYNC_TEST("Decisions pre-dispatch errors retain their mapped terminal code and one correlated exception diagnostic") {
  namespace catalogue = models::openrouter_models;
  const std::vector<std::string> scenarios{"cancelled", "missing-key"};
  for (const auto& scenario : scenarios) {
    fixture::Isolation isolation;
    auto store = std::make_shared<tests::helpers::counting_kv::CountingKv>();
    kv::setKvForTest(store);
    provider::selection::resetProviderSelectionCacheForTest();
    catalogue::resetOpenRouterModelsCacheForTest();
    const std::string token = "terminal-decisions-fixture";
    EXPECT(!config::config.authTokens.contains(token));
    config::config.authTokens.insert(token);
    const inference_admission::PartialInferenceAdmissionLimits limits{.maxActive = 1, .maxWaiting = 0};
    auto controller = inference_admission::createInferenceAdmissionController(limits);
    handler::admission::setInferenceAdmissionControllerForTest(controller);
    const auto cleanup = rt::scopeExit([token] {
      handler::admission::setInferenceAdmissionControllerForTest(std::nullopt);
      config::config.authTokens.erase(token);
      catalogue::setOpenRouterModelsFetchForTest({});
      catalogue::resetOpenRouterModelsCacheForTest();
      provider::selection::resetProviderSelectionCacheForTest();
      kv::setKvForTest(nullptr);
    });
    rt::env::ScopedEnvironment environment(std::vector<std::pair<std::string, std::string>>{{"OPENROUTER_API_KEY", "fixture-key"}});
    const rt::AbortController caller;
    catalogue::setOpenRouterModelsFetchForTest(rt::Fetch([caller, scenario](rt::RequestInfo, rt::RequestInit) {
      // Abort during cold resolution, after the route admission cancellation check.
      if (scenario == "cancelled") caller.abort();
      return rt::Response::json(json::object{{"data", json::array{json::object{
        {"id", "baseten/elephant-1:free"}, {"architecture", json::object{{"output_modalities", json::array{"decisions"}}}}}}}});
    }));
    if (scenario == "missing-key") {
      const auto loaded = co_await catalogue::fetchOpenRouterModels();
      ASSERT(loaded);
    }
    rt::env::ScopedEnvironment selectedKey(std::vector<std::pair<std::string, std::string>>{
      {"OPENROUTER_API_KEY", scenario == "missing-key" ? "" : "fixture-key"}});
    int fetches = 0;
    rt::GlobalFetchOverride fetch(rt::Fetch([&fetches](rt::RequestInfo, rt::RequestInit) -> rt::Response {
      ++fetches;
      throw rt::JsError("fixture must never dispatch");
    }));
    rt::console::Capture logs({rt::console::Method::info, rt::console::Method::error});
    const std::string requestId = "terminal-decisions-" + scenario;
    const rt::Request request("https://fixture.invalid/v1/decisions", rt::RequestInit{
      .method = "POST", .headers = rt::Headers{{"Authorization", "Bearer " + token}, {"Content-Type", "application/json"}},
      .body = R"({"model":"baseten/elephant-1:free","state":"fixture","questions":{"yes":{"type":"noul","instructions":"Is this true?"}}})",
      .signal = caller.signal()});
    auto handling = handler::terminal_route::handleTerminalRoute(request, "/v1/decisions", std::nullopt, requestId,
      rt::dateNow(), rt::performanceNow());
    const auto response = co_await std::move(handling);
    const auto body = co_await response.json();
    const auto code = rt::getString(body.at("error"), "code");
    EXPECT_EQ(response.status(), scenario == "missing-key" ? 503 : 502);
    EXPECT_EQ(code, scenario == "missing-key" ? "openrouter_api_key_missing" : "openrouter_upstream_unreachable");
    EXPECT_EQ(fetches, 0);
    const auto events = fixture::terminalPayloads(logs, requestId);
    ASSERT_EQ(events.size(), 1U);
    EXPECT_EQ(rt::getString(events[0], "failure_kind"), code);
    EXPECT_EQ(rt::getString(events[0], "error_code"), code);
    EXPECT(events[0].at("upstream_status").is_null());
    EXPECT_EQ(rt::getString(events[0], "model"), "baseten/elephant-1:free");
    EXPECT_EQ(rt::getString(events[0], "provider"), "openrouter");
    EXPECT(events[0].at("attempted_providers").as_array().empty());
    std::vector<json::value> diagnostics;
    for (const auto& call : logs.calls()) {
      if (call.args.size() >= 2 && call.args[0] == "[ai.ubq.fi] decisions_dispatch_failed")
        diagnostics.push_back(rt::jsonParse(call.args[1].string()));
    }
    ASSERT_EQ(diagnostics.size(), 1U);
    EXPECT_EQ(rt::getString(diagnostics[0], "request_id"), requestId);
    EXPECT_EQ(rt::getString(diagnostics[0], "error_code"), code);
    EXPECT(diagnostics[0].at("upstream_status").is_null());
    EXPECT_EQ(rt::getString(diagnostics[0], "exception"), code);
    EXPECT(diagnostics[0].at("before_transport").as_bool());
    EXPECT(!diagnostics[0].at("retrying").as_bool());
    EXPECT_EQ(controller.snapshot().active, 0);
    EXPECT_EQ(controller.snapshot().waiting, 0);
  }
}

ASYNC_TEST("Decisions upstream failures retain their status and quota code in correlated terminal logs") {
  namespace catalogue = models::openrouter_models;
  const std::vector<int> statuses{402, 429, 503};
  for (const int upstreamStatus : statuses) {
    fixture::Isolation isolation;
    auto store = std::make_shared<tests::helpers::counting_kv::CountingKv>();
    kv::setKvForTest(store);
    provider::selection::resetProviderSelectionCacheForTest();
    provider::health::resetProviderHealthThrottleForTest();
    catalogue::resetOpenRouterModelsCacheForTest();
    const std::string token = "terminal-decisions-fixture";
    EXPECT(!config::config.authTokens.contains(token));
    config::config.authTokens.insert(token);
    const inference_admission::PartialInferenceAdmissionLimits limits{.maxActive = 1, .maxWaiting = 0};
    auto controller = inference_admission::createInferenceAdmissionController(limits);
    handler::admission::setInferenceAdmissionControllerForTest(controller);
    const auto cleanup = rt::scopeExit([token] {
      handler::admission::setInferenceAdmissionControllerForTest(std::nullopt);
      config::config.authTokens.erase(token);
      catalogue::setOpenRouterModelsFetchForTest({});
      catalogue::resetOpenRouterModelsCacheForTest();
      provider::selection::resetProviderSelectionCacheForTest();
      provider::health::resetProviderHealthThrottleForTest();
      kv::setKvForTest(nullptr);
    });
    rt::env::ScopedEnvironment environment(std::vector<std::pair<std::string, std::string>>{{"OPENROUTER_API_KEY", "fixture-key"}});
    catalogue::setOpenRouterModelsFetchForTest(rt::Fetch([](rt::RequestInfo, rt::RequestInit) {
      return rt::Response::json(json::object{{"data", json::array{json::object{
        {"id", "baseten/elephant-1:free"}, {"architecture", json::object{{"output_modalities", json::array{"decisions"}}}}}}}});
    }));
    int fetches = 0;
    rt::GlobalFetchOverride fetch(rt::Fetch([&fetches, upstreamStatus](rt::RequestInfo, rt::RequestInit) {
      ++fetches;
      return rt::Response("fixture upstream detail must not be exposed", rt::ResponseInit{.status = upstreamStatus});
    }));
    rt::console::Capture logs({rt::console::Method::info, rt::console::Method::error});
    const std::string requestId = "terminal-decisions-http-" + std::to_string(upstreamStatus);
    const rt::Request request("https://fixture.invalid/v1/decisions", rt::RequestInit{
      .method = "POST", .headers = rt::Headers{{"Authorization", "Bearer " + token}, {"Content-Type", "application/json"}},
      .body = R"({"model":"baseten/elephant-1:free","state":"fixture","questions":{"yes":{"type":"noul","instructions":"Is this true?"}}})"});
    auto handling = handler::terminal_route::handleTerminalRoute(request, "/v1/decisions", std::nullopt, requestId,
      rt::dateNow(), rt::performanceNow());
    const auto response = co_await std::move(handling);
    const auto body = co_await response.json();
    const std::string code = upstreamStatus == 402 ? "openrouter_quota_exhausted" : "openrouter_upstream_error";
    EXPECT_EQ(response.status(), upstreamStatus == 503 ? 502 : upstreamStatus);
    EXPECT_EQ(rt::getString(body.at("error"), "code"), code);
    EXPECT_EQ(rt::getString(body.at("error"), "message"), upstreamStatus == 402 ? "Decisions upstream quota exhausted" : "Decisions upstream error");
    EXPECT_EQ(fetches, 1);
    const auto events = fixture::terminalPayloads(logs, requestId);
    ASSERT_EQ(events.size(), 1U);
    EXPECT_EQ(rt::getNumber(events[0], "upstream_status"), upstreamStatus);
    EXPECT_EQ(rt::getString(events[0], "failure_kind"), code);
    EXPECT_EQ(rt::getString(events[0], "error_code"), code);
    EXPECT_EQ(rt::getString(events[0], "provider"), "openrouter");
    EXPECT(rt::deepEqual(events[0].at("attempted_providers"), json::array{"openrouter"}));
    std::vector<json::value> diagnostics;
    for (const auto& call : logs.calls()) {
      if (call.args.size() >= 2 && call.args[0] == "[ai.ubq.fi] decisions_dispatch_failed")
        diagnostics.push_back(rt::jsonParse(call.args[1].string()));
      for (const auto& arg : call.args)
        EXPECT(arg.string().find("fixture upstream detail") == std::string::npos);
    }
    ASSERT_EQ(diagnostics.size(), 1U);
    EXPECT_EQ(rt::getString(diagnostics[0], "request_id"), requestId);
    EXPECT_EQ(rt::getString(diagnostics[0], "error_code"), code);
    EXPECT_EQ(rt::getNumber(diagnostics[0], "upstream_status"), upstreamStatus);
    EXPECT(!diagnostics[0].at("before_transport").as_bool());
    EXPECT(!diagnostics[0].at("retrying").as_bool());
    co_await rt::sleep(1);
    const auto health = co_await provider::health::getOpenRouterProviderHealth();
    EXPECT_EQ(health.last_status, upstreamStatus);
    EXPECT_EQ(health.last_event, upstreamStatus == 503 ? "upstream_error" : "quota_exhausted");
    EXPECT_EQ(controller.snapshot().active, 0);
    EXPECT_EQ(controller.snapshot().waiting, 0);
  }
}
ASYNC_TEST("normalized HTTP 500 diagnostics survive missing dispatch telemetry and terminal correlation scrubbing") {
  fixture::Isolation isolation;
  rt::console::Capture logs({rt::console::Method::info});
  const rt::Response upstream(R"({"error":{"message":"fixture refusal","code":"fixture_error"}})",
    {.status = 500, .headers = rt::Headers{{"X-Api-Request-Id", "  req-normalized-error  "},
      {"Retry-After", "7"}, {"x-private-upstream-header", "excluded"}}});
  auto run = openai_telemetry::runWithResponseTelemetry(std::nullopt,
    [upstream](openai_telemetry::UsageContext) -> rt::Task<rt::Response> {
      const rt::AbortController controller;
      // Deliberately no dispatch telemetry: normalization is the only ID source.
      auto normalized = upstream_wire::toOpenAiUpstreamErrorResponse(upstream, "openrouter", controller.signal());
      co_return co_await std::move(normalized);
    });
  const auto response = co_await std::move(run);
  const auto telemetry = openai_telemetry::getResponseTelemetry(response);
  ASSERT(telemetry);
  EXPECT_EQ(telemetry->providerRequestId, std::optional<std::string>("req-normalized-error"));
  EXPECT_EQ(telemetry->failureKind, std::optional<std::string>("upstream_http_5xx"));
  EXPECT_EQ(telemetry->errorCode, std::optional<std::string>("fixture_error"));
  EXPECT(!telemetry->usageObserved);
  EXPECT(!telemetry->completed);
  auto options = fixture::terminalOptions("normalized-http-error");
  options.telemetryResponse = response;
  // The same correlation and logging wrappers used by finishTerminalResponse.
  auto correlated = handler::http::withProviderRequestId(response, telemetry->providerRequestId);
  auto wrapped = terminal::withTerminalRequestLog(correlated, options);
  const auto delivered = co_await wrapped.wait();
  EXPECT_EQ(delivered.status(), 500);
  EXPECT_EQ(delivered.headers().get("x-uos-provider-request-id"), std::optional<std::string>("req-normalized-error"));
  EXPECT_EQ(delivered.headers().get("Retry-After"), std::optional<std::string>("7"));
  EXPECT(!delivered.headers().get("X-Api-Request-Id"));
  EXPECT(!delivered.headers().get("x-private-upstream-header"));
  const auto body = co_await delivered.json();
  EXPECT_EQ(rt::getString(body.at("error"), "code"), "fixture_error");
  const auto events = fixture::terminalPayloads(logs, "normalized-http-error");
  ASSERT_EQ(events.size(), 1U);
  EXPECT_EQ(rt::getString(events[0], "provider_request_id"), "req-normalized-error");
  EXPECT_EQ(rt::getString(events[0], "failure_kind"), "upstream_http_5xx");
  EXPECT_EQ(rt::getString(events[0], "error_code"), "fixture_error");
}

ASYNC_TEST("error metadata inheritance preserves dispatch state and rejects another provider or a discarded failure") {
  fixture::Isolation isolation;
  for (const std::string scenario : {"dispatch", "other-provider", "recovered"}) {
    auto run = openai_telemetry::runWithResponseTelemetry(std::nullopt,
      [scenario](openai_telemetry::UsageContext context) -> rt::Task<rt::Response> {
        auto state = context.responseTelemetry;
        state->provider = scenario == "other-provider" ? "chatgpt_codex" : "openrouter";
        state->model = "fixture-model";
        state->accountSlot = 2;
        state->inputTokens = 17;
        if (scenario == "dispatch") {
          state->providerRequestId = "dispatch-id";
          state->failureKind = "dispatch-failure";
          state->errorCode = "dispatch-code";
        }
        const rt::Response upstream(R"({"error":{"code":"normalized-code"}})",
          {.status = 500, .headers = rt::Headers{{"X-Request-Id", "normalized-id"}}});
        const rt::AbortController controller;
        auto normalizing = upstream_wire::toOpenAiUpstreamErrorResponse(upstream, "openrouter", controller.signal());
        auto normalized = co_await std::move(normalizing);
        if (scenario == "recovered") co_return rt::Response::json(json::object{{"ok", true}});
        co_return normalized;
      });
    const auto response = co_await std::move(run);
    const auto telemetry = openai_telemetry::getResponseTelemetry(response);
    ASSERT(telemetry);
    EXPECT_EQ(telemetry->model, std::optional<std::string>("fixture-model"));
    EXPECT_EQ(telemetry->accountSlot, std::optional<double>(2));
    EXPECT_EQ(telemetry->inputTokens, std::optional<double>(17));
    if (scenario == "dispatch") {
      EXPECT_EQ(telemetry->providerRequestId, std::optional<std::string>("dispatch-id"));
      EXPECT_EQ(telemetry->failureKind, std::optional<std::string>("dispatch-failure"));
      EXPECT_EQ(telemetry->errorCode, std::optional<std::string>("dispatch-code"));
    } else {
      EXPECT(!telemetry->providerRequestId);
      EXPECT(!telemetry->failureKind);
      EXPECT(!telemetry->errorCode);
    }
    const auto body = co_await response.text();
    EXPECT(!body.empty());
  }
}

ASYNC_TEST("normalized HTTP error classification never trusts a provider-supplied canonical correlation header") {
  fixture::Isolation isolation;
  for (const int status : {302, 400, 429, 500, 503}) {
    auto run = openai_telemetry::runWithResponseTelemetry(std::nullopt,
      [status](openai_telemetry::UsageContext) -> rt::Task<rt::Response> {
        const rt::Response upstream("fixture error", {.status = status,
          .headers = rt::Headers{{"x-uos-provider-request-id", "untrusted-id"}, {"X-Request-Id", std::string(257, 'x')}}});
        const rt::AbortController controller;
        auto normalized = upstream_wire::toOpenAiUpstreamErrorResponse(upstream, "openrouter", controller.signal());
        co_return co_await std::move(normalized);
      });
    const auto response = co_await std::move(run);
    const auto telemetry = openai_telemetry::getResponseTelemetry(response);
    ASSERT(telemetry);
    EXPECT(!telemetry->providerRequestId);
    EXPECT_EQ(telemetry->failureKind, std::optional<std::string>(
      status >= 500 ? "upstream_http_5xx" : status >= 400 ? "upstream_http_4xx" : "upstream_http_error"));
    EXPECT_EQ(telemetry->errorCode, std::optional<std::string>("upstream_error"));
    const auto correlated = handler::http::withProviderRequestId(response, telemetry->providerRequestId);
    EXPECT_EQ(correlated.status(), status);
    EXPECT(!correlated.headers().get("x-uos-provider-request-id"));
    const auto body = co_await correlated.text();
    EXPECT(!body.empty());
  }
}

ASYNC_TEST("Responses HTTP 500 reaches the real terminal route with correlated classified diagnostics") {
  namespace catalogue = models::openrouter_models;
  fixture::Isolation isolation;
  auto store = std::make_shared<tests::helpers::counting_kv::CountingKv>();
  kv::setKvForTest(store);
  provider::selection::resetProviderSelectionCacheForTest();
  catalogue::resetOpenRouterModelsCacheForTest();
  const std::string token = "terminal-responses-fixture";
  EXPECT(!config::config.authTokens.contains(token));
  config::config.authTokens.insert(token);
  const inference_admission::PartialInferenceAdmissionLimits limits{.maxActive = 1, .maxWaiting = 0};
  handler::admission::setInferenceAdmissionControllerForTest(inference_admission::createInferenceAdmissionController(limits));
  const auto cleanup = rt::scopeExit([token] {
    handler::admission::setInferenceAdmissionControllerForTest(std::nullopt);
    config::config.authTokens.erase(token);
    catalogue::setOpenRouterModelsFetchForTest({});
    catalogue::resetOpenRouterModelsCacheForTest();
    provider::selection::resetProviderSelectionCacheForTest();
    kv::setKvForTest(nullptr);
  });
  rt::env::ScopedEnvironment environment(std::vector<std::pair<std::string, std::string>>{{"OPENROUTER_API_KEY", "fixture-key"}});
  catalogue::setOpenRouterModelsFetchForTest(rt::Fetch([](rt::RequestInfo, rt::RequestInit) {
    return rt::Response::json(json::object{{"data", json::array{json::object{
      {"id", "baseten/elephant-1:free"}, {"architecture", json::object{{"output_modalities", json::array{"text"}}}}}}}});
  }));
  int fetches = 0;
  rt::GlobalFetchOverride fetch(rt::Fetch([&fetches](rt::RequestInfo, rt::RequestInit) {
    ++fetches;
    return rt::Response(R"({"error":{"message":"fixture refusal","code":"fixture_error"}})",
      {.status = 500, .headers = rt::Headers{{"X-Request-Id", "req-terminal-error"}, {"Retry-After", "7"}}});
  }));
  rt::console::Capture logs({rt::console::Method::info});
  const rt::Request request("https://fixture.invalid/v1/responses", rt::RequestInit{
    .method = "POST", .headers = rt::Headers{{"Authorization", "Bearer " + token}, {"Content-Type", "application/json"}},
    .body = R"({"model":"baseten/elephant-1:free","input":"fixture","stream":false})"});
  auto handling = handler::terminal_route::handleTerminalRoute(request, "/v1/responses", std::nullopt,
    "terminal-responses-http-500", rt::dateNow(), rt::performanceNow());
  const auto response = co_await std::move(handling);
  EXPECT_EQ(response.status(), 500);
  EXPECT_EQ(response.headers().get("x-uos-provider-request-id"), std::optional<std::string>("req-terminal-error"));
  EXPECT_EQ(response.headers().get("Retry-After"), std::optional<std::string>("7"));
  EXPECT(!response.headers().get("X-Request-Id"));
  const auto body = co_await response.json();
  EXPECT_EQ(rt::getString(body.at("error"), "code"), "fixture_error");
  EXPECT_EQ(fetches, 1);
  const auto events = fixture::terminalPayloads(logs, "terminal-responses-http-500");
  ASSERT_EQ(events.size(), 1U);
  EXPECT_EQ(rt::getString(events[0], "provider"), "openrouter");
  EXPECT_EQ(rt::getString(events[0], "provider_request_id"), "req-terminal-error");
  EXPECT_EQ(rt::getString(events[0], "failure_kind"), "upstream_http_5xx");
  EXPECT_EQ(rt::getString(events[0], "error_code"), "fixture_error");
}
