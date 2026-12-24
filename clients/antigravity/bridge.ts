import { randomBytes } from "node:crypto";
import { once } from "node:events";
import { createServer, type IncomingMessage, type ServerResponse } from "node:http";
import { InputError } from "./errors.ts";
import { chat, maxBytes, readJson, type Config } from "./gateway.ts";
import { toChat } from "./request.ts";
import { streamGemini, toGemini } from "./response.ts";

function fail(res: ServerResponse, code: number, message: string) {
  // A partial stream must never look like a clean finish, especially during tool calls.
  if (res.headersSent || res.destroyed) return res.destroy();
  const names: Record<number, string> = {
    400: "INVALID_ARGUMENT",
    401: "UNAUTHENTICATED",
    403: "PERMISSION_DENIED",
    404: "NOT_FOUND",
    413: "RESOURCE_EXHAUSTED",
    429: "RESOURCE_EXHAUSTED",
    503: "UNAVAILABLE",
    504: "DEADLINE_EXCEEDED",
  };
  res.writeHead(code, { "content-type": "application/json", connection: "close" });
  res.end(JSON.stringify({ error: { code, status: names[code] ?? "INTERNAL", message } }));
}

async function generate(req: IncomingMessage, res: ServerResponse, config: Config, key: string, send: typeof chat) {
  if (req.headers.origin || req.headers.host !== "127.0.0.1:" + req.socket.localPort || req.headers["x-goog-api-key"] !== key) {
    return fail(res, 401, "Local authentication required.");
  }
  const match = /^\/v1beta\/models\/([a-z0-9_-]+):(generateContent|streamGenerateContent)(\?alt=sse)?$/.exec(req.url ?? "");
  const model = match && config.models.get(match[1]);
  if (req.method !== "POST" || !match || !model) return fail(res, 404, "Unknown model or method.");
  const stream = match[2] === "streamGenerateContent";
  if ((!stream && match[3]) || !/^application\/json(?:;|$)/i.test(req.headers["content-type"] ?? "")) {
    return fail(res, 400, "Expected a JSON generation request.");
  }

  const chunks: Buffer[] = [];
  let size = 0;
  for await (const chunk of req.iterator({ destroyOnReturn: false })) {
    size += chunk.length;
    if (size > maxBytes) return fail(res, 413, "Request too large.");
    chunks.push(chunk);
  }
  let input: unknown;
  try {
    input = JSON.parse(new TextDecoder("utf-8", { fatal: true }).decode(Buffer.concat(chunks)));
  } catch {
    return fail(res, 400, "Invalid JSON.");
  }
  const body = toChat(input, model, stream);
  if (res.destroyed) return;
  const disconnected = new AbortController();
  const timeout = AbortSignal.timeout(10 * 60_000);
  const signal = AbortSignal.any([disconnected.signal, timeout]);
  res.once("close", () => disconnected.abort());
  try {
    const upstream = await send(config.token, body, signal);
    if (!upstream.ok) {
      await upstream.body?.cancel();
      const retry = upstream.headers.get("retry-after");
      if (retry && /^\d+$/.test(retry)) res.setHeader("retry-after", retry);
      return fail(res, upstream.status >= 400 ? upstream.status : 502, "Gateway request failed.");
    }
    if (!stream) {
      const response = toGemini(await readJson(upstream));
      res.setHeader("content-type", "application/json");
      res.end(JSON.stringify(response));
      return;
    }
    if (!upstream.body) return fail(res, 502, "Empty gateway stream.");
    res.setHeader("content-type", "text/event-stream");
    res.setHeader("cache-control", "no-store");
    for await (const event of streamGemini(upstream.body)) {
      if (!res.write("data: " + JSON.stringify(event) + "\n\n")) await once(res, "drain", { signal });
    }
    res.end();
  } catch {
    if (timeout.aborted) return fail(res, 504, "Gateway deadline exceeded.");
    fail(res, 502, "Gateway response failed.");
  } finally {
    disconnected.abort();
  }
}

export async function startBridge(config: Config, send = chat) {
  const key = randomBytes(32).toString("hex");
  const server = createServer({ requestTimeout: 30_000 }, (req, res) => {
    generate(req, res, config, key, send).catch((error) => {
      if (error instanceof InputError) fail(res, 400, error.message);
      else fail(res, 500, "Request processing failed.");
    });
  });
  server.listen(0, "127.0.0.1");
  await once(server, "listening");
  const address = server.address();
  if (!address || typeof address === "string") throw new Error("Could not bind to loopback.");
  return {
    origin: "http://127.0.0.1:" + address.port,
    key,
    close() {
      server.close();
      server.closeAllConnections();
    },
  };
}
