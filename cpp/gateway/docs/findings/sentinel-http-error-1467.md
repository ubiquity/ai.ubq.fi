# Incident #1467: buffered Chat Completions HTTP 400

## Disposition

The reported fingerprint identifies a **non-streaming HTTP 400** on
`POST /v1/chat/completions`. It does not identify the rejected request field,
model, provider, or error message. The root cause remains unconfirmed: the
referenced capture is not supplied in this offline checkout. This finding is
an investigation result, not evidence of a repaired or recovered service.

Do not change request schemas, model selection, credentials, retry policy, or
provider ordering on the basis of this fingerprint alone. A gateway validation
failure and an upstream HTTP 400 can have the same classification.

## Incident and source identity

- Issue: `ubiquity/ai.ubq.fi#1467`
- Incident: `provider-84455a3e-795c-4343-b519-cec672f5021a`
- First and last observation: `1790237123644` ms, or
  `2026-09-24T08:05:23.644Z`; reported count: `1`.
- Reported failing revision: `aac3b2c3100ef9a31a3163e1c9e07f174a74bbe3`.
- Investigated checkout: `be0ac6d3c8bc81a4b1dae58885804c02d539390d`.
- Fingerprint:
  `e6e96c5f761b86f91024ca0c36b4c1b03717210111e4f0fa7787b5b47ac6b3e3`.
- Capture reference:
  `artifact://sentinel/provider-84455a3e-795c-4343-b519-cec672f5021a/a3cb41e8-b27a-4b44-a186-c4aeb5c99bfe`.
- Expected capture digest (from the issue, **not independently verified**):
  `d82633febd4112bcc76099bf28304bba5aad5ef5dc17e9e6afa42ddc4a672ad7`.

The failing revision used the TypeScript gateway. Its fingerprint contract is
available locally with:

```sh
git show aac3b2c3100ef9a31a3163e1c9e07f174a74bbe3:src/sentinel/incident-outbox.ts | sed -n '364,410p'
```

`sentinelIncidentClassification` serializes seven safe fields in a fixed order,
and `sentinelIncidentFingerprint` hashes those UTF-8 JSON bytes with SHA-256.
The current native equivalent is in
`cpp/gateway/src/sentinel/incident_outbox.cpp` and preserves that contract.
Neither contract includes request content or an upstream error body.

## Offline fingerprint reproduction

This uses only Python's standard library, without credentials, network access,
or a running gateway:

```python
import hashlib
import json

classification = {
    "endpoint": "/v1/chat/completions",
    "method": "POST",
    "status": 400,
    "stream": False,
    "completed": False,
    "framing_valid": True,
    "terminal": "http_error",
}
canonical = json.dumps(classification, separators=(",", ":"))
fingerprint = hashlib.sha256(canonical.encode("utf-8")).hexdigest()
assert fingerprint == (
    "e6e96c5f761b86f91024ca0c36b4c1b03717210111e4f0fa7787b5b47ac6b3e3"
)
print(canonical)
print(fingerprint)
```

The matching classification rules out a 5xx or SSE-framing incident for this
fingerprint. `framing_valid=true` on a non-streaming observation does **not**
prove that an SSE stream worked. `completed=false` records the failed
observation; it does not prove where generation or request validation stopped.
The count of one does not establish recurrence or reproducibility.

## Relevant error paths

At the failing revision, `src/chat/envelope.ts` returns HTTP 400 for invalid
bodies, unknown request arguments, and invalid options or message conversion.
It also passes upstream HTTP failures through
`respondChatCompletionsUpstreamHttpFailure` and
`toOpenAiUpstreamErrorResponse`. The corresponding current native paths are
`cpp/gateway/src/chat/envelope.cpp` and `cpp/gateway/src/upstream_wire.cpp`.
Thus, HTTP 400 alone is not proof of caller error or of a gateway defect.
No particular validation branch or provider can be blamed from the supplied
metadata, and changing an unrelated current branch would not reproduce the
historical failure.

## Evidence needed to complete the investigation

The artifact owner must supply the referenced capture through the approved
reader, verify its digest and binding to the failing revision, and retain
secrets and prompt content outside the public issue. Extract only the redacted
error `type`, `code`, `param`, and diagnostic message, the response status and
provider identity headers, and the minimum request shape needed to distinguish
local validation from upstream rejection. Do not supply authorization headers,
tokens, or synchronized authentication files.

Use that evidence to construct a credential-free, loopback-mocked regression
at the responsible validation or provider-projection boundary. Preserve valid
OpenAI fields and existing error behavior, and change runtime code only after
identifying the actual incompatibility. Artifact retrieval and any live
inference or production recovery verification were not performed here.
