# Incident #1459: buffered Responses HTTP 402

## Evidence recovered offline

Incident `provider-b1df39f4-5203-41cc-b853-1d394d0229cc` was observed once at
**2026-09-22 01:42:50.045 UTC** (`1790041370045`), on recorded revision
`3661bcfd13a9c1b9056fe5dc1786bb49b18ad594`.
The supplied issue has no evidence reference or digest.

The fingerprint is not an opaque request identifier. Both the recorded revision's
`src/sentinel_incident_outbox.ts` and the current native
`src/sentinel/incident_outbox.cpp` hash the same bounded classification. Searching
that finite domain gives exactly one matching canonical JSON value:

```json
{"endpoint":"/v1/responses","method":"POST","status":402,"stream":false,"completed":false,"framing_valid":true,"terminal":"error"}
```

Its SHA-256 is
`feaa702a90e74f863885b3fbd42794e0c2749ec60e942171eab11e6d07aaecb1`.
Thus this was a buffered HTTP 402 error, **not an HTTP 200 SSE framing failure**.
`stream: false` describes the observed response, not necessarily the requested
stream setting.

## Limits and routing implications

The fingerprint does **not** encode provider, model, reasoning tier, upstream
error code, paid-provider eligibility, or the request/response body. It cannot
establish whether this was credit exhaustion, provider capacity rejection, or
another 402, nor whether another paid tier was configured and eligible.

Do not infer exhausted credits from 402 alone: the paid-provider health path
separates Surplus `insufficient_credit` proof from other Surplus 402 responses.
That quota-only classification is distinct from the paid routing loop's capacity
signals. Requiring credit exhaustion before every paid-tier transition would
change the existing capacity-failover contract and is not justified by this
incident. No routing, admission, account state, or paid limits were changed.

An authenticated owner investigation still needs the incident's retained latest
classification or replay (if available), or the corresponding terminal request
log, to identify the provider and failure kind. Without that evidence, a
provider-specific root cause or a verified production recovery cannot be claimed.

## Reproduction without credentials or production access

The diagnostic uses only the Python standard library and performs no network,
KV, environment, or credential reads. Constraints are optional; omitting them
searches the complete v1 classification domain. No match exits 1 rather than
guessing a provider or failure cause; invalid inputs exit 2.

Unfiltered invocations retain the shared diagnostic's bare classification output
(or canonical compact JSON with `--compact`). Constraints emit a
`{"fingerprint": ..., "matches": [...]}` report. Use `--matches` without constraints
to request that report for a complete-domain search; `--compact` also works with
match reports.

```sh
python3 -B cpp/gateway/tools/incident-fingerprint.py \
  feaa702a90e74f863885b3fbd42794e0c2749ec60e942171eab11e6d07aaecb1 \
  --endpoint /v1/responses --method POST --terminal error
```

Regression command: `python3 -B cpp/gateway/tools/test_incident_fingerprint.py`.
Run tooling checks with a credential-free environment and the supported OS
isolation. The tests cover the supplied fingerprint, domain/field-order parity
with native source, status boundaries, framing precedence, constrained and
`--matches` reports, and CLI failures.

## Checkout validation (2026-12-08)

- Constrained and full-domain diagnostic invocations both returned exactly the
  classification above, using a fresh home/temp and a credential-free environment.
- Python syntax compilation, `tabnanny`, new-file whitespace checks, and
  `python3 -B cpp/gateway/tools/links.py --check` passed (460 native targets).
- The regression suite could not execute in the required OS boundary: unprivileged
  `unshare` returned `Operation not permitted`; the supported sudo fallback was
  blocked by the host's `no new privileges` flag. It was not rerun unconfined.
- No authenticated inference, provider spend, credential mutation, or production
  state access was performed. Production recovery remains unverified.
