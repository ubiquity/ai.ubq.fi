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
CODEX_ONLY=0
CODEX_SYNC_EXIT=0
ARCHIVE_OVERRIDE=""
BUILD_ROOT_OVERRIDE=""
SQLITE_OBJECT_OVERRIDE=""
SQLITE_PREFIX="${SQLITE_PREFIX:-/opt/homebrew/opt/sqlite}"
DEPLOY_SUCCESS=0
worktree=""
staging=""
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
  --codex-only          Sync the owner-local Codex CLI and shared daemon only;
                        do not rebuild, extract, or restart the gateway.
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

The service rolls back if activation cannot verify the new release. If an
existing handoff-capable worker remains busy, it keeps serving and deployment
exits 22. A changed selected environment defers activation with exit 23.
The first legacy upgrade requires a restart. Logs and source identity are
written under .data/cpp-gateway/.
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

run_codex_sync() {
  python3 - "$SERVICE" "$(id -u)" "$CODEX_ONLY" "${identity:-}" <<'PY'
import glob, json, os, plistlib, re, signal, sqlite3, subprocess, sys, time
from collections import Counter
from datetime import datetime, timezone
from pathlib import Path
from urllib.parse import quote

SERVICE, UID, CODEX_ONLY = Path(sys.argv[1]), int(sys.argv[2]), sys.argv[3] == "1"
GATEWAY = sys.argv[4] if len(sys.argv) > 4 else ""
HOME = Path(os.environ.get("HOME", ""))
CODEX_HOME = HOME / ".codex"
WRAPPER = CODEX_HOME / "bin/codex"
STANDALONE = CODEX_HOME / "packages/standalone"
CURRENT = STANDALONE / "current"
CURRENT_BIN = CURRENT / "bin/codex"
SETTINGS = CODEX_HOME / "app-server-daemon/settings.json"
PID_FILE = CODEX_HOME / "app-server-daemon/app-server.pid"
OWNER_FILE = CODEX_HOME / "app-server-daemon/launcher-owner.json"
PLIST = HOME / "Library/LaunchAgents/com.openai.codex-remote-daemon.plist"
DENO, START = HOME / ".deno/bin/deno", CODEX_HOME / "bin/codex-daemon-start.ts"
LABEL = "com.openai.codex-remote-daemon"
QUIET, RECENT, MAX_THREADS, TAIL_BYTES = 60, 86400, 64, 256 * 1024
SEMVER = re.compile(r"(?<![0-9A-Za-z])([0-9]+\.[0-9]+\.[0-9]+(?:[-+][0-9A-Za-z.-]+)?)(?![0-9A-Za-z])")
START_EVENTS, END_EVENTS = {"task_started", "turn_started"}, {"task_complete", "task_completed", "task_aborted", "turn_aborted", "turn_failed"}
STAMP = datetime.now(timezone.utc).strftime("%Y%m%dT%H%M%SZ")
LOG, STATUS = SERVICE / f"codex-sync-{STAMP}-{os.getpid()}.log", SERVICE / "codex-sync-status.json"
STATE = dict(status="failed", reason="internal_error", exit_code=1, updated_at="", pid=os.getpid(), identity=GATEWAY,
             cli_version_before="", cli_version_after="", standalone_before="", standalone_after="",
             daemon_version_before="", daemon_version_after="", daemon_pid_before=None, daemon_pid_after=None, action="failed")


def now():
    return datetime.now(timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ")


def emit(message, error=False):
    text = f"{now()} {message}"
    print(text, file=sys.stderr if error else sys.stdout, flush=True)
    try:
        fd = os.open(LOG, os.O_WRONLY | os.O_CREAT | os.O_APPEND, 0o600)
        with os.fdopen(fd, "a", encoding="utf-8") as handle:
            handle.write(text + "\n")
    except OSError:
        pass


def finish(status, reason, action, error=False):
    STATE.update(status=status, reason=reason, action=action, updated_at=now(), exit_code=0 if status in {"aligned", "deferred"} else 1)
    try:
        temp = STATUS.with_name(f".{STATUS.name}.{os.getpid()}.tmp")
        fd = os.open(temp, os.O_WRONLY | os.O_CREAT | os.O_TRUNC, 0o600)
        with os.fdopen(fd, "w", encoding="utf-8") as handle:
            handle.write(json.dumps(STATE, indent=2, sort_keys=True) + "\n")
        os.replace(temp, STATUS)
    except OSError as exc:
        emit(f"codex sync cannot persist {STATUS}: {exc}", True)
        return 1
    details = f"codex sync {status} reason={reason} action={action}"
    if STATE["cli_version_after"]:
        details += f" cli={STATE['cli_version_after']}"
    if STATE["daemon_version_after"]:
        details += f" daemon={STATE['daemon_version_after']}"
    if STATE["daemon_pid_after"] is not None:
        details += f" daemon_pid={STATE['daemon_pid_after']}"
    emit(details, error or status == "failed")
    return STATE["exit_code"]


def run(argv, timeout=10, env=None):
    try:
        return subprocess.run(argv, capture_output=True, text=True, timeout=timeout, env=env, check=False)
    except FileNotFoundError:
        return subprocess.CompletedProcess(argv, 127, "", "missing command")
    except subprocess.TimeoutExpired:
        return subprocess.CompletedProcess(argv, 124, "", "timeout")


def codex_env():
    env = os.environ.copy()
    env.update(HOME=str(HOME), CODEX_HOME=str(CODEX_HOME))
    return env


def under(path, root):
    try:
        real, base = os.path.realpath(path), os.path.realpath(root)
        return os.path.commonpath([real, base]) == base
    except (OSError, ValueError):
        return False


def owned(path, follow=True):
    try:
        return (os.stat(path) if follow else os.lstat(path)).st_uid == UID
    except OSError:
        return False


def read_json(path):
    try:
        with path.open(encoding="utf-8") as handle:
            return json.load(handle)
    except (OSError, ValueError, TypeError):
        return None


def version(text):
    match = SEMVER.search(text or "")
    return match.group(1) if match else None


def binary_version(binary):
    result = run([str(binary), "--version"], 20, env=codex_env())
    return version(result.stdout) if result.returncode == 0 else None


def numeric(value):
    match = re.match(r"^(\d+)\.(\d+)\.(\d+)", value or "")
    return tuple(map(int, match.groups())) if match else ()


def norm_space(value):
    return " ".join((value or "").split())


def install_snapshot():
    if CURRENT.is_symlink() and not CURRENT.exists():
        return None, "unsafe_standalone"
    if any(not path.exists() for path in (WRAPPER, STANDALONE, CURRENT, CURRENT_BIN)):
        return None, "standalone_missing"
    releases = STANDALONE / "releases"
    if (not WRAPPER.is_file() or not os.access(WRAPPER, os.X_OK) or not owned(WRAPPER) or not under(WRAPPER, CODEX_HOME)
            or not CURRENT.is_symlink() or not owned(CURRENT, False) or not releases.is_dir() or not owned(releases)
            or not under(CURRENT, releases) or not CURRENT_BIN.is_file() or not os.access(CURRENT_BIN, os.X_OK) or not owned(CURRENT_BIN)
            or not owned(os.path.realpath(CURRENT))):
        return None, "unsafe_standalone"
    try:
        return os.readlink(CURRENT), ""
    except OSError:
        return None, "unsafe_standalone"


def release_root(raw, expected=None):
    if not isinstance(raw, str) or not raw:
        return None
    candidate = Path(raw) if os.path.isabs(raw) else STANDALONE / raw
    try:
        release = Path(os.path.realpath(candidate))
        releases = Path(os.path.realpath(STANDALONE / "releases"))
        if os.path.commonpath([str(release), str(releases)]) != str(releases):
            return None
    except (OSError, ValueError):
        return None
    binary = release / "bin/codex"
    if not release.is_dir() or not owned(release) or not binary.is_file() or not os.access(binary, os.X_OK) or not owned(binary):
        return None
    if expected is not None and binary_version(binary) != expected:
        return None
    return release


def switch_current(raw, expected):
    release = release_root(raw, expected)
    if not release or not owned(STANDALONE):
        return False
    target = raw
    temp = STANDALONE / f".current-switch-{os.getpid()}-{time.time_ns()}"
    try:
        os.symlink(target, temp)
        os.replace(temp, CURRENT)
    except OSError:
        try:
            temp.unlink()
        except OSError:
            pass
        return False
    current, reason = install_snapshot()
    return not reason and current == target and binary_version(WRAPPER) == expected


def restore_cli(raw, expected):
    return switch_current(raw, expected)


def settings_safe():
    value = read_json(SETTINGS)
    updater = value.get("updater") if isinstance(value, dict) else None
    return isinstance(updater, dict) and updater.get("autoUpdateEnabled") is False


def daemon_probe():
    result = run([str(WRAPPER), "app-server", "daemon", "version"], 10, env=codex_env())
    try:
        value = json.loads(result.stdout.strip()) if result.returncode == 0 else None
    except (ValueError, TypeError):
        return None
    if not isinstance(value, dict) or value.get("status") != "running":
        return None
    return value if all(isinstance(value.get(key), str) and value[key] for key in ("cliVersion", "managedCodexVersion", "appServerVersion")) else None


def daemon_record():
    value = read_json(PID_FILE)
    if not isinstance(value, dict) or not isinstance(value.get("pid"), int) or value["pid"] <= 1:
        return None
    ident = value.get("processIdentity") if isinstance(value.get("processIdentity"), dict) else {}
    boot, started = value.get("bootId") or ident.get("bootId"), value.get("processStartTime")
    return {"pid": value["pid"], "boot": boot, "start": started} if isinstance(boot, str) and boot and isinstance(started, str) and started else None


def ps_full(pid):
    result = run(["ps", "-ww", "-p", str(pid), "-o", "uid=,ppid=,lstart=,command="], 5)
    lines = [line.strip() for line in result.stdout.splitlines() if line.strip()]
    if result.returncode != 0 or len(lines) != 1:
        return None
    parts = lines[0].split(None, 7)
    if len(parts) < 8:
        return None
    try:
        return {"uid": int(parts[0]), "ppid": int(parts[1]), "start": norm_space(" ".join(parts[2:7])), "command": parts[7]}
    except ValueError:
        return None


def ps_table():
    result = run(["ps", "-ax", "-o", "pid=,ppid=,uid=,command="], 10)
    table = {}
    if result.returncode != 0:
        return None
    for line in result.stdout.splitlines():
        parts = line.strip().split(None, 3)
        if len(parts) < 4:
            continue
        try:
            pid, ppid, uid = int(parts[0]), int(parts[1]), int(parts[2])
        except ValueError:
            return None
        table[pid] = (ppid, uid, parts[3])
    return table or None


def codex_command(command):
    return bool(re.search(r"(?:^|\s)(?:\S*/)?codex(?:\s|$)", command) or "codex-daemon-start.ts" in command or ("app-server" in command and "--remote-control" in command))


def independent(known=()):
    if any(os.environ.get(name) for name in ("CODEX_THREAD_ID", "CODEX_SESSION_ID", "CODEX_TOOL_CALL_ID")):
        return False
    table = ps_table()
    if not table:
        return False
    pid, seen = os.getppid(), set()
    while pid > 1 and pid not in seen:
        seen.add(pid)
        row = table.get(pid)
        if not row:
            return False
        ppid, uid, command = row
        if pid in known or (uid == UID and codex_command(command)):
            return False
        if uid != UID:
            break
        pid = ppid
    return True


def inspect_daemon():
    if any(not path.exists() or not owned(path) for path in (PLIST, DENO, START)) or not under(DENO, HOME) or not under(START, CODEX_HOME):
        return None
    try:
        with PLIST.open("rb") as handle:
            plist = plistlib.load(handle)
    except (OSError, ValueError, plistlib.InvalidFileException):
        return None
    args = plist.get("ProgramArguments") if isinstance(plist, dict) else None
    if (plist.get("Label") != LABEL or plist.get("KeepAlive") is not True or not isinstance(args, list)
            or not all(isinstance(arg, str) for arg in args) or str(DENO) not in " ".join(args) or str(START) not in " ".join(args)
            or DENO.stat().st_mode & 0o022 or START.stat().st_mode & 0o022):
        return None
    if run(["codesign", "--verify", "--strict", str(DENO)], 10).returncode != 0:
        return None
    launchctl = run(["launchctl", "print", f"gui/{UID}/{LABEL}"], 10)
    match = re.search(r"^\s*pid\s*=\s*(\d+)\s*$", launchctl.stdout, re.M)
    if launchctl.returncode != 0 or not match or not re.search(r"^\s*state\s*=\s*running\s*$", launchctl.stdout, re.M):
        return None
    launcher_pid = int(match.group(1))
    launcher = ps_full(launcher_pid)
    if not launcher or launcher["uid"] != UID or str(DENO) not in launcher["command"] or str(START) not in launcher["command"]:
        return None
    daemon, owner = daemon_record(), read_json(OWNER_FILE)
    owner_boot = owner.get("bootId") if isinstance(owner, dict) else None
    boot = run(["sysctl", "-n", "kern.bootsessionuuid"], 5)
    if (not daemon or not isinstance(owner, dict) or owner.get("pid") != daemon["pid"] or not isinstance(owner_boot, str)
            or owner_boot.strip().casefold() != daemon["boot"].strip().casefold()
            or boot.returncode != 0 or boot.stdout.strip().casefold() != daemon["boot"].strip().casefold()):
        return None
    child = ps_full(daemon["pid"])
    if not child or child["uid"] != UID or child["ppid"] not in {1, launcher_pid} or norm_space(child["start"]) != norm_space(daemon["start"]):
        return None
    exe = re.match(r"^(.*?/bin/codex)\s+app-server\b", child["command"])
    if not exe or "--remote-control" not in child["command"]:
        return None
    release = Path(os.path.realpath(exe.group(1))).parent.parent
    if not under(release, STANDALONE / "releases") or not release_root(str(release)):
        return None
    return {"launcher_pid": launcher_pid, "daemon_pid": daemon["pid"], "launcher": launcher, "daemon": child,
            "release": str(release), "release_raw": os.path.relpath(release, os.path.realpath(STANDALONE))}


def rollout_state(path, cutoff):
    try:
        stat = path.stat()
    except OSError:
        return "unverified"
    if stat.st_mtime > cutoff:
        return "busy"
    offset = max(0, stat.st_size - TAIL_BYTES)
    try:
        with path.open("rb") as handle:
            handle.seek(offset)
            lines = handle.read().splitlines()
    except OSError:
        return "unverified"
    if offset and lines:
        lines = lines[1:]
    latest = None
    for raw in lines:
        try:
            event = json.loads(raw)
        except (ValueError, UnicodeDecodeError):
            continue
        payload = event.get("payload") if isinstance(event, dict) and event.get("type") == "event_msg" else None
        kind = payload.get("type") if isinstance(payload, dict) else None
        if kind in START_EVENTS or kind in END_EVENTS:
            latest = kind
    if latest in START_EVENTS:
        return "busy"
    return "idle" if latest in END_EVENTS else "unverified"


def latest_db(pattern):
    paths = [Path(item) for item in glob.glob(str(CODEX_HOME / pattern)) if Path(item).is_file()]
    def key(path):
        match = re.search(r"_(\d+)\.sqlite$", path.name)
        return int(match.group(1)) if match else 0
    return max(paths, key=lambda path: (key(path), path.stat().st_mtime)) if paths else None


def connect_ro(path):
    return sqlite3.connect("file:" + quote(str(path), safe="/") + "?mode=ro", uri=True, timeout=2)


def lsof_groups():
    result = run(["lsof", "-nP", "-U", "-F", "pcnf"], 10)
    groups, pid = {}, None
    for line in result.stdout.splitlines():
        if not line:
            continue
        if line[0] == "p":
            try:
                pid = int(line[1:])
            except ValueError:
                groups, pid = {}, None
                break
            groups.setdefault(pid, [])
        elif line[0] == "n" and pid is not None:
            groups[pid].append(line[1:])
    if groups:
        return groups
    table = run(["lsof", "-nP", "-U"], 10)
    for line in table.stdout.splitlines():
        parts = line.split(None, 7)
        if len(parts) < 8 or parts[4] != "unix":
            continue
        try:
            pid = int(parts[1])
        except ValueError:
            continue
        groups.setdefault(pid, []).append(parts[7])
    return groups or None


def owner_idle_reason(daemon_pid, launcher_pid):
    table = ps_table()
    if not table:
        return "daemon_unverified"
    excluded = {daemon_pid, launcher_pid, os.getpid(), os.getppid()}
    if any(pid not in excluded and uid == UID and codex_command(command) for pid, (_, uid, command) in table.items()):
        return "daemon_busy"
    groups = lsof_groups()
    if not groups or daemon_pid not in groups:
        return "daemon_unverified"
    names = groups[daemon_pid]
    if any(name.startswith("->") for name in names):
        return "daemon_busy"
    if not names:
        return "daemon_unverified"
    if any(count > 1 for count in Counter(names).values()):
        return "daemon_busy"
    daemon_paths = set(names)
    if any(pid not in {daemon_pid, launcher_pid} and any(name in daemon_paths for name in other) for pid, other in groups.items()):
        return "daemon_busy"
    now_epoch = time.time()
    cutoff, recent_ms = now_epoch - QUIET, int((now_epoch - RECENT) * 1000)
    state_db = latest_db("state_*.sqlite")
    if not state_db:
        return "daemon_unverified"
    try:
        state = connect_ro(state_db)
        try:
            if state.execute("select count(*) from threads where archived=0 and updated_at_ms>?", (int(cutoff * 1000),)).fetchone()[0]:
                return "daemon_busy"
            history_db = latest_db("thread_history_*.sqlite")
            checked = False
            if history_db:
                history = connect_ro(history_db)
                try:
                    try:
                        tables = {row[0] for row in history.execute("select name from sqlite_master where type='table'")}
                        if "thread_realtime_items" in tables and history.execute("select count(*) from thread_realtime_items").fetchone()[0]:
                            return "daemon_busy"
                        if "thread_turns" in tables:
                            rows = history.execute(
                                "select thread_id from thread_turns where status in ('inProgress','in_progress','running') "
                                "and started_at>=? order by started_at desc limit ?", (int(now_epoch - RECENT), MAX_THREADS + 1)
                            ).fetchall()
                            if len(rows) > MAX_THREADS:
                                return "daemon_busy"
                            for (thread_id,) in rows:
                                row = state.execute("select rollout_path from threads where id=?", (thread_id,)).fetchone()
                                if not row or not isinstance(row[0], str) or not row[0]:
                                    return "daemon_unverified"
                                proof = rollout_state(Path(row[0]), cutoff)
                                if proof == "busy":
                                    return "daemon_busy"
                                if proof != "idle":
                                    return "daemon_unverified"
                            checked = True
                    except sqlite3.Error:
                        checked = False
                finally:
                    history.close()
            if not checked:
                rows = state.execute(
                    "select rollout_path from threads where archived=0 and updated_at_ms>? order by updated_at_ms desc limit ?",
                    (recent_ms, MAX_THREADS)
                ).fetchall()
                for (path,) in rows:
                    if not isinstance(path, str) or not path:
                        return "daemon_unverified"
                    proof = rollout_state(Path(path), cutoff)
                    if proof == "busy":
                        return "daemon_busy"
                    if proof != "idle":
                        return "daemon_unverified"
        finally:
            state.close()
        queue_db = latest_db("queue_*.sqlite")
        if queue_db:
            queue = connect_ro(queue_db)
            try:
                if queue.execute("select count(*) from queued_items where updated_at_ms>?", (int(cutoff * 1000),)).fetchone()[0]:
                    return "daemon_busy"
            finally:
                queue.close()
    except sqlite3.Error:
        return "daemon_unverified"
    return ""


def idle_reason(daemon_pid, launcher_pid):
    if not independent({daemon_pid, launcher_pid}):
        return "not_independent"
    return owner_idle_reason(daemon_pid, launcher_pid)


def wait_owner(old_launcher, old_daemon, expected, attempts):
    for _ in range(attempts):
        owner = inspect_daemon()
        if owner and owner["launcher_pid"] != old_launcher and owner["daemon_pid"] != old_daemon:
            probe = daemon_probe()
            if probe and all(probe[key] == expected for key in ("cliVersion", "managedCodexVersion", "appServerVersion")):
                return owner, probe
        run(["sleep", "1"], 2)
    return None, None


def group_alive(pgid):
    try:
        os.killpg(pgid, 0)
        return True
    except ProcessLookupError:
        return False
    except PermissionError:
        return True


def stop_owned_group(process):
    pgid = process.pid
    process.poll()
    if not group_alive(pgid):
        return True
    try:
        os.killpg(pgid, signal.SIGTERM)
    except ProcessLookupError:
        return True
    except OSError:
        return False
    for _ in range(15):
        process.poll()
        if not group_alive(pgid):
            return True
        run(["sleep", "1"], 2)
    process.poll()
    return not group_alive(pgid)


def recover_daemon(cli_raw, cli_ver, daemon_raw, daemon_ver):
    if not release_root(daemon_raw, daemon_ver):
        switch_current(cli_raw, cli_ver)
        return None, None
    owner = inspect_daemon()
    probe = daemon_probe() if owner else None
    if owner and probe and probe["appServerVersion"] == daemon_ver:
        return (owner, probe) if switch_current(cli_raw, cli_ver) else (None, None)
    if not switch_current(daemon_raw, daemon_ver):
        switch_current(cli_raw, cli_ver)
        return None, None
    owner = inspect_daemon()
    probe = daemon_probe() if owner else None
    if owner and not (probe and probe["appServerVersion"] == daemon_ver):
        if idle_reason(owner["daemon_pid"], owner["launcher_pid"]) or inspect_daemon() != owner:
            switch_current(cli_raw, cli_ver)
            return None, None
        old_launcher, old_daemon = owner["launcher_pid"], owner["daemon_pid"]
        try:
            os.kill(old_launcher, signal.SIGTERM)
        except OSError:
            switch_current(cli_raw, cli_ver)
            return None, None
    else:
        old_launcher, old_daemon = -1, -1
    recovered, probe = wait_owner(old_launcher, old_daemon, daemon_ver, 95)
    if not recovered or not probe:
        switch_current(cli_raw, cli_ver)
        return None, None
    if not switch_current(cli_raw, cli_ver):
        return None, None
    final_probe = daemon_probe()
    return (recovered, final_probe) if final_probe and final_probe["appServerVersion"] == daemon_ver else (None, None)


def main():
    raw, reason = install_snapshot()
    if raw is None:
        return finish("deferred" if reason == "standalone_missing" else "failed", reason, "deferred" if reason == "standalone_missing" else "failed")
    STATE["standalone_before"] = STATE["standalone_after"] = raw
    before, current_before = binary_version(WRAPPER), binary_version(CURRENT_BIN)
    STATE["cli_version_before"] = STATE["cli_version_after"] = before or ""
    if not before or before != current_before:
        return finish("failed", "version_mismatch", "failed")
    if not settings_safe():
        return finish("failed", "unsafe_settings", "failed")
    known_pids = {record["pid"]} if (record := daemon_record()) else set()
    independent_before = independent(known_pids)
    pre_daemon, pre_record = daemon_probe(), daemon_record()
    if pre_daemon:
        STATE["daemon_version_before"] = STATE["daemon_version_after"] = pre_daemon["appServerVersion"]
    if pre_record:
        STATE["daemon_pid_before"] = STATE["daemon_pid_after"] = pre_record["pid"]
    emit(f"updating owner-local Codex CLI from {before} with managed daemon auto-update disabled")
    process = None
    try:
        fd = os.open(LOG, os.O_WRONLY | os.O_CREAT | os.O_APPEND, 0o600)
        with os.fdopen(fd, "a", encoding="utf-8") as output:
            output.write(f"\n=== codex update {now()} ===\n")
            output.flush()
            process = subprocess.Popen([str(WRAPPER), "update"], stdout=output, stderr=subprocess.STDOUT, env=codex_env(), start_new_session=True)
            try:
                update_code = process.wait(timeout=180)
            except subprocess.TimeoutExpired:
                update_code = 124
    except OSError:
        update_code = 127
    group_quiet = stop_owned_group(process) if process is not None else True
    if update_code or not group_quiet:
        rolled = restore_cli(raw, before) if group_quiet else False
        if rolled:
            STATE["cli_version_after"], STATE["standalone_after"] = before, raw
        return finish("failed", "updater_failed", "group_alive" if not group_quiet else ("rolled_back" if rolled else "failed"))
    raw_after, snapshot_reason = install_snapshot()
    STATE["standalone_after"] = raw_after or ""
    if snapshot_reason:
        rolled = restore_cli(raw, before)
        if rolled:
            STATE["cli_version_after"], STATE["standalone_after"] = before, raw
        return finish("failed", "updater_failed", "rolled_back" if rolled else "failed")
    current_after = binary_version(CURRENT_BIN)
    after = binary_version(WRAPPER)
    STATE["cli_version_after"] = after or ""
    if not after or after != current_after:
        rolled = restore_cli(raw, before)
        if rolled:
            STATE["cli_version_after"], STATE["standalone_after"] = before, raw
        return finish("failed", "updater_failed", "rolled_back" if rolled else "failed")
    post_daemon, post_record = daemon_probe(), daemon_record()
    unexpected = bool(pre_daemon and (not post_daemon or not pre_record or not post_record or post_record["pid"] != pre_record["pid"] or post_daemon["appServerVersion"] != pre_daemon["appServerVersion"]))
    if not pre_daemon and (post_daemon or (post_record and (not pre_record or post_record["pid"] != pre_record["pid"]))):
        unexpected = True
    if unexpected:
        rolled = restore_cli(raw, before)
        if rolled:
            STATE["cli_version_after"], STATE["standalone_after"] = before, raw
        return finish("failed", "updater_changed_daemon", "rolled_back" if rolled else "failed")
    action = "already_current" if after == before else "updated"
    if not post_daemon:
        return finish("deferred", "daemon_unverified", action)
    STATE["daemon_version_after"] = post_daemon["appServerVersion"]
    STATE["daemon_pid_after"] = post_record["pid"] if post_record else None
    if post_daemon["appServerVersion"] == after:
        if post_daemon["cliVersion"] != after or post_daemon["managedCodexVersion"] != after or not inspect_daemon():
            return finish("deferred", "daemon_unverified", action)
        return finish("aligned", "daemon_already_current", action)
    daemon_key, cli_key = numeric(post_daemon["appServerVersion"]), numeric(after)
    if not daemon_key or not cli_key or daemon_key > cli_key:
        return finish("deferred", "daemon_unverified", action)
    owner = inspect_daemon()
    if not owner or not release_root(owner["release_raw"], post_daemon["appServerVersion"]):
        return finish("deferred", "daemon_unverified", action)
    reason = idle_reason(owner["daemon_pid"], owner["launcher_pid"])
    if reason or not independent_before:
        return finish("deferred", "not_independent" if not independent_before else reason, "deferred")
    owner_again = inspect_daemon()
    if owner_again != owner or idle_reason(owner["daemon_pid"], owner["launcher_pid"]):
        return finish("deferred", "daemon_unverified", "deferred")
    if not settings_safe():
        return finish("failed", "unsafe_settings", "failed")
    try:
        os.kill(owner["launcher_pid"], signal.SIGTERM)
    except OSError:
        return finish("failed", "daemon_recovery_failed", "failed")
    emit(f"sent TERM to verified Codex launcher pid={owner['launcher_pid']}; waiting for KeepAlive recovery")
    new_owner, probe = wait_owner(owner["launcher_pid"], owner["daemon_pid"], after, 125)
    if new_owner and probe:
        STATE["daemon_pid_after"], STATE["daemon_version_after"] = new_owner["daemon_pid"], probe["appServerVersion"]
        return finish("aligned", "daemon_caught_up", "updated_and_daemon_caught_up" if action == "updated" else "daemon_caught_up")
    recovered_owner, recovered_probe = recover_daemon(raw, before, owner["release_raw"], post_daemon["appServerVersion"])
    if recovered_owner and recovered_probe:
        STATE["cli_version_after"], STATE["standalone_after"] = before, raw
        STATE["daemon_pid_after"], STATE["daemon_version_after"] = recovered_owner["daemon_pid"], recovered_probe["appServerVersion"]
        return finish("failed", "daemon_catchup_failed", "rolled_back")
    return finish("failed", "daemon_recovery_failed", "failed")


try:
    raise SystemExit(main())
except SystemExit:
    raise
except Exception as exc:
    emit(f"codex sync internal error: {type(exc).__name__}", True)
    finish("failed", "internal_error", "failed", True)
    raise SystemExit(1)
PY
}

run_codex_sync_after_gateway() {
  if run_codex_sync; then
    CODEX_SYNC_EXIT=0
  else
    CODEX_SYNC_EXIT=$?
  fi
  return 0
}

write_status() {
  [ -n "${status:-}" ] || return 0
  printf '{"stage":"%s","identity":"%s","updated_at":"%s","pid":%s}\n' \
    "$1" "${identity:-}" "$(date -u +%Y-%m-%dT%H:%M:%SZ)" "$$" > "$status.$$"
  mv "$status.$$" "$status"
}

cleanup() {
  if [ -n "${worktree:-}" ] && [ -d "$worktree" ] && [ "${DEPLOY_SUCCESS:-0}" = 1 ]; then
    git -C "$ROOT" worktree remove "$worktree" >/dev/null 2>&1 || true
  fi
  if [ -n "${staging:-}" ]; then
    rm -rf "$staging" 2>/dev/null || true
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
    --codex-only) CODEX_ONLY=1 ;;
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

if [ "$CODEX_ONLY" = 1 ] && [ "$DRY_RUN" = 1 ]; then
  printf 'dry-run complete; Codex sync skipped\n'
  exit 0
fi

if [ "$CODEX_ONLY" = 1 ]; then
  command -v python3 >/dev/null 2>&1 || die "missing required tool: python3"
  acquire_lock
  if run_codex_sync; then
    exit 0
  else
    codex_rc=$?
  fi
  exit "$codex_rc"
fi

for tool in git python3 curl tar shasum launchctl lsof codesign otool ps; do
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

verify_build_worktree() {
  [ "$(git -C "$worktree" rev-parse HEAD)" = "$identity" ] || die "build worktree identity changed: $worktree"
  local changes
  changes=$(git -C "$worktree" status --porcelain --untracked-files=all --ignored) || die "cannot inspect build worktree: $worktree"
  [ -z "$changes" ] || die "build worktree differs from captured commit: $worktree"
}

create_build_worktree() {
  worktree=$(mktemp -d "$deploy_root/worktree.XXXXXXXX") || die "cannot allocate build worktree"
  git worktree add --detach "$worktree" "$identity" || die "cannot create build worktree"
  verify_build_worktree
}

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
    create_build_worktree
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
    receipt = json.load(open(paths[-1]))
    source = receipt.get("source_identity", {})
    if source.get("worktree_clean") and receipt.get("identity_unchanged") and receipt.get("inputs_unchanged"):
        commit = source.get("commit")
        if commit == receipt.get("arguments", {}).get("release_commit"):
            print(commit)
PY
)
      if [ "$build_release_commit" != "$identity" ]; then
        line "rebuilding release identity in $build_root"
        if ! ( cd "$worktree" && bash cpp/gateway/tools/macos-build.sh --build-root "$build_root" \
          --sqlite-prefix "$SQLITE_PREFIX" --jobs "$JOBS" --suite none --require-clean --release-commit "$identity" ); then
          die "release-identity rebuild failed in $build_root"
        fi
      fi
      package_work="$deploy_root/package-work-$(date +%s)-$$"
      line "fast packaging from verified build root $build_root"
      set --
      current_for_build=$(readlink "$SERVICE/current" 2>/dev/null || true)
      if [ -n "$current_for_build" ] && [ -d "$SERVICE/$current_for_build" ]; then
        set -- --previous-release "$SERVICE/$current_for_build"
      fi
      if python3 -B "$worktree/ops/package-mac-from-build-root.py" \
        --source "$worktree" --identity "$identity" --build-root "$build_root" \
        --output "$archive" --work-dir "$package_work" --sqlite-object "$sqlite_object" "$@"; then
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
    verify_build_worktree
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
  local dir="$1" version probe lib linked
  [ ! -L "$dir" ] && [ -d "$dir/bin" ] && [ ! -L "$dir/bin" ] || die "release directory is invalid: $dir"
  [ -f "$dir/VERSION" ] && [ ! -L "$dir/VERSION" ] || die "release has no regular VERSION: $dir"
  [ -f "$dir/bin/uos-gateway" ] && [ ! -L "$dir/bin/uos-gateway" ] && [ -x "$dir/bin/uos-gateway" ] || die "release has no regular executable: $dir/bin/uos-gateway"
  if ! python3 - "$dir" "$identity" <<'PYVERIFY'
