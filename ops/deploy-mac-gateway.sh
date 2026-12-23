#!/bin/bash
# Owner-local macOS gateway deploy.
#
# Builds the current tracked worktree through a temporary clean worktree and the
# official macOS packager, installs the extracted release under
# .data/cpp-gateway/releases, atomically switches the current selector, restarts
# the login LaunchAgent, verifies the exact health identity and rolls back on
# failure. Uncommitted tracked changes are captured with `git stash create` and
# retained under refs/deploy/ so the built source stays addressable.
#
# The build stage is the slow one. Run this script in a terminal, or with
# nohup/tmux, because it is designed to continue without the agent:
#
#   nohup bash ops/deploy-mac-gateway.sh >> /tmp/deploy-mac-gateway.nohup 2>&1 &
#
# Use --dry-run to build and install a release without switching the service.

set -euo pipefail
export LC_ALL=C
export PATH=/opt/homebrew/bin:/usr/bin:/bin:/usr/sbin:/sbin

ROOT=$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd -P)
SERVICE="$ROOT/.data/cpp-gateway"
JOB="gui/$(id -u)/com.ubiquity.ai.local"
HEALTH_URL="http://127.0.0.1:7999/health"
ADMIN_REFRESH_URL="http://127.0.0.1:7999/admin/models/refresh"

JOBS=3
DRY_RUN=0
NO_CAFFEINATE=0
SKIP_ADMIN_SMOKE=0
ARCHIVE_OVERRIDE=""
BUILD_ROOT_OVERRIDE=""
SQLITE_OBJECT_OVERRIDE=""
SQLITE_PREFIX="${SQLITE_PREFIX:-/opt/homebrew/opt/sqlite}"
DEPLOY_SUCCESS=0
worktree=""
lock=""
lock_recovery=""
lock_pid_tmp=""
status=""
identity=""

original_args=("$@")
original_argc=$#

usage() {
  cat <<'EOF'
Deploy the owner-local macOS gateway service.

Usage: bash ops/deploy-mac-gateway.sh [options]

Options:
  --dry-run             Build and install the release, but do not switch current
                        or restart the LaunchAgent.
  --archive PATH        Use an existing package archive instead of building one.
                        VERSION.gitCommit must match the current source identity.
  --build-root PATH     Reuse a completed macos-build.sh tree instead of a full
                        package compile. Defaults to /tmp/cppgw-admin-refresh-build
                        when that tree is present.
  --sqlite-object PATH  SQLite 3.54.0 static object for the reused build root.
                        Auto-detected from /private/tmp/uos-gateway.* when omitted.
  --jobs N              Parallel compile jobs for the package build (default 3).
  --no-caffeinate       Do not re-exec under caffeinate.
  --skip-admin-smoke    Skip the post-activation /admin/models/refresh check.
  -h, --help            Show this help.

The service remains on the previous release if health does not report the new
identity within 180 seconds. Logs and the source identity are written under
.data/cpp-gateway/.
EOF
}

die() {
  printf '%s ERROR: %s\n' "$(date -u +%Y-%m-%dT%H:%M:%SZ)" "$*" >&2
  write_status failed
  exit 1
}

line() {
  printf '%s %s\n' "$(date -u +%Y-%m-%dT%H:%M:%SZ)" "$*"
}

write_status() {
  [ -n "${status:-}" ] || return 0
  printf '{"stage":"%s","identity":"%s","updated_at":"%s","pid":%s}\n' \
    "$1" "${identity:-}" "$(date -u +%Y-%m-%dT%H:%M:%SZ)" "$$" > "$status.$$"
  mv "$status.$$" "$status"
}

