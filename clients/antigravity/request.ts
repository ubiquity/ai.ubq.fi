import { InputError } from "./errors.ts";

type Obj = Record<string, unknown>;

function check(ok: unknown, message: string): asserts ok {
  if (!ok) throw new InputError(message);
}

function object(value: unknown): Obj {
  check(value && typeof value === "object" && !Array.isArray(value), "Expected an object");
  return value as Obj;
}

function list(value: unknown): unknown[] {
  check(Array.isArray(value), "Expected an array");
  return value;
}

function identifier(value: unknown): string {
  check(typeof value === "string" && value.trim(), "Missing identifier");
  return value;
}

// Normalize protobuf spellings only on protocol objects. Preserve user data,
// argument names and JSON Schema property names, including properties named "type".
function fields(value: unknown, allowed: string[]): Obj {
  const result: Obj = Object.create(null);
  for (const [key, item] of Object.entries(object(value))) {
    const field = key.replace(/_([a-z])/g, (_, c: string) => c.toUpperCase());
    check(allowed.includes(field) && !(field in result), "Unsupported or duplicate Gemini field");
    result[field] = item;
  }
  return result;
}

function messages(body: Obj): Obj[] {
  const out: Obj[] = [];
  if (body.systemInstruction !== undefined) {
    const parts = list(fields(body.systemInstruction, ["role", "parts"]).parts);
    check(parts.length, "Empty system instruction");
    const text = parts.map((part) => {
      const { text } = fields(part, ["text"]);
      check(typeof text === "string", "Expected system instruction text");
      return text;
    });
    out.push({ role: "system", content: text.join("\n") });
  }

  const turns = list(body.contents);
  check(turns.length, "Missing contents");
  const pending = new Map<string, string>();
  const used = new Set<string>();
  for (const turn of turns) {
    const { role = "user", parts } = fields(turn, ["role", "parts"]);
    check(role === "user" || role === "model" || role === "function", "Unsupported role");
    const texts: string[] = [];
    const calls: Obj[] = [];
    const partsList = list(parts);
    check(partsList.length, "Empty turn");
    for (const raw of partsList) {
      const part = fields(raw, ["text", "functionCall", "functionResponse", "thoughtSignature", "thought"]);
      check(["text", "functionCall", "functionResponse"].filter((key) => key in part).length === 1, "Invalid part");
      if ("functionResponse" in part) {
        check(!calls.length && !texts.length, "Unexpected function response");
        const result = fields(part.functionResponse, ["name", "id", "response"]);
        const name = identifier(result.name);
        // Gemini can omit IDs. Pair same-name calls in declaration order in that case.
        const id = result.id === undefined ? [...pending].find(([, fn]) => fn === name)?.[0] : identifier(result.id);
        check(id && pending.get(id) === name, "Unmatched function response");
        pending.delete(id);
        out.push({ role: "tool", tool_call_id: id, content: JSON.stringify(object(result.response)) });
      } else if ("functionCall" in part) {
        check(role === "model" && pending.size === calls.length && pending.size < 128, "Unexpected function call");
        const call = fields(part.functionCall, ["name", "id", "args"]);
        const id = call.id === undefined ? `call_agy_${used.size}` : identifier(call.id);
        const name = identifier(call.name);
        check(!used.has(id), "Duplicate function call ID");
        used.add(id);
        pending.set(id, name);
        const args = call.args === undefined ? {} : object(call.args);
        calls.push({ id, type: "function", function: { name, arguments: JSON.stringify(args) } });
      } else {
        check(typeof part.text === "string" && role !== "function" && pending.size === calls.length, "Unexpected text");
        // Never turn model thought annotations into visible assistant messages.
        if (part.thought !== true) texts.push(part.text);
      }
    }
    if (calls.length || texts.length) {
      const message: Obj = { role: role === "model" ? "assistant" : "user", content: texts.length ? texts.join("") : null };
      if (calls.length) message.tool_calls = calls;
      out.push(message);
    }
  }
  check(!pending.size, "Missing function response");
  check(
    out.some((message) => message.role !== "system"),
    "Missing message content",
  );
  return out;
}

// Gemini Schema uses uppercase enum tags and string-encoded int64 constraints.
// parametersJsonSchema and responseJsonSchema already use JSON Schema.
function schema(value: unknown, depth = 0): Obj {
  check(depth < 64, "Schema too deep");
  const { nullable, propertyOrdering, ...result } = object(value);
  if (result.type !== undefined) {
    check(typeof result.type === "string", "Invalid schema type");
    result.type = result.type.toLowerCase();
  }
  if (result.properties !== undefined) {
    result.properties = Object.fromEntries(
      Object.entries(object(result.properties)).map(([key, spec]) => [key, schema(spec, depth + 1)]),
    );
  }
  if (result.items !== undefined) result.items = schema(result.items, depth + 1);
  if (result.anyOf !== undefined) result.anyOf = list(result.anyOf).map((item) => schema(item, depth + 1));
  for (const key of ["minItems", "maxItems", "minLength", "maxLength", "minProperties", "maxProperties"]) {
    if (typeof result[key] === "string") {
      check(/^\d+$/.test(result[key]) && Number.isSafeInteger(Number(result[key])), "Invalid schema limit");
      result[key] = Number(result[key]);
    }
  }
  return nullable ? { anyOf: [result, { type: "null" }] } : result;
}

