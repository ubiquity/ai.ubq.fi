import assert from "node:assert/strict";
import test from "node:test";
import { streamGemini, toGemini } from "./response.ts";

const usage = {
  prompt_tokens: 7,
  completion_tokens: 5,
  total_tokens: 12,
  prompt_tokens_details: { cached_tokens: 3 },
  completion_tokens_details: { reasoning_tokens: 2 },
};
const usageMetadata = {
  promptTokenCount: 7,
  candidatesTokenCount: 3,
  thoughtsTokenCount: 2,
  totalTokenCount: 12,
  cachedContentTokenCount: 3,
};
const tool = { id: "call_1", type: "function", function: { name: "read", arguments: '{"file":"a"}' } };
const first = { functionCall: { id: "call_1", name: "read", args: { file: "a" } } };
const done = "data: [DONE]\n\n";

function chat(message: unknown, finish_reason = "stop") {
  return { choices: [{ index: 0, message, finish_reason }], usage };
}

function delta(delta: unknown, finish_reason: string | null = null) {
  return "data: " + JSON.stringify({ choices: [{ index: 0, delta, finish_reason }] }) + "\n\n";
}

function wire(sse: string, chunkSize = Infinity) {
  const bytes = new TextEncoder().encode(sse);
  return new ReadableStream<Uint8Array>({
    start(controller) {
      for (let i = 0; i < bytes.length; i += chunkSize) controller.enqueue(bytes.subarray(i, i + chunkSize));
      controller.close();
    },
  });
}

function result(parts: unknown[], finishReason?: string) {
  return { candidates: [{ index: 0, content: { role: "model", parts }, ...(finishReason && { finishReason }) }] };
}

test("buffered content, usage and function calls retain order and identifiers", () => {
  const response = toGemini(chat({ content: "Reading", reasoning_content: "private", tool_calls: [tool] }, "tool_calls"));
  assert.deepEqual(response, { ...result([{ text: "Reading" }, first], "STOP"), usageMetadata });
  assert.deepEqual(toGemini(chat({ refusal: "Cannot" })), { ...result([{ text: "Cannot" }], "STOP"), usageMetadata });
});

test("never emit partial, duplicate or malformed tool calls", () => {
  const message = { content: null, tool_calls: [tool] };
  assert.deepEqual(toGemini(chat(message, "length")), { ...result([], "MAX_TOKENS"), usageMetadata });
  assert.deepEqual(toGemini(chat(message, "content_filter")), { ...result([], "SAFETY"), usageMetadata });
  assert.throws(() => toGemini(chat({ tool_calls: [tool, tool] }, "tool_calls")));
  for (const args of ["", "null", "[]", "{", "secret"]) {
    const bad = { ...tool, function: { name: "read", arguments: args } };
    assert.throws(
      () => toGemini(chat({ tool_calls: [bad] }, "tool_calls")),
      /^Error: Invalid or incomplete Chat Completions response$/,
    );
  }
});

test("text streams across split UTF-8 characters, multiline SSE, CRLF and late usage", async () => {
  const chunks =
    ': heartbeat\n\ndata: {"choices":\ndata: [{"delta":{"role":"assistant"}}]}\n\n' +
    delta({ reasoning_content: "private" }) +
    delta({ content: "你好" }) +
    delta({ content: "!" }, "stop") +
    "data:" +
    JSON.stringify({ choices: [], usage }) +
    "\n\n" +
    done;
  assert.deepEqual(await Array.fromAsync(streamGemini(wire(chunks.replaceAll("\n", "\r\n"), 1))), [
    result([{ text: "你好" }]),
    result([{ text: "!" }]),
    { ...result([], "STOP"), usageMetadata },
  ]);
});

test("parallel tool deltas are reassembled by index and delivered exactly once", async () => {
  const chunks =
    delta({
      tool_calls: [
        { index: 1, id: "second", function: { name: "list", arguments: "{}" } },
        { index: 0, id: "call_", function: { name: "re", arguments: '{"file":' } },
      ],
    }) +
    delta({ tool_calls: [{ index: 0, id: "1", function: { name: "ad", arguments: '"a"}' } }] }) +
    delta({}, "tool_calls") +
    done;
  const second = { functionCall: { id: "second", name: "list", args: {} } };
  assert.deepEqual(await Array.fromAsync(streamGemini(wire(chunks, 5))), [result([first, second], "STOP")]);
});

test("truncation, malformed streams and errors never produce a successful terminal", async () => {
  const completed = delta({ tool_calls: [{ index: 0, ...tool }] }, "tool_calls");
  for (const chunks of [
    completed,
    done,
    delta({ tool_calls: [{ index: 0, ...tool }] }) + done,
    completed + delta({ content: "late" }) + done,
    completed + 'data: {"error":{"message":"secret"}}\n\n' + done,
    'data: {"choices":[{},{}]}\n\n' + done,
    "data: secret\n\n",
    "data: " + "x".repeat(2 * 1024 * 1024),
  ]) {
    await assert.rejects(streamGemini(wire(chunks)).next(), /^Error: Invalid or incomplete Chat Completions response$/);
  }
});
