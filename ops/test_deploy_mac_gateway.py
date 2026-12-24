#!/usr/bin/env python3
"""Exercise the macOS deploy script with isolated state and fake host commands."""

import json
import os
from pathlib import Path
import plistlib
import shutil
import signal
import sqlite3
import subprocess
import tempfile
import time
import unittest


DEFAULT_SCRIPT = Path(__file__).resolve().with_name("deploy-mac-gateway.sh")
SCRIPT_SOURCE = Path(os.environ.get("DEPLOY_MAC_GATEWAY_SCRIPT", str(DEFAULT_SCRIPT)))
SANDBOX_EXEC = Path("/usr/bin/sandbox-exec")
SANDBOX_PROFILE = (
    "(version 1)(allow default)(deny network*)"
    '(allow network-inbound (local ip "localhost:*"))'
    '(allow network-outbound (remote ip "localhost:*"))'
    '(allow network-bind (local ip "localhost:*"))'
    '(allow network* (local unix-socket) (remote unix-socket))'
)
IDENTITY = "1" * 40
FAKE_TOOLS = (
    "brew",
    "caffeinate",
    "codesign",
    "curl",
    "git",
    "launchctl",
    "lsof",
    "otool",
    "ps",
    "shasum",
    "sleep",
    "sysctl",
    "tar",
    "uname",
)
FAKE_TOOL = r'''#!/bin/sh
tool=${0##*/}
{ printf '%s\0' "$tool" "$@"; printf '\0'; } >> "$TEST_FAKE_LOG"

case "$tool" in
  caffeinate)
    if [ "${TEST_CAFFEINATE_REEXEC:-0}" != 1 ]; then
      exit 0
    fi
    while [ "$#" -gt 0 ]; do
      case "$1" in
        -*) shift ;;
        *) break ;;
      esac
    done
    [ "$#" -gt 0 ] || exit 64
    script=$1
    shift
    export UOS_DEPLOY_CAFFEINATED=1
    exec /bin/bash "$script" "$@"
    ;;
  uname)
    if [ "${1:-}" = -s ]; then
      printf '%s\n' Darwin
    elif [ "${1:-}" = -m ]; then
      printf '%s\n' arm64
    else
      printf '%s\n' 'Darwin fixture 26.0 arm64'
    fi
    exit 0
    ;;
  git)
    if [ "${1:-}" = -C ]; then
      cd "$2" || exit 66
      shift 2
    fi
    case "${1:-}" in
      rev-parse)
        case " $* " in
          *" --is-inside-work-tree "*)
            printf '%s\n' true
            exit 0
            ;;
        esac
        last=
        for arg in "$@"; do last=$arg; done
        case "$last" in
          *'^{'tree'}') printf '%s\n' "$TEST_REPO_TREE"; exit 0 ;;
        esac
        if [ "$last" = HEAD ]; then
          if [ -f "$TEST_LOCK_PATH/pid" ]; then
            cat "$TEST_LOCK_PATH/pid" > "$TEST_LOCK_OBSERVED"
          fi
          if [ -n "${TEST_REPLACE_LOCK_PID:-}" ]; then
            printf '%s\n' "$TEST_REPLACE_LOCK_PID" > "$TEST_LOCK_PATH/pid"
          fi
          printf '%s\n' "$TEST_REPO_ID"
          exit 0
        fi
        ;;
      ls-files|ls-tree|diff|status)
        exit 0
        ;;
      worktree)
        if [ -n "${TEST_BUILD_FIXTURE:-}" ]; then
          case "${2:-}" in
            add)
              cp -R "$TEST_BUILD_FIXTURE/." "$4/" || exit 66
              printf '%s\n' "$4" > "$TEST_SERVICE_ROOT/test-worktree"
              exit 0
              ;;
          esac
        fi
        printf '%s\n' 'fixture git refuses worktree operations' >&2
        exit 9
        ;;
    esac
    exit 70
    ;;
  shasum)
    last=
    for arg in "$@"; do last=$arg; done
    printf '%064d  %s\n' 0 "$last"
    exit 0
    ;;
  tar)
    staging=
    while [ "$#" -gt 0 ]; do
      case "$1" in
        -C)
          staging=$2
          shift 2
          ;;
        *)
          shift
          ;;
      esac
    done
    [ -n "$staging" ] || exit 64
    mkdir -p "$staging/bin"
    printf '{"gitCommit":"%s","gitTree":"%s"}\n' "${TEST_ARCHIVE_ID:-$TEST_REPO_ID}" "$TEST_REPO_TREE" > "$staging/VERSION"
    cat > "$staging/bin/uos-gateway" <<EOF
#!/bin/sh
if [ "\$1" = "--version" ]; then
  printf 'uos-gateway %s\n' "$TEST_REPO_ID"
else
  printf 'Native macOS service refused\n'
fi
EOF
    chmod 700 "$staging/bin/uos-gateway"
    exit 0
    ;;
  codesign|brew)
    exit 0
    ;;
  curl)
    output=
    post=0
    while [ "$#" -gt 0 ]; do
      case "$1" in
        -o) output=$2; shift 2 ;;
        -X) [ "$2" = POST ] && post=1; shift 2 ;;
        http://*) shift ;;
        *) shift ;;
      esac
    done
    if [ "$post" = 1 ]; then
      [ -z "$output" ] || printf '{"data":{"codex":{"status":"unchanged"}}}\n' > "$output"
      printf '200'
    else
      identity=$TEST_REPO_ID
      if [ "${TEST_HEALTH_FROM_SELECTOR:-0}" = 1 ]; then
        selected=$(readlink "$TEST_SERVICE_ROOT/current")
        identity=${selected##*/}
      fi
      if [ "$identity" = "$TEST_REPO_ID" ] && [ -n "${TEST_CANDIDATE_HEALTH_DELAY:-}" ]; then
        started=$(cat "$TEST_RESTART_STAMP")
        [ "$(($(date +%s) - started))" -ge "$TEST_CANDIDATE_HEALTH_DELAY" ] || exit 7
      fi
      printf 'HTTP/1.1 200 OK\r\nx-uos-git-sha: %s\r\nx-uos-deployment-id: mac-%s\r\n\r\n' "$identity" "$identity"
      printf '{"release":{"git_sha":"%s","deployment_id":"mac-%s"}}\n' "$identity" "$identity"
    fi
    exit 0
    ;;
  ps)
    [ -n "${TEST_PS_FILE:-}" ] && [ -f "$TEST_PS_FILE" ] || exit 1
    /usr/bin/python3 - "$@" <<'PY'
import os
import sys
from pathlib import Path

rows = []
for line in Path(os.environ["TEST_PS_FILE"]).read_text(encoding="utf-8").splitlines():
    if not line:
        continue
    pid, ppid, uid, started, command = line.split("|", 4)
    rows.append((int(pid), int(ppid), int(uid), started, command))
if sys.argv[1:] == ["-axo", "pid=,ppid=,command="]:
    marker = os.environ.get("TEST_CRASH_WORKER")
    for pid, ppid, _uid, _started, command in rows:
        if marker and "--mac-service-worker" in command:
            crash = Path(marker)
            if crash.exists():
                pid += 1
            else:
                crash.touch()
        print(pid, ppid, command)
    raise SystemExit(0)
pid_file = os.environ.get("TEST_DEPLOY_PID_FILE")
if rows and pid_file and Path(pid_file).is_file():
    ancestor_uid = int(os.environ.get("TEST_PS_ANCESTOR_UID", "0"))
    ancestor_command = os.environ.get("TEST_PS_ANCESTOR_COMMAND", "/bin/bash")
    rows.append((int(Path(pid_file).read_text(encoding="utf-8").strip()), 0, ancestor_uid,
                 "Wed Dec 23 08:00:00 2026", ancestor_command))
args = sys.argv[1:]
if "-p" in args and args.index("-p") + 1 < len(args):
    wanted = int(args[args.index("-p") + 1])
    matches = [row for row in rows if row[0] == wanted]
    if len(matches) != 1:
        raise SystemExit(1)
    pid, ppid, uid, started, command = matches[0]
    print(f"{uid} {ppid} {started} {command}")
else:
    for pid, ppid, uid, _started, command in rows:
        print(f"{pid} {ppid} {uid} {command}")
PY
    exit $?
    ;;
  lsof)
    if [ -n "${TEST_LSOF_LISTENER_FILE:-}" ]; then
      case " $* " in
        *" -iTCP:7999 "*)
          if [ -n "${TEST_LISTENER_REJECT_ID:-}" ] && [ "$(readlink "$TEST_SERVICE_ROOT/current")" = "releases/$TEST_LISTENER_REJECT_ID" ]; then
            cat "$TEST_LSOF_LISTENER_FILE" | sed '2s/ [0-9][0-9]* / 2 /'
          else
            cat "$TEST_LSOF_LISTENER_FILE"
          fi
          exit 0
          ;;
      esac
    fi
    [ -n "${TEST_LSOF_FILE:-}" ] && [ -f "$TEST_LSOF_FILE" ] || exit 1
    cat "$TEST_LSOF_FILE"
    exit 0
    ;;
  sysctl)
    case " $* " in
      *" kern.bootsessionuuid "*) printf '%s\n' "${TEST_BOOT_ID:-fixture-boot-id}"; exit 0 ;;
    esac
    exit 1
    ;;
  launchctl)
    service=${2:-}
    case "${1:-}" in
      print)
        case "$service" in
          *com.openai.codex-remote-daemon*)
            [ -n "${TEST_CODEX_LAUNCHCTL_FILE:-}" ] && [ -f "$TEST_CODEX_LAUNCHCTL_FILE" ] || exit 1
            selected=$(sed -n 's/^fixture required selector = //p' "$TEST_CODEX_LAUNCHCTL_FILE")
            if [ -n "$selected" ] && [ ! -f "$HOME/.codex-test/keepalive-started" ]; then
              current=$(/usr/bin/readlink "$HOME/.codex/packages/standalone/current")
              [ "$current" = "$selected" ] || exit 1
              touch "$HOME/.codex-test/keepalive-started"
            fi
            cat "$TEST_CODEX_LAUNCHCTL_FILE"
            ;;
          *com.ubiquity.ai.local*)
            [ -n "${TEST_GATEWAY_LAUNCHCTL_FILE:-}" ] && [ -f "$TEST_GATEWAY_LAUNCHCTL_FILE" ] || exit 1
            cat "$TEST_GATEWAY_LAUNCHCTL_FILE"
            ;;
          *) exit 1 ;;
        esac
        ;;
      kickstart)
        [ ! -f "${TEST_LAUNCHCTL_FAIL_MARKER:-/nonexistent}" ] || exit 1
        if [ "$2" = "-kp" ]; then
          date +%s > "$TEST_RESTART_STAMP"
          awk '/^[[:space:]]*pid = / {print $3; exit}' "$TEST_GATEWAY_LAUNCHCTL_FILE"
        fi
        ;;
      *)
        [ ! -f "${TEST_LAUNCHCTL_FAIL_MARKER:-/nonexistent}" ]
        ;;
    esac
    exit $?
    ;;
  sleep)
    if [ "$*" = "0.1" ]; then exec /bin/sleep "$@"; fi
    exit 0
    ;;
  otool)
    printf '%s\n' 'fixture-release/bin/uos-gateway:'
    printf '%s\n' '	/usr/lib/libSystem.B.dylib'
    exit 0
    ;;
  *)
    printf 'unexpected fixture command invocation: %s\n' "$tool" >&2
    exit 9
    ;;
esac
'''


