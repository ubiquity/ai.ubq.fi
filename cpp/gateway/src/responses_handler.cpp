// Port of src/responses-handler.ts.
#include "uos/responses_handler.hpp"
#include "uos/cache/prompt_cache_warning.hpp"
#include "uos/http.hpp"
#include "uos/responses_native_headers.hpp"
#include "uos/responses_replay.hpp"
#include "uos/responses_buffered.hpp"
#include "uos/catalog/index.hpp"
#include "uos/provider/lithos_handlers.hpp"
#include "uos/provider/lithos.hpp"
#include "uos/provider/cerebras.hpp"
#include "uos/provider/gemini.hpp"
#include "uos/provider/cerebras_responses.hpp"
#include "uos/provider/openrouter_handlers.hpp"
#include "uos/provider/openrouter_request_controls.hpp"
#include "uos/provider/venice.hpp"
#include "uos/provider/venice_handlers.hpp"
#include "uos/provider/metered_access.hpp"
#include "uos/deepseek/context_admission_failure.hpp"
#include "uos/deepseek/forwarded_payload_policy.hpp"
#include "uos/deepseek/handlers.hpp"
#include "uos/deepseek/waterfall_handler.hpp"
#include "uos/deepseek/waterfall.hpp"
#include "uos/synthetic/orchestrator_catalog.hpp"
#include "uos/synthetic/worker.hpp"
#include "uos/deepseek/index.hpp"
#include "uos/codex/index.hpp"
#include "uos/paid_fallback/removed_provider.hpp"
#include "uos/paid_fallback/health.hpp"
#include "uos/chat/stream_translation.hpp"
#include "uos/debug_routing.hpp"
#include "uos/openai.hpp"
#include "uos/upstream_wire.hpp"
#include "uos/utils.hpp"
#include "uos/rt/clock.hpp"
#include "uos/rt/string.hpp"
#include "uos/rt/json.hpp"
#include "uos/rt/kv_js.hpp"
#include "uos/rt/text_codec.hpp"
#include "uos/rt/fetch.hpp"
#include "uos/rt/env.hpp"
#include "uos/rt/url.hpp"
#include "uos/provider/claude_code_access.hpp"
#include "uos/provider/claude_code_accounts.hpp"
#include "uos/provider/claude_code_models.hpp"
#include "uos/models/codex_models_availability.hpp"
#include "uos/models/codex_models_fetch.hpp"
#include "uos/models/family_latest.hpp"
#include "uos/request_policy.hpp"
#include "uos/kv.hpp"
#include "uos/codex/auth.hpp"

#include <array>
#include <cmath>
#include <memory>
#include <span>
#include <unordered_set>

