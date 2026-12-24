import { InputError } from "./errors.ts";

export type Config = { token: string; models: Map<string, string> };

export function readConfig(env: NodeJS.ProcessEnv = process.env): Config {
  const token = env.UOS_AI_TOKEN;
  if (!token || !/^[\x21-\x7e]+$/.test(token)) throw new InputError("Set UOS_AI_TOKEN to an approved gateway key.");
  let raw: unknown;
  try {
    raw = JSON.parse(env.UOS_AGY_MODELS ?? "{}");
  } catch {
    throw new InputError("UOS_AGY_MODELS must be a JSON object.");
  }
  const entries = raw && typeof raw === "object" && !Array.isArray(raw) ? Object.entries(raw) : [];
  if (!entries.length || entries.length > 32) throw new InputError("Set UOS_AGY_MODELS to 1–32 alias/model pairs.");
  const models = new Map<string, string>();
  for (const [alias, id] of entries) {
    if (!/^[a-z][a-z0-9_-]{0,47}$/.test(alias) || typeof id !== "string" || !/^[\w~.\/:+-]{1,200}$/.test(id)) {
      throw new InputError("Use short lowercase aliases and exact gateway model IDs.");
    }
    // Explicit targets only. Avoid the existing Gemini subscription and automatic model selection.
    if (/gemini|^ubiquity\/(worker|orchestrator)$/i.test(id)) {
      throw new InputError("Select individual non-Gemini models for this client.");
    }
    models.set(alias, id);
  }
  return { token, models };
}

// Only this process authenticates to the gateway. Never reuse incoming headers, query strings or URLs.
export function chat(token: string, body: Record<string, unknown>, signal: AbortSignal): Promise<Response> {
  return fetch("https://ai.ubq.fi/v1/chat/completions", {
    method: "POST",
    redirect: "error",
    headers: { authorization: "Bearer " + token, "content-type": "application/json" },
    body: JSON.stringify(body),
    signal,
  });
}

export const maxBytes = 16 * 1024 * 1024;

export async function readJson(response: Response): Promise<unknown> {
  if (!response.body) throw new Error("Empty gateway response.");
  let size = 0;
  const chunks: Uint8Array[] = [];
  for await (const chunk of response.body) {
    size += chunk.byteLength;
    if (size > maxBytes) throw new Error("Gateway response too large.");
    chunks.push(chunk);
  }
  return JSON.parse(Buffer.concat(chunks).toString("utf8"));
}
