#include "uos/provider/venice_handlers.hpp"

#include "uos/bounded_response_body.hpp"
#include "uos/chat/stream_translation.hpp"
#include "uos/http.hpp"
#include "uos/inference_deadline.hpp"
#include "uos/openai.hpp"
#include "uos/provider/health.hpp"
#include "uos/provider/openrouter_streams.hpp"
#include "uos/provider/venice.hpp"
#include "uos/request_policy.hpp"
#include "uos/responses_failover_stream.hpp"
#include "uos/rt/fetch.hpp"
#include "uos/rt/json.hpp"
#include "uos/rt/text_codec.hpp"
#include "uos/upstream_wire.hpp"

#include <algorithm>
#include <utility>

namespace uos::provider::venice {
  namespace {
    namespace telemetry = openai_telemetry;
    namespace response_stream = responses_stream;
    namespace response_events = responses_failover_stream;
    using telemetry::UsageContext;
    using stream_relay::ProviderStreamFrame;

    constexpr std::string_view CHAT_URL = "https://api.venice.ai/api/v1/chat/completions";
    constexpr std::string_view RESPONSES_URL = "https://api.venice.ai/api/v1/responses";

    rt::Headers responseHeaders(const std::optional<std::string>& requestId) {
      rt::Headers headers{{"x-uos-upstream", std::string(PROVIDER_ID)}};
      if (requestId) headers.set("x-uos-provider-request-id", *requestId);
      return headers;
    }

    void recordHealth(double status, const std::optional<std::string>& requestId) {
      const std::string event = status == 401 || status == 403 ? "auth_invalid" : status == 402 || status == 429 ? "quota_exhausted"
        : status >= 500 ? "upstream_error" : status >= 400 ? "reachable" : "success";
      (void)health::recordVeniceProviderHealth(event, status, {}, requestId);
    }

    void recordFailureKind(const UsageContext* context, std::string kind) {
      if (context && context->responseTelemetry) context->responseTelemetry->failureKind = std::move(kind);
    }

    void markSemanticOutput(const UsageContext* context) {
      chat::stream_translation::markChatSemanticOutput(context);
      telemetry::recordFirstSemanticCommitment(context);
    }

    rt::Response failureResponse(double status, std::string message, std::string code, std::optional<std::string> param = std::nullopt) {
      return http::openaiError(status, std::move(message), std::move(code),
        {.type = status >= 500 || status == 499 ? "server_error" : "invalid_request_error", .param = std::move(param)});
    }

    rt::Task<rt::Response> dispatch(Endpoint endpoint, json::object body, std::string apiKey, rt::AbortSignal signal,
                                     const UsageContext* context, bool stream) {
      const std::string url(endpoint == Endpoint::chatCompletions ? CHAT_URL : RESPONSES_URL);
      rt::RequestInit init{
        .method = "POST",
        .headers = rt::Headers{{"Authorization", "Bearer " + apiKey}, {"Content-Type", "application/json"},
          {"Accept", stream ? "text/event-stream" : "application/json"}},
        .body = rt::jsonStringify(body),
        .signal = signal,
        .redirect = "error",
      };
      std::optional<api_key_policy::ApiKeyProviderDispatch> admission;
      if (context && context->beforeProviderDispatch && !signal.aborted()) {
        const rt::Promise<std::optional<api_key_policy::ApiKeyProviderDispatch>> pending(context->beforeProviderDispatch(std::string(PROVIDER_ID)));
        admission = co_await pending.wait();
      }
      if (signal.aborted()) {
        if (admission) co_await admission->cancelBeforeTransport();
        rt::rethrow(signal.reason());
      }
      if (admission) admission->markTransportStarted();
      telemetry::recordAttemptedProvider(context, std::string(PROVIDER_ID));
      telemetry::recordFirstProviderDispatch(context);
      std::optional<sentinel::upstream_capture::SentinelUpstreamAttemptHandle> attempt;
      if (context && context->sentinelUpstreamRecorder) attempt = context->sentinelUpstreamRecorder->startAttempt(std::string(PROVIDER_ID));
      try {
        const rt::Promise<rt::Response> pending(rt::fetch(url, init));
        auto upstream = co_await pending.wait();
        telemetry::recordFirstProviderHeaders(context);
        co_return attempt ? attempt->wrap(upstream) : upstream;
      } catch (...) {
        if (attempt) attempt->recordFetchError();
        throw;
      }
    }