cleanup() {
  if [ -n "${worktree:-}" ] && [ -d "$worktree" ] && [ "${DEPLOY_SUCCESS:-0}" = 1 ]; then
    git -C "$ROOT" worktree remove --force "$worktree" >/dev/null 2>&1 || true
    git -C "$ROOT" worktree prune >/dev/null 2>&1 || true
  fi
  if [ -n "${lock_pid_tmp:-}" ]; then
    rm -f "$lock_pid_tmp" 2>/dev/null || true
  fi
  if [ -n "${lock_recovery:-}" ] && [ -d "$lock_recovery" ]; then
    rmdir "$lock_recovery" 2>/dev/null || true
  fi
  if [ -n "${lock:-}" ] && [ -d "$lock" ]; then
    owner_pid=$(cat "$lock/pid" 2>/dev/null || true)
    if [ "$owner_pid" = "$$" ]; then
      rm -f "$lock/pid" 2>/dev/null || true
      rmdir "$lock" 2>/dev/null || true
    fi
  fi
}
trap cleanup EXIT

read_lock_pid() {
  local pid
  pid=$(cat "$1/pid" 2>/dev/null || true)
  case "$pid" in
    ''|*[!0-9]*) return 1 ;;
  esac
  while [ "${pid#0}" != "$pid" ]; do
    pid=${pid#0}
  done
  [ -n "$pid" ] || return 1
  [ "${#pid}" -le 7 ] || return 1
  printf '%s\n' "$pid"
}

acquire_lock() {
  local deploy_lock owner_pid current_pid
  deploy_lock="$SERVICE/.deploy.lock"
  mkdir -p "$SERVICE" || die "cannot create service root: $SERVICE"

  if mkdir "$deploy_lock" 2>/dev/null; then
    if ! printf '%s\n' "$$" > "$deploy_lock/pid"; then
      rmdir "$deploy_lock" 2>/dev/null || true
      die "cannot record deploy lock owner: $deploy_lock/pid"
    fi
    lock="$deploy_lock"
    return 0
  fi

  [ -L "$deploy_lock" ] && die "deploy lock is a symbolic link: $deploy_lock"
  [ -d "$deploy_lock" ] || die "deploy lock is not a directory: $deploy_lock"
  owner_pid=$(read_lock_pid "$deploy_lock") || die "deploy lock pid is missing or invalid: $deploy_lock/pid"
  if kill -0 "$owner_pid" 2>/dev/null; then
    die "another deploy is running with pid $owner_pid"
  fi

  if ! mkdir "$deploy_lock/recover" 2>/dev/null; then
    die "another deploy is recovering the stale lock: $deploy_lock"
  fi
  lock_recovery="$deploy_lock/recover"
  current_pid=$(read_lock_pid "$deploy_lock") || die "deploy lock pid changed during recovery: $deploy_lock/pid"
  [ "$current_pid" = "$owner_pid" ] || die "deploy lock ownership changed during recovery: $deploy_lock"
  if kill -0 "$current_pid" 2>/dev/null; then
    die "deploy lock owner is running with pid $current_pid"
  fi

  lock_pid_tmp="$deploy_lock/pid.$$"
  if ! printf '%s\n' "$$" > "$lock_pid_tmp"; then
    die "cannot record replacement deploy lock owner: $lock_pid_tmp"
  fi
  mv -f "$lock_pid_tmp" "$deploy_lock/pid" || die "cannot replace stale deploy lock owner: $deploy_lock/pid"
  lock_pid_tmp=""
  rmdir "$lock_recovery" || die "cannot finish stale deploy lock recovery: $lock_recovery"
  lock_recovery=""
  lock="$deploy_lock"
}

while [ $# -gt 0 ]; do
  case "$1" in
    --dry-run) DRY_RUN=1 ;;
    --archive)
      shift
      [ $# -gt 0 ] || { usage >&2; exit 2; }
      ARCHIVE_OVERRIDE=$1
      ;;
    --build-root)
      shift
      [ $# -gt 0 ] || { usage >&2; exit 2; }
      BUILD_ROOT_OVERRIDE=$1
      ;;
    --sqlite-object)
      shift
      [ $# -gt 0 ] || { usage >&2; exit 2; }
      SQLITE_OBJECT_OVERRIDE=$1
      ;;
    --jobs)
      shift
      [ $# -gt 0 ] || { usage >&2; exit 2; }
      JOBS=$1
      ;;
    --no-caffeinate) NO_CAFFEINATE=1 ;;
    --skip-admin-smoke) SKIP_ADMIN_SMOKE=1 ;;
    -h|--help) usage; exit 0 ;;
    *) usage >&2; exit 2 ;;
  esac
  shift
