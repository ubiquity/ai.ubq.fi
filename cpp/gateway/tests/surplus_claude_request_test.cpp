// Links: tests/surplus_claude_request_test.cpp src/provider/surplus_claude_request.cpp src/provider/anthropic_replay.cpp
// Port of tests/surplus-claude-request.test.ts, plus differential vectors from the TS module under bun
// (tests/surplus_claude_request_vectors.inc) that pin the exact JSON.stringify of the native body.
#include "uos/provider/surplus_claude_request.hpp"
#include "uos/rt/json.hpp"
#include "uos/rt/test.hpp"

#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

using namespace uos;
using provider::surplus_claude_request::buildSurplusClaudeRequest;
using provider::surplus_claude_request::SurplusClaudeRequestOptions;

namespace {
  json::object parse(std::string_view text) { return rt::jsonParse(text).as_object(); }

  json::object base() { return parse(R"({"model":"claude-opus-5.5","input":"hello","max_output_tokens":128,"stream":true,"store":false})"); }

  // `{ ...base(), ...overrides }`
  json::object withBase(std::string_view overrides) { return rt::objectSpread(base(), parse(overrides)); }

  void expectJson(const json::value& actual, std::string_view expected, const char* text, const char* file, int line) {
    const json::value wanted = rt::jsonParse(expected);
    if (!rt::deepEqual(actual, wanted))
      rt::test::report(file, line, std::string("expected ") + text + " to deep-equal " + json::serialize(wanted) + "\n      actual:   " + json::serialize(actual),
                       false);
  }
#define EXPECT_JSON(actual, expected) expectJson((actual), (expected), #actual, __FILE__, __LINE__)

  const json::value& member(const json::object& object, std::string_view key) {
    static const json::value missing;
    const json::value* found = rt::get(object, key);
    return found ? *found : missing;
  }

  struct Vector {
    std::string_view name;
    std::string_view body;
    std::optional<double> catalog;
    std::string_view options;
    std::optional<std::string> result;
  };

  const std::vector<Vector>& vectors() {
    static const std::vector<Vector> list{
#include "tests/surplus_claude_request_vectors.inc"
    };
    return list;
  }

  SurplusClaudeRequestOptions optionsFrom(std::string_view text) {
    const json::object object = parse(text);
    SurplusClaudeRequestOptions options;
    if (auto value = rt::getString(object, "provider")) options.provider = std::string(*value);
    if (auto value = rt::getString(object, "reasoningReplayScope")) options.reasoningReplayScope = std::string(*value);
    if (auto value = rt::getBool(object, "supportsNativeReasoningEffort")) options.supportsNativeReasoningEffort = *value;
    if (auto value = rt::getBool(object, "supportsNativeDisabledThinking")) options.supportsNativeDisabledThinking = *value;
    if (auto value = rt::getBool(object, "omitHostedWebSearch")) options.omitHostedWebSearch = *value;
    if (const json::array* efforts = rt::getArray(object, "nativeReasoningEfforts")) {
      std::vector<std::string> list;
      for (const json::value& effort : *efforts) list.emplace_back(effort.get_string());
      options.nativeReasoningEfforts = std::move(list);
    }
    return options;
  }
}

TEST("Surplus Claude native request keeps instructions and caller input unchanged") {
  const json::object body = withBase(
    R"({"instructions":"global instructions","input":[{"type":"message","role":"developer","content":[{"type":"input_text","text":"developer instructions"}]},{"type":"message","role":"user","content":[{"type":"input_text","text":"question"}]}],"prompt_cache_key":"caller-affinity-key"})");
  const std::string before = rt::jsonStringify(json::value(body));
  const auto result = buildSurplusClaudeRequest(body);
  ASSERT(result);
  EXPECT_JSON(json::value(result->body), R"({
    "model": "claude-opus-5.5",
    "max_tokens": 128,
    "messages": [{ "role": "user", "content": [{ "type": "text", "text": "question", "cache_control": { "type": "ephemeral" } }] }],
    "stream": true,
    "system": [
      { "type": "text", "text": "global instructions" },
      { "type": "text", "text": "developer instructions" }
    ],
    "prompt_cache_key": "caller-affinity-key"
  })");
  EXPECT_EQ(result->promptCacheMode, std::string("implicit"));
  EXPECT_EQ(result->explicitBreakpointCount, 0.0);
  EXPECT_EQ(rt::jsonStringify(json::value(body)), before);
}

