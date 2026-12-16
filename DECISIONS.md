# Gateway decisions

## 2026-12-16 — Orchestrator buffered reasoning replay is coalesced and pull-driven

`ubiquity/orchestrator` still buffers every candidate event until semantic commitment so a failed precommit attempt cannot leak provisional reasoning or break fallback. When replaying that already-buffered SSE, contiguous `response.reasoning_summary_text.delta` events are coalesced only when they have a known matching response identity, the same item, output and summary indexes, identical other metadata including extensions, and nonempty string deltas. The exact concatenated text is preserved, up to 8 KiB per outgoing coalesced frame; non-delta events, event order, the Responses wire schema and any sentinel bytes remain untouched.

When any frames are merged, numbered events from the first merge onward are restamped sequentially so sequence numbers never duplicate or reverse; earlier frames keep their original numbers, missing sequence numbers stay missing, and events without numeric sequence numbers do not consume a number. Replay is pull-driven instead of enqueuing the entire buffer at start, the live tail is never coalesced, direct non-orchestrator responses are unchanged, and cancellation still returns the prepared iterator. This does not fix precommit streaming silence, which is required by the failover gate, and it is not evidence that the separate iOS invalidation issue is resolved.

## 2026-12-16 — Orchestrator 1M pool and Gemini removal

The synthetic `ubiquity/orchestrator` route now advertises the minimum context window of its eligible pool, 1,000,000 tokens, with the existing 95 percent effective context setting (950,000 effective tokens) and the normal derived 900,000-token compaction threshold. The pool is `claude-fable-5-2` (1,000,000 tokens), `gpt-6.3-astra` (1,050,000), `claude-opus-5-5` (1,000,000), `gpt-6.2-sol` (1,050,000) and `gpt-6-luna` (1,050,000), following the verified Codex model catalog.

Google/Gemini is removed from the orchestrator candidate pool, ranking aliases, readiness checks, fallback plan, cooldown generation and telemetry. The explicit admin whitelist remains required and cannot reintroduce a candidate outside this pool. Direct Gemini catalog and inference routes are unchanged.

`gpt-6.2-astra` remains directly addressable but is excluded from the orchestrator pool because its 400,000-token capacity is unverified and the model is deselected. Conversation pins for removed models cannot restore them.

## 2026-12-15 — Orchestrator candidates require explicit admin whitelist approval

The synthetic `ubiquity/orchestrator` route now attempts only models selected in the effective admin model whitelist stored at `uos_ai/codex_models_whitelist`. The route reads that whitelist on every request with strong consistency, so narrowing the selection takes effect on the next request. For the orchestrator the whitelist is explicit-only: an absent, null, empty, malformed or unreadable whitelist fails closed with HTTP 503 before any upstream attempt. Provider enablement, Artificial Analysis ranking, a stale conversation pin, fallback order, defaults and retries cannot add an unapproved candidate. The whitelist remains a catalog visibility filter for direct model requests and does not gate them; this change is scoped to the orchestrator route.

The orchestrator carries both `gpt-6.3-astra` (Artificial Analysis slug `gpt-6-3-astra`, 1,050,000-token context) and `gpt-6.2-astra` (slug `gpt-6-2-astra`, 400,000-token context), with 6.3 before 6.2 in the static fallback order. Ranking aliases map both slugs exactly. Either model remains a candidate only when explicitly selected in the admin whitelist and still must exist in the provider catalog, so availability filtering can skip it without inventing upstream support. Direct requests retain the catalog filter semantics, and this change does not write the admin whitelist.

## 2026-12-15 — Orchestrator decision telemetry reuses request_terminal

`ubiquity/orchestrator` now records its decision trace in the existing `request_terminal` record under `orchestrator` instead of emitting a separate log event. The object exposes the effective ranking source (`artificial_analysis`, `kv` or `builtin`), the ranked score count, pin influence (`state`, pinned model and previous plan index), the ordered candidate plan followed by filtered candidates, a distinct per-candidate outcome and reason, and the served model. Outcomes distinguish `served`, `attempted`, `skipped` and `not_reached`; failed attempts keep the provider-authoritative failure classes already used by `attempted_providers`, while skips use distinct reasons (`provider_disabled`, `gemini_not_ready`, `whitelist_excluded`, `whitelist_unavailable`, `whitelist_empty`, provider account/catalog/access skips, `cooldown` and `request_aborted`). The record never includes credentials, `prompt_cache_key`, thread or session ids or other conversation keys, adds no response header, and emits the `orchestrator` field only for orchestrator requests. `attempted_providers`, `fallback_reason`, `provider`, `model` and the existing `x-uos-orchestrator-*` headers remain unchanged.