namespace uos::responses_handler {
namespace {
  namespace tel = openai_telemetry;
  namespace reqs = responses_request;
  namespace attempts = responses_attempts;
  namespace circuit = provider::removed_provider_circuit;
  namespace removed = paid_fallback::removed_provider;
  namespace fs = responses_failover_stream;
  namespace rs = responses_stream;
  using State = std::shared_ptr<reqs::ResponsesHandlerState>;
  using Delivery = std::shared_ptr<reqs::ResponsesDeliveryState>;
  rt::Response familyAliasUnavailable(std::string_view model) {
    http::OpenaiErrorOptions options; options.param = std::optional<std::string>("model");
    return http::openaiError(404, "The model '" + std::string(model) + "' does not exist or is not available through this gateway. Use /v1/models for supported models.",
                             "model_not_found", options);
  }
  const tel::UsageContext* contextFor(const State& state) { return state->usageContext ? &*state->usageContext : nullptr; }
  rt::Task<std::optional<rt::Response>> meteredDenial(const tel::UsageContext* context, std::string_view providerName, std::string_view model) {
    const std::string keyId = context && context->keyId ? *context->keyId : std::string();
    auto decision = co_await provider::metered_access::authorize(keyId, providerName, model);
    if (!decision.ok) co_return std::optional<rt::Response>(std::move(decision.response));
    co_return std::nullopt;
  }
  const tel::UsageContext* contextFor(const Delivery& delivery) { return delivery->usageContext ? &*delivery->usageContext : nullptr; }
  std::shared_ptr<tel::ResponseTelemetryState> telemetryFor(const State& state) { const auto* context = contextFor(state); return context ? context->responseTelemetry : nullptr; }
  std::shared_ptr<tel::ResponseTelemetryState> telemetryFor(const Delivery& delivery) { const auto* context = contextFor(delivery); return context ? context->responseTelemetry : nullptr; }
  rt::Task<reqs::ResponsesRoutingState> prepareResponsesRouting(rt::Request req, const tel::UsageContext* context, bool clientWantsStream,
                                                               const std::string& model) {
    const auto downstream = openai::downstreamSignalFor(req, context);
    const auto signal = clientWantsStream ? downstream : openai::inferenceSignal(req, context);
    const auto deadline = inference_deadline::createStreamFirstEventDeadline(signal);
    const auto apiKey = request_policy::isTemporaryFreeSurplusModel(model) ? std::nullopt : removed::readRemovedProviderApiKey();
    const auto selection = co_await provider::selection::loadProviderSelectionCached(); co_await rt::microtask();
    const bool paidAvailable = paid_fallback::health::canAttemptPaidFallback(context, selection);
    const auto debug = co_await debug_routing::loadDebugRoutingConfig(); co_await rt::microtask();
    std::optional<circuit::RemovedProviderCircuitRoute> selected;
    if (apiKey && !apiKey->empty()) { selected = co_await circuit::selectRemovedProviderCircuitRoute().wait(); recordRemovedProviderCircuitTransition(context, selected->transition); }
    std::optional<std::string> sessionId;
    if (apiKey && !apiKey->empty()) (void)co_await removed::deriveRemovedProviderSessionId().wait();
    const auto route = debug.scenario == "removed_provider_first" && apiKey && !apiKey->empty() ? "removed_provider" : selected ? selected->route : "codex";
    co_return reqs::ResponsesRoutingState{downstream, signal, deadline, apiKey, paidAvailable, sessionId, route, std::nullopt, std::nullopt, std::nullopt, std::nullopt, std::nullopt, std::nullopt, 0};
  }
  rt::Task<reqs::ResponsesStep<State>> prepareResponsesRequest(rt::Request req, json::object rawRecord, const json::object* separateBody,
                                                              const tel::UsageContext* context, ResponsesTailOptions options) {
    const auto& rawBody = separateBody ? *separateBody : rawRecord;
    auto settingsResult = reqs::resolveResponsesStreamSettings(rawRecord, rawBody);
    if (const auto* error = std::get_if<reqs::ResponsesStepNotOk>(&settingsResult)) co_return *error;
    auto settings = std::get<reqs::ResponsesStepOk<reqs::ResponsesStreamSettings>>(std::move(settingsResult)).value;
    const reqs::ResolveResponsesModelOptions modelOptions{options.allowedPaidProviders, options.deepSeekWaterfallPaidHop};
    auto modelTask = reqs::resolveResponsesModel(rawRecord, context, modelOptions);
    auto modelResult = co_await std::move(modelTask);
    co_await rt::microtask();
    if (const auto* error = std::get_if<reqs::ResponsesStepNotOk>(&modelResult)) co_return *error;
    auto model = std::get<reqs::ResponsesStepOk<reqs::ResponsesModel>>(std::move(modelResult)).value;
    auto inputResult = reqs::normalizeResponsesInput(rt::get(rawBody, "input"));
    if (const auto* error = std::get_if<reqs::ResponsesStepNotOk>(&inputResult)) co_return *error;
    auto input = std::get<reqs::ResponsesStepOk<std::vector<::uos::types::ResponseInputItem>>>(std::move(inputResult)).value;
    const auto cacheError = request_policy::validateKnownUnsupportedPromptCacheUse(model.modelRaw, model.modelMetadata, rawRecord, input, "input");
    if (cacheError) co_return reqs::ResponsesStepNotOk{*cacheError};
    auto reasoningTask = reqs::resolveResponsesReasoning(rawRecord, rawBody, model.modelMetadata, context);
    auto reasoningResult = co_await std::move(reasoningTask);
    co_await rt::microtask();
    if (const auto* error = std::get_if<reqs::ResponsesStepNotOk>(&reasoningResult)) co_return *error;
    auto reasoning = std::get<reqs::ResponsesStepOk<reqs::ResponsesReasoning>>(std::move(reasoningResult)).value;
    auto bodies = reqs::buildResponsesUpstreamBodies(model.model, input, reasoning.instructions, reasoning.reasoning, rawRecord);
    const double breakpointCount = tel::countExplicitPromptCacheBreakpoints(input);
    input.clear();
    // Both upstream bodies now own their projected input. The raw record is
    // needed only for the later warning and structured-output checks.
    rawRecord.erase("input");
    const tel::RecordRequestUsageDetails usage{.model = model.modelRaw, .route = "responses", .stream = settings.clientWantsStream, .reasoning = reasoning.reasoningLabel,
      .promptCacheKeyPresent = tel::promptCacheKeyPresent(rawRecord), .promptCacheMode = tel::promptCacheModeFor(rawRecord), .explicitBreakpointCount = breakpointCount};
    co_await tel::recordRequestUsage(context, usage).wait();
    auto routingTask = prepareResponsesRouting(req, context, settings.clientWantsStream, model.model);
    auto routing = co_await std::move(routingTask);
    co_await rt::microtask();
    reqs::ResponsesRequestState requestState{
      context ? std::optional(*context) : std::nullopt, std::move(rawRecord), std::move(settings.warnings),
      settings.clientWantsStream, std::move(model.modelRaw), std::move(model.model), std::move(model.modelMetadata),
      breakpointCount, std::move(reasoning.reasoningLabel), std::move(bodies.codexBody), std::move(bodies.removedProviderBody),
      std::move(reasoning.defaultReasoningEffort)};
    auto state = std::make_shared<reqs::ResponsesHandlerState>(reqs::ResponsesHandlerState{std::move(requestState), std::move(routing)});
    co_return reqs::ResponsesStepOk<State>{std::move(state)};
  }
  void releaseResponsesProbeIfSet(const std::optional<circuit::RemovedProviderCircuitProbe>& probe) { if (probe) (void)circuit::releaseRemovedProviderCircuitProbe(probe).catch_([](rt::Reason) {}); }
  rt::Response releaseResponsesProbeAndReturn(const std::optional<circuit::RemovedProviderCircuitProbe>& probe, rt::Response response) { releaseResponsesProbeIfSet(probe); return response; }
  void completeCodexPrimaryAttempt(const State& state, const attempts::ResponsesRouteAttempt& attempt) {
    state->primaryResult = attempt;
    const auto terminalType = attempt.prepared.prepared.terminal ? std::optional(attempt.prepared.prepared.terminal->type) : std::nullopt;
    if (terminalType == "response.completed" || terminalType == "response.incomplete") attempts::markPrimarySemanticRecovery(attempt.routed, state->probe, contextFor(state), terminalType);
  }
  void recordCodexPrimaryFailureTelemetry(const State& state, const attempts::FailedResponsesAttempt& failed, const std::string& terminalType) {
    const auto telemetry = telemetryFor(state);
    if (telemetry) state->primaryFailureCorrelation = reqs::ResponsesFailureCorrelation{telemetry->provider, telemetry->accountSlot, telemetry->accountCohortId, telemetry->activeGeneration, telemetry->activeTransitionReason, telemetry->providerRequestId};
    tel::recordStreamTerminalType(contextFor(state), terminalType); const auto kind = attempts::failureKindForResponsesAttemptTrigger(failed.trigger);
    if (kind && telemetry) { telemetry->failureKind = kind; if (*kind == "empty_upstream_completion") telemetry->semanticOutputObserved = false; }
  }
  std::optional<tel::UsageTokens> failedTerminalUsage(const attempts::FailedResponsesAttempt& failed) {
    if (!failed.terminal.hasValue()) return std::nullopt;
    const auto* response = rt::get(failed.terminal->value, "response"); return utils::isRecord(response) ? tel::extractUsageTokens(rt::get(response, "usage")) : std::nullopt;
  }
  rt::Task<std::optional<rt::Response>> settleCodexPrimaryFailure(State state, attempts::ResponsesRouteFailure failure) {
    const auto& routed = failure.routed; const auto& failed = failure.failed; const auto& lifecycle = failure.lifecycle;
    if (failed.trigger == "candidate_request_rejected") {
      if (routed.provider == "chatgpt_codex") {
        try { co_await codex::index::releaseCodexResponseProbe(routed.response); } catch (...) {}
      }
      co_return releaseResponsesProbeAndReturn(state->probe, failed.response);
    }
    state->primaryFailureResponse = failed.response; const auto type = attempts::responseFailureTerminalType(failed.trigger, failed.signal, state->downstreamSignal);
    recordCodexPrimaryFailureTelemetry(state, failed, type);
    if (failed.trigger == "empty_upstream_completion") {
      tel::recordTerminalUsage(contextFor(state), failedTerminalUsage(failed), false);
      const attempts::FinalizeAbandonedPrimaryAttemptOptions options{.failureTrigger = failed.trigger}; auto task = attempts::finalizeAbandonedPrimaryAttempt(routed, lifecycle, options); rt::Promise<void> pending(std::move(task)); co_await pending.wait();
      co_return releaseResponsesProbeAndReturn(state->probe, failed.response);
    }
    if (routed.allowRemovedProviderRecovery == false || (routed.gatewayResponse && !attempts::isEligibleResponsesAttemptStatus(failed.response))) co_return releaseResponsesProbeAndReturn(state->probe, failed.response);
    if (!attempts::isEligibleResponsesAttemptStatus(failed.response) && (failed.trigger == "http_4xx" || failed.trigger == "http_error" || failed.trigger == "read_error")) {
      releaseResponsesProbeIfSet(state->probe); lifecycle.terminal("response.failed", std::nullopt); co_return failed.response;
    }
    if (!routed.gatewayResponse) {
      const attempts::FinalizeAbandonedPrimaryAttemptOptions options{.cancelled = type == "cancelled", .failureTrigger = failed.trigger};
      auto task = attempts::finalizeAbandonedPrimaryAttempt(routed, lifecycle, options); rt::Promise<void> pending(std::move(task)); co_await pending.wait();
    }
    if (type == "cancelled") { releaseResponsesProbeIfSet(state->probe); co_await tel::recordErrorUsage(contextFor(state)).wait(); co_return upstream_wire::toPreHeaderErrorResponse(state->downstreamSignal.reason(), type, routed.provider); }
    if (!state->apiKey || state->apiKey->empty()) co_return failed.response;
    const auto transition = co_await circuit::recordRemovedProviderEligibleFailure(state->probe).wait(); recordRemovedProviderCircuitTransition(contextFor(state), transition);
    tel::RecordRemovedProviderFieldsFields fields; fields.triggerClass = failed.trigger; tel::recordRemovedProviderFields(contextFor(state), fields); state->route = "removed_provider"; co_return std::nullopt;
  }
  rt::Task<rt::Response> handleCodexPrimaryThrow(State state, rt::Reason error) {
    releaseResponsesProbeIfSet(state->probe); const auto type = tel::classifyPreHeaderFailure(error, state->preHeaderDeadline.signal, state->downstreamSignal); tel::recordStreamTerminalType(contextFor(state), type);
    if (type != "cancelled") upstream_wire::logRedactedUpstreamError("[ai.ubq.fi] Upstream fetch failed:", error);
    co_await tel::recordErrorUsage(contextFor(state)).wait(); const auto telemetry = telemetryFor(state);
    co_return upstream_wire::toPreHeaderErrorResponse(error, type, telemetry ? telemetry->provider : std::nullopt);
  }
  attempts::PrimaryResponsesOptions primaryOptions(const State& state, const ResponsesTailOptions& options, double budget) {
    attempts::PrimaryResponsesOptions result{.model = state->model, .reasoning = state->reasoningLabel, .clientWantsStream = state->clientWantsStream, .usageContext = contextFor(state),
      .clientVersion = state->modelMetadata.snapshot ? rt::orUndefined(utils::getString(rt::get(*state->modelMetadata.snapshot, "client_version"))) : rt::Nullable<std::string>(),
      .requestSignal = state->requestInferenceSignal, .downstreamSignal = state->downstreamSignal, .warnings = state->warnings,
      .attemptDeadline = inference_deadline::createStreamSemanticDeadline(state->preHeaderDeadline.signal, rt::Math::ceil(budget)),
      .releaseOnProgress = state->clientWantsStream, .allowedPaidProviders = options.allowedPaidProviders, .deepSeekWaterfallPaidHop = options.deepSeekWaterfallPaidHop,
      .orchestratorCandidate = static_cast<bool>(options.onOrchestratorSemanticOutput), .defaultReasoningEffort = state->defaultReasoningEffort};
    return result;
  }
  rt::Task<std::optional<rt::Response>> runCodexPrimaryAttempt(State state, ResponsesTailOptions options) {
    std::optional<rt::Response> response; rt::Reason error;
    try {
      const auto remaining = state->preHeaderDeadline.remainingMs(); const auto reserve = rt::Math::min(inference_deadline::STREAM_FAILOVER_RESERVE_MS, remaining / 2);
      const auto budget = (state->apiKey && !state->apiKey->empty()) || state->paidFallbackAvailable ? rt::Math::max(0.0, remaining - reserve) : remaining;
      auto attemptOptions = primaryOptions(state, options, budget); attemptOptions.rejectPresemanticFailureTerminal = state->apiKey.has_value();
      if (state->paidFallbackAvailable) { attemptOptions.fallbackSignal = state->preHeaderDeadline.signal; attemptOptions.createFallbackDeadline = [state] { return inference_deadline::createStreamSemanticDeadline(state->preHeaderDeadline.signal, rt::Math::ceil(state->preHeaderDeadline.remainingMs())); }; }
      auto task = attempts::fetchAndPreparePrimaryResponses(state->codexBody, attemptOptions); rt::Promise<attempts::PrimaryResponsesResult> pending(std::move(task)); const auto result = co_await pending.wait();
      if (const auto* ready = std::get_if<attempts::PrimaryResponsesReady>(&result)) { completeCodexPrimaryAttempt(state, ready->value); co_return std::nullopt; }
      auto settle = settleCodexPrimaryFailure(state, std::get<attempts::PrimaryResponsesFailed>(result).value); rt::Promise<std::optional<rt::Response>> settling(std::move(settle)); response = co_await settling.wait();
    } catch (...) { error = std::current_exception(); }
    if (error) { auto task = handleCodexPrimaryThrow(state, error); rt::Promise<rt::Response> pending(std::move(task)); auto awaitedResult1 = co_await pending.wait(); co_return awaitedResult1; }
    co_return response;
  }
  using Probe = std::optional<circuit::RemovedProviderCircuitProbe>;
  rt::Task<reqs::ResponsesStep<Probe>> acquireResponsesRecoveryProbe(rt::Response fallbackResponse) {
    (void)co_await circuit::claimRemovedProviderEarlyRecoveryProbe().wait();
    const auto route = co_await circuit::selectRemovedProviderCircuitRoute().wait();
    if (route.route != "codex") co_return reqs::ResponsesStepNotOk{fallbackResponse};
    co_return reqs::ResponsesStepOk<Probe>{std::nullopt};
  }
  rt::Task<void> releaseResponsesRecoveryProbe(State state, Probe probe) {
    std::string transition = "none"; if (probe) transition = co_await circuit::releaseRemovedProviderCircuitProbe(probe).wait();
    recordRemovedProviderCircuitTransition(contextFor(state), transition);
  }
  rt::Task<rt::Response> settleResponsesRecoveryFailure(State state, attempts::ResponsesRouteFailure failure, Probe probe, rt::Response fallback) {
    const auto& routed = failure.routed; const auto& failed = failure.failed; const auto type = attempts::responseFailureTerminalType(failed.trigger, failed.signal, state->downstreamSignal);
    const attempts::FinalizeAbandonedPrimaryAttemptOptions options{.cancelled = type == "cancelled", .failureTrigger = failed.trigger};
    auto task = attempts::finalizeAbandonedPrimaryAttempt(routed, failure.lifecycle, options); rt::Promise<void> pending(std::move(task)); co_await pending.wait();
    if (failed.trigger == "empty_upstream_completion") {
      const auto telemetry = telemetryFor(state); if (telemetry) { telemetry->failureKind = "empty_upstream_completion"; telemetry->semanticOutputObserved = false; }
      tel::recordTerminalUsage(contextFor(state), failedTerminalUsage(failed), false); tel::recordStreamTerminalType(contextFor(state), "response.failed");
      auto release = releaseResponsesRecoveryProbe(state, probe); rt::Promise<void> released(std::move(release)); co_await released.wait(); co_return failed.response;
    }
    if (type == "cancelled") {
      auto release = releaseResponsesRecoveryProbe(state, probe); rt::Promise<void> released(std::move(release)); co_await released.wait();
      tel::recordStreamTerminalType(contextFor(state), type); co_await tel::recordErrorUsage(contextFor(state)).wait(); co_return upstream_wire::toPreHeaderErrorResponse(state->downstreamSignal.reason(), type, routed.provider);
    }
    if (failed.trigger == "semantic_timeout") { auto release = releaseResponsesRecoveryProbe(state, probe); rt::Promise<void> released(std::move(release)); co_await released.wait(); co_return failed.response; }
    if (attempts::isEligibleResponsesAttemptStatus(failed.response)) { const auto transition = co_await circuit::recordRemovedProviderEligibleFailure(probe).wait(); recordRemovedProviderCircuitTransition(contextFor(state), transition); }
    else { auto release = releaseResponsesRecoveryProbe(state, probe); rt::Promise<void> released(std::move(release)); co_await released.wait(); }
    tel::selectRemovedProviderTelemetry(contextFor(state)); co_return fallback;
  }
  rt::Task<std::optional<rt::Response>> runResponsesRecoveryAttempt(State state, attempts::FailedResponsesAttempt fallback, Probe probe, ResponsesTailOptions options) {
    std::optional<attempts::PrimaryResponsesResult> recovery; rt::Reason error;
    try {
      auto attemptOptions = primaryOptions(state, options, state->preHeaderDeadline.remainingMs()); attemptOptions.rejectPresemanticFailureTerminal = true;
      auto task = attempts::fetchAndPreparePrimaryResponses(state->codexBody, attemptOptions); rt::Promise<attempts::PrimaryResponsesResult> pending(std::move(task)); recovery = co_await pending.wait();
    } catch (...) { error = std::current_exception(); }
    if (error) {
      auto task = releaseResponsesRecoveryProbe(state, probe); rt::Promise<void> pending(std::move(task)); co_await pending.wait();
      if (state->requestInferenceSignal.aborted()) std::rethrow_exception(state->requestInferenceSignal.reason() ? state->requestInferenceSignal.reason() : error);
      tel::selectRemovedProviderTelemetry(contextFor(state)); co_return fallback.response;
    }
    if (const auto* failed = std::get_if<attempts::PrimaryResponsesFailed>(&*recovery)) { auto task = settleResponsesRecoveryFailure(state, failed->value, probe, fallback.response); rt::Promise<rt::Response> pending(std::move(task)); auto awaitedResult2 = co_await pending.wait(); co_return awaitedResult2; }
    completeCodexPrimaryAttempt(state, std::get<attempts::PrimaryResponsesReady>(*recovery).value); co_return std::nullopt;
  }
  rt::Task<std::optional<rt::Response>> settleRemovedProviderFailure(State state, attempts::FailedResponsesAttempt failed, ResponsesTailOptions options) {
    (void)tel::persistFailedRemovedProviderAttempt(contextFor(state), state->fallbackStartedAt, failed.trigger);
    if (failed.trigger == "empty_upstream_completion") {
      const auto telemetry = telemetryFor(state); if (telemetry) { telemetry->failureKind = "empty_upstream_completion"; telemetry->semanticOutputObserved = false; }
      tel::recordTerminalUsage(contextFor(state), failedTerminalUsage(failed), false); tel::recordStreamTerminalType(contextFor(state), "response.failed"); co_return failed.response;
    }
    if (state->primaryFailureResponse || failed.trigger == "terminal_failure") {
      const auto telemetry = telemetryFor(state);
      if (state->primaryFailureResponse && telemetry) {
        const auto correlation = state->primaryFailureCorrelation;
        telemetry->provider = correlation && correlation->provider ? correlation->provider : state->primaryFailureResponse->headers().get("x-uos-upstream").value_or("chatgpt_codex");
        telemetry->accountSlot = correlation ? correlation->accountSlot : std::nullopt; telemetry->accountCohortId = correlation ? correlation->accountCohortId : std::nullopt;
        telemetry->activeGeneration = correlation ? correlation->activeGeneration : std::nullopt; telemetry->activeTransitionReason = correlation ? correlation->activeTransitionReason : std::nullopt; telemetry->providerRequestId = correlation ? correlation->providerRequestId : std::nullopt;
      } else tel::selectRemovedProviderTelemetry(contextFor(state));
      co_return state->primaryFailureResponse.value_or(failed.response);
    }
    auto task = acquireResponsesRecoveryProbe(failed.response); rt::Promise<reqs::ResponsesStep<Probe>> pending(std::move(task)); const auto recovery = co_await pending.wait();
    if (const auto* error = std::get_if<reqs::ResponsesStepNotOk>(&recovery)) co_return error->response;
    state->probe = std::get<reqs::ResponsesStepOk<Probe>>(recovery).value;
    auto recoveryTask = runResponsesRecoveryAttempt(state, failed, state->probe, options); auto awaitedResult3 = co_await std::move(recoveryTask); co_return awaitedResult3;
  }
  rt::Task<std::optional<rt::Response>> runRemovedProviderAttempt(State state, std::string apiKey, ResponsesTailOptions options) {
    state->fallbackStartedAt = rt::performanceNow();
    const attempts::RemovedProviderResponsesOptions attemptOptions{.usageContext = contextFor(state), .requestSignal = state->requestInferenceSignal, .sessionId = state->sessionId, .apiKey = apiKey, .attemptDeadline = inference_deadline::createStreamSemanticDeadline(state->preHeaderDeadline.signal, rt::Math::ceil(state->preHeaderDeadline.remainingMs()))};
    auto task = attempts::fetchAndPrepareRemovedProviderResponses(state->removedProviderBody, attemptOptions); rt::Promise<attempts::ResponsesAttemptResult> pending(std::move(task)); const auto result = co_await pending.wait();
    if (const auto* failed = std::get_if<attempts::ResponsesAttemptResultFailed>(&result)) { auto settle = settleRemovedProviderFailure(state, failed->attempt, options); auto awaitedResult4 = co_await std::move(settle); co_return awaitedResult4; }
    const auto ready = std::get<attempts::ResponsesAttemptResultReady>(result).attempt; state->removedProviderAttempt = ready; state->selectedModel = ready.selectedModel;
    tel::RecordRemovedProviderFieldsFields fields; fields.selectedModel = rt::orNull(state->selectedModel); fields.taskType = rt::orNull(ready.taskType);
    fields.semanticCommitment = rt::orNull(ready.prepared.semanticKind ? ready.prepared.semanticKind : ready.prepared.terminal && ready.prepared.terminal->type == "response.completed" ? std::optional<std::string>("terminal_completed") : std::nullopt);
    tel::recordRemovedProviderFields(contextFor(state), fields); co_return std::nullopt;
  }
  rt::Task<std::optional<rt::Response>> runResponsesFailover(State state, ResponsesTailOptions options) {
    auto clear = rt::scopeExit([state] { state->preHeaderDeadline.clear(); });
    if (state->route == "codex") { auto task = runCodexPrimaryAttempt(state, options); rt::Promise<std::optional<rt::Response>> pending(std::move(task)); const auto response = co_await pending.wait(); if (response) co_return response; }
    if (state->route == "removed_provider" && state->apiKey && !state->apiKey->empty()) { auto task = runRemovedProviderAttempt(state, *state->apiKey, options); rt::Promise<std::optional<rt::Response>> pending(std::move(task)); const auto response = co_await pending.wait(); if (response) co_return response; }
    co_return std::nullopt;
  }
  rt::Promise<std::string> removedProviderProbeTransitionForTerminal(const Probe& probe, const std::string& type) {
    if (type != "cancelled") return circuit::recordRemovedProviderEligibleFailure(probe);
    if (probe) return circuit::releaseRemovedProviderCircuitProbe(probe);
    return rt::Promise<std::string>::resolve("none");
  }
  void recordTransition(const Delivery& delivery, rt::Promise<std::string> transition) {
    (void)transition.then([delivery](const std::string& value) { recordRemovedProviderCircuitTransition(contextFor(delivery), value); }).catch_([](rt::Reason) {});
  }
  void reconcileCommittedFailure(const Delivery& delivery, const std::string& type) {
    delivery->clearProbeRenewal(); if (delivery->providerTerminalValidated) return;
    const auto telemetry = telemetryFor(delivery); if (telemetry && !telemetry->streamTerminalType) tel::recordStreamTerminalType(contextFor(delivery), type);
    const auto routed = delivery->routed;
    if (routed) rt::spawn(rt::async([delivery, type]() -> rt::Task<void> {
      const attempts::FinalizeAbandonedPrimaryAttemptOptions options{.cancelled = type == "cancelled"};
      auto task = attempts::finalizeAbandonedPrimaryAttempt(*delivery->routed, delivery->lifecycle, options); co_await std::move(task);
    }));
    if (delivery->probe && routed && (routed->provider == "metered" || routed->provider == "surplus")) recordTransition(delivery, circuit::releaseRemovedProviderCircuitProbe(delivery->probe));
    else if (routed && routed->provider == "chatgpt_codex") recordTransition(delivery, removedProviderProbeTransitionForTerminal(delivery->probe, type));
    if (delivery->removedProviderAttempt && (!telemetry || telemetry->removedProviderTerminalStatus != "response.failed")) {
      tel::RecordRemovedProviderFieldsFields fields; fields.latencyMs = rt::Math::max(0.0, rt::Math::round(rt::performanceNow() - delivery->fallbackStartedAt)); fields.terminalStatus = type;
      tel::recordRemovedProviderFields(contextFor(delivery), fields); (void)tel::persistRemovedProviderFields(contextFor(delivery));
    }
    (void)tel::recordErrorUsage(contextFor(delivery));
  }
  void validateRemovedProviderStreamEvent(const Delivery& delivery, const rs::ResponsesStreamEvent& event) {
    if (!delivery->removedProviderAttempt || !delivery->selectedModel || delivery->selectedModel->empty()) return;
    const auto candidate = removed::removedProviderModelFromEvent(event.value); if (!candidate || candidate->empty()) return;
    if (candidate != delivery->selectedModel || !removed::isEligibleRemovedProviderModel(*candidate)) throw rs::ResponsesStreamError("RemovedProvider changed the selected model after stream release.", {.kind = "malformed_event"});
  }
  rt::Task<void> codexResponseTerminalTransition(rt::Response response, std::string type) {
    if (type == "response.completed") return codex::index::markCodexResponseCompleted(response);
    if (type == "response.failed" || type == "error") return codex::index::markCodexResponseUpstreamError(response);
    return codex::index::releaseCodexResponseProbe(response);
  }
  rt::Promise<std::string> codexTerminalCircuitTransition(const std::string& provider, const std::string& type, const Probe& probe) {
    if (provider != "chatgpt_codex") return circuit::releaseRemovedProviderCircuitProbe(probe);
    if (type == "response.completed" || type == "response.incomplete") return circuit::closeRemovedProviderCircuit(probe);
    if (type == "response.failed" || type == "error") return circuit::recordRemovedProviderEligibleFailure(probe);
    return circuit::releaseRemovedProviderCircuitProbe(probe);
  }
  void applyRemovedProviderTerminalTransition(const Delivery& delivery, const rs::ResponsesStreamEvent& event, const tel::RoutedResponsesUpstream& routed) {
    if (delivery->probe) { recordTransition(delivery, codexTerminalCircuitTransition(routed.provider, event.type, delivery->probe)); return; }
    if (routed.provider == "chatgpt_codex" && (event.type == "response.failed" || event.type == "error")) recordTransition(delivery, circuit::recordRemovedProviderEligibleFailure(std::nullopt));
  }
  void applyRoutedStreamTerminal(const Delivery& delivery, const tel::RoutedResponsesUpstream& routed, const rs::ResponsesStreamEvent& event) {
    const auto* response = rt::get(event.value, "response"); const auto usage = utils::isRecord(response) ? tel::extractUsageTokens(rt::get(response, "usage")) : std::nullopt;
    delivery->lifecycle.terminal(event.type, usage);
    if (routed.provider == "chatgpt_codex") { auto task = codexResponseTerminalTransition(routed.response, event.type); (void)rt::Promise<void>(std::move(task)).catch_([](rt::Reason) {}); }
    applyRemovedProviderTerminalTransition(delivery, event, routed);
  }
  void onResponsesTerminal(const Delivery& delivery, const rs::ResponsesStreamEvent& event) {
    if (!event.terminal) return;
    delivery->clearProbeRenewal(); const bool synthetic = fs::isSyntheticResponsesFailureEvent(event);
    if (!synthetic && delivery->providerTerminalValidated) { tel::recordStreamTerminalType(contextFor(delivery), event.type); return; }
    if (!synthetic) delivery->providerTerminalValidated = true;
    if (delivery->routed && !synthetic) applyRoutedStreamTerminal(delivery, *delivery->routed, event);
    if (!synthetic || delivery->removedProviderAttempt) chat::stream_translation::recordResponsesTerminal(event, contextFor(delivery));
    if (delivery->removedProviderAttempt) {
      tel::RecordRemovedProviderFieldsFields fields; fields.latencyMs = rt::Math::max(0.0, rt::Math::round(rt::performanceNow() - delivery->fallbackStartedAt)); fields.terminalStatus = event.type;
      tel::recordRemovedProviderFields(contextFor(delivery), fields); (void)tel::persistRemovedProviderFields(contextFor(delivery));
    }
  }
  std::vector<std::string> buildResponsesClientWarnings(const State& state, const attempts::PreparedResponsesAttempt& ready) {
    const std::vector<std::string> controls{"max_output_tokens", "max_tool_calls", "metadata", "prompt_cache_options", "prompt_cache_retention", "safety_identifier", "service_tier", "temperature", "top_p", "truncation", "user"};
    auto warnings = state->warnings;
    if (state->primaryFailureResponse) { const auto extra = request_policy::responseWarnings(*state->primaryFailureResponse); warnings.insert(warnings.end(), extra.begin(), extra.end()); }
    const auto extra = request_policy::responseWarnings(ready.response); warnings.insert(warnings.end(), extra.begin(), extra.end());
    if (!state->removedProviderAttempt) return warnings;
    std::vector<std::string> result;
    for (const auto& warning : warnings) {
      if (warning == "prompt_cache_breakpoint_ignored" && state->explicitBreakpointCount > 0) continue;
      bool forwarded = false;
      for (const auto& key : controls) { const auto* mapped = request_policy::WARNING_KEY_MAP.get(key); if (rt::hasOwn(state->rawRecord, key) && warning == (mapped ? *mapped : key + "_ignored")) { forwarded = true; break; } }
      if (!forwarded) result.push_back(warning);
    }
    return result;
  }
  reqs::ResponsesStep<Delivery> buildResponsesDelivery(const State& state) {
    const auto ready = state->removedProviderAttempt ? state->removedProviderAttempt : state->primaryResult ? std::optional(state->primaryResult->prepared) : std::nullopt;
    if (!ready) return reqs::ResponsesStepNotOk{state->primaryFailureResponse.value_or(tel::streamErrorResponse(502, "No upstream provider produced a response.", "upstream_error", "chatgpt_codex", state->warnings))};
    const auto telemetry = telemetryFor(state); if (telemetry) { telemetry->failureKind = std::nullopt; telemetry->syntheticTerminalType = std::nullopt; telemetry->streamTerminalType = std::nullopt; }
    const auto lifecycle = state->primaryResult ? state->primaryResult->lifecycle : paid_fallback::health::createMeteredTransportLifecycle(std::nullopt);
    const auto routed = state->primaryResult ? std::optional(state->primaryResult->routed) : std::nullopt;
    const auto warnings = buildResponsesClientWarnings(state, *ready);
    const auto* text = rt::get(state->rawRecord, "text"); const auto* format = rt::get(text, "format"); const auto formatType = utils::getString(rt::get(format, "type"));
    const bool structured = utils::isRecord(text) && utils::isRecord(format) && (formatType == "json_schema" || formatType == "json_object");
    const auto warningModel = state->removedProviderAttempt && !structured ? state->selectedModel : std::nullopt;
    const auto probe = state->probe;
    if (probe && ready->prepared.semantic) (void)circuit::renewRemovedProviderCircuitProbe(*probe).catch_([](rt::Reason) {});
    rt::Timeout timer;
    if (probe && ready->prepared.semantic) timer = rt::setInterval([probe] { (void)circuit::renewRemovedProviderCircuitProbe(*probe).catch_([](rt::Reason) {}); }, 60000);
    auto clear = [timer] { if (timer) rt::clearInterval(timer); };
    auto delivery = std::make_shared<reqs::ResponsesDeliveryState>(reqs::ResponsesDeliveryState{state->usageContext, *ready, lifecycle, routed, state->clientWantsStream, state->downstreamSignal, warnings, warningModel, state->selectedModel, probe, state->removedProviderAttempt, state->fallbackStartedAt, false, clear});
    return reqs::ResponsesStepOk<Delivery>{delivery};
  }
  rt::Task<rt::Response> deliverBufferedResponses(Delivery delivery) {
    responses_buffered::BufferedResponsesOptions options; options.warningModel = delivery->warningModel; options.usageContext = contextFor(delivery);
    options.onTerminal = [delivery](const rs::ResponsesStreamEvent& event) { onResponsesTerminal(delivery, event); };
    options.validateEvent = [delivery](const rs::ResponsesStreamEvent& event) { validateRemovedProviderStreamEvent(delivery, event); };
    options.onFailure = [delivery](const rt::Reason& error, const fs::OwnedResponsesStreamFailureDetails* details) -> std::optional<rt::Response> {
      const auto type = tel::classifyStreamFailure(error, delivery->ready.signal, delivery->downstreamSignal);
      if (type != "cancelled") tel::recordResponsesFailureTelemetry(contextFor(delivery), error, details);
      else if (const auto telemetry = telemetryFor(delivery)) telemetry->responseCreatedObserved = details ? details->responseCreatedObserved : telemetry->responseCreatedObserved;
      reconcileCommittedFailure(delivery, type);
      if (type == "cancelled" || type == "deadline") return upstream_wire::toPreHeaderErrorResponse(error, type, delivery->ready.provider);
      return std::nullopt;
    };
    auto task = responses_buffered::collectBufferedResponses(delivery->ready, options); rt::Promise<rt::Response> pending(std::move(task)); const auto response = co_await pending.wait();
    co_return request_policy::withUosWarning(response, delivery->clientWarnings);
  }
  rt::Response deliverStreamingResponses(const Delivery& delivery) {
    fs::OwnedResponsesStreamOptions options{.codexContextErrorCompatibility = delivery->ready.provider == "chatgpt_codex", .initial = delivery->ready.prepared.buffered,
      .iterator = delivery->ready.prepared.iterator, .responseId = delivery->ready.responseId};
    if (delivery->warningModel && !delivery->warningModel->empty()) options.warning = fs::OwnedResponsesStreamOptions::Warning{*delivery->warningModel};
    options.signal = delivery->ready.signal; options.downstreamSignal = delivery->downstreamSignal; options.abortUpstream = delivery->ready.abort;
    options.onEvent = [delivery](rs::ResponsesStreamEvent event) { tel::recordResponsesEventTelemetry(contextFor(delivery), event); onResponsesTerminal(delivery, event); };
    options.validateEvent = [delivery](const rs::ResponsesStreamEvent& event) { validateRemovedProviderStreamEvent(delivery, event); };
    options.onFailure = [delivery](rt::Reason error, fs::OwnedResponsesStreamFailureDetails details) {
      const auto type = tel::classifyStreamFailure(error, delivery->ready.signal, delivery->downstreamSignal);
      if (type != "cancelled") tel::recordResponsesFailureTelemetry(contextFor(delivery), error, &details);
      else if (const auto telemetry = telemetryFor(delivery)) telemetry->responseCreatedObserved = details.responseCreatedObserved;
      if (details.failureKind == "empty_upstream_completion") {
        const auto* response = details.upstreamTerminal ? rt::get(details.upstreamTerminal->value, "response") : nullptr;
        const auto usage = utils::isRecord(response) ? tel::extractUsageTokens(rt::get(response, "usage")) : std::nullopt;
        tel::recordTerminalUsage(contextFor(delivery), usage, false);
      }
      reconcileCommittedFailure(delivery, type);
    };
    options.onCancel = [delivery](rt::Reason) { reconcileCommittedFailure(delivery, "cancelled"); };
    const auto body = fs::createOwnedResponsesStream(options); auto headers = delivery->ready.response.headers(); headers.delete_("Content-Encoding"); headers.delete_("Content-Length"); headers.set("Content-Type", "text/event-stream"); headers.set("x-uos-upstream", delivery->ready.provider);
    const auto response = rt::Response(rs::withSseKeepalive(body), {.status = 200, .headers = headers}); return request_policy::withUosWarning(response, delivery->clientWarnings);
  }
  rt::Task<rt::Response> deliverPreparedResponses(Delivery delivery) {
    const auto& prepared = delivery->ready.prepared;
    if (prepared.semantic || !prepared.terminal || !delivery->clientWantsStream || delivery->ready.provider != "chatgpt_codex") {
      tel::recordFirstSemanticCommitment(contextFor(delivery));
    }
    if (prepared.terminal) onResponsesTerminal(delivery, *prepared.terminal);
    if (!delivery->clientWantsStream) { auto task = deliverBufferedResponses(delivery); rt::Promise<rt::Response> pending(std::move(task)); auto awaitedResult5 = co_await pending.wait(); co_return awaitedResult5; }
    co_return deliverStreamingResponses(delivery);
  }
  rt::Task<rt::Response> runResponsesTail(rt::Request req, json::object rawRecord, const json::object* separateBody,
                                        const tel::UsageContext* context, ResponsesTailOptions options) {
    auto task = prepareResponsesRequest(req, std::move(rawRecord), separateBody, context, options);
    auto prepared = co_await std::move(task);
    co_await rt::microtask();
    if (const auto* error = std::get_if<reqs::ResponsesStepNotOk>(&prepared)) co_return error->response;
    auto state = std::get<reqs::ResponsesStepOk<State>>(std::move(prepared)).value;
    auto failoverTask = runResponsesFailover(state, options);
    rt::Promise<std::optional<rt::Response>> failoverPending(std::move(failoverTask));
    const auto failover = co_await failoverPending.wait();
    if (failover) co_return *failover;
    auto delivery = buildResponsesDelivery(state);
    if (const auto* error = std::get_if<reqs::ResponsesStepNotOk>(&delivery)) co_return error->response;
    state->codexBody = json::object{};
    state->removedProviderBody = json::object{};
    state->rawRecord = json::object{};
    auto deliver = std::get<reqs::ResponsesStepOk<Delivery>>(std::move(delivery)).value;
    if (options.onOrchestratorSemanticOutput && deliver->ready.prepared.semantic) options.onOrchestratorSemanticOutput();
    auto deliveryTask = deliverPreparedResponses(std::move(deliver));
    rt::Promise<rt::Response> deliveryPending(std::move(deliveryTask));
    co_return co_await deliveryPending.wait();
  }

