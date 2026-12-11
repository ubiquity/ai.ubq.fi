# Incidents #1519 and #1544: HTTP 401; authentication origin unverified

Investigated offline on December 9, 2026, at base
`f37b2bd0c1073e2d9977018f2bb92b41512ac789`.

## Confirmed observation

Incident `provider-4979b1c6-347f-4443-bd68-dae0f4c34578` records one failure at
**December 9, 2026, 20:18:04.842 UTC** (`1796847484842` milliseconds), attributed
to revision `8fcb9f38fab6787e3c2fc65129e09a42682720a7`.

The supplied fingerprint
`841d20749d046e3878e85da3ac27283b48c3bf067d6629dfc5b4abe93f773fb0`
is SHA-256 of these exact bytes, without a trailing newline:

```json
{"endpoint":"/v1/responses","method":"POST","status":401,"stream":false,"completed":false,"framing_valid":true,"terminal":"http_error"}
```

Reproduce the bounded classification without network access or credentials:

```sh
python3 -I -B cpp/gateway/tools/incident-fingerprint.py --compact \
  841d20749d046e3878e85da3ac27283b48c3bf067d6629dfc5b4abe93f773fb0
```

This establishes a non-streaming HTTP **401** observation, not a 5xx outage or
an SSE framing failure. It does not establish the request's streaming setting
or current service health.

## Follow-up #1544 (December 11, 2026)

At base `66df260ef86ab0ef33d92a3b55f58a6b2152001d`, #1544 reports the same
incident ID, fingerprint and failing revision. The observation count increased
from **1 to 2**. First seen remains **December 9, 2026, 20:18:04.842 UTC**;
last seen is now **December 10, 2026, 21:45:03.357 UTC**
(`1796939103357` milliseconds). This is another observation in the same
classification group, not proof of the same authentication failure cause or
continuous unavailability between the observations.

The command above still reproduces the exact HTTP 401 classification. Inspection
of `sentinelIncidentClassification` at failing revision
`8fcb9f38fab6787e3c2fc65129e09a42682720a7` confirms the same classification
fields and SHA-256 calculation. Between that revision and this base, the only
change in `src/sentinel/incident_outbox.cpp` strips accepted trailing-slash
aliases before endpoint classification; it does not change this canonical
`/v1/responses` fingerprint. The supplied metadata does not identify a
regressing gateway change or establish recovery.

## Authentication boundary remains unknown

The classification contract in `src/sentinel/incident_outbox.cpp` hashes only
the normalized endpoint, method, status, stream/completion/framing flags and
terminal category. Neither the provider, model, response error code/body nor
revision participates in this fingerprint. The `provider-` incident identifier
alone does not identify which authentication boundary rejected the request.

Two relevant paths require different remedies:

- `src/worker/entrypoint.cpp` returns `401` with `invalid_api_key` when gateway
  authentication produces no principal, before request validation or upstream
  dispatch. `src/api_key_policy.cpp` also rejects revoked or expired keys.
- `src/codex/responses_runners.cpp` handles Codex authentication failures with
  its existing bounded refresh/retry and invalid-account handling. A 401 alone
  does not prove that this provider, path or refresh operation was involved.

`tools/sentinel-replay/main.cpp:upstreamHttpErrorExpected` deliberately does
not report a matching upstream 4xx as a reproduced gateway failure. Replaying
an upstream 401 alone would not establish an authentication-recovery defect.

## Evidence needed before remediation

The original #1519 capture is not present in this checkout:
`artifact://sentinel/provider-4979b1c6-347f-4443-bd68-dae0f4c34578/8cf30c6c-b9e3-4871-a274-c9d763c079b7`.
Its supplied digest is
`b851d59c41c7a24b1a5aab5495646a647e250976cd1f009ed2695e06fd66fad0`.

Issue #1544 references a different capture, also unavailable in this checkout:
`artifact://sentinel/provider-4979b1c6-347f-4443-bd68-dae0f4c34578/d81eb270-a2b1-4918-89cd-840823fca995`.
Its supplied digest is
`662e42041cb6eac991af60e111b5ae2765efdeee426512ef2ac7b221958d3077`.
Neither artifact's contents or integrity could be verified offline; the evidence
digest is not the incident classification fingerprint.

An authorized owner should retrieve and verify both artifacts, then correlate
their request IDs with gateway telemetry at the recorded revision and timestamps.
Inspect only safe error codes and the recorded provider/attempt classification
to distinguish gateway key refusal from upstream authentication refusal. Do
not publish authorization headers, tokens, synchronized auth files or raw
request/response bodies. If credentials are implicated, establish the exact
account, expiry and shared-session ownership before any mutation.

No production request, credential mutation, routing change or paid fallback
was attempted. A runtime defect and recovery are **not established** by the
available evidence. Keep authentication and provider policy unchanged until
that distinction is resolved; acceptance requires authorized inference through
`POST /v1/responses`, with existing clients still working.
