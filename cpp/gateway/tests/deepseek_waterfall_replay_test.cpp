// Links the sources of tests/lithos_wiring_test.cpp.
#include "tests/helpers/openai_compat_harness.hpp"
#include "uos/deepseek/handlers.hpp"
#include "uos/deepseek/index.hpp"
#include "uos/deepseek/waterfall.hpp"
#include "uos/deepseek/waterfall_handler.hpp"
#include "uos/models/openrouter_models.hpp"
#include "uos/provider/lithos.hpp"
#include "uos/provider/lithos_handlers.hpp"
#include "uos/provider/lithos_rate_limits.hpp"
#include "uos/provider/metered_access.hpp"
#include "uos/provider/openrouter.hpp"
#include "uos/responses_replay.hpp"
#include "uos/responses_stream.hpp"
#include "uos/rt/clock.hpp"
#include "uos/rt/env.hpp"
#include "uos/rt/fetch.hpp"
#include "uos/rt/json.hpp"
#include "uos/rt/stream.hpp"
#include "uos/rt/string.hpp"
#include "uos/rt/test_async.hpp"
#include "uos/rt/text_codec.hpp"

#include <cstddef>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace {
  namespace rt = uos::rt;
  namespace json = uos::json;
  namespace h = uos::tests::helpers::openai_compat_harness;
  namespace wf = uos::deepseek::waterfall_handler;
  namespace rs = uos::responses_stream;

  using ResponsesEvent = uos::responses_stream::ResponsesStreamEvent;
  using ScriptedNext = rt::IteratorResult<ResponsesEvent>;

  constexpr std::size_t REASONING_DELTAS = 1000;
  constexpr std::size_t REASONING_CHUNK_BYTES = 10;

  std::string urlOf(rt::RequestInfo input) {
    if (const auto* text = std::get_if<std::string>(&input)) return *text;
    if (const auto* url = std::get_if<rt::URL>(&input)) return url->href();
    return std::get<rt::Request>(input).url();
  }

  struct ProviderEnvironment {
    rt::env::ScopedOverride environment;
    explicit ProviderEnvironment(bool useDeepseek, bool useLithos, bool useOpenRouter = false)
        : environment({
            {"DEEPSEEK_API_KEY", useDeepseek ? std::optional<std::string>("deepseek-waterfall-replay-key") : std::nullopt},
            {"LITHOSAI_API_KEY", useLithos ? std::optional<std::string>("lithos-waterfall-replay-key") : std::nullopt},
            {"OPENROUTER_API_KEY", useOpenRouter ? std::optional<std::string>("openrouter-waterfall-replay-key") : std::nullopt},
            {"SURPLUS_API_KEY", std::nullopt},
            {"METERED_API_KEY", std::nullopt},
            {"OPENLUX_API_KEY", std::nullopt},
          }) {}
  };

  struct MeteredTestAccess {
    MeteredTestAccess() { uos::provider::metered_access::setAllowMeteredForTest(true); }
    ~MeteredTestAccess() { uos::provider::metered_access::setAllowMeteredForTest(std::nullopt); }
  };

  struct LithosWindowReset {
    LithosWindowReset() { uos::provider::lithos_rate_limits::clearLithosFailoverWindows(); }
    ~LithosWindowReset() { uos::provider::lithos_rate_limits::clearLithosFailoverWindows(); }
  };

  struct ScriptedChatStream {
    std::vector<std::string> frames;
    std::size_t next = 0;
    std::size_t pulled = 0;
    std::size_t cancelled = 0;
    std::optional<std::size_t> gateAt;
    bool gateHit = false;
    rt::Resolvers<void> gate = rt::withResolvers<void>();
    rt::Resolvers<void> gateHitSignal = rt::withResolvers<void>();
  };

  rt::ByteStream scriptedChatStream(std::shared_ptr<ScriptedChatStream> state) {
    rt::UnderlyingSource<rt::ByteChunk> source;
    source.pull = [state](rt::ReadableStreamDefaultController<rt::ByteChunk> controller) -> rt::Task<void> {
      if (state->gateAt && state->next == *state->gateAt && !state->gateHit) {
        state->gateHit = true;
        state->gateHitSignal.resolve();
        co_await state->gate.promise.wait();
      }
      if (state->next >= state->frames.size()) {
        controller.close();
        co_return;
      }
      controller.enqueue(rt::encodeUtf8(state->frames[state->next]));
      state->next += 1;
      state->pulled += 1;
    };
    source.cancel = [state](rt::Reason) { state->cancelled += 1; };
    return rt::ByteStream(std::move(source));
  }

  struct ChatFixture {
    std::vector<std::string> frames;
    std::size_t semanticChunk = 0;
    std::string reasoningText;
    std::string visibleText;
  };

  ChatFixture buildChatFixture(std::string_view model, bool visible = true, std::size_t deltaCount = REASONING_DELTAS,
                               std::string_view reasoningPrefix = "chunk", std::size_t tailChunks = 200) {
    ChatFixture output;
    const auto appendChunk = [&](json::object delta, std::optional<std::string_view> finish = std::nullopt) {
      json::object choice{{"index", 0}, {"delta", std::move(delta)},
                          {"finish_reason", finish ? json::value(std::string(*finish)) : json::value(nullptr)}};
      json::object chunk{{"id", "chatcmpl-waterfall-replay"}, {"object", "chat.completion.chunk"},
                         {"created", 1'790'000'000}, {"model", std::string(model)}, {"choices", json::array{std::move(choice)}}};
      output.frames.push_back("data: " + rt::jsonStringify(json::value(chunk)) + "\n\n");
    };
    appendChunk(json::object{{"role", "assistant"}, {"content", ""}});
    for (std::size_t index = 0; index < deltaCount; ++index) {
      const std::string suffix = std::to_string(index);
      const std::string chunk = std::string(reasoningPrefix) +
        std::string(REASONING_CHUNK_BYTES - reasoningPrefix.size() - suffix.size(), '0') + suffix;
      output.reasoningText += chunk;
      appendChunk(json::object{{"reasoning_content", chunk}});
    }
    output.semanticChunk = output.frames.size();
    if (visible) {
      appendChunk(json::object{{"content", "ANSWER_1"}});
      output.visibleText = "ANSWER_1";
      for (std::size_t index = 0; index < tailChunks; ++index) {
        const std::optional<std::string_view> finish = index + 1 == tailChunks ? std::optional<std::string_view>("stop") : std::nullopt;
        appendChunk(json::object{{"content", "x"}}, finish);
        output.visibleText += "x";
      }
    } else {
      appendChunk(json::object{}, "stop");
    }
    json::object usageChunk{{"id", "chatcmpl-waterfall-replay"}, {"object", "chat.completion.chunk"},
                            {"created", 1'790'000'001}, {"model", std::string(model)}, {"choices", json::array{}},
                            {"usage", json::object{{"prompt_tokens", 11}, {"completion_tokens", 22}, {"total_tokens", 33}}}};
    output.frames.push_back("data: " + rt::jsonStringify(json::value(usageChunk)) + "\n\n");
    output.frames.push_back("data: [DONE]\n\n");
    return output;
  }

  rt::Fetch fetchFor(std::shared_ptr<ScriptedChatStream> deepseek, std::shared_ptr<ScriptedChatStream> lithos,
                     std::vector<std::string>* chatOrder = nullptr) {
    return rt::Fetch([deepseek = std::move(deepseek), lithos = std::move(lithos), chatOrder](rt::RequestInfo input, rt::RequestInit) -> rt::Response {
      const std::string url = urlOf(input);
      if (url == std::string(uos::deepseek::index::DEEPSEEK_CHAT_COMPLETIONS_URL) && deepseek) {
        if (chatOrder) chatOrder->emplace_back("deepseek");
        return rt::Response(rt::BodyInit{scriptedChatStream(deepseek)},
                            {.status = 200, .headers = rt::Headers{{"content-type", "text/event-stream"}, {"x-request-id", "deepseek-replay-id"}}});
      }
      if (url == std::string(uos::provider::lithos::LITHOS_CHAT_COMPLETIONS_URL) && lithos) {
        if (chatOrder) chatOrder->emplace_back("lithos");
        return rt::Response(rt::BodyInit{scriptedChatStream(lithos)},
                            {.status = 200, .headers = rt::Headers{{"content-type", "text/event-stream"}}});
      }
      // Background Flash-catalogue warmers are not the request under test.
      return rt::Response::json(json::object{{"data", json::array{}}, {"object", "list"}});
    });
  }

  json::object waterfallRequestBody() {
    return json::object{
      {"model", std::string(uos::deepseek::waterfall::DEEPSEEK_WATERFALL_MODEL_ID)},
      {"input", json::array{json::object{{"type", "message"}, {"role", "user"},
                                         {"content", json::array{json::object{{"type", "input_text"}, {"text", "hello"}}}}}}},
      {"stream", true},
      {"reasoning", json::object{{"effort", "high"}}},
    };
  }

  rt::Request waterfallRequest(const json::object& body, std::optional<rt::AbortSignal> signal = std::nullopt) {
    return rt::Request("https://ai.ubq.fi/v1/responses",
                       {.method = "POST", .headers = rt::Headers{{"content-type", "application/json"}},
                        .body = rt::jsonStringify(body), .signal = signal});
  }

  wf::DeepSeekWaterfallOptions singleProviderOptions(std::string provider) {
    wf::DeepSeekWaterfallOptions options;
    options.selection = nullptr;
    options.enabled = [provider](const uos::deepseek::waterfall::DeepSeekWaterfallProvider& candidate) { return candidate == provider; };
    options.configured = [](const uos::deepseek::waterfall::DeepSeekWaterfallProvider&) { return true; };
    options.dispatch = [provider](const wf::DeepSeekWaterfallDispatchInput& input) -> rt::Task<rt::Response> {
      if (provider == "lithos") {
        uos::provider::lithos_handlers::HandleLithosResponsesOptions lithosOptions;
        lithosOptions.refusalWaitPolicy = uos::provider::lithos_rate_limits::LITHOS_IMMEDIATE_FAILOVER_WAIT_POLICY;
        co_return co_await uos::provider::lithos_handlers::handleLithosResponses(
          input.req, input.rawRecord, input.model, input.usageContext, lithosOptions);
      }
      co_return co_await uos::deepseek::handlers::handleDeepSeekResponses(
        input.req, input.rawRecord, input.model, input.usageContext);
    };
    return options;
  }

  wf::DeepSeekWaterfallOptions failoverOptions() {
    wf::DeepSeekWaterfallOptions options;
    options.selection = nullptr;
    options.enabled = [](const uos::deepseek::waterfall::DeepSeekWaterfallProvider& candidate) {
      return candidate == "lithos" || candidate == "deepseek";
    };
    options.configured = [](const uos::deepseek::waterfall::DeepSeekWaterfallProvider&) { return true; };
    options.dispatch = [](const wf::DeepSeekWaterfallDispatchInput& input) -> rt::Task<rt::Response> {
      if (input.provider == "lithos") {
        uos::provider::lithos_handlers::HandleLithosResponsesOptions lithosOptions;
        lithosOptions.refusalWaitPolicy = uos::provider::lithos_rate_limits::LITHOS_IMMEDIATE_FAILOVER_WAIT_POLICY;
        co_return co_await uos::provider::lithos_handlers::handleLithosResponses(
          input.req, input.rawRecord, input.model, input.usageContext, lithosOptions);
      }
      co_return co_await uos::deepseek::handlers::handleDeepSeekResponses(
        input.req, input.rawRecord, input.model, input.usageContext);
    };
    return options;
  }

  struct CoalescedExpectation {
    std::size_t reasoningFrames = 0;
    std::size_t reasoningDone = 0;
    std::string reasoningText;
    std::string visibleText;
    bool terminalCompleted = false;
  };

  CoalescedExpectation verifyCoalescedEvents(const std::vector<ResponsesEvent>& events, const ChatFixture& scripted) {
    CoalescedExpectation observed;
    std::optional<std::string_view> reasoningItemId;
    for (std::size_t index = 0; index < events.size(); ++index) {
      const ResponsesEvent& event = events[index];
      EXPECT_EQ(rt::getNumber(event.value, "sequence_number"), std::optional<double>(static_cast<double>(index)));
      if (event.type == "response.output_item.added") {
        if (const auto* item = rt::getObject(event.value, "item");
            item && rt::getString(*item, "type") == std::optional<std::string_view>("reasoning")) {
          reasoningItemId = rt::getString(*item, "id");
        }
      }
      if (event.type == "response.reasoning_summary_text.delta") {
        ++observed.reasoningFrames;
        const auto delta = rt::getString(event.value, "delta");
        ASSERT(delta.has_value());
        EXPECT(!delta->empty());
        EXPECT(delta->size() <= uos::responses_replay::MAX_REPLAY_REASONING_DELTA_BYTES);
        observed.reasoningText.append(*delta);
        EXPECT(!rt::hasOwn(event.value, "response_id"));
        EXPECT_EQ(rt::getString(event.value, "item_id"), reasoningItemId);
        EXPECT_EQ(rt::getNumber(event.value, "output_index"), std::optional<double>(0));
        EXPECT_EQ(rt::getNumber(event.value, "summary_index"), std::optional<double>(0));
      }
      if (event.type == "response.reasoning_summary_text.done") {
        ++observed.reasoningDone;
        EXPECT_EQ(rt::getString(event.value, "text"), std::optional<std::string_view>(std::string_view(scripted.reasoningText)));
      }
      if (event.type == "response.output_text.delta")
        observed.visibleText += rt::getString(event.value, "delta").value_or("");
      if (event.type == "response.output_text.done")
        EXPECT_EQ(rt::getString(event.value, "text"), std::optional<std::string_view>(std::string_view(scripted.visibleText)));
      if (event.terminal) {
        EXPECT_EQ(index + 1, events.size());
        EXPECT_EQ(event.type, std::string("response.completed"));
        observed.terminalCompleted = event.type == "response.completed";
      }
    }
    const std::size_t expectedFrames =
      (scripted.reasoningText.size() + uos::responses_replay::MAX_REPLAY_REASONING_DELTA_BYTES - 1) /
      uos::responses_replay::MAX_REPLAY_REASONING_DELTA_BYTES;
    EXPECT_EQ(expectedFrames, std::size_t{2});
    EXPECT_EQ(observed.reasoningFrames, expectedFrames);
    EXPECT_EQ(observed.reasoningDone, std::size_t{1});
    EXPECT_EQ(observed.reasoningText, scripted.reasoningText);
    EXPECT_EQ(observed.visibleText, scripted.visibleText);
    EXPECT(observed.terminalCompleted);
    return observed;
  }
}

ASYNC_TEST("deepseek waterfall: real Chat translator reasoning deltas coalesce and replay pull-driven") {
  h::Fixture fixture;
  ProviderEnvironment environment(true, false);
  MeteredTestAccess metered;
  const auto scripted = buildChatFixture("deepseek-flash");
  auto state = std::make_shared<ScriptedChatStream>();
  state->frames = scripted.frames;
  state->gateAt = scripted.semanticChunk + 1;
  const rt::GlobalFetchOverride fetch(fetchFor(state, nullptr));

  const auto body = waterfallRequestBody();
  auto options = singleProviderOptions("deepseek");
  auto task = wf::handleDeepSeekWaterfallResponses(waterfallRequest(body), body, uos::types::ResponsesRequest{}, nullptr, options);
  const rt::Response response = co_await std::move(task);
  ASSERT_EQ(response.status(), 200);
  EXPECT_EQ(response.headers().get("x-uos-attempted-providers"), std::optional<std::string>("deepseek"));
  EXPECT_EQ(state->pulled, scripted.semanticChunk + 1);
  EXPECT(state->pulled < scripted.frames.size());

  const auto responseBody = response.body();
  ASSERT(responseBody.has_value());
  auto iterator = uos::responses_stream::readResponsesStream(*responseBody);
  std::vector<ResponsesEvent> events;
  bool semanticSeen = false;
  while (!semanticSeen) {
    ScriptedNext next = co_await iterator.next();
    ASSERT(!next.done && next.value.has_value());
    if (next.value->type == "response.output_text.delta" &&
        rt::getString(next.value->value, "delta") == std::optional<std::string_view>("ANSWER_1")) {
      semanticSeen = true;
    }
    events.push_back(std::move(*next.value));
  }
  EXPECT_EQ(state->pulled, scripted.semanticChunk + 1);

  rt::Promise<ScriptedNext> pending(iterator.next());
  if (!state->gateHit) co_await state->gateHitSignal.promise.wait();
  EXPECT(state->gateHit);
  EXPECT(pending.pending());
  state->gate.resolve();
  ScriptedNext resumed = co_await pending.wait();
  ASSERT(!resumed.done && resumed.value.has_value());
  EXPECT_EQ(resumed.value->type, std::string("response.output_text.delta"));
  EXPECT_EQ(rt::getString(resumed.value->value, "delta"), std::optional<std::string_view>("x"));
  events.push_back(std::move(*resumed.value));
  EXPECT(state->pulled > scripted.semanticChunk + 1);
  EXPECT(state->pulled < scripted.frames.size());

  for (;;) {
    ScriptedNext next = co_await iterator.next();
    if (next.done) break;
    ASSERT(next.value.has_value());
    events.push_back(std::move(*next.value));
  }
  verifyCoalescedEvents(events, scripted);
  co_await h::settleHarness();
  co_await rt::sleep(1.0);
}

ASYNC_TEST("lithos waterfall: real Chat translator reasoning deltas coalesce through shared replay") {
  h::Fixture fixture;
  ProviderEnvironment environment(false, true);
  MeteredTestAccess metered;
  LithosWindowReset windows;
  const auto scripted = buildChatFixture("deepseek-ai/DeepSeek-V4.1-Flash");
  auto state = std::make_shared<ScriptedChatStream>();
  state->frames = scripted.frames;
  state->gateAt = scripted.semanticChunk + 1;
  const rt::GlobalFetchOverride fetch(fetchFor(nullptr, state));

  const auto body = waterfallRequestBody();
  auto options = singleProviderOptions("lithos");
  auto task = wf::handleDeepSeekWaterfallResponses(waterfallRequest(body), body, uos::types::ResponsesRequest{}, nullptr, options);
  const rt::Response response = co_await std::move(task);
  ASSERT_EQ(response.status(), 200);
  EXPECT_EQ(response.headers().get("x-uos-attempted-providers"), std::optional<std::string>("lithos"));
  EXPECT_EQ(state->pulled, scripted.semanticChunk + 1);
  EXPECT(state->pulled < scripted.frames.size());

  const auto responseBody = response.body();
  ASSERT(responseBody.has_value());
  auto iterator = uos::responses_stream::readResponsesStream(*responseBody);
  std::vector<ResponsesEvent> events;
  bool semanticSeen = false;
  while (!semanticSeen) {
    ScriptedNext next = co_await iterator.next();
    ASSERT(!next.done && next.value.has_value());
    if (next.value->type == "response.output_text.delta" &&
        rt::getString(next.value->value, "delta") == std::optional<std::string_view>("ANSWER_1")) {
      semanticSeen = true;
    }
    events.push_back(std::move(*next.value));
  }
  EXPECT_EQ(state->pulled, scripted.semanticChunk + 1);
  state->gate.resolve();

  for (;;) {
    ScriptedNext next = co_await iterator.next();
    if (next.done) break;
    ASSERT(next.value.has_value());
    events.push_back(std::move(*next.value));
  }
  verifyCoalescedEvents(events, scripted);
  co_await h::settleHarness();
  co_await rt::sleep(1.0);
}

ASYNC_TEST("deepseek waterfall: replay cancellation returns the pending read without draining upstream") {
  h::Fixture fixture;
  ProviderEnvironment environment(true, false);
  MeteredTestAccess metered;
  const auto scripted = buildChatFixture("deepseek-flash");
  auto state = std::make_shared<ScriptedChatStream>();
  state->frames = scripted.frames;
  state->gateAt = scripted.semanticChunk + 1;
  const rt::GlobalFetchOverride fetch(fetchFor(state, nullptr));

  const auto body = waterfallRequestBody();
  auto options = singleProviderOptions("deepseek");
  auto task = wf::handleDeepSeekWaterfallResponses(waterfallRequest(body), body, uos::types::ResponsesRequest{}, nullptr, options);
  const rt::Response response = co_await std::move(task);
  ASSERT_EQ(response.status(), 200);

  const auto responseBody = response.body();
  ASSERT(responseBody.has_value());
  const auto reader = responseBody->getReader();
  std::size_t bufferedFrames = 0;
  bool semanticSeen = false;
  while (!semanticSeen) {
    auto read = co_await reader.read();
    ASSERT(!read.done && read.value.has_value());
    const std::string frame = rt::decodeUtf8(*read.value);
    ++bufferedFrames;
    if (frame.find("ANSWER_1") != std::string::npos) semanticSeen = true;
  }
  EXPECT(bufferedFrames > std::size_t{4});
  EXPECT_EQ(state->pulled, scripted.semanticChunk + 1);

  auto pending = reader.readPromise();
  if (!state->gateHit) co_await state->gateHitSignal.promise.wait();
  EXPECT(pending.pending());
  co_await reader.cancel();
  auto cancelledRead = co_await pending.wait();
  EXPECT(cancelledRead.done);
  EXPECT(!cancelledRead.value.has_value());
  co_await reader.closed().wait();

  state->gate.resolve();
  for (int attempt = 0; attempt < 100 && state->cancelled == 0; ++attempt) co_await rt::sleep(1.0);
  EXPECT(state->cancelled >= std::size_t{1});
  const std::size_t pulledAfterCancel = state->pulled;
  co_await rt::sleep(1.0);
  EXPECT_EQ(state->pulled, pulledAfterCancel);
  EXPECT(state->pulled < scripted.frames.size());
  auto afterCancel = co_await reader.read();
  EXPECT(afterCancel.done);
  EXPECT(!afterCancel.value.has_value());
  co_await h::settleHarness();
  co_await rt::sleep(1.0);
}

ASYNC_TEST("deepseek waterfall: 1000 precommit reasoning deltas fail over before semantic output") {
  h::Fixture fixture;
  ProviderEnvironment environment(true, true);
  MeteredTestAccess metered;
  LithosWindowReset windows;
  const auto failing = buildChatFixture("deepseek-flash", false, REASONING_DELTAS, "reject");
  const auto serving = buildChatFixture("deepseek-ai/DeepSeek-V4.1-Flash", true, 12, "chunk", 2);
  auto failingState = std::make_shared<ScriptedChatStream>();
  failingState->frames = failing.frames;
  auto servingState = std::make_shared<ScriptedChatStream>();
  servingState->frames = serving.frames;
  servingState->gateAt = serving.semanticChunk + 1;
  std::vector<std::string> chatOrder;
  const rt::GlobalFetchOverride fetch(fetchFor(failingState, servingState, &chatOrder));

  const auto body = waterfallRequestBody();
  auto options = failoverOptions();
  auto task = wf::handleDeepSeekWaterfallResponses(waterfallRequest(body), body, uos::types::ResponsesRequest{}, nullptr, options);
  const rt::Response response = co_await std::move(task);
  ASSERT_EQ(response.status(), 200);
  EXPECT_EQ(response.headers().get("x-uos-attempted-providers"), std::optional<std::string>("deepseek,lithos"));
  EXPECT_EQ(chatOrder, (std::vector<std::string>{"deepseek", "lithos"}));
  EXPECT_EQ(failingState->pulled, failing.frames.size());
  EXPECT_EQ(servingState->pulled, serving.semanticChunk + 1);
  servingState->gate.resolve();

  const auto responseBody = response.body();
  ASSERT(responseBody.has_value());
  auto iterator = uos::responses_stream::readResponsesStream(*responseBody);
  std::vector<ResponsesEvent> events;
  bool sawDiscardedReasoning = false;
  std::string visibleText;
  std::size_t terminals = 0;
  for (;;) {
    ScriptedNext next = co_await iterator.next();
    if (next.done) break;
    ASSERT(next.value.has_value());
    if (next.value->raw.find("reject") != std::string::npos) sawDiscardedReasoning = true;
    if (next.value->type == "response.output_text.delta")
      visibleText += rt::getString(next.value->value, "delta").value_or("");
    if (next.value->terminal) {
      ++terminals;
      EXPECT_EQ(next.value->type, std::string("response.completed"));
    }
    events.push_back(std::move(*next.value));
  }
  EXPECT(!sawDiscardedReasoning);
  EXPECT_EQ(visibleText, serving.visibleText);
  EXPECT_EQ(terminals, std::size_t{1});
  ASSERT(!events.empty());
  EXPECT_EQ(events.back().type, std::string("response.completed"));
  co_await h::settleHarness();
  co_await rt::sleep(1.0);
}

namespace {
  namespace access = uos::provider::metered_access;
  namespace telemetry = uos::openai_telemetry;
  namespace waterfall = uos::deepseek::waterfall;

  rt::Response providerRefusal(int status, std::string code, std::string message = "fixture refusal") {
    return rt::Response::json(json::object{{"error", json::object{{"code", std::move(code)}, {"message", std::move(message)}}}}, {.status = status});
  }

  rt::Response responsesFixture(std::string_view id, std::initializer_list<json::object> events) {
    std::string body;
    const auto append = [&](const json::object& event) {
      body += "event: " + std::string(rt::getString(event, "type").value()) + "\ndata: " + rt::jsonStringify(event) + "\n\n";
    };
    append({{"type", "response.created"}, {"response", json::object{{"id", id}}}});
    for (const auto& event : events) append(event);
    return rt::Response(body, {.headers = rt::Headers{{"content-type", "text/event-stream"}}});
  }

  json::object streamRefusal(std::string code, std::string message = "fixture refusal") {
    return {{"type", "response.failed"}, {"response", json::object{{"status", "failed"},
      {"error", json::object{{"code", std::move(code)}, {"message", std::move(message)}}}}}};
  }

  rt::Response servingResponse() {
    return responsesFixture("resp_serving", {
      {{"type", "response.output_text.delta"}, {"delta", "FALLBACK_ANSWER"}},
      {{"type", "response.completed"}, {"response", json::object{{"id", "resp_serving"}, {"status", "completed"}}}},
    });
  }

  wf::DeepSeekWaterfallOptions scriptedOptions(wf::DeepSeekWaterfallDispatch dispatch) {
    wf::DeepSeekWaterfallOptions options;
    options.selection = nullptr;
    options.configured = [](const std::string&) { return true; };
    options.dispatch = std::move(dispatch);
    return options;
  }

  rt::Task<rt::Response> postWaterfall(wf::DeepSeekWaterfallOptions options, const telemetry::UsageContext* context = nullptr) {
    const auto body = waterfallRequestBody();
    co_return co_await wf::handleDeepSeekWaterfallResponses(waterfallRequest(body), body, body, context, options);
  }

  struct OpenRouterCatalogReset {
    OpenRouterCatalogReset() { uos::models::openrouter_models::resetOpenRouterModelsCacheForTest(); }
    ~OpenRouterCatalogReset() {
      uos::models::openrouter_models::setOpenRouterModelsFetchForTest({});
      uos::models::openrouter_models::resetOpenRouterModelsCacheForTest();
    }
  };
}

ASYNC_TEST("deepseek waterfall: official HTTP 401 and Lithos HTTP 402 reach the next eligible provider") {
  h::Fixture fixture;
  ProviderEnvironment environment(true, true, true);
  LithosWindowReset windows;
  OpenRouterCatalogReset catalog;
  namespace models = uos::models::openrouter_models;
  const auto aliases = uos::deepseek::flash_aliases::currentDeepSeekFlashAliases();
  const auto catalogResponse = [](const std::string& model) {
    return rt::Response::json(json::object{{"data", json::array{json::object{{"id", model}}}}});
  };
  models::setOpenRouterModelsFetchForTest(rt::Fetch([catalogResponse, model = aliases.models.openrouter](rt::RequestInfo, rt::RequestInit) {
    return catalogResponse(model);
  }));
  access::setAllowMeteredForTest(false);
  const auto restorePolicy = rt::scopeExit([] { access::setAllowMeteredForTest(std::nullopt); });
  const access::Policy policy{
    .key_id = "waterfall-authorized-fallback",
    .allowlist = {{"deepseek", aliases.models.deepseek}, {"lithos", aliases.models.lithos},
                  {"openrouter", aliases.models.openrouter}, {"surplus", aliases.models.surplus}},
    .monthly_limit_microcredits = std::nullopt,
    .updated_at_ms = rt::dateNow(),
  };
  co_await access::setPolicy(policy, h::kvStub);
  std::vector<std::string> requests;
  const rt::GlobalFetchOverride fetch(rt::Fetch([&](rt::RequestInfo input, rt::RequestInit init) -> rt::Response {
    const auto url = urlOf(input);
    if (url == uos::provider::lithos::LITHOS_CHAT_COMPLETIONS_URL) {
      requests.push_back("lithos");
      return providerRefusal(402, "insufficient_quota", "PRIVATE_LITHOS_FAILURE");
    }
    if (url == uos::deepseek::index::DEEPSEEK_CHAT_COMPLETIONS_URL) {
      requests.push_back("deepseek");
      return providerRefusal(401, "invalid_api_key", "PRIVATE_DEEPSEEK_FAILURE");
    }
    if (url == uos::provider::openrouter::OPENROUTER_RESPONSES_URL) {
      requests.push_back("openrouter");
      const auto* body = init.body ? std::get_if<std::string>(&*init.body) : nullptr;
      EXPECT(body != nullptr);
      if (body) {
        const auto request = rt::jsonParse(*body);
        EXPECT_EQ(rt::getString(request, "model"), aliases.models.openrouter);
      }
      return servingResponse();
    }
    return rt::Response::json(json::object{{"data", json::array{}}});
  }));

  wf::DeepSeekWaterfallOptions options;
  options.selection = nullptr;
  options.configured = [](const std::string& provider) {
    return provider == "surplus" || waterfall::deepSeekWaterfallProviderConfigured(provider);
  };
  std::size_t paidDispatches = 0;
  options.paidTail = [&](rt::Request, const json::object&, const uos::types::ResponsesRequest&, const telemetry::UsageContext*,
                         const uos::responses_handler::ResponsesTailOptions&) -> rt::Task<rt::Response> {
    ++paidDispatches;
    co_return servingResponse();
  };
  telemetry::UsageContext context;
  context.keyId = policy.key_id;
  context.responseTelemetry = telemetry::createResponseTelemetryState();
  const auto response = co_await postWaterfall(options, &context);
  const auto output = co_await response.text();
  EXPECT_EQ(response.status(), 200);
  EXPECT_EQ(requests, (std::vector<std::string>{"deepseek", "lithos", "openrouter"}));
  EXPECT_EQ(response.headers().get("x-uos-attempted-providers"), "deepseek,lithos,openrouter");
  EXPECT_EQ(response.headers().get("x-uos-upstream"), "openrouter");
  EXPECT_EQ(context.responseTelemetry->fallbackReason, "deepseek_waterfall:deepseek:401");
  EXPECT(context.responseTelemetry->completed);
  EXPECT_EQ(context.responseTelemetry->streamTerminalType, "response.completed");
  EXPECT(!context.responseTelemetry->failureKind);
  EXPECT(!context.responseTelemetry->upstreamStatus);
  EXPECT(output.find("FALLBACK_ANSWER") != std::string::npos);
  EXPECT(output.find("PRIVATE_") == std::string::npos);
  EXPECT(output.find("response.failed") == std::string::npos);
  EXPECT_EQ(paidDispatches, std::size_t{0});

  // The key still allows this exact alias and a paid hop, but stale route
  // discovery is not evidence that permits crossing that boundary.
  uos::provider::lithos_rate_limits::clearLithosFailoverWindows();
  models::resetOpenRouterModelsCacheForTest();
  models::setOpenRouterModelsFetchForTest(rt::Fetch([catalogResponse](rt::RequestInfo, rt::RequestInit) {
    return catalogResponse("fixture/unrelated");
  }));
  requests.clear();
  context.responseTelemetry = telemetry::createResponseTelemetryState();
  const auto unavailable = co_await postWaterfall(options, &context);
  const auto unavailableOutput = co_await unavailable.text();
  EXPECT_EQ(unavailable.status(), 503);
  EXPECT_EQ(unavailable.headers().get("x-uos-attempted-providers"), "deepseek,lithos,openrouter");
  EXPECT_EQ(requests, (std::vector<std::string>{"deepseek", "lithos"}));
  EXPECT_EQ(paidDispatches, std::size_t{0});
  EXPECT(unavailableOutput.find("deepseek_waterfall_unavailable") != std::string::npos);
  co_await h::settleHarness();
}

ASYNC_TEST("deepseek waterfall: exhausted authorized routes never dispatch an unapproved configured provider") {
  h::Fixture fixture;
  ProviderEnvironment environment(true, true, true);
  OpenRouterCatalogReset catalog;
  LithosWindowReset windows;
  access::setAllowMeteredForTest(false);
  const auto restorePolicy = rt::scopeExit([] { access::setAllowMeteredForTest(std::nullopt); });
  const auto aliases = uos::deepseek::flash_aliases::currentDeepSeekFlashAliases();
  const access::Policy policy{.key_id = "waterfall-limited-key", .allowlist = {{"lithos", aliases.models.lithos},
    {"deepseek", aliases.models.deepseek}, {"openrouter", "some-other-model"}}, .monthly_limit_microcredits = std::nullopt, .updated_at_ms = rt::dateNow()};
  co_await access::setPolicy(policy, h::kvStub);
  telemetry::UsageContext context;
  context.keyId = policy.key_id;
  const auto eligible = co_await wf::eligibleDeepSeekWaterfallHops(&context);
  ASSERT_EQ(eligible.size(), std::size_t{2});
  EXPECT_EQ(eligible[0].provider, "deepseek");
  EXPECT_EQ(eligible[0].model, aliases.models.deepseek);
  EXPECT_EQ(eligible[1].provider, "lithos");
  EXPECT_EQ(eligible[1].model, aliases.models.lithos);

  std::vector<std::string> requests;
  auto options = scriptedOptions([&](const wf::DeepSeekWaterfallDispatchInput& input) -> rt::Task<rt::Response> {
    requests.push_back(input.provider);
    if (input.provider == "lithos") co_return providerRefusal(402, "insufficient_quota");
    if (input.provider == "deepseek") co_return providerRefusal(401, "invalid_api_key", "PRIVATE_DEEPSEEK_FAILURE");
    co_return servingResponse();
  });
  const auto response = co_await postWaterfall(options, &context);
  EXPECT_EQ(response.status(), 503);
  EXPECT_EQ(response.headers().get("x-uos-attempted-providers"), "deepseek,lithos");
  EXPECT_EQ(requests, (std::vector<std::string>{"deepseek", "lithos"}));
  const auto output = co_await response.text();
  EXPECT(output.find("deepseek_waterfall_unavailable") != std::string::npos);
  EXPECT(output.find("PRIVATE_") == std::string::npos);

  context.keyId = "waterfall-denied-key";
  const auto denied = co_await postWaterfall(options, &context);
  const auto denial = co_await denied.text();
  EXPECT_EQ(denied.status(), 403);
  EXPECT(denial.find("metered_route_not_allowed") != std::string::npos);
  EXPECT_EQ(requests.size(), std::size_t{2});
  co_await h::settleHarness();
}

ASYNC_TEST("deepseek waterfall: HTTP 200 SSE quota failures discard provisional events") {
  h::Fixture fixture;
  MeteredTestAccess metered;
  auto options = scriptedOptions([](const wf::DeepSeekWaterfallDispatchInput& input) -> rt::Task<rt::Response> {
    if (input.provider == "lithos") co_return responsesFixture("resp_discarded", {
      {{"type", "response.reasoning_summary_text.delta"}, {"delta", "PROVISIONAL_REASONING"}},
      streamRefusal("insufficient_quota"),
    });
    if (input.provider == "deepseek") co_return responsesFixture("resp_discarded_2", {
      {{"type", "error"}, {"error", json::object{{"code", 401}, {"message", "PRIVATE_DEEPSEEK_FAILURE"}}}},
    });
    co_return servingResponse();
  });
  const auto response = co_await postWaterfall(options);
  const auto output = co_await response.text();
  EXPECT_EQ(response.status(), 200);
  EXPECT_EQ(response.headers().get("x-uos-attempted-providers"), "deepseek,lithos,openrouter");
  EXPECT(output.find("FALLBACK_ANSWER") != std::string::npos);
  EXPECT(output.find("PROVISIONAL_REASONING") == std::string::npos);
  EXPECT(output.find("PRIVATE_DEEPSEEK_FAILURE") == std::string::npos);
  EXPECT(output.find("resp_discarded") == std::string::npos);
  co_await h::settleHarness();
}

ASYNC_TEST("deepseek waterfall: one pre-output official stream failure retries DeepSeek once") {
  h::Fixture fixture;
  MeteredTestAccess metered;
  LithosWindowReset windows;
  std::vector<std::string> calls;
  auto options = scriptedOptions([&](const wf::DeepSeekWaterfallDispatchInput& input) -> rt::Task<rt::Response> {
    calls.push_back(input.provider);
    if (calls.size() == 1) co_return responsesFixture("resp_stream_retry", {streamRefusal("deepseek_upstream_stream_error")});
    co_return servingResponse();
  });
  options.enabled = [](const auto& provider) { return provider == "deepseek"; };
  telemetry::UsageContext context;
  context.responseTelemetry = telemetry::createResponseTelemetryState();
  const auto response = co_await postWaterfall(options, &context);
  const auto output = co_await response.text();
  EXPECT_EQ(response.status(), 200);
  EXPECT_EQ(calls, (std::vector<std::string>{"deepseek", "deepseek"}));
  EXPECT_EQ(response.headers().get("x-uos-attempted-providers"), "deepseek");
  EXPECT(output.find("FALLBACK_ANSWER") != std::string::npos);
  EXPECT_EQ(context.responseTelemetry->inStreamRetries, 1u);
  EXPECT(!context.responseTelemetry->fallbackReason);
  EXPECT(!context.responseTelemetry->failureKind);
  co_await h::settleHarness();
}

ASYNC_TEST("deepseek waterfall: official stream retry is bounded once before the next provider") {
  h::Fixture fixture;
  MeteredTestAccess metered;
  LithosWindowReset windows;
  std::vector<std::string> calls;
  auto options = scriptedOptions([&](const wf::DeepSeekWaterfallDispatchInput& input) -> rt::Task<rt::Response> {
    calls.push_back(input.provider);
    if (input.provider == "deepseek") co_return responsesFixture("resp_retry_failed", {streamRefusal("deepseek_upstream_stream_error")});
    co_return servingResponse();
  });
  options.enabled = [](const auto& provider) { return provider == "deepseek" || provider == "lithos"; };
  telemetry::UsageContext context;
  context.responseTelemetry = telemetry::createResponseTelemetryState();
  const auto response = co_await postWaterfall(options, &context);
  const auto output = co_await response.text();
  EXPECT_EQ(response.status(), 200);
  EXPECT_EQ(calls, (std::vector<std::string>{"deepseek", "deepseek", "lithos"}));
  EXPECT_EQ(response.headers().get("x-uos-attempted-providers"), "deepseek,lithos");
  EXPECT_EQ(context.responseTelemetry->inStreamRetries, 1u);
  EXPECT_EQ(context.responseTelemetry->fallbackReason, std::optional<std::string>("deepseek_waterfall:deepseek:stream_failure"));
  EXPECT(output.find("FALLBACK_ANSWER") != std::string::npos);
  co_await h::settleHarness();
}

ASYNC_TEST("deepseek waterfall: HTTP 5xx is not retried and cancellation stops a retryable failure") {
  h::Fixture fixture;
  MeteredTestAccess metered;
  LithosWindowReset windows;
  std::vector<std::string> calls;
  auto options = scriptedOptions([&](const wf::DeepSeekWaterfallDispatchInput& input) -> rt::Task<rt::Response> {
    calls.push_back(input.provider);
    co_return providerRefusal(503, "provider_overloaded");
  });
  options.enabled = [](const auto& provider) { return provider == "deepseek"; };
  telemetry::UsageContext context;
  context.responseTelemetry = telemetry::createResponseTelemetryState();
  const auto failed = co_await postWaterfall(options, &context);
  const auto failedBody = co_await failed.text();
  EXPECT_EQ(failed.status(), 503);
  EXPECT_EQ(calls, (std::vector<std::string>{"deepseek"}));
  EXPECT_EQ(context.responseTelemetry->inStreamRetries, 0u);
  EXPECT(failedBody.find("deepseek_waterfall_unavailable") != std::string::npos);

  calls.clear();
  const rt::AbortController abort;
  context.responseTelemetry = telemetry::createResponseTelemetryState();
  auto cancelledOptions = scriptedOptions([&](const wf::DeepSeekWaterfallDispatchInput& input) -> rt::Task<rt::Response> {
    calls.push_back(input.provider);
    abort.abort();
    co_return responsesFixture("resp_cancelled", {streamRefusal("deepseek_upstream_stream_error")});
  });
  cancelledOptions.enabled = [](const auto& provider) { return provider == "deepseek"; };
  const auto body = waterfallRequestBody();
  const auto cancelled = co_await wf::handleDeepSeekWaterfallResponses(waterfallRequest(body, abort.signal()), body, body, &context, cancelledOptions);
  EXPECT_EQ(cancelled.status(), 499);
  EXPECT_EQ(calls, (std::vector<std::string>{"deepseek"}));
  EXPECT_EQ(context.responseTelemetry->inStreamRetries, 0u);

  calls.clear();
  context.responseTelemetry = telemetry::createResponseTelemetryState();
  auto deadlineOptions = scriptedOptions([&](const wf::DeepSeekWaterfallDispatchInput& input) -> rt::Task<rt::Response> {
    calls.push_back(input.provider);
    if (input.usageContext && input.usageContext->responseTelemetry)
      input.usageContext->responseTelemetry->streamTerminalType = "deadline";
    co_return responsesFixture("resp_deadline", {streamRefusal("deepseek_upstream_stream_error")});
  });
  deadlineOptions.enabled = [](const auto& provider) { return provider == "deepseek"; };
  const auto deadline = co_await postWaterfall(deadlineOptions, &context);
  EXPECT_EQ(deadline.status(), 503);
  EXPECT_EQ(calls, (std::vector<std::string>{"deepseek"}));
  EXPECT_EQ(context.responseTelemetry->inStreamRetries, 0u);

  calls.clear();
  auto nullContextDeadline = scriptedOptions([&](const wf::DeepSeekWaterfallDispatchInput& input) -> rt::Task<rt::Response> {
    calls.push_back(input.provider);
    ASSERT(input.usageContext && input.usageContext->responseTelemetry);
    input.usageContext->responseTelemetry->streamTerminalType = "deadline";
    co_return responsesFixture("resp_deadline", {streamRefusal("deepseek_upstream_stream_error")});
  });
  nullContextDeadline.enabled = [](const auto& provider) { return provider == "deepseek"; };
  const auto noContext = co_await postWaterfall(nullContextDeadline, nullptr);
  EXPECT_EQ(noContext.status(), 503);
  EXPECT_EQ(calls, (std::vector<std::string>{"deepseek"}));
  co_await h::settleHarness();
}

ASYNC_TEST("deepseek waterfall: a Lithos 402 insufficient_quota park skips Lithos on later turns") {
  h::Fixture fixture;
  MeteredTestAccess metered;
  LithosWindowReset windows;
  std::vector<std::string> calls;
  std::size_t lithosCalls = 0;
  auto options = scriptedOptions([&](const wf::DeepSeekWaterfallDispatchInput& input) -> rt::Task<rt::Response> {
    calls.push_back(input.provider);
    if (input.provider == "lithos") { ++lithosCalls; co_return providerRefusal(402, "insufficient_quota"); }
    co_return providerRefusal(503, "provider_overloaded");
  });
  options.enabled = [](const auto& provider) { return provider == "deepseek" || provider == "lithos"; };
  const auto first = co_await postWaterfall(options);
  const auto firstBody = co_await first.text();
  EXPECT_EQ(first.status(), 503);
  EXPECT_EQ(calls, (std::vector<std::string>{"deepseek", "lithos"}));
  EXPECT_EQ(lithosCalls, 1u);
  calls.clear();
  const auto second = co_await postWaterfall(options);
  const auto secondBody = co_await second.text();
  EXPECT_EQ(second.status(), 503);
  EXPECT_EQ(calls, (std::vector<std::string>{"deepseek"}));
  EXPECT_EQ(lithosCalls, 1u);
  EXPECT_EQ(second.headers().get("x-uos-attempted-providers"), "deepseek");
  EXPECT(firstBody.find("deepseek_waterfall_unavailable") != std::string::npos);
  EXPECT(secondBody.find("deepseek_waterfall_unavailable") != std::string::npos);
  co_await h::settleHarness();
}

ASYNC_TEST("deepseek waterfall: client errors with quota-like text stop before another request") {
  h::Fixture fixture;
  MeteredTestAccess metered;
  auto options = scriptedOptions([](const wf::DeepSeekWaterfallDispatchInput& input) -> rt::Task<rt::Response> {
    if (input.provider != "deepseek") co_return servingResponse();
    co_return responsesFixture("resp_rejected", {
      {{"type", "response.reasoning_summary_text.delta"}, {"delta", "PROVISIONAL_REASONING"}},
      streamRefusal("invalid_request_error", "Invalid input mentioned insufficient quota"),
    });
  });
  const auto streamed = co_await postWaterfall(options);
  EXPECT_EQ(streamed.headers().get("x-uos-attempted-providers"), "deepseek");
  const auto output = co_await streamed.text();
  EXPECT(output.find("invalid_request_error") != std::string::npos);
  EXPECT(output.find("PROVISIONAL_REASONING") == std::string::npos);
  EXPECT(output.find("FALLBACK_ANSWER") == std::string::npos);

  options.dispatch = [](const wf::DeepSeekWaterfallDispatchInput& input) -> rt::Task<rt::Response> {
    if (input.provider != "deepseek") co_return servingResponse();
    co_return providerRefusal(403, "forbidden", "Invalid input mentioned insufficient quota");
  };
  const auto forbidden = co_await postWaterfall(options);
  EXPECT_EQ(forbidden.status(), 403);
  EXPECT_EQ(forbidden.headers().get("x-uos-attempted-providers"), "deepseek");
  co_await h::settleHarness();
}

ASYNC_TEST("deepseek waterfall: paid transitions require authoritative availability evidence") {
  h::Fixture fixture;
  MeteredTestAccess metered;
  struct Scenario { int directStatus; std::string paidCode; int paidStatus; std::string attempts; int status; };
  const std::vector<Scenario> scenarios{
    {502, "insufficient_credit", 402, "deepseek,lithos,openrouter", 503},
    {402, "invalid_api_key", 401, "deepseek,lithos,openrouter,surplus", 503},
    {402, "upstream_error", 429, "deepseek,lithos,openrouter,surplus", 503},
    {402, "insufficient_credit", 402, "deepseek,lithos,openrouter,surplus,openlux", 200},
  };
  for (const auto& scenario : scenarios) {
    LithosWindowReset windows;
    const auto options = scriptedOptions([&](const wf::DeepSeekWaterfallDispatchInput& input) -> rt::Task<rt::Response> {
      if (input.provider == "surplus") co_return providerRefusal(scenario.paidStatus, scenario.paidCode);
      if (input.provider == "openlux") co_return servingResponse();
      if (input.provider == "lithos") co_return providerRefusal(scenario.directStatus, scenario.directStatus == 402 ? "insufficient_quota" : "upstream_error");
      co_return providerRefusal(401, "invalid_api_key");
    });
    const auto response = co_await postWaterfall(options);
    EXPECT_EQ(response.status(), scenario.status);
    EXPECT_EQ(response.headers().get("x-uos-attempted-providers"), scenario.attempts);
    const auto output = co_await response.text();
    EXPECT_EQ(output.find("FALLBACK_ANSWER") != std::string::npos, scenario.status == 200);
  }
  co_await h::settleHarness();
}

ASYNC_TEST("deepseek waterfall: transient HTTP and SSE evidence cannot authorize paid continuation") {
  h::Fixture fixture;
  MeteredTestAccess metered;
  enum class RefusalWire { http, stream, outerStreamStatus, streamTimeout, streamOverload };
  struct Scenario {
    std::string provider;
    RefusalWire wire;
    int status;
    std::string code;
  };
  const std::vector<Scenario> scenarios{
    {"deepseek", RefusalWire::http, 503, "provider_overloaded"},
    {"deepseek", RefusalWire::http, 408, "invalid_api_key"},
    {"deepseek", RefusalWire::stream, 504, "insufficient_quota"},
    {"deepseek", RefusalWire::outerStreamStatus, 503, "invalid_api_key"},
    {"deepseek", RefusalWire::streamTimeout, 0, "invalid_api_key"},
    {"surplus", RefusalWire::http, 503, "capacity_unavailable"},
    {"surplus", RefusalWire::http, 408, "insufficient_credit"},
    {"surplus", RefusalWire::stream, 502, "insufficient_credit"},
    {"surplus", RefusalWire::outerStreamStatus, 408, "insufficient_credit"},
    {"surplus", RefusalWire::streamTimeout, 0, "insufficient_credit"},
    {"surplus", RefusalWire::streamOverload, 0, "insufficient_credit"},
  };
  for (const auto& scenario : scenarios) {
    LithosWindowReset windows;
    const auto options = scriptedOptions([&](const wf::DeepSeekWaterfallDispatchInput& input) -> rt::Task<rt::Response> {
      if (input.provider == scenario.provider) {
        if (scenario.wire == RefusalWire::http) co_return providerRefusal(scenario.status, scenario.code);
        json::object error{{"code", scenario.code}};
        json::object terminal{{"type", "error"}};
        if (scenario.wire == RefusalWire::stream) error["status_code"] = scenario.status;
        if (scenario.wire == RefusalWire::outerStreamStatus) {
          error["status"] = 402;
          terminal["status_code"] = std::to_string(scenario.status);
        }
        if (scenario.wire == RefusalWire::streamTimeout) error["type"] = "upstream_timeout";
        if (scenario.wire == RefusalWire::streamOverload) error["type"] = "provider_overloaded";
        terminal["error"] = std::move(error);
        co_return responsesFixture("resp_transient", {terminal});
      }
      if (input.provider == "surplus" || input.provider == "openlux") co_return servingResponse();
      co_return providerRefusal(402, "insufficient_quota");
    });
    const auto response = co_await postWaterfall(options);
    EXPECT_EQ(response.status(), 503);
    const std::string expected = scenario.provider == "surplus" ? "deepseek,lithos,openrouter,surplus" : "deepseek,lithos,openrouter";
    EXPECT_EQ(response.headers().get("x-uos-attempted-providers"), expected);
    const auto output = co_await response.text();
    EXPECT(output.find("deepseek_waterfall_unavailable") != std::string::npos);
    EXPECT(output.find("FALLBACK_ANSWER") == std::string::npos);
  }
  co_await h::settleHarness();
}

ASYNC_TEST("deepseek waterfall: both request and downstream lease aborts stop provider attempts") {
  h::Fixture fixture;
  MeteredTestAccess metered;
  struct Scenario { bool lease; bool beforeDispatch; };
  for (const auto& scenario : {Scenario{false, false}, Scenario{false, true}, Scenario{true, false}, Scenario{true, true}}) {
    const rt::AbortController requestAbort;
    const rt::AbortController leaseAbort;
    telemetry::UsageContext context;
    context.downstreamSignal = leaseAbort.signal();
    context.responseTelemetry = telemetry::createResponseTelemetryState();
    const auto abort = [&] {
      if (scenario.lease) leaseAbort.abort(rt::timeoutErrorReason());
      else requestAbort.abort();
    };
    std::vector<std::string> requests;
    const auto options = scriptedOptions([&](const wf::DeepSeekWaterfallDispatchInput& input) -> rt::Task<rt::Response> {
      requests.push_back(input.provider);
      ASSERT(input.usageContext && input.usageContext->downstreamSignal);
      EXPECT(!input.usageContext->downstreamSignal->aborted());
      abort();
      EXPECT(input.usageContext->downstreamSignal->aborted());
      co_return providerRefusal(503, "provider_overloaded");
    });
    const auto body = waterfallRequestBody();
    if (scenario.beforeDispatch) abort();
    const auto response = co_await wf::handleDeepSeekWaterfallResponses(
      waterfallRequest(body, requestAbort.signal()), body, body, &context, options);
    EXPECT_EQ(response.status(), scenario.lease ? 504 : 499);
    EXPECT_EQ(context.responseTelemetry->streamTerminalType, scenario.lease ? "deadline" : "cancelled");
    const auto expected = scenario.beforeDispatch ? std::vector<std::string>{} : std::vector<std::string>{"deepseek"};
    EXPECT_EQ(requests, expected);
    if (!scenario.beforeDispatch) EXPECT_EQ(response.headers().get("x-uos-attempted-providers"), "deepseek");
  }
  co_await h::settleHarness();
}

ASYNC_TEST("deepseek waterfall: an error after semantic output cannot retry or dispatch another provider") {
  h::Fixture fixture;
  MeteredTestAccess metered;
  for (const std::string code : {"insufficient_quota", "deepseek_upstream_stream_error"}) {
    std::vector<std::string> calls;
    auto options = scriptedOptions([&calls, code](const wf::DeepSeekWaterfallDispatchInput& input) -> rt::Task<rt::Response> {
      calls.push_back(input.provider);
      if (input.provider != "deepseek") co_return servingResponse();
      co_return responsesFixture("resp_committed", {
        {{"type", "response.output_text.delta"}, {"delta", "COMMITTED_ANSWER"}},
        streamRefusal(code),
      });
    });
    telemetry::UsageContext context;
    context.responseTelemetry = telemetry::createResponseTelemetryState();
    const auto response = co_await postWaterfall(options, &context);
    const auto output = co_await response.text();
    EXPECT_EQ(response.status(), 200);
    EXPECT_EQ(calls, (std::vector<std::string>{"deepseek"}));
    EXPECT_EQ(response.headers().get("x-uos-attempted-providers"), "deepseek");
    EXPECT_EQ(context.responseTelemetry->inStreamRetries, 0u);
    EXPECT(output.find("COMMITTED_ANSWER") != std::string::npos);
    EXPECT(output.find("response.failed") != std::string::npos);
    EXPECT(output.find("FALLBACK_ANSWER") == std::string::npos);
  }
  co_await h::settleHarness();
}

ASYNC_TEST("deepseek waterfall: Lithos rate limits cannot reuse credentials on an unapproved sibling model") {
  h::Fixture fixture;
  ProviderEnvironment environment(false, true);
  LithosWindowReset windows;
  const auto aliases = uos::deepseek::flash_aliases::currentDeepSeekFlashAliases();
  const auto& lithos = aliases.models.lithos;
  // The waterfall's base tier has no siblings. Exercise the same production
  // single-attempt mode independently on a tier with a real active ladder.
  const std::string ultra = "deepseek-ai/DeepSeek-V4.1-Flash-ultra";
  namespace limits = uos::provider::lithos_rate_limits;
  const auto ladder = limits::lithosFailoverLadderFor(ultra);
  ASSERT(!ladder.empty());
  const auto now = rt::dateNow();
  limits::lithosOpenFailoverWindow(ultra, now, 60'000, ladder.front());
  ASSERT_EQ(limits::lithosFailoverTargetAt(ultra, now), ladder.front());
  std::vector<std::string> lithosModels;
  const rt::GlobalFetchOverride fetch(rt::Fetch([&](rt::RequestInfo input, rt::RequestInit init) -> rt::Response {
    const auto url = urlOf(input);
    if (url == uos::provider::lithos::LITHOS_CHAT_COMPLETIONS_URL) {
      const auto* body = init.body ? std::get_if<std::string>(&*init.body) : nullptr;
      EXPECT(body != nullptr);
      if (body) lithosModels.emplace_back(rt::getString(rt::jsonParse(*body), "model").value_or(""));
      auto refusal = providerRefusal(429, "rate_limit_exceeded");
      refusal.headers().set("Retry-After", "60");
      return refusal;
    }
    return rt::Response::json(json::object{{"data", json::array{}}});
  }));
  auto body = waterfallRequestBody();
  body["model"] = ultra;
  const uos::provider::lithos_handlers::HandleLithosResponsesOptions lithosOptions{.singleAttempt = true};
  const auto ultraRefusal = co_await uos::provider::lithos_handlers::handleLithosResponses(
    waterfallRequest(body), body, ultra, nullptr, lithosOptions);
  EXPECT_EQ(ultraRefusal.status(), 429);
  EXPECT_EQ(lithosModels, std::vector<std::string>{ultra});
  lithosModels.clear();

  access::setAllowMeteredForTest(false);
  const auto restorePolicy = rt::scopeExit([] { access::setAllowMeteredForTest(std::nullopt); });
  const access::Policy policy{.key_id = "waterfall-lithos-exact-model", .allowlist = {{"lithos", lithos}}, .monthly_limit_microcredits = std::nullopt, .updated_at_ms = rt::dateNow()};
  co_await access::setPolicy(policy, h::kvStub);
  telemetry::UsageContext context;
  context.keyId = policy.key_id;
  wf::DeepSeekWaterfallOptions options;
  options.selection = nullptr;
  const auto response = co_await postWaterfall(options, &context);
  EXPECT_EQ(response.status(), 503);
  EXPECT_EQ(response.headers().get("x-uos-attempted-providers"), "lithos");
  EXPECT_EQ(lithosModels, std::vector<std::string>{lithos});
  const auto output = co_await response.text();
  EXPECT(output.find("deepseek_waterfall_unavailable") != std::string::npos);
  co_await h::settleHarness();
}
