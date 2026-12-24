// Optional integration check. Run in an isolated, loopback-only Linux fixture.
// Inject a deterministic backend. The real CLI reads one synthetic file in a fresh workspace.
import assert from "node:assert/strict";
import { execFile } from "node:child_process";
import { mkdir, mkdtemp, rm, writeFile } from "node:fs/promises";
import { tmpdir } from "node:os";
import { join } from "node:path";
import { promisify } from "node:util";
import { settings } from "./agy-ubq.ts";
import { startBridge } from "./bridge.ts";

const config = { token: "fixture", models: new Map([["flash", "provider/fixture"]]) };
const root = await mkdtemp(join(tmpdir(), "ubq-agy-"));
const fixture = join(root, "example.txt");
const seen: Record<string, unknown>[] = [];
const bridge = await startBridge(config, async (_, body) => {
  seen.push(body);
  const tool = {
    index: 0,
    id: "example",
    type: "function",
    function: { name: "read_file", arguments: JSON.stringify({ Path: fixture }) },
  };
  const delta = seen.length === 1 ? { tool_calls: [tool] } : { content: "LOOPBACK_OK" };
  const choices = [
    { index: 0, delta: { role: "assistant", ...delta }, finish_reason: seen.length === 1 ? "tool_calls" : "stop" },
  ];
  return new Response("data: " + JSON.stringify({ choices }) + "\n\ndata: [DONE]\n\n", {
    headers: { "content-type": "text/event-stream" },
  });
});

try {
  const home = join(root, "home");
  await mkdir(home);
  await writeFile(fixture, "fresh-fixture-204");
  const args = [
    "--no-server",
    "--settings",
    JSON.stringify(settings(config.models)),
    "--model",
    "flash",
    "-p",
    "Read example.txt and report success.",
  ];
  const { stdout } = await promisify(execFile)("agy", args, {
    cwd: root,
    timeout: 30_000,
    killSignal: "SIGKILL",
    env: {
      HOME: home,
      TMPDIR: tmpdir(),
      PATH: process.env.PATH,
      GEMINI_API_KEY: bridge.key,
      GOOGLE_GEMINI_BASE_URL: bridge.origin,
    },
  });
  assert.equal(stdout.trim(), "LOOPBACK_OK");
  assert.equal(seen.length, 2);
  assert.ok(seen.every((body) => body.model === "provider/fixture" && body.stream === true));
  assert.ok(Array.isArray(seen[0].tools) && seen[0].tools.some((tool) => tool.function.name === "read_file"));
  const messages = seen[1].messages as { role: string; content: string; tool_call_id?: string }[];
  const result = messages.at(-1)!;
  assert.equal(result.role, "tool");
  assert.match(result.content, /fresh-fixture-204/);
  console.log("Stock agy completed a two-request read_file round trip with a mock gateway.");
} finally {
  bridge.close();
  await rm(root, { recursive: true, force: true });
}