CODEX_WRAPPER = r'''#!/bin/sh
{ printf '%s\0' codex wrapper "$@"; printf '\0'; } >> "$TEST_FAKE_LOG"
current="$HOME/.codex/packages/standalone/current"
target=$(/usr/bin/readlink "$current" 2>/dev/null || true)
release=${target##*/}
cli=${release%%-*}
case "${1:-}" in
  --version)
    [ -n "$cli" ] || exit 1
    printf 'codex-cli %s\n' "$cli"
    exit 0
    ;;
  app-server)
    if [ "${2:-}" = daemon ] && [ "${3:-}" = version ]; then
      app=$(cat "$HOME/.codex/app-server-daemon/.fixture-app-server-version" 2>/dev/null) || exit 1
      printf '{"status":"running","cliVersion":"%s","managedCodexVersion":"%s","appServerVersion":"%s"}\n' "$cli" "$cli" "$app"
      exit 0
    fi
    ;;
  update)
    mode=$(cat "$HOME/.codex-test/update-mode" 2>/dev/null || printf 'success')
    next=$(cat "$HOME/.codex-test/update-target" 2>/dev/null || true)
    [ "$mode" = fail-before ] && exit 1
    [ -n "$next" ] || exit 1
    /usr/bin/python3 - "$current" "$next" <<'PY'
import os
import sys
import time

link, target = sys.argv[1:3]
temp = f"{link}.fixture-{os.getpid()}-{time.time_ns()}"
os.symlink(target, temp)
os.replace(temp, link)
PY
    [ "$mode" = fail-after ] && exit 1
    exit 0
    ;;
esac
exit 64
'''

CODEX_RELEASE = r'''#!/bin/sh
{ printf '%s\0' codex 'standalone-__VERSION__' "$@"; printf '\0'; } >> "$TEST_FAKE_LOG"
if [ "${1:-}" = --version ]; then
  printf 'codex-cli __VERSION__\n'
  exit 0
fi
exit 64
'''

LAUNCHER_FIXTURE = r'''#!/usr/bin/python3
import json
import os
from pathlib import Path
import shutil
import signal
import subprocess
import sys
import time

child = subprocess.Popen(["/bin/sleep", "60"])
Path(sys.argv[1]).write_text(str(child.pid) + "\n", encoding="utf-8")
updates_file = Path(sys.argv[2]) if len(sys.argv) > 2 else None

def stop(_signum, _frame):
    child.terminate()
    try:
        child.wait(timeout=2)
    except subprocess.TimeoutExpired:
        child.kill()
    updates = json.loads(updates_file.read_text(encoding="utf-8")) if updates_file and updates_file.exists() else {}
    for source, destination in updates.items():
        temp = destination + ".fixture-" + str(os.getpid())
        shutil.copyfile(source, temp)
        os.replace(temp, destination)
    raise SystemExit(0)

signal.signal(signal.SIGTERM, stop)
while True:
    time.sleep(60)
'''


