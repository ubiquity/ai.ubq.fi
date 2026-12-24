// Links: tests/deepseek_stream_differential_test.cpp src/deepseek/stream.cpp src/deepseek/index.cpp
//        src/inference_deadline.cpp src/config.cpp src/utils.cpp src/release.cpp
// Credential-free Bun 1.4.0 raw-SSE traces, independent of provider/stream-relay and the shared
// Responses translator suite. No sockets, credentials or provider dispatch are used.
#include "uos/config.hpp"
#include "uos/deepseek/index.hpp"
#include "uos/deepseek/stream.hpp"
#include "uos/rt/base64.hpp"
#include "uos/rt/env.hpp"
#include "uos/rt/gzip.hpp"
#include "uos/rt/json.hpp"
#include "uos/rt/limits.hpp"
#include "uos/rt/stream.hpp"
#include "uos/rt/test_async.hpp"
#include "uos/rt/text_codec.hpp"
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <type_traits>
#include <variant>
#include <vector>

namespace rt = uos::rt;
namespace json = uos::json;
namespace stream = uos::deepseek::stream;
namespace {
#include "tests/deepseek_stream_differential_vectors.inc"
  const json::value& vectors() {
    static const json::value value = [] {
      const auto compressed = rt::fromBase64(STREAM_VECTORS_GZIP_BASE64); const auto bytes = rt::gzip::gunzipSync(compressed);
      return rt::jsonParse(rt::decodeUtf8(bytes));
    }(); return value;
  }
  struct CredentialScope {
    rt::env::ScopedEnvironment environment{{{"HOME", "/nonexistent/w05c8-isolated"}}};
    std::string saved = uos::config::config.codexAuthJsonB64;
    CredentialScope() { uos::config::config.codexAuthJsonB64.clear(); }
    ~CredentialScope() { uos::config::config.codexAuthJsonB64 = saved; }
  };
  json::value frameJson(const stream::DeepSeekStreamFrame& frame) {
    return std::visit([](const auto& value) -> json::value {
      using T = std::decay_t<decltype(value)>;
      if constexpr (std::is_same_v<T, stream::DeepSeekStreamFrameComment>) return json::object{{"kind", "comment"}, {"text", value.text}};
      else if constexpr (std::is_same_v<T, stream::DeepSeekStreamFrameChunk>) return json::object{{"kind", "chunk"}, {"value", value.value}};
      else return json::object{{"kind", "done"}};
    }, frame);
  }
  json::value describe(const rt::Reason& reason) {
    json::object value{{"name", rt::errorName(reason).value_or("Error")}, {"message", rt::errorMessage(reason).value_or(rt::reasonToString(reason))}};
    try { std::rethrow_exception(reason); } catch (const stream::DeepSeekStreamError& error) { value["kind"] = error.kind; } catch (...) {}
    const auto cause = rt::errorCause(reason);
    if (cause) {
      if (rt::isError(*cause)) value["cause"] = json::object{{"name", rt::errorName(*cause).value_or("Error")}, {"message", rt::errorMessage(*cause).value_or("")}};
      else if (const auto thrown = rt::thrownValue(*cause)) value["cause"] = *thrown;
    }
    return value;
  }
  struct Fixture {
    std::string mode;
    std::vector<rt::ByteChunk> chunks;
    std::size_t index = 0;
    int cancels = 0;
    bool hangs = false;
  };
  std::size_t currentTrace = 0;
  rt::Task<void> runTrace() {
    CredentialScope isolation;
    const auto& row = vectors().as_array()[currentTrace]; const std::string mode(*rt::getString(row, "mode")); const std::string name(*rt::getString(row, "name"));
    auto fixture = std::make_shared<Fixture>(); fixture->mode = mode;
    for (const auto& bytes : row.at("chunks").as_array()) fixture->chunks.push_back(rt::fromBase64(std::string_view(bytes.as_string())));
    if (mode == "oversize") fixture->chunks.push_back(rt::encodeUtf8(std::string(static_cast<std::size_t>(uos::deepseek::index::MAX_DEEPSEEK_SSE_FRAME_BYTES) + 1, 'x')));
    fixture->hangs = mode == "first_timeout" || mode == "inactivity_timeout" || mode == "abort_primitive" || mode == "abort_error" || mode == "abort_timeout";
    const rt::AbortController cancellation;
    if (mode == "abort_primitive") cancellation.abort(rt::thrown(json::value(7)));
    if (mode == "abort_error") cancellation.abort(rt::makeReason(rt::DOMException("fixture abort", "AbortError")));
    if (mode == "abort_timeout") cancellation.abort(rt::makeReason(rt::DOMException("fixture timeout", "TimeoutError")));
    rt::UnderlyingSource<rt::ByteChunk> source;
    source.pull = [fixture](rt::ReadableStreamDefaultController<rt::ByteChunk> controller) {
      if (fixture->mode == "read_error") { controller.error(rt::makeReason(rt::JsError("fixture read failed"))); return; }
      if (fixture->index < fixture->chunks.size()) { controller.enqueue(fixture->chunks[fixture->index++]); return; }
      if (!fixture->hangs) controller.close();
    };
    source.cancel = [fixture](rt::Reason) { ++fixture->cancels; };
    const rt::ByteStream body(source, {.highWaterMark = 0});
    const rt::Response response = mode == "no_body" ? rt::Response(nullptr) : rt::Response(rt::BodyInit(body));
    const stream::DeepSeekStreamOptions options{.signal = cancellation.signal(), .firstEventTimeoutMs = 20, .inactivityTimeoutMs = 5};
    const std::string requestedModel("deepseek-flash"); auto iterator = stream::iterateDeepSeekChatCompletionStream(response, requestedModel, options);
    json::array frames; json::value error;
    try {
      for (;;) {
        const auto step = co_await iterator.next(); if (step.done) break;
        frames.push_back(frameJson(*step.value));
        if (mode == "return_early") { co_await iterator.return_(); break; }
      }
    } catch (...) { error = describe(std::current_exception()); }
    const json::value actual = json::object{{"frames", frames}, {"error", error}, {"cancels", fixture->cancels}, {"locked", body.locked()}};
    json::value expected = row.at("expected");
    // Keep the recorded trace intact and project the C++ parser's diagnostic.
    if (name == "malformed JSON retains cause" || name == "data without colon is empty malformed JSON") {
      expected.as_object().at("error").as_object().at("cause").as_object().at("message") = "Invalid JSON";
    }
    if (!rt::deepEqual(actual, expected)) rt::test::report(__FILE__, __LINE__, name + "\nactual: " + rt::jsonStringify(actual) + "\nexpected: " + rt::jsonStringify(expected), false);
  }
  const bool registeredTraces = [] {
    const auto& traces = vectors().as_array();
    for (std::size_t index = 0; index < traces.size(); ++index) {
      const std::string name = "DeepSeek raw SSE Bun differential: " + std::string(*rt::getString(traces[index], "name"));
      rt::test::registry().push_back({name, [index] { currentTrace = index; rt::test::runAsync(runTrace); }});
    }
    return true;
  }();
}