  rt::Task<rt::Response> handleResponsesInternal(rt::Request req, const tel::UsageContext* context, const json::value* parsedBody) {
    auto requestTask = reqs::readResponsesRequest(req, parsedBody);
    auto request = co_await std::move(requestTask);
    co_await rt::microtask();
    if (const auto* error = std::get_if<reqs::ResponsesStepNotOk>(&request)) co_return error->response;
    auto rawRecord = std::get<reqs::ResponsesStepOk<reqs::ReadResponsesRequestValue>>(std::move(request)).value.rawRecord;
    auto extensionsTask = provider::openrouter_request_controls::openRouterPromptCacheRequestExtensions(rawRecord); rt::Promise<std::optional<rt::OrderedSet<std::string>>> extensionsPending(std::move(extensionsTask)); const auto extensions = co_await extensionsPending.wait();
    const auto invalid = reqs::validateResponsesRequestFields(rawRecord, rawRecord, extensions ? &*extensions : nullptr); if (invalid) co_return *invalid;
    cache::prompt_cache_warning::bindSession(req, rawRecord);
    const auto requested = rt::trim(rt::getString(rawRecord, "model").value_or(""));
    if (models::family_latest::isAlias(requested)) {
      const auto conversation = synthetic::orchestrator::conversationKey(req, rawRecord);
      auto resolveTask = models::family_latest::resolveAlias(requested, conversation); auto resolved = co_await std::move(resolveTask);
      if (!resolved) co_return familyAliasUnavailable(requested);
      rawRecord["model"] = resolved->model;
      auto aliasContext = responses_native_headers::nativeHeaderUsageContext(req, rawRecord, context);
      if (!aliasContext) aliasContext.emplace();
      aliasContext->paidFallbackEnabled = false;
      if (aliasContext->responseTelemetry) aliasContext->responseTelemetry->model = resolved->model;
      const ResponsesTailOptions options;
      auto task = runResponsesTail(req, std::move(rawRecord), nullptr, &*aliasContext, options);
      auto response = co_await std::move(task);
      if (response.ok() && !conversation.empty()) {
        synthetic::orchestrator::recordConversationPin(
            models::family_latest::conversationPinKey(resolved->definition.id, conversation), resolved->model, rt::dateNow());
      }
      co_return response;
    }
    const auto dispatchContext = responses_native_headers::nativeHeaderUsageContext(req, rawRecord, context); const auto* dispatch = dispatchContext ? &*dispatchContext : nullptr;
    if (synthetic::orchestrator::isOrchestratorModel(requested) || synthetic::worker::isWorkerModel(requested)) {
      const auto stream = reqs::resolveResponsesStreamSettings(rawRecord, rawRecord);
      if (const auto* error = std::get_if<reqs::ResponsesStepNotOk>(&stream)) co_return error->response;
      if (const auto input = reqs::normalizeResponsesInput(rt::get(rawRecord, "input"));
          std::holds_alternative<reqs::ResponsesStepNotOk>(input))
        co_return std::get<reqs::ResponsesStepNotOk>(input).response;
      const auto* instructions = rt::get(rawRecord, "instructions");
      if (!rt::isNullish(instructions) && !instructions->is_string())
        co_return http::openaiError(400, "instructions must be a string", "invalid_request_error", {.param = "instructions"});
      const auto reasoning = request_policy::parseReasoningParam(rt::get(rawRecord, "reasoning"));
      if (const auto* error = std::get_if<request_policy::ParseFieldNotOk>(&reasoning))
        co_return http::openaiError(400, error->message, "invalid_request_error", {.param = "reasoning"});
      if (synthetic::worker::isWorkerModel(requested)) {
        co_return co_await synthetic::worker::handleWorkerResponses(req, std::move(rawRecord), dispatch);
      }
      auto task = synthetic::orchestrator::handleOrchestratorResponses(req, std::move(rawRecord), dispatch);
      co_return co_await std::move(task);
    }
    if (provider::venice::isVeniceModel(requested)) {
      auto selecting = provider::selection::loadProviderSelectionCached();
      const auto selection = co_await std::move(selecting);
      const bool enabled = provider::selection::isProviderEnabled(provider::venice::PROVIDER_ID, selection);
      if (enabled) { if (auto denial = co_await meteredDenial(dispatch, provider::venice::PROVIDER_ID, requested)) co_return std::move(*denial); }
      auto task = provider::venice::handleTextRequest(req, std::move(rawRecord), requested,
        provider::venice::Endpoint::responses, enabled, dispatch);
      co_return co_await std::move(task);
    }
    if (provider::gemini::isGeminiModel(requested)) {
      auto selectionTask = provider::selection::loadProviderSelectionCached();
      const auto selection = co_await std::move(selectionTask);
      if (provider::selection::isProviderEnabled("gemini", selection)) {
        auto task = provider::gemini::handleGeminiResponses(req, rawRecord, requested, dispatch);
        rt::Promise<rt::Response> pending(std::move(task));
        co_return co_await pending.wait();
      }
    }
    if (!requested.empty() && deepseek::waterfall::isDeepSeekWaterfallModel(requested)) { auto task = deepseek::waterfall_handler::handleDeepSeekWaterfallResponses(req, rawRecord, rawRecord, dispatch); rt::Promise<rt::Response> pending(std::move(task)); auto awaitedResult6 = co_await pending.wait(); co_return awaitedResult6; }
    if (!requested.empty() && deepseek::index::deepSeekUpstreamModelFor(requested)) {
      const auto selection = co_await provider::selection::loadProviderSelectionCached(); co_await rt::microtask();
      if (provider::selection::isProviderEnabled("deepseek", selection)) { if (auto denial = co_await meteredDenial(dispatch, "deepseek", requested)) co_return std::move(*denial); auto task = deepseek::handlers::handleDeepSeekResponses(req, rawRecord, requested, dispatch); rt::Promise<rt::Response> pending(std::move(task)); auto awaitedResult7 = co_await pending.wait(); co_return awaitedResult7; }
    }
    if (!requested.empty() && provider::lithos::lithosUpstreamModelFor(requested)) {
      const auto selection = co_await provider::selection::loadProviderSelectionCached(); co_await rt::microtask();
      if (provider::selection::isProviderEnabled("lithos", selection)) { if (auto denial = co_await meteredDenial(dispatch, "lithos", requested)) co_return std::move(*denial); auto task = provider::lithos_handlers::handleLithosResponses(req, rawRecord, requested, dispatch); rt::Promise<rt::Response> pending(std::move(task)); auto awaitedResult8 = co_await pending.wait(); co_return awaitedResult8; }
    }
    if (!requested.empty() && provider::cerebras::cerebrasUpstreamModelFor(requested)) {
      const auto selection = co_await provider::selection::loadProviderSelectionCached(); co_await rt::microtask();
      if (provider::selection::isProviderEnabled("cerebras", selection)) { if (auto denial = co_await meteredDenial(dispatch, "cerebras", requested)) co_return std::move(*denial); auto task = provider::cerebras_responses::handleCerebrasResponses(req, rawRecord, requested, dispatch); rt::Promise<rt::Response> pending(std::move(task)); auto awaitedResult9 = co_await pending.wait(); co_return awaitedResult9; }
    }
    if (!requested.empty()) {
      const auto selection = co_await provider::selection::loadProviderSelectionCached(); co_await rt::microtask();
      if (provider::selection::isProviderEnabled("openrouter", selection)) {
        auto resolveTask = provider::openrouter::resolveOpenRouterUpstreamModel(requested); rt::Promise<std::optional<std::string>> resolvePending(std::move(resolveTask)); const auto model = co_await resolvePending.wait();
        if (model && !model->empty()) { if (auto denial = co_await meteredDenial(dispatch, "openrouter", requested)) co_return std::move(*denial); auto task = provider::openrouter_handlers::handleOpenRouterResponses(req, rawRecord, requested, dispatch); rt::Promise<rt::Response> pending(std::move(task)); auto awaitedResult10 = co_await pending.wait(); co_return awaitedResult10; }
      }
    }
    const ResponsesTailOptions options;
    auto task = runResponsesTail(req, std::move(rawRecord), nullptr, dispatch, options);
    co_return co_await std::move(task);
  }
  rt::Task<rt::Response> runResponsesTelemetryBody(rt::Request req, std::optional<json::value> parsedBody, tel::UsageContext context) {
    std::optional<rt::Response> response; rt::Reason error;
    try {
      auto task = handleResponsesInternal(req, &context, parsedBody ? &*parsedBody : nullptr); rt::Promise<rt::Response> pending(std::move(task)); response = co_await pending.wait();
      auto nativeTask = responses_native_headers::nativeFailureAfterEarlyHeaders(req, *response, context); rt::Promise<rt::Response> nativePending(std::move(nativeTask)); auto awaitedResult12 = co_await nativePending.wait(); co_return awaitedResult12;
    }
    catch (...) { error = std::current_exception(); }
    if (error) {
      const auto downstream = openai::downstreamSignalFor(req, &context); std::optional<std::string> type;
      if (tel::isTimeoutFailure(error, downstream.reason())) type = "deadline"; else if (downstream.aborted()) type = "cancelled";
      if (!type) std::rethrow_exception(error);
      tel::recordStreamTerminalType(&context, *type); co_await tel::recordErrorUsage(&context).wait(); response = upstream_wire::toPreHeaderErrorResponse(error, *type, context.responseTelemetry ? context.responseTelemetry->provider.value_or("chatgpt_codex") : "chatgpt_codex");
    }
    auto task = responses_native_headers::nativeFailureAfterEarlyHeaders(req, *response, context); rt::Promise<rt::Response> pending(std::move(task)); auto awaitedResult13 = co_await pending.wait(); co_return awaitedResult13;
  }
}
void recordRemovedProviderCircuitTransition(const tel::UsageContext* context, const std::string& transition) { if (transition != "none") { tel::RecordRemovedProviderFieldsFields fields; fields.circuitTransition = transition; tel::recordRemovedProviderFields(context, fields); } }
rt::Task<rt::Response> runOrdinaryResponsesTail(rt::Request req, json::object rawRecord, ::uos::types::ResponsesRequest rawBody, const tel::UsageContext* context) {
  const ResponsesTailOptions options;
  auto task = runOrdinaryResponsesTail(std::move(req), std::move(rawRecord), std::move(rawBody), context, options);
  co_return co_await std::move(task);
}
rt::Task<rt::Response> runOrdinaryResponsesTail(rt::Request req, json::object rawRecord, ::uos::types::ResponsesRequest rawBody,
                                               const tel::UsageContext* context, ResponsesTailOptions options) {
  auto task = runResponsesTail(std::move(req), std::move(rawRecord), &rawBody, context, std::move(options));
  co_return co_await std::move(task);
}
rt::Task<rt::Response> runResponsesHandler(rt::Request req, const tel::UsageContext* context, const json::value* parsedBody) {
  const std::optional<json::value> body = parsedBody ? std::optional(*parsedBody) : std::nullopt;
  std::function<rt::Task<rt::Response>(tel::UsageContext)> run = [req, body](tel::UsageContext telemetry) { return runResponsesTelemetryBody(req, body, std::move(telemetry)); };
  const auto source = context ? std::optional(*context) : std::nullopt;
  auto task = tel::runWithResponseTelemetry(source, run); rt::Promise<rt::Response> pending(std::move(task)); auto awaitedResult16 = co_await pending.wait(); co_return awaitedResult16;
}
rt::Task<rt::Response> handleResponses(rt::Request req, const tel::UsageContext* context) {
  auto task = runResponsesHandler(req, context); rt::Response response = co_await std::move(task);
  co_await ::uos::catalog::index::attachCodexCatalogEtag(req, response);
  co_return response;
}
}

