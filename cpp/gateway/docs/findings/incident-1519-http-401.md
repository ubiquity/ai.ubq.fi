# Incidents #1519, #1544 and #1568: Gemini Responses returned HTTP 401 after admission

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

The fingerprint identifies a non-streaming HTTP 401 classification. Provider attribution and recovery require separate observations.

## Second observation and capture verification

Issue #1544 reports a second observation on December 10, 2026 at 21:45:03.357 UTC. The incident ID, fingerprint, and failing revision match #1519. These two observations alone do not establish how long the failure lasted.

On December 11, the on-host investigation matched each retained capture’s accounting record to its gateway request log and verified the SHA-256 of its stored ciphertext against the published digest. Each capture contained one chunk.

| Issue | Capture ID | Verified ciphertext SHA-256 |
| --- | --- | --- |
| #1519 | `8cf30c6c-b9e3-4871-a274-c9d763c079b7` | `b851d59c41c7a24b1a5aab5495646a647e250976cd1f009ed2695e06fd66fad0` |
| #1544 | `d81eb270-a2b1-4918-89cd-840823fca995` | `662e42041cb6eac991af60e111b5ae2765efdeee426512ef2ac7b221958d3077` |

Both requests passed gateway admission and reached Gemini dispatch on `POST /v1/responses` before returning 401. Dispatch occurred after 8 ms for #1519 and 1 ms for #1544. This rules out the gateway’s initial API-key check as the source. Neither journal entry records provider response-header timing or an upstream failure event, so the available telemetry cannot distinguish a local adapter rejection from a remote authentication rejection.

## Subsequent successful requests

At 22:27:02 UTC on December 10, the same gateway revision delivered a non-streaming request for the same Gemini model on the same route with HTTP 200, semantic output, and terminal `response.completed`. From immediately after the second failure through 13:19 UTC on December 11, 33 matching requests completed successfully (11 non-streaming and 22 streaming). These successes show the route and model could serve requests by 22:27:02 UTC. The investigation did not establish whether the later requests used the same account or credential, what caused the two failures, or whether that credential recovered.

[Redacted verification on issue #1544](https://github.com/ubiquity/ai.ubq.fi/issues/1544#issuecomment-7621786956)

## Issue #1568: duplicate aggregate report

An offline follow-up on December 11, 2026, at base
`a004bc6d5c26a7b0847ce8a8a87387a64882710b` matched #1568 to the same two
observations above:

- The incident ID, fingerprint and failing revision are unchanged.
- `count: 2`, `first_seen_at_ms: 1796847484842` and
  `last_seen_at_ms: 1796939103357` describe the #1519/#1544 observation window.
- `evidence_ref.ref` is
  `artifact://sentinel/provider-4979b1c6-347f-4443-bd68-dae0f4c34578/d81eb270-a2b1-4918-89cd-840823fca995`.
  Its capture ID and digest match the #1544 row above; this is not a third capture.

The fingerprint tool and an independent SHA-256 calculation of the canonical
JSON above both reproduce the supplied fingerprint. The classification's field
order and serialization were also checked against
`sentinelIncidentClassification` in `cpp/gateway/src/sentinel/incident_outbox.cpp`
at the failing revision. `stream: false` describes the observed response, not
necessarily the client's requested streaming mode.

Disposition: #1568 repeats #1519/#1544; it supplies no new failure observation or
evidence of a failure at the current base. No fresh capture inspection or live
request was performed for this follow-up; the Gemini attribution relies on the
previously recorded on-host verification above. The local-adapter-versus-remote
401 cause remains unresolved, and later route/model successes do not prove
recovery of the failing credential. No runtime, credential or authentication
policy change is justified by this duplicate report. Further diagnosis requires
sanitized adapter/upstream error evidence bound to the failing request and
revision; credential recovery requires separately authorized authenticated
inference on `/v1/responses` with the same account/credential association.

## Credential-remediation reminder

Before any future credential change, follow the repository's
[credential policy](../../../../AGENTS.md#credentials-and-service-ownership).
Confirm the exact account identity and ownership, access-token expiry, and which
clients or sessions share the credentials, without printing secrets. Treat OAuth
refresh or credential upload as a mutation and preserve unrelated accounts,
synchronized auth files, and API keys.
