# Incidents #1451 and #1489: non-streaming HTTP 403 classification

Investigation date: 2026-12-08. Checkout: `be0ac6d3c8bc81a4b1dae58885804c02d539390d`.
Reported failing revision: `9e23045ebefa5140141d62f6f5118a1a4360012d`.

## Verified finding

The supplied incident fingerprint is the SHA-256 of exactly this canonical JSON
(no trailing newline):

```json
{"endpoint":"/v1/chat/completions","method":"POST","status":403,"stream":false,"completed":false,"framing_valid":true,"terminal":"error"}
```

Its digest is `07c0b02fefc1faa3d4e0e714b8d49efb010cd4991b648c5c952050393e4f79c8`.
The v1 classification and property order are defined by
`src/sentinel_incident_outbox.ts:sentinelIncidentClassification` at the failing
revision and `src/sentinel/incident_outbox.cpp:sentinelIncidentClassification`
in the native gateway. Native paths below are relative to `cpp/gateway`; the
historical TypeScript path is repository-relative.

This identifies an **HTTP 403 error response**, not a timeout, 5xx or malformed
SSE incident. `stream: false` describes the observed response classification;
it does not establish whether the client originally requested streaming.
`framing_valid: true` does not prove that the upstream sent a valid SSE stream.
The 13 observations span 2026-09-10 16:25:12.611 UTC through
2026-09-22 05:32:03.347 UTC, not the current checkout's execution time.

## Reproduce without credentials, production access or replay evidence

From the repository root:

```sh
python3 -B cpp/gateway/tools/incident-fingerprint.py \
  07c0b02fefc1faa3d4e0e714b8d49efb010cd4991b648c5c952050393e4f79c8
```

The diagnostic searches only the finite, safe v1 incident classification domain.
It never reads gateway state, credentials, request bodies or provider settings,
performs no network requests, and rejects malformed or unmatched fingerprints
rather than guessing. It is **not** a decoder for replay/capture fingerprints or
evidence digests. Its regression suite is
`tools/test_incident_fingerprint.py`; execute tests only under the qualified
Linux fixture boundary described in [CI.md](../CI.md).

## Limits and safe disposition

The hash contains no provider, account, model, upstream error code or message.
Consequently, the 13 grouped observations need not share one provider or cause.
Both supplied evidence-ref fields are null. Neither a credential failure nor a
specific upstream authorization policy can be established from these facts.

The native Codex path deliberately preserves a raw 403 for an unexpired bearer
without trying a sibling account (`tests/codex_auth_cache_part1_test.cpp`,
"Codex responses return a raw 403 without sibling failover"). Expired-token 403s
have a separate recovery path in `src/codex/responses_runners.cpp`. A bare 403
must not become proof of credential invalidity, subscription exhaustion or
permission to spend on another tier. No routing, credential or model policy was
changed, and no production request or credential mutation was attempted.

To establish the cause, the service owner needs the matching provider route and
bounded failure classification from retained telemetry, plus an authorized,
redacted upstream error classification or replay artifact for this group. Do
not infer those fields from the incident UUID or fingerprint. Until that evidence
exists, changing account selection, refreshing credentials or adding fallback
would be speculative; this investigation does not claim endpoint recovery.

## Follow-up: issue #1489

Rechecked on 2026-12-08 at checkout
`f0f1f60180ae78fd5364931188ba83d5704dbda4` for incident
`provider-4b9abc04-cac0-45cc-8c9b-4237693dfa31`.
Issue #1489 supplies the same fingerprint, failing revision, first/last observation
timestamps and count of 13 as the #1451 finding above. Independently hashing the
canonical JSON above reproduces its fingerprint; the historical TypeScript
classification at the reported failing revision and the current native
classification preserve the same fields and order.

This is the same failure-class fingerprint, not evidence of a newly reproduced
failure or a common provider cause. Both evidence-ref fields remain null, and
#1489 adds no provider route, model or upstream error classification. Root cause
and endpoint recovery therefore remain **unverified**. The owner follow-up above
should use this incident ID and the September observation window to locate
matching retained evidence, rather than mutate credentials or route around an
unclassified 403. No runtime or policy change is justified by this report alone.

Local validation independently recomputed the SHA-256 and UTC timestamps.
Regression execution was blocked: unprivileged Linux namespace setup returned
`Operation not permitted`, and the supported `sudo -n` namespace fallback was
blocked by `no new privileges`. No unconfined regression run was substituted.