// Synthetic orchestrator implementation. It lives in this translation unit so every
// existing Responses/Chat test closure already links the route it exercises.
namespace uos::synthetic::orchestrator {
namespace {
  constexpr std::string_view RANKING_API_KEY_HEADER = "x-api-key";
  constexpr std::size_t MAX_AA_PAGES = 8;
  constexpr double AA_PAGE_TIMEOUT_MS = 4'000;
  inline const rt::KvKey RANKING_KV_KEY{"uos_ai", "orchestrator_ranking", "v1"};
  inline const rt::KvKey HEALTH_KV_KEY{"uos_ai", "orchestrator_model_health", "v1"};

  std::optional<Ranking> rankingMemo;
  double lastRankingRefreshAttemptMs = 0;

  json::object catalogContractJson(const CatalogContract& contract) {
    return json::object{{"context_window", contract.context_window},
                        {"reasoning_levels", json::value_from(contract.reasoning_levels)},
                        {"default_reasoning_level", contract.default_reasoning_level}};
  }

  Ranking parseStoredRanking(const rt::KvValue& value) {
    Ranking result;
    const auto raw = rt::storedJsonView(value);
    if (!raw.is_object()) return result;
    result.generated_at_ms = rt::getNumber(raw, "generated_at_ms").value_or(0);
    if (const auto* rows = rt::getArray(raw, "rows")) {
      std::map<std::string, double> slugScores;
      for (const auto& row : *rows) {
        const auto slug = rt::getString(row, "slug");
        const auto score = rt::getNumber(row, "score");
        if (!slug || !score || !rt::Number::isFinite(*score)) continue;
        const std::string trimmed = rt::trim(*slug);
        if (!aliasGatewayId(trimmed)) continue;
        insertBoundedRankingScore(slugScores, trimmed, *score);
      }
      for (const auto& [slug, score] : slugScores) {
        const auto mapped = aliasGatewayId(slug);
        if (!mapped) continue;
        auto found = result.scores.find(*mapped);
        if (found == result.scores.end() || score > found->second) result.scores[*mapped] = score;
      }
    }
    if (const auto* rows = rt::getArray(raw, "worker_benchmarks")) {
      for (const auto& row : *rows) {
        const auto id = rt::getString(row, "id");
        const auto score = rt::getNumber(row, "intelligence");
        if (!id || !score || !worker::usableMeasurement(*score) || *score == 0) continue;
        const auto key = worker::benchmarkKeyFromAaSlug(*id);
        if (!key) continue;
        auto speed = rt::getNumber(row, "output_tokens_per_second");
        if (speed && (!worker::usableMeasurement(*speed) || *speed == 0)) speed.reset();
        auto cost = rt::getNumber(row, "cost_per_task");
        if (cost && (!worker::usableMeasurement(*cost) || *cost == 0)) cost.reset();
        worker::insertBenchmark(result.workerBenchmarks, *key, {*score, speed, cost});
      }
    }
    if (!result.workerBenchmarks.empty()) {
      result.workerBenchmarksGeneratedAtMs = rt::getNumber(raw, "worker_benchmarks_generated_at_ms").value_or(result.generated_at_ms);
      result.workerBenchmarkSource = "kv";
    }
    if (const auto* contractRaw = rt::get(raw, "contract")) result.contract = parseCatalogContract(*contractRaw);
    if (!result.scores.empty()) result.source = "kv";
    return result;
  }

  rt::Task<Ranking> readStoredRanking(std::shared_ptr<rt::Kv> kv) {
    if (!kv) co_return Ranking{};
    const rt::KvGetOptions options{.consistency = rt::KvConsistencyLevel::strong};
    auto reading = kv->get(RANKING_KV_KEY, options);
    const auto entry = co_await std::move(reading);
    co_return parseStoredRanking(entry.value);
  }

  rt::Task<void> storeRanking(std::shared_ptr<rt::Kv> kv, const Ranking& ranking) {
    if (!kv) co_return;
    std::map<std::string, double> slugScores;
    for (const auto& [gateway, score] : ranking.scores) {
      if (!rt::Number::isFinite(score)) continue;
      const auto slug = models::family_latest::aaSlugForGatewayModelId(gateway);
      if (!slug) continue;
      insertBoundedRankingScore(slugScores, *slug, score);
    }
    json::array rows;
    for (const auto& [slug, score] : slugScores) rows.push_back(json::object{{"slug", slug}, {"score", score}});
    json::object stored{{"generated_at_ms", ranking.generated_at_ms}, {"rows", std::move(rows)}};
    json::array benchmarkRows;
    for (const auto& [id, benchmark] : ranking.workerBenchmarks) {
      json::object row{{"id", id}, {"intelligence", benchmark.intelligence}};
      if (benchmark.outputTokensPerSecond) row["output_tokens_per_second"] = *benchmark.outputTokensPerSecond;
      if (benchmark.costPerTask) row["cost_per_task"] = *benchmark.costPerTask;
      benchmarkRows.push_back(std::move(row));
    }
    if (!benchmarkRows.empty()) {
      stored["worker_benchmarks"] = std::move(benchmarkRows);
      stored["worker_benchmarks_generated_at_ms"] = ranking.workerBenchmarksGeneratedAtMs;
    }
    stored["contract"] = catalogContractJson(catalogContract());
    const rt::KvValue value{json::object(stored)};
    (void)co_await kv->set(RANKING_KV_KEY, value);
  }

  rt::Task<void> persistCatalogContract(const CatalogContract& contract) {
    try {
      auto kvPromise = kv::getKv();
      std::shared_ptr<rt::Kv> kv = co_await kvPromise.wait();
      if (!kv) co_return;
      const rt::KvGetOptions options{.consistency = rt::KvConsistencyLevel::strong};
      for (std::size_t attempt = 0; attempt < 4; ++attempt) {
        auto reading = kv->get(RANKING_KV_KEY, options);
        const auto entry = co_await std::move(reading);
        json::object stored{{"generated_at_ms", 0.0}, {"rows", json::array{}}};
        const auto raw = rt::storedJsonView(entry.value);
        if (raw.is_object()) stored = raw.as_object();
        if (!rt::hasOwn(stored, "generated_at_ms")) stored["generated_at_ms"] = 0.0;
        if (!rt::hasOwn(stored, "rows")) stored["rows"] = json::array{};
        if (const auto* existing = rt::get(stored, "contract")) {
          const auto parsed = parseCatalogContract(*existing);
          if (parsed == contract) {
            if (rankingMemo) rankingMemo->contract = contract;
            co_return;
          }
        }
        stored["contract"] = catalogContractJson(contract);
        auto operation = kv->atomic();
        operation->check(entry).set(RANKING_KV_KEY, rt::KvValue(json::object(stored)));
        const auto committed = co_await operation->commit();
        if (committed.ok) {
          if (rankingMemo) rankingMemo->contract = contract;
          co_return;
        }
      }
    } catch (...) {
      // The catalog contract is advisory; losing a persisted update must not
      // cancel inference.
    }
  }

  rt::Task<std::optional<json::value>> fetchAaPage(const std::string& key, int page) {
    rt::RequestInit init;
    init.method = "GET";
    init.headers = rt::Headers{{"accept", "application/json"}, {std::string(RANKING_API_KEY_HEADER), key}};
    init.signal = rt::AbortSignal::timeout(AA_PAGE_TIMEOUT_MS);
    rt::RequestInfo input(std::string(RANKING_API) + "?page=" + rt::numberToString(page));
    rt::Response response = co_await rt::fetch(std::move(input), std::move(init));
    if (!response.ok()) co_return std::nullopt;
    auto text = co_await response.text();
    try {
      co_return rt::jsonParse(text);
    } catch (...) {
      co_return std::nullopt;
    }
  }

