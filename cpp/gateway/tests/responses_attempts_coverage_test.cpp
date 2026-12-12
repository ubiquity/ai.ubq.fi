// Links: tests/responses_attempts_coverage_test.cpp src/lib/jev_compaction/codex_items.cpp src/lib/jev_compaction/compact.cpp src/lib/jev_compaction/request.cpp src/lib/jev_compaction/state.cpp src/api_key_policy.cpp src/api_keys.cpp src/auth/relay.cpp src/authority/native_api_key_policy.cpp src/authority/native_api_key.cpp src/authority/native_codex_429.cpp src/authority/native_codex_capacity.cpp src/authority/native_codex_contracts.cpp src/authority/native_codex_evaluation.cpp src/authority/native_codex_mutations.cpp src/authority/native_codex.cpp src/authority/native_paid_policy.cpp src/authority/native_paid.cpp src/bounded_response_body.cpp src/cache/prompt_analytics_core.cpp src/cache/prompt_analytics_queue.cpp src/cache/prompt_analytics_read.cpp src/cache/prompt_analytics.cpp src/cache/telemetry_gate.cpp src/chat/stream_translation.cpp src/codex/account_routing.cpp src/codex/auth_refresh.cpp src/codex/auth.cpp src/codex/banked_reset_claim.cpp src/codex/banked_reset_pool.cpp src/codex/banked_reset_provider.cpp src/codex/banked_reset_submission.cpp src/codex/banked_reset.cpp src/codex/capacity_routing.cpp src/codex/dispatch.cpp src/codex/experiment.cpp src/codex/external_auth.cpp src/codex/index.cpp src/codex/native_auth_transport.cpp src/codex/native_auth.cpp src/codex/overage_settings.cpp src/codex/rate_limit_429.cpp src/codex/reset_settings.cpp src/codex/responses_error.cpp src/codex/responses_operations.cpp src/codex/responses_runners.cpp src/codex/responses_state.cpp src/codex/routing_evaluation.cpp src/codex/routing_mutations.cpp src/codex/routing_serial.cpp src/codex/routing_state.cpp src/config.cpp src/debug_routing.cpp src/deepseek/chat_projection.cpp src/deepseek/context_admission_failure.cpp src/deepseek/flash_aliases.cpp src/deepseek/forwarded_payload_policy.cpp src/deepseek/handlers.cpp src/deepseek/index.cpp src/deepseek/responses_payload.cpp src/deepseek/responses_stream.cpp src/deepseek/responses.cpp src/deepseek/stream.cpp src/deepseek/waterfall_handler.cpp src/deepseek/waterfall.cpp src/defaults.cpp src/http.cpp src/inference_deadline.cpp src/input_normalization.cpp src/kv.cpp src/metered_quota.cpp src/models/codex_models_availability.cpp src/models/codex_models_fetch.cpp src/models/codex_models.cpp src/models/metadata.cpp src/models/openrouter_models.cpp src/openai_schema.cpp src/openai_telemetry.cpp src/openai.cpp src/optional_telemetry_queue.cpp src/paid_fallback/claude_code_route.cpp src/paid_fallback/health.cpp src/paid_fallback/index.cpp src/paid_fallback/ledger_admission.cpp src/paid_fallback/ledger_backfill.cpp src/paid_fallback/ledger_settlement.cpp src/paid_fallback/ledger_state.cpp src/paid_fallback/ledger_stats.cpp src/paid_fallback/removed_provider.cpp src/paid_fallback/rollups.cpp src/paid_fallback/routing.cpp src/provider/anthropic_chat_responses.cpp src/provider/anthropic_chat_stream.cpp src/provider/anthropic_replay.cpp src/provider/anthropic_response_wire.cpp src/provider/anthropic_responses.cpp src/provider/capacity_analytics.cpp src/provider/capacity_contract.cpp src/provider/capacity_events.cpp src/provider/capacity_history.cpp src/provider/capacity_parse.cpp src/provider/capacity_rollups.cpp src/provider/capacity.cpp src/provider/cerebras_handlers.cpp src/provider/cerebras_rate_limits.cpp src/provider/cerebras_responses.cpp src/provider/cerebras.cpp src/provider/claude_capacity_history.cpp src/provider/claude_capacity_rollups.cpp src/provider/claude_code_access.cpp src/provider/claude_code_accounts.cpp src/provider/claude_code_credentials.cpp src/provider/claude_code_models.cpp src/provider/claude_code_quota.cpp src/provider/claude_code_usage_schema.cpp src/provider/claude_code.cpp src/provider/health.cpp src/provider/lithos_handlers.cpp src/provider/lithos_models.cpp src/provider/lithos_rate_limits.cpp src/provider/lithos_streams.cpp src/provider/lithos.cpp src/provider/metered.cpp src/provider/openrouter_handlers.cpp src/provider/openrouter_request_controls.cpp src/provider/openrouter_streams.cpp src/provider/openrouter_web_tools.cpp src/provider/openrouter.cpp src/provider/presentation.cpp src/provider/removed_provider_circuit.cpp src/provider/removed_provider_telemetry.cpp src/provider/selection.cpp src/provider/stream_relay.cpp src/provider/surplus_claude_chat_request.cpp src/provider/surplus_claude_request.cpp src/provider/surplus.cpp src/recent_model_context.cpp src/release.cpp src/request_policy.cpp src/request.cpp src/responses_attempts.cpp src/responses_buffered.cpp src/responses_failover_stream.cpp src/responses_handler.cpp src/responses_native_headers.cpp src/responses_request.cpp src/responses_stream.cpp src/runtime_config.cpp src/runtime/http_body.cpp src/runtime/http_early_sse.cpp src/runtime/http_tasks.cpp src/runtime/http_upgrade.cpp src/runtime/http.cpp src/runtime/websocket.cpp src/sentinel/upstream_capture.cpp src/storage/key_compatibility.cpp src/storage/kv.cpp src/storage/native_kv.cpp src/storage/sqlite_readonly.cpp src/storage/value_compatibility.cpp src/upstream_wire.cpp src/utils.cpp src/types.cpp src/authority/native_paid_contracts.cpp src/lib/jev_compaction/types.cpp
// src/provider/gemini.cpp src/admin/gemini_quota.cpp
// Port of tests/responses-attempts-coverage.test.ts.
#include "uos/responses_attempts.hpp"
#include "uos/responses_buffered.hpp"
#include "uos/inference_deadline.hpp"
#include "uos/config.hpp"
#include "uos/rt/env.hpp"
#include "uos/rt/json.hpp"
#include "uos/rt/test_async.hpp"
namespace {
  namespace rt = uos::rt; namespace json = uos::json; namespace a = uos::responses_attempts;
  std::string sse(const std::vector<json::object>& frames) { std::string out; for (const auto& frame : frames) out += "data: " + rt::jsonStringify(frame) + "\n\n"; return out; }
  json::object completedFrame(const std::string& id) { return {{"type", "response.completed"}, {"response", json::object{{"id", id}, {"usage", json::object{{"input_tokens", 5}, {"output_tokens", 1}, {"total_tokens", 6}}}}}}; }
  json::object createdFrame(const std::string& id) { return {{"type", "response.created"}, {"response", json::object{{"id", id}}}}; }
  json::object deltaFrame() { return {{"type", "response.output_text.delta"}, {"item_id", "msg_1"}, {"content_index", 0}, {"delta", "hi"}}; }
  rt::Response sseResponse(const std::string& body) { return rt::Response(body, {.headers = rt::Headers{{"Content-Type", "text/event-stream"}}}); }
  struct Failure { std::string trigger; int status; json::object error; rt::Nullable<uos::responses_stream::ResponsesStreamEvent> terminal; };
  rt::Task<Failure> attemptError(rt::Response response, a::PrepareResponsesAttemptOptions options = {}) {
    rt::AbortController controller; auto deadline = uos::inference_deadline::createStreamFirstEventDeadline(controller.signal(), 5000);
    const std::string provider = "chatgpt_codex"; const std::vector<std::string> warnings{"w1"};
    auto task = a::prepareResponsesAttempt(response, provider, deadline, controller.signal(), warnings, options); const auto result = co_await std::move(task);
    ASSERT(std::holds_alternative<a::ResponsesAttemptResultFailed>(result)); const auto failed = std::get<a::ResponsesAttemptResultFailed>(result).attempt;
    auto read = failed.response.json(); const auto body = co_await std::move(read); ASSERT(rt::getObject(body, "error"));
    co_return Failure{failed.trigger, failed.response.status(), *rt::getObject(body, "error"), failed.terminal};
  }
}
TEST("responses attempts: eligibility and trigger classification cover the documented vocabulary") {
  EXPECT(a::isEligibleResponsesAttemptStatus(rt::Response(nullptr, {.status = 500}))); EXPECT(a::isEligibleResponsesAttemptStatus(rt::Response(nullptr, {.status = 599}))); EXPECT(!a::isEligibleResponsesAttemptStatus(rt::Response(nullptr, {.status = 404})));
  const std::vector<std::pair<std::string, std::string>> pairs{{"http_4xx", "upstream_http_4xx"}, {"http_5xx", "upstream_http_5xx"}, {"http_error", "upstream_http_error"}, {"premature_eof", "premature_eof"}, {"malformed_event", "malformed_event"}, {"event_too_large", "event_too_large"}, {"semantic_timeout", "inactivity_timeout"}, {"empty_upstream_completion", "empty_upstream_completion"}, {"read_error", "read_error"}, {"missing_body", "read_error"}};
  for (const auto& [trigger, kind] : pairs) { EXPECT_EQ(a::failureKindForResponsesAttemptTrigger(trigger), std::optional(kind)); } EXPECT(!a::failureKindForResponsesAttemptTrigger("not_a_trigger"));
}
TEST("responses attempts: failure terminal types follow the trigger and both signals") {
  rt::AbortController open;
  const std::vector<std::pair<std::string, std::string>> pairs{{"semantic_timeout", "deadline"}, {"read_error", "error"}, {"premature_eof", "eof"}, {"terminal_failure", "response.failed"}, {"empty_upstream_completion", "response.failed"}};
  for (const auto& [trigger, type] : pairs) EXPECT_EQ(a::responseFailureTerminalType(trigger, open.signal(), open.signal()), type);
  rt::AbortController aborted; aborted.abort(rt::makeReason(rt::JsError("cancelled")));
  EXPECT_EQ(a::responseFailureTerminalType("read_error", open.signal(), aborted.signal()), "cancelled"); EXPECT_EQ(a::responseFailureTerminalType("read_error", aborted.signal(), open.signal()), "deadline");
  rt::AbortController timed; timed.abort(rt::makeReason(rt::DOMException("deadline", "TimeoutError"))); EXPECT_EQ(a::responseFailureTerminalType("read_error", timed.signal(), open.signal()), "deadline");
}
ASYNC_TEST("responses attempts: a non-2xx upstream is classified by status and normalized for the client") {
  const auto serverResponse = rt::Response::json(json::object{{"error", json::object{{"message", "upstream exploded"}, {"code", "boom"}}}}, {.status = 503});
  auto serverTask = attemptError(serverResponse); const auto server = co_await std::move(serverTask); EXPECT_EQ(server.trigger, "http_5xx"); EXPECT_EQ(server.status, 503); EXPECT_EQ(rt::getString(server.error, "message").value(), "upstream exploded"); EXPECT_EQ(rt::getString(server.error, "code").value(), "boom");
  const auto clientResponse = rt::Response::json(json::object{{"error", json::object{{"message", "bad model"}}}}, {.status = 400}); auto clientTask = attemptError(clientResponse); const auto client = co_await std::move(clientTask); EXPECT_EQ(client.trigger, "http_4xx"); EXPECT_EQ(client.status, 400); EXPECT_EQ(rt::getString(client.error, "code").value(), "upstream_error");
  const auto redirectResponse = rt::Response("", {.status = 302}); auto redirectTask = attemptError(redirectResponse); const auto redirect = co_await std::move(redirectTask); EXPECT_EQ(redirect.trigger, "http_error"); EXPECT_EQ(redirect.status, 302);
}
ASYNC_TEST("responses attempts: an upstream without a body fails closed as missing_body") {
  const auto response = rt::Response(nullptr, {.status = 200}); auto task = attemptError(response); const auto failed = co_await std::move(task);
  EXPECT_EQ(failed.trigger, "missing_body"); EXPECT_EQ(failed.status, 502); EXPECT_EQ(rt::getString(failed.error, "message").value(), "Upstream response missing body."); EXPECT_EQ(rt::getString(failed.error, "code").value(), "server_error");
}
ASYNC_TEST("responses attempts: a terminal completion without semantic output is an empty upstream completion") {
  const auto response = sseResponse(sse({completedFrame("resp_empty")})); auto task = attemptError(response); const auto failed = co_await std::move(task);
  EXPECT_EQ(failed.trigger, "empty_upstream_completion"); EXPECT_EQ(failed.status, 502); EXPECT_EQ(rt::getString(failed.error, "code").value(), "empty_upstream_completion"); EXPECT_EQ(rt::getString(failed.error, "message").value(), "The upstream completed without visible output."); ASSERT(failed.terminal.hasValue()); EXPECT_EQ(failed.terminal->type, "response.completed");
}
ASYNC_TEST("responses attempts: a failed terminal is rejected when the route asks for it") {
  const auto body = sse({json::object{{"type", "response.failed"}, {"response", json::object{{"id", "resp_failed"}}}}});
  const auto first = sseResponse(body); a::PrepareResponsesAttemptOptions reject; reject.rejectFailedTerminal = true;
  auto firstTask = attemptError(first, reject); const auto rejected = co_await std::move(firstTask); EXPECT_EQ(rejected.trigger, "read_error"); EXPECT(rejected.terminal.isNull());
  const auto second = sseResponse(body); a::PrepareResponsesAttemptOptions pre; pre.rejectPresemanticFailureTerminal = true; auto secondTask = attemptError(second, pre); const auto presemantic = co_await std::move(secondTask); EXPECT_EQ(presemantic.trigger, "terminal_failure"); EXPECT_EQ(presemantic.status, 502);
  rt::AbortController controller; auto deadline = uos::inference_deadline::createStreamFirstEventDeadline(controller.signal(), 5000); const auto third = sseResponse(body); const std::vector<std::string> warnings; const std::string provider = "chatgpt_codex";
  auto acceptedTask = a::prepareResponsesAttempt(third, provider, deadline, controller.signal(), warnings); const auto accepted = co_await std::move(acceptedTask); ASSERT(std::holds_alternative<a::ResponsesAttemptResultReady>(accepted)); EXPECT_EQ(std::get<a::ResponsesAttemptResultReady>(accepted).attempt.prepared.terminal->type, "response.failed");
}
ASYNC_TEST("responses attempts: a semantic stream is prepared with its discovered identity") {
  rt::AbortController controller; auto deadline = uos::inference_deadline::createStreamFirstEventDeadline(controller.signal(), 5000);
  const auto response = sseResponse(sse({createdFrame("resp_ready"), deltaFrame(), completedFrame("resp_ready")})); const std::vector<std::string> warnings; const std::string provider = "surplus";
  auto task = a::prepareResponsesAttempt(response, provider, deadline, controller.signal(), warnings); const auto result = co_await std::move(task); ASSERT(std::holds_alternative<a::ResponsesAttemptResultReady>(result)); const auto& ready = std::get<a::ResponsesAttemptResultReady>(result).attempt;
  EXPECT_EQ(ready.provider, "surplus"); EXPECT_EQ(ready.responseId, std::optional<std::string>("resp_ready")); EXPECT(!ready.selectedModel); EXPECT(!ready.taskType);
  std::vector<std::string> types; for (const auto& event : ready.prepared.buffered) types.push_back(event.type); EXPECT_EQ(types, (std::vector<std::string>{"response.created", "response.output_text.delta"})); EXPECT(static_cast<bool>(ready.clearDeadline));
  co_await ready.prepared.iterator.return_();
}
ASYNC_TEST("Responses buffered errors preserve flat and nested upstream failure details") {
  struct ErrorCase {
    json::object event;
    std::string code;
    std::string message;
  };
  const std::vector<ErrorCase> cases{
      {json::object{{"type", "error"},
                    {"code", "fixture_overloaded"},
                    {"message", "Fixture temporarily unavailable."},
                    {"param", nullptr}},
       "fixture_overloaded", "Fixture temporarily unavailable."},
      {json::object{
           {"type", "error"},
           {"error", json::object{{"code", "fixture_overloaded"}, {"message", "Fixture temporarily unavailable."}}},
           {"code", "ignored_outer_code"},
           {"message", "Ignored outer message."},
           {"param", nullptr}},
       "fixture_overloaded", "Fixture temporarily unavailable."},
      {json::object{{"type", "error"}, {"error", json::object{}}}, "server_error",
       "Upstream Responses stream ended unexpectedly."},
      {json::object{{"type", "error"}, {"error", json::object{{"code", 42}, {"message", false}}}}, "server_error",
       "Upstream Responses stream ended unexpectedly."},
  };
  for (const auto &test : cases) {
    for (const bool afterProgress : {false, true}) {
      std::vector<json::object> events{createdFrame("resp_error")};
      if (afterProgress)
        events.push_back(deltaFrame());
      events.push_back(test.event);
      const auto response = sseResponse(sse(events));
      rt::AbortController controller;
      auto deadline = uos::inference_deadline::createStreamFirstEventDeadline(controller.signal(), 5000);
      const std::string provider = "chatgpt_codex";
      const std::vector<std::string> warnings;
      auto prepare = a::prepareResponsesAttempt(response, provider, deadline, controller.signal(), warnings);
      const auto result = co_await std::move(prepare);
      ASSERT(std::holds_alternative<a::ResponsesAttemptResultReady>(result));
      int terminals = 0;
      int failures = 0;
      uos::responses_buffered::BufferedResponsesOptions options;
      options.onTerminal = [&terminals](const uos::responses_stream::ResponsesStreamEvent &event) {
        EXPECT_EQ(event.type, "error");
        ++terminals;
      };
      options.onFailure = [&failures](const rt::Reason &,
                                      const uos::responses_failover_stream::OwnedResponsesStreamFailureDetails *)
          -> std::optional<rt::Response> {
        ++failures;
        return std::nullopt;
      };
      auto collect = uos::responses_buffered::collectBufferedResponses(
          std::get<a::ResponsesAttemptResultReady>(result).attempt, options);
      const auto output = co_await std::move(collect);
      EXPECT_EQ(output.status(), 502);
      EXPECT_EQ(output.headers().get("x-uos-upstream"), std::optional<std::string>(provider));
      auto read = output.json();
      const auto body = co_await std::move(read);
      const auto *error = rt::getObject(body, "error");
      ASSERT(error);
      EXPECT_EQ(rt::getString(*error, "code"), std::optional<std::string_view>(test.code));
      EXPECT_EQ(rt::getString(*error, "message"), std::optional<std::string_view>(test.message));
      EXPECT_EQ(terminals, 1);
      EXPECT_EQ(failures, 0);
    }
  }
}
ASYNC_TEST("responses attempts: malformed SSE JSON fails the attempt as a malformed event") {
  const auto response = sseResponse("data: {not json}\n\n"); auto task = attemptError(response); const auto failed = co_await std::move(task); EXPECT_EQ(failed.trigger, "malformed_event"); EXPECT_EQ(failed.status, 502);
}
ASYNC_TEST("responses attempts: an eligible-model route rejects a stream without a created event or identity") {
  const json::object terminal{{"type", "response.failed"}, {"response", json::object{{"id", "resp_1"}}}}; a::PrepareResponsesAttemptOptions options; options.requireEligibleModel = true;
  const auto first = sseResponse(sse({terminal})); auto task1 = attemptError(first, options); const auto withoutCreated = co_await std::move(task1); EXPECT_EQ(withoutCreated.trigger, "malformed_event"); EXPECT_EQ(withoutCreated.status, 502);
  const auto second = sseResponse(sse({json::object{{"type", "response.created"}, {"response", json::object{}}}, json::object{{"type", "response.failed"}, {"response", json::object{}}}})); auto task2 = attemptError(second, options); const auto withoutId = co_await std::move(task2); EXPECT_EQ(withoutId.trigger, "malformed_event");
  const auto third = sseResponse(sse({createdFrame("resp_1"), terminal})); auto task3 = attemptError(third, options); const auto withoutModel = co_await std::move(task3); EXPECT_EQ(withoutModel.trigger, "invalid_model"); EXPECT_EQ(withoutModel.status, 502);
}
ASYNC_TEST("responses attempts: the deadline is cleared once an attempt settles") {
  rt::AbortController controller; auto deadline = uos::inference_deadline::createStreamFirstEventDeadline(controller.signal(), 5000);
  const auto response = sseResponse(sse({createdFrame("resp_clear"), completedFrame("resp_clear")})); const std::vector<std::string> warnings; const std::string provider = "chatgpt_codex";
  auto task = a::prepareResponsesAttempt(response, provider, deadline, controller.signal(), warnings); (void)co_await std::move(task); EXPECT(!controller.signal().aborted()); EXPECT(!deadline.signal.aborted());
}
ASYNC_TEST("responses attempts: an aborted request signal rethrows the caller's reason") {
  rt::AbortController controller; auto deadline = uos::inference_deadline::createStreamFirstEventDeadline(controller.signal(), 5000); const auto reason = rt::makeReason(rt::JsError("client went away")); controller.abort(reason);
  const auto response = sseResponse(sse({completedFrame("resp_abort")})); const std::vector<std::string> warnings; const std::string provider = "chatgpt_codex";
  auto task = a::prepareResponsesAttempt(response, provider, deadline, controller.signal(), warnings); rt::Reason actual; try { (void)co_await std::move(task); } catch (...) { actual = std::current_exception(); } EXPECT(actual == reason);
}

