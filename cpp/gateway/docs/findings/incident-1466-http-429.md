# Issues #1466, #1530 and #1547: offline HTTP-error triage

The supplied incident fingerprint is sufficient to establish an HTTP **429**, not
an unspecified transport error. It does **not** establish why the request was
rate-limited or that the gateway's current routing is defective.

Reproduce without network access, credentials, a running gateway or a state DB:

```sh
python3 -I -B cpp/gateway/tools/incident-fingerprint.py --compact \
  0bec554848db42e5a37bbfa351b296fa57869ff56bf134ac8b9c5eb5b8172ea8
python3 -I -B cpp/gateway/tools/test_incident_fingerprint.py
```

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

## Follow-up #1547: historical 429, cause still unverified

Investigated offline on **December 11, 2026**, at base
`b7e669460dc2e2711488161adcba187bb8657b6f`.

Issue #1547 repeats the fingerprint, 101 observations, September 24–October 22
interval and failing revision documented above. Its incident ID is
`provider-fdc5976e-0988-4ee2-83ab-3e7a802b49ac`. The decoder, constrained to
`/v1/chat/completions`, `POST` and `http_error`, returns exactly the **429**
classification above; an independent SHA-256 calculation confirms the exact
canonical bytes. The flags describe the observed response, not necessarily the
client's requested streaming mode. Neither the repeated historical summary nor
its fingerprint establishes a new failure, a common underlying cause with the
other issues, or recovery at the current base.

This issue's restricted capture is not locally resolvable:

- Reference: `artifact://sentinel/provider-fdc5976e-0988-4ee2-83ab-3e7a802b49ac/6cc922c9-6aa5-4c18-850d-11139daa92e1`
- Supplied digest: `3bdeaa6515829db3282925d02b9a44063c1bb32b1411dafd90ed33d3d3600cd7`

The comparison from the reported failing gateway revision
`875869fd8e2eb42670932b1f72e38c2a945679da` to this base confirms that the
classification fields and serialization for this observation are preserved from
`src/sentinel/incident-outbox.ts` to `src/sentinel/incident_outbox.cpp`. This is
not a routing replay and does not identify a regressing gateway change. The
#1530 status/stream feed diagnostic is already present in
`src/admin/sentinel_incident.cpp`; it does not supply the missing error cause.
No gateway revert or routing/quota change is justified by the available evidence.

The separate “missing candidate outcome” regression reports runtime success at
`4c5594c50aae29a93d916f6fa0ed0c27e91c4c76`. That commit is absent from this
checkout's local history, and no current runtime SHA is supplied, so the runtime
change window after that anchor cannot be inspected here. It is not evidence of
a gateway routing defect and was not addressed by changing gateway or model policy.

Remediation remains blocked on the Sentinel owner retrieving this exact capture,
verifying its supplied digest and providing the sanitized error and attempt
classification described above. Do not replay a generic 429 as proof of a gateway
defect or authorize account rotation or paid-tier advancement from it alone.
No live inference, credential mutation, provider spend or service activation was
attempted; recovery still requires separately authorized inference through the
reported endpoint.

Validation: the offline constrained decoder and independent hash/timestamp checks
passed. The Linux user/network/mount/PID namespace capability probe failed with
`Operation not permitted`; tests were not run outside the required confinement.
