# Incidents #1474, #1539 and #1555: chat-completions HTTP 503 investigation

Investigated on 2026-12-08 against checkout
`be0ac6d3c8bc81a4b1dae58885804c02d539390d` and the locally available failing
revision `ecdceb22af02c19e80808a2c7c3a56b485e44e37`. No production requests,
credential mutations, provider spend or deployment changes were performed.

## Issue #1539 follow-up (2026-12-10)

Revalidated at base revision `2d22af5cbd8f8c1e14c9c1c2bc259ce614cacab5`.
Issue #1539 supplies the same incident ID, fingerprint, first/last observation
timestamps, count of two and failing revision as the #1474 record below. Both
evidence-reference fields remain null. This is a duplicate report of the
October 15 incident, not evidence of another occurrence or a December outage.

The offline check below was rerun across all 9,600 classifications and yielded
one match: HTTP 503. The field order and SHA-256 construction were checked
against `src/sentinel/incident-outbox.ts` at the reported failing revision as
well as the current native implementation. This confirms the classification,
not the cause of the 503 or service recovery. No new request or response evidence
is available to select among the historical paths below, so no runtime change
is justified; the evidence requirements and recovery-verification boundary in
this finding still apply.

## Issue #1555 follow-up (2026-12-11)

Revalidated at base revision `14f1b2df351ae0ebd05f69b2d86d60ec4b64fa06`.
Issue #1555 repeats the same incident ID, fingerprint, first/last timestamps,
count of two and failing revision as #1474 and #1539. Both evidence-reference
fields are still null. The observations remain from **October 15, 2026**;
this report does not establish a new December occurrence or a current outage.

The documented 9,600-combination reproduction was rerun and confirmed the
HTTP 503 classification and both UTC timestamps below. The existing offline
diagnostic also returned exactly one match across its full v1 classification
domain:

```sh
python3 -B cpp/gateway/tools/incident-fingerprint.py \
  be0774df0e345f5dfb9de5c3cc3f7b57b632be632577f9a25812e8a8fc07ac4b \
  --matches --compact
```

The canonical field order and SHA-256 construction were checked again against
both the historical TypeScript source at the failing revision and the current
native implementation. Historical routing-state and timeout-circuit 503s, as
well as upstream status-preserving error normalization, remain distinct possible
paths. Without a retained response or identity-matched capture, the fingerprint
cannot distinguish them. No runtime or routing-policy change is warranted by
this duplicate report; root cause and recovery remain unverified. The owner
follow-up and authorization boundary below still apply.

## Verified observation

The issue reports incident `provider-13a9916f-cecb-498b-a094-bcdab41d068f`,
two observations and no replay reference or digest. Its timestamps convert to:

- First seen: **2026-10-15 09:33:25.691 UTC**.
- Last seen: **2026-10-15 15:48:18.988 UTC**.

The supplied fingerprint matches this exact classification:

```json
{"endpoint":"/v1/chat/completions","method":"POST","status":503,"stream":false,"completed":false,"framing_valid":true,"terminal":"http_error"}
```

This establishes a downstream **HTTP 503**, not an SSE framing failure. It
does not identify a provider, model, request body, upstream status or error code.
The response was classified as non-streaming; this does not establish the
request's `stream` setting. The count and timestamps alone do not establish
continuous unavailability.

### Offline reproduction

Run from the repository root. This uses only Python's standard library and
checks every status and boolean combination for the reported endpoint and
terminal category, including both normalized method values. Serialization
matches `sentinelIncidentClassification` in
[`src/sentinel/incident_outbox.cpp`](../../src/sentinel/incident_outbox.cpp):
fixed field order, compact JSON and lowercase JSON booleans.

```sh
python3 -B - <<'PY'
import hashlib
import itertools
import json
from datetime import datetime, timezone

fingerprint = "be0774df0e345f5dfb9de5c3cc3f7b57b632be632577f9a25812e8a8fc07ac4b"
matches = []
for method, status, stream, completed, framing in itertools.product(
    ("POST", "other"), range(600), (False, True), (False, True), (False, True)
):
    classification = {
        "endpoint": "/v1/chat/completions", "method": method, "status": status,
        "stream": stream, "completed": completed, "framing_valid": framing,
        "terminal": "http_error",
    }
    encoded = json.dumps(classification, separators=(",", ":"))
    if hashlib.sha256(encoded.encode("utf-8")).hexdigest() == fingerprint:
        matches.append(classification)
assert len(matches) == 1, matches
assert matches[0]["status"] == 503
print(json.dumps(matches[0], separators=(",", ":")))
for timestamp in (1792056805691, 1792079298988):
    print(datetime.fromtimestamp(timestamp / 1000, timezone.utc).isoformat())
PY
```

## Source trace and attribution limit

The reported failing revision contains the TypeScript gateway and predates the
C++ port. Inspect
its source with `git show ecdceb22af02c19e80808a2c7c3a56b485e44e37:<path>`;
current native code is not evidence of what was deployed on October 15.
Several distinct paths at that revision can produce the observed status:

| Historical source | 503-producing path |
| --- | --- |
| `src/codex/dispatch.ts`, `initialCodexSelectionResponse` | Unavailable routing state returns `codex_auth_missing`. |
| `src/codex/dispatch.ts`, `upstreamTimeoutCircuitResponse` | Response-header timeout circuit returns `CODEX_UPSTREAM_DEGRADED_ERROR_CODE`. |
| `src/paid-fallback/routing.ts`, `fetchResponsesWithPaidFallback` | A primary 401 carrying the reauthentication warning is remapped to 503. |
| `src/provider/claude-code.ts`, `requireClaudeCodeCredential` | Missing configured subscription credentials raises `claude_code_credential_missing` with status 503. |
| `src/chat/envelope.ts`, `respondChatCompletionsUpstreamHttpFailure`, and `src/upstream-wire.ts`, `toOpenAiUpstreamErrorResponse` | A non-2xx upstream response is normalized while preserving its status, including 503. |

These are candidate paths, not a root-cause finding. The fingerprint contains
none of the discriminating fields. A null evidence reference means the issue
provides no replay to distinguish them; it does not prove why capture is absent.
The authenticated incident-index wire projection also deliberately omits the
stored `latest` classification; its existing frozen-contract test must not be
weakened to infer or expose missing incident evidence.

## Disposition and required follow-up

**Root cause and recovery remain unverified.** No runtime, credential,
subscription-selection or paid-fallback policy change is justified by this
record alone. In particular, do not treat this 503 as quota exhaustion or
advance accounts or paid tiers on that assumption.

The service/Sentinel owner needs a retained response or identity-matched capture
for either observation: downstream error code, provider route, model, request
stream setting, relevant warning/retry headers and exact served revision. Keep
authentication headers, tokens and request contents out of the issue. If those
historical records are unavailable, collect the same bounded diagnostics on a
future recurrence using the existing authorized capture path. Any authenticated
inference used to verify recovery requires separate authorization; an offline
fingerprint match is not a recovery check.
