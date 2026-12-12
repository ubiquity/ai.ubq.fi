#!/usr/bin/env bash
# SENTINEL_SOURCE=/path/to/pinned/sentinel bash sentinel_replay_scan_e2e.sh /path/to/sentinel-replay
# Requires Deno and the Linux fixture isolation used by tools/ci-build.sh.
set -euo pipefail

if [[ $# != 1 || -z ${SENTINEL_SOURCE:-} ]]; then
  echo 'Usage: SENTINEL_SOURCE=/path/to/pinned/sentinel bash sentinel_replay_scan_e2e.sh /path/to/sentinel-replay' >&2
  exit 2
fi
sentinel=$(realpath -e -- "$SENTINEL_SOURCE")
consumer=$(realpath -e -- "$1")
deno=$(command -v deno)
gateway=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd)
fixtures=$gateway/tests/fixtures/sentinel-replay-other
if [[ ! -f $consumer || ! -x $consumer ]]; then
  echo 'Provide the built sentinel-replay executable' >&2
  exit 2
fi
sentinel_pin=affbfb38178f32d5db17a77a50aa2e935c0b53ba

validate_sentinel() {
  local head status
  head=$(git -C "$sentinel" rev-parse --verify HEAD)
  status=$(git --no-optional-locks -c core.fsmonitor=false -C "$sentinel" status --porcelain --untracked-files=all)
  if [[ $head != "$sentinel_pin" || -n $status ]]; then
    echo "SENTINEL_SOURCE must be a clean checkout at $sentinel_pin" >&2
    exit 2
  fi
}

work=$(mktemp -d "${RUNNER_TEMP:-${TMPDIR:-/tmp}}/sentinel-replay-e2e.XXXXXXXX")
trap 'rm -rf -- "$work"' EXIT
trap 'exit 130' INT
trap 'exit 143' TERM
mkdir "$work/bin" "$work/scratch"
# Stage inputs so the isolation helper can hide the host /tmp.
cp --reflink=auto -- "$deno" "$work/bin/deno"
cp --reflink=auto -- "$consumer" "$work/bin/consumer"
cp -- "$fixtures/"{request,upstream,expected-stream,expected-buffered}.json "$work/bin/"

cat > "$work/bin/run" <<'SH'
#!/bin/sh
set -eu
exec /tmp/b/deno run --no-check --no-config --no-lock --no-remote --no-npm --no-prompt \
  --allow-read=/tmp/b,/tmp/sentinel --allow-net=127.0.0.1 \
  --allow-run=/tmp/b/deno,/tmp/b/consumer /tmp/b/run.ts
SH
chmod 700 "$work/bin/run"

cat > "$work/bin/run.ts" <<'TS'
import assert from "node:assert/strict";
import {
  baseMetadata,
  CAPTURED_AT_V2,
  craftWireCapture,
  REPLAY_PATH,
  standardBase64,
} from "../sentinel/tests/adapters/gateway/replay-composition-fixtures.ts";

const decoder = new TextDecoder();
const environment = {
  PATH: "/usr/bin:/bin",
  LC_ALL: "C.UTF-8",
  HOME: "/tmp/h",
  TMPDIR: "/tmp/t",
  DENO_DIR: "/tmp/t/deno",
  DENO_NO_UPDATE_CHECK: "1",
};
const consumer = "/tmp/b/consumer";

async function jsonCommand(program: string, args: string[], env: Record<string, string>) {
  const { code, stdout } = await new Deno.Command(program, {
    args, env, clearEnv: true, stdout: "piped", stderr: "inherit",
  }).output();
  assert.equal(code, 0, `${program} failed`);
  try {
    return JSON.parse(decoder.decode(stdout));
  } catch {
    throw new Error(`${program} emitted invalid JSON`);
  }
}

for (const [mode, verdict, classification, consumed] of [
  ["stream", "reproduced", "read_error", 5],
  ["buffered", "unsupported", "consumer_mime_unsupported", 0],
] as const) {
  const result = await jsonCommand(consumer, [
    "--request", "/tmp/b/request.json",
    "--upstream", "/tmp/b/upstream.json",
    "--expected", `/tmp/b/expected-${mode}.json`,
  ], environment);
  assert.deepEqual([result.verdict, result.class, result.chunks_consumed],
    [verdict, classification, consumed], `consumer ${mode} fixture`);
}

const request = JSON.parse(await Deno.readTextFile("/tmp/b/request.json"));
const upstream = JSON.parse(await Deno.readTextFile("/tmp/b/upstream.json"));
const expected = JSON.parse(await Deno.readTextFile("/tmp/b/expected-stream.json"));
const { status, stream, failure_kind } = expected;
// The frozen failure signature authenticates these fields in insertion order.
const sharedObservation = { status, stream, completed: false, terminal_type: null, failure_kind };
const clientObservation = { ...sharedObservation, framing_valid: true, provider_route: "chatgpt_codex" };
const metadata = baseMetadata({
  endpoint: request.endpoint,
  method: request.method,
  content_type: request.contentType,
  compatibility_headers: request.compatibilityHeaders ?? {},
  failure_signature: JSON.stringify(clientObservation),
  observation: { ...sharedObservation, synthetic_terminal_type: null, provider_route: "chatgpt_codex" },
  client_observation: clientObservation,
  upstream,
});
const key = new Uint8Array(32).fill(0x42);
const { manifest, chunks } = await craftWireCapture(key, metadata, new TextEncoder().encode(request.body));
const auth = { authorization: "Bearer synthetic-replay-fixture" };
let requests = 0;
const server = Deno.serve({ hostname: "127.0.0.1", port: 0, onListen() {} }, (request) => {
  requests++;
  const url = new URL(request.url);
  if (request.method !== "GET" || url.pathname !== REPLAY_PATH ||
      url.searchParams.get("limit") !== "1" || request.headers.get("authorization") !== auth.authorization) {
    return new Response(null, { status: 400 });
  }
  return Response.json({ data: [{ manifest, chunks }], cursor: null });
});
try {
  const host = `127.0.0.1:${server.addr.port}`;
  const scanEnv = {
    ...environment,
    SENTINEL_GATEWAY_AUTH_JSON: JSON.stringify(auth),
    SENTINEL_REPLAY_KEY_B64: standardBase64(key),
    GATEWAY_REPLAY_BASE_URL: `http://${host}`,
    GATEWAY_REPLAY_CONSUMER: consumer,
    GATEWAY_REPLAY_STATE_DIR: "/tmp/t/state",
    GATEWAY_REPLAY_NOW_MS: String(CAPTURED_AT_V2 + 1000),
    GATEWAY_REPLAY_LIMIT: "1",
    RUNNER_TEMP: "/tmp/t",
  };
  const envAccess = [...Object.keys(scanEnv), "GATEWAY_REPLAY_CONSUMER_UNAVAILABLE",
    "GITHUB_OUTPUT", "GITHUB_STEP_SUMMARY"].join(",");
  const report = await jsonCommand("/tmp/b/deno", [
    "run", "--no-check", "--no-config", "--no-lock", "--no-remote", "--no-npm", "--no-prompt",
    `--allow-env=${envAccess}`, `--allow-net=${host}`,
    `--allow-run=${consumer}`, `--allow-read=${consumer},/tmp/t`, "--allow-write=/tmp/t",
    "/tmp/sentinel/ops/gateway-replay-scan.ts",
  ], scanEnv);
  assert.equal(requests, 1, "replay export requests");
  assert.equal(report.results.length, 1, "scanner replay result count");
  const [result] = report.results;
  assert.deepEqual([result.verdict, result.class], ["reproduced", "read_error"], "scanner replay result");
  assert.deepEqual([report.scanned, report.replayable, report.replayed, report.counts.reproduced],
    [1, 1, 1, 1], "scanner replay counts");
  console.log(JSON.stringify(report));
} finally {
  await server.shutdown();
}
TS

namespace() {
  local binary=$1 uid=$2 gid=$3
  shift 3
  env -i PATH=/usr/bin:/bin LC_ALL=C.UTF-8 timeout --kill-after=5s 90s "$@" \
    --net --mount --pid --fork --mount-proc --propagation private --kill-child=SIGKILL -- \
    /usr/bin/python3 -I -B "$gateway/cmake/ci/isolate.py" "$work/scratch" "$work/bin" "$binary" \
    "$sentinel" sentinel "$parent_network" "$uid" "$gid" \
    '{"PATH":"/usr/bin:/bin","LC_ALL":"C.UTF-8","DENO_DIR":"/tmp/t/deno","DENO_NO_UPDATE_CHECK":"1"}'
}

validate_sentinel
parent_network=$(readlink /proc/self/ns/net)
if namespace :probe: 0 0 unshare --user --map-root-user >/dev/null 2>&1; then
  namespace run 0 0 unshare --user --map-root-user
elif (( EUID == 0 )); then
  namespace run 0 0 unshare
else
  namespace run "$(id -u)" "$(id -g)" sudo -n unshare
fi