TEST("Surplus Claude replay preserves function names, call IDs, arguments, result and order") {
  const auto result = buildSurplusClaudeRequest(withBase(R"({
    "input": [
      { "type": "message", "role": "user", "content": "Read the file" },
      { "type": "message", "role": "assistant", "content": [{ "type": "output_text", "text": "Reading" }] },
      { "type": "function_call", "call_id": "call-1", "name": "read_file", "arguments": "{\"path\":\"a.txt\",\"lines\":3}" },
      { "type": "function_call_output", "call_id": "call-1", "output": "file contents" }
    ],
    "tools": [{ "type": "function", "name": "read_file", "description": "Read a file", "parameters": { "type": "object", "properties": { "path": { "type": "string" } } } }],
    "parallel_tool_calls": false
  })"));
  ASSERT(result);
  EXPECT_JSON(member(result->body, "tools"),
              R"([{ "name": "read_file", "description": "Read a file", "input_schema": { "type": "object", "properties": { "path": { "type": "string" } } } }])");
  EXPECT_JSON(member(result->body, "messages"), R"([
    { "role": "user", "content": [{ "type": "text", "text": "Read the file" }] },
    {
      "role": "assistant",
      "content": [
        { "type": "text", "text": "Reading" },
        { "type": "tool_use", "id": "call-1", "name": "read_file", "input": { "path": "a.txt", "lines": 3 } }
      ]
    },
    { "role": "user", "content": [{ "type": "tool_result", "tool_use_id": "call-1", "content": "file contents", "cache_control": { "type": "ephemeral" } }] }
  ])");
  EXPECT_JSON(member(result->body, "tool_choice"), R"({ "type": "auto", "disable_parallel_tool_use": true })");
}

TEST("Surplus Claude carries a named unpaired tool output as labeled context") {
  const auto result = buildSurplusClaudeRequest(withBase(R"({
    "input": [
      { "type": "function_call_output", "name": "goal_objective", "namespace": "agent", "output": "Finish the work." }
    ]
  })"));
  ASSERT(result);
  const json::array& messages = member(result->body, "messages").as_array();
  ASSERT_EQ(messages.size(), 1u);
  EXPECT_EQ(rt::getString(messages.at(0), "role"), std::optional<std::string>("user"));
  const json::array& content = messages.at(0).at("content").as_array();
  ASSERT_EQ(content.size(), 1u);
  const json::object projected{
    {"type", "function_call_output"}, {"name", "goal_objective"}, {"namespace", "agent"}, {"output", "Finish the work."}};
  EXPECT_EQ(rt::getString(content.at(0), "text"), std::optional<std::string>(rt::jsonStringify(json::value(projected))));
  EXPECT_JSON(content.at(0).at("cache_control"), R"({ "type": "ephemeral" })");
  EXPECT(buildSurplusClaudeRequest(withBase(R"({
    "input": [
      { "type": "function_call_output", "call_id": "", "name": "goal_objective", "namespace": "agent", "output": "Empty call ID." }
    ]
  })")));
}

TEST("A named unpaired output still requires a valid name and namespace") {
  EXPECT(!buildSurplusClaudeRequest(withBase(R"({ "input": [{ "type": "function_call_output", "output": "missing name" }] })")));
  EXPECT(!buildSurplusClaudeRequest(withBase(R"({ "input": [{ "type": "function_call_output", "name": "bad name", "output": "x" }] })")));
  EXPECT(!buildSurplusClaudeRequest(withBase(R"({ "input": [{ "type": "function_call_output", "name": "goal_objective", "namespace": "bad namespace", "output": "x" }] })")));
  EXPECT(!buildSurplusClaudeRequest(withBase(R"({ "input": [{ "type": "function_call_output", "name": "goal_objective", "output": [{ "type": "input_text", "text": "structured" }] }] })")));
}

TEST("Surplus Claude projects inter-agent messages as labeled user context") {
  json::object agentMessage{
    {"type", "agent_message"}, {"author", "/root/reviewer"}, {"recipient", "/root"}};
  json::array parts;
  parts.push_back(json::object{{"type", "input_text"}, {"text", "Please verify the output."}});
  parts.push_back(json::object{{"type", "encrypted_content"}, {"encrypted_content", "forwarded plaintext"}});
  parts.push_back(json::object{{"type", "encrypted_content"}, {"encrypted_content", "gAAAAA" + std::string(120, 'A')}});
  agentMessage["content"] = std::move(parts);
  json::object body = base();
  body["input"] = json::array{std::move(agentMessage)};
  const auto result = buildSurplusClaudeRequest(body);
  ASSERT(result);
  EXPECT_JSON(member(result->body, "messages"), R"([
    {
      "role": "user",
      "content": [{
        "type": "text",
        "text": "[agent message] /root/reviewer -> /root:\nPlease verify the output.\nforwarded plaintext\n[gateway: 1 sealed agent-message part(s) were not readable and omitted]",
        "cache_control": { "type": "ephemeral" }
      }]
    }
  ])");
}