import json
from pathlib import Path
import subprocess
import sys

release, identity = Path(sys.argv[1]), sys.argv[2]
version = json.loads((release / "VERSION").read_text())
tree = subprocess.check_output(["git", "rev-parse", identity + "^{tree}"], text=True).strip()
if (version.get("gitCommit"), version.get("gitTree")) != (identity, tree):
    sys.exit("VERSION does not match the captured Git commit and tree")
install = "cpp/gateway/packaging/macos/INSTALL.md"
entries = subprocess.check_output(["git", "ls-tree", "-rz", identity, "--", "static", "favicon.png", "favicon-32.png", install])
expected_static = set()
for entry in entries.split(b"\0"):
    if not entry:
        continue
    metadata, raw_relative = entry.split(b"\t", 1)
    mode, kind, expected = metadata.split()
    relative = raw_relative.decode("utf-8", "surrogateescape")
    target = release / ("INSTALL.md" if relative == install else relative)
    if kind != b"blob" or mode not in (b"100644", b"100755") or not target.is_file() or target.is_symlink() or target.resolve() != target:
        sys.exit("Invalid captured package input: " + relative)
    actual = subprocess.check_output(["git", "hash-object", "--no-filters", str(target)]).strip()
    if actual != expected:
        sys.exit("Package input differs from the captured commit: " + relative)
    if relative.startswith("static/"):
        expected_static.add(target)