  rt::Task<Ranking> refreshRanking(std::shared_ptr<rt::Kv> kv, const std::string& key, const Ranking& previous) {
    json::array pages;
    for (int page = 1; page <= static_cast<int>(MAX_AA_PAGES); ++page) {
      auto value = co_await fetchAaPage(key, page);
      // Treat a failed page as a failed refresh so the last-good ranking is not
      // replaced by a prefix of the paginated result.
      if (!value) co_return previous;
      pages.push_back(*value);
      const auto* pagination = rt::getObject(*value, "pagination");
      if (pagination) {
        if (const auto hasMore = rt::getBool(*pagination, "has_more"); hasMore && !*hasMore) break;
        if (const auto totalPages = rt::getNumber(*pagination, "total_pages"); totalPages && page >= *totalPages) break;
      }
      const auto* data = rt::getArray(*value, "data");
      if (!data || data->empty()) break;
    }
    if (pages.empty()) co_return previous;
    auto scores = parseAaRanking(pages);
    auto benchmarks = worker::benchmarksFromPages(pages);
    if (scores.empty() && benchmarks.empty()) co_return previous;
    const double now = rt::dateNow();
    auto updated = previous;
    if (!scores.empty()) {
      updated.scores = std::move(scores);
      updated.generated_at_ms = now;
      updated.source = "artificial_analysis";
      updated.contract = resolvedCatalogContract();
    }
    if (!benchmarks.empty()) {
      updated.workerBenchmarks = std::move(benchmarks);
      updated.workerBenchmarksGeneratedAtMs = now;
      updated.workerBenchmarkSource = "artificial_analysis";
    }
    co_await storeRanking(kv, updated);
    co_return updated;
  }
}

bool hasUnscoredStableId(const Ranking& ranking, const std::vector<std::string>& stableIds) {
  for (const auto& id : stableIds) {
    const auto canonical = models::family_latest::canonicalGatewayModelId(id, true);
    if (!canonical) continue;
    if (!rankingScoreFor(ranking.scores, *canonical)) return true;
  }
  return false;
}

rt::Task<Ranking> loadRanking(const std::vector<std::string>& knownStableIds, bool wantsWorkerBenchmarks) {
  auto kvPromise = kv::getKv();
  std::shared_ptr<rt::Kv> kv = co_await kvPromise.wait();
  if (!rankingMemo) {
    rankingMemo = co_await readStoredRanking(kv);
    if (rankingMemo->contract && !resolvedCatalogContract()) rememberCatalogContract(*rankingMemo->contract);
  }
  const double now_ms = rt::dateNow();
  const bool has_generated = rankingMemo->generated_at_ms > 0;
  const double age_ms = has_generated ? now_ms - rankingMemo->generated_at_ms : RANKING_TTL_MS;
  const bool cache_fresh = has_generated && age_ms < RANKING_TTL_MS;
  const bool has_unscored = hasUnscoredStableId(*rankingMemo, knownStableIds);
  // A newly released stable model can trigger an early live fetch when the
  // cached ranking is over an hour old; otherwise the 24h cache stands. A
  // failed fetch keeps the last-good ranking regardless of its age.
  const bool due_for_new_model = has_unscored && (!has_generated || age_ms >= RANKING_REFRESH_MIN_AGE_MS);
  const bool worker_due = wantsWorkerBenchmarks &&
    (now_ms - rankingMemo->workerBenchmarksGeneratedAtMs >= RANKING_TTL_MS ||
     // Also covers an empty table and rows stored before task costs were kept.
     std::none_of(rankingMemo->workerBenchmarks.begin(), rankingMemo->workerBenchmarks.end(),
                  [](const auto& entry) { return entry.second.costPerTask.has_value(); }));
  if (cache_fresh && !due_for_new_model && !worker_due) co_return *rankingMemo;
  if (lastRankingRefreshAttemptMs > 0 && now_ms >= lastRankingRefreshAttemptMs &&
      now_ms - lastRankingRefreshAttemptMs < RANKING_REFRESH_MIN_AGE_MS)
    co_return *rankingMemo;
  const auto key = rt::env::get(std::string(RANKING_ENV));
  if (!key || key->empty()) co_return *rankingMemo;
  lastRankingRefreshAttemptMs = now_ms;
  try {
    Ranking refreshed = co_await refreshRanking(kv, *key, *rankingMemo);
    if (!refreshed.scores.empty() || !refreshed.workerBenchmarks.empty()) rankingMemo = std::move(refreshed);
  } catch (...) {
    // A failed fetch keeps the cached scores and current order; the attempt
    // timestamp above prevents another fetch for an hour.
  }
  co_return *rankingMemo;
}

void resetRankingForTest() {
  rankingMemo.reset();
  lastRankingRefreshAttemptMs = 0;
  resetCatalogContractForTest();
}

bool isCooldownFailureClass(std::string_view value) {
  static constexpr std::array<std::string_view, 7> classes{
    "rate_limit", "auth", "model_not_found", "upstream", "translation", "transport", "stream"};
  return std::find(classes.begin(), classes.end(), value) != classes.end();
}

std::optional<std::string> cooldownProvider(std::string_view model) {
  if (const auto parsed = models::family_latest::parseStableFamilyId(model)) return parsed->provider;
  return std::nullopt;
}

std::vector<ModelCooldown> parseCooldowns(const rt::KvValue& value, double now_ms,
                                          const std::unordered_set<std::string>* allowed = nullptr) {
  std::vector<ModelCooldown> result;
  const auto raw = rt::storedJsonView(value);
  if (!raw.is_object()) return result;
  const auto* rows = rt::getArray(raw, "rows");
  if (!rows) return result;
  for (const auto& row : *rows) {
    const auto model = rt::getString(row, "model");
    const auto failure = rt::getString(row, "failure_class");
    const auto until = rt::getNumber(row, "until_ms");
    if (!model || !failure || !until || !rt::Number::isFinite(*until) || *until <= now_ms) continue;
    if (allowed && !allowed->contains(std::string(*model))) continue;
    const auto provider = cooldownProvider(*model);
    if (!provider || !isCooldownFailureClass(*failure)) continue;
    // Legacy global Claude rate limits can outlive the account or its model-specific proof.
    if (*provider == "claude_code" && *failure == "rate_limit") continue;
    std::optional<std::string> generation;
    if (const auto generation_value = rt::getString(row, "generation"); generation_value && generation_value->size() <= 512) generation = std::string(*generation_value);
    result.push_back(ModelCooldown{std::string(*model), std::string(*failure), *until, std::move(generation)});
    if (result.size() >= MAX_COOLDOWNS) break;
  }
  return result;
}

rt::Task<std::vector<ModelCooldown>> loadCooldowns(const std::vector<const CandidateDefinition*>* candidates) {
  std::unordered_set<std::string> allowed;
  const std::unordered_set<std::string>* allowedPtr = nullptr;
  if (candidates) {
    for (const auto* value : *candidates) if (value) allowed.emplace(value->id);
    allowedPtr = &allowed;
  }
  try {
    auto kvPromise = kv::getKv();
    std::shared_ptr<rt::Kv> kv = co_await kvPromise.wait();
    if (!kv) co_return std::vector<ModelCooldown>{};
    const rt::KvGetOptions options{.consistency = rt::KvConsistencyLevel::strong};
    auto reading = kv->get(HEALTH_KV_KEY, options);
    const auto entry = co_await std::move(reading);
    co_return parseCooldowns(entry.value, rt::dateNow(), allowedPtr);
  } catch (...) {
    // Availability evidence is a hint; a KV failure must not cancel inference.
    co_return std::vector<ModelCooldown>{};
  }
}

rt::Task<void> storeCooldown(ModelCooldown cooldown) {
  if (!cooldownProvider(cooldown.model) || cooldown.until_ms <= 0) co_return;
  try {
    auto kvPromise = kv::getKv();
    std::shared_ptr<rt::Kv> kv = co_await kvPromise.wait();
    if (!kv) co_return;
    const rt::KvGetOptions options{.consistency = rt::KvConsistencyLevel::strong};
    for (std::size_t attempt = 0; attempt < MAX_COOLDOWN_CAS_ATTEMPTS; ++attempt) {
      auto reading = kv->get(HEALTH_KV_KEY, options);
      const auto entry = co_await std::move(reading);
      const double now_ms = rt::dateNow();
      auto next = parseCooldowns(entry.value, now_ms);
      next.erase(std::remove_if(next.begin(), next.end(), [&](const auto& row) { return row.model == cooldown.model; }), next.end());
      if (cooldown.until_ms > now_ms) next.push_back(cooldown);
      std::stable_sort(next.begin(), next.end(), [](const auto& left, const auto& right) { return left.until_ms < right.until_ms; });
      if (next.size() > MAX_COOLDOWNS) next.resize(MAX_COOLDOWNS);
      json::array rows;
      for (const auto& row : next) {
        json::object value{{"model", row.model}, {"failure_class", row.failure_class}, {"until_ms", row.until_ms}};
        if (row.generation) value["generation"] = *row.generation;
        rows.push_back(std::move(value));
      }
      const rt::KvValue value(json::object{{"rows", std::move(rows)}});
      auto operation = kv->atomic();
      operation->check(entry).set(HEALTH_KV_KEY, value);
      auto committing = operation->commit();
      const auto committed = co_await std::move(committing);
      if (committed.ok) co_return;
    }
  } catch (...) {
    // A cooldown is advisory; losing it must not fail the request or a fallback.
  }
}

rt::Task<void> filterUnavailableCandidates(std::vector<const CandidateDefinition*>& plan,
                                           const openai_telemetry::UsageContext* usageContext,
                                           std::map<std::string, std::string>* skipped_reasons,
                                           bool record_catalog_cooldowns = true) {
  const auto has = [&plan](std::string_view provider) {
    return std::any_of(plan.begin(), plan.end(), [provider](const auto* value) { return value->provider == provider; });
  };
  const auto erase = [&plan, &skipped_reasons](std::string_view provider, std::string_view reason) {
    for (const auto* value : plan) {
      if (value->provider != provider) continue;
      if (skipped_reasons) skipped_reasons->insert_or_assign(std::string(value->id), std::string(reason));
    }
    plan.erase(std::remove_if(plan.begin(), plan.end(), [provider](const auto* value) { return value->provider == provider; }), plan.end());
  };
  const auto now_ms = rt::dateNow();
  const auto record_missing = [&](const CandidateDefinition& candidate) {
    return storeCooldown(ModelCooldown{std::string(candidate.id), failureClassName(FailureClass::model_not_found),
                                       now_ms + cooldownDurationMs(FailureClass::model_not_found), std::nullopt});
  };

  if (has("codex")) {
    std::vector<std::string> accountIds;
    try {
      auto entry = co_await codex::auth::getAuthPoolEntry();
      std::unordered_set<std::string> seen;
      for (const auto& account : entry.pool.accounts) {
        if (account.disabled.value_or(false) || account.account_id.empty()) continue;
        if (seen.insert(account.account_id).second) accountIds.push_back(account.account_id);
      }
    } catch (...) {
    }
    if (accountIds.empty()) {
      erase("codex", "codex_accounts_unavailable");
    } else {
      // The ordinary tail validates a Codex model against this same full
      // snapshot before it opens any upstream request. Match that rule here so
      // an id the catalog no longer publishes is skipped instead of spending a
      // dispatch on a local 404. Only a non-empty, readable catalog can prove
      // absence; a cold or failed read leaves the candidate for dispatch.
      std::optional<models::codex_models::CodexModelsSnapshot> catalog;
      try {
        catalog = co_await models::codex_models_fetch::loadCodexModelsSnapshot();
      } catch (...) {
      }
      std::unordered_set<std::string> catalogIds;
      bool catalogHasModels = false;
      if (catalog) {
        std::vector<std::string> hidden;
        try {
          if (auto full = co_await models::codex_models_fetch::loadFullCodexModelsSnapshot())
            hidden = models::family_latest::hiddenCodexModelIds(*full);
        } catch (...) {
        }
        if (const auto* rows = rt::getArray(*catalog, "models"); rows && !rows->empty()) {
          catalogHasModels = true;
          for (const auto& row : *rows) {
            if (!row.is_object()) continue;
            if (models::family_latest::isHiddenCodexRecord(row.get_object())) continue;
            if (const auto id = request_policy::modelIdFromSnapshotRecord(row.get_object())) {
              if (std::find(hidden.begin(), hidden.end(), *id) != hidden.end()) continue;
              catalogIds.insert(*id);
            }
          }
        }
      }
      const auto listedInCatalog = [&](std::string_view id) {
        if (!catalog || !catalogHasModels) return true;
        return catalogIds.contains(std::string(id));
      };
      (void)co_await models::codex_models_availability::loadCodexAccountModels();
      for (auto it = plan.begin(); it != plan.end();) {
        const auto* value = *it;
        if (value->provider == "codex") {
          if (!listedInCatalog(value->id) && !request_policy::isAdditionalTrustedCodexModel(std::string(value->id))) {
            if (skipped_reasons) skipped_reasons->insert_or_assign(std::string(value->id), "codex_catalog_missing");
            if (record_catalog_cooldowns) co_await record_missing(*value);
            it = plan.erase(it);
            continue;
          }
          const auto unavailable = models::codex_models_availability::codexModelUnavailableAccounts(std::string(value->id), accountIds);
          if (unavailable.size() >= accountIds.size()) {
            if (skipped_reasons) skipped_reasons->insert_or_assign(std::string(value->id), "codex_model_unavailable");
            it = plan.erase(it);
            continue;
          }
        }
        ++it;
      }
    }
  }

  if (has("claude_code")) {
    bool claude_configured = true;
    std::string claude_unavailable_reason = "claude_accounts_unavailable";
    try {
      auto kvPromise = kv::getKv();
      std::shared_ptr<rt::Kv> kv = co_await kvPromise.wait();
      if (!kv) {
        claude_configured = false;
      } else {
        const auto store = co_await provider::claude_code_accounts::loadClaudeCodeAccountStore(kv);
        claude_configured = std::any_of(store.accounts.begin(), store.accounts.end(), [](const auto& account) { return !account.disabled; });
        if (claude_configured && usageContext && usageContext->keyId && !usageContext->keyId->empty()) {
          const auto policy = co_await provider::claude_code_access::loadClaudeCodeAccessPolicy(kv);
          if (std::find(policy.allowed_key_ids.begin(), policy.allowed_key_ids.end(), *usageContext->keyId) ==
              policy.allowed_key_ids.end()) {
            claude_configured = false;
            claude_unavailable_reason = "claude_key_not_allowed";
          }
        }
      }
    } catch (...) {
      claude_configured = false;
    }
    if (!claude_configured) {
      erase("claude_code", claude_unavailable_reason);
    } else {
      std::optional<provider::claude_code_models::ClaudeCodeModelsSnapshot> catalog;
      try {
        catalog = co_await provider::claude_code_models::fetchClaudeCodeModels();
      } catch (...) {
      }
      // A successful but empty catalog is not evidence that the account lacks
      // every Claude model. Absence is only definitive for a non-empty, fresh
      // snapshot; a failed or stale read falls through to dispatch.
      if (catalog && !catalog->stale.value_or(false) && !catalog->models.empty()) {
        const auto contains = [&catalog](std::string_view id) {
          return std::any_of(catalog->models.begin(), catalog->models.end(), [id](const auto& model) { return model.id == id; });
        };
        for (auto it = plan.begin(); it != plan.end();) {
          if ((*it)->provider == "claude_code" && !contains((*it)->id)) {
            if (skipped_reasons) skipped_reasons->insert_or_assign(std::string((*it)->id), "claude_catalog_missing");
            if (record_catalog_cooldowns) co_await record_missing(**it);
            it = plan.erase(it);
            continue;
          }
          ++it;
        }
      }
    }
  }

}

rt::Task<std::optional<std::string>> providerGeneration(const CandidateDefinition& candidate_value) {
  try {
    if (candidate_value.provider == "codex") {
      auto entry = co_await codex::auth::getAuthPoolEntry();
      if (entry.entry && entry.entry->versionstamp) co_return std::string("codex:") + *entry.entry->versionstamp;
      co_return std::nullopt;
    }
    auto kvPromise = kv::getKv();
    std::shared_ptr<rt::Kv> kv = co_await kvPromise.wait();
    if (!kv) co_return std::nullopt;
    if (candidate_value.provider == "claude_code") {
      auto reading = provider::claude_code_accounts::readClaudeCodeAccountStore(kv);
      const auto store = co_await std::move(reading);
      if (!store) co_return std::nullopt;
      std::string active;
      if (store->active_account_id) active = *store->active_account_id;
      for (const auto& account : store->accounts) {
        if (!active.empty() && account.account_id != active) continue;
        co_return std::string("claude:") + account.evidence_generation + ":" + rt::numberToString(store->updated_at_ms);
      }
      co_return std::string("claude:") + rt::numberToString(store->updated_at_ms);
    }
  } catch (...) {
  }
  co_return std::nullopt;
}

}

namespace uos::synthetic::orchestrator {
namespace {
  namespace rs = responses_stream;
  namespace fs = responses_failover_stream;

  std::string providerRoute(std::string_view provider) {
    if (provider == "codex") return "chatgpt_codex";
    if (provider == "claude_code") return "claude_code";
    return std::string(provider);
  }

  rt::Response unsupportedEffortResponse(const std::string& effort) {
    std::vector<std::string> levels;
    for (const auto level : REASONING_LEVELS) levels.emplace_back(level);
    return http::openaiError(400, "The model '" + std::string(MODEL_ID) + "' supports reasoning efforts " + rt::join(levels, ", ") +
                                      "; '" + effort + "' is not supported.", "unsupported_reasoning_effort",
                             {.param = std::optional<std::string>("reasoning.effort")});
  }

  rt::Response unavailableResponse(const std::string& message = "No orchestrator subscription candidate is enabled and configured.") {
    return http::openaiError(503, message, "orchestrator_unavailable", {.type = "server_error"});
  }

  rt::Response coolingDownResponse(double retry_at_ms) {
    rt::Headers headers;
    const double seconds = std::max(1.0, std::ceil((retry_at_ms - rt::dateNow()) / 1000.0));
    headers.set("Retry-After", rt::numberToString(seconds));
    return http::openaiError(503, "Every orchestrator candidate is cooling down after an availability failure.", "orchestrator_cooling_down",
                             {.type = "server_error", .headers = std::move(headers)});
  }

  rt::Response decorate(rt::Response response, std::string_view requested, std::string_view served,
                        const std::vector<std::string>& attempts, std::string_view provider) {
    const std::string attempted = rt::join(attempts, ",");
    // Keep the response identity used by upstream error diagnostics and native compaction.
    auto& headers = response.headers();
    headers.set("x-uos-orchestrator-requested", std::string(requested));
    headers.set("x-uos-orchestrator-attempts", attempted);
    if (!served.empty()) headers.set("x-uos-orchestrator-served", std::string(served));
    if (!provider.empty() && !headers.get("x-uos-upstream")) headers.set("x-uos-upstream", std::string(provider));
    return response;
  }

  rt::Task<std::string> responseErrorCode(const rt::Response& response) {
    if (response.status() < 400) co_return std::string{};
    try {
      auto clone = response.clone();
      const auto text = co_await clone.text();
      const auto payload = rt::jsonParse(text);
      if (const auto* error = rt::getObject(payload, "error")) {
        if (isRequestRejectionStatus(response.status())) {
          if (const auto code = requestFailureCode(*error)) co_return std::string(*code);
        }
        if (const auto code = rt::getString(*error, "code")) co_return std::string(*code);
      }
    } catch (...) {
    }
    co_return std::string{};
  }

  struct Gated {
    bool committed = false;
    rt::Response response;
    std::optional<FailureClass> request_failure{};
  };

  rt::Task<Gated> gateStreamingHop(rt::Response response, rt::AbortSignal signal) {
    if (!response.ok() || !response.body() || !rt::includes(response.headers().get("content-type").value_or(""), "text/event-stream")) {
      co_return Gated{true, std::move(response)};
    }
    auto iterator = rs::readResponsesStream(*response.body(), signal);
    std::optional<fs::PreparedResponsesStream> prepared;
    rt::Reason error;
    try {
      auto task = fs::prepareResponsesStreamForCommit(iterator);
      prepared = co_await std::move(task);
    } catch (...) {
      error = std::current_exception();
    }
    if (error) {
      try { co_await iterator.return_(); } catch (...) {}
      if (signal.aborted()) std::rethrow_exception(error);
      co_return Gated{false, std::move(response)};
    }
    if (!prepared->semantic && prepared->terminal && (prepared->terminal->type == "response.failed" || prepared->terminal->type == "error")) {
      auto rejection = responses_attempts::orchestratorRequestRejection(*prepared->terminal, response.headers());
      try { co_await iterator.return_(); } catch (...) {}
      co_await rt::microtask();
      if (rejection) {
        const auto code = co_await responseErrorCode(*rejection);
        const auto failure = failureClassForStatus(rejection->status(), code);
        co_return Gated{false, std::move(*rejection), failure};
      }
      co_return Gated{false, std::move(response)};
    }
    co_return Gated{true, responses_replay::replayPreparedResponses(std::move(response), *prepared)};
  }

  rt::Task<rt::Response> defaultDispatch(rt::Request req, std::string model, json::object rawRecord,
                                         const openai_telemetry::UsageContext* usageContext, bool& semantic) {
    rawRecord["model"] = model;
    openai_telemetry::UsageContext context;
    if (usageContext) context = *usageContext;
    // Even a direct handler call with no telemetry context must disable the
    // ordinary paid fallback; an unset context is otherwise admitted.
    context.paidFallbackEnabled = false;
    const responses_handler::ResponsesTailOptions options{.onOrchestratorSemanticOutput = [&semantic] { semantic = true; }};
    co_return co_await responses_handler::runOrdinaryResponsesTail(req, rawRecord, rawRecord, &context, options);
  }