    rt::Task<void> readChatFrames(rt::Response upstream, std::string model, rt::AbortSignal signal, rt::Yield<ProviderStreamFrame> yield) {
      const openrouter_streams::OpenRouterStreamOptions options{.signal = signal};
      const auto frames = openrouter_streams::iterateOpenRouterChatCompletionStream(std::move(upstream), options);
      bool hasOutput = false;
      rt::Reason failure;
      try {
        for (;;) {
          auto next = co_await frames.next();
          if (next.done) break;
          if (auto* chunk = std::get_if<deepseek::stream::DeepSeekStreamFrameChunk>(&*next.value)) {
            chunk->value["model"] = model;
            hasOutput = hasOutput || upstream_wire::chatChunkHasAnswerBearingOutput(chunk->value);
          }
          if (std::holds_alternative<deepseek::stream::DeepSeekStreamFrameDone>(*next.value) && !hasOutput) {
            throw response_stream::ResponsesStreamError(std::string(chat::stream_translation::EMPTY_UPSTREAM_COMPLETION_MESSAGE),
              {.kind = "empty_upstream_completion"});
          }
          co_await yield(std::move(*next.value));
        }
      } catch (...) { failure = std::current_exception(); }
      try { co_await frames.return_(); } catch (...) {}
      if (failure) std::rethrow_exception(failure);
    }

    std::string streamFailureKind(rt::Reason error) {
      if (const auto* streamError = response_stream::responsesStreamErrorOf(error)) return streamError->kind;
      if (error) try { std::rethrow_exception(error); }
      catch (const openrouter_streams::OpenRouterStreamError& failure) { return failure.kind; }
      catch (...) {}
      return "read_error";
    }

    rt::Response streamChat(rt::Response upstream, const std::string& model, const std::optional<std::string>& requestId,
                            const UsageContext* context, rt::AbortSignal requestSignal, rt::AbortSignal downstreamSignal) {
      stream_relay::ProviderChatStreamAdapter adapter;
      adapter.responseHeaders = responseHeaders;
      adapter.frames = [](rt::Response source, std::string requestedModel, stream_relay::ProviderStreamFrameOptions options) -> stream_relay::ProviderStreamIterator {
        return rt::AsyncGenerator<ProviderStreamFrame>([source, requestedModel, signal = options.signal](rt::Yield<ProviderStreamFrame> yield) {
          return readChatFrames(source, requestedModel, signal, std::move(yield));
        });
      };
      adapter.recordResponseHealth = recordHealth;
      adapter.recordProviderError = [](std::optional<double> status, std::optional<std::string> id) {
        (void)health::recordVeniceProviderHealth("upstream_error", status, {}, id);
      };
      adapter.recordCancellation = [](const UsageContext* usage) { recordFailureKind(usage, "cancellation"); };
      adapter.recordTransportFailure = [](const UsageContext* usage, rt::Reason error, std::string terminalType) {
        recordFailureKind(usage, terminalType == "cancelled" ? "cancellation" : streamFailureKind(error));
      };
      adapter.terminalTypeForError = [requestSignal](rt::Reason error, const rt::AbortSignal& signal) {
        const auto kind = streamFailureKind(error);
        if (kind == "inactivity_timeout" && !signal.aborted()) return std::string("deadline");
        if (kind == "premature_eof" && !signal.aborted()) return std::string("eof");
        return telemetry::classifyStreamFailure(error, requestSignal, signal);
      };
      adapter.streamErrorCode = "venice_upstream_stream_error";
      const auto response = stream_relay::relayChatCompletionStream(std::move(adapter), std::move(upstream), requestId,
        context, std::move(downstreamSignal), std::move(requestSignal), model);
      return rt::Response(response_stream::withSseKeepalive(*response.body()), {.status = 200, .headers = response.headers()});
    }

