// Port of src/deepseek/waterfall-handler.ts.
#include "uos/deepseek/waterfall_handler.hpp"
#include "uos/bounded_response_body.hpp"
#include "uos/deepseek/context_admission_failure.hpp"
#include "uos/deepseek/handlers.hpp"
#include "uos/provider/lithos_handlers.hpp"
#include "uos/provider/lithos_rate_limits.hpp"
#include "uos/provider/openrouter_handlers.hpp"
#include "uos/provider/metered_access.hpp"
#include "uos/provider/presentation.hpp"
#include "uos/http.hpp"
#include "uos/openai.hpp"
#include "uos/responses_failover_stream.hpp"
#include "uos/responses_replay.hpp"
#include "uos/responses_stream.hpp"
#include "uos/rt/clock.hpp"
#include "uos/rt/json.hpp"
#include "uos/rt/string.hpp"
#include "uos/rt/text_codec.hpp"
#include "uos/upstream_wire.hpp"
#include <algorithm>
#include <charconv>
#include <initializer_list>
#include <system_error>
namespace uos::deepseek::waterfall_handler {
namespace {
  namespace wf = waterfall;
  namespace rs = responses_stream;
  namespace fs = responses_failover_stream;
  rt::Response withAttemptedProviders(rt::Response response, const std::vector<std::string>& attempted) {
    response.headers().set("x-uos-attempted-providers", rt::join(attempted, ","));
    return response;
  }
  rt::Response unsupportedEffortResponse(const std::string& effort) {
    std::vector<std::string> levels; for (const auto level : wf::DEEPSEEK_WATERFALL_REASONING_LEVELS) levels.emplace_back(level);
    return http::openaiError(400, "The model '" + std::string(wf::DEEPSEEK_WATERFALL_MODEL_ID) + "' supports reasoning efforts " + rt::join(levels, ", ") + "; '" + effort + "' is not supported.", "unsupported_reasoning_effort", {.param = std::optional<std::string>("reasoning.effort")});
  }
  rt::Response unavailableResponse() { return http::openaiError(503, "No DeepSeek waterfall provider is enabled and configured.", "deepseek_waterfall_unavailable", {.type = "server_error"}); }
  rt::Response exhaustedResponse() { return http::openaiError(503, "No eligible DeepSeek waterfall provider could serve the request.", "deepseek_waterfall_unavailable", {.type = "server_error"}); }
  rt::Response waterfallAbortResponse(const rt::AbortSignal& signal, const openai_telemetry::UsageContext* context) {
    const auto type = openai_telemetry::isTimeoutFailure(signal.reason()) ? "deadline" : "cancelled";
    openai_telemetry::recordStreamTerminalType(context, type);
    const auto provider = context && context->responseTelemetry ? context->responseTelemetry->provider : std::nullopt;
    return upstream_wire::toPreHeaderErrorResponse(signal.reason(), type, provider);
  }
  rt::Response streamFailureResponse(const std::string& provider) { return http::openaiError(502, "DeepSeek waterfall provider '" + provider + "' ended its stream before producing output.", "deepseek_waterfall_stream_failure", {.type = "server_error"}); }
  rt::Task<rt::Response> dispatchPaidHop(DeepSeekWaterfallPaidTail tail, DeepSeekWaterfallDispatchInput input) {
    auto paidBody = input.rawBody; paidBody["model"] = input.model; auto headers = input.req.headers(); headers.delete_("content-length");
    const rt::Request paidRequest(input.req.url(), {.method = "POST", .headers = headers, .body = rt::jsonStringify(paidBody), .signal = input.req.signal()});
    const auto* pin = wf::DEEPSEEK_WATERFALL_PAID_PIN.get(input.provider);
    const std::string hop = input.provider == "openlux" ? "openlux" : "surplus";
    std::optional<openai_telemetry::UsageContext> context = input.usageContext ? std::optional(*input.usageContext) : std::nullopt;
    if (context && context->requestId && !context->requestId->empty()) context->paidFallbackRequestId = *context->requestId + ":deepseek_waterfall:" + hop;
    const responses_handler::ResponsesTailOptions options{pin ? std::optional(*pin) : std::nullopt, hop};
    auto task = tail(paidRequest, paidBody, paidBody, context ? &*context : nullptr, options); rt::Promise<rt::Response> pending(std::move(task)); auto awaitedResult1 = co_await pending.wait(); co_return awaitedResult1;
  }
  DeepSeekWaterfallDispatch defaultDispatchFor(DeepSeekWaterfallPaidTail paidTail) {
    return [paidTail](const DeepSeekWaterfallDispatchInput& input) -> rt::Task<rt::Response> {
      if (wf::DEEPSEEK_WATERFALL_PAID_PIN.get(input.provider)) return dispatchPaidHop(paidTail, input);
      if (input.provider == "openrouter") {
        const provider::openrouter_handlers::OpenRouterHandlerDeps options{.gatewaySelectedModel = true};
        return provider::openrouter_handlers::handleOpenRouterResponses(input.req, input.rawRecord, input.model, input.usageContext, options);
      }
      if (input.provider == "lithos") {
        const provider::lithos_handlers::HandleLithosResponsesOptions options{.singleAttempt = true};
        return provider::lithos_handlers::handleLithosResponses(input.req, input.rawRecord, input.model, input.usageContext, options);
      }
      return handlers::handleDeepSeekResponses(input.req, input.rawRecord, input.model, input.usageContext);
    };
  }
  enum class AvailabilityFailure { transient, credential, quotaOrCapacity };