ASYNC_TEST("mixed SSE line endings survive every byte split without splitting a single CRLF") {
  CredentialScope isolation;
  const std::string data = "data: {\"id\":\"fixture\",\"created\":0,\"choices\":[\r\n"
                           "data: {\"index\":0,\"delta\":{\"content\":\"hi 😀\"},\"finish_reason\":null}]}";
  const json::value choices = rt::jsonParse(R"([{"index":0,"delta":{"content":"hi 😀"},"finish_reason":null}])");
  for (const std::string ending : {"\n\n", "\r\r", "\r\n\r\n", "\r\n\n", "\n\r\n", "\r\n\r", "\n\r", "\r\r\n"}) {
    const std::string wire = ": keep-alive\r\n: second" + ending + data + ending + "data: [DONE]" + ending;
    // Zero selects one byte per read; all other cases split into two reads.
    for (std::size_t split = 0; split <= wire.size(); ++split) {
      auto fixture = std::make_shared<Fixture>();
      if (split == 0) {
        for (const char byte : wire)
          fixture->chunks.push_back(rt::ByteChunk{static_cast<std::uint8_t>(byte)});
      } else {
        fixture->chunks.push_back(rt::ByteChunk(wire.begin(), wire.begin() + static_cast<std::ptrdiff_t>(split)));
        if (split < wire.size())
          fixture->chunks.push_back(rt::ByteChunk(wire.begin() + static_cast<std::ptrdiff_t>(split), wire.end()));
      }
      rt::UnderlyingSource<rt::ByteChunk> source;
      source.pull = [fixture](rt::ReadableStreamDefaultController<rt::ByteChunk> controller) {
        if (fixture->index < fixture->chunks.size())
          controller.enqueue(fixture->chunks[fixture->index++]);
        else
          controller.close();
      };
      const rt::ByteStream body(source, {.highWaterMark = 0});
      auto iterator = stream::iterateDeepSeekChatCompletionStream(rt::Response(rt::BodyInit(body)), "deepseek-flash");
      std::vector<stream::DeepSeekStreamFrame> frames;
      for (;;) {
        const auto next = co_await iterator.next();
        if (next.done)
          break;
        frames.push_back(*next.value);
      }
      ASSERT_EQ(frames.size(), std::size_t{3});
      EXPECT_EQ(std::get<stream::DeepSeekStreamFrameComment>(frames[0]).text, std::string(": keep-alive\n: second"));
      EXPECT(rt::deepEqual(*rt::get(std::get<stream::DeepSeekStreamFrameChunk>(frames[1]).value, "choices"), choices));
      EXPECT(std::holds_alternative<stream::DeepSeekStreamFrameDone>(frames[2]));
      EXPECT(!body.locked());
    }
  }
}