A fail-closed whitelist denial before ranking still records the static seven-candidate decision as `skipped` with `whitelist_unavailable` or `whitelist_empty`, `ranking_source` `builtin`, `ranking_scored` zero and `pin.state` `not_evaluated`; a valid whitelist that leaves no eligible candidate also returns HTTP 503 with `pin.state` `not_evaluated` and each candidate's explicit filter reason (including `whitelist_excluded` for deselected models, which never fall through to a generic `unavailable` reason). Neither path dispatches upstream, adds a response header, or introduces a new log event.

## 2026-12-15 — Codex catalog revalidates on demand for clients

Exact-version `GET /v1/models` requests no longer serve the five-minute `CODEX_CATALOG_FRESH_MS` hit or return stale-while-revalidate while refreshing in the background. The request synchronously revalidates upstream under the refresh lease, using the stored upstream ETag for conditional `If-None-Match`, serves the refreshed catalog, coalesces concurrent requests, and falls back to the cached catalog only when upstream fails. The `/v1/responses` response carries `X-Models-Etag` equal to the current exact-version `/v1/models` ETag for the client version parsed from the Codex `User-Agent`, replacing any upstream value. Codex clients compare this hint with their cached catalog ETag and immediately refresh `/v1/models` when it changes; a matching hint only renews their local cache TTL. The authenticated admin refresh still force-fetches and updates the normalized snapshot.

## 2026-12-14 — Admin metadata refresh forces the Codex catalog

The admin "Fetch model metadata from upstream now" action now also force-refreshes the exact-version Codex catalog for the stored snapshot's `client_version`, bypassing the five-minute `CODEX_CATALOG_FRESH_MS` window and updating the normalized snapshot that the picker reads. The refresh runs concurrently with provider discovery and reports a `codex` status object. The Codex catalog response now uses `Cache-Control: private, no-cache` instead of `private, max-age=300, stale-while-revalidate=86400`, so a client that revalidates after an operator refresh cannot keep serving the old catalog for five minutes. The gateway's internal freshness cache and stale-while-revalidate behavior remain for ordinary client traffic; only the authenticated admin path forces an upstream fetch. Superseded 2026-12-15 for ordinary client traffic by on-demand revalidation and `X-Models-Etag`.

## 2026-12-14 — Mac LAN Passport uses the Cloudflare development binding

The owner-local C++ Mac service may serve the admin console on `http://m1.local:7999` and other HTTP loopback/LAN hosts. Those requests use the Cloudflare Passport development client `ai-lan` with audience `ai-lan`, the exact request origin, and `/auth/callback`. The service stores the short-lived Passport JWT directly in a port-scoped, host-only `uos_ai_passport_7999_session` cookie without `Secure`; state and verifier cookies use the same scope. It does not create a persistent app session for this binding.

Production remains fixed to client `ai`, audience `ai`, origin `https://ai.ubq.fi`, callback `https://ai.ubq.fi/auth/callback`, `__Host-` cookies with `Secure`, and persistent app sessions. The LAN binding is available only on HTTP port 7999 for `m1.local`, `localhost`, or a loopback address. It adds no production client, issuer, wildcard, environment variable, or Passport store.

## 2026-12-11 — Orchestrator availability classification stays provider-authoritative

A production `codex exec` turn at 03:53 UTC showed `claude-fable-5-2:model_not_found` while Fable was present in the Claude catalog. The Claude subscription had returned a real `429` with unified 7d quota evidence; the route treated the durable exhaustion as a paid-continuation transition, the orchestrator's paid fallback was disabled, and the ordinary tail sent the Claude model id to Codex, whose `404` became a false 24-hour `model_not_found` cooldown. The same request's Gemini attempt was recorded as `rate_limit`.

The orchestrator now stores `model_not_found` only from prevalidation that reads a non-empty, fresh provider catalog and definitively lacks the id; a cold, empty, stale or failed catalog read leaves the candidate eligible. A dispatch-time `404` is a short upstream cooldown. Provider error codes outrank generic status classes: `gemini_auth_rejected` is `auth` even on a `429`, and Claude quota/cooling codes are `rate_limit`. When the caller has no paid continuation, the Claude route returns its own `429` with the quota reset as `Retry-After` instead of letting another transport reinterpret the model id. Deployment and production KV writes remain separately authorized.

## 2026-12-10 — Liquid Decisions is a single key-scoped direct provider

