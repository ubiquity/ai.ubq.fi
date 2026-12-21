# Issue #1473: HTTP error investigation

## Disposition

Investigated on December 8, 2026 against checkout
`be0ac6d3c8bc81a4b1dae58885804c02d539390d`. The supplied incident does not
identify the failing HTTP request or its response status. The failure has **not
been reproduced or resolved**. No runtime, provider, credential, ingress or
service configuration change is justified by the available evidence.

## Incident and timeline

- Incident: `provider-ad69e53b-9ac7-469e-a116-682a0e395f14` (P2, six observations).
- Fingerprint: `da98a1c41a3e2d1d8d1abda8648d8a099304c4fd28fe147348ffb8fa1f405c51`.
- Reported endpoint and gateway base: `https://ai.ubq.fi/` and `https://ai.ubq.fi`.
- First observation: **October 14, 2026, 05:05:15.649 UTC**
  (`1791954315649`).
- Last observation: **December 7, 2026, 06:25:16.534 UTC**
  (`1796624716534`).
- Listed failing revision: `96bd8221c651376cf53ba867d4693c6b68b3c805`, committed
  November 30, 2026, 23:33:34 UTC: “test(gateway): finish reconciling frozen
  vectors with N-account pools”.

The first observation predates that commit. The metadata therefore cannot show
that all six observations occurred at that revision or that it introduced the
failure. The issue supplies no method, actual probe path, `Accept` header,
status, response body, selected provider or model. In particular, the URL alone
does not establish that the failing request was a homepage GET rather than a
request made relative to the gateway base.

## Verified source behavior

- [`handleStaticRoute`](../../src/handler/index.cpp) dispatches GET and HEAD for
  `/` and `/index.html` before authentication, live routes and terminal inference
  routes. HEAD uses the corresponding root response without its body. Changing
  provider selection or refreshing credentials is not a supported remedy for a
  homepage failure based on this source trace.
- [`handleRoot`](../../src/static.cpp) serves HTML by default, including for
  `Accept: */*`. It also supports Markdown and JSON discovery. Unsupported media
  preferences intentionally return **406** with `error.code: not_acceptable`;
  this must not be converted into an unconditional success. JSON discovery reads
  KV to describe the authentication mode; HTML and Markdown do not use that
  branch. Asset initialization still requires the selected runtime resources.
- The gateway's own
  [`classifySentinelIncidentTerminal`](../../src/sentinel/incident_outbox.cpp)
  maps `http.error` to `http_error` without identifying an HTTP status or cause.
  This explains why the category alone is insufficient; it does not establish
  how the standalone Sentinel classified this particular provider incident.
- The native [HTTP handler boundary](../../src/runtime/http.cpp) can return a
  plain-text **500** (`Internal Server Error`) for an exception before headers
  are sent, with transport classification `transport_handler_error`. A missing
  resource, an intentional 406, an inference error and a failure at public
  ingress require different evidence and must not be treated as one diagnosis.
- Existing [static asset tests](../../tests/static_assets_test.cpp) cover root
  representations, unacceptable media types and HEAD behavior. The
  [differential tests](../../tests/static_differential_test.cpp) also cover
  negotiation and asset responses. These are source observations, not a claim
  that the tests ran successfully here.

## Evidence required to continue

The referenced artifact is not present in this offline checkout:

- Ref: `artifact://sentinel/provider-ad69e53b-9ac7-469e-a116-682a0e395f14/69fd487d-1146-4816-882d-62ebfda1acef`.
- Expected digest: `5f87f9454af91781898b9a5b38d3567e5ecb8ef346fee49c133ed5bbfc7564b9`.
- Supervisor run: `47944835323` in `ubiquity-sentinel/sentinel`.

The Sentinel owner should provide the digest-verified evidence or a sanitized
extract containing the observation time, exact request method/path and relevant
headers (especially `Accept`), HTTP status, response content type and error
body, and observed runtime revision/identity. Exclude authorization headers,
cookies, tokens and private prompt content. If it was an inference probe, also
include its route, model, stream mode and provider/failure classification.

Use those facts to distinguish intentional request rejection, application
failure and ingress failure before choosing a regression test or runtime fix.
Do not disable content negotiation, weaken asset verification, rotate shared
credentials, advance provider tiers or activate a deployment to make this
unclassified incident disappear. A live inference replay or deployment remains
subject to the repository's separate authorization requirements.

## Local verification

- `python3 -B cpp/gateway/tools/links.py --check`: passed the native registration
  gate.
- `bash cpp/gateway/tools/ci-build.sh --config debug static_differential_test.cpp`
  (with an external `UOS_CI_BUILD_DIR`): blocked at preflight because the required
  SQLite 3.54.0 headers and library are not installed at the default explicit
  prefix. No native test execution or unrestricted fallback was attempted; no
  dependencies were downloaded.
- All six relative source links resolve; the report has no trailing whitespace.
- `git diff --check`: passed for this documentation-only change.