ASYNC_TEST("large mixed-ending DeepSeek SSE frames below the 4 MiB bound are accepted and hostile frames still fail") {
  CredentialScope isolation;
  const std::size_t singleLineBytes = 1100 * 1024;
  const std::string singleContent(singleLineBytes, 'a');
  const json::object singleValue{{"id", "fixture"}, {"created", 0},
                                 {"choices", json::array{json::object{{"index", 0},
                                                                      {"delta", json::object{{"content", singleContent}}},
                                                                      {"finish_reason", nullptr}}}}};
  const std::string singleLine = "data: " + rt::jsonStringify(json::value(singleValue));
  ASSERT(singleLine.size() > rt::limits::kRegexSubjectBytes);
  ASSERT(singleLine.size() < static_cast<std::size_t>(uos::deepseek::index::MAX_DEEPSEEK_SSE_FRAME_BYTES));

  // A second large frame keeps each data line below 1 MiB while the total frame
  // stays above 1 MiB. The newlines are JSON whitespace between tokens.
  const json::object multiValue{{"id", "fixture"}, {"created", 0},
                                {"choices", json::array{json::object{{"index", 0},
                                                                     {"delta", json::object{{"content", "hi"}}},
                                                                     {"finish_reason", nullptr}}}}};
  const std::string multiPayload = rt::jsonStringify(json::value(multiValue));
  const std::size_t choicesAt = multiPayload.find("\"choices\"");
  ASSERT(choicesAt != std::string::npos);
  std::string multiLine = "data: " + multiPayload.substr(0, choicesAt);
  for (int line = 0; line < 1000; ++line) multiLine += "\ndata: " + std::string(1100, ' ');
  multiLine += "\ndata: " + multiPayload.substr(choicesAt);
  ASSERT(multiLine.size() > rt::limits::kRegexSubjectBytes);
  ASSERT(multiLine.size() < static_cast<std::size_t>(uos::deepseek::index::MAX_DEEPSEEK_SSE_FRAME_BYTES));

  const auto checkFrame = [&](const std::string& frame, std::string_view expected, const std::string& ending) -> rt::Task<void> {
    auto fixture = std::make_shared<Fixture>();
    const std::string wire = frame + ending + "data: [DONE]" + ending;
    fixture->chunks.push_back(rt::ByteChunk(wire.begin(), wire.end()));
    rt::UnderlyingSource<rt::ByteChunk> source;
    source.pull = [fixture](rt::ReadableStreamDefaultController<rt::ByteChunk> controller) {
      if (fixture->index < fixture->chunks.size())
        controller.enqueue(fixture->chunks[fixture->index++]);
      else
        controller.close();
    };
    const rt::ByteStream body(source, {.highWaterMark = 0});
    auto iterator = stream::iterateDeepSeekChatCompletionStream(rt::Response(rt::BodyInit(body)), "deepseek-flash");
    std::vector<stream::DeepSeekStreamFrame> frames;
    for (;;) {
      const auto next = co_await iterator.next();
      if (next.done)
        break;
      frames.push_back(*next.value);
    }
    ASSERT_EQ(frames.size(), std::size_t{2});
    const auto& chunkFrame = std::get<stream::DeepSeekStreamFrameChunk>(frames[0]);
    const auto* chunkChoices = rt::getArray(chunkFrame.value, "choices");
    ASSERT(chunkChoices && chunkChoices->size() == 1);
    const auto* parsedDelta = rt::getObject((*chunkChoices)[0], "delta");
    ASSERT(parsedDelta);
    EXPECT_EQ(rt::getString(*parsedDelta, "content"), std::optional<std::string_view>(expected));
    EXPECT(std::holds_alternative<stream::DeepSeekStreamFrameDone>(frames[1]));
    EXPECT(!body.locked());
  };
  for (const std::string ending : {"\n\n", "\r\r", "\r\n\r\n", "\r\n\n", "\n\r\n", "\r\n\r", "\n\r", "\r\r\n"}) {
    co_await checkFrame(singleLine, singleContent, ending);
    co_await checkFrame(multiLine, "hi", ending);
  }

  const std::string hostile = "data: " + std::string(static_cast<std::size_t>(uos::deepseek::index::MAX_DEEPSEEK_SSE_FRAME_BYTES) + 1, 'x');
  auto oversized = std::make_shared<Fixture>();
  oversized->chunks.push_back(rt::ByteChunk(hostile.begin(), hostile.end()));
  rt::UnderlyingSource<rt::ByteChunk> hostileSource;
  hostileSource.pull = [oversized](rt::ReadableStreamDefaultController<rt::ByteChunk> controller) {
    if (oversized->index < oversized->chunks.size())
      controller.enqueue(oversized->chunks[oversized->index++]);
    else
      controller.close();
  };
  const rt::ByteStream hostileBody(hostileSource, {.highWaterMark = 0});
  auto hostileIterator = stream::iterateDeepSeekChatCompletionStream(rt::Response(rt::BodyInit(hostileBody)), "deepseek-flash");
  bool rejected = false;
  try {
    for (;;) {
      const auto next = co_await hostileIterator.next();
      if (next.done)
        break;
    }
  } catch (const stream::DeepSeekStreamError& error) {
    rejected = true;
    EXPECT_EQ(error.kind, std::string("frame_too_large"));
  }
  EXPECT(rejected);
}
