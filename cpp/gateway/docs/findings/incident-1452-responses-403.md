# Incident #1452: buffered Responses HTTP 403

## Result and limits

The supplied fingerprint identifies a **buffered HTTP 403 error response**, not
an SSE framing failure or stream timeout. It does not establish the provider or
root cause. No runtime, credential, admission or fallback-policy change is
justified by the available evidence. Recovery has not been verified.

- Incident: `provider-71d82924-7862-4cd9-98dc-12e41432effd` (10 observations).
- Fingerprint: `ea153bc7c0aa7036be4277e3aca4d5dc20f133be135f1f777693850ca826587e`.
- Observation window: **September 16, 2026, 22:51:50.100 UTC** through
  **September 20, 2026, 18:18:25.166 UTC**.
- Failing revision: `a782b4f2e163fd806008f95ff211a336c9e1065a`, which contains
  the TypeScript gateway. The investigated base,
  `be0ac6d3c8bc81a4b1dae58885804c02d539390d`, contains the C++ gateway.
- Both evidence-reference fields are null. The issue supplies no replay, error
  body, provider identity, model, request or authenticated recovery result.
  Null references alone do not establish why evidence is unavailable.

## Reproduce the classification offline

The historical `src/sentinel_incident_outbox.ts` at the failing revision hashes
an ordered JSON object containing endpoint, method, HTTP status, stream,
completion, framing and terminal category. The native equivalent is
`sentinelIncidentClassification` in `src/sentinel/incident_outbox.cpp`.
The following standard-library-only check reproduces the supplied hash without
network access, credentials or production state. Run it from the repository root:

```sh
python3 -B - <<'PY'
import hashlib
import json
from datetime import datetime, timezone

classification = {
    "endpoint": "/v1/responses",
    "method": "POST",
    "status": 403,
    "stream": False,
    "completed": False,
    "framing_valid": True,
    "terminal": "error",
}
canonical = json.dumps(classification, separators=(",", ":"))
expected = "ea153bc7c0aa7036be4277e3aca4d5dc20f133be135f1f777693850ca826587e"
assert hashlib.sha256(canonical.encode("utf-8")).hexdigest() == expected
print(canonical)
for milliseconds in (1789599110100, 1789928305166):
    stamp = datetime.fromtimestamp(milliseconds / 1000, timezone.utc)
    print(stamp.isoformat(timespec="milliseconds"))
PY
```

`stream: false` describes the observed response, not necessarily the client's
requested streaming mode. The fingerprint groups this classification across
requests; it does not hash error text, provider, model or account. Therefore the
ten observations need not share one underlying cause.

## Current behavior and next evidence

The current source explicitly preserves unclassified Codex HTTP 403 responses
when the access token is not expired. `responseIsCodexAuthFailure` in
`src/codex/responses_runners.cpp` distinguishes that case from an expired-token
403. Existing regression cases in `tests/codex_auth_cache_part1_test.cpp`
("Codex responses return a raw 403 without sibling failover") and
`tests/codex_auth_cache_part3_test.cpp` ("a non-expired raw 403 during the bounded
retry never quarantines credentials") enforce that distinction. These are
source-level observations, not proof that Codex produced this historical error.
A bare 403 is not evidence of full-pool exhaustion or permission to spend on a
paid tier.

Continue with an owner-provided restricted replay or sanitized failure record
bound to this incident and revision: provider/route, model, response status and
error code, plus request/capture identity sufficient to correlate the failure.
Do not put tokens, authorization headers, synchronized auth files or private
request content in the issue. Distinguish a gateway policy denial from an
upstream denial before selecting a fix. Any live reproduction, credential
mutation or provider spend requires separate authorization; an authorized
recovery check must use authenticated `POST /v1/responses`, not health alone.
