# Fixed consumer regression checks

The native build/self-test remains independent of Deno and Sentinel:

```sh
bash cpp/gateway/tools/sentinel-replay-build.sh /absolute/output/sentinel-replay
bash cpp/gateway/tools/ci-build.sh --config debug sentinel_upstream_providers
python3 -B cpp/gateway/tools/links.py --check
```

`gateway-replay-scan-test.ts` is an **opt-in external integration harness**, not
a replacement for those native checks. It requires an already available public
`ubiquity-sentinel/sentinel` checkout, its full 40-character commit pin, its
cached Deno dependencies, and the real built consumer. It does not download
source or install dependencies. The checkout must be clean and have the public
HTTPS origin.

Run it inside the qualified Linux fixture boundary described in
`../../docs/CI.md`: loopback-only network namespace, private temporary storage,
and an empty home. Unsupported confinement fails closed. The harness
additionally refuses any OS network interface other than loopback, clears the
subprocess environment, and gives the scanner access to only its loopback
fixture endpoint. The native consumer runs in the same OS network boundary.

The sole argument is a JSON configuration file with these fields:

- `sentinel_checkout`: absolute path to the existing public checkout.
- `sentinel_revision`: full expected public commit SHA, **not** a branch or a
  SHA discovered dynamically from HEAD.
- `consumer`: absolute path to the built native consumer.
- `deno_dir`: optional absolute path to an explicitly prepared offline Deno
  cache.
- `scanner_args`: array containing the CLI arguments documented by **that pinned
  scanner revision**. The executable and `ops/gateway-replay-scan.ts` entry
  point are fixed by the harness; only their arguments are configurable.
- `scanner_env`: object containing any environment settings required by that
  revision. Do not put real credentials or live service endpoints here.

The scanner's option names are deliberately not guessed across Sentinel
versions. Use these substitutions in its actual arguments/environment settings:

| Placeholder          | Fixture value                                           |
| -------------------- | ------------------------------------------------------- |
| `{base_url}`         | OS-assigned `http://127.0.0.1:<port>` export server     |
| `{admin_key}`        | Random, in-memory Bearer authentication for that server |
| `{replay_key}`       | Random, in-memory base64url replay encryption key       |
| `{consumer}`         | Real, explicitly selected native consumer executable    |
| `{gateway_checkout}` | This gateway checkout                                   |
| `{report}`           | Temporary JSON report output path                       |
| `{since}`, `{until}` | ISO timestamps bracketing the synthetic capture         |

Configure the scanner to use those fixture values, select one capture, enable
replay, and write its JSON report to `{report}` (or emit only that JSON on
stdout). For example, once the revision-specific configuration has been
prepared:

```sh
deno run --no-config --no-lock --cached-only --no-prompt \
  --allow-read --allow-write --allow-run --allow-net=127.0.0.1 \
  --allow-sys=networkInterfaces \
  cpp/gateway/tools/sentinel-replay/gateway-replay-scan-test.ts /absolute/integration-config.json
```

The harness first runs the consumer self-test and both committed MIME fixtures,
checking every expected result field (including five vs. zero consumed chunks).
It then serves a gzip/AES-256-GCM metadata-v3 capture containing the unchanged
version-2 positive trace, with authenticated `stream: true`. Its IV, ciphertext
chunks and replay key use unpadded base64url. Integrity uses the canonical
client failure signature, length-framed request/upstream HMAC fingerprint and
request-only case-group HMAC, with purpose-separated HKDF keys as in the native
decoder. Unexpected or unauthenticated HTTP requests fail the integration. It
executes the real scanner with `--cached-only`, checks `scanned=1`, `replayable=1`, `replayed=1`,
`counts.reproduced=1`, and `reproduced/read_error`, and only then prints a
bounded receipt containing the public pin and scanner/consumer hashes. Temporary
capture material is removed. No captured payload or authentication material is
printed.

The harness also has envelope/base64url round-trip, canonical HKDF/HMAC
known-answer and report-validation tests. The identity vectors use public key
bytes 0..31; changing the key or trace must change the fingerprint, while a
trace-only change must leave the request-only case group unchanged:

```sh
deno fmt --no-config --check cpp/gateway/tools/sentinel-replay/gateway-replay-scan-test.ts
deno lint --no-config cpp/gateway/tools/sentinel-replay/gateway-replay-scan-test.ts
deno check --no-config --no-lock --cached-only cpp/gateway/tools/sentinel-replay/gateway-replay-scan-test.ts
# Execute under the same supported OS fixture boundary:
deno test --no-config --no-lock --cached-only --allow-read=cpp/gateway/tests/fixtures \
  cpp/gateway/tools/sentinel-replay/gateway-replay-scan-test.ts
```

Adding or statically checking this harness is **not** evidence of an end-to-end
scanner pass: that requires its receipt from an actual pinned scanner execution.