TEST("Surplus Claude flattens namespace tools and omits disabled hosted web search") {
  const auto result = buildSurplusClaudeRequest(withBase(R"({
    "input": [
      { "role": "user", "content": "What time is it?" },
      { "type": "function_call", "name": "curr_time", "namespace": "clock", "call_id": "call-1", "arguments": "{}" },
      { "type": "function_call_output", "call_id": "call-1", "output": "2026-11-04T22:00:00Z" }
    ],
    "tools": [
      {
        "type": "namespace",
        "name": "clock",
        "description": "Tools for reading time.",
        "tools": [
          { "type": "function", "name": "curr_time", "description": "Current time", "parameters": { "type": "object", "properties": {}, "additionalProperties": false } }
        ]
      },
      { "type": "function", "name": "read_file", "parameters": { "type": "object", "properties": { "path": { "type": "string" } } } },
      { "type": "web_search", "external_web_access": false, "user_location": { "type": "approximate", "country": "US" } }
    ],
    "tool_choice": { "type": "function", "name": "curr_time", "namespace": "clock" },
    "parallel_tool_calls": false
  })"));
  ASSERT(result);
  std::vector<std::string> names;
  for (const json::value& tool : member(result->body, "tools").as_array()) names.emplace_back(tool.at("name").as_string());
  EXPECT_EQ(names, (std::vector<std::string>{"clock_curr_time", "read_file"}));
  const auto* clock = result->toolNames.get("clock_curr_time");
  ASSERT(clock);
  EXPECT_EQ(clock->name, std::string("curr_time"));
  EXPECT_EQ(clock->namespace_, std::optional<std::string>("clock"));
  const auto* readFile = result->toolNames.get("read_file");
  ASSERT(readFile);
  EXPECT_EQ(readFile->name, std::string("read_file"));
  EXPECT_EQ(readFile->namespace_, std::optional<std::string>());
  EXPECT_JSON(member(result->body, "tool_choice"), R"({ "type": "tool", "name": "clock_curr_time", "disable_parallel_tool_use": true })");
  const json::array& messages = member(result->body, "messages").as_array();
  EXPECT_EQ(std::string(messages.at(1).at("content").at(0).at("name").as_string()), std::string("clock_curr_time"));
}

TEST("Surplus Claude preserves late developer messages in the native system channel") {
  const auto result = buildSurplusClaudeRequest(withBase(R"({
    "input": [
      { "role": "developer", "content": "first instruction" },
      { "role": "user", "content": "question" },
      { "role": "developer", "content": "later reminder" }
    ]
  })"));
  ASSERT(result);
  EXPECT_JSON(member(result->body, "system"), R"([
    { "type": "text", "text": "first instruction" },
    { "type": "text", "text": "later reminder" }
  ])");
  EXPECT_JSON(member(result->body, "messages"), R"([{ "role": "user", "content": [{ "type": "text", "text": "question", "cache_control": { "type": "ephemeral" } }] }])");
}

TEST("Metered Claude keeps its implicit five-minute tail breakpoint") {
  const auto body = withBase(R"({
    "instructions": "rules",
    "tools": [{ "type": "function", "name": "lookup" }],
    "input": "question"
  })");
  const auto result = buildSurplusClaudeRequest(body, std::nullopt, SurplusClaudeRequestOptions{.provider = "metered"});
  ASSERT(result);
  EXPECT_EQ(result->promptCacheMode, "implicit");
  EXPECT(!rt::get(result->body.at("tools").at(0), "cache_control"));
  EXPECT(!rt::get(result->body.at("system").at(0), "cache_control"));
  EXPECT_JSON(result->body.at("messages").at(0).at("content").at(0).at("cache_control"), R"({"type":"ephemeral"})");
}

TEST("Direct Claude appending a reminder preserves the leading system bytes") {
  auto body = withBase(R"({
    "model": "claude-opus-5-6",
    "instructions": "stable instructions",
    "input": [{ "role": "user", "content": "question" }]
  })");
  const SurplusClaudeRequestOptions options{.provider = "claude_code"};
  const auto before = buildSurplusClaudeRequest(body, std::nullopt, options);
  body.at("input").as_array().push_back(json::object{{"role", "developer"}, {"content", "later reminder"}});
  const auto after = buildSurplusClaudeRequest(body, std::nullopt, options);
  ASSERT(before);
  ASSERT(after);
  EXPECT_EQ(rt::jsonStringify(before->body.at("system")), rt::jsonStringify(after->body.at("system")));
  EXPECT_EQ(after->body.at("messages").as_array().size(), 2u);
}

