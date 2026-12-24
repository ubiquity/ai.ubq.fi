# Native gateway memory with Codex CLI

The benchmark uses the sealed Release gateway and a fresh Bun/JSC KV fixture. The
C++ state writer uses the gateway's ordered tuple keys, typed records and atomic
KV writes. A loopback Responses endpoint supplies programmed SSE replies. The
real Codex CLI executes a patch and nine shell calls in a temporary workspace.
The mix also includes three single-turn reply shapes and a resume of the tool
session. The mock verifies the catalog instructions and the returned tool output.
The driver checks Codex's final text, delivery terminals and the active key's
durable usage after shutdown.

## Run on Ubuntu ARM64

Install the [CI dependencies](../../docs/CI.md), pinned SQLite and `patchelf`.
Install Heaptrack separately for profiling. Use a committed checkout and a fresh
scratch directory outside the checkout with about 1 GiB free per concurrent run.
The commands work with either the native Codex binary or the installed Codex
launcher when its adjacent package contains the native Linux ARM64 executable.

```sh
bench=cpp/gateway/bench
scratch=$(mktemp -d)
mkdir "$scratch/home" "$scratch/tmp"
env -i PATH=/usr/local/bin:/usr/bin:/bin LC_ALL=C.UTF-8 HOME="$scratch/home" TMPDIR="$scratch/tmp" \
  CC=clang CXX=clang++ UOS_CI_JOBS=4 UOS_CI_BUILD_DIR="$scratch/build" \
  bash cpp/gateway/tools/ci-build.sh --config release oss_gateway_http_test
receipt=$(find "$scratch/build" -name receipt.json -type f)

bash "$bench/codex_real/sqlite.sh" python3 -B "$bench/codex_real/build.py" \
  --receipt "$receipt" --out "$scratch/artifacts"
bash "$bench/codex_real/sqlite.sh" bash "$bench/request_path/isolated.sh" --codex-real \
  --package "$scratch/artifacts/package" --seed-state "$scratch/artifacts/seed-state" \
  --out "$scratch/memory" --codex "$(command -v codex)" --sessions 500
```

The package builder reuses the successful CI objects and verifies the archived
source before linking the selected Git identity. The private SQLite mount gives
the package's loader the CI library at the canonical distribution path. The
measurements run with loopback-only networking, empty homes, disposable Codex
state and synthetic credentials. Use `--version` to select the catalog's exact
version. The exercised CLI version is 0.171.0.

`results.json` and `samples.jsonl` include process RSS, anonymous RSS, peak
RSS, heap and anonymous mappings, and cumulative inference requests after every
session. `fixture.json` records the physical database inventory. `upstream.json`
records dispatched body sizes and tool counts. Add `--trim` for an end-of-run
`malloc_trim(0)` control. Use `--heaptrack --sessions 5` for one full mix
cycle. Select `--scripted --traffic idle`, `auth`, `catalog` or `replay`
for isolated attribution, using a fresh output directory each time. Omit
`--traffic` to run the complete scripted mix. [Measurements](../../docs/findings/cppgw-memory-2-20261121.md)

## CI memory budget

Exact-version catalog reads send the stored upstream ETag on a conditional request. The fixture answers matching validators with a bodyless 304, and the benchmark checks the served body digest and gateway ETag against the seed read. Concurrent reads may report `wait` when they share another request's revalidation or `stale` if the gateway's two-second coalesced wait expires before that refresh completes.

Run the same launch with `--check` in place of `--sessions 500`. The fixed
profile runs 20 sessions, checks health and terminal memory fields, and compares
ending anonymous RSS and peak RSS to the Release budgets of 17 MiB and 58 MiB.
It preserves the readings in `results.json` when either budget is exceeded.
Release shard 1 runs the check with the installed native CLI when available.
The scripted path uses the same state, reply types, tool history and limits
on images without the CLI. Select it locally by replacing `--codex <path>`
with `--scripted`. [CI workflow](../../../../.github/workflows/cpp-gateway-ci.yml)

For the concurrent retention check, use a new output directory and pass
`--scripted --check-burst`. Release shard 1 runs this check as well. It fetches
the exact-version catalog on eight connections per round and delivers 640
mixed-size streaming turns across 20 rounds. The check caps sampled glibc
free arena capacity at 24 MiB and idle anonymous RSS above live allocator
bytes at 9 MiB. Both gates use byte counts.

Use `--scripted --burst --sessions 60` for the longer comparison. The receipt
includes throughput, p50 and p95 request latency and gateway user and system
CPU. The optional `--trim` control adds a separate final trim checkpoint and
saves glibc's arena XML for attribution. [Allocator measurements](../../docs/findings/cppgw-memory-3-allocator-20261122.md)

For phase totals, pass the recorded `heaptrack.zst` to
`python3 -B cpp/gateway/bench/codex_real/profile.py <trace>`. It uses
`zstdcat` and groups live allocation bytes by the first matching frame on
each stack. Each phase's peak is taken independently across the trace.

The Release live-heap check uses four scripted API-key clients and the local
Lithos Chat Completions mock. It exercises the public `ubiquity/deepseek-flash`
Responses route with mixed 2 kB and 200 kB inputs, plus an exact-version Codex
catalog at `/v1/models?client_version=0.171.0`. The 389 kB synthetic catalog grows
to about 401 kB with the configured Lithos additions. It reads each response to completion
and measures allocator in-use bytes after batches of 50 and a brief quiet period. Buffered Responses
and the unversioned models list provide controls.

Use the same sealed package and isolated command above with
`--scripted --check-live-growth`. After warm-up, the sum of the largest
live-byte increases in the streamed and versioned lanes must stay within
1 MiB over 300 requests per lane. Use `--scripted --live-growth all --sessions 500`
for a longer comparison, or select `stream`, `buffered`, `versioned` or `public`
in `--live-growth` to profile one lane.
