#!/usr/bin/env bash
# Frozen dispatch wrapper for the trusted repair replay port. It reads only
# `.sentinel-replay-input.json` and the two exact relative fixture paths that
# metadata names, then runs the fixed consumer. It prints the frozen test
# markers and causal/unavailable lines, never captured bytes.
set -euo pipefail
gateway=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/../.." && pwd)
consumer=${SENTINEL_REPLAY_CONSUMER:-$gateway/.data/sentinel-replay/sentinel-replay}
metadata=.sentinel-replay-input.json
if [[ ! -f "$metadata" ]]; then
  printf '%s\n' 'sentinel-replay-unavailable: replay input is unavailable'
  exit 2
fi
paths=$(python3 - "$metadata" <<'PY'
import json,sys
try:
    value=json.load(open(sys.argv[1]))
    paths=[]
    for key in ("requestPath","upstreamPath"):
        path=value[key]
        if not isinstance(path,str) or path.startswith('/') or '\\' in path or '\0' in path:
            raise ValueError
        parts=path.split('/')
        if any(part in ('','.','..') for part in parts):
            raise ValueError
        paths.append(path)
    if paths[0]==paths[1]:
        raise ValueError
    print(paths[0])
    print(paths[1])
except Exception:
    raise SystemExit(1)
PY
) || { printf '%s\n' 'sentinel-replay-unavailable: replay input is unavailable'; exit 2; }
request_path=$(printf '%s\n' "$paths" | sed -n '1p')
upstream_path=$(printf '%s\n' "$paths" | sed -n '2p')
test_ids=$(python3 - "$metadata" <<'PY'
import json,sys
try:
    value=json.load(open(sys.argv[1]))
    ids=value["testIds"]
    if not isinstance(ids,list) or not ids or len(ids)>64:
        raise ValueError
    for item in ids:
        if not isinstance(item,str) or not item or len(item)>64:
            raise ValueError
    print("\n".join(ids))
except Exception:
    raise SystemExit(1)
PY
) || { printf '%s\n' 'sentinel-replay-unavailable: replay input is unavailable'; exit 2; }
if [[ ! -x "$consumer" ]]; then
  "$gateway/tools/sentinel-replay-build.sh" "$consumer" >/dev/null
fi
expected=$(mktemp "${TMPDIR:-/tmp}/sentinel-replay-expected.XXXXXX")
trap 'rm -f -- "$expected"' EXIT
printf '%s\n' '{"capture_id":"dispatch","status":0,"failure_kind":"read_error","client_failure_kind":null,"terminal_type":"error","stream":true}' > "$expected"
set +e
report=$("$consumer" --request "$request_path" --upstream "$upstream_path" --expected "$expected" 2>/dev/null)
set -e
verdict=$(printf '%s' "$report" | python3 -c 'import json,sys; print(json.load(sys.stdin).get("verdict","unavailable"))' 2>/dev/null || echo unavailable)
if [[ "$verdict" == reproduced ]]; then
  printf '%s' "$test_ids" | sed 's/^/sentinel-replay-test:/'
  printf '\n'
  printf '%s\n' 'sentinel-causal-failure:stream terminated unexpectedly'
  exit 1
fi
if [[ "$verdict" == not_reproduced ]]; then
  printf '%s' "$test_ids" | sed 's/^/sentinel-replay-test:/'
  printf '\n'
  exit 0
fi
printf '%s\n' 'sentinel-replay-unavailable: replay input is unavailable'
exit 2