class DeployMacGatewayTest(unittest.TestCase):
    sandbox_preflight_timeout = 30

    @classmethod
    def setUpClass(cls):
        if os.uname().sysname != "Darwin" or not SANDBOX_EXEC.is_file():
            raise RuntimeError("Darwin sandbox-exec is required for fail-closed OS isolation")
        with tempfile.TemporaryDirectory(prefix="deploy sandbox preflight ") as scratch:
            root = Path(scratch)
            home = root / "home"
            temp = root / "tmp"
            home.mkdir()
            temp.mkdir()
            env = {
                "PATH": "/usr/bin:/bin",
                "HOME": str(home),
                "TMPDIR": str(temp),
            }
            probe = r'''
import socket
listener = socket.socket()
listener.bind(("127.0.0.1", 0))
listener.listen()
client = socket.socket()
client.connect(listener.getsockname())
server, _ = listener.accept()
server.close()
client.close()
listener.close()
outbound = socket.socket()
outbound.settimeout(2)
try:
    outbound.connect(("192.0.2.1", 443))
except PermissionError:
    print("loopback accepted; external network denied")
    raise SystemExit(0)
except OSError as error:
    raise SystemExit("expected permission denial, got " + repr(error))
raise SystemExit("network sandbox did not deny external connection")
'''
            result = subprocess.run(
                [str(SANDBOX_EXEC), "-p", SANDBOX_PROFILE, "/usr/bin/python3", "-B", "-c", probe],
                cwd=home,
                env=env,
                capture_output=True,
                text=True,
                timeout=cls.sandbox_preflight_timeout,
                check=False,
            )
            if result.returncode != 0:
                raise RuntimeError(
                    "Darwin fixture sandbox unavailable: " + (result.stderr or result.stdout).strip())

    def setUp(self):
        scratch = tempfile.TemporaryDirectory(prefix="deploy mac gateway test ")
        self.addCleanup(scratch.cleanup)
        self.root = Path(scratch.name).resolve()
        self.repo = self.root / "repository with spaces"
        self.script = self.repo / "ops" / "deploy-mac-gateway.sh"
        self.home = self.root / "empty home"
        self.tmp = self.root / "fresh temp"
        self.bin = self.root / "fake bin"
        for directory in (self.script.parent, self.home, self.tmp, self.bin):
            directory.mkdir(parents=True)
        source = SCRIPT_SOURCE.read_text(encoding="utf-8")
        fixed_path = "export PATH=/opt/homebrew/bin:/usr/bin:/bin:/usr/sbin:/sbin"
        self.assertIn(fixed_path, source, "deploy script PATH line changed without updating test isolation")
        source = source.replace(
            fixed_path,
            'export PATH="$TEST_FAKE_BIN:/usr/bin:/bin:/usr/sbin:/sbin"',
            1,
        )
        self.script.write_text(source, encoding="utf-8")
        self.script.chmod(0o700)
        smoke = self.repo / "cpp/gateway/packaging/macos/smoke.py"
        smoke.parent.mkdir(parents=True)
        smoke.write_text(r"""
import os
from pathlib import Path
import sys

release, flag, sha = sys.argv[1:]
assert flag == "--expect-sha"
assert Path(release) == Path(os.environ["TEST_SERVICE_ROOT"]) / "releases" / sha
assert (Path(release) / "bin/uos-gateway").is_file()
with open(os.environ["TEST_FAKE_LOG"], "ab") as log:
    log.write(("\0".join(["smoke", release, flag, sha]) + "\0\0").encode())
sys.exit(int(os.environ.get("TEST_SMOKE_EXIT", "0")))
""", encoding="utf-8")
        helper = self.bin / "fixture-tool"
        helper.write_text(FAKE_TOOL, encoding="utf-8")
        helper.chmod(0o700)
        for name in FAKE_TOOLS:
            (self.bin / name).symlink_to(helper)
        self.fake_log = self.root / "fake-events.bin"
        self.observed_lock_pid = self.root / "observed-lock-pid"
        self.service = self.repo / ".data" / "cpp-gateway"
        self.lock = self.service / ".deploy.lock"
        self.deploy_root = self.service / ("deploy-" + IDENTITY)
        self.codex_home = self.home / ".codex"
        self.codex_state = self.codex_home / "app-server-daemon"
        self.codex_test = self.home / ".codex-test"
        self.ps_file = self.root / "ps-fixture"
        self.lsof_file = self.root / "lsof-fixture"
        self.codex_launchctl_file = self.root / "codex-launchctl-fixture"
        self.env = {
            "PATH": f"{self.bin}:/usr/bin:/bin:/usr/sbin:/sbin",
            "HOME": str(self.home),
            "TMPDIR": str(self.tmp),
            "LC_ALL": "C",
            "UOS_DEPLOY_CAFFEINATED": "1",
            "TEST_FAKE_BIN": str(self.bin),
            "TEST_FAKE_LOG": str(self.fake_log),
            "TEST_REPO_ID": IDENTITY,
            "TEST_REPO_TREE": "3" * 40,
            "TEST_SERVICE_ROOT": str(self.service),
            "TEST_LOCK_PATH": str(self.lock),
            "TEST_LOCK_OBSERVED": str(self.observed_lock_pid),
            "TEST_DEPLOY_PID_FILE": str(self.root / "deploy-pid"),
            "TEST_BOOT_ID": "fixture-boot-id",
            "TEST_RESTART_STAMP": str(self.root / "restart-stamp"),
        }

    def run_script(self, *args, overrides=None, timeout=15):
        env = dict(self.env)
        for key, value in (overrides or {}).items():
            if value is None:
                env.pop(key, None)
            else:
                env[key] = str(value)
        command = [
            str(SANDBOX_EXEC),
            "-p",
            SANDBOX_PROFILE,
            "/bin/sh",
            "-c",
            'printf "%s\n" "$$" > "$TEST_DEPLOY_PID_FILE"; exec /bin/bash "$0" "$@"',
            str(self.script),
            *map(str, args),
        ]
        process = subprocess.Popen(
            command,
            cwd=self.home,
            env=env,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            text=True,
            start_new_session=True,
        )
        try:
            stdout, stderr = process.communicate(timeout=timeout)
        except subprocess.TimeoutExpired:
            os.killpg(process.pid, signal.SIGKILL)
            process.communicate()
            self.fail("isolated deploy command timed out: " + " ".join(map(str, args)))
        return subprocess.CompletedProcess(command, process.returncode, stdout, stderr)

    def events(self, tool=None):
        if not self.fake_log.exists():
            return []
        records = []
        for chunk in self.fake_log.read_bytes().split(b"\0\0"):
            if not chunk:
                continue
            fields = chunk.split(b"\0")
            records.append({
                "tool": fields[0].decode("utf-8"),
                "args": [field.decode("utf-8") for field in fields[1:]],
            })
        return [record for record in records if tool is None or record["tool"] == tool]

    def live_pid(self):
        process = subprocess.Popen(
            ["/bin/sleep", "30"],
            stdout=subprocess.DEVNULL,
            stderr=subprocess.DEVNULL,
        )

        def stop():
            if process.poll() is None:
                process.terminate()
                process.wait(timeout=5)

        self.addCleanup(stop)
        time.sleep(0.05)
        self.assertIsNone(process.poll(), "fixture owner process did not stay alive")
        return process.pid

    def dead_pid(self):
        process = subprocess.Popen(
            ["/usr/bin/true"],
            stdout=subprocess.DEVNULL,
            stderr=subprocess.DEVNULL,
        )
        self.assertEqual(process.wait(timeout=5), 0)
        return process.pid

    def read_log(self):
        logs = sorted(self.service.glob("deploy-*.log"))
        self.assertTrue(logs, "deploy did not create a log")
        return logs[-1].read_text(encoding="utf-8")

    def write_executable(self, path, content):
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text(content, encoding="utf-8")
        path.chmod(0o700)

    def write_codex_cli(self, cli_version="0.180.0", target_version=None, daemon_version="0.180.0"):
        target_version = target_version or cli_version
        self.codex_test.mkdir(parents=True, exist_ok=True)
        self.codex_state.mkdir(parents=True, exist_ok=True)
        self.write_executable(self.codex_home / "bin" / "codex", CODEX_WRAPPER)
        standalone = self.codex_home / "packages" / "standalone"
        releases = standalone / "releases"
        for version in {cli_version, target_version, daemon_version}:
            release_bin = releases / f"{version}-aarch64-apple-darwin" / "bin" / "codex"
            self.write_executable(
                release_bin,
                CODEX_RELEASE.replace("__VERSION__", version),
            )
        current = standalone / "current"
        current.symlink_to(f"releases/{cli_version}-aarch64-apple-darwin")
        (self.codex_state / "settings.json").write_text(
            json.dumps({"remoteControlEnabled": True, "updater": {"autoUpdateEnabled": False}}) + "\n",
            encoding="utf-8",
        )
        (self.codex_state / ".fixture-app-server-version").write_text(
            daemon_version + "\n",
            encoding="utf-8",
        )
        (self.codex_test / "update-mode").write_text("success\n", encoding="utf-8")
        (self.codex_test / "update-target").write_text(
            f"releases/{target_version}-aarch64-apple-darwin\n",
            encoding="utf-8",
        )

    def codex_paths(self, version):
        release = self.codex_home / "packages" / "standalone" / "releases" / f"{version}-aarch64-apple-darwin"
        return release, release / "bin" / "codex"

    def write_ps_rows(self, rows, path=None):
        lines = []
        for pid, ppid, command in rows:
            lines.append(
                f"{pid}|{ppid}|{os.getuid()}|Wed Dec 23 08:00:00 2026|{command}"
            )
        (path or self.ps_file).write_text("\n".join(lines) + "\n", encoding="utf-8")

    def write_daemon_fixture(self, launcher_pid, daemon_pid, daemon_version, cli_version):
        deno = self.home / ".deno" / "bin" / "deno"
        start = self.codex_home / "bin" / "codex-daemon-start.ts"
        self.write_executable(deno, "#!/bin/sh\nexit 0\n")
        start.parent.mkdir(parents=True, exist_ok=True)
        start.write_text("// isolated launcher fixture\n", encoding="utf-8")
        start.chmod(0o600)
        plist = self.home / "Library" / "LaunchAgents" / "com.openai.codex-remote-daemon.plist"
        plist.parent.mkdir(parents=True, exist_ok=True)
        with plist.open("wb") as handle:
            plistlib.dump({
                "Label": "com.openai.codex-remote-daemon",
                "KeepAlive": True,
                "ProgramArguments": [str(deno), "run", "-A", str(start)],
            }, handle)
        self.codex_state.mkdir(parents=True, exist_ok=True)
        (self.codex_state / "app-server.pid").write_text(
            json.dumps({
                "pid": daemon_pid,
                "bootId": "fixture-boot-id",
                "processStartTime": "Wed Dec 23 08:00:00 2026",
            }) + "\n",
            encoding="utf-8",
        )
        (self.codex_state / "launcher-owner.json").write_text(
            json.dumps({"pid": daemon_pid, "bootId": "fixture-boot-id"}) + "\n",
            encoding="utf-8",
        )
        self.codex_launchctl_file.write_text(
            f"state = running\npid = {launcher_pid}\n",
            encoding="utf-8",
        )
        _, daemon_bin = self.codex_paths(daemon_version)
        self.write_ps_rows([
            (launcher_pid, os.getpid(), f"{deno} run -A {start}"),
            (
                daemon_pid,
                launcher_pid,
                f"{daemon_bin} app-server --remote-control --listen unix:// --managed-daemon",
            ),
        ])
        return str(deno), str(start), str(daemon_bin)

    def write_closed_codex_state(self):
        rollout = self.codex_home / "sessions" / "closed.jsonl"
        rollout.parent.mkdir(parents=True, exist_ok=True)
        rollout.write_text(
            json.dumps({"type": "event_msg", "payload": {"type": "task_started"}}) + "\n"
            + json.dumps({"type": "event_msg", "payload": {"type": "task_complete"}}) + "\n",
            encoding="utf-8",
        )
        timestamp = time.time() - 3600
        os.utime(rollout, (timestamp, timestamp))
        state_db = self.codex_home / "state_7.sqlite"
        connection = sqlite3.connect(state_db)
        try:
            connection.execute(
                "create table threads (archived integer, updated_at_ms integer, rollout_path text)"
            )
            connection.execute(
                "insert into threads values (0, ?, ?)",
                (int(timestamp * 1000), str(rollout)),
            )
            connection.commit()
        finally:
            connection.close()
        queue_db = self.codex_home / "queue_7.sqlite"
        connection = sqlite3.connect(queue_db)
        try:
            connection.execute("create table queued_items (updated_at_ms integer)")
            connection.commit()
        finally:
            connection.close()

    def write_lsof_unix(self, daemon_pid, clients=()):
        socket_path = str(self.root / "codex-remote.sock")
        lines = [f"p{daemon_pid}", f"c{daemon_pid}", "f3", f"n{socket_path}"]
        for client in clients:
            lines.extend([f"p{client}", f"c{client}", "f4", f"n{socket_path}"])
        self.lsof_file.write_text("\n".join(lines) + "\n", encoding="utf-8")

    def codex_status(self):
        return json.loads(
            (self.service / "codex-sync-status.json").read_text(encoding="utf-8")
        )

    def start_fixture_launcher(self, pid_file, updates=None):
        script = self.root / f"fixture-launcher-{pid_file.stem}.py"
        self.write_executable(script, LAUNCHER_FIXTURE)
        argv = [str(script), str(pid_file)]
        if updates is not None:
            updates_file = self.root / f"launcher-updates-{pid_file.stem}.json"
            updates_file.write_text(json.dumps(updates), encoding="utf-8")
            argv.append(str(updates_file))
        process = subprocess.Popen(argv, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)

        def stop_process():
            if process.poll() is not None:
                return
            process.terminate()
            try:
                process.wait(timeout=3)
            except subprocess.TimeoutExpired:
                process.kill()
                process.wait(timeout=3)

        self.addCleanup(stop_process)
        deadline = time.time() + 5
        while time.time() < deadline:
            if pid_file.exists() and pid_file.read_text(encoding="utf-8").strip().isdigit():
                break
            time.sleep(0.02)
        self.assertTrue(pid_file.exists(), "fixture launcher did not record its child")
        return process, int(pid_file.read_text(encoding="utf-8").strip())

    def test_caffeinate_preserves_original_argv_once_and_honors_dry_run(self):
        archive = self.root / "packages with spaces" / "gateway archive.tar.gz"
        archive.parent.mkdir()
        archive.write_bytes(b"fixture archive\n")
        original = [
            "--dry-run",
            "--archive",
            str(archive),
            "--jobs",
            "7",
            "--skip-admin-smoke",
        ]
        result = self.run_script(
            *original,
            overrides={
                "UOS_DEPLOY_CAFFEINATED": None,
                "TEST_CAFFEINATE_REEXEC": "1",
            },
        )
        self.assertEqual(result.returncode, 0, result.stderr + "\n" + self.read_log())
        invocations = self.events("caffeinate")
        self.assertEqual(len(invocations), 1, "caffeinate must re-exec once without recursion")
        self.assertEqual(
            invocations[0]["args"],
            ["-dimsu", str(self.script), *original],
        )
        self.assertFalse(self.lock.exists(), "successful dry-run must release its lock")
        status = json.loads((self.deploy_root / "status.json").read_text(encoding="utf-8"))
        self.assertEqual(status["stage"], "dry-run")
        self.assertEqual(status["identity"], IDENTITY)
        self.assertEqual(self.events("launchctl"), [])
        self.assertEqual(self.events("curl"), [])
        tar_args = self.events("tar")[0]["args"]
        self.assertIn(str(archive.resolve()), tar_args, "archive path with spaces was not preserved")

    def test_no_caffeinate_and_pre_caffeinated_environment_do_not_reexec(self):
        archive = self.root / "missing archive.tar.gz"
        live = self.live_pid()
        self.lock.mkdir(parents=True)
        (self.lock / "pid").write_text(f"{live}\n", encoding="utf-8")
        result = self.run_script(
            "--no-caffeinate",
            "--archive",
            archive,
            overrides={"UOS_DEPLOY_CAFFEINATED": None},
        )
        self.assertNotEqual(result.returncode, 0)
        self.assertIn(f"another deploy is running with pid {live}", result.stderr)
        self.assertEqual(self.events("caffeinate"), [])
        self.assertTrue(self.lock.is_dir())
        self.assertEqual((self.lock / "pid").read_text(encoding="utf-8"), f"{live}\n")

        shutil.rmtree(self.lock)
        result = self.run_script("--archive", archive)
        self.assertNotEqual(result.returncode, 0)
        self.assertEqual(self.events("caffeinate"), [])
        failed = json.loads((self.deploy_root / "status.json").read_text(encoding="utf-8"))
        self.assertEqual(failed["stage"], "failed")
        self.assertFalse(self.lock.exists())

    def test_live_owner_makes_loser_leave_lock_status_and_logs_untouched(self):
        live = self.live_pid()
        self.deploy_root.mkdir(parents=True)
        status = self.deploy_root / "status.json"
        status.write_text('{"stage":"live-owner","identity":"keep"}\n', encoding="utf-8")
        self.lock.mkdir()
        (self.lock / "pid").write_text(f"{live}\n", encoding="utf-8")
        before = {path.name for path in self.service.iterdir()}
        result = self.run_script("--archive", self.root / "missing archive.tar.gz")
        self.assertNotEqual(result.returncode, 0)
        self.assertIn(f"another deploy is running with pid {live}", result.stderr)
        self.assertEqual(status.read_text(encoding="utf-8"), '{"stage":"live-owner","identity":"keep"}\n')
        self.assertEqual((self.lock / "pid").read_text(encoding="utf-8"), f"{live}\n")
        self.assertTrue(self.lock.is_dir())
        self.assertEqual({path.name for path in self.service.iterdir()}, before)
        self.assertEqual([event for event in self.events("git") if "update-ref" in event["args"]], [])

    def test_stale_pid_recovers_then_owned_cleanup_removes_lock(self):
        dead = self.dead_pid()
        self.lock.mkdir(parents=True)
        (self.lock / "pid").write_text(f"{dead}\n", encoding="utf-8")
        result = self.run_script("--archive", self.root / "missing archive.tar.gz")
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("archive does not exist", self.read_log())
        self.assertTrue(self.observed_lock_pid.exists(), "the owned lock PID was not observed")
        observed = self.observed_lock_pid.read_text(encoding="utf-8").strip()
        self.assertNotEqual(observed, str(dead))
        self.assertTrue(observed.isdigit())
        self.assertFalse(self.lock.exists(), "cleanup must remove the recovered lock it owns")
        status = json.loads((self.deploy_root / "status.json").read_text(encoding="utf-8"))
        self.assertEqual(status["stage"], "failed")

    def test_changed_pid_prevents_cleanup_from_releasing_someone_elses_lock(self):
        replacement = "9999999"
        result = self.run_script(
            "--archive",
            self.root / "missing archive.tar.gz",
            overrides={"TEST_REPLACE_LOCK_PID": replacement},
        )
        self.assertNotEqual(result.returncode, 0)
        self.assertTrue(self.lock.is_dir())
        self.assertEqual((self.lock / "pid").read_text(encoding="utf-8"), replacement + "\n")
        self.assertEqual(list(self.lock.glob("pid.*")), [])

    def test_existing_recovery_claim_makes_second_recovery_fail_closed(self):
        dead = self.dead_pid()
        self.lock.mkdir(parents=True)
        (self.lock / "pid").write_text(f"{dead}\n", encoding="utf-8")
        (self.lock / "recover").mkdir()
        result = self.run_script("--archive", self.root / "missing archive.tar.gz")
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("another deploy is recovering", result.stderr)
        self.assertEqual((self.lock / "pid").read_text(encoding="utf-8"), f"{dead}\n")
        self.assertTrue((self.lock / "recover").is_dir())
        self.assertFalse(self.deploy_root.exists())

    def test_legacy_file_symlink_missing_and_invalid_locks_fail_closed(self):
        dead = self.dead_pid()
        for layout, expected_error in (
            ("legacy-file", "deploy lock is not a directory"),
            ("missing-pid", "deploy lock pid is missing or invalid"),
            ("invalid-pid", "deploy lock pid is missing or invalid"),
            ("symlink", "deploy lock is a symbolic link"),
        ):
            with self.subTest(layout=layout):
                if self.service.exists():
                    shutil.rmtree(self.service)
                self.service.mkdir(parents=True)
                target = self.root / "lock target"
                if target.exists():
                    shutil.rmtree(target)
                if layout == "legacy-file":
                    self.lock.write_text(f"{dead}\n", encoding="utf-8")
                elif layout == "missing-pid":
                    self.lock.mkdir()
                elif layout == "invalid-pid":
                    self.lock.mkdir()
                    (self.lock / "pid").write_text("not-a-pid\n", encoding="utf-8")
                else:
                    target.mkdir()
                    (target / "pid").write_text(f"{dead}\n", encoding="utf-8")
                    self.lock.symlink_to(target, target_is_directory=True)
                result = self.run_script("--archive", self.root / "missing archive.tar.gz")
                self.assertNotEqual(result.returncode, 0)
                self.assertIn(expected_error, result.stderr)
                self.assertFalse(self.deploy_root.exists(), "lock checks must precede deploy mutations")
                self.assertTrue(self.lock.exists() or self.lock.is_symlink())
                if layout == "legacy-file":
                    self.assertEqual(self.lock.read_text(encoding="utf-8"), f"{dead}\n")
                elif layout == "missing-pid":
                    self.assertEqual(list(self.lock.iterdir()), [])
                elif layout == "invalid-pid":
                    self.assertEqual((self.lock / "pid").read_text(encoding="utf-8"), "not-a-pid\n")
                else:
                    self.assertTrue(self.lock.is_symlink())
                    self.assertEqual((target / "pid").read_text(encoding="utf-8"), f"{dead}\n")


    def codex_sandbox_overrides(self, **extra):
        values = {
            "TEST_PS_FILE": str(self.ps_file),
            "TEST_CODEX_LAUNCHCTL_FILE": str(self.codex_launchctl_file),
            "TEST_LSOF_FILE": str(self.lsof_file),
        }
        values.update(extra)
        return values

    def test_codex_only_missing_standalone_defers_without_install(self):
        result = self.run_script("--codex-only")
        self.assertEqual(result.returncode, 0, result.stderr)
        status = self.codex_status()
        self.assertEqual(status["status"], "deferred")
        self.assertEqual(status["reason"], "standalone_missing")
        self.assertEqual(status["exit_code"], 0)
        self.assertEqual(self.events("codex"), [])
        self.assertFalse(self.deploy_root.exists())
        self.assertFalse(self.lock.exists())

    def test_dry_run_never_touches_codex(self):
        self.write_codex_cli("0.179.0", target_version="0.180.0", daemon_version="0.176.0")
        archive = self.root / "dry-run archive.tar.gz"
        archive.write_bytes(b"fixture archive\n")
        result = self.run_script("--dry-run", "--archive", archive)
        self.assertEqual(result.returncode, 0, result.stderr + "\n" + self.read_log())
        self.assertEqual(self.events("codex"), [])
        self.assertEqual(self.events("ps"), [])
        self.assertFalse((self.service / "codex-sync-status.json").exists())
        self.assertEqual(list(self.service.glob("codex-sync-*.log")), [])
        self.assertFalse(self.lock.exists())

    def test_codex_only_twice_aligned_preserves_daemon_pid(self):
        self.write_codex_cli("0.180.0", daemon_version="0.180.0")
        launcher_pid = self.live_pid()
        daemon_pid = self.live_pid()
        self.write_daemon_fixture(launcher_pid, daemon_pid, "0.180.0", "0.180.0")
        overrides = self.codex_sandbox_overrides()
        for _ in range(2):
            result = self.run_script("--codex-only", overrides=overrides)
            self.assertEqual(result.returncode, 0, result.stderr)
            status = self.codex_status()
            self.assertEqual(status["status"], "aligned")
            self.assertEqual(status["reason"], "daemon_already_current")
            self.assertEqual(status["action"], "already_current")
            self.assertEqual(status["cli_version_before"], "0.180.0")
            self.assertEqual(status["cli_version_after"], "0.180.0")
            self.assertEqual(status["daemon_pid_before"], daemon_pid)
            self.assertEqual(status["daemon_pid_after"], daemon_pid)
            os.kill(launcher_pid, 0)
            os.kill(daemon_pid, 0)
        updates = [
            event for event in self.events("codex")
            if event["args"][:2] == ["wrapper", "update"]
        ]
        self.assertEqual(len(updates), 2, "each rerun must remain idempotently aligned")
        self.assertFalse(self.deploy_root.exists())
        self.assertFalse(self.lock.exists())

    def test_codex_only_from_codex_ancestor_defers_twice_without_daemon_disruption(self):
        self.write_codex_cli("0.179.0", target_version="0.180.0", daemon_version="0.176.0")
        launcher_pid = self.live_pid()
        daemon_pid = self.live_pid()
        self.write_daemon_fixture(launcher_pid, daemon_pid, "0.176.0", "0.179.0")
        self.write_closed_codex_state()
        self.write_lsof_unix(daemon_pid)
        overrides = self.codex_sandbox_overrides(
            TEST_PS_ANCESTOR_UID=str(os.getuid()),
            TEST_PS_ANCESTOR_COMMAND="/usr/bin/codex",
        )
        for _ in range(2):
            result = self.run_script("--codex-only", overrides=overrides)
            self.assertEqual(result.returncode, 0, result.stderr)
            status = self.codex_status()
            self.assertEqual(status["status"], "deferred")
            self.assertEqual(status["reason"], "not_independent")
            self.assertEqual(status["daemon_pid_after"], daemon_pid)
            self.assertEqual(status["daemon_version_after"], "0.176.0")
            os.kill(launcher_pid, 0)
            os.kill(daemon_pid, 0)
        self.assertEqual(self.codex_status()["cli_version_after"], "0.180.0")
        self.assertEqual(self.codex_status()["daemon_pid_after"], daemon_pid)

    def test_stale_busy_daemon_defers_without_signal_or_version_change(self):
        self.write_codex_cli("0.179.0", target_version="0.180.0", daemon_version="0.176.0")
        launcher_pid = self.live_pid()
        daemon_pid = self.live_pid()
        client_pid = self.live_pid()
        self.write_daemon_fixture(launcher_pid, daemon_pid, "0.176.0", "0.179.0")
        self.write_closed_codex_state()
        self.write_lsof_unix(daemon_pid, clients=(client_pid,))
        result = self.run_script("--codex-only", overrides=self.codex_sandbox_overrides())
        self.assertEqual(result.returncode, 0, result.stderr)
        status = self.codex_status()
        self.assertEqual(status["status"], "deferred")
        self.assertEqual(status["reason"], "daemon_busy")
        self.assertEqual(status["cli_version_after"], "0.180.0")
        self.assertEqual(status["daemon_pid_after"], daemon_pid)
        self.assertEqual(status["daemon_version_after"], "0.176.0")
        os.kill(launcher_pid, 0)
        os.kill(daemon_pid, 0)

    def test_updater_failure_rolls_back_and_retry_updates_cli_only(self):
        self.write_codex_cli("0.179.0", target_version="0.180.0", daemon_version="0.176.0")
        launcher_pid = self.live_pid()
        daemon_pid = self.live_pid()
        self.write_daemon_fixture(launcher_pid, daemon_pid, "0.176.0", "0.179.0")
        self.write_closed_codex_state()
        self.write_lsof_unix(daemon_pid)
        (self.codex_test / "update-mode").write_text("fail-after\n", encoding="utf-8")
        overrides = self.codex_sandbox_overrides(
            TEST_PS_ANCESTOR_UID=str(os.getuid()),
            TEST_PS_ANCESTOR_COMMAND="/usr/bin/codex",
        )
        failed = self.run_script("--codex-only", overrides=overrides)
        self.assertEqual(failed.returncode, 1, failed.stderr)
        status = self.codex_status()
        self.assertEqual(status["status"], "failed")
        self.assertEqual(status["reason"], "updater_failed")
        self.assertEqual(status["action"], "rolled_back")
        self.assertEqual(status["cli_version_after"], "0.179.0")
        self.assertEqual(
            os.readlink(self.codex_home / "packages/standalone/current"),
            "releases/0.179.0-aarch64-apple-darwin",
        )
        os.kill(launcher_pid, 0)
        os.kill(daemon_pid, 0)

        (self.codex_test / "update-mode").write_text("success\n", encoding="utf-8")
        retried = self.run_script("--codex-only", overrides=overrides)
        self.assertEqual(retried.returncode, 0, retried.stderr)
        status = self.codex_status()
        self.assertEqual(status["status"], "deferred")
        self.assertEqual(status["reason"], "not_independent")
        self.assertEqual(status["cli_version_after"], "0.180.0")
        self.assertEqual(status["daemon_pid_after"], daemon_pid)
        self.assertEqual(
            os.readlink(self.codex_home / "packages/standalone/current"),
            "releases/0.180.0-aarch64-apple-darwin",
        )
        os.kill(launcher_pid, 0)
        os.kill(daemon_pid, 0)

    def test_independent_idle_daemon_is_gracefully_recovered(self):
        old_process, old_daemon_pid, new_process, new_daemon_pid = self.configure_daemon_replacement("0.180.0")
        result = self.run_script("--codex-only", overrides=self.codex_sandbox_overrides())
        self.assertEqual(result.returncode, 0, result.stderr)
        status = self.codex_status()
        self.assertEqual(status["status"], "aligned")
        self.assertEqual(status["reason"], "daemon_caught_up")
        self.assertEqual(status["action"], "daemon_caught_up")
        self.assertEqual(status["cli_version_before"], "0.180.0")
        self.assertEqual(status["cli_version_after"], "0.180.0")
        self.assertEqual(status["daemon_version_before"], "0.176.0")
        self.assertEqual(status["daemon_version_after"], "0.180.0")
        self.assertEqual(status["daemon_pid_before"], old_daemon_pid)
        self.assertEqual(status["daemon_pid_after"], new_daemon_pid)
        self.assertEqual(old_process.wait(timeout=3), 0)
        with self.assertRaises(ProcessLookupError):
            os.kill(old_daemon_pid, 0)
        os.kill(new_process.pid, 0)
        os.kill(new_daemon_pid, 0)

    def test_failed_daemon_upgrade_recovers_previously_running_release(self):
        old_process, old_daemon_pid, recovered_process, recovered_pid = self.configure_daemon_replacement(
            "0.176.0", require_selected_release=True,
        )
        result = self.run_script("--codex-only", overrides=self.codex_sandbox_overrides(), timeout=55)
        self.assertEqual(result.returncode, 1, result.stderr)
        status = self.codex_status()
        self.assertEqual(status["status"], "failed")
        self.assertEqual(status["reason"], "daemon_catchup_failed")
        self.assertEqual(status["action"], "rolled_back")
        self.assertEqual(status["daemon_pid_before"], old_daemon_pid)
        self.assertEqual(status["daemon_pid_after"], recovered_pid)
        self.assertEqual(status["daemon_version_after"], "0.176.0")
        self.assertEqual(status["cli_version_after"], "0.180.0")
        self.assertEqual(os.readlink(self.codex_home / "packages/standalone/current"), "releases/0.180.0-aarch64-apple-darwin")
        self.assertEqual(old_process.wait(timeout=3), 0)
        os.kill(recovered_process.pid, 0)
        os.kill(recovered_pid, 0)

    def configure_daemon_replacement(self, replacement_version, require_selected_release=False):
        self.write_codex_cli("0.180.0", target_version="0.180.0", daemon_version="0.176.0")
        new_pid_file = self.root / "new-launcher-child.pid"
        new_process, new_daemon_pid = self.start_fixture_launcher(new_pid_file)
        old_pid_file = self.root / "old-launcher-child.pid"
        old_updates_file = self.root / "launcher-updates-old-launcher-child.json"
        old_process, old_daemon_pid = self.start_fixture_launcher(old_pid_file, updates={})
        self.write_daemon_fixture(
            old_process.pid,
            old_daemon_pid,
            "0.176.0",
            "0.180.0",
        )
        self.write_closed_codex_state()
        self.write_lsof_unix(old_daemon_pid)
        after_ps = self.root / "ps-after"
        _, replacement_bin = self.codex_paths(replacement_version)
        self.write_ps_rows([
            (new_process.pid, os.getpid(), f"{self.home}/.deno/bin/deno run -A {self.codex_home}/bin/codex-daemon-start.ts"),
            (
                new_daemon_pid,
                new_process.pid,
                f"{replacement_bin} app-server --remote-control --listen unix:// --managed-daemon",
            ),
        ], path=after_ps)
        after_launchctl = self.root / "launchctl-after"
        launch_state = f"state = running\npid = {new_process.pid}\n"
        if require_selected_release:
            launch_state += f"fixture required selector = releases/{replacement_version}-aarch64-apple-darwin\n"
        after_launchctl.write_text(launch_state, encoding="utf-8")
        after_pid = self.root / "pid-after"
        after_pid.write_text(
            json.dumps({
                "pid": new_daemon_pid,
                "bootId": "fixture-boot-id",
                "processStartTime": "Wed Dec 23 08:00:00 2026",
            }) + "\n",
            encoding="utf-8",
        )
        after_owner = self.root / "owner-after"
        after_owner.write_text(
            json.dumps({"pid": new_daemon_pid, "bootId": "fixture-boot-id"}) + "\n",
            encoding="utf-8",
        )
        after_version = self.root / "daemon-version-after"
        after_version.write_text(replacement_version + "\n", encoding="utf-8")
        old_updates_file.write_text(
            json.dumps({
                str(after_ps): str(self.ps_file),
                str(after_launchctl): str(self.codex_launchctl_file),
                str(after_pid): str(self.codex_state / "app-server.pid"),
                str(after_owner): str(self.codex_state / "launcher-owner.json"),
                str(after_version): str(self.codex_state / ".fixture-app-server-version"),
            }),
            encoding="utf-8",
        )
        return old_process, old_daemon_pid, new_process, new_daemon_pid

    def test_fast_package_uses_snapshot_and_accepts_absent_previous_release_on_bash_32(self):
        fixture = self.root / "source snapshot"
        wrapper = fixture / "cpp" / "gateway" / "packaging" / "macos" / "mac-service.cpp"
        wrapper.parent.mkdir(parents=True)
        wrapper.write_text("captured wrapper\n")
        (fixture / "static").mkdir()
        (fixture / "static" / "asset.js").write_text("captured asset\n")
        (self.repo / "static").mkdir()
        (self.repo / "static" / "asset.js").write_text("changed live asset\n")
        packager = fixture / "ops" / "package-mac-from-build-root.py"
        self.write_executable(packager, """#!/usr/bin/python3
import argparse
from pathlib import Path
p = argparse.ArgumentParser()
for flag in ('source', 'work-dir', 'archive', 'build-root', 'sqlite-object', 'identity', 'output'):
    p.add_argument('--' + flag)
a = p.parse_args()
source = Path(a.source)
assert source == Path(__file__).resolve().parents[1]
assert source.name.startswith('worktree.')
assert (source / 'cpp/gateway/packaging/macos/mac-service.cpp').read_text() == 'captured wrapper\\n'
assert (source / 'static/asset.js').read_text() == 'captured asset\\n'
Path(a.output).write_bytes(b'fixture archive')
""")
        build_root = self.root / "completed build"
        receipt = build_root / "runs" / "1" / "provenance.json"
        receipt.parent.mkdir(parents=True)
        receipt.write_text(json.dumps({
            "source_identity": {"worktree_clean": True, "commit": IDENTITY},
            "identity_unchanged": True,
            "inputs_unchanged": True,
            "arguments": {"release_commit": IDENTITY},
        }))
        (build_root / "libuos_gateway.a").touch()
        sqlite_object = self.root / "sqlite.o"
        sqlite_object.touch()

        result = self.run_script("--dry-run", "--build-root", build_root, "--sqlite-object", sqlite_object,
                                 overrides={"TEST_BUILD_FIXTURE": fixture})

        self.assertEqual(result.returncode, 0, self.read_log())
        self.assertIn("fast packaging from verified build root", self.read_log())
        self.assertNotIn("falling back", self.read_log())
        self.assertFalse(self.lock.exists())

    def test_stale_supplied_archive_is_rejected_even_with_existing_release(self):
        archive = self.root / "archive.tar.gz"
        archive.write_bytes(b"fixture archive\n")
        initial = self.run_script("--dry-run", "--archive", archive)
        self.assertEqual(initial.returncode, 0, self.read_log())
        (self.service / "current").symlink_to("releases/" + IDENTITY)
        result = self.run_script("--archive", archive, overrides={"TEST_ARCHIVE_ID": "8" * 40})
        self.assertEqual(result.returncode, 1, self.read_log())
        self.assertIn("VERSION does not match the captured Git commit and tree", self.read_log())
        self.assertEqual(os.readlink(self.service / "current"), "releases/" + IDENTITY)
        self.assertEqual(self.events("launchctl"), [])
        self.assertEqual(self.events("brew"), [])
        self.assertFalse(any(event["args"][:1] == ["worktree"] for event in self.events("git")))
        self.assertFalse(self.lock.exists())

    def restart_fixture(self):
        previous_id = "2" * 40
        previous = self.service / "releases" / previous_id
        self.write_executable(previous / "bin" / "uos-gateway", "#!/bin/sh\nexit 0\n")
        (previous / "VERSION").write_text(json.dumps({"gitCommit": previous_id}), encoding="utf-8")
        (self.service / "current").symlink_to("releases/" + previous_id)
        archive = self.root / "candidate.tar.gz"
        archive.write_bytes(b"fixture archive\n")
        pid = self.live_pid()
        listener = self.root / "listener"
        listener.write_text(f"COMMAND PID USER\nuos-gateway {pid} owner\n", encoding="utf-8")
        gateway_launchctl = self.root / "gateway-launchctl"
        gateway_launchctl.write_text(f"pid = {pid}\n", encoding="utf-8")
        # The launcher's own helper is a child of the same PID and must not count as a worker.
        self.ps_file.write_text(f"19999|{pid}|{os.getuid()}|fixture|grep -aq -- --mac-service uos-gateway\n"
                                f"20000|{pid}|{os.getuid()}|fixture|uos-gateway --mac-service-worker-v2 state release\n", encoding="utf-8")
        options = {
            "TEST_HEALTH_FROM_SELECTOR": "1",
            "TEST_LSOF_LISTENER_FILE": listener,
            "TEST_GATEWAY_LAUNCHCTL_FILE": gateway_launchctl,
            "TEST_PS_FILE": self.ps_file,
        }
        return previous_id, archive, options

    def test_preflight_failure_leaves_selector_and_service_untouched(self):
        previous, archive, options = self.restart_fixture()
        result = self.run_script("--archive", archive, overrides=dict(options, TEST_SMOKE_EXIT="1"))
        self.assertEqual(result.returncode, 1, self.read_log())
        self.assertIn("failed its spare-port preflight", self.read_log())
        self.assertEqual(os.readlink(self.service / "current"), "releases/" + previous)
        self.assertEqual(len(self.events("smoke")), 1)
        self.assertEqual(self.events("launchctl"), [])
        self.assertEqual(self.events("curl"), [])
        self.assertFalse((self.deploy_root / "activation.json").exists())

    def test_crash_looping_candidate_rolls_back_quickly(self):
        previous, archive, options = self.restart_fixture()
        start = time.monotonic()
        result = self.run_script("--archive", archive, overrides=dict(
            options, TEST_CRASH_WORKER=self.root / "worker-restarted", TEST_CANDIDATE_HEALTH_DELAY="60"))
        self.assertLess(time.monotonic() - start, 8)
        self.assertEqual(result.returncode, 20, self.read_log())
        self.assertIn("candidate worker exited or restarted", self.read_log())
        self.assertEqual(os.readlink(self.service / "current"), "releases/" + previous)
        kicks = [item["args"][1] for item in self.events("launchctl") if item["args"][0] == "kickstart"]
        self.assertEqual(kicks, ["-kp", "-k"])

    def test_slow_healthy_restart_succeeds_within_deadline(self):
        _, archive, options = self.restart_fixture()
        result = self.run_script("--archive", archive, "--skip-admin-smoke",
                                 overrides=dict(options, TEST_CANDIDATE_HEALTH_DELAY="8"), timeout=25)
        self.assertEqual(result.returncode, 0, self.read_log())
        self.assertEqual(os.readlink(self.service / "current"), "releases/" + IDENTITY)
        self.assertIn("activation healthy", self.read_log())
        kicks = [item["args"][1] for item in self.events("launchctl") if item["args"][0] == "kickstart"]
        self.assertEqual(kicks, ["-kp"])

    def test_listener_mismatch_restores_previous_verified_release(self):
        previous, archive, options = self.restart_fixture()
        result = self.run_script("--archive", archive, "--skip-admin-smoke",
                                 overrides=dict(options, TEST_LISTENER_REJECT_ID=IDENTITY))
        self.assertEqual(result.returncode, 20, self.read_log())
        self.assertEqual(os.readlink(self.service / "current"), "releases/" + previous)
        self.assertEqual(json.loads((self.deploy_root / "status.json").read_text())["stage"], "rolled-back")
        self.assertIn("do not match LaunchAgent PID", self.read_log())
        kicks = [item for item in self.events("launchctl") if item["args"][0] == "kickstart"]
        self.assertEqual(len(kicks), 2)
        self.assertFalse(self.lock.exists())

    def test_ordinary_already_healthy_deploy_still_syncs_codex(self):
        self.write_codex_cli("0.180.0", daemon_version="0.180.0")
        codex_launcher_pid = self.live_pid()
        codex_daemon_pid = self.live_pid()
        self.write_daemon_fixture(
            codex_launcher_pid,
            codex_daemon_pid,
            "0.180.0",
            "0.180.0",
        )
        self.service.mkdir(parents=True)
        (self.service / "current").symlink_to("releases/" + IDENTITY)
        archive = self.root / "gateway archive.tar.gz"
        archive.write_bytes(b"fixture archive\n")
        gateway_pid = self.live_pid()
        listener = self.root / "lsof-listener"
        listener.write_text(
            "COMMAND PID USER FD TYPE DEVICE SIZE/OFF NODE NAME\n"
            f"uos-gateway {gateway_pid} nv 5u IPv4 0x0 0t0 TCP 127.0.0.1:7999 (LISTEN)\n",
            encoding="utf-8",
        )
        gateway_launchctl = self.root / "gateway-launchctl"
        gateway_launchctl.write_text(
            f"state = running\npid = {gateway_pid}\n",
            encoding="utf-8",
        )
        result = self.run_script(
            "--archive",
            archive,
            overrides=self.codex_sandbox_overrides(
                TEST_LSOF_LISTENER_FILE=str(listener),
                TEST_GATEWAY_LAUNCHCTL_FILE=str(gateway_launchctl),
            ),
        )
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(self.codex_status()["status"], "aligned")
        status = json.loads((self.deploy_root / "status.json").read_text(encoding="utf-8"))
        self.assertEqual(status["stage"], "success")
        updates = [
            event for event in self.events("codex")
            if event["args"][:2] == ["wrapper", "update"]
        ]
        self.assertEqual(len(updates), 1, "already-healthy deploy must still sync Codex")
        os.kill(gateway_pid, 0)
        os.kill(codex_launcher_pid, 0)
        os.kill(codex_daemon_pid, 0)
        self.assertFalse(self.lock.exists())


if __name__ == "__main__":
    unittest.main()