done

case "$JOBS" in
  ''|*[!0-9]*) usage >&2; exit 2 ;;
esac
[ "$JOBS" -ge 1 ] || { usage >&2; exit 2; }

if [ "$NO_CAFFEINATE" = 0 ] && [ "${UOS_DEPLOY_CAFFEINATED:-0}" != 1 ] && command -v caffeinate >/dev/null 2>&1; then
  export UOS_DEPLOY_CAFFEINATED=1
  if [ "$original_argc" -eq 0 ]; then
    exec caffeinate -dimsu "$0"
  fi
  exec caffeinate -dimsu "$0" "${original_args[@]}"
fi

[ "$(uname -s)" = Darwin ] || die "this deploy is macOS only"
[ "$(uname -m)" = arm64 ] || die "this deploy requires Apple Silicon arm64"

for tool in git python3 curl tar shasum launchctl lsof codesign otool; do
  command -v "$tool" >/dev/null 2>&1 || die "missing required tool: $tool"
done
if [ -z "$ARCHIVE_OVERRIDE" ]; then
  command -v brew >/dev/null 2>&1 || die "Homebrew is required to build the package"
fi

cd "$ROOT"
git rev-parse --is-inside-work-tree >/dev/null 2>&1 || die "not a Git worktree: $ROOT"

untracked=$(git ls-files --others --exclude-standard -- cpp/gateway static favicon.png favicon-32.png)
if [ -n "$untracked" ]; then
  printf 'Untracked build inputs must be added or removed before deploying:\n%s\n' "$untracked" >&2
  exit 2
fi
if git diff --name-only --diff-filter=U | grep -q .; then
  die "resolve unmerged paths before deploying"
fi

acquire_lock

mkdir -p "$SERVICE"
base_commit=$(git rev-parse HEAD)
if [ -n "$(git status --porcelain --untracked-files=no)" ]; then
  dirty=1
  stash=$(git stash create)
  [ -n "$stash" ] || die "git stash create did not produce a source snapshot"
  tree=$(git show -s --format=%T "$stash")
  identity=$(printf 'deploy\n' | \
    GIT_AUTHOR_NAME=deploy GIT_AUTHOR_EMAIL=deploy@localhost \
    GIT_COMMITTER_NAME=deploy GIT_COMMITTER_EMAIL=deploy@localhost \
    GIT_AUTHOR_DATE='2000-01-01T00:00:00Z' GIT_COMMITTER_DATE='2000-01-01T00:00:00Z' \
    git commit-tree "$tree" -p "$base_commit")
  [ -n "$identity" ] || die "git commit-tree did not produce a source identity"
  retain_ref="refs/deploy/$identity"
  git update-ref "$retain_ref" "$identity"
else
  dirty=0
  identity="$base_commit"
fi

deploy_root="$SERVICE/deploy-$identity"
mkdir -p "$deploy_root"
log="$SERVICE/deploy-${identity:0:12}-$(date -u +%Y%m%dT%H%M%SZ).log"
printf 'Deploy log: %s\n' "$log" >&2
exec >>"$log" 2>&1
status="$deploy_root/status.json"
write_status identity

line "deploy start identity=$identity base=$base_commit dirty=$dirty log=$log"
line "host=$(uname -nsmr) uid=$(id -u)"

if [ -n "$ARCHIVE_OVERRIDE" ]; then
  archive=$(cd "$(dirname "$ARCHIVE_OVERRIDE")" && pwd -P)/$(basename "$ARCHIVE_OVERRIDE")
  [ -f "$archive" ] || die "archive does not exist: $archive"
  use_archive=1
else
  archive="$deploy_root/uos-gateway-macos-arm64.tar.gz"
  use_archive=0
fi

