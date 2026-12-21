#!/usr/bin/env python3
"""Offline release/alert regressions under the gateway's qualified OS boundary."""
import contextlib
import fcntl
import http.client
import http.server
import importlib.util
import io
import json
import os
from pathlib import Path
import stat
import sys
import tempfile
import threading
from types import SimpleNamespace
import unittest
from unittest.mock import patch

sys.dont_write_bytecode = True


def load(name, path):
    spec = importlib.util.spec_from_file_location(name, path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


release = load("native_release", Path(__file__).with_name("release.py"))
OLD_SHA = "1" * 40
NEW_SHA = "2" * 40


class ReleaseTests(unittest.TestCase):
    def setUp(self):
        self.temporary = tempfile.TemporaryDirectory()
        self.addCleanup(self.temporary.cleanup)
        self.root = Path(self.temporary.name)
        self.sha = OLD_SHA
        self.active = True
        self.fail_new = False
        self.fail_rollback = False
        self.bad_header = False
        self.http_status = 200
        self.status = "available"
        self.notifications = []
        self.calls = []
        self.main_pid = 100
        self.stop_timeout = b"15s"
        fixture = self

        class Handler(http.server.BaseHTTPRequestHandler):
            def do_GET(self):
                self.send_response(fixture.http_status)
                self.send_header("x-uos-git-sha", "wrong" if fixture.bad_header else fixture.sha)
                self.send_header("x-uos-deployment-id", "vps-" + fixture.sha)
                self.end_headers()
                self.wfile.write(json.dumps({"status": fixture.status, "release": {
                    "git_sha": fixture.sha, "deployment_id": "vps-" + fixture.sha}}).encode())

            def do_POST(self):
                fixture.notifications.append((self.path, self.rfile.read(int(self.headers["Content-Length"]))))
                self.send_response(204)
                self.end_headers()

            def log_message(self, *_):
                pass

        self.server = http.server.ThreadingHTTPServer(("127.0.0.1", 0), Handler)
        self.thread = threading.Thread(target=self.server.serve_forever, kwargs={"poll_interval": 0.01}, daemon=True)
        self.thread.start()
        self.addCleanup(self.stop_server)
        self.url = f"http://127.0.0.1:{self.server.server_port}/health"
        self.ntfy = self.url.replace("/health", "/alerts")
        self.service = "fixture.service"
        self.drop_in = self.root / (self.service + ".d") / "50-native-release.conf"
        self.drop_in.parent.mkdir()
        self.runtime_override = self.root / "run/systemd/system" / (self.service + ".d") / "90-drain.conf"
        self.runtime_override.parent.mkdir(parents=True)
        self.current = self.root / "launch.previous.json"
        self.candidate = self.root / "candidate.json"
        for name in ("old-package", "new-package"):
            package = self.root / name
            (package / "ops").mkdir(parents=True)
            (package / "ops/launch-native.sh").write_text("#!/bin/sh\nexit 0\n")
        self.document = {"schema": "uos-gateway-launch-v1", "packageRoot": str(self.root / "old-package"),
                         "stateRoot": str(self.root), "packageManifestSha256": "3" * 64,
                         "hostname": "127.0.0.1", "port": self.server.server_port}
        self.current.write_text(json.dumps(self.document))
        self.current.chmod(0o600)
        self.document["packageRoot"] = str(self.root / "new-package")
        self.candidate.write_text(json.dumps(self.document))
        self.candidate.chmod(0o600)
        self.launch = self.root / "launch.candidate.json"
        self.options = SimpleNamespace(service=self.service, current_launch=self.current, candidate=self.candidate,
                                       drop_in=self.drop_in, release="candidate", git_sha=NEW_SHA, timeout=1,
                                       lock=self.root / "deploy.lock")
        self.patcher = patch.object(release, "systemctl", side_effect=self.systemctl)
        self.patcher.start()
        self.addCleanup(self.patcher.stop)

    def stop_server(self):
        self.server.shutdown()
        self.server.server_close()
        self.thread.join(timeout=2)

    def systemctl(self, *arguments, **_):
        self.calls.append(arguments)
        if arguments[0] == "is-active":
            return SimpleNamespace(returncode=0 if self.active else 3)
        if arguments[0] == "daemon-reload":
            self.stop_timeout = b"15s"  # Packaged unit; later drop-ins win.
            for drop_in in (self.drop_in, self.runtime_override):
                if drop_in.exists():
                    for line in drop_in.read_bytes().splitlines():
                        if line.startswith(b"TimeoutStopSec="):
                            self.stop_timeout = line.split(b"=", 1)[1]
                            if self.stop_timeout.isdigit():
                                self.stop_timeout += b"s"
        if arguments[0] == "show":
            self.assertEqual(arguments, ("show", "--property=TimeoutStopUSec", "--value", self.service))
            return SimpleNamespace(returncode=0, stdout=self.stop_timeout + b"\n")
        if arguments[0] == "restart":
            self.main_pid += 1
            selected = self.drop_in.exists() and str(self.launch) in self.drop_in.read_text()
            if selected:
                self.assertEqual(stat.S_IMODE(self.launch.stat().st_mode), 0o600)
            self.sha = NEW_SHA if selected else OLD_SHA
            self.active = not (self.fail_new if selected else self.fail_rollback)
        return SimpleNamespace(returncode=0)

    def deploy(self):
        with contextlib.redirect_stdout(io.StringIO()) as output:
            release.locked_cutover(self.options)
        return output.getvalue()

    def main(self):
        with patch.object(sys, "argv", ["release.py", "check", "--service", self.service,
                                       "--url", self.url, "--ntfy-url", self.ntfy]):
            with contextlib.redirect_stderr(io.StringIO()):
                return release.main()

    def cutover_main(self):
        arguments = ["release.py", "cutover", "--service", self.service, "--ntfy-url", self.ntfy,
                     "--release", "candidate", "--git-sha", NEW_SHA, "--timeout", "1"]
        for flag, value in (("current-launch", self.current), ("candidate", self.candidate),
                            ("drop-in", self.drop_in), ("lock", self.options.lock)):
            arguments.extend(["--" + flag, str(value)])
        with patch.object(sys, "argv", arguments), contextlib.redirect_stderr(io.StringIO()):
            return release.main()

    def test_runtime_180_second_override_refuses_activation_without_restart(self):
        previous = b"[Service]\nTimeoutStopSec=15\n# previous selection\n"
        self.drop_in.write_bytes(previous)
        override = b"[Service]\nTimeoutStopSec=180s\n"
        self.runtime_override.write_bytes(override)
        pid = self.main_pid
        self.assertEqual(self.cutover_main(), 1)
        self.assertNotIn(("restart", self.service), self.calls)
        self.assertNotIn(("reset-failed", self.service), self.calls)
        self.assertEqual(self.main_pid, pid)
        self.assertEqual(self.stop_timeout, b"180s")
        self.assertEqual(self.drop_in.read_bytes(), previous)
        self.assertEqual(self.runtime_override.read_bytes(), override)
        self.assertEqual(release.health(self.service, self.url), OLD_SHA)
        self.assertIn(b"TimeoutStopUSec must be exactly 15s", self.notifications[0][1])

    def test_normal_activation_timeout_check_is_read_only(self):
        self.deploy()
        pid = self.main_pid
        self.calls.clear()
        release.require_stop_timeout(self.service)
        self.assertEqual(self.stop_timeout, b"15s")
        self.assertEqual(self.main_pid, pid)
        self.assertEqual(self.calls, [("show", "--property=TimeoutStopUSec", "--value", self.service)])
        self.assertEqual(release.health(self.service, self.url), NEW_SHA)

    def test_stop_timeout_query_fails_closed(self):
        for code, output in ((0, b""), (0, b"14s\n"), (0, b"16s\n"), (0, b"180s\n"),
                             (0, b"infinity\n"), (0, b"15s\n180s\n"), (1, b"15s\n")):
            with self.subTest(code=code, output=output):
                result = SimpleNamespace(returncode=code, stdout=output)
                with patch.object(release, "systemctl", return_value=result) as command:
                    with self.assertRaises(release.Failure):
                        release.require_stop_timeout(self.service)
                command.assert_called_once_with("show", "--property=TimeoutStopUSec", "--value", self.service)

    def test_unreadable_stop_timeout_prevents_any_restart(self):
        original = self.systemctl

        def unreadable(*arguments, **kwargs):
            result = original(*arguments, **kwargs)
            return SimpleNamespace(returncode=1) if arguments[0] == "show" else result

        with patch.object(release, "systemctl", side_effect=unreadable):
            self.assertEqual(self.cutover_main(), 1)
        self.assertNotIn(("restart", self.service), self.calls)
        self.assertEqual(self.sha, OLD_SHA)
        self.assertFalse(self.drop_in.exists())

    def test_rollback_rechecks_runtime_stop_timeout_before_restart(self):
        self.fail_new = True
        original = self.systemctl

        def override_after_restart(*arguments, **kwargs):
            result = original(*arguments, **kwargs)
            if arguments[0] == "restart":
                self.runtime_override.write_text("[Service]\nTimeoutStopSec=180s\n")
            return result

        with patch.object(release, "systemctl", side_effect=override_after_restart):
            self.assertEqual(self.cutover_main(), 1)
        self.assertEqual(self.calls.count(("restart", self.service)), 1)
        self.assertNotIn(("reset-failed", self.service), self.calls)
        self.assertIn(b"rollback did not become healthy", self.notifications[0][1])
        self.assertIn(b"TimeoutStopUSec must be exactly 15s", self.notifications[0][1])

    def test_private_creation_independent_of_umask(self):
        for mask in (0, 0o022, 0o777):
            with self.subTest(umask=mask):
                path = self.root / str(mask)
                previous = os.umask(mask)
                try:
                    release.write_new(path, b"{}\n", os.getuid(), os.getgid())
                finally:
                    os.umask(previous)
                self.assertEqual(stat.S_IMODE(path.stat().st_mode), 0o600)
                self.assertEqual(path.stat().st_uid, self.current.stat().st_uid)
                self.assertEqual(path.read_bytes(), b"{}\n")

    def test_success_checks_exact_identity_and_does_not_overwrite_launch(self):
        self.assertIn("Cutover ready", self.deploy())
        self.assertEqual(json.loads(self.launch.read_bytes()), self.document)
        self.assertEqual(stat.S_IMODE(self.launch.stat().st_mode), 0o600)
        self.assertIn(str(self.launch), self.drop_in.read_text())
        self.assertIn("new-package/ops/launch-native.sh", self.drop_in.read_text())
        self.assertEqual(self.calls.count(("restart", self.service)), 1)
        with self.assertRaises(FileExistsError):
            self.deploy()
        self.assertEqual(self.calls.count(("restart", self.service)), 1)

    def test_rejects_public_input_before_any_service_mutation(self):
        self.candidate.chmod(0o644)
        with self.assertRaisesRegex(release.Failure, "0600"):
            self.deploy()
        self.assertFalse(self.calls)
        self.assertFalse(self.launch.exists())

    def test_failed_write_does_not_restart(self):
        with patch.object(release, "write_new", side_effect=OSError("fixture write failed")):
            with self.assertRaises(OSError):
                self.deploy()
        self.assertNotIn(("restart", self.service), self.calls)
        self.assertFalse(self.drop_in.exists())

    def test_failed_candidate_rolls_back_absent_or_existing_drop_in(self):
        for previous in (None, b"[Service]\n# previous selection\n"):
            with self.subTest(previous=previous):
                self.launch.unlink(missing_ok=True)
                self.active = True
                self.fail_new = True
                if previous is not None:
                    self.drop_in.write_bytes(previous)
                    self.drop_in.chmod(0o644)
                with self.assertRaisesRegex(release.Failure, "restored and healthy"):
                    self.deploy()
                self.assertEqual(self.sha, OLD_SHA)
                if previous is None:
                    self.assertFalse(self.drop_in.exists())
                else:
                    self.assertEqual(self.drop_in.read_bytes(), previous)
                    self.assertEqual(stat.S_IMODE(self.drop_in.stat().st_mode), 0o644)
                self.assertEqual(stat.S_IMODE(self.launch.stat().st_mode), 0o600)

    def test_permission_recheck_prevents_candidate_restart(self):
        original = release.require_systemctl

        def corrupt(*arguments):
            original(*arguments)
            if arguments[0] == "daemon-reload" and self.drop_in.exists():
                self.launch.chmod(0o644)

        with patch.object(release, "require_systemctl", side_effect=corrupt):
            with self.assertRaisesRegex(release.Failure, "restored and healthy"):
                self.deploy()
        self.assertEqual(self.sha, OLD_SHA)
        self.assertNotIn(("restart", self.service), self.calls)

    def test_unhealthy_rollback_is_a_failure(self):
        self.fail_new = self.fail_rollback = True
        with self.assertRaisesRegex(release.Failure, "rollback did not become healthy"):
            self.deploy()
        self.assertFalse(self.drop_in.exists())

    def test_restart_error_and_wrong_identity_roll_back(self):
        original = self.systemctl

        def failed_restart(*arguments, **kwargs):
            result = original(*arguments, **kwargs)
            if arguments[0] == "restart" and self.sha == NEW_SHA:
                return SimpleNamespace(returncode=1)
            return result

        with patch.object(release, "systemctl", side_effect=failed_restart):
            with self.assertRaisesRegex(release.Failure, "restored and healthy"):
                self.deploy()
        self.launch.unlink()
        self.options.git_sha = "4" * 40
        with self.assertRaisesRegex(release.Failure, "restored and healthy"):
            self.deploy()
        self.assertEqual(self.sha, OLD_SHA)

    def test_holds_the_operator_deployment_lock(self):
        with self.options.lock.open("w") as stream:
            self.options.lock.chmod(0o600)
            fcntl.flock(stream.fileno(), fcntl.LOCK_EX | fcntl.LOCK_NB)
            with self.assertRaises(BlockingIOError):
                self.deploy()
        self.assertFalse(self.calls)

    def test_symlink_and_hardlink_input_refused(self):
        self.candidate.unlink()
        self.candidate.symlink_to(self.current)
        with self.assertRaises(release.Failure):
            self.deploy()
        self.candidate.unlink()
        os.link(self.current, self.candidate)
        with self.assertRaises(release.Failure):
            self.deploy()
        self.assertFalse(self.calls)

    def test_health_requires_active_available_and_matching_identity(self):
        self.assertEqual(release.health(self.service, self.url, OLD_SHA), OLD_SHA)
        with self.assertRaises(release.Failure):
            release.health(self.service, self.url, NEW_SHA)
        self.bad_header = True
        with self.assertRaises(release.Failure):
            release.health(self.service, self.url)
        self.bad_header = False
        self.status = "unavailable"
        with self.assertRaises(release.Failure):
            release.health(self.service, self.url)
        self.status = "available"
        self.http_status = 502
        with self.assertRaises(OSError):
            release.health(self.service, self.url)

    def test_inactive_and_502_send_alerts_but_healthy_checks_do_not(self):
        self.assertEqual(self.main(), 0)
        self.assertFalse(self.notifications)
        self.active = False
        self.assertEqual(self.main(), 1)
        self.active = True
        self.http_status = 502
        self.assertEqual(self.main(), 1)
        self.assertEqual([path for path, _ in self.notifications], ["/alerts", "/alerts"])

    def test_notification_failure_remains_a_failed_check(self):
        self.active = False
        with patch.object(release.HTTP, "open", side_effect=OSError("fixture notification failure")):
            self.assertEqual(self.main(), 1)

    def test_truncated_health_still_alerts(self):
        original = release.HTTP.open

        def truncated(request, **kwargs):
            if isinstance(request, str):
                raise http.client.IncompleteRead(b"fixture partial response")
            return original(request, **kwargs)

        with patch.object(release.HTTP, "open", side_effect=truncated):
            self.assertEqual(self.main(), 1)
        self.assertEqual(self.notifications[0][0], "/alerts")
        self.assertNotIn(b"fixture partial response", self.notifications[0][1])

    def test_failed_cutover_alerts_after_healthy_rollback(self):
        self.fail_new = True
        arguments = ["release.py", "cutover", "--service", self.service, "--ntfy-url", self.ntfy,
                     "--release", "candidate", "--git-sha", NEW_SHA, "--timeout", "1"]
        for flag, value in (("current-launch", self.current), ("candidate", self.candidate),
                            ("drop-in", self.drop_in), ("lock", self.options.lock)):
            arguments.extend(["--" + flag, str(value)])
        with patch.object(sys, "argv", arguments), contextlib.redirect_stderr(io.StringIO()):
            self.assertEqual(release.main(), 1)
        self.assertEqual(self.sha, OLD_SHA)
        self.assertIn(b"restored and healthy", self.notifications[0][1])

    def test_systemd_arguments_are_literal(self):
        self.assertEqual(release.quote('/tmp/a $x %n "b"'), '"/tmp/a $$x %%n \\"b\\""')
        with self.assertRaises(release.Failure):
            release.quote("/tmp/injected\nExecStart=bad")


def isolated_tests():
    driver = load("gateway_ci_driver", Path(__file__).resolve().parents[1] / "cmake/ci/driver.py")
    with tempfile.TemporaryDirectory(prefix="native-release-tests-") as directory:
        build = Path(directory)
        (build / "bin").mkdir()
        environment = driver.clean_environment()
        try:
            boundary = driver.find_boundary(build, environment)
        except (OSError, RuntimeError) as error:
            raise RuntimeError("Required gateway OS boundary unavailable (no unrestricted fallback): " + str(error)) from error
        wrapper = build / "bin/release-tests"
        source = driver.FIXTURE_CHECKOUT / "cpp/gateway/ops/release_test.py"
        wrapper.write_text(f"#!/bin/sh\nexec /usr/bin/python3 -B {source} --isolated\n")
        wrapper.chmod(0o700)
        with tempfile.TemporaryDirectory(prefix="native-release-fixture-") as scratch:
            command = driver.boundary_command(boundary, Path(scratch), build, wrapper.name, environment)
            log = build / "release-tests.log"
            code, expired, _ = driver.execute(command, log, cwd=build, environment=environment, timeout=60)
            print(log.read_text())
            return 1 if expired else code


if __name__ == "__main__":
    if sys.argv[1:] == ["--isolated"]:
        if os.environ.get("HOME") != "/tmp/h" or os.environ.get("TMPDIR") != "/tmp/t" or Path.cwd() != Path("/tmp/w"):
            raise RuntimeError("Tests require the supported gateway OS boundary")
        unittest.main(argv=[sys.argv[0]])
    else:
        try:
            sys.exit(isolated_tests())
        except (OSError, RuntimeError) as error:
            sys.exit(str(error))
