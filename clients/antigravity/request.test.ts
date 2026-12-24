import assert from "node:assert/strict";
import test from "node:test";
import { InputError } from "./errors.ts";
import { toChat } from "./request.ts";

const user = { role: "user", parts: [{ text: "Read " }, { text: "two files" }] };
const basic = { contents: [user] };

test("maps instructions, sampling, streaming usage, output limit and thinking level", () => {
  assert.deepEqual(
    toChat(
      {
        ...basic,
        system_instruction: { parts: [{ text: "Be brief" }, { text: "Be accurate" }] },
        generation_config: {
          max_output_tokens: 1024,
          temperature: 0,
          topP: 0.8,
          stopSequences: ["END"],
          thinking_config: { thinkingLevel: "HIGH", includeThoughts: true },
        },
      },
      "chosen-model",
      true,
    ),
    {
      model: "chosen-model",
      stream: true,
      stream_options: { include_usage: true },
      messages: [
        { role: "system", content: "Be brief\nBe accurate" },
        { role: "user", content: "Read two files" },
      ],
      max_completion_tokens: 1024,
      temperature: 0,
      top_p: 0.8,
      stop: ["END"],
      reasoning_effort: "high",
    },
  );
});

test("preserves user keys inside nested schemas, limits ANY to allowed functions", () => {
  const parameters = {
    type: "OBJECT",
    properties: {
      type: { type: "ARRAY", items: { type: "STRING", nullable: true }, maxItems: "2" },
    },
  };
  const json = { type: "object", properties: { function_call: { type: "boolean" } } };
  const tools = [{ function_declarations: [{ name: "read", parameters }, { name: "write" }] }];
  const chat = toChat(
    {
      ...basic,
      tools,
      toolConfig: { functionCallingConfig: { mode: "ANY", allowedFunctionNames: ["read"] } },
      generationConfig: { responseMimeType: "application/json", responseJsonSchema: json },
    },
    "model",
    false,
  );
  assert.equal(chat.tool_choice, "required");
  assert.deepEqual(chat.tools, [
    {
      type: "function",
      function: {
        name: "read",
        parameters: {
          type: "object",
          properties: {
            type: { type: "array", items: { anyOf: [{ type: "string" }, { type: "null" }] }, maxItems: 2 },
          },
        },
      },
    },
  ]);
  assert.deepEqual(chat.response_format, { type: "json_schema", json_schema: { name: "response", schema: json } });
  assert.equal(chat.stream_options, undefined);
  assert.equal(
    toChat({ ...basic, tools, toolConfig: { functionCallingConfig: { mode: "NONE" } } }, "m", false).tools,
    undefined,
  );
});

test("matches parallel results by ID or by name when Gemini omits IDs", () => {
  const chat = toChat(
    {
      contents: [
        user,
        {
          role: "model",
          parts: [
            { thought: true, text: "private" },
            { functionCall: { name: "read", args: { file_path: "a" } }, thoughtSignature: "opaque" },
            { function_call: { name: "read", id: "b" } },
          ],
        },
        { role: "model", parts: [{ functionResponse: { name: "read", id: "b", response: { result: 2 } } }] },
        { role: "user", parts: [{ function_response: { name: "read", response: { result: 1 } } }] },
      ],
    },
    "model",
    false,
  );
  assert.deepEqual(chat.messages, [
    { role: "user", content: "Read two files" },
    {
      role: "assistant",
      content: null,
      tool_calls: [
        { type: "function", id: "call_agy_0", function: { name: "read", arguments: '{"file_path":"a"}' } },
        { type: "function", id: "b", function: { name: "read", arguments: "{}" } },
      ],
    },
    { role: "tool", tool_call_id: "b", content: '{"result":2}' },
    { role: "tool", tool_call_id: "call_agy_0", content: '{"result":1}' },
  ]);
});

test("projects token budgets to reasoning efforts", () => {
  for (const [thinkingBudget, effort] of [
    [-1, undefined],
    [0, "none"],
    [512, "minimal"],
    [1024, "low"],
    [8192, "medium"],
    [8193, "high"],
  ]) {
    const generationConfig = { thinkingConfig: { thinkingBudget } };
    assert.equal(toChat({ ...basic, generationConfig }, "m", false).reasoning_effort, effort);
  }
});

test("fails closed on lossy features, injected fields and mismatched tool history", () => {
  const call = { role: "model", parts: [{ functionCall: { name: "read", id: "a" } }] };
  const result = { parts: [{ functionResponse: { name: "write", id: "a", response: {} } }] };
  for (const request of [
    { ...basic, model: "override" },
    { ...basic, tools: [{ googleSearch: {} }] },
    { ...basic, generationConfig: { candidateCount: 2 } },
    { ...basic, generationConfig: { maxOutputTokens: 1, max_output_tokens: 2 } },
    { ...basic, generationConfig: { thinkingConfig: { thinkingBudget: -2 } } },
    { contents: [{ parts: [{ inlineData: { data: "file" } }] }] },
    { contents: [user, call, result] },
    { contents: [user, call] },
    { contents: [user, result] },
  ])
    assert.throws(() => toChat(request, "model", false), InputError);
});
