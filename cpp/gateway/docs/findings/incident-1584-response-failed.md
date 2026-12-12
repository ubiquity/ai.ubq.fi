# Incident #1584: duplicate historical HTTP 400 classification

Investigated offline on December 12, 2026, at base
`9ee7235d31292a89202355375ac055682322b9dd`.

## Verified evidence

The supplied incident ID `provider-e3f83618-0824-4be3-aead-d6dde3c31e7d`,
fingerprint, failing revision `017626879c6df257cf8b74c3dc827686695cf685`,
observation window and count of two repeat the report investigated in
[incident #1456](incident-1456-response-failed.md) and corrected in
[incident #1522](incident-1522-response-failed.md). This report supplies no new
private evidence: both evidence-reference fields are null.

The offline fingerprint lookup and an independent SHA-256 calculation confirm
that `4997bf62c2bf94ff4b5592dc053cea95303895f322df8fd880df2733f7bfc553`
hashes these exact canonical bytes:

```json
{"endpoint":"/v1/chat/completions","method":"POST","status":400,"stream":false,"completed":false,"framing_valid":true,"terminal":"response_failed"}
```

The supplied timestamps convert to September 20, 2026, from 06:09:32.661 UTC
through 06:09:48.117 UTC, not the investigation date. These fields classify the
observed response, not necessarily the client's requested streaming mode. They
identify neither the selected provider nor the reason for the HTTP 400.

## Disposition

At the reported failing revision, `respondChatCompletionsUpstreamHttpFailure`
in `src/openai.ts` recorded `response.failed` before normalizing a non-successful
upstream HTTP response. That path did not require observing a failed SSE event.
This explains the misleading classification, not the upstream refusal itself.

The supplied base already includes correction `16a2b39dd` from #1522. The native
[`src/chat/envelope.cpp`](../../src/chat/envelope.cpp) records `http.error` for
that HTTP-failure path, while retaining `response.failed` for accounting
settlement. Sentinel maps `http.error` to `http_error`; actual failed SSE
terminals retain `response.failed`. Existing regressions in
[`tests/openai_compat_part11_test.cpp`](../../tests/openai_compat_part11_test.cpp)
cover HTTP 400 with both client streaming settings, preserved normalized errors
and retry headers, and a genuine failed SSE terminal retaining its classification.

No additional runtime change is justified by this duplicate report. Diagnosing
the original refusal requires an authorized owner's identity-verified private
capture or retained telemetry for the reported revision and window, including
the selected provider, normalized error code/parameter and attempt sequence.
Do not publish raw requests, error bodies or credentials. No live recovery,
deployment, credential mutation or provider/model/retry-policy change is claimed
or attempted.

## Validation

- `python3 -I -B cpp/gateway/tools/incident-fingerprint.py --compact
  4997bf62c2bf94ff4b5592dc053cea95303895f322df8fd880df2733f7bfc553`:
  matched the canonical classification above. Independently verified the hash
  and converted both timestamps with the Python standard library.
- `git merge-base --is-ancestor 16a2b39dd HEAD`: passed; inspected the historical
  TypeScript path, current native correction and existing regression assertions.
- `python3 -B cpp/gateway/tools/links.py --check`: passed.
- `bash cpp/gateway/tools/ci-build.sh --config debug openai_compat_part11`, with
  an empty home, fresh temporary directory and credential-free environment:
  blocked before compilation/execution by the missing required SQLite 3.54.0
  prefix. No dependencies were installed or tests run outside confinement.
- `git diff --check` and whitespace checking of the new file: passed.
  This change is documentation-only; C++ formatting, lint and type checks do not
  apply.