TEST("Direct Claude tool-heavy replay preserves prefixes and breakpoints across model IDs") {
  for (const auto* model : {"claude-future-42", "claude-opus-5-6", "claude-sonnet-5-6", "claude-haiku-5-5", "claude-fable-5-2"}) {
    for (const bool useNative : {true, false}) {
      auto body = withBase(R"({
        "instructions":"stable instructions",
        "tools":[{"type":"function","name":"lookup"}],
        "input":[{"role":"user","content":"question"}]
      })");
      body["model"] = model;
      auto& input = body.at("input").as_array();
      const auto appendBatch = [&](std::string_view batch, unsigned count) {
        const auto callId = [&](unsigned index) { return std::string(batch) + std::to_string(index); };
        for (unsigned index = 0; index < count; ++index)
          input.emplace_back(json::object{{"type", "function_call"}, {"name", "lookup"}, {"call_id", callId(index)}, {"arguments", "{}"}});
        for (unsigned index = 0; index < count; ++index) {
          input.emplace_back(json::object{{"type", "function_call_output"}, {"call_id", callId(index)}, {"output", "result"}});
          if (index == 0) input.emplace_back(json::object{{"role", "developer"}, {"content", "Use the full result batch."}});
        }
        input.emplace_back(json::object{{"role", "system"}, {"content", std::string(batch)}});
      };
      const auto markers = [](const json::object& wire) {
        std::vector<std::string> paths;
        const auto visit = [&](const json::array& blocks, const std::string& path) {
          for (std::size_t index = 0; index < blocks.size(); ++index)
            if (const auto* control = rt::get(blocks[index], "cache_control")) {
              EXPECT_JSON(*control, R"({"type":"ephemeral","ttl":"1h"})");
              paths.push_back(path + ":" + std::to_string(index));
            }
        };
        visit(wire.at("tools").as_array(), "tools");
        visit(wire.at("system").as_array(), "system");
        const auto& messages = wire.at("messages").as_array();
        for (std::size_t index = 0; index < messages.size(); ++index)
          visit(messages[index].at("content").as_array(), std::to_string(index));
        return paths;
      };
      const auto prefix = [](const json::object& prior, const json::object& appended) {
        EXPECT_EQ(rt::jsonStringify(prior.at("tools")), rt::jsonStringify(appended.at("tools")));
        EXPECT_EQ(rt::jsonStringify(prior.at("system")), rt::jsonStringify(appended.at("system")));
        const auto stripMarkers = [](json::array messages) {
          for (auto& message : messages)
            for (auto& block : message.at("content").as_array()) block.as_object().erase("cache_control");
          return messages;
        };
        const auto earlier = stripMarkers(prior.at("messages").as_array());
        auto extended = stripMarkers(appended.at("messages").as_array());
        ASSERT(extended.size() > earlier.size());
        extended.resize(earlier.size());
        EXPECT_EQ(rt::jsonStringify(earlier), rt::jsonStringify(extended));
      };
      const SurplusClaudeRequestOptions options{.provider = "claude_code", .useNativeSystemMessages = useNative, .implicitCacheTtl = "1h"};
      appendBatch("short", 2);
      const auto first = buildSurplusClaudeRequest(body, std::nullopt, options);
      ASSERT(first);
      EXPECT_EQ(markers(first->body), (std::vector<std::string>{"tools:0", "system:0", useNative ? "2:1" : "2:3"}));
      appendBatch("long", 13);
      const auto second = buildSurplusClaudeRequest(body, std::nullopt, options);
      ASSERT(second);
      prefix(first->body, second->body);
      EXPECT_EQ(markers(second->body),
                (std::vector<std::string>{"tools:0", "system:0", useNative ? "2:1" : "2:3", useNative ? "5:12" : "4:14"}));
      appendBatch("next", 2);
      const auto third = buildSurplusClaudeRequest(body, std::nullopt, options);
      ASSERT(third);
      prefix(second->body, third->body);
      EXPECT_EQ(markers(third->body), (std::vector<std::string>{"tools:0", "system:0", useNative ? "8:1" : "6:3"}));
    }
  }
}

TEST("Surplus Claude images retain base64 media type and remote URL without fetching") {
  const auto result = buildSurplusClaudeRequest(withBase(R"({
    "input": [
      {
        "role": "user",
        "content": [
          { "type": "input_image", "image_url": "data:image/png;base64,aGVsbG8=" },
          { "type": "input_image", "image_url": "https://example.test/a.png" }
        ]
      }
    ]
  })"));
  ASSERT(result);
  EXPECT_JSON(member(result->body, "messages"), R"([
    {
      "role": "user",
      "content": [
        { "type": "image", "source": { "type": "base64", "media_type": "image/png", "data": "aGVsbG8=" } },
        { "type": "image", "source": { "type": "url", "url": "https://example.test/a.png" }, "cache_control": { "type": "ephemeral" } }
      ]
    }
  ])");
}