Owner direction: "im gonna just set up liquid ai api so that its only possible to use decision model. set that up the infra". The owner later pinned the model to Liquid's best available decision model, `d1.3-ultra`.

`POST /v1/decisions` now dispatches directly to Liquid's native TypeSafe System One endpoint at `https://api.liquid.ai/decisions/v1/systemone` when `UOS_GATEWAY_LIQUID_API_KEY` is configured. The gateway maps `~liquid/d1-ultra-latest`, `liquid/d1.3-ultra`, `liquid/d1.3-ultra-20261130`, and `d1.3-ultra` to Liquid's exact `d1.3-ultra` model. No other model id is accepted while the key is present, and no failure falls back to OpenRouter. With the key absent, the existing OpenRouter Decisions behavior is unchanged.

The key is read only by the decisions handler and the Liquid provider. Liquid is not a selectable provider, not a catalog provider, and not reachable through Responses, Chat Completions, System One, or the synthetic DeepSeek waterfall. The Liquid request carries only `model`, `state`, and `questions`; OpenRouter-only metadata is deliberately discarded. The adapter uses a 20-second total deadline and retries one 5xx response. It emits `x-uos-upstream: liquid` and a non-prompt `decisions_provider` journal event.

`UOS_GATEWAY_LIQUID_MONTHLY_USD_CAP` defaults to `$2` and is enforced before dispatch from the gateway's monthly `provider_liquid` micro-USD KV accounting. A reached cap returns 402 `liquid_monthly_cap_reached`; unavailable accounting fails closed with 503 `liquid_usage_unavailable`. A successful response settles `usage.cost` after completion. A single authorized direct Liquid API check returned HTTP 200 with `model: d1.3-ultra`, a typed `repair_action` choice, and `usage.cost: 0.000010962`; no deployment or restart was performed.

## 2026-12-10 — Metered provider access is default-deny per API key

Owner direction, 2026-12-10: "my coding agents keep abusing my openrouter credentials for expensive inference. 80 was spent on gemini neo. that's not authorized. it's unstoppable so i dont want to top up on an account they can spend api creds on for llm".

Metered providers are off by default for every API key. The metered set is `openrouter`, `venice`, `deepseek`, `lithos`, `cerebras`, `surplus`, `metered`/`openlux`, `liquid`, and the paid `voyage` embeddings provider. A key may reach one only through an explicit admin-managed exact `(provider, model)` allowlist. Denied dispatch is HTTP 403 `metered_route_not_allowed` before transport. The optional per-key monthly USD cap is checked before dispatch against the key's settled paid-fallback spend and fails with `metered_monthly_cap_exceeded`.

The synthetic `ubiquity/deepseek-flash` waterfall applies the allowlist per hop and never falls through to an unapproved provider. The Codex, Claude Code and Gemini subscription providers are unaffected. The Codex picker whitelist remains a catalog filter, not an access control.

No default allowlist is seeded. Existing keys that used metered routes are reported to the owner for an explicit decision. The Liquid decisions provider is a separate owner-approved exception implemented on its own branch; ordinary API keys cannot reach `liquid` through any other route. Deployment changes no production KV or configuration until the owner explicitly grants entries.

## 2026-12-10 — Gateway-native synthetic orchestrator

The owner asked: "maybe we should just make a synthetic orchestrator model i.e. ubiquity/orchestrator and then it handles the fallback/waterfalling ?" The gateway now owns `ubiquity/orchestrator` as one subscription-only model. It ranks the six configured Codex, Claude Code and Gemini candidates with the Artificial Analysis intelligence index, using an exact alias map and a built-in fallback order. Ranking is lazy, cached in KV for 24 hours, and never installed as a timer or cron. Per-model cooldowns honor `retry-after`, auth changes and model-not-found state, use the gateway's KV compare-and-set pattern, and are bounded. Before dispatch, each candidate is checked against the current provider catalog/account state, so a removed model id is skipped without an upstream request or a 24-hour cooldown. The catalog advertises the normal Codex `low`, `medium`, `high`, `xhigh`, `max` and `ultra` choices and clamps each request to the closest level the candidate supports; failures stop at the first byte or semantic commitment. Conversation affinity is bounded and provider-switch state is stripped, and the catalog uses the minimum context window. The owner request authorizes implementation and hosted CI only; deployment, service restart, production KV writes and secret copies remain separate.
## 2026-12-10 — Antigravity sign-in is a host script, not a gateway child process

