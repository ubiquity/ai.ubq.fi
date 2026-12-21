# Sentinel #1470: HTTP error attribution investigation

## Evidence available offline

Incident `provider-df578b6b-cde1-4aef-bc90-284e31489264` reports 48 failures
between **September 30, 2026, 23:14:23.012 UTC** and
**October 1, 2026, 02:03:45.687 UTC**, at revision
`5977e66a7a2c5f28c24aa80b1d35503a4eefcc8c`.

The fingerprint implementation at that revision hashes the compact JSON emitted
by `sentinelIncidentClassification`. The following classification reproduces
`5f2b1a0c6cbf78cb35f9b91b28a0b00ffef28985278ec5cfa9b00df00f5946d0` exactly:

```json
{"endpoint":"other","method":"POST","status":503,"stream":false,"completed":false,"framing_valid":true,"terminal":"http_error"}
```

This is **not evidence of a failing homepage GET**. The incident export maps
`other` to the fixed gateway origin, `https://ai.ubq.fi/`; it does not identify
the original request path. The fingerprint contains no provider, model, error
body or upstream failure kind. Different unrecognized paths can share it.

## Duplicate report #1537 (December 10, 2026)

Rechecked at base `9500251f8e6866807a93061fab51424f0d7ee61e`. Issue #1537
repeats this report's incident ID, fingerprint, observation timestamps, count
(48) and failing revision. Its issue number is not evidence of a new failure
or recurrence after the attribution repair: all supplied observations predate
that repair. The base already contains the #1470 normalization fix and its
`tests/sentinel_incident_index_test.cpp` regression coverage; no second runtime
change is justified by the duplicate report alone.

The offline lookup reproduces the classification above:

```sh
python3 -I -B cpp/gateway/tools/incident-fingerprint.py --compact \
  5f2b1a0c6cbf78cb35f9b91b28a0b00ffef28985278ec5cfa9b00df00f5946d0
```

The historical `src/sentinel/incident-outbox.ts` at the supplied failing
revision confirms the same classification fields and query-only endpoint
normalization. The current C++ implementation additionally normalizes accepted
trailing slashes as described below. This comparison verifies the fingerprint
interpretation, not the original route, provider failure or current health.

For further diagnosis, an authorized owner must retrieve the issue's exact
capture, not a similarly grouped request:

- Evidence: `artifact://sentinel/provider-df578b6b-cde1-4aef-bc90-284e31489264/7386e389-7294-469d-9038-3ad589aa06d6`
- Required digest: `7563f90cdde07b53ff11568c8a2a698a964f807c0704302f399339235d3ab323`

Verify that digest before privately inspecting the original path, response
error code and provider-attempt sequence against the matching revision. A
503 alone cannot distinguish unavailable capacity from transient upstream or
local failures, and must not be treated as proof of quota exhaustion. Do not
publish raw captures, prompts or credentials. No live recovery is claimed.

## Reproduced attribution defect and repair

The dispatcher strips trailing slashes before matching an inference route.
Replay capture intentionally retains the original pathname and query. Incident
classification removed the query but did not strip trailing slashes, so a 503
on `/v1/responses/` or `/v1/chat/completions///` produced the exact incident
fingerprint above and exported the misleading origin endpoint.

Incident normalization now strips trailing slashes before applying the existing
exact two-route allowlist. Canonical requests and their accepted aliases share
one fingerprint, incident count and canonical wire provenance. Unknown paths,
absolute URLs, encoded separators and extra path segments still become `other`;
queries and arbitrary origins cannot enter public provenance. Replay request
bytes, the wire schema and existing durable incident rows are unchanged.

The regression test covers both routes, repeated slashes, queries, grouping,
latest route metadata, exported endpoints and the original fingerprint.

## Remaining limitation

The restricted capture referenced by the issue is not present in this checkout.
The original route and cause of its 503 responses therefore remain unverified;
trailing slashes are a reproduced way to reach this group, not proof that the
historical requests used them. Review the exact capture and matching revision
through the existing authenticated replay reader before changing provider
behavior. This repair does not claim production recovery and changes no
credentials, admission, quota, accounting, fallback or deployment policy.
