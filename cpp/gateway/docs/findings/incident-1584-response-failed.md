# Incident #1584 and duplicate reports: historical HTTP 400 classification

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

## Issue #1591 follow-up

Reinvestigated offline on December 12, 2026, at supplied base
`615b50a1c9342534a08c3459a9754a9b907bcec4`. Issue #1591 repeats the same
incident ID, fingerprint, failing revision, September 20 observation window,
count of two and null evidence-reference fields as #1584. It supplies no new
observation or private capture from which to diagnose the original HTTP 400.

An unconstrained `incident-fingerprint.py --compact --matches` lookup returns
exactly one v1 classification: the canonical HTTP 400 classification above.
Independent standard-library SHA-256 and UTC timestamp checks agree. The
historical TypeScript HTTP-failure handler at the supplied failing revision
records `response.failed` without requiring any SSE terminal, while the current
native handler records `http.error` and preserves failed accounting settlement.
Corrective commit `16a2b39ddaa42c0011ba1b55a246e34c8bbab95e` is an ancestor of the
supplied base; the existing HTTP-400 and genuine-failed-SSE regressions remain
registered and unchanged.

Disposition: duplicate of the historical incident, with the classification
correction already present in this checkout. Commit ancestry does not establish
which release is deployed or whether the upstream refusal has recovered. Do not
infer a selected provider, introduce retries or change routing from this digest.
The authorized owner's private capture request described above remains necessary
to diagnose the refusal; no additional runtime change is justified by #1591.

Follow-up validation: fingerprint lookup, independent hash/timestamp checks,
`git merge-base --is-ancestor 16a2b39dd HEAD`, the full
`python3 -B cpp/gateway/tools/links.py --check` registration gate, relative-link
checks and `git diff --check` passed. The credential-free, empty-home, fresh-temp
`ci-build.sh --config debug openai_compat_part11` attempt stopped before build or
test execution because the required SQLite 3.54.0 prefix is absent. No isolation
was bypassed and no dependencies were installed. Only this finding changed;
C++ formatting, lint and type checks do not apply.

## Issue #1593 follow-up

Reverified offline on December 12, 2026, at supplied base
`f6b16cc30eed9352e880992230f94176663c3a37`. Issue #1593 repeats the same
incident ID, fingerprint, failing revision, September 20 observation window and
count of two. Both evidence-reference fields are still null. It provides no new
observation establishing a recurrence after the classification correction.

The unconstrained fingerprint lookup still returns exactly one v1 classification:
the HTTP 400 classification above. Independent SHA-256 and UTC timestamp checks
agree. Corrective commit `16a2b39ddaa42c0011ba1b55a246e34c8bbab95e` is an ancestor
of the supplied base. Inspection confirms the historical handler recorded
`response.failed` for HTTP failures, while the current handler records
`http.error` without changing failed accounting settlement. The HTTP-400 and
actual-failed-SSE regressions remain present and unchanged.

Disposition: duplicate historical report; no further runtime change is supported
by the supplied evidence. The original HTTP refusal still requires the authorized
owner's private evidence described above. Neither checkout ancestry nor this
fingerprint verifies the deployed release or live recovery.

Validation: fingerprint lookup, independent hash/timestamp checks, correction
ancestry and `python3 -B cpp/gateway/tools/links.py --check` passed. The focused
`ci-build.sh --config debug openai_compat_part11` attempt, with a credential-free
environment, empty home and fresh temporary directory, stopped before compilation
or test execution because the required SQLite 3.54.0 prefix is absent. No
confinement was bypassed or dependencies installed. Relative-link and whitespace
checks passed. This follow-up changes only this finding; C++ formatting, lint and
type checks do not apply.

## Duplicate #1597

Reverified offline on December 12, 2026, at supplied base
`6b8978185049e2f0bcb3ce3973939871f0e71468`. Issue #1597 repeats the
incident ID, fingerprint, failing revision, count of two and null evidence
references above. Independent SHA-256 and UTC timestamp checks confirm the
same non-streaming HTTP 400 classification and September 20 observation window;
this is not evidence of a new failure on December 12.

The reported revision's `respondChatCompletionsUpstreamHttpFailure` records
`response.failed` without requiring an SSE terminal. Corrective commit
`16a2b39ddaa42c0011ba1b55a246e34c8bbab95e` remains an ancestor of this base,
and the current native handler still records `http.error` for that path while
preserving failed accounting settlement. The existing `openai_compat_part11`
regressions cover both client streaming settings, normalized HTTP 400 errors,
retry headers and a genuine failed SSE terminal. No additional runtime or
provider-policy change is supported by this duplicate report. Checkout ancestry
does not establish the revision serving the public endpoint or live recovery;
the original HTTP refusal still requires the owner's private evidence described
above. No production request, credential mutation or deployment was performed.

