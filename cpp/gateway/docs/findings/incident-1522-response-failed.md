# Incident #1522: distinguish upstream HTTP refusals from failed SSE terminals

Investigated offline on December 10, 2026, at base
`1c993d4920de888e721a174e6430cd39e8d02ca5`.

## Evidence and scope

This report repeats the incident ID, fingerprint, failing revision and observation
window investigated in [incident #1456](incident-1456-response-failed.md).
The offline fingerprint lookup confirms these exact canonical bytes:

```json
{"endpoint":"/v1/chat/completions","method":"POST","status":400,"stream":false,"completed":false,"framing_valid":true,"terminal":"response_failed"}
```

The observations occurred on September 20, 2026, from 06:09:32.661 UTC through
06:09:48.117 UTC, not on the investigation date. The fingerprint describes the
observed response, not necessarily the client's requested streaming mode. It
establishes neither the provider nor why upstream returned HTTP 400. Both supplied
evidence-reference fields remain null; no live recovery is claimed.

## Classification correction

The native `respondChatCompletionsUpstreamHttpFailure` path recorded
`response.failed` in response telemetry before normalizing any non-successful
upstream HTTP response. That label incorrectly suggested an observed Responses
SSE terminal. It now records `http.error`, which Sentinel already maps to
`http_error`. Actual `response.failed` SSE events retain their original label.
Historical fingerprints and their canonicalization are unchanged; future HTTP
refusals use the HTTP-error category rather than the failed-SSE category.

The internal accounting lifecycle still receives `response.failed`: its terminal
vocabulary uses that value to settle a failed attempt. Changing that lifecycle to
`http.error` would not be a telemetry-only change. The fix preserves upstream HTTP
status, normalized OpenAI error fields, retry headers, accounting, request schemas,
provider selection and retry policy. It does not suppress HTTP 400 incidents or
assume they are transient. A retained, identity-verified private error capture is
still needed to diagnose the upstream refusal itself.

## Change-scoped validation

- Offline fingerprint lookup: matched the canonical HTTP 400 classification above.
- Native source/test registration (`python3 -B cpp/gateway/tools/links.py --check`):
  passed.
- Added regression cases for HTTP 400 with both client streaming settings and an
  actual failed SSE terminal; new test formatting checked with clang-format.
- Focused isolated CI command (`ci-build.sh --config debug openai_compat_part11`):
  blocked before build/execution by the missing required SQLite 3.54.0 prefix.
- Clang C++20 warning-as-error syntax checks: blocked by missing `boost/json.hpp`.
- Scoped `tools/tidy.sh`: blocked by configured checks unknown to installed
  clang-tidy 21.1.8. No lint configuration was weakened.

No dependencies were installed, tests were not run outside the supported isolation,
and no live service, deployment, credential or state mutation was attempted.