TEST("Surplus Claude preserves high-detail tool-result images without weakening direct input validation") {
  const std::string pngBase64 = "iVBORw0KGgoAAAANSUhEUgAAAAEAAAABCAYAAAAfFcSJAAAADUlEQVR42mP4z8DwHwAFAAH/VscvDQAAAABJRU5ErkJggg==";
  const std::string imageUrl = "data:image/png;base64," + pngBase64;
  const json::object tool{{"type", "function"}, {"name", "view_image"}, {"parameters", json::object{{"type", "object"}}}};
  const json::object call{{"type", "function_call"}, {"name", "view_image"}, {"call_id", "call_1"},
                          {"arguments", "{\"path\":\"/tmp/x.png\"}"}};
  const json::object output{{"type", "function_call_output"}, {"call_id", "call_1"},
                            {"output", json::array{json::object{{"type", "input_image"}, {"image_url", imageUrl}, {"detail", "high"}}}}};
  json::object body = withBase(R"({})");
  body["input"] = json::array{
    json::object{{"role", "user"}, {"content", "Inspect the image."}},
    call,
    output,
  };
  body["tools"] = json::array{tool};
  const auto result = buildSurplusClaudeRequest(body);
  ASSERT(result);
  const json::array& messages = member(result->body, "messages").as_array();
  ASSERT_EQ(messages.size(), 3u);
  const json::object& use = messages.at(1).at("content").as_array().at(0).as_object();
  EXPECT_EQ(rt::getString(use, "type"), std::optional<std::string>("tool_use"));
  EXPECT_EQ(rt::getString(use, "id"), std::optional<std::string>("call_1"));
  EXPECT_EQ(rt::getString(use, "name"), std::optional<std::string>("view_image"));
  EXPECT(rt::deepEqual(*rt::get(use, "input"), json::object{{"path", "/tmp/x.png"}}));
  const json::object& resultBlock = messages.at(2).at("content").as_array().at(0).as_object();
  EXPECT_EQ(rt::getString(resultBlock, "type"), std::optional<std::string>("tool_result"));
  EXPECT_EQ(rt::getString(resultBlock, "tool_use_id"), std::optional<std::string>("call_1"));
  const json::object& image = resultBlock.at("content").as_array().at(0).as_object();
  EXPECT_EQ(rt::getString(image, "type"), std::optional<std::string>("image"));
  EXPECT_EQ(rt::getString(image.at("source").as_object(), "data"), std::optional<std::string>(pngBase64));
  EXPECT_EQ(rt::jsonStringify(result->body).find("\"detail\""), std::string::npos);

  json::object direct = withBase(R"({})");
  direct["input"] = json::array{json::object{{"role", "user"}, {"content", json::array{json::object{
    {"type", "input_image"}, {"image_url", imageUrl}, {"detail", "high"}}}}}};
  EXPECT(!buildSurplusClaudeRequest(direct));
  const std::vector<json::value> invalidDetails{
    json::value("low"), json::value("original"), json::value("unknown"), rt::makeNumber(1.0)};
  for (const json::value& detail : invalidDetails) {
    json::object invalidImage{{"type", "input_image"}, {"image_url", imageUrl}};
    invalidImage["detail"] = detail;
    json::object invalidOutput{{"type", "function_call_output"}, {"call_id", "call_1"},
                               {"output", json::array{std::move(invalidImage)}}};
    json::object invalid = withBase(R"({})");
    invalid["tools"] = json::array{tool};
    invalid["input"] = json::array{call, std::move(invalidOutput)};
    EXPECT(!buildSurplusClaudeRequest(invalid));
  }
}

TEST("Surplus Claude explicit block policies suppress automatic markers and preserve lifetime") {
  const auto result = buildSurplusClaudeRequest(withBase(R"({
    "input": [
      { "role": "user", "content": [{ "type": "input_text", "text": "stable", "cache_control": { "type": "ephemeral", "ttl": "1h" } }] },
      { "role": "user", "content": [{ "type": "input_text", "text": "changing" }] }
    ]
  })"));
  ASSERT(result);
  EXPECT_EQ(result->promptCacheMode, std::string("explicit"));
  EXPECT_EQ(result->explicitBreakpointCount, 1.0);
  EXPECT_JSON(member(result->body, "messages"), R"([
    {
      "role": "user",
      "content": [
        { "type": "text", "text": "stable", "cache_control": { "type": "ephemeral", "ttl": "1h" } },
        { "type": "text", "text": "changing" }
      ]
    }
  ])");
}

TEST("Surplus Claude translates an explicit Responses breakpoint in a tool result") {
  const auto result = buildSurplusClaudeRequest(withBase(R"({
    "input": [
      { "role": "user", "content": "run" },
      { "type": "function_call", "name": "run", "call_id": "c", "arguments": "{}" },
      { "type": "function_call_output", "call_id": "c", "output": [{ "type": "input_text", "text": "result", "prompt_cache_breakpoint": { "mode": "explicit" } }] }
    ]
  })"));
  ASSERT(result);
  EXPECT_EQ(result->promptCacheMode, std::string("explicit"));
  EXPECT_EQ(result->explicitBreakpointCount, 1.0);
  const json::array& messages = member(result->body, "messages").as_array();
  EXPECT_JSON(messages.at(2).at("content"),
              R"([{ "type": "tool_result", "tool_use_id": "c", "content": [{ "type": "text", "text": "result", "cache_control": { "type": "ephemeral" } }] }])");
}