#include "uos/responses_native_headers.hpp"
#include "uos/runtime/http_early_sse.hpp"
#include "uos/rt/crypto.hpp"
#include "uos/rt/string.hpp"
namespace {
  const char* differentialVectors = R"C2DIFF([{"kind":"buffered","name":"text-done-conflict","events":[{"type":"response.created","response":{"id":"resp_diff"}},{"type":"response.output_text.delta","delta":"é😀","item_id":"msg_diff","content_index":0},{"type":"response.output_text.done","text":"conflict","item_id":"msg_diff","content_index":0},{"type":"response.completed","response":{"id":"resp_diff","status":"completed","output":[]}}],"status":200,"headers":{"content-type":"application/json","x-uos-upstream":"chatgpt_codex"},"body":{"id":"resp_diff","status":"completed","output":[{"id":"msg_00000000000040008000000000000000","type":"message","status":"completed","role":"assistant","content":[{"type":"output_text","text":"é😀","annotations":[]}]}]}},{"kind":"buffered","name":"text-done-extension","events":[{"type":"response.created","response":{"id":"resp_diff"}},{"type":"response.output_text.delta","delta":"prefix","item_id":"msg_diff","content_index":0},{"type":"response.output_text.done","text":"prefix complete","item_id":"msg_diff","content_index":0},{"type":"response.completed","response":{"id":"resp_diff","status":"completed","output":[]}}],"status":200,"headers":{"content-type":"application/json","x-uos-upstream":"chatgpt_codex"},"body":{"id":"resp_diff","status":"completed","output":[{"id":"msg_00000000000040008000000000000000","type":"message","status":"completed","role":"assistant","content":[{"type":"output_text","text":"prefix complete","annotations":[]}]}]}},{"kind":"buffered","name":"object-index","events":[{"type":"response.created","response":{"id":"resp_diff"}},{"type":"response.output_text.delta","delta":"one","item_id":null,"content_index":[0],"output_index":{"a":1}},{"type":"response.output_text.delta","delta":"two","item_id":null,"content_index":true,"output_index":{"b":2}},{"type":"response.completed","response":{"id":"resp_diff","status":"completed","output":[]}}],"status":200,"headers":{"content-type":"application/json","x-uos-upstream":"chatgpt_codex"},"body":{"id":"resp_diff","status":"completed","output":[{"id":"msg_00000000000040008000000000000000","type":"message","status":"completed","role":"assistant","content":[{"type":"output_text","text":"onetwo","annotations":[]}]}]}},{"kind":"buffered","name":"items-and-terminal-dedup","events":[{"type":"response.created","response":{"id":"resp_diff"}},{"type":"response.output_text.delta","delta":"go","item_id":"msg_diff","content_index":0},{"type":"response.output_item.done","item":{"type":"function_call","id":"fc_1","name":"lookup","arguments":"{}","call_id":"call_1"}},{"type":"response.completed","response":{"id":"resp_diff","status":"completed","output":[{"type":"function_call","id":"fc_1","name":"lookup","arguments":"{}","call_id":"call_1"}]}}],"status":200,"headers":{"content-type":"application/json","x-uos-upstream":"chatgpt_codex"},"body":{"id":"resp_diff","status":"completed","output":[{"type":"function_call","id":"fc_1","name":"lookup","arguments":"{}","call_id":"call_1"},{"id":"msg_00000000000040008000000000000000","type":"message","status":"completed","role":"assistant","content":[{"type":"output_text","text":"go","annotations":[]}]}]}},{"kind":"buffered","name":"refusal","events":[{"type":"response.created","response":{"id":"resp_diff"}},{"type":"response.refusal.delta","delta":"no"},{"type":"response.refusal.done","refusal":"no thanks"},{"type":"response.completed","response":{"id":"resp_diff","status":"completed","output":[]}}],"status":200,"headers":{"content-type":"application/json","x-uos-upstream":"chatgpt_codex"},"body":{"id":"resp_diff","status":"completed","output":[{"id":"msg_00000000000040008000000000000000","type":"message","status":"completed","role":"assistant","content":[{"type":"refusal","refusal":"no"}]}]}},{"kind":"buffered","name":"identity-change","events":[{"type":"response.created","response":{"id":"resp_diff"}},{"type":"response.output_text.delta","delta":"hi","item_id":"msg_diff","content_index":0},{"type":"response.completed","response":{"id":"different","output":[]}}],"status":502,"headers":{"content-type":"application/json","x-uos-upstream":"chatgpt_codex"},"body":{"error":{"message":"Upstream Responses stream ended unexpectedly.","type":"invalid_request_error","code":"server_error"}}},{"kind":"buffered","name":"array-item","events":[{"type":"response.created","response":{"id":"resp_diff"}},{"type":"response.output_text.delta","delta":"go","item_id":"msg_diff","content_index":0},{"type":"response.output_item.done","item":["kept"]},{"type":"response.completed","response":{"id":"resp_diff","status":"completed","output":[]}}],"status":200,"headers":{"content-type":"application/json","x-uos-upstream":"chatgpt_codex"},"body":{"id":"resp_diff","status":"completed","output":[["kept"],{"id":"msg_00000000000040008000000000000000","type":"message","status":"completed","role":"assistant","content":[{"type":"output_text","text":"go","annotations":[]}]}]}},{"kind":"buffered","name":"error-terminal","events":[{"type":"response.created","response":{"id":"resp_diff"}},{"type":"error","code":"fixture","message":"failed"}],"status":502,"headers":{"content-type":"application/json","x-uos-upstream":"chatgpt_codex"},"body":{"error":{"message":"Upstream Responses stream ended unexpectedly.","type":"invalid_request_error","code":"server_error"}}},{"kind":"native","name":"late-json","status":200,"body":"{\"error\":{\"code\":\"fixture\",\"message\":\"fixture failure\",\"type\":\"server_error\"}}","headers":{"retry-after":"5","x-private-fixture":"excluded"},"wire":"event: response.created\ndata: {\"type\":\"response.created\",\"sequence_number\":0,\"response\":{\"id\":\"resp_00000000000040008000000000000000\",\"object\":\"response\",\"created_at\":1780000000,\"status\":\"in_progress\",\"error\":null,\"output\":[],\"usage\":null}}\n\nevent: response.failed\ndata: {\"type\":\"response.failed\",\"sequence_number\":1,\"response\":{\"id\":\"resp_00000000000040008000000000000000\",\"object\":\"response\",\"created_at\":1780000000,\"status\":\"failed\",\"error\":{\"code\":\"fixture\",\"message\":\"fixture failure\"},\"output\":[],\"usage\":null}}\n\n","original":{"status":503,"headers":{"retry-after":"5"},"headers_truncated":false,"error":{"code":"fixture","message":"fixture failure","type":"server_error"},"body_complete":true},"commits":1,"dispatches":1,"telemetry":{"completed":false,"semanticOutputObserved":false,"stream":true,"streamTerminalType":"response.failed","failureKind":"fixture","syntheticTerminalType":"response.failed","responseCreatedObserved":true}},{"kind":"native","name":"late-invalid-json","status":200,"body":"not json","headers":{"retry-after":"9"},"wire":"event: response.created\ndata: {\"type\":\"response.created\",\"sequence_number\":0,\"response\":{\"id\":\"resp_00000000000040008000000000000000\",\"object\":\"response\",\"created_at\":1780000000,\"status\":\"in_progress\",\"error\":null,\"output\":[],\"usage\":null}}\n\nevent: response.failed\ndata: {\"type\":\"response.failed\",\"sequence_number\":1,\"response\":{\"id\":\"resp_00000000000040008000000000000000\",\"object\":\"response\",\"created_at\":1780000000,\"status\":\"failed\",\"error\":{\"code\":\"server_error\",\"message\":\"not json\"},\"output\":[],\"usage\":null}}\n\n","original":{"status":429,"headers":{"retry-after":"9"},"headers_truncated":false,"error":{"message":"not json"},"body_complete":true},"commits":1,"dispatches":1,"telemetry":{"completed":false,"semanticOutputObserved":false,"stream":true,"streamTerminalType":"response.failed","failureKind":"server_error","syntheticTerminalType":"response.failed","responseCreatedObserved":true}}])C2DIFF";
}
ASYNC_TEST("Responses buffered and native-header behavior matches ten isolated Bun differential scenarios") {
  rt::env::ScopedEnvironment environment(std::vector<std::pair<std::string,std::string>>{{"HOME","/nonexistent/w08c1-c2"}});
  const auto savedAuth=uos::config::config.codexAuthJsonB64;uos::config::config.codexAuthJsonB64.clear();auto restore=rt::scopeExit([savedAuth]{uos::config::config.codexAuthJsonB64=savedAuth;});
  rt::crypto::ScopedRandomSource random([](std::span<std::uint8_t> bytes){std::fill(bytes.begin(),bytes.end(),0);});rt::globalDateNow()=[] { return 1780000000000.0; };
  const auto vectors=rt::jsonParse(differentialVectors);
  for(const auto& row:vectors.as_array()) {
    if(rt::getString(row,"kind")=="buffered") {
      std::string body;for(const auto& event:*rt::getArray(row,"events"))body+="data: "+rt::jsonStringify(event)+"\n\n";
      const auto response=sseResponse(body);rt::AbortController controller;const auto deadline=uos::inference_deadline::createStreamFirstEventDeadline(controller.signal(),5000);const std::string provider="chatgpt_codex";const std::vector<std::string> warnings;
      auto task=a::prepareResponsesAttempt(response,provider,deadline,controller.signal(),warnings);const auto prepared=co_await std::move(task);rt::Response output;
      if(const auto* ready=std::get_if<a::ResponsesAttemptResultReady>(&prepared)){auto collect=uos::responses_buffered::collectBufferedResponses(ready->attempt);output=co_await std::move(collect);}else output=std::get<a::ResponsesAttemptResultFailed>(prepared).attempt.response;
      EXPECT_EQ(output.status(),static_cast<int>(rt::getNumber(row,"status").value()));auto read=output.json();const auto actual=co_await std::move(read);EXPECT(rt::deepEqual(actual,*rt::get(row,"body")));
      json::object headers;for(const auto& [name,value]:output.headers().entries())headers[name]=value;EXPECT(rt::deepEqual(headers,*rt::get(row,"headers")));
    } else {
      const rt::Request request("http://fixture.invalid/v1/responses",{.method="POST",.headers=rt::Headers{{"x-codex-turn-metadata","{\"session_id\":\"session\",\"thread_id\":\"thread\",\"turn_id\":\"turn\"}"}}});
      int commits=0,dispatches=0;uos::openai_telemetry::UsageContext context{};context.requestId="fixture-request";context.responseTelemetry=uos::openai_telemetry::createResponseTelemetryState();context.beforeProviderDispatch=[&](std::string){++dispatches;return rt::fulfilledTask(std::optional<uos::api_key_policy::ApiKeyProviderDispatch>());};
      auto unregister=uos::runtime::http_early_sse::registerEarlySseHeaders(request,[&](const auto&){++commits;return true;});auto cleanup=rt::scopeExit(unregister);
      const auto wrapped=uos::responses_native_headers::nativeHeaderUsageContext(request,json::object{{"model","gpt-fixture"},{"stream",true}},&context);ASSERT(wrapped);auto dispatch=wrapped->beforeProviderDispatch("surplus");(void)co_await std::move(dispatch);
      rt::Headers headers;for(const auto& entry:*rt::getObject(row,"headers"))headers.set(std::string_view(entry.key()),rt::toString(entry.value()));const auto* original=rt::get(row,"original");const rt::Response failure(std::string(rt::getString(row,"body").value()),{.status=rt::getNumber(*original,"status").value(),.headers=headers});
      auto nativeTask=uos::responses_native_headers::nativeFailureAfterEarlyHeaders(request,failure,context);auto output=co_await std::move(nativeTask);EXPECT_EQ(output.status(),static_cast<int>(rt::getNumber(row,"status").value()));auto read=output.text();const auto wire=co_await std::move(read);EXPECT_EQ(wire,std::string(rt::getString(row,"wire").value()));
      const auto captured=uos::responses_native_headers::originalNativeHttpFailure(request);ASSERT(captured);const auto actual=json::value_from(*captured);EXPECT(rt::deepEqual(actual,*original));EXPECT_EQ(commits,static_cast<int>(rt::getNumber(row,"commits").value()));EXPECT_EQ(dispatches,static_cast<int>(rt::getNumber(row,"dispatches").value()));
      const auto telemetry=context.responseTelemetry;const json::object observed{{"completed",telemetry->completed},{"semanticOutputObserved",telemetry->semanticOutputObserved.value_or(false)},{"stream",telemetry->stream.value_or(false)},{"streamTerminalType",rt::toJsonValue(*telemetry->streamTerminalType)},{"failureKind",rt::toJsonValue(*telemetry->failureKind)},{"syntheticTerminalType",rt::toJsonValue(*telemetry->syntheticTerminalType)},{"responseCreatedObserved",telemetry->responseCreatedObserved}};EXPECT(rt::deepEqual(observed,*rt::get(row,"telemetry")));
    }
  }
}
