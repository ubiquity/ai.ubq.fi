// Both response formats use one candidate. Only complete tool calls may reach the client.
type Obj = Record<string, unknown>;
type Call = { id: string; name: string; args: string };

function invalid(): never {
  throw new Error("Invalid or incomplete Chat Completions response");
}

function object(value: unknown): Obj {
  if (!value || typeof value !== "object" || Array.isArray(value)) invalid();
  return value as Obj;
}

function parseObject(text: string): Obj {
  try {
    return object(JSON.parse(text));
  } catch {
    // Native JSON errors can include snippets of upstream data.
    invalid();
  }
}

function fragment(value: unknown): string {
  if (value == null) return "";
  if (typeof value !== "string") invalid();
  return value;
}

function count(value: unknown): number {
  if (typeof value !== "number" || !Number.isSafeInteger(value) || value < 0) invalid();
  return value;
}

function usageMetadata(raw: Obj): Obj {
  const cached = object(raw.prompt_tokens_details ?? {}).cached_tokens;
  const thoughts = object(raw.completion_tokens_details ?? {}).reasoning_tokens;
  const output = count(raw.completion_tokens);
  const reasoning = count(thoughts ?? 0);
  if (reasoning > output) invalid();
  return {
    promptTokenCount: count(raw.prompt_tokens),
    candidatesTokenCount: output - reasoning,
    totalTokenCount: count(raw.total_tokens),
    ...(cached != null && { cachedContentTokenCount: count(cached) }),
    ...(thoughts != null && { thoughtsTokenCount: reasoning }),
  };
}

function candidate(parts: Obj[], finishReason?: string): Obj {
  return {
    candidates: [{ index: 0, content: { role: "model", parts }, ...(finishReason && { finishReason }) }],
  };
}

class Reply {
  calls = new Map<number, Call>();
  remaining = 4 * 1024 * 1024; // Aggregate UTF-16 units retained across all tool deltas.
  hasText = false;
  reason = "";
  usage?: Obj;

  addCall(value: unknown, position: number, streaming: boolean) {
    const tool = object(value);
    const index = streaming ? count(tool.index) : position;
    if (index >= 128 || (tool.type != null && tool.type !== "function")) invalid();
    const fn = object(tool.function);
    const call = this.calls.get(index) ?? { id: "", name: "", args: "" };
    const id = fragment(tool.id);
    const name = fragment(fn.name);
    const args = fragment(fn.arguments);
    this.remaining -= id.length + name.length + args.length;
    if (this.remaining < 0) invalid();
    call.id += id;
    call.name += name;
    call.args += args;
    this.calls.set(index, call);
  }

  read(chat: Obj, streaming: boolean): Obj[] {
    if (chat.error != null || !Array.isArray(chat.choices)) invalid();
    if (chat.usage != null) this.usage = usageMetadata(object(chat.usage));
    if (streaming && !chat.choices.length && chat.usage != null) return [];
    if (chat.choices.length !== 1 || this.reason) invalid();
    const choice = object(chat.choices[0]);
    if ((choice.index ?? 0) !== 0) invalid();
    this.reason = fragment(choice.finish_reason);
    const message = object(streaming ? (choice.delta ?? {}) : choice.message);
    if ((message.role ?? "assistant") !== "assistant" || message.function_call != null) invalid();
    if (message.tool_calls != null) {
      if (!Array.isArray(message.tool_calls)) invalid();
      message.tool_calls.forEach((tool, position) => this.addCall(tool, position, streaming));
    }
    // Never project internal reasoning fields onto user-visible text.
    const text = fragment(message.content) + fragment(message.refusal);
    if (text) this.hasText = true;
    return text ? [{ text }] : [];
  }

  finish(parts: Obj[]): Obj {
    let reason: string;
    switch (this.reason) {
      case "stop":
        if (this.calls.size || !this.hasText) invalid();
        reason = "STOP";
        break;
      case "tool_calls": {
        if (!this.calls.size) invalid();
        const ids = new Set<string>();
        for (let i = 0; i < this.calls.size; i++) {
          const call = this.calls.get(i);
          if (!call || !call.id.trim() || ids.has(call.id) || !call.name.trim()) invalid();
          ids.add(call.id);
          parts.push({ functionCall: { id: call.id, name: call.name, args: parseObject(call.args) } });
        }
        reason = "STOP";
        break;
      }
      // Discard any pending tool calls on filtered or token-limited turns.
      case "length":
        reason = "MAX_TOKENS";
        break;
      case "content_filter":
        reason = "SAFETY";
        break;
      default:
        invalid();
    }
    return { ...candidate(parts, reason), ...(this.usage && { usageMetadata: this.usage }) };
  }
}

export function toGemini(chat: unknown): Obj {
  const reply = new Reply();
  return reply.finish(reply.read(object(chat), false));
}

// Split on SSE lines, independent of network and UTF-8 boundaries. Bound each
// event, including unterminated lines, without buffering the whole completion.
async function* events(stream: ReadableStream<Uint8Array>) {
  const limit = 2 * 1024 * 1024;
  let line = "";
  let data = "";
  let afterCR = false;
  const decoder = new TextDecoder("utf-8", { fatal: true });
  for await (const bytes of stream) {
    const chunk = decoder.decode(bytes, { stream: true });
    if (!chunk) continue;
    let start = afterCR && chunk.startsWith("\n") ? 1 : 0;
    afterCR = chunk.endsWith("\r");
    for (const end of chunk.matchAll(/\r\n?|\n/g)) {
      if (end.index < start) continue;
      line += chunk.slice(start, end.index);
      start = end.index + end[0].length;
      if (line.length + data.length > limit) invalid();
      if (!line) {
        if (data) yield data.slice(0, -1);
        data = "";
      } else if (line.startsWith("data:") || line === "data") {
        data += line.slice(line.startsWith("data: ") ? 6 : 5) + "\n";
      }
      line = "";
    }
    line += chunk.slice(start);
    if (line.length + data.length > limit) invalid();
  }
}

export async function* streamGemini(stream: ReadableStream<Uint8Array>): AsyncGenerator<Obj> {
  const reply = new Reply();
  for await (const data of events(stream)) {
    if (data === "[DONE]") {
      // Usage can follow finish_reason, and a disconnect before [DONE] is a failure.
      yield reply.finish([]);
      return;
    }
    const parts = reply.read(parseObject(data), true);
    if (parts.length) yield candidate(parts);
  }
  invalid();
}