TEST("Surplus Claude keeps explicit cache breakpoints on tool call and result blocks") {
  const auto result = buildSurplusClaudeRequest(withBase(R"({
    "input": [
      { "role": "user", "content": "run" },
      { "type": "function_call", "name": "run", "call_id": "c", "arguments": "{}", "prompt_cache_breakpoint": { "mode": "explicit" } },
      { "type": "function_call_output", "call_id": "c", "output": "result", "cache_control": { "type": "ephemeral", "ttl": "1h" } }
    ]
  })"));
  ASSERT(result);
  EXPECT_EQ(result->promptCacheMode, std::string("explicit"));
  EXPECT_EQ(result->explicitBreakpointCount, 2.0);
  const json::array& messages = member(result->body, "messages").as_array();
  EXPECT_JSON(messages.at(1).at("content").at(0).at("cache_control"), R"({ "type": "ephemeral" })");
  EXPECT_JSON(messages.at(2).at("content").at(0).at("cache_control"), R"({ "type": "ephemeral", "ttl": "1h" })");
}

TEST("Surplus Claude explicit mode with no breakpoints stays without automatic caching") {
  const auto result = buildSurplusClaudeRequest(withBase(R"({ "prompt_cache_options": { "mode": "explicit" } })"));
  ASSERT(result);
  EXPECT_EQ(result->promptCacheMode, std::string("explicit"));
  EXPECT_JSON(member(result->body, "messages"), R"([{ "role": "user", "content": [{ "type": "text", "text": "hello" }] }])");
}

TEST("Surplus Claude reasoning preserves requested effort and the Codex ultra translation") {
  EXPECT(!buildSurplusClaudeRequest(withBase(R"({ "reasoning": { "effort": "max" } })")));
  const std::vector<std::pair<std::string, std::string>> pairs{
    {"low", "low"}, {"medium", "medium"}, {"high", "high"}, {"xhigh", "xhigh"}, {"max", "max"}, {"ultra", "max"},
  };
  for (const auto& [requested, expected] : pairs) {
    json::object body = base();
    json::object reasoning;
    reasoning["effort"] = requested;
    reasoning["summary"] = "none";
    body["reasoning"] = std::move(reasoning);
    const auto result = buildSurplusClaudeRequest(body, std::nullopt, SurplusClaudeRequestOptions{.supportsNativeReasoningEffort = true});
    ASSERT(result);
    EXPECT_JSON(member(result->body, "thinking"), R"({ "type": "adaptive" })");
    json::object outputConfig;
    outputConfig["effort"] = expected;
    EXPECT(rt::deepEqual(member(result->body, "output_config"), json::value(outputConfig)));
  }
}

TEST("Surplus Claude carries JSON-schema structured output with adaptive reasoning") {
  const auto result = buildSurplusClaudeRequest(withBase(R"({
      "reasoning": { "effort": "high", "summary": "concise" },
      "text": { "format": { "type": "json_schema", "strict": true, "schema": {
        "type": "object",
        "properties": { "title": { "type": "string", "minLength": 1, "maxLength": 36 } },
        "required": ["title"],
        "additionalProperties": false
      }, "name": "codex_output_schema" } }
    })"),
                                                std::nullopt, SurplusClaudeRequestOptions{.supportsNativeReasoningEffort = true});
  ASSERT(result);
  EXPECT_JSON(member(result->body, "output_config"), R"({
    "effort": "high",
    "format": { "type": "json_schema", "schema": {
      "type": "object",
      "properties": { "title": { "type": "string", "minLength": 1, "maxLength": 36 } },
      "required": ["title"],
      "additionalProperties": false
    } }
  })");
}

TEST("Surplus Claude accepts the Codex concise reasoning summary preference") {
  const auto result = buildSurplusClaudeRequest(withBase(R"({ "reasoning": { "effort": "high", "summary": "concise" } })"), std::nullopt,
                                                SurplusClaudeRequestOptions{.supportsNativeReasoningEffort = true});
  ASSERT(result);
  EXPECT_JSON(member(result->body, "thinking"), R"({ "type": "adaptive" })");
  EXPECT_JSON(member(result->body, "output_config"), R"({ "effort": "high" })");
}

