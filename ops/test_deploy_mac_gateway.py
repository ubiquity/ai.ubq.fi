#!/usr/bin/env python3
"""Exercise the macOS deploy script with isolated state and fake host commands."""

import json
import os
from pathlib import Path
import shutil
import signal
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
    "shasum",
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
      ls-files|diff|status)
        exit 0
        ;;
      worktree)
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
    printf '{"gitCommit":"%s"}\n' "$TEST_REPO_ID" > "$staging/VERSION"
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


class DeployMacGatewayTest(unittest.TestCase):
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
                timeout=10,
                check=False,
            )
            if result.returncode != 0:
                raise RuntimeError(
                    "Darwin fixture sandbox unavailable: " + (result.stderr or result.stdout).strip())

    def setUp(self):
        scratch = tempfile.TemporaryDirectory(prefix="deploy mac gateway test ")
        self.addCleanup(scratch.cleanup)
        self.root = Path(scratch.name)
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
        self.env = {
            "PATH": f"{self.bin}:/usr/bin:/bin:/usr/sbin:/sbin",
            "HOME": str(self.home),
            "TMPDIR": str(self.tmp),
            "LC_ALL": "C",
            "UOS_DEPLOY_CAFFEINATED": "1",
            "TEST_FAKE_BIN": str(self.bin),
            "TEST_FAKE_LOG": str(self.fake_log),
            "TEST_REPO_ID": IDENTITY,
            "TEST_LOCK_PATH": str(self.lock),
            "TEST_LOCK_OBSERVED": str(self.observed_lock_pid),
        }

    def run_script(self, *args, overrides=None):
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
            "/bin/bash",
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
            stdout, stderr = process.communicate(timeout=15)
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


if __name__ == "__main__":
    unittest.main()
