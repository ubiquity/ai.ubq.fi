# Incident #1461: non-streaming Chat Completions HTTP 403

Investigated offline on December 8, 2026, at checkout
`be0ac6d3c8bc81a4b1dae58885804c02d539390d`.

## Confirmed finding

The reported fingerprint identifies an HTTP **403**, not an unspecified 5xx or
streaming failure. Its exact canonical classification is:

```json
{"endpoint":"/v1/chat/completions","method":"POST","status":403,"stream":false,"completed":false,"framing_valid":true,"terminal":"http_error"}
```

SHA-256 of those UTF-8 bytes, **without a trailing newline**, is
`af076e1826e986e412a4f05570bb4b4a4425d1ccba3d414fa6d495ede476824b`,
exactly the issue fingerprint. Field order, endpoint normalization and terminal
classification come from `src/sentinel/incident-outbox.ts` at the reported failing
revision `4a0f1b21ece71fec53667d67a474a813530b0027`. The same classification contract
is preserved in the current native
[`incident_outbox.cpp`](../../src/sentinel/incident_outbox.cpp), in
`sentinelIncidentClassification` and `classifySentinelIncidentTerminal`.

The issue reports 72 observations between **September 22, 2026,
13:50:50.732 UTC** and **October 19, 2026, 06:11:55.644 UTC**. The classification
does not include a provider, model, principal, error code, response body or
headers. Matching fingerprints therefore do not establish that every observation
had the same underlying cause. `framing_valid: true` does not establish successful
inference; this classification explicitly has `completed: false`.

## Reproduce without credentials, third-party dependencies or network access

From the repository root, enumerate the bounded classification fields omitted
from the issue. This only hashes synthetic metadata; it does not read gateway
state or contact the inference endpoint.

```sh
python3 -B - <<'PY'
import hashlib
import itertools
import json

fingerprint = "af076e1826e986e412a4f05570bb4b4a4425d1ccba3d414fa6d495ede476824b"
matches = []
for status, stream, completed, framing in itertools.product(
    range(600), (False, True), (False, True), (False, True)
):
    if stream and not framing:
        continue  # This would classify as stream_framing, not http_error.
    classification = dict(
        endpoint="/v1/chat/completions", method="POST", status=status,
        stream=stream, completed=completed, framing_valid=framing,
        terminal="http_error",
    )
    canonical = json.dumps(classification, separators=(",", ":"))
    if hashlib.sha256(canonical.encode("utf-8")).hexdigest() == fingerprint:
        matches.append(canonical)
assert len(matches) == 1, matches
print(matches[0])
PY
```

## Runtime trace and limits of the evidence

The current native Chat Completions non-2xx path is
`respondChatCompletionsUpstreamHttpFailure` in
[`chat/envelope.cpp`](../../src/chat/envelope.cpp), followed by
`toOpenAiUpstreamErrorResponse` in
[`upstream_wire.cpp`](../../src/upstream_wire.cpp). It preserves the upstream HTTP
status while normalizing the error envelope. An upstream 403 can consequently
reach this endpoint unchanged. The existing case “Codex responses return a raw
403 without sibling failover” in
[`codex_auth_cache_part1_test.cpp`](../../tests/codex_auth_cache_part1_test.cpp)
explicitly protects against treating an unexplained 403 with a valid bearer as
permission to rotate accounts.

There are also explicit local 403 responses for disabled paid-provider routing
and a model not admitted by the key's paid-provider policy in
[`paid_fallback/health.cpp`](../../src/paid_fallback/health.cpp). The recovered
classification cannot distinguish these from an upstream or ingress refusal.
This trace describes the supplied checkout, not a replay of the older deployment.

The referenced capture
`artifact://sentinel/provider-facbcd60-b404-4c75-a76a-af05cffbdf03/7a15cc24-5f26-4554-aea4-7c60b459e393`
is not available in this checkout. Its stated evidence digest is
`ecda18826ad6c6bc24078ba5d31a14b631221fb127fdad4b0bc35c24a4e15c7e`.
The classification hash match is **not** verification of that capture digest.
No response payload, provider identity or request was supplied, so neither the
root cause nor current production recovery is established.

## Required continuation

1. Obtain the exact capture through the Sentinel owner's authorized artifact
   access and verify its bytes against the evidence digest. Keep credentials and
   raw request data private; do not attach bearer tokens or auth files to the issue.
2. Inspect the captured response's OpenAI error code/type and non-secret
   correlation headers, including `x-uos-upstream` when present, alongside the
   deployment identity and request model. Correlate with gateway logs to locate
   the refusal at ingress, gateway policy or provider. A missing provider header
   alone does not prove an ingress failure.
3. Reproduce the identified cause with a loopback fixture at the applicable
   source revision before changing runtime behavior. Preserve unexplained-403
   handling, provider ordering, paid limits and account ownership safeguards.
4. After an authorized repair, verify recovery through authenticated
   `POST /v1/chat/completions` with the affected client's request shape and confirm
   that existing clients still work. A health-route response alone is not proof.

No credentials, admission policy, fallback behavior or production state were
changed during this investigation. Keep the incident open pending the capture,
a demonstrated cause and authenticated inference recovery.