TEST("native none requires independent disabled-thinking proof, never an effort or model-name guess") {
  const json::object body = withBase(R"({ "reasoning": { "effort": "none", "summary": "none" } })");
  const std::string before = rt::jsonStringify(json::value(body));
  EXPECT(!buildSurplusClaudeRequest(body));
  EXPECT(!buildSurplusClaudeRequest(body, std::nullopt, SurplusClaudeRequestOptions{.supportsNativeReasoningEffort = true}));
  EXPECT(!buildSurplusClaudeRequest(body, std::nullopt, SurplusClaudeRequestOptions{.supportsNativeDisabledThinking = false}));
  const auto result = buildSurplusClaudeRequest(
    body, std::nullopt, SurplusClaudeRequestOptions{.supportsNativeReasoningEffort = false, .supportsNativeDisabledThinking = true});
  ASSERT(result);
  EXPECT_JSON(member(result->body, "thinking"), R"({ "type": "disabled" })");
  EXPECT(!rt::get(result->body, "output_config"));
  EXPECT_EQ(rt::jsonStringify(json::value(body)), before);
  EXPECT(!buildSurplusClaudeRequest(withBase(R"({ "reasoning": { "effort": "high" } })"), std::nullopt,
                                    SurplusClaudeRequestOptions{.supportsNativeDisabledThinking = true}));
}

TEST("Surplus Claude has no invented output cap when the caller omitted one") {
  const json::object body = withBase(R"({ "max_output_tokens": null })");
  EXPECT(!buildSurplusClaudeRequest(body));
  const auto capped = buildSurplusClaudeRequest(body, 128000.0);
  ASSERT(capped);
  EXPECT_EQ(rt::getNumber(capped->body, "max_tokens"), std::optional<double>(128000));
  EXPECT(!buildSurplusClaudeRequest(body, -1.0));
}

TEST("Surplus native adapter returns incompatible inputs intact to the existing Responses route") {
  const std::vector<std::string_view> overrides{
    R"({ "model": "deepseek-v4.1-flash" })",
    R"({ "model": "gpt-6-sol" })",
    R"({ "input": [{ "type": "reasoning", "encrypted_content": "opaque" }] })",
    R"({ "input": [{ "type": "reasoning", "summary": [{ "type": "summary_text", "text": "summary" }] }] })",
    R"({ "input": [{ "type": "function_call", "name": "run", "call_id": "c", "arguments": "not-json" }] })",
    R"({ "tools": [{ "type": "web_search" }] })",
    R"({ "tools": [{ "type": "namespace", "name": "functions", "tools": [] }] })",
    R"({ "tools": [{ "type": "custom", "name": "apply_patch" }] })",
    R"({ "tools": [{ "type": "function", "name": "run", "strict": true }] })",
    R"({ "prompt_cache_retention": "24h" })",
    R"({ "prompt_cache_options": { "ttl": "30m" } })",
    R"({ "prompt_cache_options": { "mode": "disabled" } })",
    R"({ "cache_control": { "type": "unsupported" }, "input": [{ "role": "user", "content": [{ "type": "input_text", "text": "stable", "cache_control": { "type": "ephemeral" } }] }] })",
    R"({ "input": [{ "role": "user", "content": [{ "type": "input_text", "text": "stable", "cache_control": { "type": "ephemeral" }, "prompt_cache_breakpoint": {} }] }] })",
    R"({ "text": { "format": { "type": "json_schema" } } })",
    R"({ "text": { "format": "text" } })",
    R"({ "store": true })",
    R"({ "previous_response_id": "resp_other_provider" })",
    R"({ "input": [{ "role": "user", "content": [{ "type": "input_file", "file_id": "file_other_provider" }] }] })",
    R"({ "input": [{ "role": "user", "content": [{ "type": "input_image", "image_url": "https://example.test/a.png", "detail": "original" }] }] })",
  };
  for (const std::string_view override_ : overrides) {
    const json::object body = withBase(override_);
    const std::string before = rt::jsonStringify(json::value(body));
    if (buildSurplusClaudeRequest(body)) rt::test::report(__FILE__, __LINE__, "expected null for " + before, false);
    EXPECT_EQ(rt::jsonStringify(json::value(body)), before);
  }
}

TEST("Direct Claude Code omits enabled hosted web search while reseller adapters reject it") {
  const json::object body =
    withBase(R"({ "tools": [{ "type": "web_search", "external_web_access": true, "user_location": { "type": "approximate", "country": "US" } }] })");
  const auto direct =
    buildSurplusClaudeRequest(body, std::nullopt, SurplusClaudeRequestOptions{.provider = "claude_code", .omitHostedWebSearch = true});
  ASSERT(direct);
  EXPECT(!rt::get(direct->body, "tools"));
  EXPECT(!buildSurplusClaudeRequest(body));
}