if [ "$use_archive" = 0 ]; then
  write_status build
  if [ -f "$archive" ]; then
    if [ -f "$archive.sha256" ]; then
      expected=$(cat "$archive.sha256")
      actual=$(shasum -a 256 "$archive" | awk '{print $1}')
      if [ "$actual" = "$expected" ]; then
        line "reusing verified archive sha256=$actual"
      else
        stale="$archive.stale-$(date -u +%Y%m%dT%H%M%SZ)"
        mv "$archive" "$stale"
        line "moved checksum-mismatched archive to $stale"
      fi
    else
      stale="$archive.stale-$(date -u +%Y%m%dT%H%M%SZ)"
      mv "$archive" "$stale"
      line "moved archive without checksum to $stale"
    fi
  fi

  if [ ! -f "$archive" ]; then
    build_root=""
    if [ -n "$BUILD_ROOT_OVERRIDE" ]; then
      build_root=$(cd "$BUILD_ROOT_OVERRIDE" && pwd -P)
    elif [ -f /tmp/cppgw-admin-refresh-build/libuos_gateway.a ]; then
      build_root=/tmp/cppgw-admin-refresh-build
    fi
    sqlite_object=""
    if [ -n "$SQLITE_OBJECT_OVERRIDE" ]; then
      sqlite_object=$(cd "$(dirname "$SQLITE_OBJECT_OVERRIDE")" && pwd -P)/$(basename "$SQLITE_OBJECT_OVERRIDE")
    elif [ -n "$build_root" ]; then
      sqlite_object=$(find /private/tmp -maxdepth 3 -type f -path '*/uos-gateway.*/sqlite3.o' -print -quit 2>/dev/null || true)
    fi
    if [ -n "$build_root" ] && [ -f "$build_root/libuos_gateway.a" ] && [ -n "$sqlite_object" ] && [ -f "$sqlite_object" ]; then
      build_release_commit=$(python3 - "$build_root" <<'PY'
import glob
import json
import os
import sys

paths = sorted(glob.glob(os.path.join(sys.argv[1], "runs", "*", "provenance.json")), key=os.path.getmtime)
if paths:
    print(json.load(open(paths[-1])).get("arguments", {}).get("release_commit") or "")
PY
)
      if [ "$build_release_commit" != "$identity" ]; then
        line "rebuilding release identity in $build_root"
        if ! ( cd "$ROOT" && bash cpp/gateway/tools/macos-build.sh --build-root "$build_root" \
          --sqlite-prefix "$SQLITE_PREFIX" --jobs "$JOBS" --suite none --release-commit "$identity" ); then
          die "release-identity rebuild failed in $build_root"
        fi
      fi
      package_work="$deploy_root/package-work-$(date +%s)-$$"
      line "fast packaging from verified build root $build_root"
      previous_release_args=()
      current_for_build=$(readlink "$SERVICE/current" 2>/dev/null || true)
      if [ -n "$current_for_build" ] && [ -d "$SERVICE/$current_for_build" ]; then
        previous_release_args=(--previous-release "$SERVICE/$current_for_build")
      fi
      if python3 -B "$ROOT/ops/package-mac-from-build-root.py" \
        --source "$ROOT" --identity "$identity" --build-root "$build_root" \
        --output "$archive" --work-dir "$package_work" --sqlite-object "$sqlite_object" \
        "${previous_release_args[@]}"; then
        shasum -a 256 "$archive" | awk '{print $1}' > "$archive.sha256"
        line "archive sha256=$(cat "$archive.sha256")"
      else
        line "fast packaging failed; falling back to the full package build"
        if [ -f "$archive" ]; then
          mv "$archive" "$archive.failed-$(date -u +%Y%m%dT%H%M%SZ)"
        fi
      fi
    fi
  fi

  if [ ! -f "$archive" ]; then
    worktree="$deploy_root/worktree"
    if [ -d "$worktree" ]; then
      existing_head=$(git -C "$worktree" rev-parse HEAD 2>/dev/null || true)
      existing_dirty=$(git -C "$worktree" status --porcelain 2>/dev/null || true)
      if [ "$existing_head" = "$identity" ] && [ -z "$existing_dirty" ]; then
        line "reusing clean build worktree $worktree"
      else
        line "replacing stale build worktree $worktree"
        git worktree remove --force "$worktree" || die "cannot remove stale build worktree: $worktree"
        git worktree prune
        git worktree add --detach "$worktree" "$identity" || die "cannot create build worktree"
      fi
    else
      git worktree add --detach "$worktree" "$identity" || die "cannot create build worktree"
    fi

    line "building macOS package from $identity (this is the slow stage)"
    if ! ( cd "$worktree" && python3 -B cpp/gateway/packaging/macos/build.py "$archive" --jobs "$JOBS" ); then
      die "macOS package build failed; worktree retained at $worktree"
    fi
    [ -f "$archive" ] || die "package build returned success without an archive"
    shasum -a 256 "$archive" | awk '{print $1}' > "$archive.sha256"
    line "archive sha256=$(cat "$archive.sha256")"
  fi