  struct HopFailure {
    AvailabilityFailure kind;
    std::variant<double, std::string> reason;
    bool retrySameProvider = false;
  };

  using HopResult = std::variant<rt::Response, HopFailure>;

  bool matchesError(const json::object& error, std::initializer_list<std::string_view> values) {
    for (const auto* field : {"code", "type"}) {
      const auto value = rt::getString(error, field).value_or("");
      if (std::find(values.begin(), values.end(), value) != values.end()) return true;
    }
    return false;
  }

  bool isGatewayPolicyError(const json::object& error) {
    const auto code = rt::getString(error, "code").value_or("");
    return code.starts_with("api_key_") || code.starts_with("paid_fallback_") || code.starts_with("metered_route_") ||
      code == "metered_monthly_cap_exceeded" || code == "paid_model_not_admitted";
  }

  bool isClientError(const json::object& error) {
    return matchesError(error, {"invalid_request_error", "invalid_request", "context_length_exceeded", "model_not_found",
                                "content_policy_violation", "permission_denied", "unsupported_value", "validation_error"});
  }

  bool isTransientStatus(double status) {
    return status == 408 || status >= 500;
  }

  std::optional<AvailabilityFailure> availabilityFailure(std::optional<double> status, const json::object& error) {
    if (isGatewayPolicyError(error) || (status && !wf::isDeepSeekWaterfallAvailabilityStatus(*status))) return std::nullopt;
    // A transient transport status or explicit infrastructure failure defeats quota
    // and credential claims in the provider's error payload.
    if ((status && isTransientStatus(*status)) ||
        matchesError(error, {"timeout", "timeout_error", "request_timeout", "server_timeout", "upstream_timeout", "gateway_timeout",
                             "deadline", "deadline_exceeded", "overloaded_error", "service_unavailable", "capacity_unavailable",
                             "provider_overloaded", "model_overloaded"}))
      return AvailabilityFailure::transient;

    // The wire status must agree with the structured refusal. A generic
    // 403 or 429 on its own does not authorize paid continuation.
    if (status == 401 || ((!status || status == 403) &&
        matchesError(error, {"authentication_error", "auth_invalid", "invalid_api_key", "unauthorized"})))
      return AvailabilityFailure::credential;
    if ((!status || status == 402 || status == 403 || status == 429) &&
        matchesError(error, {"insufficient_quota", "insufficient_credit", "local:insufficient_quota", "quota_exhausted",
                             "capacity_exhausted"}))
      return AvailabilityFailure::quotaOrCapacity;
    if (status == 403 || isClientError(error)) return std::nullopt;
    if (status || matchesError(error, {"rate_limit_error", "rate_limit_exceeded", "too_many_requests", "server_error", "internal_error",
                                        "internal_server_error", "upstream_error", "empty_upstream_completion",
                                        "deepseek_upstream_stream_error", "lithos_upstream_stream_error", "openrouter_upstream_stream_error"}))
      return AvailabilityFailure::transient;
    return std::nullopt;
  }