actual_static = {path for path in (release / "static").rglob("*") if not path.is_dir() or path.is_symlink()}
if actual_static != expected_static:
    sys.exit("Package contains unexpected static assets")
PYVERIFY
  then
    die "release is not bound to captured inputs: $dir"
  fi
  version=$("$dir/bin/uos-gateway" --version) || die "release --version failed: $dir"
  [ "$version" = "uos-gateway $identity" ] || die "release --version reported '$version'"
  probe=$("$dir/bin/uos-gateway" --mac-service /nonexistent /nonexistent 2>&1 || true)
  case "$probe" in
    *"Native macOS service refused"*) ;;
    *) die "release does not reach the --mac-service entrypoint: $probe" ;;
  esac
  codesign --verify --strict "$dir/bin/uos-gateway" || die "release code signature is invalid"
  linked=$(otool -L "$dir/bin/uos-gateway") || die "cannot verify release dylibs"
  while IFS= read -r lib; do
    [ -n "$lib" ] || continue
    case "$lib" in
      /usr/lib/*|/System/Library/*) ;;
      *) die "release links a non-system dylib: $lib" ;;
    esac
  done < <(printf '%s\n' "$linked" | tail -n +2 | awk '{print $1}')
}

if [ "$use_archive" = 1 ] || [ ! -d "$release" ]; then
  mkdir -p "$SERVICE/releases"
  staging=$(mktemp -d "$SERVICE/releases/.staging-$identity.XXXXXXXX") || die "cannot allocate release staging"
  tar --no-same-owner --no-same-permissions -xzf "$archive" -C "$staging" || die "archive extraction failed"
  verify_release "$staging"
  [ "$(shasum -a 256 "$archive" | awk '{print $1}')" = "$archive_sha" ] || die "archive changed during extraction"
fi
if [ -d "$release" ]; then
  verify_release "$release"
  if [ -n "$staging" ]; then
    diff -qr "$staging" "$release" || die "supplied archive differs from the installed immutable release"
  fi
  line "reusing extracted release $release"
else
  [ ! -e "$release" ] || die "release appeared during extraction: $release"
  mv "$staging" "$release" || die "cannot install release $release"
  staging=""
  line "installed release $release"
fi

if [ "$DRY_RUN" = 1 ]; then
  write_status dry-run
  line "dry-run complete; release is ready at $release"
  printf '%s\n' "$release"
  exit 0
fi

write_status preflight
line "testing installed release on a spare loopback port: $release"
python3 -I -B "$ROOT/cpp/gateway/packaging/macos/smoke.py" "$release" --expect-sha "$identity" \
  || die "installed release failed its spare-port preflight"

write_status activate
current_target=$(readlink "$SERVICE/current" 2>/dev/null || true)
new_target="releases/$identity"
[ -n "$current_target" ] || die "current release selector is missing"

health_has() {
  curl -fsSi --max-time 2 --noproxy '*' "$HEALTH_URL" 2>/dev/null | python3 -c '
import json, sys
sha = sys.argv[1]
try:
    head, body = sys.stdin.buffer.read().split(b"\r\n\r\n", 1)
    headers = dict(line.lower().split(b":", 1) for line in head.split(b"\r\n")[1:])
    release = json.loads(body)["release"]
    deployment = "mac-" + sha
    if (release["git_sha"], release["deployment_id"], headers[b"x-uos-git-sha"].strip().decode(),
        headers[b"x-uos-deployment-id"].strip().decode()) != (sha, deployment, sha, deployment):
        raise SystemExit(1)
except (KeyError, TypeError, ValueError):
    raise SystemExit(1)
' "$1"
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

launch_agent_pid() {
  launchctl print "$JOB" 2>/dev/null | awk '/^[[:space:]]*pid = / {print $3; exit}'
}

handoff_command() {
  python3 - "$SERVICE" "$1" "${@:2}" <<'PYHANDOFF'
import os
import socket
import stat
import struct
import sys

service, supervisor, *request = sys.argv[1:]
try:
    os.chdir(service)
    info = os.lstat(".handoff.sock")
    if not stat.S_ISSOCK(info.st_mode) or info.st_uid != os.getuid() or info.st_mode & 0o077:
        raise ValueError("control socket is not owner-private")
    with socket.socket(socket.AF_UNIX) as control:
        control.settimeout(48 if request[0] in ("SWITCH", "ROLLBACK") else 2)
        control.connect(".handoff.sock")
        peer, = struct.unpack("i", control.getsockopt(0, 0x002, 4))  # Darwin LOCAL_PEERPID
        if peer != int(supervisor):
            raise ValueError("control peer is not the selected LaunchAgent")
        control.sendall((" ".join(request) + "\n").encode("ascii"))
        result = control.makefile("rb").readline(256).decode("ascii").strip()
    if result.startswith("BUSY "):
        print(result, file=sys.stderr)
        raise SystemExit(22)
    if result.startswith("ENV "):
        print(result, file=sys.stderr)
        raise SystemExit(23)
    if result.startswith("ERROR "):
        raise ValueError(result)
    protocol, owner, worker, identity = result.split()
    if protocol != "UOS_MAC_HANDOFF_V1" or owner != supervisor or int(worker) <= 1 or worker == owner:
        raise ValueError("unexpected handoff response")
    if len(identity) != 40 or set(identity) - set("0123456789abcdef"):
        raise ValueError("invalid handoff release identity")
    if os.readlink("current") != "releases/" + identity:
        raise ValueError("handoff worker and release selector differ")
    if request[0] in ("SWITCH", "ROLLBACK") and request[-1] != identity:
        raise ValueError("handoff did not select the requested package")
    print(worker, identity)
except (OSError, ValueError) as error:
    print(f"Mac gateway handoff failed: {error}", file=sys.stderr)
    raise SystemExit(1)
PYHANDOFF
}

verify_listener() {
  local expected="$1" pids count pid status worker active_sha
  pids=$(lsof -nP -iTCP:7999 -sTCP:LISTEN 2>/dev/null | awk 'NR > 1 {print $2}' | sort -u | tr '\n' ' ' || true)
  count=$(printf '%s' "$pids" | wc -w | tr -d ' ')
  pid=$(launch_agent_pid || true)
  if [ -z "$pid" ]; then
    line "LaunchAgent has no running PID" >&2
    return 1
  fi
  if [ "$count" = 2 ] && [ -S "$SERVICE/.handoff.sock" ]; then
    status=$(handoff_command "$pid" STATUS) || return 1
    read -r worker active_sha <<<"$status"
    if [ "$active_sha" = "$expected" ] && { [ "$pids" = "$pid $worker " ] || [ "$pids" = "$worker $pid " ]; }; then
      return 0
    fi
  elif [ "$count" = 1 ] && [ "$pids" = "$pid " ] && [ -z "$handoff_pid" ]; then
    if [ ! -S "$SERVICE/.handoff.sock" ] || ! handoff_capable "$SERVICE/releases/$expected"; then
      return 0
    fi
  fi
  line "listener PID(s) $pids do not match LaunchAgent PID $pid and its active worker" >&2
  return 1
}

restart_worker_pid() {
  # The launcher shares this PID and runs short-lived helpers before it execs the gateway.
  ps -axo pid=,ppid=,command= | awk -v supervisor="$1" '$2 == supervisor && / --mac-service-worker/ {print $1}'
}

watch_restart() {
  local expected="$1" supervisor="$2" worker="" observed
  while kill -0 "$supervisor" 2>/dev/null; do
    observed=$(restart_worker_pid "$supervisor") || return 1
    if [ -n "$worker" ] && [ "$observed" != "$worker" ]; then
      line "candidate worker exited or restarted"
      return 1
    fi
    if [ -n "$observed" ]; then
      case "$observed" in
        *[!0-9]*) line "candidate supervisor has multiple children"; return 1 ;;
      esac
      worker="$observed"
      if health_has "$expected"; then
        verify_listener "$expected" || return 1
        if [ "$(launch_agent_pid)" = "$supervisor" ] && [ "$(restart_worker_pid "$supervisor")" = "$worker" ]; then
          return 0
        fi
        line "candidate supervisor or worker exited or restarted during health verification"
        return 1
      fi
    fi
    sleep 0.1
  done
  line "candidate supervisor exited or restarted"
  return 1
}

restart_healthy() (
  # Kickstart waits for the old process to finish its streams, so the deadline covers only the candidate.
  supervisor=$(launchctl kickstart -kp "$JOB") || exit 1
  case "$supervisor" in
    ''|*[!0-9]*) line "kickstart did not identify the candidate supervisor"; exit 1 ;;
  esac
  export JOB SERVICE HEALTH_URL handoff_pid
  export -f line launch_agent_pid health_has handoff_command verify_listener restart_worker_pid watch_restart
  python3 - "$1" "$supervisor" <<'PYRESTART'
import os
import signal
import subprocess
import sys

with subprocess.Popen(["/bin/bash", "-o", "pipefail", "-c", 'watch_restart "$1" "$2"', "watch-restart", *sys.argv[1:]],
                      start_new_session=True) as monitor:
    try:
        sys.exit(monitor.wait(timeout=20))
    except subprocess.TimeoutExpired:
        os.killpg(monitor.pid, signal.SIGKILL)
        print("candidate did not verify health within 20 seconds", file=sys.stderr)
        sys.exit(1)
PYRESTART
)

handoff_capable() {
  local probe
  probe=$("$1/bin/uos-gateway" --mac-service-worker-v2 /nonexistent /nonexistent 2>&1 || true)
  case "$probe" in
    *"Native macOS service refused"*) return 0 ;;
    *) return 1 ;;
  esac
}

handoff_pid=""
if [ -S "$SERVICE/.handoff.sock" ]; then
  handoff_pid=$(launch_agent_pid || true)
  if [ -z "$handoff_pid" ] || ! handoff_command "$handoff_pid" STATUS >/dev/null; then
    # A legacy worker can legitimately own the listener after bootstrapping
    # rolled back. An ambiguous handoff-capable owner must be left alone.
    current_sha=${current_target##*/}
    handoff_pid=""
    verify_listener "$current_sha" && health_has "$current_sha" || die "cannot determine current Mac gateway listener owner"
  fi