else
  line "using supplied archive $archive"
  shasum -a 256 "$archive" | awk '{print $1}' > "$deploy_root/supplied-archive.sha256"
fi

archive_sha=$(shasum -a 256 "$archive" | awk '{print $1}')
if [ -f "$archive.sha256" ]; then
  recorded=$(cat "$archive.sha256")
  [ "$recorded" = "$archive_sha" ] || die "archive checksum mismatch: recorded=$recorded actual=$archive_sha"
fi

write_status extract
release="$SERVICE/releases/$identity"
verify_release() {
  local dir="$1" commit version probe lib
  [ -f "$dir/VERSION" ] || die "release has no VERSION: $dir"
  [ -x "$dir/bin/uos-gateway" ] || die "release has no executable: $dir/bin/uos-gateway"
  commit=$(python3 -c 'import json,sys; print(json.load(open(sys.argv[1]))["gitCommit"])' "$dir/VERSION") || die "release VERSION is invalid: $dir"
  [ "$commit" = "$identity" ] || die "release commit $commit does not match source identity $identity"
  version=$("$dir/bin/uos-gateway" --version) || die "release --version failed: $dir"
  [ "$version" = "uos-gateway $identity" ] || die "release --version reported '$version'"
  probe=$("$dir/bin/uos-gateway" --mac-service /nonexistent /nonexistent 2>&1 || true)
  case "$probe" in
    *"Native macOS service refused"*) ;;
    *) die "release does not reach the --mac-service entrypoint: $probe" ;;
  esac
  codesign --verify --strict "$dir/bin/uos-gateway" || die "release code signature is invalid"
  while IFS= read -r lib; do
    [ -n "$lib" ] || continue
    case "$lib" in
      /usr/lib/*|/System/Library/*) ;;
      *) die "release links a non-system dylib: $lib" ;;
    esac
  done < <(otool -L "$dir/bin/uos-gateway" | tail -n +2 | awk '{print $1}')
}

if [ -d "$release" ]; then
  verify_release "$release"
  line "reusing extracted release $release"
else
  mkdir -p "$SERVICE/releases"
  staging="$SERVICE/releases/.staging-$identity-$$"
  mkdir -p "$staging"
  tar --no-same-owner --no-same-permissions -xzf "$archive" -C "$staging" || die "archive extraction failed"
  verify_release "$staging"
  [ ! -e "$release" ] || die "release appeared during extraction: $release"
  mv "$staging" "$release" || die "cannot install release $release"
  line "installed release $release"
fi

if [ "$DRY_RUN" = 1 ]; then
  write_status dry-run
  line "dry-run complete; release is ready at $release"
  printf '%s\n' "$release"
  exit 0
fi

write_status activate
current_target=$(readlink "$SERVICE/current" 2>/dev/null || true)
new_target="releases/$identity"
[ -n "$current_target" ] || die "current release selector is missing"

health_has() {
  local body
  body=$(curl -sS --max-time 3 "$HEALTH_URL" 2>/dev/null || true)
  case "$body" in
    *'"git_sha":"'"$1"'"'*) return 0 ;;
    *) return 1 ;;
  esac
}

wait_health() {
  local sha="$1" timeout="${2:-180}" start
  start=$(date +%s)
  while [ "$(($(date +%s) - start))" -lt "$timeout" ]; do
    if health_has "$sha"; then return 0; fi
    sleep 1
  done
  return 1
}

verify_listener() {
  local pids count pid
  pids=$(lsof -nP -iTCP:7999 -sTCP:LISTEN 2>/dev/null | awk 'NR > 1 {print $2}' | sort -u | tr '\n' ' ' || true)
  count=$(printf '%s' "$pids" | wc -w | tr -d ' ')
  [ "$count" = 1 ] || die "expected one listener on :7999, found: $pids"
  pid=$(launchctl print "$JOB" 2>/dev/null | awk '/^[[:space:]]*pid = / {print $3; exit}' || true)
  [ -n "$pid" ] || die "LaunchAgent has no running PID"
  case " $pids " in
    *" $pid "*) ;;
    *) die "listener PID(s) $pids do not match LaunchAgent PID $pid" ;;
  esac
}

release_sha() {
  local target="$1" version="$SERVICE/$1/VERSION"
  if [ -f "$version" ]; then
    local value
    if value=$(python3 -c 'import json,sys; print(json.load(open(sys.argv[1]))["gitCommit"])' "$version" 2>/dev/null); then
      printf '%s\n' "$value"
      return 0
    fi
  fi
  basename "$target"
}

cas_link() {
  python3 - "$SERVICE/current" "$1" "$2" <<'PY'
import os
import sys

current, expected, replacement = sys.argv[1:4]
try:
    actual = os.readlink(current)
except OSError:
    actual = None
if actual != expected:
    print(f"CAS_ABORT current={actual!r} expected={expected!r}", flush=True)
    raise SystemExit(10)
os.replace(replacement, current)
PY
}

make_link() {
  local target="$1" temp
  temp="$SERVICE/.current-$identity-$(date +%s)-$$"
  ln -s "$target" "$temp"
  printf '%s' "$temp"
}

write_activation_receipt() {
  python3 - "$deploy_root/activation.json" "$previous_target" "$new_target" "$identity" "$archive" "$archive_sha" "$log" <<'PY'
import json
import sys
from datetime import datetime, timezone

path, previous, new, identity, archive, archive_sha, log = sys.argv[1:]
with open(path, "w") as handle:
    json.dump({
        "previous_target": previous,
        "new_target": new,
        "identity": identity,
        "archive": archive,
        "archive_sha256": archive_sha,
        "log": log,
        "started_at": datetime.now(timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ"),
    }, handle, indent=2)
    handle.write("\n")
PY
}

rollback() {
  local old_sha temp
  line "rolling back to $previous_target"
  old_sha=$(release_sha "$previous_target") || old_sha=$(basename "$previous_target")
  [ "$(readlink "$SERVICE/current")" = "$new_target" ] || die "rollback precondition failed"
  temp=$(make_link "$previous_target") || die "cannot create rollback selector"
  cas_link "$new_target" "$temp" || die "rollback CAS failed"
  line "current switched previous=$previous_target"
  launchctl kickstart -k "$JOB" || line "rollback kickstart returned nonzero"
  if wait_health "$old_sha" 180; then
    line "rollback healthy sha=$old_sha"
    write_status rolled-back
    exit 20
  fi
  die "rollback failed to reach health for $old_sha"
}

if [ "$current_target" = "$new_target" ]; then
  line "current already selects $new_target"
  if wait_health "$identity" 10; then
    verify_listener
    line "already healthy identity=$identity"
    DEPLOY_SUCCESS=1
    write_status success
    exit 0
  fi
  line "current release is not healthy; restarting it"
  launchctl kickstart -k "$JOB" || line "kickstart returned nonzero"
  if wait_health "$identity" 180; then
    verify_listener
    line "healthy identity=$identity"
    DEPLOY_SUCCESS=1
    write_status success
    exit 0
  fi
  previous_target=$(python3 -c 'import json,sys; print(json.load(open(sys.argv[1])).get("previous_target", ""))' "$deploy_root/activation.json" 2>/dev/null || true)
  [ -n "$previous_target" ] && [ "$previous_target" != "$new_target" ] || die "new release is unhealthy and no rollback target is recorded"
else
  previous_target="$current_target"
fi

if [ ! -x "$SERVICE/$previous_target/bin/uos-gateway" ]; then
  line "warning: previous release is not executable; rollback may not be available: $SERVICE/$previous_target"
fi

write_activation_receipt
  temp=$(make_link "$new_target") || die "cannot create activation selector"
cas_link "$current_target" "$temp" || die "activation CAS failed; current changed during deploy"
line "current switched new=$new_target previous=$previous_target"
if ! launchctl kickstart -k "$JOB"; then
  line "initial kickstart returned nonzero; waiting for health anyway"
fi

if wait_health "$identity" 180 && verify_listener; then
  line "activation healthy sha=$identity"
else
  rollback
fi

admin_status="skipped"
if [ "$SKIP_ADMIN_SMOKE" = 0 ]; then
  codex_bin=$(command -v codex 2>/dev/null || true)
  if [ -z "$codex_bin" ] && [ -x "$HOME/.codex/bin/codex" ]; then
    codex_bin="$HOME/.codex/bin/codex"
  fi
  codex_version=""
  if [ -n "$codex_bin" ]; then
    codex_version=$("$codex_bin" --version 2>/dev/null | awk '{print $2}' || true)
  fi
  if [ -n "$codex_version" ]; then
    line "admin refresh will use client_version=$codex_version"
    admin_code=$(curl -sS --max-time 120 -o "$deploy_root/admin-refresh.json" -w '%{http_code}' \
      -X POST -H 'Content-Type: application/json' -d "{\"client_version\":\"$codex_version\"}" \
      "$ADMIN_REFRESH_URL" 2>/dev/null || true)
  else
    admin_code=$(curl -sS --max-time 120 -o "$deploy_root/admin-refresh.json" -w '%{http_code}' \
      -X POST "$ADMIN_REFRESH_URL" 2>/dev/null || true)
  fi
  case "$admin_code" in
    200)
      admin_status=$(python3 -c 'import json,sys; value=json.load(open(sys.argv[1])); print(value.get("data",{}).get("codex",{}).get("status","unknown"))' "$deploy_root/admin-refresh.json" 2>/dev/null || echo unknown)
      line "admin refresh HTTP 200 codex_status=$admin_status"
      case "$admin_status" in
        refreshed|unchanged) ;;
        *) line "warning: admin refresh codex status is $admin_status" ;;
      esac
      ;;
    '') admin_status="unavailable"; line "admin refresh unavailable (non-fatal)" ;;
    *) admin_status="http-$admin_code"; line "admin refresh HTTP $admin_code (non-fatal; authentication may be required)" ;;
  esac
fi

python3 - "$deploy_root/DEPLOY-RECEIPT.json" "$identity" "$base_commit" "$dirty" "$archive" "$archive_sha" "$release" "$previous_target" "$admin_status" "$log" <<'PY'
import json
import sys
from datetime import datetime, timezone

path, identity, base, dirty, archive, archive_sha, release, previous, admin_status, log = sys.argv[1:]
with open(path, "w") as handle:
    json.dump({
        "status": "success",
        "identity": identity,
        "base_commit": base,
        "dirty": dirty == "1",
        "archive": archive,
        "archive_sha256": archive_sha,
        "release": release,
        "previous_target": previous,
        "admin_refresh_status": admin_status,
        "log": log,
        "completed_at": datetime.now(timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ"),
    }, handle, indent=2)
    handle.write("\n")
PY

DEPLOY_SUCCESS=1
write_status success
line "deploy success identity=$identity release=$release previous=$previous_target"
printf 'release=%s\nprevious=%s\nreceipt=%s\n' "$release" "$previous_target" "$deploy_root/DEPLOY-RECEIPT.json"