    rt::Task<void> readResponseEvents(response_stream::ResponsesStreamIterator source, std::string model,
                                       rt::Yield<response_stream::ResponsesStreamEvent> yield) {
      rt::Reason failure;
      try {
        for (;;) {
          auto next = co_await source.next();
          if (next.done) break;
          auto event = std::move(*next.value);
          if (auto* response = event.value.if_contains("response"); response && response->is_object()) {
            response->as_object()["model"] = model;
            event = response_events::responseEventFromValue(std::move(event.value));
          }
          co_await yield(std::move(event));
        }
      } catch (...) { failure = std::current_exception(); }
      try { co_await source.return_(); } catch (...) {}
      if (failure) std::rethrow_exception(failure);
    }

    std::optional<telemetry::UsageTokens> responseEventUsage(const response_stream::ResponsesStreamEvent& event) {
      const auto* response = rt::getObject(event.value, "response");
      return response ? telemetry::extractUsageTokens(rt::get(*response, "usage")) : std::nullopt;
    }

    rt::Response streamResponses(rt::ByteStream upstream, std::string model, std::optional<std::string> requestId,
                                 const UsageContext* context, rt::AbortSignal requestSignal, rt::AbortSignal downstreamSignal) {
      const auto usage = context ? std::make_shared<UsageContext>(*context) : nullptr;
      const rt::AbortController cancellation;
      const auto signal = rt::AbortSignal::any({requestSignal, cancellation.signal()});
      const auto source = response_stream::readResponsesStream(upstream, signal);
      response_stream::ResponsesStreamIterator iterator([source, model](rt::Yield<response_stream::ResponsesStreamEvent> yield) {
        return readResponseEvents(source, model, std::move(yield));
      });
      response_events::OwnedResponsesStreamOptions options{
        .initial = {}, .iterator = std::move(iterator), .responseId = std::nullopt,
        .signal = requestSignal, .downstreamSignal = downstreamSignal,
      };
      options.abortUpstream = [cancellation, upstream](rt::Reason reason) {
        cancellation.abort(reason);
        if (!upstream.locked()) (void)upstream.cancelPromise(reason).catch_(rt::ignoreRejection);
      };
      options.validateEvent = [](const response_stream::ResponsesStreamEvent& event) {
        if (event.type != "response.completed") return;
        const auto* response = rt::getObject(event.value, "response");
        if (!response || rt::getString(*response, "status") != "completed") {
          throw response_stream::ResponsesStreamError("Venice returned an invalid terminal Responses event.", {.kind = "malformed_event"});
        }
      };
      options.onEvent = [usage, requestId](response_stream::ResponsesStreamEvent event) {
        if (response_events::isSyntheticResponsesFailureEvent(event)) return;
        telemetry::recordFirstUpstreamSseEvent(usage.get());
        if (response_events::responsesEventSemanticKind(event)) markSemanticOutput(usage.get());
        if (event.terminal) {
          chat::stream_translation::recordResponsesTerminal(event, usage.get());
          const bool failed = event.type == "error" || event.type == "response.failed" || telemetry::responseIncompleteFailureKind(event).has_value();
          if (failed) (void)health::recordVeniceProviderHealth("upstream_error", 200, {}, requestId);
          else recordHealth(200, requestId);
        } else telemetry::recordResponsesEventTelemetry(usage.get(), event);
      };
      options.onFailure = [usage, requestSignal, downstreamSignal, requestId](rt::Reason error, response_events::OwnedResponsesStreamFailureDetails details) {
        const auto terminal = telemetry::classifyStreamFailure(error, requestSignal, downstreamSignal);
        telemetry::recordStreamTerminalType(usage.get(), terminal);
        if (terminal == "cancelled") return;
        telemetry::recordResponsesFailureTelemetry(usage.get(), error, &details);
        if (details.upstreamTerminal) telemetry::recordTerminalUsage(usage.get(), responseEventUsage(*details.upstreamTerminal), false);
        (void)health::recordVeniceProviderHealth("upstream_error", std::nullopt, {}, requestId);
      };
      options.onCancel = [usage](rt::Reason) {
        telemetry::recordStreamTerminalType(usage.get(), "cancelled");
        recordFailureKind(usage.get(), "cancellation");
      };
      auto headers = responseHeaders(requestId);
      headers.set("Content-Type", "text/event-stream");
      headers.set("Cache-Control", "no-cache");
      return rt::Response(response_stream::withSseKeepalive(response_events::createOwnedResponsesStream(std::move(options))),
        {.status = 200, .headers = headers});
    }