fi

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
  if [ -n "$handoff_pid" ]; then
    handoff_command "$handoff_pid" ROLLBACK "$identity" "$old_sha" || die "previous release could not regain the listener"
  else
    temp=$(make_link "$previous_target") || die "cannot create rollback selector"
    cas_link "$new_target" "$temp" || die "rollback CAS failed"
    line "current switched previous=$previous_target"
    launchctl kickstart -k "$JOB" || line "rollback kickstart returned nonzero"
  fi
  if wait_health "$old_sha" 180 && verify_listener "$old_sha"; then
    line "rollback healthy sha=$old_sha"
    write_status rolled-back
    exit 20
  fi
  die "rollback failed to verify health and listener for $old_sha"
}

if [ -n "$handoff_pid" ]; then
  if handoff_command "$handoff_pid" CHECK_ENV >/dev/null; then
    :
  else
    environment_rc=$?
    if [ "$environment_rc" = 23 ] && health_has "${current_target##*/}" && verify_listener "${current_target##*/}"; then
      write_status deferred-environment
      exit 23
    fi
    die "cannot verify the active supervisor environment; an approved restart may be required"
  fi
fi

if [ "$current_target" = "$new_target" ]; then
  line "current already selects $new_target"
  if wait_health "$identity" 10 && verify_listener "$identity"; then
    line "already healthy identity=$identity"
    DEPLOY_SUCCESS=1
    write_status success
    run_codex_sync_after_gateway
    if [ "$CODEX_SYNC_EXIT" = 0 ]; then exit 0; fi
    exit 21
  fi
  if [ -z "$handoff_pid" ]; then
    line "current release is not healthy; restarting it"
    if restart_healthy "$identity"; then
      line "healthy identity=$identity"
      DEPLOY_SUCCESS=1
      write_status success
      run_codex_sync_after_gateway
      if [ "$CODEX_SYNC_EXIT" = 0 ]; then exit 0; fi
      exit 21
    fi
  fi
  previous_target=$(python3 -c 'import json,sys; print(json.load(open(sys.argv[1])).get("previous_target", ""))' "$deploy_root/activation.json" 2>/dev/null || true)
  [ -n "$previous_target" ] && [ "$previous_target" != "$new_target" ] || die "new release could not be verified and no rollback target is recorded"
  rollback
