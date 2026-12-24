import { spawn } from "node:child_process";
import { once } from "node:events";
import { parseArgs } from "node:util";
import { startBridge } from "./bridge.ts";
import { InputError } from "./errors.ts";
import { readConfig } from "./gateway.ts";

const usage = "Usage: node agy-ubq.ts [--model alias] [-p prompt]";

export function settings(models: Map<string, string>) {
  const customModels = Object.fromEntries(
    [...models].map(([alias, id]) => [
      alias,
      {
        // The origin comes from GOOGLE_GEMINI_BASE_URL. Keep slash-containing upstream IDs out of the URL.
        modelName: "gemini-api://" + alias,
        label: id + " (Ubiquity)",
        toolFormatterType: "TOOL_FORMATTER_TYPE_NONE",
        modelFeatures: {
          supportsImages: false,
          supportsVideo: false,
          supportsPdf: false,
          supportsAudio: false,
          supportsThinking: true,
          supportsToolCalls: true,
        },
      },
    ]),
  );
  return { modelProvider: "gemini", customModelsConfig: { customModels } };
}

async function launch() {
  const { values } = parseArgs({
    options: {
      model: { type: "string" },
      prompt: { type: "string", short: "p" },
      help: { type: "boolean", short: "h" },
    },
  });
  if (values.help) return console.log(usage);
  const config = readConfig();
  const alias = values.model ?? config.models.keys().next().value;
  if (!alias || !config.models.has(alias)) throw new InputError("Select an alias in UOS_AGY_MODELS.");
  const args = ["--no-server", "--settings", JSON.stringify(settings(config.models)), "--model", alias];
  if (values.prompt !== undefined) args.push("-p", values.prompt);

  const bridge = await startBridge(config);
  try {
    const env = { ...process.env };
    delete env.UOS_AI_TOKEN;
    delete env.UOS_AGY_MODELS;
    env.GEMINI_API_KEY = bridge.key;
    env.GOOGLE_GEMINI_BASE_URL = bridge.origin;
    const child = spawn("agy", args, { env, stdio: "inherit" });
    // The foreground terminal sends Ctrl+C to both processes. Let the CLI handle it.
    process.on("SIGINT", () => {
      if (!process.stdin.isTTY) child.kill("SIGINT");
    });
    process.once("SIGTERM", () => child.kill("SIGTERM"));
    process.once("SIGHUP", () => child.kill("SIGHUP"));
    const [code, signal] = await once(child, "exit");
    process.exitCode = code ?? (signal === "SIGINT" ? 130 : 1);
  } finally {
    bridge.close();
  }
}

if (import.meta.main) {
  try {
    await launch();
  } catch (error) {
    console.error(
      error instanceof InputError ? error.message : "Could not launch Antigravity. Check agy 1.6+ and CLI options.\n" + usage,
    );
    process.exitCode = 1;
  }
}