    rt::Response invalidUpstreamResponse(const UsageContext* context, const std::optional<std::string>& requestId) {
      telemetry::recordStreamTerminalType(context, "error");
      recordFailureKind(context, "invalid_upstream_response");
      (void)health::recordVeniceProviderHealth("upstream_error", 200, {}, requestId);
      return http::openaiError(502, "Venice returned an unusable response.", "venice_upstream_invalid_response",
        {.type = "server_error", .headers = responseHeaders(requestId)});
    }

    rt::Task<rt::Response> completeBuffered(rt::Response upstream, Endpoint endpoint, std::string model,
                                           std::optional<std::string> requestId, const UsageContext* context, rt::AbortSignal signal) {
      const bounded_response_body::ReadBoundedResponseBodyOptions options{
        .signal = signal, .maxBytes = 32 * 1024 * 1024, .timeoutMs = inference_deadline::BUFFERED_INFERENCE_DEADLINE_MS,
        .cancellationReason = "Venice response was incomplete",
      };
      auto reading = bounded_response_body::readBoundedResponseBody(upstream, options);
      const auto captured = co_await std::move(reading);
      if (!captured.complete) co_return invalidUpstreamResponse(context, requestId);
      json::value payload;
      try { payload = rt::jsonParse(rt::decodeUtf8(captured.bytes)); } catch (...) {}
      if (!payload.is_object()) co_return invalidUpstreamResponse(context, requestId);
      auto& object = payload.as_object();
      const bool chat = endpoint == Endpoint::chatCompletions;
      const auto status = rt::getString(payload, "status");
      if ((chat && !rt::getArray(payload, "choices")) || (!chat && status != "completed" && status != "incomplete" && status != "failed")) {
        co_return invalidUpstreamResponse(context, requestId);
      }
      const bool hasAnswer = chat ? upstream_wire::chatCompletionHasAnswerBearingOutput(object) : response_events::responsesPayloadHasAnswerBearingOutput(object);
      const bool completed = chat || status == "completed";
      const auto* rawUsage = rt::get(object, "usage");
      const auto usage = chat ? telemetry::extractChatUsageTokens(rawUsage) : telemetry::extractUsageTokens(rawUsage);
      if (completed && !hasAnswer) {
        telemetry::recordTerminalUsage(context, usage, false);
        telemetry::recordStreamTerminalType(context, "response.failed");
        recordFailureKind(context, "empty_upstream_completion");
        (void)health::recordVeniceProviderHealth("upstream_error", upstream.status(), {}, requestId);
        co_return http::openaiError(502, std::string(chat::stream_translation::EMPTY_UPSTREAM_COMPLETION_MESSAGE), "empty_upstream_completion",
          {.type = "server_error", .headers = responseHeaders(requestId)});
      }
      if (hasAnswer) markSemanticOutput(context);
      auto usagePending = telemetry::recordCompletionUsage(context, usage, completed);
      co_await usagePending.wait();
      telemetry::recordStreamTerminalType(context, completed ? "response.completed" : status == "failed" ? "response.failed" : "response.incomplete");
      if (status == "failed") (void)health::recordVeniceProviderHealth("upstream_error", upstream.status(), {}, requestId);
      else recordHealth(upstream.status(), requestId);
      object["model"] = model;
      co_return http::json(200, object, responseHeaders(requestId));
    }
  }