  struct Attempt {
    AttemptDisposition disposition = AttemptDisposition::retry;
    FailureClass failure_class = FailureClass::upstream;
    rt::Response response;
    bool recordSharedCooldown = true;
  };

  rt::Task<Attempt> attemptCandidate(const OrchestratorOptions& options, rt::Request req, const CandidateDefinition& candidate_value,
                                     json::object rawRecord, const openai_telemetry::UsageContext* usageContext) {
    std::optional<rt::Response> response;
    rt::Reason error;
    bool semantic = false;
    const auto downstream = openai::downstreamSignalFor(req, usageContext);
    try {
      auto task = options.dispatch ? options.dispatch(req, candidate_value, std::string(candidate_value.id), std::move(rawRecord), usageContext)
                                   : defaultDispatch(req, std::string(candidate_value.id), std::move(rawRecord), usageContext, semantic);
      response = co_await std::move(task);
    } catch (...) {
      error = std::current_exception();
    }
    if (semantic && error) std::rethrow_exception(error);
    if (error) {
      if (downstream.aborted()) std::rethrow_exception(error);
      co_return Attempt{AttemptDisposition::retry, FailureClass::transport, unavailableResponse("The orchestrator candidate failed before responding.")};
    }
    if (deepseek::context_admission_failure::isLocalContextAdmissionFailure(*response)) {
      upstream_wire::cancelResponseBody(*response);
      co_return Attempt{AttemptDisposition::retry, FailureClass::context_window, std::move(*response), false};
    }
    const auto code = co_await responseErrorCode(*response);
    const auto disposition = attemptDisposition(response->status(), code, semantic);
    if (disposition != AttemptDisposition::delivered) {
      const bool principalDenied = candidate_value.provider == "claude_code" && response->status() == 403 && code == "claude_code_access_denied";
      co_return Attempt{disposition, failureClassForStatus(response->status(), code), std::move(*response), !principalDenied};
    }
    auto gated = co_await gateStreamingHop(std::move(*response), downstream);
    if (!gated.committed) {
      if (gated.request_failure && !semantic)
        co_return Attempt{AttemptDisposition::retry, *gated.request_failure, std::move(gated.response), false};
      co_return Attempt{semantic ? AttemptDisposition::committed_failure : AttemptDisposition::retry, FailureClass::stream,
                        unavailableResponse("The orchestrator candidate ended its stream unexpectedly.")};
    }
    co_return Attempt{AttemptDisposition::delivered, FailureClass::upstream, std::move(gated.response)};
  }

  rt::Task<void> suppressCandidate(const CandidateDefinition& candidate_value, FailureClass failure_class, const rt::Headers& headers,
                                   double now_ms, std::optional<std::string> generation) {
    // The Claude pool already enforces Retry-After and exact-model exhaustion for eligible accounts.
    if (candidate_value.provider == "claude_code" && failure_class == FailureClass::rate_limit) co_return;
    double until_ms = now_ms + cooldownDurationMs(failure_class);
    if (failure_class == FailureClass::rate_limit) {
      if (const auto retry = retryAfterMs(headers, now_ms)) until_ms = now_ms + *retry;
    } else if (failure_class == FailureClass::auth) {
      until_ms = now_ms + (generation ? 30 * 24 * 60 * 60'000.0 : 12 * 60 * 60'000.0);
    }
    if (until_ms <= now_ms) co_return;
    co_await storeCooldown(ModelCooldown{std::string(candidate_value.id), failureClassName(failure_class), until_ms, std::move(generation)});
  }

  struct RuntimeCandidate {
    std::string id;
    std::string provider;
    double released_at = 0;
    std::string max_reasoning_level;
    std::vector<std::string> reasoning_levels;
    std::vector<std::string_view> reasoning_level_views;
    CandidateDefinition definition;
    RuntimeCandidate(std::string id_value, std::string provider_value, double released_at_value, double context_window,
                     std::string max_level, std::vector<std::string> advertised_levels)
        : id(std::move(id_value)), provider(std::move(provider_value)), released_at(released_at_value),
          max_reasoning_level(std::move(max_level)), reasoning_levels(std::move(advertised_levels)) {
      reasoning_level_views.reserve(reasoning_levels.size());
      for (const auto& level : reasoning_levels) reasoning_level_views.emplace_back(level);
      definition = CandidateDefinition{std::string_view(id), std::string_view(provider), context_window,
                                       std::string_view(max_reasoning_level),
                                       std::span<const std::string_view>(reasoning_level_views), released_at};
    }
  };

  struct RuntimeCandidates {
    std::vector<std::unique_ptr<RuntimeCandidate>> owned;
    std::vector<const CandidateDefinition*> definitions;
    std::map<std::string, const CandidateDefinition*> byId;
    std::vector<std::string> rankingIds;
    const CandidateDefinition* olderPin = nullptr;
  };

  std::vector<std::string> normalizedReasoningLevels(const std::vector<std::string>& levels) {
    std::vector<std::pair<int, std::string>> ranked;
    for (const auto& level : levels) {
      const std::string normalized = rt::toLowerCase(rt::trim(level));
      const int rank = reasoningLevelRank(normalized);
      if (rank < 0) continue;
      if (std::any_of(ranked.begin(), ranked.end(), [rank](const auto& entry) { return entry.first == rank; })) continue;
      ranked.emplace_back(rank, normalized);
    }
    std::sort(ranked.begin(), ranked.end(), [](const auto& left, const auto& right) { return left.first < right.first; });
    std::vector<std::string> result;
    result.reserve(ranked.size());
    for (auto& [rank, level] : ranked) {
      (void)rank;
      result.push_back(std::move(level));
    }
    return result;
  }

  std::string highestCandidateEffort(const std::vector<std::string>& levels, std::string fallback) {
    if (!levels.empty()) return levels.back();
    return fallback;
  }

  const json::object* findCodexRuntimeRecord(const std::optional<models::codex_models::CodexModelsSnapshot>& snapshot, std::string_view id) {
    if (!snapshot) return nullptr;
    const auto* rows = rt::getArray(*snapshot, "models");
    if (!rows) return nullptr;
    for (const auto& row : *rows) {
      if (!row.is_object()) continue;
      const auto* record = &row.as_object();
      if (models::family_latest::isHiddenCodexRecord(*record)) continue;
      const auto record_id = request_policy::modelIdFromSnapshotRecord(*record);
      if (record_id && std::string_view(*record_id) == id) return record;
    }
    return nullptr;
  }

  const provider::claude_code_models::ClaudeCodeModel* findClaudeRuntimeModel(
      const std::optional<provider::claude_code_models::ClaudeCodeModelsSnapshot>& snapshot, std::string_view id) {
    if (!snapshot) return nullptr;
    for (const auto& model : snapshot->models) if (model.id == id) return &model;
    return nullptr;
  }

  struct RuntimeModelDetails {
    double context_window = 0;
    std::vector<std::string> reasoning_levels;
    std::string max_effort;
  };

  std::optional<RuntimeModelDetails> runtimeModelDetails(
      std::string_view provider, std::string_view id,
      const std::optional<models::codex_models::CodexModelsSnapshot>& codex,
      const std::optional<provider::claude_code_models::ClaudeCodeModelsSnapshot>& claude,
      std::string fallback_effort) {
    RuntimeModelDetails details;
    if (provider == "codex") {
      const auto* record = findCodexRuntimeRecord(codex, id);
      if (!record) return std::nullopt;
      details.context_window = liveCodexContextWindow(*record);
      const auto reasoning = request_policy::getCodexModelReasoning(std::optional<json::object>(*record));
      details.reasoning_levels = normalizedReasoningLevels(reasoning.levels);
      details.max_effort = highestCandidateEffort(details.reasoning_levels, std::move(fallback_effort));
      return details;
    }
    if (provider == "claude_code") {
      const auto* model = findClaudeRuntimeModel(claude, id);
      if (!model) return std::nullopt;
      details.context_window = liveClaudeContextWindow(*model);
      details.reasoning_levels = normalizedReasoningLevels(provider::claude_code_models::claudeCodeReasoningLevels(*model));
      details.max_effort = highestCandidateEffort(details.reasoning_levels, std::move(fallback_effort));
      return details;
    }
    return std::nullopt;
  }

  std::optional<double> codexRecordTimestampSeconds(const json::object* record) {
    if (!record) return std::nullopt;
    for (const auto* key : {"created", "created_at", "released_at", "release_date"}) {
      if (const auto number = rt::getNumber(*record, key); number && rt::Number::isFinite(*number) && *number > 0) {
        return *number > 1e12 ? std::optional<double>(*number / 1000.0) : std::optional<double>(*number);
      }
      if (const auto text = rt::getString(*record, key); text && !text->empty()) {
        const double parsed = rt::Date::parse(*text);
        if (rt::Number::isFinite(parsed) && parsed > 0) return parsed / 1000.0;
      }
    }
    return std::nullopt;
  }

  double releasedAtSeconds(std::string_view provider, std::string_view id,
                           const std::optional<models::codex_models::CodexModelsSnapshot>& codex,
                           const std::optional<provider::claude_code_models::ClaudeCodeModelsSnapshot>& claude) {
    if (provider == "claude_code") {
      if (const auto* model = findClaudeRuntimeModel(claude, id); model && rt::Number::isFinite(model->created) && model->created > 0)
        return model->created;
      return 0;
    }
    if (provider == "codex") return codexRecordTimestampSeconds(findCodexRuntimeRecord(codex, id)).value_or(0);
    return 0;
  }

  rt::Task<RuntimeCandidates> resolveRuntimeCandidates(
      const std::optional<provider::selection::ProviderSelection>& selection,
      const std::optional<std::string>& pinned) {
    RuntimeCandidates result;
    std::optional<models::codex_models::CodexModelsSnapshot> codex;
    if (provider::selection::isProviderEnabled("codex", selection)) {
      try { codex = co_await models::codex_models_fetch::loadFullCodexModelsSnapshot(); } catch (...) {}
      if (!codex) { try { codex = co_await models::codex_models_fetch::loadCodexModelsSnapshot(); } catch (...) {} }
    }
    std::optional<provider::claude_code_models::ClaudeCodeModelsSnapshot> claude;
    if (provider::selection::isProviderEnabled("claude_code", selection)) {
      try { claude = co_await provider::claude_code_models::fetchClaudeCodeModels(); } catch (...) {}
    }

    // Every visible stable family contributes its newest catalog version.
    // An older exact version can also be tried for an existing conversation.
    const auto codex_ids = codex ? models::family_latest::snapshotModelIds(*codex) : std::vector<std::string>{};
    std::vector<std::string> claude_ids;
    if (claude) for (const auto& model : claude->models) claude_ids.push_back(model.id);
    const auto add = [&](std::string_view provider, const std::string& id) -> const CandidateDefinition* {
      const auto details = runtimeModelDetails(provider, id, codex, claude, "max");
      if (!details) return nullptr;
      const double released_at = releasedAtSeconds(provider, id, codex, claude);
      result.owned.push_back(std::make_unique<RuntimeCandidate>(id, std::string(provider), released_at, details->context_window,
                                                                details->max_effort, details->reasoning_levels));
      return &result.owned.back()->definition;
    };
    const auto discover = [&](const std::vector<std::string>& ids, std::string_view provider) {
      const auto newest = newestStableModelIds(ids, provider);
      for (const auto& id : newest) add(provider, id);
      if (pinned && models::family_latest::parseStableFamilyId(*pinned) &&
          std::find(ids.begin(), ids.end(), *pinned) != ids.end() &&
          std::find(newest.begin(), newest.end(), *pinned) == newest.end())
        result.olderPin = add(provider, *pinned);
    };
    discover(codex_ids, "codex");
    discover(claude_ids, "claude_code");

    for (const auto& item : result.owned) {
      result.definitions.push_back(&item->definition);
      result.byId.emplace(item->id, &item->definition);
    }
    // Every strict stable id in the resolved pool or subscription catalogs can
    // trigger the one-hour ranking freshness refetch when it has no score.
    const auto addRankingId = [&](std::string_view id) {
      const auto canonical = models::family_latest::canonicalGatewayModelId(id, true);
      if (!canonical) return;
      result.rankingIds.push_back(*canonical);
    };
    for (const auto& id : codex_ids) addRankingId(id);
    for (const auto& id : claude_ids) addRankingId(id);
    for (const auto* definition : result.definitions) if (definition) addRankingId(definition->id);
    std::sort(result.rankingIds.begin(), result.rankingIds.end());
    result.rankingIds.erase(std::unique(result.rankingIds.begin(), result.rankingIds.end()), result.rankingIds.end());
    co_return result;
  }

  bool hasEstimableInput(const json::value& input) {
    if (input.is_string()) return true;
    if (const auto* items = input.if_array()) return std::all_of(items->begin(), items->end(), hasEstimableInput);
    if (!input.is_object()) return false;
    const auto type = rt::getString(input, "type").value_or("message");
    if (type == "input_text" || type == "output_text" || type == "refusal" || type == "function_call") return true;
    const auto* content = type == "message" ? rt::get(input, "content") :
                          type == "function_call_output" ? rt::get(input, "output") : nullptr;
    return content && hasEstimableInput(*content);
  }

