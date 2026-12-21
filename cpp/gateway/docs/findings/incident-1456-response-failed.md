# Incident #1456: HTTP 400 labeled `response_failed`

Investigated offline on December 10, 2026, at base
`f37b2bd0c1073e2d9977018f2bb92b41512ac789`.
Reported failing revision: `017626879c6df257cf8b74c3dc827686695cf685`.

## Verified classification

The supplied fingerprint
`4997bf62c2bf94ff4b5592dc053cea95303895f322df8fd880df2733f7bfc553`
is SHA-256 of these exact canonical bytes, without a trailing newline:

```json
{"endpoint":"/v1/chat/completions","method":"POST","status":400,"stream":false,"completed":false,"framing_valid":true,"terminal":"response_failed"}
```

This identifies an **HTTP 400 response**, not a confirmed transient provider
failure, timeout, 5xx or SSE framing failure. `stream: false` describes the
observed response, not necessarily the client's requested streaming mode.
`framing_valid: true` does not establish that upstream SSE was received.
The two observations span September 20, 2026, 06:09:32.661 UTC through
06:09:48.117 UTC; they are not a current service-health check.

The canonical fields, order and terminal mapping match the local historical
`src/sentinel_incident_outbox.ts` at the failing revision and the native
`cpp/gateway/src/sentinel/incident_outbox.cpp` at this base. The fingerprint
contains no provider, model, account, error body, error code or revision, so it
cannot establish a shared provider cause or a regression introduced by that SHA.

## Why an HTTP error can be labeled `response_failed`

At the failing revision, `respondChatCompletionsUpstreamHttpFailure` in
`src/openai.ts` records `response.failed` before normalizing a non-successful
upstream HTTP response. `toOpenAiUpstreamErrorResponse` preserves the upstream
HTTP status. This path does not require receiving a `response.failed` SSE event.
The native equivalents are in `cpp/gateway/src/chat/envelope.cpp` and
`cpp/gateway/src/upstream_wire.cpp`.

The label therefore does not justify retrying this HTTP 400 as a stream/network
failure. It also does not prove that the request was invalid: the upstream error
classification is missing. `shouldSignalSentinelIncident` can signal a 4xx with
a failure kind or synthetic terminal, so the P2 severity alone does not establish
a gateway defect. Do not suppress all 4xx incidents on that basis either.

## Offline reproduction

From the repository root:

```sh
python3 -I -B cpp/gateway/tools/incident-fingerprint.py --compact \
  4997bf62c2bf94ff4b5592dc053cea95303895f322df8fd880df2733f7bfc553
```

`cpp/gateway/tools/test_incident_fingerprint.py` freezes the canonical bytes,
checks their hash independently, and exercises lookup and compact CLI output.
Run tests only through the qualified isolation described in [CI.md](../CI.md).
No service, credentials, state database or network access is needed for lookup.

## Evidence needed before a runtime change

Both supplied evidence-ref fields are null. The incident ID
`provider-e3f83618-0824-4be3-aead-d6dde3c31e7d` does not identify a provider.
An authorized owner needs retained telemetry for this window and revision,
including the selected provider, bounded upstream error code/parameter, and
provider-attempt sequence. If a matching private capture exists, verify its
source identity and digest before inspecting it privately and constructing a
loopback regression. Do not publish prompts, raw error bodies or credentials.

No specific request-schema, provider, credential or gateway root cause is
established, and endpoint recovery is not claimed. No live request, credential
mutation, deployment, retry, model or waterfall policy change was attempted.

## Validation in this checkout

The offline fingerprint lookup above returned the canonical HTTP 400
classification. `python3 -B cpp/gateway/tools/links.py --check`, Python AST
syntax validation of the updated regression file, and whitespace checks passed.
The regression suite was attempted through the CI driver's Linux namespace
boundary, but `unshare` was denied and the sudo fallback was blocked by
`no_new_privileges`. The suite was not run without confinement; no passing test
execution or live recovery is claimed.
