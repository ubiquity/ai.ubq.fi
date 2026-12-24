#!/usr/bin/env python3
"""Exercise the native Mac supervisor over real inherited loopback sockets."""

from concurrent.futures import ThreadPoolExecutor
import contextlib
import http.client
import os
from pathlib import Path
import signal
import socket
import sqlite3
import subprocess
import sys
import tempfile
import threading
import time
import unittest

from ops import test_deploy_mac_gateway as deploy_fixture

MACOS = Path(__file__).resolve().parents[1] / "cpp/gateway/packaging/macos"
OLD = "1" * 40
NEW = "2" * 40
BROKEN = "3" * 40

FIXTURE = Path(__file__).resolve().with_name("fixtures") / "mac_gateway_handoff.cpp"


def request_control(service, pid, command):
    # Use a subprocess cwd for the short Unix address. Chdir in the caller
    # would race the concurrent HTTP and handoff attempts.
    helper = r'''
import socket, struct, sys
with socket.socket(socket.AF_UNIX) as control:
    control.settimeout(9)
    control.connect(".handoff.sock")
    assert struct.unpack("i", control.getsockopt(0, 2, 4))[0] == int(sys.argv[1])
    control.sendall((sys.argv[2] + "\n").encode())
    print(control.makefile("rb").readline(256).decode().strip())
'''
    return subprocess.check_output([sys.executable, "-B", "-c", helper, str(pid), command], cwd=service, text=True).strip()


class MacGatewayHandoffTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        deploy_fixture.DeployMacGatewayTest.setUpClass()

    def test_stream_completion_busy_refusal_and_failed_candidate_preserve_listener(self):
        with tempfile.TemporaryDirectory(prefix="gateway-handoff-") as temporary:
            root = Path(temporary).resolve()
            state = root / "state"
            service = state / ".data/cpp-gateway"
            for directory in (service, root / "home", root / "tmp"):
                directory.mkdir(parents=True)
            (state / ".env").write_text("FIXTURE_DEPLOY_GENERATION=first\n")
            with sqlite3.connect(state / ".data/fixture.sqlite") as db:
                db.executescript("CREATE TABLE activations(identity TEXT); CREATE TABLE streams(id TEXT UNIQUE, identity TEXT);")
            binary = root / "fixture"
            subprocess.run(["/usr/bin/clang++", "-std=c++20", "-Wall", "-Wextra", "-Wshadow", "-Wconversion", "-Werror",
                            "-I", str(MACOS), str(FIXTURE), str(MACOS / "mac-handoff.cpp"), "-lsqlite3", "-o", str(binary)],
                           check=True, timeout=120)
            for identity in (OLD, NEW, BROKEN):
                release = service / "releases" / identity / "bin"
                release.mkdir(parents=True)
                os.link(binary, release / "uos-gateway")
            (service / "current").symlink_to("releases/" + OLD)
            with socket.socket() as available:
                available.bind(("127.0.0.1", 0))
                port = available.getsockname()[1]
            env = {"PATH": "/usr/bin:/bin", "HOME": str(root / "home"), "TMPDIR": str(root / "tmp"),
                   "HANDOFF_PORT": str(port)}
            with (root / "service.log").open("w+") as log:
                service_process = subprocess.Popen([str(deploy_fixture.SANDBOX_EXEC), "-p", deploy_fixture.SANDBOX_PROFILE, str(binary),
                                                    "--mac-service", str(state), str(service / "releases" / OLD)],
                                                   cwd=root / "home", env=env, stdout=log, stderr=log, start_new_session=True)
                try:
                    self.exercise_handoff(state, service, service_process, port)
                except Exception:
                    log.seek(0)
                    sys.stderr.write(log.read())
                    raise
                finally:
                    service_process.terminate()
                    try:
                        service_process.wait(timeout=5)
                    except subprocess.TimeoutExpired:
                        os.killpg(service_process.pid, signal.SIGKILL)
                        service_process.wait(timeout=5)

    def exercise_handoff(self, state, service, service_process, port):
        def health(timeout=1.5):
            started = time.monotonic()
            with contextlib.closing(http.client.HTTPConnection("127.0.0.1", port, timeout=timeout)) as connection:
                connection.request("GET", "/health", headers={"Connection": "close"})
                response = connection.getresponse()
                latency = time.monotonic() - started
                self.assertEqual(response.status, 200)
                return response.read().decode(), latency

        for _ in range(100):
            try:
                self.assertEqual(health()[0], OLD)
                break
            except OSError:
                if service_process.poll() is not None:
                    self.fail("fixture supervisor exited")
                time.sleep(0.02)
        else:
            self.fail("fixture did not start")
        pid = service_process.pid
        initial = request_control(service, pid, "STATUS").split()
        self.assertEqual(request_control(service, pid, "CHECK_ENV").split(), initial)
        stop_probes = threading.Event()
        observations = []

        def health_probes():
            while not stop_probes.is_set():
                observations.append(health())
                stop_probes.wait(0.025)

        def stream(index):
            with contextlib.closing(http.client.HTTPConnection("127.0.0.1", port, timeout=9)) as connection:
                connection.request("GET", f"/events/{index}")
                response = connection.getresponse()
                self.assertEqual(response.readline(), f"data: start {OLD}\n".encode())
                self.assertEqual(response.readline(), b"\n")
                started[index].set()
                self.assertEqual(response.read(), f"data: complete {index}\n\n".encode())

        started = [threading.Event() for _ in range(8)]
        with ThreadPoolExecutor(max_workers=10) as pool:
            probes = pool.submit(health_probes)
            try:
                streams = [pool.submit(stream, index) for index in range(8)]
                self.assertTrue(all(event.wait(3) for event in started))
                busy = request_control(service, pid, f"SWITCH {OLD} {NEW}")
                self.assertTrue(busy.startswith("BUSY"), busy)
                self.assertEqual(request_control(service, pid, "STATUS").split(), initial)
                (state / "quiesce-requested").unlink()
                upgrading = pool.submit(request_control, service, pid, f"SWITCH {OLD} {NEW}")
                for _ in range(200):
                    if (state / "quiesce-requested").exists():
                        break
                    time.sleep(0.005)
                self.assertTrue((state / "quiesce-requested").exists())
                self.assertEqual(health()[0], OLD)
                (state / "release-streams").touch()
                for finished in streams:
                    finished.result(timeout=4)
                activated = upgrading.result(timeout=6).split()
                self.assertEqual(activated[:2], initial[:2])
                self.assertEqual(activated[-1], NEW)
                self.assertNotEqual(activated[2], initial[2])
                self.assertEqual(health()[0], NEW)
                failed = request_control(service, pid, f"SWITCH {NEW} {BROKEN}")
                self.assertTrue(failed.startswith("ERROR"), failed)
                self.assertEqual(os.readlink(service / "current"), "releases/" + NEW)
                self.assertEqual(health()[0], NEW)
                self.assertEqual(request_control(service, pid, f"SWITCH {NEW} {OLD}").split()[-1], OLD)
                self.assertEqual(health()[0], OLD)
            finally:
                stop_probes.set()
                (state / "release-streams").touch()
                probes.result(timeout=3)
        self.assertEqual({identity for identity, _ in observations}, {OLD, NEW})
        longest = max(latency for _, latency in observations)
        self.assertLess(longest, 1.0, "health probes exceeded the cutover latency budget")
        before_stall = request_control(service, pid, "STATUS").split()
        (state / "stall-retirement").touch()
        with ThreadPoolExecutor(max_workers=1) as pool:
            stalled = pool.submit(request_control, service, pid, f"SWITCH {OLD} {NEW}")
            for _ in range(200):
                if (state / "retirement-stalled").exists():
                    break
                time.sleep(0.01)
            self.assertTrue((state / "retirement-stalled").exists())
            # Connect during the acknowledged retirement. The supervisor's
            # socket queues the connection for the restored incumbent.
            recovered_identity, recovery_latency = health(timeout=7)
            self.assertEqual(recovered_identity, OLD)
            self.assertLess(recovery_latency, 6)
            self.assertTrue(stalled.result(timeout=7).startswith("ERROR"))
        after_stall = request_control(service, pid, "STATUS").split()
        self.assertEqual(after_stall[:2], before_stall[:2])
        self.assertNotEqual(after_stall[2], before_stall[2])
        self.assertEqual(os.readlink(service / "current"), "releases/" + OLD)
        (state / ".env").write_text("FIXTURE_DEPLOY_GENERATION=second\n")
        self.assertTrue(request_control(service, pid, "CHECK_ENV").startswith("ENV "))
        self.assertTrue(request_control(service, pid, f"SWITCH {OLD} {NEW}").startswith("ENV "))
        self.assertEqual(request_control(service, pid, "STATUS").split(), after_stall)
        self.assertEqual(health()[0], OLD)
        with sqlite3.connect(state / ".data/fixture.sqlite") as db:
            streams = db.execute("SELECT id, identity FROM streams ORDER BY id").fetchall()
            self.assertEqual(streams, [(str(i), OLD) for i in range(8)])
            self.assertEqual(db.execute("SELECT identity FROM activations ORDER BY rowid").fetchall(), [(OLD,), (NEW,), (NEW,), (OLD,), (OLD,)])
        print(f"8 stream terminals, 1 writer, {len(observations)} continuous health probes, max TTFB {longest:.3f}s")


if __name__ == "__main__":
    unittest.main()