function tools(body: Obj, chat: Obj) {
  const functions = new Map<string, Obj>();
  for (const raw of list(body.tools ?? [])) {
    const tool = fields(raw, ["functionDeclarations"]);
    for (const entry of list(tool.functionDeclarations)) {
      const fn = fields(entry, ["name", "description", "parameters", "parametersJsonSchema"]);
      const name = identifier(fn.name);
      check(!functions.has(name), "Duplicate function name");
      check(!("parameters" in fn && "parametersJsonSchema" in fn), "Conflicting function schemas");
      const parameters =
        "parameters" in fn
          ? schema(fn.parameters)
          : "parametersJsonSchema" in fn
            ? object(fn.parametersJsonSchema)
            : { type: "object", properties: {} };
      const definition: Obj = { name, parameters };
      if ("description" in fn) {
        check(typeof fn.description === "string", "Invalid function description");
        definition.description = fn.description;
      }
      functions.set(name, { type: "function", function: definition });
    }
  }
  const config = fields(body.toolConfig ?? {}, ["functionCallingConfig"]);
  const { mode = "AUTO", allowedFunctionNames } = fields(config.functionCallingConfig ?? {}, ["mode", "allowedFunctionNames"]);
  check(mode === "AUTO" || mode === "NONE" || mode === "ANY", "Unsupported function calling mode");
  const allowed = list(allowedFunctionNames ?? []).map(identifier);
  check(
    !allowed.length ||
      (mode === "ANY" && allowed.length === new Set(allowed).size && allowed.every((name) => functions.has(name))),
    "Invalid allowed functions",
  );
  if (mode === "NONE") return; // Some reasoning models reject tool_choice: none.
  if (mode === "ANY") {
    check(functions.size, "No functions available");
    chat.tool_choice = "required";
  }
  if (functions.size) chat.tools = allowed.length ? allowed.map((name) => functions.get(name)) : [...functions.values()];
}

function generation(raw: unknown, chat: Obj) {
  const names = {
    temperature: "temperature",
    topP: "top_p",
    maxOutputTokens: "max_completion_tokens",
    seed: "seed",
    presencePenalty: "presence_penalty",
    frequencyPenalty: "frequency_penalty",
  };
  const cfg = fields(raw, [
    ...Object.keys(names),
    "candidateCount",
    "stopSequences",
    "thinkingConfig",
    "responseMimeType",
    "responseSchema",
    "responseJsonSchema",
    "responseModalities",
  ]);
  check(cfg.candidateCount === undefined || cfg.candidateCount === 1, "Only one candidate is supported");
  for (const [name, key] of Object.entries(names)) {
    if (!(name in cfg)) continue;
    check(Number.isFinite(cfg[name]), "Invalid generation parameter");
    chat[key] = cfg[name];
  }
  if ("maxOutputTokens" in cfg) {
    check(Number.isSafeInteger(cfg.maxOutputTokens) && Number(cfg.maxOutputTokens) > 0, "Invalid output token cap");
  }
  if ("stopSequences" in cfg) {
    const stops = list(cfg.stopSequences);
    check(
      stops.every((s) => typeof s === "string"),
      "Invalid stop sequence",
    );
    if (stops.length) chat.stop = stops;
  }
  if ("responseModalities" in cfg)
    check(
      list(cfg.responseModalities).every((m) => m === "TEXT"),
      "Only text output is supported",
    );
  const mime = cfg.responseMimeType ?? "text/plain";
  const hasSchema = "responseSchema" in cfg || "responseJsonSchema" in cfg;
  if (mime === "application/json") {
    check(!("responseSchema" in cfg && "responseJsonSchema" in cfg), "Conflicting response schemas");
    chat.response_format = hasSchema
      ? {
          type: "json_schema",
          json_schema: {
            name: "response",
            schema: "responseSchema" in cfg ? schema(cfg.responseSchema) : object(cfg.responseJsonSchema),
          },
        }
      : { type: "json_object" };
  } else check(mime === "text/plain" && !hasSchema, "Unsupported response format");

  const thinking = fields(cfg.thinkingConfig ?? {}, ["includeThoughts", "thinkingLevel", "thinkingBudget"]);
  if ("thinkingLevel" in thinking) {
    check(!("thinkingBudget" in thinking), "Conflicting thinking options");
    const level = identifier(thinking.thinkingLevel).toLowerCase();
    check(["none", "minimal", "low", "medium", "high", "xhigh", "max", "ultra"].includes(level), "Invalid thinking level");
    chat.reasoning_effort = level;
  } else if ("thinkingBudget" in thinking) {
    const budget = thinking.thinkingBudget;
    check(typeof budget === "number" && Number.isSafeInteger(budget) && budget >= -1, "Invalid thinking budget");
    // Use Antigravity's OpenAI wire thresholds for positive budgets. Preserve a
    // request to disable thinking (0) and leave dynamic allocation (-1) unset.
    if (budget === 0) chat.reasoning_effort = "none";
    if (budget > 0)
      chat.reasoning_effort = budget <= 512 ? "minimal" : budget <= 1024 ? "low" : budget <= 8192 ? "medium" : "high";
  }
}

export function toChat(body: unknown, model: string, stream: boolean): Obj {
  const request = fields(body, ["contents", "systemInstruction", "tools", "toolConfig", "generationConfig"]);
  const chat: Obj = { model, messages: messages(request), stream };
  if (stream) chat.stream_options = { include_usage: true };
  tools(request, chat);
  generation(request.generationConfig ?? {}, chat);
  return chat;
}