  rt::Task<json::object> readErrorObject(rt::Response response, rt::AbortSignal signal) {
    try {
      const bounded_response_body::ReadBoundedResponseBodyOptions options{signal, std::nullopt, std::nullopt, "DeepSeek waterfall refusal classification"};
      const auto body = co_await bounded_response_body::readBoundedResponseBody(response.clone(), options);
      if (body.complete) {
        const auto payload = rt::jsonParse(rt::decodeUtf8(body.bytes));
        if (const auto* error = rt::getObject(payload, "error")) co_return *error;
      }
    } catch (...) {}
    co_return json::object{};
  }

  std::optional<double> streamFailureStatus(const json::object& error, const json::object& event) {
    std::optional<double> first;
    for (const auto* record : {&error, rt::getObject(event, "response"), &event}) {
      if (!record) continue;
      for (const auto* field : {"status", "status_code", "code"}) {
        auto status = rt::getNumber(*record, field);
        if (const auto value = rt::getString(*record, field); !status && value && value->size() == 3) {
          int parsed = 0;
          const auto result = std::from_chars(value->data(), value->data() + value->size(), parsed);
          if (result.ec == std::errc{} && result.ptr == value->data() + value->size()) status = static_cast<double>(parsed);
        }
        if (!status || *status < 400 || *status > 599) continue;
        if (isTransientStatus(*status)) return status;
        if (!first) first = status;
      }
    }
    return first;
  }

  rt::Task<HopResult> gateStreamingHop(rt::Response response, rt::AbortSignal signal, std::string provider,
    const openai_telemetry::UsageContext* context) {
    if (!rt::includes(response.headers().get("content-type").value_or(""), "text/event-stream")) co_return response;
    const HopFailure retryStreamFailure{AvailabilityFailure::transient, std::string("stream")};
    const auto body = response.body();
    if (!body) co_return retryStreamFailure;
    auto iterator = rs::readResponsesStream(*body, signal);
    std::optional<fs::PreparedResponsesStream> prepared;
    rt::Reason readFailure;
    try {
      rt::Promise<fs::PreparedResponsesStream> pending(fs::prepareResponsesStreamForCommit(iterator));
      prepared = co_await pending.wait();
    } catch (...) { readFailure = std::current_exception(); }
    if (readFailure) {
      if (signal.aborted()) std::rethrow_exception(readFailure);
      co_return retryStreamFailure;
    }
    if (signal.aborted()) {
      try { co_await iterator.return_(); } catch (...) {}
      signal.throwIfAborted();
    }
    if (!prepared->semantic && prepared->terminal) {
      const auto& terminal = *prepared->terminal;
      if (terminal.type == "response.failed" || terminal.type == "error") {
        const auto* error = rs::responsesFailurePayload(terminal);
        const auto status = error ? streamFailureStatus(*error, terminal.value) : std::nullopt;
        const auto failure = error ? availabilityFailure(status, *error) : std::nullopt;
        if (failure) {
          if (provider == "lithos" && status == 402 && matchesError(*error, {"insufficient_quota", "insufficient_credit"}))
            provider::lithos_rate_limits::lithosOpenQuotaCooldown(rt::dateNow());
          try { co_await iterator.return_(); } catch (...) {}
          co_await rt::microtask();
          const auto reason = status ? std::variant<double, std::string>(*status) : std::variant<double, std::string>(std::string("stream"));
          const bool deadline = context && context->responseTelemetry && context->responseTelemetry->streamTerminalType == "deadline";
          co_return HopFailure{*failure, reason, provider == "deepseek" && matchesError(*error, {"deepseek_upstream_stream_error"}) && !deadline};
        }
        const bool rejection = error && (isGatewayPolicyError(*error) || isClientError(*error) ||
          (status && *status < 500));
        if (!rejection) {
          try { co_await iterator.return_(); } catch (...) {}
          co_await rt::microtask();
          co_return streamFailureResponse(provider);
        }
        // Keep client rejections without replaying any provisional output.
        std::erase_if(prepared->buffered, [](const auto& event) { return event.type != "response.created" && !event.terminal; });
      } else if (terminal.type == "response.completed") {
        try { co_await iterator.return_(); } catch (...) {}
        co_await rt::microtask();
        co_return retryStreamFailure;
      }
    }
    const auto telemetry = openai_telemetry::responseTelemetry.get(response);
    auto replay = responses_replay::replayPreparedResponses(std::move(response), std::move(*prepared));
    if (telemetry) replay = openai_telemetry::attachResponseTelemetry(std::move(replay), *telemetry);
    co_return replay;
  }

