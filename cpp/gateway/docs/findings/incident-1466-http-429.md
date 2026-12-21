# Issues #1466 and #1530: offline HTTP-error triage

The supplied incident fingerprint is sufficient to establish an HTTP **429**, not
an unspecified transport error. It does **not** establish why the request was
rate-limited or that the gateway's current routing is defective.

Reproduce without network access, credentials, a running gateway or a state DB:

```sh
python3 -I -B cpp/gateway/tools/incident-fingerprint.py --compact \
  0bec554848db42e5a37bbfa351b296fa57869ff56bf134ac8b9c5eb5b8172ea8
```

The regression in `cpp/gateway/tools/test_incident_fingerprint.py` must run under
the supported Linux network, mount and PID namespace isolation described in
[CI.md](../CI.md), with an empty home, fresh temporary directory, credential-free
environment and loopback-only networking. A direct host run is not qualified
regression evidence; unsupported confinement must fail closed.

The inspector enumerates only the finite, public v1 classification domain defined
by `sentinelIncidentClassification` in
[`src/sentinel/incident_outbox.cpp`](../../src/sentinel/incident_outbox.cpp).
The compact JSON below hashes to the incident fingerprint exactly:

```json
{"endpoint":"/v1/chat/completions","method":"POST","status":429,"stream":false,"completed":false,"framing_valid":true,"terminal":"http_error"}
```

The same classification serialization exists at the reported failing revision,
`875869fd8e2eb42670932b1f72e38c2a945679da`, in `src/sentinel/incident-outbox.ts`.
The issue reports 101 observations between **September 24, 2026, 07:34:32.118 UTC**
and **October 22, 2026, 17:08:33.824 UTC**. Those are historical observations, not
verification of the endpoint at the investigation's base revision,
`be0ac6d3c8bc81a4b1dae58885804c02d539390d`.

## Evidence boundary and next step

The referenced Sentinel artifact is not present in this checkout. The fingerprint
contains no provider, model, error code/body, retry headers or account identity.
It cannot distinguish upstream throttling, authoritative subscription exhaustion,
paid capacity exhaustion or a gateway quota denial. The inspector deliberately
reports only the canonical fields, and fails if a digest has no v1 match; an
evidence digest is not an incident fingerprint.

Obtain the referenced artifact through the Sentinel owner and inspect the captured
response status, sanitized error code/body, provider and retry/reset headers before
choosing a runtime correction. Preserve existing active-account and paid-tier
rules: a generic 429 alone must not authorize subscription rotation, reset
spending or paid-tier advancement. No provider calls, credential mutations or
routing/quota changes were made on the strength of this fingerprint alone.

## Follow-up #1530: actionable feed diagnostics

Issue #1530 repeats the same fingerprint, failing revision, observation count and
historical interval. Its restricted artifact is also unavailable in this checkout;
there is still no evidence for an inference-routing or quota-policy correction.

The native incident feed now includes the latest observation's HTTP status and
stream flag in `context.message`, using the already validated index metadata. This
makes a 429 distinguishable from a 5xx without inverting a fingerprint. The frozen
wire keys, empty `context.sample`, private provider/model/failure metadata and
restricted capture references are unchanged. Legacy rows without `latest` retain
their original message. The status is diagnostic only: a 429 does not establish
its cause or authorize retries, account rotation or paid-tier advancement.