  std::optional<double> estimatePromptTokens(const json::object& record) {
    for (const auto* key : {"previous_response_id", "conversation", "prompt"}) {
      if (!rt::isNullish(rt::get(record, key))) return std::nullopt;
    }
    const auto* input = rt::get(record, "input");
    if (!input || !hasEstimableInput(*input)) return std::nullopt;
    json::object prompt{{"messages", *input}};
    for (const auto* key : {"instructions", "tools", "text"}) {
      if (const auto* value = rt::get(record, key)) prompt[key] = *value;
    }
    // The existing text estimate includes framing and tool definitions. Output
    // limits only cap generation, so they do not prove the prompt cannot fit.
    try {
      return deepseek::forwarded_payload_policy::estimatePromptAdmission(prompt, 0).estimatedPromptTokens;
    } catch (const rt::RangeError&) {
      return std::nullopt;
    }
  }
}

rt::Task<rt::Response> handleOrchestratorResponses(rt::Request req, json::object rawRecord,
                                                   const openai_telemetry::UsageContext* usageContext,
                                                   OrchestratorOptions options) {
  if (!isOrchestratorModel(rt::getString(rawRecord, "model").value_or(""))) co_return unavailableResponse("The requested model is not the orchestrator.");
  const auto raw_effort = requestedEffort(rawRecord);
  if (!isSupportedEffort(raw_effort)) co_return unsupportedEffortResponse(raw_effort);
  const auto requested_effort = normalizeEffort(raw_effort);
  const std::shared_ptr<openai_telemetry::ResponseTelemetryState> telemetry = usageContext ? usageContext->responseTelemetry : nullptr;
  if (telemetry) {
    telemetry->model = std::string(MODEL_ID);
    telemetry->reasoning = requested_effort;
  }

  auto selectionPromise = provider::selection::loadProviderSelectionCached();
  const auto selection = co_await std::move(selectionPromise);
  const auto candidate_entry = [](const CandidateDefinition& value, std::string outcome, std::string reason) {
    openai_telemetry::OrchestratorCandidateTelemetry entry;
    entry.model = std::string(value.id);
    entry.provider = std::string(value.provider);
    entry.outcome = std::move(outcome);
    entry.reason = std::move(reason);
    return entry;
  };
  if (!provider::selection::isProviderEnabled("ubiquity", selection)) {
    if (telemetry) {
      openai_telemetry::OrchestratorDecisionTelemetry decision;
      decision.rankingSource = "builtin";
      decision.rankingScored = 0;
      decision.pinState = "not_evaluated";
      telemetry->orchestratorDecision = std::move(decision);
    }
    co_return unavailableResponse("The ubiquity gateway identity is disabled.");
  }
  const auto key = conversationKey(req, rawRecord);
  const auto pinned = conversationPin(key, rt::dateNow());
  auto resolved_candidates = co_await resolveRuntimeCandidates(selection, pinned);
  bool has_enabled_candidate = false;
  for (const auto* value : resolved_candidates.definitions) {
    if (value && provider::selection::isProviderEnabled(value->provider, selection)) { has_enabled_candidate = true; break; }
  }
  if (!has_enabled_candidate) {
    co_await restoreCatalogContract();
    if (telemetry) {
      openai_telemetry::OrchestratorDecisionTelemetry decision;
      decision.rankingSource = "builtin";
      decision.rankingScored = 0;
      decision.pinState = "not_evaluated";
      telemetry->orchestratorDecision = std::move(decision);
    }
    co_return unavailableResponse("No orchestrator subscription candidate is enabled and configured.");
  }

  // Persist the capped maximum of the current pool independently of affinity.
  CatalogContract resolved_contract{.context_window = 0};
  for (const auto& item : resolved_candidates.owned) {
    if (&item->definition == resolved_candidates.olderPin) continue;
    addCatalogModel(resolved_contract, item->definition.context_window, item->reasoning_levels);
  }
  finishCatalogContract(resolved_contract);
  rememberCatalogContract(resolved_contract);
  if (!rankingMemo || rankingMemo->contract != resolved_contract) co_await persistCatalogContract(resolved_contract);

  auto ranking = co_await loadRanking(resolved_candidates.rankingIds);
  auto order = candidateOrder(ranking.scores, resolved_candidates.definitions);
  std::vector<const CandidateDefinition*> candidates;
  candidates.reserve(order.size());
  for (const auto& id : order) {
    const auto found = resolved_candidates.byId.find(id);
    if (found != resolved_candidates.byId.end() && found->second) candidates.push_back(found->second);
  }
  std::vector<const CandidateDefinition*> plan;
  std::map<std::string, std::string> skipped_reasons;
  for (const auto* value : candidates) {
    if (!provider::selection::isProviderEnabled(value->provider, selection)) {
      skipped_reasons[std::string(value->id)] = "provider_disabled";
      continue;
    }
    plan.push_back(value);
  }
  const auto fill_decision = [&](openai_telemetry::OrchestratorDecisionTelemetry& decision, std::string_view pin_state,
                                 const std::optional<std::string>& pinned, std::optional<double> pin_previous_index) {
    decision.rankingSource = ranking.source;
    std::size_t ranked_candidates = 0;
    for (const auto* value : candidates) {
      if (value && rankingScoreFor(ranking.scores, value->id)) ++ranked_candidates;
    }
    decision.rankingScored = ranked_candidates;
    decision.pinState = std::string(pin_state);
    decision.pinModel = pinned;
    decision.pinPreviousIndex = pin_previous_index;
    // The executable decision order comes first. Candidates removed before the
    // loop follow in ranking order so every skip carries its distinct reason.
    for (const auto* value : plan) decision.candidates.push_back(candidate_entry(*value, "not_reached", ""));
    for (const auto& id : order) {
      const bool in_plan = std::any_of(plan.begin(), plan.end(), [&](const auto* value) { return value->id == id; });
      if (in_plan) continue;
      const auto found = resolved_candidates.byId.find(id);
      if (found == resolved_candidates.byId.end()) continue;
      const auto reason = skipped_reasons.find(id);
      decision.candidates.push_back(candidate_entry(*found->second, "skipped", reason == skipped_reasons.end() ? "unavailable" : reason->second));
    }
  };
  if (plan.empty()) {
    if (telemetry) {
      openai_telemetry::OrchestratorDecisionTelemetry decision;
      fill_decision(decision, "not_evaluated", std::nullopt, std::nullopt);
      telemetry->orchestratorDecision = std::move(decision);
    }
    co_return unavailableResponse();
  }
  co_await filterUnavailableCandidates(plan, usageContext, &skipped_reasons);
  if (plan.empty()) {
    if (telemetry) {
      openai_telemetry::OrchestratorDecisionTelemetry decision;
      fill_decision(decision, "not_evaluated", std::nullopt, std::nullopt);
      telemetry->orchestratorDecision = std::move(decision);
    }
    co_return unavailableResponse();
  }

  std::string pin_state = "none";
  std::optional<double> pin_previous_index;
  if (pinned) {
    const auto found = std::find_if(plan.begin(), plan.end(), [&](const auto* value) { return value->id == std::string_view(*pinned); });
    if (found != plan.end()) {
      pin_previous_index = static_cast<double>(std::distance(plan.begin(), found));
      if (found != plan.begin()) {
        std::rotate(plan.begin(), found, found + 1);
        pin_state = "applied";
      } else {
        pin_state = "already_first";
      }
    } else {
      pin_state = "not_in_plan";
    }
  }
  if (telemetry) {
    openai_telemetry::OrchestratorDecisionTelemetry decision;
    fill_decision(decision, pin_state, pinned, pin_previous_index);
    telemetry->orchestratorDecision = std::move(decision);
  }

  const auto candidateRank = [&](std::string_view model) -> std::size_t {
    for (std::size_t index = 0; index < candidates.size(); ++index)
      if (candidates[index] && candidates[index]->id == model) return index;
    return candidates.size();
  };
  std::optional<std::size_t> highestRequestFailureRank;
  struct RankedRejection {
    std::size_t rank;
    std::string provider;
    rt::Response response;
    responses_request::ResponsesFailureCorrelation correlation;
    std::optional<std::string> translationFailure;
  };
  std::optional<RankedRejection> highestRejection;
  std::size_t context_misses = 0;
  std::size_t cooldown_skips = 0;
  bool pinned_context_miss = false;
  std::optional<double> unpinned_prompt_tokens;
  bool estimated_unpinned = false;
  auto cooldowns = co_await loadCooldowns(&candidates);

  std::vector<std::string> attempts;
  std::optional<std::string> fallback_reason;
  std::optional<rt::Response> final_response;
  double earliest_retry_ms = 0;
  bool first_attempt = true;
  const auto downstream = openai::downstreamSignalFor(req, usageContext);
  const auto mark_candidate = [&](std::size_t index, std::string_view outcome, std::string_view reason) {
    if (!telemetry || !telemetry->orchestratorDecision || index >= telemetry->orchestratorDecision->candidates.size()) return;
    auto& entry = telemetry->orchestratorDecision->candidates[index];
    entry.outcome = std::string(outcome);
    entry.reason = std::string(reason);
  };
  const auto rememberRequestFailure = [&](std::string_view model, FailureClass failure) {
    const auto rank = candidateRank(model);
    if (!highestRequestFailureRank || rank < *highestRequestFailureRank) highestRequestFailureRank = rank;
    if (failure == FailureClass::context_window) {
      ++context_misses;
      if (pinned && *pinned == model) pinned_context_miss = true;
    }
  };

  for (std::size_t plan_index = 0; plan_index < plan.size(); ++plan_index) {
    const auto* candidate_value = plan[plan_index];
    if (downstream.aborted()) {
      for (std::size_t remaining = plan_index; remaining < plan.size(); ++remaining) mark_candidate(remaining, "skipped", "request_aborted");
      break;
    }
    const auto model = std::string(candidate_value->id);
    // Without a pin we cannot prove the stored response and reasoning items
    // belong to this candidate, so strip provider-owned state rather than risk
    // replaying another provider's response id after a restart or a skipped
    // preferred candidate.
    const bool strip = !first_attempt || !pinned || *pinned != model;
    auto record = strip ? withoutProviderState(rawRecord) : rawRecord;
    if (candidate_value->context_window > 0) {
      std::optional<double> prompt_tokens;
      if (!strip) {
        prompt_tokens = estimatePromptTokens(record);
      } else {
        if (!estimated_unpinned) {
          unpinned_prompt_tokens = estimatePromptTokens(record);
          estimated_unpinned = true;
        }
        prompt_tokens = unpinned_prompt_tokens;
      }
      if (prompt_tokens && *prompt_tokens > candidate_value->context_window) {
        mark_candidate(plan_index, "skipped", "context_window");
        rememberRequestFailure(model, FailureClass::context_window);
        if (!fallback_reason) fallback_reason = "orchestrator:" + model + ":context_window";
        continue;
      }
    }
    bool suppressed = false;
    std::optional<std::string> active_generation;
    for (const auto& cooldown : cooldowns) {
      if (cooldown.model != std::string(candidate_value->id)) continue;
      if (cooldown.failure_class == "auth" && !active_generation) active_generation = co_await providerGeneration(*candidate_value);
      if (cooldownSuppressed(cooldown, rt::dateNow(), active_generation)) {
        suppressed = true;
        if (cooldown.until_ms > earliest_retry_ms) earliest_retry_ms = cooldown.until_ms;
      }
      break;
    }
    if (suppressed) {
      ++cooldown_skips;
      mark_candidate(plan_index, "skipped", "cooldown");
      continue;
    }

    record = withCandidateEffort(std::move(record), effortForCandidate(*candidate_value, requested_effort));
    std::optional<Attempt> attempt_value;
    try {
      auto task = attemptCandidate(options, req, *candidate_value, record, usageContext);
      attempt_value.emplace(co_await std::move(task));
    } catch (...) {
      mark_candidate(plan_index, "attempted", downstream.aborted() ? "request_aborted" : "transport");
      throw;
    }
    Attempt& attempt = *attempt_value;
    std::string token;
    if (attempt.disposition != AttemptDisposition::delivered) {
      token = model + ":" + failureClassName(attempt.failure_class);
      attempts.push_back(token);
      mark_candidate(plan_index, "attempted", failureClassName(attempt.failure_class));
      openai_telemetry::recordAttemptedProvider(usageContext, token);
      if (isRequestFailure(attempt.failure_class) && attempt.disposition == AttemptDisposition::retry)
        rememberRequestFailure(model, attempt.failure_class);
    }

    if (attempt.disposition == AttemptDisposition::delivered) {
      const auto served_token = model + ":served";
      attempts.push_back(served_token);
      mark_candidate(plan_index, "served", "");
      openai_telemetry::recordAttemptedProvider(usageContext, served_token);
      // Request-specific misses must not promote a lower-ranked fallback or
      // replace a conversation pin that only failed to fit this turn.
      const bool request_fallback = highestRequestFailureRank && candidateRank(model) > *highestRequestFailureRank;
      if (!request_fallback && !pinned_context_miss) recordConversationPin(key, model, rt::dateNow());
      if (telemetry) {
        telemetry->provider = providerRoute(candidate_value->provider);
        if (fallback_reason) telemetry->fallbackReason = fallback_reason;
        if (telemetry->orchestratorDecision) telemetry->orchestratorDecision->servedModel = model;
      }
      co_return decorate(std::move(attempt.response), MODEL_ID, model, attempts, providerRoute(candidate_value->provider));
    }
    if (attempt.disposition == AttemptDisposition::client_error || attempt.disposition == AttemptDisposition::committed_failure) {
      co_return decorate(std::move(attempt.response), MODEL_ID, "", attempts, providerRoute(candidate_value->provider));
    }
    if (!fallback_reason) fallback_reason = "orchestrator:" + token;
    if (isRequestFailure(attempt.failure_class)) {
      const auto rank = candidateRank(model);
      if (!attempt.response.ok() && (!highestRejection || rank < highestRejection->rank)) {
        responses_request::ResponsesFailureCorrelation correlation{};
        if (telemetry && candidate_value->provider == "codex") {
          correlation = {telemetry->provider, telemetry->accountSlot, telemetry->accountCohortId,
                         telemetry->activeGeneration, telemetry->activeTransitionReason, telemetry->providerRequestId};
        }
        highestRejection = RankedRejection{rank, providerRoute(candidate_value->provider), std::move(attempt.response),
          std::move(correlation), telemetry && attempt.failure_class == FailureClass::translation ? telemetry->translationFailureReason : std::nullopt};
      }
    } else {
      if (attempt.recordSharedCooldown) {
        std::optional<std::string> generation;
        if (attempt.failure_class == FailureClass::auth) generation = co_await providerGeneration(*candidate_value);
        co_await suppressCandidate(*candidate_value, attempt.failure_class, attempt.response.headers(), rt::dateNow(), std::move(generation));
      }
      final_response = std::move(attempt.response);
    }
    first_attempt = false;
  }

  if (fallback_reason && telemetry) telemetry->fallbackReason = fallback_reason;
  if (context_misses > 0 && context_misses + cooldown_skips == plan.size() && !downstream.aborted()) {
    const deepseek::responses::DeepSeekResponsesFailure overflow{
      "The input exceeds the context window of every available orchestrator candidate.", "input",
      std::string(CONTEXT_LENGTH_EXCEEDED), "aggregate_context_overflow"};
    // Chat forces a Responses stream internally, but its clients expect a
    // normal HTTP error. Only native streaming Responses needs a failed event.
    const bool chat = rt::URL(req.url()).pathname().starts_with("/v1/chat/completions");
    auto response = chat ? http::openaiError(400, overflow.message, *overflow.code, {.param = overflow.param})
                         : deepseek::context_admission_failure::chatResponsesProjectionFailure(req, rawRecord, overflow, usageContext);
    co_return decorate(std::move(response), MODEL_ID, "", attempts, "");
  }
  if (final_response) co_return decorate(std::move(*final_response), MODEL_ID, "", attempts, "");
  if (highestRejection) {
    if (telemetry) {
      const auto& correlation = highestRejection->correlation;
      telemetry->provider = highestRejection->provider;
      telemetry->accountSlot = correlation.accountSlot;
      telemetry->accountCohortId = correlation.accountCohortId;
      telemetry->activeGeneration = correlation.activeGeneration;
      telemetry->activeTransitionReason = correlation.activeTransitionReason;
      telemetry->providerRequestId = correlation.providerRequestId;
      telemetry->translationFailureReason = highestRejection->translationFailure;
    }
    co_return decorate(std::move(highestRejection->response), MODEL_ID, "", attempts, highestRejection->provider);
  }
  if (earliest_retry_ms > rt::dateNow()) co_return coolingDownResponse(earliest_retry_ms);
  co_return decorate(unavailableResponse(), MODEL_ID, "", attempts, "");
}
}

namespace uos::synthetic::worker {
namespace {
  namespace orch = orchestrator;
  namespace wf = deepseek::waterfall;
  namespace tel = openai_telemetry;

  rt::Response unavailable() {
    return http::openaiError(503, "No eligible worker route is available.", "worker_unavailable", {.type = "server_error"});
  }

  std::string countBucket(std::optional<double> count) {
    if (!count || *count < 0 || !rt::Number::isFinite(*count)) return "unknown";
    int exponent = 0;
    (void)std::frexp(*count, &exponent);
    return std::to_string(exponent);
  }

  std::string requestClass(const json::object& record, std::optional<double> promptTokens, bool chat) {
    const auto* tools = rt::getArray(record, "tools");
    const auto limit = rt::getNumber(record, "max_output_tokens");
    return std::string(chat ? "chat" : "responses") + (tools && !tools->empty() ? ":tools:" : ":text:") +
      countBucket(promptTokens) + ":" + countBucket(limit);
  }

  std::optional<std::string> turnGroup(const rt::Request& req, const tel::UsageContext* context) {
    const auto metadata = req.headers().get("x-codex-turn-metadata");
    if (!context || !context->keyId || !metadata || metadata->size() > 8192) return std::nullopt;
    try {
      const auto record = rt::jsonParse(*metadata);
      const auto session = rt::getString(record, "session_id");
      const auto thread = rt::getString(record, "thread_id");
      const auto turn = rt::getString(record, "turn_id");
      const auto conversation = session ? session : thread;
      if (!conversation || conversation->empty() || conversation->size() > 128 ||
          !turn || turn->empty() || turn->size() > 128) return std::nullopt;
      // Keep grouping private and scoped to the authenticated gateway key.
      return *context->keyId + ":" + std::to_string(conversation->size()) + ":" +
        std::string(*conversation) + std::string(*turn);
    } catch (const std::exception&) {
      return std::nullopt;
    }
  }

  std::optional<double> deepSeekFloor(const Benchmarks& benchmarks,
      const deepseek::flash_aliases::DeepSeekFlashAliases::Models& models) {
    // Stable provider-specific aliases may resolve to concrete versions.
    // Never assign a version's benchmark to an unversioned alias.
    std::optional<double> floor;
    for (const auto* model : {&models.deepseek, &models.lithos, &models.openrouter, &models.surplus, &models.openlux}) {
      const Route route{"", *model, std::string(wf::DEEPSEEK_WATERFALL_DEFAULT_REASONING_LEVEL), Funding::metered, ""};
      const auto benchmark = findBenchmark(benchmarks, route);
      if (benchmark && (!floor || benchmark->intelligence < *floor)) floor = benchmark->intelligence;
    }
    if (floor) return floor;
    // Cost ranking without a floor would select the weakest model, so use the
    // family's best published score while no alias resolves to a version.
    for (const auto& [id, benchmark] : benchmarks)
      if (id.starts_with("deepseek-v") && (!floor || benchmark.intelligence > *floor)) floor = benchmark.intelligence;
    return floor;
  }

  std::optional<Candidate> chooseEffort(Route route, const orch::CandidateDefinition& definition, std::string defaultEffort,
      const std::optional<std::string>& requested, const Benchmarks& benchmarks, bool deepSeek, std::optional<double> floor) {
    if (requested) {
      auto effort = *requested == "ultra" ? std::string("max") : *requested;
      const auto exact = std::find(definition.reasoning_levels.begin(), definition.reasoning_levels.end(), effort);
      if (!definition.reasoning_levels.empty() && exact == definition.reasoning_levels.end()) {
        if (effort == "none") return std::nullopt;
        effort = orch::effortForCandidate(definition, effort);
      }
      if (definition.reasoning_levels.empty() && effort != "none") effort = orch::effortForCandidate(definition, effort);
      defaultEffort = std::move(effort);
    }
    std::vector<Candidate> candidates;
    const auto add = [&](std::string_view effort, bool isDefault) {
      route.effort = effort;
      const auto evidence = recentObservations().comparable(route, rt::dateNow());
      if (!isDefault && !hasTierBenchmark(benchmarks, route) && evidence.observations < MIN_COMPARABLE_OBSERVATIONS) return;
      const auto benchmark = findBenchmark(benchmarks, route);
      candidates.push_back({route, deepSeek, benchmark ? std::optional(benchmark->intelligence) : std::nullopt,
                            evidence, isDefault, benchmark ? benchmark->outputTokensPerSecond : std::nullopt,
                            benchmark ? benchmark->costPerTask : std::nullopt});
    };
    add(defaultEffort, true);
    if (!requested) {
      for (const auto effort : definition.reasoning_levels) {
        if (effort != defaultEffort && effort != "ultra") add(effort, false);
      }
    }
    const auto preferred = std::stable_partition(candidates.begin(), candidates.end(), [floor](const auto& candidate) {
      return passesCapabilityFloor(candidate, floor);
    });
    rankCandidates(candidates, preferred == candidates.begin() ? candidates.end() : preferred);
    return candidates.front();
  }

