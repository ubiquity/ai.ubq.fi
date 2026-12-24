import assert from "node:assert/strict";
import { createInterface } from "node:readline";
import { PassThrough } from "node:stream";
import { test, type TestContext } from "node:test";
import { serveMcp } from "./mcp.ts";

const config = { token: "test-only", models: new Map([["review", "example/provider-model"]]) };
const init = { protocolVersion: "2025-06-18", capabilities: {}, clientInfo: { name: "test", version: "1" } };
const call = { name: "ask_gateway", arguments: { model: "review", prompt: "Review this." } };

function session(t: TestContext, mock: NonNullable<Parameters<typeof serveMcp>[3]>) {
  const input = new PassThrough();
  const output = new PassThrough();
  const lines = createInterface({ input: output })[Symbol.asyncIterator]();
  const done = serveMcp(config, input, output, mock);
  t.after(async () => {
    input.end();
    await done;
    output.end();
  });
  function send(id: number | undefined, method: string, params = {}) {
    input.write(JSON.stringify({ jsonrpc: "2.0", id, method, params }) + "\n");
  }
  async function read() {
    const line = (await lines.next()).value;
    assert.ok(typeof line === "string");
    assert.ok(!line.includes(config.token));
    return JSON.parse(line);
  }
  return { input, read, send };
}

test("legacy handshake, list and one approved text-only turn", async (t) => {
  const requests: unknown[] = [];
  const { read, send } = session(t, async (token, body) => {
    requests.push({ token, body });
    return Response.json({
      choices: [
        {
          finish_reason: "stop",
          message: {
            role: "assistant",
            content: "Looks good.",
            reasoning_content: "ignored",
          },
        },
      ],
    });
  });
  send(0, "initialize", init);
  send(undefined, "notifications/initialized");
  send(1, "tools/list");
  send(2, "tools/call", call);
  assert.equal((await read()).result.protocolVersion, init.protocolVersion);
  const [tool] = (await read()).result.tools;
  assert.equal(tool.name, call.name);
  assert.deepEqual(tool.inputSchema.properties.model.enum, ["review"]);
  assert.deepEqual(await read(), {
    jsonrpc: "2.0",
    id: 2,
    result: { isError: false, content: [{ type: "text", text: "Looks good." }] },
  });
  assert.deepEqual(requests, [
    {
      token: config.token,
      body: {
        model: config.models.get("review"),
        messages: [{ role: "user", content: call.arguments.prompt }],
        stream: false,
        max_completion_tokens: 2048,
      },
    },
  ]);
});

test("invalid requests cannot start inference or pass other provider options", async (t) => {
  let count = 0;
  const { send, read, input } = session(t, async () => {
    count++;
    throw new Error();
  });
  input.write("{broken\n");
  assert.equal((await read()).error.code, -32700);
  send(1, "tools/call", call);
  assert.equal((await read()).error.code, -32002);
  send(2, "initialize", { ...init, protocolVersion: "2099-01-01" });
  assert.equal((await read()).result.protocolVersion, "2025-11-25");
  let id = 2;
  for (const change of [{ model: "other" }, { prompt: "" }, { prompt: "x".repeat(16_385) }, { tools: [] }]) {
    send(++id, "tools/call", { ...call, arguments: { ...call.arguments, ...change } });
    const reply = await read();
    assert.ok(reply.error || reply.result.isError);
  }
  assert.equal(count, 0);
});

test("modern discovery and errors never include upstream data", async (t) => {
  const _meta = { "io.modelcontextprotocol/protocolVersion": "2026-07-28", "io.modelcontextprotocol/clientCapabilities": {} };
  const failures = [
    new Response(config.token, { status: 403 }),
    new Response("bad-json-" + config.token),
    Response.json({ choices: [{ finish_reason: "length", message: { role: "assistant", content: config.token } }] }),
  ];
  const { read, send } = session(t, async () => {
    const response = failures.shift();
    if (!response) throw new Error(config.token);
    return response;
  });
  send(1, "server/discover", { _meta });
  assert.equal((await read()).result.supportedVersions[0], "2026-07-28");
  for (let id = 2; id <= 5; id++) {
    send(id, "tools/call", { ...call, _meta });
    const { result } = await read();
    assert.equal(result.resultType, "complete");
    assert.equal(result.isError, true);
  }
});

test("cancellation interrupts inference and leaves stdio available for ping", async (t) => {
  const aborted: string[] = [];
  const { send, read } = session(
    t,
    (_token, _body, signal) =>
      new Promise<Response>((_, reject) => {
        signal.addEventListener(
          "abort",
          () => {
            aborted.push("aborted");
            reject(new Error());
          },
          { once: true },
        );
      }),
  );
  send(1, "initialize", init);
  await read();
  send(2, "tools/call", call);
  send(undefined, "notifications/cancelled", { requestId: 2 });
  send(3, "ping");
  assert.equal((await read()).id, 3);
  assert.deepEqual(aborted, ["aborted"]);
  send(4, "ping");
  assert.equal((await read()).id, 4);
});