Validation: the offline fingerprint lookup, independent digest/timestamp
checks, corrective-commit ancestry check, all 19 fingerprint diagnostic tests,
`python3 -B cpp/gateway/tools/links.py --check` and `git diff --check` passed.
The focused `bash cpp/gateway/tools/ci-build.sh --config debug
openai_compat_part11` attempt, with a credential-free environment, empty home
and fresh temporary directory, stopped before compilation or test execution:
the required SQLite 3.54.0 prefix is absent. No dependencies were installed and
no confinement was bypassed. This change only records the #1597 disposition;
C++ formatting, lint and type checks do not apply.

## Duplicate #1599

Reverified offline on December 12, 2026, at supplied base
`730af7f1c386345ccf83e04b09ae8f012c8c4f8f`. Issue #1599 repeats the same
incident ID, fingerprint, failing revision, count of two and null evidence
references. The unconstrained v1 lookup returns exactly one classification:
the HTTP 400 classification above. Independent SHA-256 and UTC timestamp checks
confirm observations on September 20, 2026, from 06:09:32.661 through
06:09:48.117 UTC, not a new observation on the investigation date. The observed
non-streaming response does not establish the client's requested streaming mode.

The historical TypeScript HTTP-failure handler records `response.failed`
without requiring a failed SSE terminal. Corrective commit
`16a2b39ddaa42c0011ba1b55a246e34c8bbab95e` is an ancestor of this base;
the native handler records `http.error` while preserving failed accounting
settlement. The existing HTTP-400 and genuine-failed-SSE regressions remain
unchanged. This duplicate supplies no evidence of a post-fix recurrence or a
specific provider/request defect, so no further runtime change is justified.
The original refusal still requires the authorized owner's private evidence
described above. Checkout ancestry does not verify the deployed release or live
recovery. No production request, credential mutation or policy change was made.

Validation: fingerprint lookup, independent digest/timestamp checks,
corrective-commit ancestry, `python3 -B cpp/gateway/tools/links.py --check`
and `git diff --check` passed. The focused
`bash cpp/gateway/tools/ci-build.sh --config debug openai_compat_part11`
attempt, with a credential-free environment, empty home and fresh temporary
directory, stopped before compilation or test execution because the required
SQLite 3.54.0 prefix is absent. No dependencies were installed or confinement
bypassed. This follow-up is documentation-only; C++ formatting, lint and type
checks do not apply.

## Duplicate #1602

Reverified offline on December 12, 2026, at supplied base
`414eee4ab1f2502c9ce8dba5fedcac9c7458098b`. Issue #1602 repeats the same
incident ID, fingerprint, failing revision, count of two, observation window and
null evidence references as #1584 and #1599. The unconstrained fingerprint
lookup again returns exactly one v1 classification: the HTTP 400 classification
above. Independent SHA-256 and UTC conversions confirm the September 20, 2026,
06:09:32.661–06:09:48.117 UTC observations, not a new December 12 failure.

The historical TypeScript handler records `response.failed` for an upstream
HTTP error without observing an SSE terminal. Corrective commit
`16a2b39ddaa42c0011ba1b55a246e34c8bbab95e` is already an ancestor of this base;
the current native handler records `http.error` and preserves failed accounting
settlement. The existing regressions cover HTTP 400 for both requested streaming
modes, preserved error details and retry headers, and a genuine failed SSE
terminal. No new runtime change is justified by this duplicate. The original
HTTP refusal and any deployed-release verification still require the authorized
owner's evidence described above; no live recovery is claimed.

Validation: fingerprint lookup, independent digest/timestamp checks, historical
and current handler inspection, corrective-commit ancestry, registration/link
check and whitespace check passed. The credential-free, empty-home, fresh-temp
`bash cpp/gateway/tools/ci-build.sh --config debug openai_compat_part11`
attempt stopped before compilation or execution because the required SQLite
3.54.0 prefix is absent. No dependencies were installed or isolation bypassed.
This follow-up is documentation-only; C++ formatting, lint and type checks do not
apply. No production, credential or provider-policy mutation was attempted.

## Duplicate #1605

Reverified offline on December 12, 2026, at supplied base
`7b637c5e3e84cf649a759499bcab31770a618e04`. Issue #1605 repeats the incident
ID, fingerprint, failing revision, count of two and null evidence references
above. The unconstrained fingerprint lookup returns exactly one classification:
the HTTP 400 classification above. Independent SHA-256 and UTC conversions
confirm observations on September 20, 2026, from 06:09:32.661 to 06:09:48.117 UTC,
not a new December 12 failure.

