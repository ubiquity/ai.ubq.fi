# Gateway decisions

## 2026-11-25 — Concurrent inference streams

Each gateway process admits up to 512 active inference requests so a burst of 500 coding agents can each hold a stream. A further 128 requests can wait up to five seconds for a permit. The gateway returns HTTP 503 before contacting a provider when that queue fills or a wait expires.

## 2026-11-30 — Direct Venice routing

The gateway reserves `venice/` for explicit requests to Venice's online text catalog. Models that require the separate Venice end-to-end encrypted transport are excluded from discovery and routing. The direct route uses `VENICE_API_KEY` from the launcher-selected environment, and Venice bills the associated account.