  rt::Task<HopResult> attemptHop(DeepSeekWaterfallDispatch dispatch, const DeepSeekWaterfallHop& hop,
    rt::Request req, json::object rawRecord, ::uos::types::ResponsesRequest rawBody, const openai_telemetry::UsageContext* context,
    rt::AbortSignal signal) {
    try {
      signal.throwIfAborted();
      rawRecord["model"] = hop.model;
      const DeepSeekWaterfallDispatchInput input{hop.provider, req, rawRecord, rawBody, hop.model, context};
      rt::Promise<rt::Response> pending(dispatch(input));
      auto response = co_await pending.wait();
      if (signal.aborted()) {
        upstream_wire::cancelResponseBody(response);
        co_return waterfallAbortResponse(signal, context);
      }
      if (context_admission_failure::isLocalContextAdmissionFailure(response)) co_return response;
      if (!response.ok()) {
        if (upstream_wire::isGatewayDeadlineResponse(response, signal)) co_return response;
        const auto status = response.status();
        const auto policy = response.headers().get("RateLimit-Policy").value_or("");
        if (!wf::isDeepSeekWaterfallAvailabilityStatus(status) || policy.starts_with("\"api-key\"")) co_return response;
        const auto error = co_await readErrorObject(response, signal);
        if (signal.aborted()) {
          upstream_wire::cancelResponseBody(response);
          co_return waterfallAbortResponse(signal, context);
        }
        const auto failure = availabilityFailure(status, error);
        if (!failure) co_return response;
        if (hop.provider == "lithos" && status == 402 && matchesError(error, {"insufficient_quota", "insufficient_credit"}))
          provider::lithos_rate_limits::lithosOpenQuotaCooldown(rt::dateNow());
        upstream_wire::cancelResponseBody(response);
        co_return HopFailure{*failure, static_cast<double>(status)};
      }
      co_return co_await gateStreamingHop(std::move(response), signal, hop.provider, context);
    } catch (const api_key_policy::ApiKeyQuotaDispatchError& error) {
      if (signal.aborted()) co_return waterfallAbortResponse(signal, context);
      co_return upstream_wire::apiKeyQuotaDispatchErrorResponse(error);
    } catch (...) {}
    if (signal.aborted()) co_return waterfallAbortResponse(signal, context);
    co_return HopFailure{AvailabilityFailure::transient, std::string("transport")};
  }
  const std::string& modelFor(const flash_aliases::DeepSeekFlashAliases::Models& models, const std::string& provider) {
    if (provider == "lithos") return models.lithos;
    if (provider == "deepseek") return models.deepseek;
    if (provider == "openrouter") return models.openrouter;
    if (provider == "surplus") return models.surplus;
    return models.openlux;
  }
  void resetAbandonedAttempt(const openai_telemetry::UsageContext* context) {
    if (!context || !context->responseTelemetry) return;
    auto& telemetry = *context->responseTelemetry;
    telemetry.failureKind.reset();
    telemetry.errorCode.reset();
    telemetry.upstreamStatus.reset();
    telemetry.streamTerminalType.reset();
    telemetry.syntheticTerminalType.reset();
    telemetry.providerRequestId.reset();
    telemetry.responseCreatedObserved = false;
    telemetry.semanticOutputObserved.reset();
    telemetry.firstSemanticCommitmentMs.reset();
    telemetry.streamTerminalMs.reset();
    telemetry.inputTokens.reset();
    telemetry.cachedInputTokens.reset();
    telemetry.cacheWriteInputTokens.reset();
    telemetry.outputTokens.reset();
    telemetry.totalTokens.reset();
    telemetry.usageObserved = false;
    telemetry.usageTelemetryStatus = "missing";
    telemetry.completed = false;
  }

