# Gateway incident #1457: verified HTTP 503 classification

Investigated on December 8, 2026 against checkout
`be0ac6d3c8bc81a4b1dae58885804c02d539390d`.

## Findings

The incident fingerprint identifies a **non-streaming HTTP 503 error response**
from `POST /v1/responses`. It does not identify an upstream SSE `error` event or
prove that the client requested `stream: false`.

The supplied incident records two observations between
**September 20, 2026, 17:51:15.993 UTC** and
**September 20, 2026, 18:18:10.958 UTC**, at failing revision
`888a94d87e07e98eb097b99ede38d6c47814bbd2`. That revision contains the historical
TypeScript gateway; it is not the C++ checkout being investigated.

Both supplied replay evidence fields are null. The issue supplies no response
body, provider, error code, request identifier, or retained replay. Consequently,
**the specific cause of the 503 is not established**, and recovery has not been
verified. No production request, credential mutation, provider spend, service
activation, or deployment was performed.

## Reproducible fingerprint verification

At the failing revision, `src/sentinel_incident_outbox.ts` implements
`sentinelIncidentClassification` and `sentinelIncidentFingerprint`. The same
ordered classification fields are preserved in
[`src/sentinel/incident_outbox.cpp`](../../src/sentinel/incident_outbox.cpp).
The fingerprint hashes the response observation, not the request body or error
message. This credential-free, offline command verifies the exact classification:

```sh
python3 -B - <<'PYTHON'
import hashlib
import json

classification = {
    "endpoint": "/v1/responses",
    "method": "POST",
    "status": 503,
    "stream": False,
    "completed": False,
    "framing_valid": True,
    "terminal": "error",
}
canonical = json.dumps(classification, separators=(",", ":"))
fingerprint = hashlib.sha256(canonical.encode("utf-8")).hexdigest()
assert fingerprint == "1f2591908ad328ba41e78ce0e8c7db00b3ce1e0a7e65b9b3f4e994752917c6ca"
print(canonical)
print(fingerprint)
PYTHON
```

`stream` describes the observed response. An error returned before streaming
starts can have this classification even when the request asked for streaming.
`framing_valid: true` does not establish successful inference; the observation
also has `completed: false` and `terminal: error`.

## Why the fingerprint alone cannot select a runtime fix

The classification deliberately omits provider, account, model, failure kind,
error code, and error text. Unrelated failures with these same observation fields
share the fingerprint. For example, `src/openai.ts` at the failing revision has
separate 503 paths for:

- missing default-model configuration or catalog (`defaultModelUnavailableError`);
- Codex refresh failures (`codexUpstreamErrorResponse`);
- unavailable paid-provider admission (`paidProviderAdmissionError`);
- disabled Codex with no enabled paid provider (`rejectDisabledCodexProvider`).

These are candidate categories, **not diagnoses of this incident**. An HTTP 503
alone is not authoritative subscription exhaustion or paid capacity evidence.
Do not rotate accounts, advance the inference waterfall, bypass admission, or
refresh credentials based on this fingerprint.

## Evidence needed to complete recovery

Obtain the corresponding sanitized incident `latest` classification or retained
request log, including the provider, failure kind, OpenAI `error.code`, HTTP
status, and any `Retry-After` value, bound to the failing revision and observation
time. If those records are unavailable, an owner-authorized reproduction through
the requested authenticated endpoint is needed. Preserve any available evidence
before changing state. Select and regression-test a runtime fix only after that
evidence distinguishes configuration, authentication, admission, or upstream
unavailability. This investigation does not claim that the production 503 is fixed.