  rt::Task<rt::Response> handleTextRequest(rt::Request request, json::object body, std::string model, Endpoint endpoint, bool enabled,
                                         const openai_telemetry::UsageContext* context) {
    if (context && context->responseTelemetry) {
      context->responseTelemetry->model = model;
      context->responseTelemetry->provider = std::string(PROVIDER_ID);
    }
    if (!enabled) co_return failureResponse(503, "Venice is disabled by the provider selection.", "provider_disabled");
    const auto key = readApiKey();
    if (!key) co_return failureResponse(503, "Venice is not configured.", "venice_api_key_missing");
    const auto stream = request_policy::parseStreamField(rt::get(body, "stream"));
    if (const auto* failure = std::get_if<request_policy::ParseFieldNotOk>(&stream)) {
      co_return failureResponse(400, failure->message, "invalid_request_error", "stream");
    }
    const bool wantsStream = std::get<request_policy::ParseStreamFieldOk>(stream).value;
    const bool chat = endpoint == Endpoint::chatCompletions;
    if (!chat) {
      for (const auto* field : {"previous_response_id", "conversation"}) {
        if (!rt::isNullish(rt::get(body, field))) {
          co_return failureResponse(400, "Venice Responses requires the full input history.", "invalid_request_error", field);
        }
        body.erase(field);
      }
      body.erase("client_metadata");
      body.erase("store");
    }
    const auto snapshot = co_await fetchTextModels();
    if (!snapshot) co_return failureResponse(503, "Venice model discovery is unavailable.", "venice_models_unavailable");
    if (std::none_of(snapshot->models.begin(), snapshot->models.end(), [&model](const TextModel& offer) { return offer.id == model; })) {
      co_return failureResponse(404, "The requested model is not served by Venice.", "model_not_found", "model");
    }
    body["model"] = model.substr(MODEL_PREFIX.size());
    body["stream"] = wantsStream;
    const auto* rawReasoning = rt::getObject(body, "reasoning");
    const auto effort = chat ? rt::getString(body, "reasoning_effort") : rawReasoning ? rt::getString(*rawReasoning, "effort") : std::nullopt;
    const std::optional<std::string> reasoning = effort ? std::optional(std::string(*effort)) : std::nullopt;
    if (effort == "ultra") {
      if (chat) body["reasoning_effort"] = "max";
      else body.at("reasoning").as_object()["effort"] = "max";
    }
    if (chat) {
      body["venice_parameters"] = json::object{{"include_venice_system_prompt", false}, {"enable_web_search", "off"}, {"enable_web_scraping", false}};
      if (wantsStream && !body.contains("stream_options")) body["stream_options"] = json::object{{"include_usage", true}};
      if (!wantsStream) body.erase("stream_options");
    }
    if (context && context->responseTelemetry) context->responseTelemetry->outputTokenAllowance = rt::getNumber(body, chat ? "max_completion_tokens" : "max_output_tokens");
    const telemetry::RecordRequestUsageDetails details{model, chat ? "chat.completions" : "responses", wantsStream, reasoning,
      telemetry::promptCacheKeyPresent(body), telemetry::promptCacheModeFor(body), 0};
    co_await telemetry::recordRequestUsage(context, details).wait();
    body.erase("prompt_cache_options");

    const auto downstreamSignal = openai::downstreamSignalFor(request, context);
    const auto requestSignal = openai::inferenceSignal(request, context);
    std::optional<rt::Response> upstream;
    try {
      auto pending = dispatch(endpoint, std::move(body), *key, requestSignal, context, wantsStream);
      upstream = co_await std::move(pending);
    } catch (const api_key_policy::ApiKeyQuotaDispatchError&) { throw; }
    catch (...) {
      const auto type = telemetry::classifyPreHeaderFailure(std::current_exception(), requestSignal, downstreamSignal);
      telemetry::recordStreamTerminalType(context, type);
      if (type == "cancelled") co_return failureResponse(499, "Request was cancelled.", "request_cancelled");
      (void)health::recordVeniceProviderHealth("upstream_error");
      if (type == "deadline") co_return failureResponse(504, "The Venice request timed out.", "gateway_timeout");
      co_return failureResponse(502, "Venice is unreachable.", "venice_upstream_unreachable");
    }
    const auto requestId = upstream_wire::providerRequestIdFromResponse(*upstream);
    if (context && context->responseTelemetry) context->responseTelemetry->providerRequestId = requestId;
    if (!upstream->ok()) {
      recordHealth(upstream->status(), requestId);
      telemetry::recordStreamTerminalType(context, "response.failed");
      auto error = upstream_wire::toOpenAiUpstreamErrorResponse(*upstream, std::string(PROVIDER_ID), requestSignal);
      co_return co_await std::move(error);
    }
    if (!wantsStream) {
      auto completion = completeBuffered(*upstream, endpoint, std::move(model), requestId, context, requestSignal);
      co_return co_await std::move(completion);
    }
    const auto upstreamBody = upstream->body();
    if (!upstreamBody) co_return invalidUpstreamResponse(context, requestId);
    if (chat) co_return streamChat(*upstream, model, requestId, context, requestSignal, downstreamSignal);
    co_return streamResponses(*upstreamBody, std::move(model), requestId, context, requestSignal, downstreamSignal);
  }
}
