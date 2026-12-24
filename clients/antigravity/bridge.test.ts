import assert from "node:assert/strict";
import { test, type TestContext } from "node:test";
import { startBridge } from "./bridge.ts";
import { settings } from "./agy-ubq.ts";
import { chat, maxBytes, readConfig, readJson } from "./gateway.ts";

const env = { UOS_AI_TOKEN: "mock-gateway-key", UOS_AGY_MODELS: '{"flash":"provider/flash","review":"reviewer"}' };
const config = readConfig(env);
const input = { contents: [{ role: "user", parts: [{ text: "Hello" }] }] };
const path = "/v1beta/models/flash:generateContent";
const streamPath = path.replace(":generateContent", ":streamGenerateContent?alt=sse");

async function setup(t: TestContext, send: typeof chat) {
  const bridge = await startBridge(config, send);
  t.after(bridge.close);
  assert.match(bridge.origin, /^http:\/\/127\.0\.0\.1:\d+$/);
  assert.notEqual(bridge.key, config.token);
  return (target = path, data: unknown = input, headers: Record<string, string> = {}, signal?: AbortSignal) =>
    fetch(bridge.origin + target, {
      method: "POST",
      headers: { "x-goog-api-key": bridge.key, "content-type": "application/json", ...headers },
      body: typeof data === "string" ? data : JSON.stringify(data),
      signal,
    });
}

test("session settings keep exact gateway IDs out of the Gemini URL and require explicit targets", () => {
  const { customModels } = settings(config.models).customModelsConfig;
  assert.deepEqual(Object.keys(customModels), ["flash", "review"]);
  assert.equal(customModels.flash.modelName, "gemini-api://flash");
  assert.equal(customModels.flash.toolFormatterType, "TOOL_FORMATTER_TYPE_NONE");
  assert.ok(!JSON.stringify(customModels).includes(config.token));
  for (const invalid of [
    "{",
    "null",
    "[]",
    "{}",
    '{"a/b":"m"}',
    '{"a":"gemini-4-neon"}',
    '{"x":"ubiquity/orchestrator"}',
    '{"x":"ubiquity/worker"}',
    '{"x":true}',
  ]) {
    assert.throws(() => readConfig({ ...env, UOS_AGY_MODELS: invalid }));
  }
  assert.throws(() => readConfig({ ...env, UOS_AI_TOKEN: "" }));
});

test("outbound transport has one fixed destination and no incoming credentials", async (t) => {
  const mock = t.mock.method(globalThis, "fetch", async () => Response.json({}));
  await chat(config.token, { model: "provider/flash" }, new AbortController().signal);
  assert.equal(mock.mock.calls.length, 1);
  const [url, init] = mock.mock.calls[0].arguments;
  assert.ok(init);
  assert.equal(url, "https://ai.ubq.fi/v1/chat/completions");
  assert.equal(init.redirect, "error");
  assert.deepEqual(init.headers, { authorization: "Bearer mock-gateway-key", "content-type": "application/json" });
  await assert.rejects(readJson(new Response(new Uint8Array(maxBytes + 1))), /too large/);
});

test("authentication, aliases, request format and unsupported tools fail before inference", async (t) => {
  let calls = 0;
  const post = await setup(t, async () => {
    calls++;
    throw new Error();
  });
  const cases: Record<string, string>[] = [{ "x-goog-api-key": "other" }, { origin: "https://example.org" }];
  for (const headers of cases) {
    assert.equal((await post(path, input, headers)).status, 401);
  }
  assert.equal((await post(path + "?key=other")).status, 404);
  assert.equal((await post(path.replace("flash", "missing"))).status, 404);
  assert.equal((await post(path, "{")).status, 400);
  assert.equal((await post(path, { ...input, model: "override" })).status, 400);
  assert.equal((await post(path, { ...input, tools: [{ googleSearch: {} }] })).status, 400);
  assert.equal(calls, 0);
});

test("streaming tool call and buffered continuation make one request per turn", async (t) => {
  const requests: unknown[] = [];
  const tool = { index: 0, id: "id-1", function: { name: "get", arguments: "{}" } };
  const post = await setup(t, async (token, body) => {
    assert.equal(token, config.token);
    assert.equal(body.model, "provider/flash");
    requests.push(body);
    if (body.stream) {
      const choices = [{ delta: { tool_calls: [tool] }, finish_reason: "tool_calls" }];
      return new Response("data: " + JSON.stringify({ choices }) + "\n\ndata: [DONE]\n\n");
    }
    return Response.json({ choices: [{ message: { content: "Thanks" }, finish_reason: "stop" }] });
  });
  const first = await post(streamPath, { ...input, tools: [{ functionDeclarations: [{ name: "get" }] }] });
  assert.equal(first.headers.get("content-type"), "text/event-stream");
  const wire = await first.text();
  assert.ok(!wire.includes("[DONE]"));
  const turn = JSON.parse(wire.slice(6)).candidates[0].content;
  assert.deepEqual(turn.parts, [{ functionCall: { name: "get", id: "id-1", args: {} } }]);
  const result = { role: "user", parts: [{ functionResponse: { name: "get", id: "id-1", response: { value: 3 } } }] };
  const second = await post(path, { contents: [...input.contents, turn, result] });
  assert.equal((await second.json()).candidates[0].content.parts[0].text, "Thanks");
  assert.equal(requests.length, 2);
  assert.deepEqual((requests[1] as { messages: unknown[] }).messages.at(-1), {
    role: "tool",
    tool_call_id: "id-1",
    content: '{"value":3}',
  });
});

test("provider failures are redacted and an incomplete stream cannot produce a tool call", async (t) => {
  const post = await setup(t, async (_, body) =>
    body.stream
      ? new Response('data: {"choices":[{"delta":{"tool_calls":[{"index":0,"function":{"name":"run"}}]}}]}\n\n')
      : new Response("sensitive failure", { status: 429, headers: { "retry-after": "42" } }),
  );
  const limited = await post();
  assert.equal(limited.status, 429);
  assert.equal(limited.headers.get("retry-after"), "42");
  assert.ok(!(await limited.text()).includes("sensitive"));
  assert.equal((await post(streamPath)).status, 502);
});

test("closing the client cancels an in-flight request", async (t) => {
  const started = Promise.withResolvers<void>();
  const stopped = Promise.withResolvers<void>();
  const post = await setup(
    t,
    (_, __, signal) =>
      new Promise<Response>((_, reject) => {
        signal.addEventListener("abort", () => {
          stopped.resolve();
          reject(signal.reason);
        });
        started.resolve();
      }),
  );
  const client = new AbortController();
  const pending = post(path, input, {}, client.signal);
  await started.promise;
  client.abort();
  await assert.rejects(pending);
  await stopped.promise;
});
