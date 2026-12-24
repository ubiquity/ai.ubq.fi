# Antigravity clients

These optional clients run on your workstation with Node.js 24.12+ and the stock Antigravity CLI (`agy` 1.6+).
They use the existing [Chat Completions API](../../static/docs/llms-agents.md#chat-completions).
The native gateway build, server routes, deployment and Google account settings stay unchanged.

| Goal | Client | What leaves your machine for ai.ubq.fi |
| --- | --- | --- |
| Run a coding session with a gateway model | `agy-ubq.ts` | The agent's system instructions, messages, tool definitions and tool results |
| Ask another model for advice from a normal Antigravity session | `mcp.ts` | The text supplied to each `ask_gateway` call |

Both paths can incur provider charges. Use authorized providers and a scoped gateway key. Keep tool approvals enabled
and review what the agent is sending. Only use Antigravity when authorized. Neither client reads or exports
Antigravity OAuth credentials. See Google's [terms, section 6](https://antigravity.google/terms/).

## Choose the models

Supply `UOS_AI_TOKEN` through your existing secret manager. Keep credentials out of terminal history, model settings
and MCP configuration. Check [the current catalog](https://ai.ubq.fi/v1/models) for exact Chat Completions model IDs
available to your key. For example, if both IDs are available, set:

```sh
export UOS_AGY_MODELS='{"flash":"deepseek-flash","review":"gpt-5.5"}'
```

Add entries for other models with their exact IDs, including any provider prefix. Use short, unique lowercase aliases
starting with a letter and containing only letters, digits, underscores or hyphens. The clients only accept the listed
aliases and reject Gemini IDs and the gateway's automatic worker and orchestrator routes. Gateway-side key and provider
policies still apply. The local list cannot control downstream provider fallbacks.

## Run a gateway model as the primary agent

In the repository where you want the agent to work, point Node at the absolute path to this checkout.

```sh
node /path/to/ai.ubq.fi/clients/antigravity/agy-ubq.ts --model flash
node /path/to/ai.ubq.fi/clients/antigravity/agy-ubq.ts --model review -p "Summarize the diff."
```

The launcher defaults to the first alias. Select a Ubiquity entry in `/model` to switch. Other built-in entries
may still appear and will fail locally unless listed. Exit the session to close the adapter. Start plain `agy`
to return to your normal sign-in and model list.

The launcher starts a listener on an OS-assigned `127.0.0.1` port. It supplies a random per-session key and a local
base URL to the CLI, removes `UOS_AI_TOKEN` from the child environment and uses `--no-server` with per-run
[`--settings`](https://antigravity.google/docs/cli/reference/). The adapter accepts JSON POSTs to
`/v1beta/models/{alias}:generateContent` or `:streamGenerateContent?alt=sse` and sends one authenticated request
per turn to `https://ai.ubq.fi/v1/chat/completions`. Only the adapter uses the gateway key. There is no public listener
or shared proxy. The local key authorizes the configured models for the lifetime of the session.

- Supports a single text candidate, function declarations, calls and results, streamed text, usage when present,
  and model-specific reasoning levels. Tool arguments are emitted only after a successful, complete stream.
- Media, Google-hosted tools, cached content and unsupported request fields fail locally. Reasoning text and
  thought signatures are omitted. Sampling controls and structured output depend on the selected provider.
- Requests and buffered replies are limited to 16 MiB each. The inference deadline is ten minutes.
  If a model rejects the CLI's output allowance or reasoning setting, check the provider limits and select another model.
- Antigravity's own telemetry and tool execution preferences still apply. Check `/config` before sending private code.

## Keep Gemini as the primary agent

Register a local [stdio MCP server](https://antigravity.google/docs/mcp/) for normal signed-in sessions.
For example, from a shell with both variables exported:

```sh
agy mcp add ubq -- "$(command -v node)" /path/to/ai.ubq.fi/clients/antigravity/mcp.ts
agy
```

Check `/mcp` for `ubq`, then ask the agent to call `ask_gateway` with a model alias and a text prompt.
For example, `{"model":"review","prompt":"Review this proposed change for edge cases: …"}`.
The tool has no file or command access of its own. It sends one prompt, limited to 16,384 UTF-16 code units,
with a 2,048-token completion cap, a 90-second deadline and at most two concurrent calls.

The server needs the two environment variables each time it starts. In a shared shell the parent and its child
processes can also inherit them. For tighter isolation register a local wrapper that obtains the key from your
secret manager just for the MCP process. Remove the registration with `agy mcp remove ubq`.

## Verification

From the checkout root in a credential-free, loopback-only test environment with a fresh home and temporary directory:

```sh
node --test clients/antigravity/*.test.ts
node clients/antigravity/smoke.ts
```

The first command uses mocked inference and local HTTP. The second requires `agy` on PATH. It exercises the stock
CLI against a mock backend, asks it to read a synthetic file in a temporary workspace and checks the second turn.
Neither check needs a gateway token, a Google sign-in or a paid model call.
