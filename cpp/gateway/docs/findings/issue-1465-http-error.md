# Issue #1465: Responses HTTP error investigation

## Evidence established offline

Incident `provider-53f38176-1904-4a8b-947d-77d41c332a5a` groups two
observations between **2026-09-24 06:54:57.299 UTC** and
**2026-09-24 08:43:42.234 UTC**. The supplied failing revision is
`aac3b2c3100ef9a31a3163e1c9e07f174a74bbe3`.

The fingerprint is not a hash of the request payload. At that revision,
`src/sentinel/incident-outbox.ts:392-408` hashes a canonical, bounded HTTP
classification. The native implementation retains that algorithm in
`src/sentinel/incident_outbox.cpp` (`sentinelIncidentClassification`).
Enumerating its finite status/boolean inputs gives this exact match:

```json
{"endpoint":"/v1/responses","method":"POST","status":500,"stream":false,"completed":false,"framing_valid":true,"terminal":"http_error"}
```

Reproduce the match without network access or credentials:

```sh
python3 -B - <<'PY'
import hashlib, json
classification = dict(endpoint="/v1/responses", method="POST", status=500,
                      stream=False, completed=False, framing_valid=True,
                      terminal="http_error")
encoded = json.dumps(classification, separators=(",", ":"))
assert hashlib.sha256(encoded.encode()).hexdigest() == (
    "d030cf1599178071ef507b1bbff4f7d6fc03798096fbf4a397e07a56efcd1b09")
print(encoded)
PY
```

This establishes a **non-streaming HTTP 500**, not a framing failure. It does
not establish the provider, model, error code, payload, or why the request
failed. In particular, Sentinel's `http_error` category is not the Responses
attempt trigger named `http_error`: a 500 takes the `http_5xx` attempt branch
and is already eligible for transient-failure handling in
`src/responses_attempts.cpp`. Changing statuses or waterfall eligibility on
the strength of this incident metadata would be speculative.

## Concrete diagnostic defect and correction

The previous candidate put a bounded provider request ID only in the normalized
error's header. `finishTerminalResponse` passes responses through
`handler::http::withProviderRequestId`, which intentionally scrubs correlation
headers and rebuilds the canonical header from response telemetry. A header
alone therefore does not fix the missing-telemetry case.

Normalized upstream HTTP errors now attach their validated request ID,
status-derived failure kind (`upstream_http_5xx`, `upstream_http_4xx`, or
`upstream_http_error`) and parsed/default error code as response telemetry.
The enclosing `runWithResponseTelemetry` carries these diagnostics into its
final state only when dispatch telemetry has not supplied them and the
provider agrees (or was not set). Accounting, usage, completion, account
identity and existing dispatch diagnostics are not replaced. Metadata from a
discarded failure is not carried into a successful response. Terminal
scrubbing remains unchanged; arbitrary correlation headers are not trusted.

Regression coverage in `handler_terminal_admission_stage_test.cpp` exercises
missing dispatch telemetry through the enclosing telemetry, correlation and
terminal-log wrappers; existing-state/provider guards; and an authenticated
`POST /v1/responses` through `handleTerminalRoute` with a mock HTTP 500.
The terminal tests assert the client correlation header and classified log
fields while preserving the 500, error code and Retry-After header. This is a
diagnostic correction, **not a demonstrated cure for the original HTTP 500**.

## Remaining causal evidence and validation limits

The referenced `artifact://sentinel/.../95a825b7-ea16-4dde-b55a-66cc56c25313`
evidence was not supplied in this checkout. Root-cause attribution and a
causal replay require that artifact, verified against the supplied SHA-256
`44b5a167fdf73c317a8070465481f5097370c3b74858afd26868c7989c78c9a4`,
including the redacted request, response and provider diagnostics. The mock
regression is not represented as a replay of that unavailable payload. No
production request, credential mutation, provider spend or deployment was
performed.

The offline fingerprint check and native source-registration gate pass. The
focused supported CI driver was attempted with
`--config debug handler_terminal_admission_stage`; it stops at the missing
staged SQLite 3.54.0 prerequisite. Separate Clang syntax and clang-tidy checks stop at the
missing `boost/json.hpp` dependency. Thus native test execution and C++ type
validation remain unverified in this checkout; no dependencies were installed
and no isolation or dependency checks were bypassed.