The gateway keeps calling the Gemini Cloud Code endpoint directly with no child process, and still owns refresh from the durable roster. Because there is no portable session export, obtaining a refresh token needs one real CLI sign-in on a trusted host, so that lives in `ops/gemini-antigravity-auth.sh` with `ops/agy-login-pty.py`. It signs in, imports the session, posts it through the existing authenticated admin upsert and proves a live turn.

Two discovery details are load-bearing. This CLI build stores the session in the login keychain (service `gemini`, account `antigravity`) as base64 JSON and often never writes the JSON token file, so the script imports from the keychain and only writes the file for the gateway-shaped payload. And the subscription advertises Gemini 4 Neon/Carbon/Hydrogen only; `gemini-3.8-flash` returns `Requested entity was not found`, so neon is the model to use. Usage, phases, configuration and failure modes are in `ops/README.md`.

## 2026-12-10 — Model discovery precedes inference credentials
The admin model catalog may retrieve and display a provider's public model list before that provider has an inference credential. A source with discovered models and no credential remains selectable, reports `configured: false`, and keeps inference disabled until the launcher provides the key. `POST /admin/models/refresh` force-refreshes every populated provider source, including direct Venice discovery, and the admin derives credential warnings from source state instead of hard-coding a provider name.

## 2026-12-07 — Gemini subscription is normal gateway behaviour

The owner directed: "why is there a flag this should be no flag and the normal behavior of the program" and "I'm never using their cli. I just want to spend against my subscription using my gateway." The `UOS_GATEWAY_ENABLE_ANTIGRAVITY` opt-in is therefore retired and ignored. Gemini models, health and admin views follow the durable KV subscription pool exactly like the other subscription providers: available whenever at least one enabled account exists, absent when none exists. Follower mode keeps its Gemini exclusion because a follower serves the leader's Codex pool and disables credential refresh and admin writes.

The gateway owns the account. Refreshed access tokens, expiry and rotated refresh tokens are persisted to `uos_ai/subscription_pool/v1/gemini/roster` for every account source under the existing per-account lease and compare-and-set discipline. A loaded `source: "cli-shared"` account is adopted one way to `source: "kv"` when its token file and an OAuth client are readable and valid; the refresh token, client id and client secret are stored in the roster, the transition is recorded, and the legacy files are no longer read or written. A missing file or client keeps the account and models visible and reports `gemini_credential_file_missing` or `gemini_oauth_client_missing` in health and admin. The authenticated admin upsert stays the supported add and replace path and accepts the client id and secret. No child process, CLI execution or `$HOME/.gemini` grant remains. This supersedes the 2026-11-26 opt-in decision and the 2026-11-30 Gemini CLI write-back contract.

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

## 2026-12-07 — macOS packages must be able to serve

The Apple Silicon package is a serviceable gateway, not only an offline version command. Its packed binary exposes the owner-local `--mac-service <absolute-state-root> <absolute-package-root>` entrypoint, which serves the ordinary C++ application on `0.0.0.0:7999` with the normal KV, provider, WebSocket and shutdown paths, and deliberately skips the sealed Linux package and Landlock/seccomp bootstrap that Darwin cannot run. It stays an owner-local development service under the login LaunchAgent with a private state root, and it does not carry the Linux confinement receipt. Mainline previously lacked this entrypoint while the release workflow kept publishing macOS artifacts, so release `8f1413e` was version-only and its installation crash-looped the `com.ubiquity.ai.local` LaunchAgent 35 times with `expected exactly --runtime-manifest <absolute-path>` while `--version` kept passing. Provenance is therefore not servability: `packaging/macos/build.py` now probes the built binary through `--mac-service` with deliberately invalid paths and fails the package unless the native macOS service parser refuses them, and `docs/RELEASES.md` records the same check before an operator selects a release. A package that cannot serve must not be published or selected.

## 2026-12-08 — Retain complete bounded upstream traces

A Sentinel upstream trace retains up to 16,384 chunks within the existing 4 MiB byte cap, so streams with many small SSE chunks remain complete and replayable without increasing the encrypted capture size bound. OpenRouter decision dispatches record the same bounded upstream attempt metadata as text dispatches.

## 2026-12-15 — Claude rate limits follow current subscription evidence

A Claude 429 with an allowed warning and partial usage cannot establish exhaustion through the weekly reset. Only an explicitly rejected window or full utilization on a 429 establishes window exhaustion. The Claude account pool owns transient backoff and model-specific exhaustion. Orchestration skips legacy global Claude rate-limit entries and no longer writes them because they carry no account generation and can mask an eligible account after a switch. Auth and other failures retain their existing handling.
