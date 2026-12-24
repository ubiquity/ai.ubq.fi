#!/usr/bin/env python3
"""Exercise the native Mac supervisor over real inherited loopback sockets."""

import asyncio
from concurrent.futures import ThreadPoolExecutor
import contextlib
import http.client
import os
from pathlib import Path
import signal
import socket
import sqlite3
import struct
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

FIXTURE = r'''
#include "mac-handoff.hpp"
#include <cstdio>
#include <cstdlib>
#include <fcntl.h>
#include <string_view>
#include <unistd.h>

int main(int argc, char** argv) {
  try {
    if (argc != 4) return 64;
    if (std::string_view(argv[1]) == "--mac-service-worker") {
      const char* script = std::getenv("HANDOFF_FIXTURE");
      if (!script) return 64;
      const int writer = uos::mac_handoff::lockWriter(argv[2]);
      if (fcntl(writer, F_SETFD, 0) < 0) return 70;
      execl("/usr/bin/python3", "python3", "-B", script, "worker", argv[2], argv[3], nullptr);
      return 70;
    }
    const char* port = std::getenv("HANDOFF_PORT");
    if (!port) return 64;
    return uos::mac_handoff::supervise(argv[2], argv[3], INADDR_LOOPBACK, static_cast<std::uint16_t>(std::stoi(port)));
  } catch (const std::exception& error) {
    std::fprintf(stderr, "%s\n", error.what());
    return 1;
  }
}
'''


async def fixture_worker(state, package):
    if package.name == BROKEN:
        return
    with sqlite3.connect(state / ".data/fixture.sqlite") as db:
        db.execute("INSERT INTO activations VALUES (?)", (package.name,))
        db.commit()
        await serve_fixture_worker(state, package, db)


async def serve_fixture_worker(state, package, db):
    channels = socket.socket(fileno=4)
    channels.setblocking(False)
    listener = socket.socket(fileno=3)
    listener.setblocking(False)
    loop = asyncio.get_running_loop()
    idle = asyncio.Event()
    idle.set()
    active = set()

    async def response(reader, writer):
        try:
            head = await reader.readuntil(b"\r\n\r\n")
            path = head.split(b" ")[1].decode("ascii")
            if path.startswith("/events/"):
                stream_id = path.rsplit("/", 1)[1]
                start = f"data: start {package.name}\n\n".encode()
                end = f"data: complete {stream_id}\n\n".encode()
                writer.write(b"HTTP/1.1 200 OK\r\nConnection: close\r\nContent-Type: text/event-stream\r\n"
                             + f"Content-Length: {len(start) + len(end)}\r\n\r\n".encode() + start)
                await writer.drain()
                while not (state / "release-streams").exists():
                    await asyncio.sleep(0.01)
                db.execute("INSERT INTO streams VALUES (?, ?)", (stream_id, package.name))
                db.commit()
                writer.write(end)
            else:
                body = package.name.encode()
                writer.write(b"HTTP/1.1 200 OK\r\nConnection: close\r\nContent-Length: 40\r\n\r\n" + body)
            await writer.drain()
        finally:
            writer.close()
            await writer.wait_closed()

    def completed(task):
        active.remove(task)
        if not active:
            idle.set()

    def accepted(reader, writer):
        idle.clear()
        task = asyncio.create_task(response(reader, writer))
        active.add(task)
        task.add_done_callback(completed)

    async def control():
        await loop.sock_sendall(channels, b"R")
        if await loop.sock_recv(channels, 1) != b"A":
            return
        server = await asyncio.start_server(accepted, sock=listener, backlog=511)
        try:
            while await loop.sock_recv(channels, 1) == b"Q":
                # The fake honors the same Q/B/D protocol. This short timeout
                # keeps the busy-control case quick and leaves production's
                # deadline to the native HTTP host.
                (state / "quiesce-requested").touch()
                try:
                    while active:
                        await asyncio.wait_for(idle.wait(), timeout=2)
                except asyncio.TimeoutError:
                    await loop.sock_sendall(channels, b"B")
                    continue
                server.close()
                await server.wait_closed()
                await loop.sock_sendall(channels, b"D")
                return
        finally:
            server.close()
            await server.wait_closed()

    await control()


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
            with sqlite3.connect(state / ".data/fixture.sqlite") as db:
                db.executescript("CREATE TABLE activations(identity TEXT); CREATE TABLE streams(id TEXT UNIQUE, identity TEXT);")
            fixture = root / "fixture.cpp"
            fixture.write_text(FIXTURE)
            binary = root / "fixture"
            subprocess.run(["/usr/bin/clang++", "-std=c++20", "-Wall", "-Wextra", "-Wshadow", "-Wconversion", "-Werror",
                            "-I", str(MACOS), str(fixture), str(MACOS / "mac-handoff.cpp"), "-o", str(binary)],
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
                   "HANDOFF_FIXTURE": str(Path(__file__).resolve()), "HANDOFF_PORT": str(port),
                   "PYTHONPATH": str(MACOS.parents[3])}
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
        def health():
            started = time.monotonic()
            with contextlib.closing(http.client.HTTPConnection("127.0.0.1", port, timeout=1.5)) as connection:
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
        with sqlite3.connect(state / ".data/fixture.sqlite") as db:
            streams = db.execute("SELECT id, identity FROM streams ORDER BY id").fetchall()
            self.assertEqual(streams, [(str(i), OLD) for i in range(8)])
            self.assertEqual(db.execute("SELECT identity FROM activations ORDER BY rowid").fetchall(), [(OLD,), (NEW,), (NEW,), (OLD,)])
        print(f"8 stream terminals, 1 writer, {len(observations)} continuous health probes, max TTFB {longest:.3f}s")


if __name__ == "__main__":
    if len(sys.argv) == 4 and sys.argv[1] == "worker":
        asyncio.run(fixture_worker(Path(sys.argv[2]), Path(sys.argv[3])))
    else:
        unittest.main()
