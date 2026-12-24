// Links the sources of tests/lithos_wiring_test.cpp.
#include "tests/helpers/openai_compat_harness.hpp"
#include "uos/deepseek/handlers.hpp"
#include "uos/deepseek/index.hpp"
#include "uos/deepseek/waterfall.hpp"
#include "uos/deepseek/waterfall_handler.hpp"
#include "uos/provider/lithos.hpp"
#include "uos/provider/lithos_handlers.hpp"
#include "uos/provider/lithos_rate_limits.hpp"
#include "uos/provider/metered_access.hpp"
#include "uos/responses_replay.hpp"
#include "uos/responses_stream.hpp"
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
    explicit ProviderEnvironment(bool useDeepseek, bool useLithos)
        : environment({
            {"DEEPSEEK_API_KEY", useDeepseek ? std::optional<std::string>("deepseek-waterfall-replay-key") : std::nullopt},
            {"LITHOSAI_API_KEY", useLithos ? std::optional<std::string>("lithos-waterfall-replay-key") : std::nullopt},
            {"OPENROUTER_API_KEY", std::nullopt},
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

  rt::Request waterfallRequest(const json::object& body) {
    return rt::Request("https://ai.ubq.fi/v1/responses",
                       {.method = "POST", .headers = rt::Headers{{"content-type", "application/json"}}, .body = rt::jsonStringify(body)});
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
