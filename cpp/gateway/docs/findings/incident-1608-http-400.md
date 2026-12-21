# Incident #1608: POST HTTP 400, route not retained

Investigated offline on December 12, 2026, at base
`78a66a9de30f67fcb711381bf4b9df17d1979ec3`. The reported failing revision
`820fac6830742721e9ba80622940cf0f04a685c8` is available locally but is not an
ancestor of this checkout. Its incident classifier, fingerprint diagnostic and
root-route dispatch are identical to those in this checkout; this finding does
not assume the rest of the two revisions is identical.

## Verified observation

- Incident: `provider-a63bcb06-452c-462a-93b0-d52e8624b1f4`.
- Fingerprint: `3ef92d3745391307a3c15d3ecc6a10fca45180fdc4ff806b684d461d26d52cad`.
- First and last seen: **December 12, 2026, 17:26:19.837 UTC**
  (`1797096379837` milliseconds), with a reported count of one.
- Evidence reference:
  `artifact://sentinel/provider-a63bcb06-452c-462a-93b0-d52e8624b1f4/fdd35619-3fc0-48ad-a3de-bbcd3a930576`.
- Reported evidence digest:
  `9488cbce4fa425ab77ad886511b9f411d148100e024e6cc45246f635b1aa5ccd`.
  The artifact bytes are not supplied in this checkout; their digest and contents
  have **not** been verified. The reference alone is not a verified replay capture.

An unconstrained lookup across the complete Sentinel v1 classification domain
returns exactly one match. These are the canonical bytes hashed by the
fingerprint, independently checked with SHA-256:

```json
{"endpoint":"other","method":"POST","status":400,"stream":false,"completed":false,"framing_valid":true,"terminal":"http_error"}
```

This identifies a non-streaming observed HTTP 400, not a failed homepage GET or
an SSE framing failure. The response classification does not establish the
client's requested streaming mode. A single observation does not establish a
continuous outage or its scope.

## Source trace and attribution limit

At the failing revision,
[`normalizeSentinelIncidentEndpoint`](../../src/sentinel/incident_outbox.cpp)
strips the query and trailing slashes, then retains only `/v1/responses` and
`/v1/chat/completions`; every other value becomes `other`.
`sentinelIncidentClassification` hashes that normalized endpoint, normalized
method, observed status and four response-classification fields in the order
shown above. `classifySentinelIncidentTerminal` maps `http.error` to `http_error`.
The diagnostic implements the same bounded domain and serialization.

Consequently, neither `other` nor the issue's `https://ai.ubq.fi/` URL recovers
the actual request path. The homepage dispatcher in
[`handler/index.cpp`](../../src/handler/index.cpp) handles `GET` and `HEAD`,
whereas the recovered incident method is `POST`. Changing homepage asset
handling would not be an evidence-based repair for this report.

The fingerprint contains no provider, model, request ID, request body, upstream
status, error code or parameter. It cannot distinguish an expected invalid
request from a gateway regression or an upstream rejection. The failing
revision's catalog-change commit message alone does not establish causation.
No specific runtime defect or live recovery is established by the available
public fields.

## Evidence needed to continue

An authorized artifact owner must retrieve the referenced private evidence,
verify its digest using the publisher's artifact format and confirm that its
incident, request and deployed revision identities match this report. Retain
privately the actual method/path, request ID, normalized error type/code/parameter,
requested model and streaming setting, selected provider and attempt sequence,
and whether the 400 originated locally or upstream. Publish only a sanitized
causal summary, never credentials, raw prompts or raw error bodies.

Use that evidence to construct a minimal loopback regression through the
supported OS confinement before selecting a runtime fix. Existing validation
must continue rejecting genuinely invalid requests; do not suppress HTTP 400
incidents, broaden endpoint normalization or change provider/model/retry policy
merely to hide this fingerprint. Any live verification, provider spend,
credential mutation or deployment requires separate authorization. None was
performed in this investigation.

## Offline validation

```sh
python3 -I -B cpp/gateway/tools/incident-fingerprint.py --compact --matches \
  3ef92d3745391307a3c15d3ecc6a10fca45180fdc4ff806b684d461d26d52cad
python3 -B cpp/gateway/tools/links.py --check
git diff --check
```

The lookup returned only the classification above. An independent standard-library
check verified its canonical JSON hash and the UTC timestamp. The relevant
source files were compared directly with the failing revision. This change is
documentation-only; native compilation, C++ formatting and type checks do not
apply. An additional Linux confinement probe was refused with
`unshare: unshare failed: Operation not permitted`; no unconfined test fallback
was used. The private artifact and production behavior remain unverified.
