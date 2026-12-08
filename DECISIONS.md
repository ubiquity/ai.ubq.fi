# Gateway decisions

## 2026-11-25 — Concurrent inference streams

Each gateway process admits up to 512 active inference requests so a burst of 500 coding agents can each hold a stream. A further 128 requests can wait up to five seconds for a permit. The gateway returns HTTP 503 before contacting a provider when that queue fills or a wait expires.

## 2026-11-26 — Gemini subscription models and tools

The Antigravity subscription adapter advertises Gemini 4 Neon low, medium, high and xhigh tiers through the normal, public and exact-version Codex catalogs when the operator opt-in, CLI installation, sign-in state and provider selection are valid. Declared Codex tools use a bounded JSON tool-call prompt protocol, validate the returned tool name against the request, emit typed Responses and Chat Completions calls, and replay `function_call_output` in the follow-up prompt.

## 2026-11-30 — Direct Venice routing

The gateway reserves `venice/` for explicit requests to Venice's online text catalog. Models that require the separate Venice end-to-end encrypted transport are excluded from discovery and routing. The direct route uses `VENICE_API_KEY` from the launcher-selected environment, and Venice bills the associated account.

## 2026-11-30 — Claude named unpaired tool outputs

Native Claude Messages accepts tool results only as `tool_result` blocks tied to a `tool_use` ID. Codex can replay a named `function_call_output` without a `call_id` for retained client or goal context. The Claude adapter carries that item as user-context text containing the canonical JSON of its type, name, namespace and string output instead of rejecting the whole request or inventing a call ID. An unpaired output without a valid name and namespace, or with structured output, remains unsupported on this path.

## 2026-11-30 — Standardized dynamic multi-subscription pools

Codex, Claude Code and Gemini/Antigravity use one `uos::subscription` vocabulary and arbitrary-N account pools instead of fixed two-slot state. Zero, one, two or N accounts are expected; each provider keeps one sticky serial active account and changes it only for authoritative invalidity, expiry, exhaustion, removal or replacement, disablement, authenticated manual activation, or an explicit operator selection that excludes the current account. The active account is global to the provider across principals, keys and models, and transient failures do not move it. Account views and provider selection use per-account `<provider>:<hash>` IDs, while `/admin/subscriptions` provides hot-swap add, remove, activate, enable or disable, and refresh without a restart. A Gemini CLI token file is imported into the durable roster once; write-back occurs only while the file's refresh-token lineage still matches and the refreshed expiry is newer. The foundation is under `include/uos/subscription/`, the adapters under `subscription/{codex,claude_code,gemini}.cpp`, the admin surface under `src/admin/subscriptions.cpp`, and the rollout plan at `.data/handoffs/unified-subscriptions-2026-11-30.md`.

## 2026-12-08 — Retain complete bounded upstream traces

A Sentinel upstream trace retains up to 16,384 chunks within the existing 4 MiB byte cap, so streams with many small SSE chunks remain complete and replayable without increasing the encrypted capture size bound. OpenRouter decision dispatches record the same bounded upstream attempt metadata as text dispatches.
