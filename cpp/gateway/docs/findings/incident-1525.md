# Incident #1525: Responses HTTP 402 and missing diagnostic projection

## What the supplied evidence establishes

This repeats incident `provider-b1df39f4-5203-41cc-b853-1d394d0229cc`,
observed at **2026-09-22 01:42:50.045 UTC**, on revision
`3661bcfd13a9c1b9056fe5dc1786bb49b18ad594`. The issue supplies no replay
reference or digest. The [earlier offline investigation](incident-1459.md)
recovered this fingerprint classification:

```json
{"endpoint":"/v1/responses","method":"POST","status":402,"stream":false,"completed":false,"framing_valid":true,"terminal":"error"}
```

It is a buffered HTTP 402, not evidence of a malformed HTTP 200 event stream.
The fingerprint does not encode the provider, model, upstream error code, or
whether a second paid tier was eligible. It cannot prove exhausted credits.
No inference waterfall, paid limit, admission, account, or model policy changes
are justified from this evidence alone.

## Concrete diagnostic defect and change

The native incident index retains a bounded `latest` classification even when
replay encryption is unavailable. However, the admin endpoint deliberately
projects only the frozen consumer fields and previously provided no way to read
that classification. The earlier investigation's recommendation to inspect the
retained classification therefore could not be followed through this endpoint.

An authenticated single-incident lookup can now explicitly opt in:

```text
GET /admin/sentinel/incidents?incident_id=provider-b1df39f4-5203-41cc-b853-1d394d0229cc&include=latest
```

The existing admin authorization boundary and `Cache-Control: no-store` apply.
Only this explicit request adds `data[].latest`: the stored observation time,
revision, provider, route, model, reasoning, failure kind, terminal category,
status and stream flag. These fields already pass the index's bounded validators;
the projection uses their typed serializer, not raw KV data. It exposes no
request/response bodies, headers, credentials, or capture storage keys.

Default responses retain their exact frozen wire shape. Invalid, empty,
duplicated, unknown, and unscoped include parameters fail closed before storage
access. Older rows without a retained classification return `latest: null`;
no provider or failure cause is reconstructed from the fingerprint. A latest
classification describes the most recently retained observation, not necessarily
the first observation in a recurring incident group.

## Recovery boundary

An authorized owner can use this lookup after release to inspect any retained
classification, then correlate its observation time and revision with terminal
logs or restricted replay evidence. The new lookup cannot recover missing
historical data. Production recovery still requires an authorized authenticated
request through `/v1/responses`; none was attempted here. The original upstream
cause remains unverified, and this change repairs investigation access rather
than claiming to fix an unidentified provider billing problem.

## Checkout validation (2026-12-10)

- The constrained offline fingerprint decoder returned exactly the classification
  above under a credential-free environment with a fresh home and temp directory.
- `python3 -B cpp/gateway/tools/links.py --check` passed for 461 native targets.
- `git diff --check` and the new document's whitespace check passed.
- `CC=gcc-14 CXX=g++-14 bash cpp/gateway/tools/ci-build.sh --config debug admin_api_keys_coverage_test`
  stopped at the missing SQLite 3.54.0 prerequisite. A warnings-as-errors syntax
  check of the changed source also stopped at missing `boost/json.hpp`.
- OS isolation probes independently failed: unprivileged namespaces are denied,
  and the supported sudo fallback is blocked by `no new privileges`. The new
  native regression cases were not executed unconfined; no native test pass is
  claimed. No dependencies were installed and no production request was made.