TEST("differential: native bodies match the TS module byte for byte") {
  for (const Vector& vector : vectors()) {
    const json::object body = parse(vector.body);
    const auto result = buildSurplusClaudeRequest(body, vector.catalog, optionsFrom(vector.options));
    std::optional<std::string> actual;
    if (result) {
      json::array toolNames;
      for (const auto& [projected, original] : result->toolNames) {
        json::object name;
        name["name"] = original.name;
        name["namespace"] = original.namespace_ ? json::value(*original.namespace_) : json::value(nullptr);
        toolNames.push_back(json::array{json::value(projected), json::value(std::move(name))});
      }
      json::object summary;
      summary["body"] = result->body;
      summary["promptCacheMode"] = result->promptCacheMode;
      summary["explicitBreakpointCount"] = rt::makeNumber(result->explicitBreakpointCount);
      summary["toolNames"] = std::move(toolNames);
      actual = rt::jsonStringify(json::value(std::move(summary)));
    }
    if (actual != vector.result)
      rt::test::report(__FILE__, __LINE__,
                       std::string(vector.name) + "\n      actual:   " + actual.value_or("null") + "\n      expected: " + vector.result.value_or("null"), false);
  }
}


TEST("Surplus Claude accepts image detail hints in tool results but keeps message images strict") {
  json::object body = base();
  body["input"] = json::array{
    parse(R"({"type":"message","role":"user","content":"look"})"),
    parse(R"({"type":"function_call","call_id":"call_view","name":"view_image","arguments":"{}"})"),
    parse(R"({"type":"function_call_output","call_id":"call_view","output":[{"type":"input_image","image_url":"data:image/png;base64,aGVsbG8=","detail":"high"}]})")
  };
  const auto mapped = buildSurplusClaudeRequest(body);
  ASSERT(mapped);
  const std::string wire = rt::jsonStringify(json::value(mapped->body));
  EXPECT(wire.find("\"type\":\"image\"") != std::string::npos);
  EXPECT(wire.find("\"media_type\":\"image/png\"") != std::string::npos);
  EXPECT(wire.find("\"data\":\"aGVsbG8=\"") != std::string::npos);

  json::object messageBody = base();
  messageBody["input"] = json::array{parse(R"({"type":"message","role":"user","content":[{"type":"input_image","image_url":"data:image/png;base64,aGVsbG8=","detail":"high"}]})")};
  std::string reason;
  EXPECT(!buildSurplusClaudeRequest(messageBody, std::nullopt, SurplusClaudeRequestOptions{}, &reason));
  EXPECT_EQ(reason, std::string("message:content_unsupported"));
}

TEST("Surplus Claude request degrades missing native receipts and keeps public history order") {
  json::object body = base();
  body["tools"] = json::array{parse(R"({"type":"function","name":"read_file","parameters":{"type":"object","properties":{},"additionalProperties":false}})")};
  body["input"] = json::array{
    parse(R"({"type":"message","role":"user","content":"synthetic question"})"),
    parse(R"({"type":"reasoning","id":"rs_resp_degraded_0","summary":[{"type":"summary_text","text":"synthetic thought"}],"encrypted_content":null,"content":[]})"),
    parse(R"({"type":"message","id":"msg_resp_degraded_1","status":"completed","role":"assistant","content":[{"type":"output_text","text":"synthetic answer"}]})"),
    parse(R"({"type":"function_call","id":"fc_resp_degraded_2","status":"completed","call_id":"call_1","name":"read_file","arguments":"{}"})"),
    parse(R"({"type":"function_call_output","call_id":"call_1","output":"synthetic result"})"),
    parse(R"({"type":"message","role":"user","content":"synthetic follow-up"})")
  };
  SurplusClaudeRequestOptions options;
  options.provider = "claude_code";
  options.reasoningReplayScope = "scope-degraded";
  std::string reason;
  const auto result = buildSurplusClaudeRequest(body, std::nullopt, options, &reason);
  ASSERT(result);
  EXPECT_EQ(reason, std::string());
  const std::string wire = rt::jsonStringify(json::value(result->body));
  EXPECT(wire.find("rs_resp_degraded") == std::string::npos);
  EXPECT(wire.find("synthetic thought") == std::string::npos);
  EXPECT(wire.find("synthetic question") != std::string::npos);
  EXPECT(wire.find("synthetic answer") != std::string::npos);
  EXPECT(wire.find("synthetic result") != std::string::npos);
  EXPECT(wire.find("synthetic follow-up") != std::string::npos);
  EXPECT(wire.find("synthetic question") < wire.find("synthetic answer"));
  EXPECT(wire.find("synthetic answer") < wire.find("synthetic result"));
  EXPECT(wire.find("synthetic result") < wire.find("synthetic follow-up"));
  EXPECT(wire.find("\"type\":\"tool_use\"") != std::string::npos);
  EXPECT(wire.find("\"type\":\"tool_result\"") != std::string::npos);
}
