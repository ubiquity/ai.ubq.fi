# Incident #1567: duplicate historical HTTP 400 classification

Investigated offline on December 11, 2026, at base
`a004bc6d5c26a7b0847ce8a8a87387a64882710b`.

## Verified evidence

The supplied incident ID `provider-e3f83618-0824-4be3-aead-d6dde3c31e7d`,
fingerprint, failing revision `017626879c6df257cf8b74c3dc827686695cf685`,
observation window and count of two match the reports for
[issue #1559](incident-1559-response-failed.md) and
[issue #1522](incident-1522-response-failed.md). The observations occurred on
September 20, 2026, from 06:09:32.661 UTC through 06:09:48.117 UTC, not on the
investigation date.

The offline fingerprint lookup and an independent SHA-256 calculation match
`4997bf62c2bf94ff4b5592dc053cea95303895f322df8fd880df2733f7bfc553`
to these exact canonical bytes, without a trailing newline:

```json
{"endpoint":"/v1/chat/completions","method":"POST","status":400,"stream":false,"completed":false,"framing_valid":true,"terminal":"response_failed"}
```

This identifies an HTTP 400 response, not its cause or selected provider/model.
`stream: false` describes the observed response, not necessarily the requested
streaming mode. Both evidence-reference fields are null.

## Disposition

At the reported failing revision, `src/openai.ts` recorded `response.failed`
when normalizing unsuccessful upstream HTTP responses. This explains how the
label could accompany HTTP 400 without a failed SSE terminal; it does not prove
which path handled these two requests or why the upstream refused them.

The supplied base already includes the #1522 correction in
[`src/chat/envelope.cpp`](../../src/chat/envelope.cpp): HTTP refusals record
`http.error`, while the accounting lifecycle retains its failed-attempt terminal.
[`tests/openai_compat_part11_test.cpp`](../../tests/openai_compat_part11_test.cpp)
already covers HTTP 400 for both client streaming settings and an actual failed
SSE terminal retaining `response.failed`. No additional runtime change is
justified by this duplicate report, and it is not evidence of a post-fix recurrence.

The original refusal remains unexplained. An authorized owner needs an
identity-verified private capture or retained telemetry for the reported revision
and observation window, including the selected provider/model, normalized error
code/parameter and attempt sequence. Do not publish raw requests, error bodies
or credentials. No live recovery, deployment, credential mutation or policy
change was attempted or established.

## Validation

- `python3 -I -B cpp/gateway/tools/incident-fingerprint.py --compact
  4997bf62c2bf94ff4b5592dc053cea95303895f322df8fd880df2733f7bfc553`:
  matched the canonical classification above. Python standard-library checks
  independently verified the hash and converted both timestamps to UTC.
- `python3 -B cpp/gateway/tools/links.py --check`: passed.
- `bash cpp/gateway/tools/ci-build.sh --config debug openai_compat_part11`, with
  an empty home, fresh temporary directory and credential-free environment:
  blocked before compilation/execution because Ninja is unavailable. No
  dependencies were installed or tests run outside the supported confinement.
- `git diff --check`: passed. This change is documentation-only.

## Issue #1576 follow-up

Rechecked offline on December 11, 2026, at base
`6c6ccfd437f58d109df915d175408ef72eafd815`. Issue #1576 repeats the exact
incident ID, fingerprint, failing revision, count and September 20 observation
window above; both evidence-reference fields are still null. It supplies no new
capture or post-fix observation. Treat it as another report of this historical
incident, not evidence that the current gateway emitted a failed SSE terminal.

The fingerprint lookup and an independent standard-library SHA-256 calculation
again matched the canonical HTTP 400 classification above. Inspection of
`src/openai.ts` at the failing revision confirmed that
`respondChatCompletionsUpstreamHttpFailure` recorded `response.failed` before
normalizing the HTTP error. The current native handler and the existing HTTP/SSE
regression cases retain the #1522 correction. No additional runtime change is
justified; the original refusal still requires the private evidence described
above.

Follow-up checks:

- `python3 -I -B cpp/gateway/tools/incident-fingerprint.py --compact
  4997bf62c2bf94ff4b5592dc053cea95303895f322df8fd880df2733f7bfc553`: matched.
  Independent SHA-256 and UTC timestamp checks also passed.
- `python3 -B cpp/gateway/tools/links.py --check`: passed.
- `CC=clang-21 CXX=clang++-21 UOS_CI_JOBS=2
  UOS_CI_BUILD_DIR="$TMPDIR/response-failed-build"
  bash cpp/gateway/tools/ci-build.sh --config debug chat_completions`: blocked
  before compilation/execution because the required SQLite 3.54.0 installation
  is unavailable. No dependencies were installed or confinement bypassed.
- `git diff --check`: passed. This follow-up changes documentation only.

## Issue #1578 follow-up

Rechecked offline on December 12, 2026, at base
`29cd31d49a46dbd95a3483ffc887b309c1c7e11c`. Issue #1578 repeats the incident
ID, fingerprint, failing revision, count and September 20, 2026 observation
window (06:09:32.661–06:09:48.117 UTC) above. Both evidence-reference fields
remain null; the report provides no new capture or post-fix observation.

The fingerprint lookup and independent SHA-256 calculation again matched the
canonical HTTP 400 classification above. Direct inspection of `src/openai.ts`
at the failing revision confirmed that its HTTP-failure handler recorded
`response.failed`. The current native handler records `http.error` while
preserving the failed accounting lifecycle. Existing regression cases cover
both client streaming settings and preserve `response.failed` for an actual
failed SSE terminal. No additional runtime change is justified by this duplicate.
The original upstream refusal remains unexplained and needs the identity-verified
private evidence described above; no live recovery was attempted or established.

Follow-up checks:

- The offline fingerprint lookup, independent SHA-256 calculation and UTC
  timestamp conversion passed.
- `python3 -B cpp/gateway/tools/links.py --check`: passed.
- `env -i PATH="$PATH" HOME="$scratch/home" TMPDIR="$scratch/tmp"
  CC=clang-21 CXX=clang++-21 UOS_CI_JOBS=2 UOS_CI_BUILD_DIR="$scratch/build"
  bash cpp/gateway/tools/ci-build.sh --config debug openai_compat_part11`, with
  `$scratch` a fresh temporary directory outside the checkout and an empty home:
  blocked before compilation/execution because the required SQLite 3.54.0
  installation is unavailable. No dependencies were installed or confinement
  bypassed.
- `git diff --check`: passed. This follow-up changes documentation only.

## Issue #1581 follow-up

Rechecked offline on December 12, 2026, at base
`5b4f775f09f61b88e5e728abb3a9fe16a1c8445b`. Issue #1581 repeats the same
incident ID, fingerprint, failing revision, count and September 20, 2026
observation window (06:09:32.661–06:09:48.117 UTC). Both evidence-reference
fields remain null. It supplies no new capture or post-fix observation.

The offline fingerprint lookup and an independent SHA-256 calculation match the
canonical HTTP 400 classification above; both timestamps were independently
converted to UTC. Inspection of `src/openai.ts` at the failing revision confirms
that its HTTP-failure handler recorded `response.failed`. The current native
handler already records `http.error` while retaining the failed accounting
terminal. Existing regression cases cover HTTP 400 for both client streaming
settings and retain `response.failed` for an actual failed SSE terminal.

No additional runtime change is justified by this duplicate report. The original
HTTP 400 cause remains unknown and requires the identity-verified private capture
or retained telemetry described above. No live recovery, deployment, credential
mutation or provider/model policy change was attempted or established.

Follow-up checks:

- The offline fingerprint lookup, independent SHA-256 calculation and UTC
  timestamp conversion passed.
- `python3 -B cpp/gateway/tools/links.py --check`: passed.
- `env -i PATH="$PATH" HOME="$scratch/home" TMPDIR="$scratch/tmp"
  CC=clang-21 CXX=clang++-21 UOS_CI_JOBS=2 UOS_CI_BUILD_DIR="$scratch/build"
  timeout 180 bash cpp/gateway/tools/ci-build.sh --config debug openai_compat_part11`,
  with `$scratch` a fresh temporary directory outside the checkout and an empty
  home: blocked before compilation/execution because the required SQLite 3.54.0
  installation is unavailable. No dependencies were installed or confinement
  bypassed.
- `git diff --check`: passed. This follow-up changes documentation only.