  bool subscriptionPlanIsComplete(
      const orch::RuntimeCandidates& runtime, const std::vector<const orch::CandidateDefinition*>& ready,
      const std::map<std::string, std::string>& skipped,
      const std::optional<provider::selection::ProviderSelection>& selection,
      const tel::UsageContext* context) {
    for (const auto providerId : {"codex", "claude_code"}) {
      if (!provider::selection::isProviderEnabled(providerId, selection)) continue;
      if (std::string_view(providerId) == "claude_code" && (!context || !context->keyId || context->keyId->empty())) continue;
      bool discovered = false;
      for (const auto* candidate : runtime.definitions) {
        if (candidate->provider != providerId) continue;
        discovered = true;
        if (std::find(ready.begin(), ready.end(), candidate) != ready.end()) continue;
        const auto reason = skipped.find(std::string(candidate->id));
        if (reason == skipped.end() || reason->second != "claude_key_not_allowed") return false;
      }
      if (!discovered) return false;
    }
    return true;
  }

  json::object describeCandidate(const Candidate& candidate) {
    return json::object{
      {"model", candidate.route.model}, {"provider", candidate.route.provider}, {"effort", candidate.route.effort},
      {"funding", candidate.route.funding == Funding::metered ? "metered" : "subscription"},
      {"outcome", "not_reached"}, {"basis", selectionBasisName(selectionBasis(candidate))},
      {"intelligence_index_proxy", json::value_from(candidate.capability)},
      {"benchmark_output_tokens_per_second", json::value_from(candidate.benchmarkOutputTokensPerSecond)},
      {"benchmark_cost_per_task", json::value_from(candidate.benchmarkCostPerTask)},
      {"observed_groups", candidate.evidence.observations}, {"delivered_groups", candidate.evidence.delivered},
      {"observed_elapsed_ms_per_delivery", json::value_from(candidate.evidence.elapsedMsPerDelivery)},
      {"observed_tokens_per_delivery", json::value_from(candidate.evidence.tokensPerDelivery)},
      {"observed_fresh_input_tokens_per_delivery", json::value_from(candidate.evidence.freshInputTokensPerDelivery)},
      {"observed_cached_input_tokens_per_delivery", json::value_from(candidate.evidence.cachedInputTokensPerDelivery)},
      {"observed_cache_write_tokens_per_delivery", json::value_from(candidate.evidence.cacheWriteTokensPerDelivery)},
      {"observed_output_tokens_per_delivery", json::value_from(candidate.evidence.outputTokensPerDelivery)},
      {"observed_charge_per_delivery", chargeJson(candidate.evidence.chargePerDelivery)},
    };
  }

  rt::Task<rt::Response> dispatchDeepSeek(rt::Request req, const orch::CandidateDefinition&, std::string,
                                          json::object record, const tel::UsageContext* context) {
    record["model"] = wf::DEEPSEEK_WATERFALL_MODEL_ID;
    co_return co_await deepseek::waterfall_handler::handleDeepSeekWaterfallResponses(req, record, record, context);
  }
}

rt::Task<rt::Response> handleWorkerResponses(rt::Request req, json::object record, const tel::UsageContext* context) {
  const auto requested = explicitEffort(record);
  if (requested && !orch::isSupportedEffort(*requested)) {
    co_return http::openaiError(400, "Unsupported worker reasoning effort.", "unsupported_reasoning_effort",
                                {.param = "reasoning.effort"});
  }

  const auto telemetry = context ? context->responseTelemetry : nullptr;
  const auto group = turnGroup(req, context);
  if (telemetry) {
    telemetry->model = std::string(MODEL_ID);
    telemetry->workerObservationGroup = group;
    telemetry->workerDecision = json::object{{"evidence_target", "delivered_request_or_turn_proxy"},
      {"grouping", group ? "codex_turn" : "request"}, {"candidates", json::array{}}, {"served", nullptr}};
  }
  const auto selection = co_await provider::selection::loadProviderSelectionCached();
  if (!provider::selection::isProviderEnabled("ubiquity", selection)) co_return unavailable();

  const bool chat = rt::URL(req.url()).pathname().starts_with("/v1/chat/completions");
  const auto callerKey = orch::conversationKey(req, record);
  const auto affinityKey = callerKey.empty() || !context || !context->keyId ? std::string{} :
      models::family_latest::conversationPinKey(std::string(MODEL_ID) + ":" + *context->keyId, callerKey);
  const auto pinned = orch::conversationPin(affinityKey, rt::dateNow());
  auto runtime = co_await orch::resolveRuntimeCandidates(selection, pinned);
  auto ready = runtime.definitions;
  std::map<std::string, std::string> skipped;
  co_await orch::filterUnavailableCandidates(ready, context, &skipped, false);
  // Metered continuation requires both the key's spend policy and the
  // waterfall's explicit per-provider/model authorization.
  auto deepSeekHops = context && context->paidFallbackEnabled == true
    ? co_await deepseek::waterfall_handler::eligibleDeepSeekWaterfallHops(context)
    : std::vector<deepseek::waterfall_handler::DeepSeekWaterfallHop>{};
  if (ready.empty() && deepSeekHops.empty()) co_return unavailable();

  const auto ranking = co_await orch::loadRanking(runtime.rankingIds, true);
  auto benchmarks = ranking.workerBenchmarks;
  for (const auto& [id, score] : ranking.scores) benchmarks.try_emplace(id, Benchmark{score});
  const auto aliases = deepseek::flash_aliases::currentDeepSeekFlashAliases();
  const auto floor = deepSeekFloor(benchmarks, aliases.models);
  const auto statelessRecord = orch::withoutProviderState(record);
  const auto promptTokens = orch::estimatePromptTokens(statelessRecord);
  const auto shape = requestClass(statelessRecord, promptTokens, chat);
  const auto downstream = openai::downstreamSignalFor(req, context);
  if (telemetry) {
    auto& decision = *telemetry->workerDecision;
    const auto benchmarkTime = ranking.workerBenchmarksGeneratedAtMs > 0
      ? ranking.workerBenchmarksGeneratedAtMs : ranking.generated_at_ms;
    decision["benchmark_source"] = ranking.workerBenchmarks.empty() ? ranking.source : ranking.workerBenchmarkSource;
    decision["benchmark_age_ms"] = benchmarkTime > 0 ? json::value(rt::dateNow() - benchmarkTime) : json::value(nullptr);
    decision["deepseek_intelligence_floor_proxy"] = json::value_from(floor);
    decision["requested_effort"] = json::value_from(requested);
    decision["request_class"] = shape;
  }

  std::vector<Candidate> candidates;
  for (const auto* value : ready) {
    const auto route = Route{orch::providerRoute(value->provider), std::string(value->id), "", Funding::subscription, shape};
    std::vector<std::string> efforts(value->reasoning_levels.begin(), value->reasoning_levels.end());
    auto candidate = chooseEffort(route, *value, orch::defaultReasoningLevelFor(efforts), requested, benchmarks, false, floor);
    if (candidate) candidates.push_back(std::move(*candidate));
    else skipped.emplace(value->id, "reasoning_effort_unavailable");
  }
  const orch::CandidateDefinition deepSeekDefinition{wf::DEEPSEEK_WATERFALL_MODEL_ID, "deepseek_waterfall",
    wf::DEEPSEEK_WATERFALL_CONTEXT_WINDOW_TOKENS, "max", wf::DEEPSEEK_WATERFALL_REASONING_LEVELS};
  if (!deepSeekHops.empty()) {
    const auto& hop = deepSeekHops.front();
    const Route route{provider::metered_access::canonicalProvider(hop.provider), hop.model, "", Funding::metered, shape};
    auto candidate = chooseEffort(route, deepSeekDefinition, std::string(wf::DEEPSEEK_WATERFALL_DEFAULT_REASONING_LEVEL),
                                  requested, benchmarks, true, floor);
    if (candidate) candidates.push_back(std::move(*candidate));
    else skipped.emplace(wf::DEEPSEEK_WATERFALL_MODEL_ID, "reasoning_effort_unavailable");
  }
  const auto meteredStart = std::stable_partition(candidates.begin(), candidates.end(), [](const auto& value) {
    return value.route.funding == Funding::subscription;
  });
  const auto rankWithinFunding = [&](auto begin, auto end) {
    const auto lower = std::stable_partition(begin, end, [floor](const auto& value) {
      return passesCapabilityFloor(value, floor);
    });
    rankCandidates(candidates, lower, begin);
    rankCandidates(candidates, end, lower);
  };
  rankWithinFunding(candidates.begin(), meteredStart);
  rankWithinFunding(meteredStart, candidates.end());
  bool subscriptionProof = !deepSeekHops.empty() &&
    static_cast<std::size_t>(meteredStart - candidates.begin()) == ready.size() &&
    subscriptionPlanIsComplete(runtime, ready, skipped, selection, context);
  json::array* trace = telemetry ? &telemetry->workerDecision->at("candidates").as_array() : nullptr;
  if (trace) {
    for (const auto& candidate : candidates) {
      auto row = describeCandidate(candidate);
      row["capability_floor"] = !candidate.capability ? "unknown" : passesCapabilityFloor(candidate, floor) ? "qualified" : "fallback_below";
      trace->push_back(std::move(row));
    }
    for (const auto& [model, reason] : skipped)
      trace->push_back(json::object{{"model", model}, {"outcome", "skipped"}, {"reason", reason}});
  }

  const orch::OrchestratorOptions deepSeekOptions{.dispatch = dispatchDeepSeek};
  const orch::OrchestratorOptions subscriptionOptions{};
  auto subscriptionContext = context ? *context : tel::UsageContext{};
  subscriptionContext.claudeOAuthOnly = true;
  std::size_t contextMisses = 0;
  std::optional<rt::Response> firstRejection;
  std::optional<rt::Response> lastUnavailable;
  std::optional<std::string> fallbackReason;
  for (std::size_t index = 0; index < candidates.size(); ++index) {
    const auto& candidate = candidates[index];
    if (downstream.aborted()) break;
    auto* row = trace ? &(*trace)[index].as_object() : nullptr;
    if (candidate.deepSeek && !subscriptionProof) {
      if (row) { (*row)["outcome"] = "skipped"; (*row)["reason"] = "subscription_unavailability_unproven"; }
      continue;
    }
    const auto* definition = candidate.deepSeek ? &deepSeekDefinition : runtime.byId.at(candidate.route.model);
    const bool preserveState = !candidate.deepSeek && pinned && *pinned == candidate.route.model && index == 0;
    auto attemptRecord = preserveState ? record : statelessRecord;
    const auto estimated = preserveState ? orch::estimatePromptTokens(attemptRecord) : promptTokens;
    if (estimated && definition->context_window > 0 && *estimated > definition->context_window) {
      ++contextMisses;
      if (!candidate.deepSeek) subscriptionProof = false;
      if (row) { (*row)["outcome"] = "skipped"; (*row)["reason"] = "context_window"; }
      continue;
    }

    const auto attemptStarted = rt::performanceNow();
    if (telemetry) {
      telemetry->workerAttemptStartedAtMs = attemptStarted;
      telemetry->workerSurplusMicrocredits.reset();
      telemetry->workerSubscriptionUnavailable = false;
    }
    auto attempt = co_await orch::attemptCandidate(candidate.deepSeek ? deepSeekOptions : subscriptionOptions, req, *definition,
      orch::withCandidateEffort(std::move(attemptRecord), candidate.route.effort),
      candidate.deepSeek ? context : &subscriptionContext);
    if (attempt.disposition == orch::AttemptDisposition::delivered) {
      if (row) (*row)["outcome"] = "served";
      const std::string wireProvider = attempt.response.headers().get("x-uos-upstream").value_or(
        telemetry && telemetry->provider ? *telemetry->provider : orch::providerRoute(definition->provider));
      const auto servedModel = candidate.deepSeek
        ? (telemetry ? telemetry->model : std::nullopt)
        : std::optional(candidate.route.model);
      const std::string canonicalProvider = candidate.deepSeek ? provider::metered_access::canonicalProvider(wireProvider) : wireProvider;
      const bool allowedProvider = !candidate.deepSeek ? wireProvider == candidate.route.provider :
        std::any_of(deepSeekHops.begin(), deepSeekHops.end(), [&](const auto& hop) {
          return provider::metered_access::canonicalProvider(hop.provider) == canonicalProvider && servedModel == hop.model;
        });
      const auto attemptedHops = attempt.response.headers().get("x-uos-attempted-providers");
      if (telemetry && candidate.deepSeek && attemptedHops && attemptedHops->find(',') != std::string::npos)
        telemetry->workerAttemptStartedAtMs.reset();
      if (telemetry) {
        telemetry->workerDecision->at("served") = json::object{
          {"provider", canonicalProvider}, {"model", json::value_from(servedModel)}, {"effort", candidate.route.effort},
          {"funding", candidate.route.funding == Funding::metered ? "metered" : "subscription"},
          {"route_verified", allowedProvider && servedModel.has_value()},
        };
        if (fallbackReason && !telemetry->fallbackReason) telemetry->fallbackReason = fallbackReason;
      }
      if (!candidate.deepSeek && !fallbackReason && contextMisses == 0 && allowedProvider)
        orch::recordConversationPin(affinityKey, candidate.route.model, rt::dateNow());
      if (!attempt.response.headers().get("x-uos-upstream") && allowedProvider)
        attempt.response.headers().set("x-uos-upstream", wireProvider);
      co_return std::move(attempt.response);
    }

    if (!candidate.deepSeek) {
      const bool availabilityFailure = attempt.failure_class == orch::FailureClass::rate_limit ||
        attempt.failure_class == orch::FailureClass::auth || attempt.failure_class == orch::FailureClass::upstream;
      subscriptionProof = subscriptionProof && availabilityFailure && telemetry && telemetry->workerSubscriptionUnavailable;
    }
    const auto failure = orch::failureClassName(attempt.failure_class);
    if (row) { (*row)["outcome"] = "attempted"; (*row)["reason"] = failure; }
    if (!fallbackReason) fallbackReason = "worker:" + candidate.route.model + ":" + failure;
    if (attempt.disposition == orch::AttemptDisposition::client_error ||
        attempt.disposition == orch::AttemptDisposition::committed_failure ||
        attempt.response.headers().get("RateLimit-Policy").value_or("").starts_with("\"api-key\""))
      co_return std::move(attempt.response);
    if (attempt.failure_class == orch::FailureClass::context_window) ++contextMisses;
    if (orch::isRequestFailure(attempt.failure_class)) {
      if (!attempt.response.ok() && !firstRejection) firstRejection = std::move(attempt.response);
      continue;
    }
    // Request and policy rejections do not modify the shared cooldown or
    // penalize subsequent requests using a different key or task shape.
    if (!candidate.deepSeek && telemetry && telemetry->provider == candidate.route.provider &&
        telemetry->model == candidate.route.model &&
        (attempt.failure_class == orch::FailureClass::transport || attempt.failure_class == orch::FailureClass::stream ||
         attempt.failure_class == orch::FailureClass::upstream) && !downstream.aborted()) {
      recentObservations().append(candidate.route, Observation{rt::dateNow(), false, rt::performanceNow() - attemptStarted}, group);
    }
    lastUnavailable = std::move(attempt.response);
  }

  if (telemetry && fallbackReason) telemetry->fallbackReason = fallbackReason;
  const auto considered = subscriptionProof ? candidates.size() : static_cast<std::size_t>(meteredStart - candidates.begin());
  if (contextMisses > 0 && contextMisses == considered && !downstream.aborted()) {
    const deepseek::responses::DeepSeekResponsesFailure overflow{
      "The input exceeds the context window of every available worker candidate.", "input",
      std::string(orch::CONTEXT_LENGTH_EXCEEDED), "aggregate_context_overflow"};
    if (chat) co_return http::openaiError(400, overflow.message, *overflow.code, {.param = overflow.param});
    co_return deepseek::context_admission_failure::chatResponsesProjectionFailure(req, record, overflow, context);
  }
  if (firstRejection) co_return std::move(*firstRejection);
  if (lastUnavailable) co_return std::move(*lastUnavailable);
  if (requested && candidates.empty()) {
    co_return http::openaiError(400, "No eligible worker route supports the requested reasoning effort.",
                                "unsupported_reasoning_effort", {.param = "reasoning.effort"});
  }
  co_return unavailable();
}
}