else
  previous_target="$current_target"
fi

if [ ! -x "$SERVICE/$previous_target/bin/uos-gateway" ]; then
  line "warning: previous release is not executable; rollback may not be available: $SERVICE/$previous_target"
fi

write_activation_receipt
if [ -n "$handoff_pid" ]; then
  handoff_capable "$release" || die "candidate is incompatible with the active Mac gateway handoff"
  old_sha=$(release_sha "$previous_target")
  if handoff_command "$handoff_pid" SWITCH "$old_sha" "$identity"; then
    line "activated $identity through the existing listener"
  else
    handoff_rc=$?
    if [ "$(readlink "$SERVICE/current")" = "$new_target" ]; then rollback; fi
    if [ "$handoff_rc" = 22 ] && health_has "$old_sha" && verify_listener "$old_sha"; then
      write_status deferred-busy
      exit 22
    fi
    if [ "$handoff_rc" = 23 ] && wait_health "$old_sha" 5 && verify_listener "$old_sha"; then
      write_status deferred-environment
      exit 23
    fi
    if wait_health "$old_sha" 5 && verify_listener "$old_sha"; then
      write_status rolled-back
      exit 20
    fi
    die "handoff failed and the previous release could not be verified"
  fi
  if ! wait_health "$identity" 5 || ! verify_listener "$identity"; then rollback; fi
else
  temp=$(make_link "$new_target") || die "cannot create activation selector"
  cas_link "$current_target" "$temp" || die "activation CAS failed; current changed during deploy"
  line "current switched new=$new_target previous=$previous_target"
  if ! restart_healthy "$identity"; then rollback; fi
fi
line "activation healthy sha=$identity"

run_codex_sync_after_gateway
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
if [ "$CODEX_SYNC_EXIT" -ne 0 ]; then exit 21; fi
