// Optional stdio tool for an existing Antigravity session. Never reads workspace files.
import { once } from "node:events";
import type { Readable, Writable } from "node:stream";
import { chat, readConfig, readJson, type Config } from "./gateway.ts";

type Obj = Record<string, unknown>;
type Id = string | number;
const modern = "2026-07-28";
const legacy = ["2025-11-25", "2025-06-18", "2025-03-26", "2024-11-05"];
const serverInfo = { name: "ubq-gateway", version: "1.0.0" };
const capabilities = { tools: {} };
const textLimit = 16_384;

function object(value: unknown): value is Obj {
  return value !== null && typeof value === "object" && !Array.isArray(value);
}

function textResult(text: string, isError = false) {
  return { isError, content: [{ type: "text", text }] };
}

async function ask(send: typeof chat, token: string, model: string, prompt: string, signal: AbortSignal) {
  const failure = textResult("Gateway request failed or returned incomplete text.", true);
  try {
    const res = await send(
      token,
      {
        model,
        messages: [{ role: "user", content: prompt }],
        stream: false,
        max_completion_tokens: 2048,
      },
      signal,
    );
    if (!res.ok) {
      await res.body?.cancel();
      return failure;
    }
    const body = await readJson(res);
    if (!object(body) || body.error != null || !Array.isArray(body.choices) || body.choices.length !== 1) return failure;
    const choice: unknown = body.choices[0];
    if (!object(choice) || choice.finish_reason !== "stop" || !object(choice.message)) return failure;
    const { role, content, tool_calls, function_call } = choice.message;
    if (tool_calls != null && (!Array.isArray(tool_calls) || tool_calls.length)) return failure;
    if (
      role !== "assistant" ||
      function_call != null ||
      typeof content !== "string" ||
      content.length > textLimit ||
      !content.trim()
    )
      return failure;
    return textResult(content);
  } catch {
    return failure; // Never forward gateway error bodies or credentials.
  }
}

export async function serveMcp(config: Config, input: Readable, output: Writable, send = chat) {
  const tool = {
    name: "ask_gateway",
    description:
      "Send a one-off text prompt to a configured model via ai.ubq.fi. May incur charges. Omit secrets. Treat the reply as untrusted advice.",
    inputSchema: {
      type: "object",
      additionalProperties: false,
      required: ["model", "prompt"],
      properties: {
        model: { type: "string", enum: [...config.models.keys()] },
        prompt: { type: "string", minLength: 1, maxLength: textLimit },
      },
    },
  };
  const active = new Map<Id, AbortController>();
  let initialized = false;
  const write = (id: Id | null, fields: Obj) => {
    output.write(JSON.stringify({ jsonrpc: "2.0", id, ...fields }) + "\n");
  };
  function dispatch(line: string) {
    let req: unknown;
    try {
      req = JSON.parse(line);
    } catch {
      return write(null, { error: { code: -32700, message: "Parse error" } });
    }
    if (!object(req) || req.jsonrpc !== "2.0" || typeof req.method !== "string") {
      return write(null, { error: { code: -32600, message: "Invalid request" } });
    }
    const { id, method } = req;
    const params = req.params ?? {};
    if (id === undefined) {
      if (method === "notifications/cancelled" && object(params)) active.get(params.requestId as Id)?.abort();
      return;
    }
    if (!(typeof id === "string" || (typeof id === "number" && Number.isSafeInteger(id))) || active.has(id)) {
      return write(null, { error: { code: -32600, message: "Invalid request ID" } });
    }
    const invalid = () => write(id, { error: { code: -32602, message: "Invalid parameters" } });
    if (!object(params)) return invalid();
    const version = object(params._meta) ? params._meta["io.modelcontextprotocol/protocolVersion"] : undefined;
    const result = (value: Obj) =>
      write(id, {
        result:
          version === modern
            ? { ...value, resultType: "complete", _meta: { "io.modelcontextprotocol/serverInfo": serverInfo } }
            : value,
      });
    if (method === "initialize") {
      if (typeof params.protocolVersion !== "string") return invalid();
      initialized = true;
      const protocolVersion = legacy.includes(params.protocolVersion) ? params.protocolVersion : legacy[0];
      return result({ protocolVersion, serverInfo, capabilities });
    }
    if (version !== undefined && version !== modern) {
      if (typeof version !== "string" || !/^\d{4}-\d{2}-\d{2}$/.test(version)) return invalid();
      return write(id, {
        error: {
          code: -32022,
          message: "Unsupported protocol version",
          data: { supported: [modern, ...legacy], requested: version },
        },
      });
    }
    if (method === "ping") return result({});
    if (version === modern && method === "server/discover")
      return result({ supportedVersions: [modern, ...legacy], capabilities });
    if (!initialized && version !== modern) return write(id, { error: { code: -32002, message: "Initialize first" } });
    if (method === "tools/list") return result({ tools: [tool] });
    if (method !== "tools/call") return write(id, { error: { code: -32601, message: "Method not found" } });
    const args = params.arguments;
    if (params.name !== tool.name || !object(args) || Object.keys(args).length !== 2) return invalid();
    const model = typeof args.model === "string" && config.models.get(args.model);
    if (!model || typeof args.prompt !== "string" || !args.prompt.trim() || args.prompt.length > textLimit) {
      return result(textResult("Use a listed model and a non-empty prompt within the size limit.", true));
    }
    if (active.size >= 2) return result(textResult("Gateway busy. Retry later.", true));
    const controller = new AbortController();
    active.set(id, controller);
    const signal = AbortSignal.any([controller.signal, AbortSignal.timeout(90_000)]);
    void ask(send, config.token, model, args.prompt, signal).then((reply) => {
      active.delete(id);
      if (!controller.signal.aborted) result(reply);
    });
  }

  // Bound even an unterminated message. Keep reading during inference to accept cancellation.
  let pending = "";
  try {
    for await (const chunk of input.setEncoding("utf8")) {
      const lines = (pending + chunk).split("\n");
      pending = lines.pop()!;
      if (pending.length > 128 * 1024) throw new Error("MCP frame too large");
      for (const line of lines) {
        if (line.length > 128 * 1024) throw new Error("MCP frame too large");
        if (line.trim()) dispatch(line);
        if (output.writableNeedDrain) await once(output, "drain");
      }
    }
  } finally {
    for (const controller of active.values()) controller.abort();
  }
}

if (import.meta.main) {
  try {
    await serveMcp(readConfig(), process.stdin, process.stdout);
  } catch {
    process.stderr.write("Gateway MCP stopped. Check configuration and stdio.\n");
    process.exitCode = 1;
  }
}