  struct AuthorizedPlan {
    std::vector<DeepSeekWaterfallHop> hops;
    std::optional<rt::Response> refusal;
  };

  rt::Task<AuthorizedPlan> authorizedPlan(const openai_telemetry::UsageContext* usageContext, const DeepSeekWaterfallOptions& options) {
    std::optional<provider::selection::ProviderSelection> selection;
    if (options.selection.isUndefined()) {
      selection = co_await provider::selection::loadProviderSelectionCached();
      co_await rt::microtask();
    } else {
      selection = options.selection.toOptional();
    }
    const std::function<bool(const std::string&)> enabled = options.enabled ? options.enabled :
      std::function<bool(const std::string&)>([selection](const std::string&) {
        return provider::selection::isProviderEnabled(provider::presentation::GATEWAY_PROVIDER_ID, selection);
      });
    const std::function<bool(const std::string&)> configured = options.configured ? options.configured :
      std::function<bool(const std::string&)>(wf::deepSeekWaterfallProviderConfigured);
    const auto providers = wf::deepSeekWaterfallPlan({enabled, configured});
    const auto aliases = flash_aliases::currentDeepSeekFlashAliases();
    const std::string keyId = usageContext && usageContext->keyId ? *usageContext->keyId : std::string();
    AuthorizedPlan plan;
    for (const auto& provider : providers) {
      const auto& model = modelFor(aliases.models, provider);
      auto decision = co_await provider::metered_access::authorize(keyId, provider, model);
      if (decision.ok) plan.hops.push_back({provider, model});
      else if (!plan.refusal) plan.refusal = std::move(decision.response);
    }
    co_return plan;
  }

}
rt::Task<std::vector<DeepSeekWaterfallHop>> eligibleDeepSeekWaterfallHops(const openai_telemetry::UsageContext* usageContext) {
  const DeepSeekWaterfallOptions options;
  auto plan = co_await authorizedPlan(usageContext, options);
  co_return std::move(plan.hops);
}
rt::Task<rt::Response> handleDeepSeekWaterfallResponses(rt::Request req, json::object record) {
  const ::uos::types::ResponsesRequest body; auto task = handleDeepSeekWaterfallResponses(req, record, body); auto awaitedResult2 = co_await std::move(task); co_return awaitedResult2;
}
rt::Task<rt::Response> handleDeepSeekWaterfallResponses(rt::Request req, json::object record, ::uos::types::ResponsesRequest body, const openai_telemetry::UsageContext* context) {
  const DeepSeekWaterfallOptions options; auto task = handleDeepSeekWaterfallResponses(req, record, body, context, options); auto awaitedResult3 = co_await std::move(task); co_return awaitedResult3;
}
rt::Task<rt::Response> handleDeepSeekWaterfallResponses(rt::Request req, json::object rawRecord, ::uos::types::ResponsesRequest rawBody,
  const openai_telemetry::UsageContext* usageContext, DeepSeekWaterfallOptions options) {
  const auto effort = wf::deepSeekWaterfallRequestedEffort(rawRecord); if (effort && !wf::isDeepSeekWaterfallReasoningLevel(*effort)) co_return unsupportedEffortResponse(*effort);
  // Keep request-local telemetry even for direct callers without a context so a
  // DeepSeek stream deadline is still distinguishable from a retryable failure.
  std::optional<openai_telemetry::UsageContext> localContext;
  if (!usageContext || !usageContext->responseTelemetry) {
    localContext = usageContext ? *usageContext : openai_telemetry::UsageContext{};
    localContext->responseTelemetry = openai_telemetry::createResponseTelemetryState();
    usageContext = &*localContext;
  }
  const auto requestSignal = req.signal();
  const auto downstreamSignal = openai::downstreamSignalFor(req, usageContext);
  const auto signal = requestSignal == downstreamSignal ? requestSignal : rt::AbortSignal::any({requestSignal, downstreamSignal});
  if (signal.aborted()) co_return waterfallAbortResponse(signal, usageContext);
  flash_aliases::warmDeepSeekFlashCatalogs();
  const auto plan = co_await authorizedPlan(usageContext, options);
  if (signal.aborted()) co_return waterfallAbortResponse(signal, usageContext);
  if (plan.hops.empty()) co_return plan.refusal ? *plan.refusal : unavailableResponse();
  const DeepSeekWaterfallPaidTail paidTail = options.paidTail ? options.paidTail : DeepSeekWaterfallPaidTail([](rt::Request request, const json::object& record, const ::uos::types::ResponsesRequest& body, const openai_telemetry::UsageContext* context, const responses_handler::ResponsesTailOptions& tailOptions) { return responses_handler::runOrdinaryResponsesTail(request, record, body, context, tailOptions); });
  const auto dispatch = options.dispatch ? options.dispatch : defaultDispatchFor(paidTail);
  std::vector<std::string> attempted;
  std::optional<std::string> fallbackReason;
  std::optional<rt::Response> finalResponse;
  std::optional<openai_telemetry::UsageContext> dispatchContext;
  if (usageContext) {
    dispatchContext = *usageContext;
    dispatchContext->downstreamSignal = signal;
  }
  bool paidTierAllowed = true;
  std::size_t deepSeekStreamRetries = 0;
  for (std::size_t hopIndex = 0; hopIndex < plan.hops.size();) {
    const auto& hop = plan.hops[hopIndex];
    const bool paidTier = wf::DEEPSEEK_WATERFALL_PAID_PIN.get(hop.provider) != nullptr;
    if (signal.aborted() || (paidTier && !paidTierAllowed)) break;
    if (hop.provider == "lithos" && provider::lithos_rate_limits::lithosQuotaCoolingDown(rt::dateNow())) {
      ++hopIndex;
      continue;
    }
    if (fallbackReason) resetAbandonedAttempt(usageContext);
    const auto result = co_await attemptHop(dispatch, hop, req, rawRecord, rawBody, dispatchContext ? &*dispatchContext : nullptr, signal);
    if (std::find(attempted.begin(), attempted.end(), hop.provider) == attempted.end()) attempted.push_back(hop.provider);
    openai_telemetry::recordAttemptedProvider(usageContext, hop.provider);
    if (const auto* response = std::get_if<rt::Response>(&result)) {
      if (deepSeekStreamRetries > 0 && hop.provider == "deepseek") fallbackReason.reset();
      finalResponse = *response;
      break;
    }
    const auto& failure = std::get<HopFailure>(result);
    if (!fallbackReason) fallbackReason = wf::deepSeekWaterfallFailureReason(hop.provider, failure.reason);
    if (hop.provider == "deepseek" && failure.retrySameProvider && deepSeekStreamRetries < 1 && !signal.aborted()) {
      ++deepSeekStreamRetries;
      if (usageContext && usageContext->responseTelemetry) ++usageContext->responseTelemetry->inStreamRetries;
      continue;
    }
    // Every attempted direct route needs current authoritative unavailability
    // before paid admission. A paid refusal permits shopping the next paid
    // tier only when it establishes quota or capacity exhaustion.
    paidTierAllowed = paidTierAllowed && (failure.kind == AvailabilityFailure::quotaOrCapacity ||
      (!paidTier && failure.kind == AvailabilityFailure::credential));
    ++hopIndex;
  }
  if (fallbackReason && usageContext && usageContext->responseTelemetry) usageContext->responseTelemetry->fallbackReason = fallbackReason;
  if (signal.aborted()) {
    if (finalResponse) upstream_wire::cancelResponseBody(*finalResponse);
    co_return withAttemptedProviders(waterfallAbortResponse(signal, usageContext), attempted);
  }
  co_return withAttemptedProviders(finalResponse ? std::move(*finalResponse) : exhaustedResponse(), attempted);
}
}