Corrective commit `16a2b39ddaa42c0011ba1b55a246e34c8bbab95e` is an ancestor of
this base. Inspection confirms the historical HTTP-failure handler recorded
`response.failed` without observing an SSE terminal; the current native handler
records `http.error` while retaining failed accounting settlement. The existing
HTTP-400 and genuine-failed-SSE regressions remain present and registered.

Disposition: duplicate historical report, not evidence of a post-fix recurrence.
No additional runtime change is justified. The original upstream refusal and
verification of the deployed release or live recovery still require the
identity-verified private evidence described above. No production request,
credential mutation, deployment or provider/model-policy change was attempted.

Validation: fingerprint lookup, independent hash/timestamp checks, all 19
fingerprint diagnostic tests, corrective-commit ancestry, the full
`python3 -B cpp/gateway/tools/links.py --check` registration gate, relative-link
checks and `git diff --check` passed. The credential-free, empty-home, fresh-temp
`bash cpp/gateway/tools/ci-build.sh --config debug openai_compat_part11` attempt
stopped before compilation or execution because the required SQLite 3.54.0
prefix is absent. No dependencies were installed or confinement bypassed.
Only this finding changed; C++ formatting, lint and type checks do not apply.

## Duplicate #1607

Rechecked offline on December 12, 2026, at supplied base
`78a66a9de30f67fcb711381bf4b9df17d1979ec3`. Issue #1607 repeats the same
incident ID, fingerprint, failing revision, count of two and null evidence
references as #1584. Its observation window is September 20, 2026,
06:09:32.661–06:09:48.117 UTC; it is not evidence of a December recurrence.

The fingerprint lookup and independent SHA-256 check again identify the HTTP 400
classification above. Inspection of the reported revision confirms that the
upstream HTTP-failure path recorded `response.failed` without requiring an SSE
terminal. Correction `16a2b39dd` is already an ancestor of this base, and the
native path still records `http.error` separately from failed lifecycle
settlement. Existing regressions retain HTTP 400 errors and retry headers for
both client streaming settings and preserve genuine failed-SSE classification.
No additional runtime change is justified by this duplicate. The original
upstream rejection still requires the authorized private evidence described
above; no live recovery or deployment is established.

Validation: fingerprint lookup, independent hash and UTC conversion,
corrective-commit ancestry, `python3 -B cpp/gateway/tools/links.py --check`
and `git diff --check` passed. The focused
`bash cpp/gateway/tools/ci-build.sh --config debug openai_compat_part11` attempt
used an empty home, fresh temporary directory and credential-free environment;
it stopped before compilation or test execution because the required SQLite
3.54.0 prefix is absent. No dependencies were installed or confinement bypassed.
C++ formatting, lint and type checks do not apply to this documentation-only edit.

## Duplicate #1610

Investigated offline on December 12, 2026, at supplied base
`d84678094f1199b24fd63ae19970412da35b17e3`. Issue #1610 repeats the incident
ID, fingerprint, failing revision, count of two and null evidence references
above. Independent SHA-256 verification and the unconstrained fingerprint lookup
confirm exactly one matching classification: HTTP 400, non-streaming, incomplete,
valid framing and `response_failed`. The supplied timestamps are September 20,
2026, 06:09:32.661–06:09:48.117 UTC, not a new December observation.

Inspection of `src/openai.ts` at the reported failing revision confirms that
`respondChatCompletionsUpstreamHttpFailure` recorded `response.failed` for an
upstream HTTP refusal without observing an SSE terminal. Correction
`16a2b39ddaa42c0011ba1b55a246e34c8bbab95e` is already an ancestor of this base:
the native HTTP-failure path records `http.error` separately from failed
accounting settlement. The registered `openai_compat_part11` regressions still
cover HTTP 400 for both client streaming settings, preserved error fields and
retry headers, and genuine failed-SSE classification.

Disposition: duplicate historical classification defect, already corrected in
this checkout; no additional runtime change is warranted. Neither the fingerprint
nor the null evidence references identify the selected provider or the reason for
the original HTTP 400. An authorized owner must supply identity-verified private
telemetry or a capture with the normalized error code/parameter and attempt
sequence to diagnose that refusal. Deployment and live recovery remain unverified;
no production requests, credential changes or provider/model-policy changes were
attempted.

Validation: fingerprint lookup, independent hash and UTC conversion, corrective
commit ancestry, all 19 fingerprint diagnostic tests and
`python3 -B cpp/gateway/tools/links.py --check` passed. The focused
`bash cpp/gateway/tools/ci-build.sh --config debug openai_compat_part11` attempt,
with an empty home, fresh temp and credential-free environment, stopped before
compilation or execution because SQLite 3.54.0 is absent from `/usr/local`.
No dependencies were installed or confinement bypassed. Relative-link validation
and `git diff --check` passed; C++ formatting, lint and type checks do not apply
to this documentation-only change.
