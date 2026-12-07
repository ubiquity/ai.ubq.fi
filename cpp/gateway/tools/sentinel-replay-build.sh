#!/usr/bin/env bash
# Build only the fixed Sentinel replay consumer target. This is the portable
# hosted-runner path: it uses the distribution compiler and libraries instead
# of the production-qualified SDK, and it never builds or launches the gateway.
set -euo pipefail
if [[ $# -gt 1 ]]; then
  echo "usage: sentinel-replay-build.sh [output]" >&2
  exit 2
fi
gateway=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd)
output=${1:-$gateway/.data/sentinel-replay/sentinel-replay}
build=${SENTINEL_REPLAY_BUILD_DIR:-${TMPDIR:-/tmp}/sentinel-replay-build}
evidence=${SENTINEL_REPLAY_EVIDENCE_DIR:-${TMPDIR:-/tmp}/sentinel-replay-evidence}
mkdir -p "$(dirname -- "$output")" "$evidence"
export UOS_GATEWAY_BUILD_EVIDENCE="$evidence"
export UOS_GATEWAY_TOOL_ROOT=${UOS_GATEWAY_TOOL_ROOT:-/usr}
cmake -S "$gateway" -B "$build" -G Ninja \
  -DCMAKE_BUILD_TYPE=Debug \
  -DCMAKE_C_COMPILER="${CC:-cc}" \
  -DCMAKE_CXX_COMPILER="${CXX:-c++}" \
  -DUOS_GATEWAY_TESTS=OFF
cmake --build "$build" --target sentinel-replay --parallel "${SENTINEL_REPLAY_JOBS:-4}"
install -m 0755 "$build/sentinel-replay" "$output"
"$output" --selftest >/dev/null
printf '%s\n' "$output"
