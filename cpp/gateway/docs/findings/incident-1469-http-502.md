# Issue #1469: buffered Responses HTTP 502 investigation

## Finding and evidence boundary

Fingerprint `fe1de74a9d28eec85723a4e6efe63e8a039e215155af58235f02707fa2afd43c`
identifies this exact v1 classification, including **HTTP 502** and a
**non-streaming downstream observation**:

```json
{"endpoint":"/v1/responses","method":"POST","status":502,"stream":false,"completed":false,"framing_valid":true,"terminal":"http_error"}
```

The issue reports 62 observations from **September 30, 2026, 20:12:32.557 UTC**
through **October 24, 2026, 02:54:15.815 UTC**, at failing revision
`875869fd8e2eb42670932b1f72e38c2a945679da`. This is historical evidence, not a
current production probe or a replay at base revision
`6b5eb144e2e4e37543b8a94080a160058fc82824`.

The incident's artifact is **not available in this offline checkout**:

- Incident: `provider-057551a6-b729-44c3-8cbc-8877ea308c65`
- Reference: `artifact://sentinel/provider-057551a6-b729-44c3-8cbc-8877ea308c65/b0903d1d-7dec-4861-898b-dc43cc977697`
- Expected artifact SHA-256: `22b409bde7e445a586eb00ac0f04defbc2a580736187772e3fb0d25a56e4eac2`

No artifact digest verification or incident replay is claimed. The fingerprint
contains no provider, model, account identity, upstream status, response body or
attempt sequence. In particular, downstream `stream:false` does **not** exclude
an upstream SSE stream, and 62 matching observations need not share one cause.

## Why the rejected change does not resolve the incident

`sentinelIncidentClassification` in
[`src/sentinel/incident_outbox.cpp`](../../src/sentinel/incident_outbox.cpp)
hashes only the seven fields above. The historical TypeScript implementation at
the failing revision (`src/sentinel/incident-outbox.ts`) uses the same field order
and terminal normalization.

The historical `src/responses-buffered.ts` turns an upstream `error` event into a
502; the current
[`collectBufferedResponses`](../../src/responses_buffered.cpp) also does so.
Selecting a nested rather than a flat error payload improves diagnostics, but
cannot change this incident's status or fingerprint. This is only **one possible
path** to this group; the fingerprint does not establish that this path occurred.

[`inspectSentinelBufferedResponse`](../../src/sentinel/replay_observation.cpp)
observes an ordinary 502 error envelope as `http.error`, incomplete, with valid
buffered framing. Changing only its code/message therefore still matches the
incident. The existing synthetic SSE test demonstrates payload preservation, not
incident recovery. Do not fabricate a successful 200 or alter the Sentinel grouping merely to
make the alert disappear. Transient 5xx/network failures
must not authorize account rotation or advancement between paid tiers.

## Reproducible offline investigation

```sh
python3 -I -B cpp/gateway/tools/incident-fingerprint.py --compact \
  fe1de74a9d28eec85723a4e6efe63e8a039e215155af58235f02707fa2afd43c
python3 -I -B cpp/gateway/tools/test_incident_fingerprint.py
```

The first command prints the canonical JSON above. Tests independently hash
those bytes and check the shared native differential vectors. The observation
comparison tests show that body-only changes still match the **exact #1469
fingerprint**, and that both a successful observation and a different failure
(e.g. 503) leave this group. Leaving the group alone is not evidence of recovery.
These tests are deterministic controls, **not a replay of the missing artifact**.

The inspector now accepts a bounded local JSON file in native
`SentinelIncidentClassificationInput` shape:

```json
{"endpoint":"/v1/responses","method":"POST","observation":{"status":502,"stream":false,"completed":false,"framing_valid":true,"terminal_type":"http.error"}}
```

To compare an actual exported observation, use:

```sh
python3 -I -B cpp/gateway/tools/incident-fingerprint.py \
  fe1de74a9d28eec85723a4e6efe63e8a039e215155af58235f02707fa2afd43c \
  --observation /path/to/local-observation.json \
  --observation-sha256 "$OBSERVATION_SHA256"
```

With `--observation-sha256`, the tool verifies the exact observation bytes before
parsing. It emits only the safe classification, its fingerprint, the observation digest and
`matches_incident`. Exit 0 means a valid comparison report, **not recovery**.
Inputs over 64 KiB, ambiguous JSON and invalid field types fail closed without
printing paths or input contents. No network, state DB, provider call or process
execution is involved. It consumes an already-observed terminal; it does not
parse raw provider responses or perform inference replay.

## Remaining acceptance work

The Sentinel owner must obtain the referenced artifact and verify its exact
SHA-256 before inspecting it. Bind the captured request, upstream attempt trace,
final client observation and replay executable to the failing source/artifacts.
Use the gateway's supported OS confinement and recorded loopback transport for
replay; do not make live provider calls. Export the **actual final downstream
observation**, not one reconstructed from the desired outcome. Hash that export
separately: a transformed observation cannot use the original artifact's digest.

Determine whether the captured cause is an upstream HTTP rejection, an SSE
terminal failure, premature EOF, parsing/transport failure or another 502 path.
Only then choose a runtime correction and replay the same request/trace. A
recovery claim requires successful usable output and correct single accounting
settlement, not merely a changed fingerprint. **This investigation does not mark
the incident resolved.** No credentials, routing policy or production state were
changed on the basis of an unavailable capture.

## Local checks

The Python tests, exact-fingerprint CLI reproduction, Python syntax checks,
`python3 -B cpp/gateway/tools/links.py --check` and `git diff --check` are the
applicable offline checks. The supported native command
`CC=clang-21 CXX=clang++-21 bash cpp/gateway/tools/ci-build.sh --config debug responses_attempts_coverage`
stopped at configuration because pinned SQLite 3.54.0 is absent. No native tests
or incident replay are reported as passing, and no dependencies were installed.
