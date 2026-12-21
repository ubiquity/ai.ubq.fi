# Incident #1559: repeated historical `response_failed` report

Investigated offline on December 11, 2026, at base
`16a2b39ddaa42c0011ba1b55a246e34c8bbab95e`.

## Verified identity and classification

The incident ID `provider-e3f83618-0824-4be3-aead-d6dde3c31e7d`, fingerprint,
failing revision `017626879c6df257cf8b74c3dc827686695cf685`, observation window
and count match the reports investigated in
[incident #1456](incident-1456-response-failed.md) and
[incident #1522](incident-1522-response-failed.md). This is not evidence of a new
failure at the current base or a recurrence after its fix.

The offline lookup and an independent SHA-256 calculation both match fingerprint
`4997bf62c2bf94ff4b5592dc053cea95303895f322df8fd880df2733f7bfc553`
to these exact canonical bytes, without a trailing newline:

```json
{"endpoint":"/v1/chat/completions","method":"POST","status":400,"stream":false,"completed":false,"framing_valid":true,"terminal":"response_failed"}
```

The two observations were on September 20, 2026, from 06:09:32.661 UTC through
06:09:48.117 UTC. They describe an HTTP 400 response; `stream: false` describes
the observed response, not necessarily the client's requested streaming mode.
The classification does not identify a provider, model or upstream error cause.

## Disposition

Reviewing the historical source confirms that
`respondChatCompletionsUpstreamHttpFailure` labeled non-successful upstream HTTP
responses as `response.failed` before normalizing them. That explains how this
label could accompany HTTP 400 without an actual failed SSE terminal; it does
not prove the exact request path or why upstream refused the request.

The supplied base already contains the #1522 correction in
[`src/chat/envelope.cpp`](../../src/chat/envelope.cpp): HTTP failures record
`http.error`, while the accounting lifecycle still settles a failed attempt.
[`tests/openai_compat_part11_test.cpp`](../../tests/openai_compat_part11_test.cpp)
already covers HTTP 400 for both client streaming settings and an actual failed
SSE terminal retaining `response.failed`. No additional runtime change is
justified by this duplicate report.

Both evidence-reference fields are null. Diagnosing the original HTTP 400 still
requires an authorized owner's identity-verified private capture or retained
telemetry for the reported revision and window, including the selected provider,
normalized error code/parameter and attempt sequence. Do not publish raw requests,
error bodies or credentials. No live recovery, deployment, credential mutation,
retry-policy change or provider/model-policy change is claimed or attempted.

## Validation

- `python3 -I -B cpp/gateway/tools/incident-fingerprint.py --compact
  4997bf62c2bf94ff4b5592dc053cea95303895f322df8fd880df2733f7bfc553`:
  matched the canonical classification above; independently verified its hash
  and converted both millisecond timestamps to UTC with the Python standard library.
- `python3 -B cpp/gateway/tools/links.py --check`: passed.
- `bash cpp/gateway/tools/ci-build.sh --config debug openai_compat_part11`, with
  an empty home, fresh temporary directory and credential-free environment:
  blocked before compilation/execution by the missing required SQLite 3.54.0
  prefix. No dependencies were installed or tests run outside confinement.
- `git diff --check`: passed. This change is documentation-only.
