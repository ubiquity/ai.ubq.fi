#!/usr/bin/env python3
"""Start and hand over an extracted macOS gateway on a spare loopback port."""

import argparse
from concurrent.futures import ThreadPoolExecutor
from contextlib import closing
import errno
import http.client
import json
import os
from pathlib import Path
import re
import shutil
import signal
import socket
import sqlite3
import struct
import subprocess
import sys
import tarfile
import tempfile
import threading
import time

LIVE_PORT = 7999


def extract(archive, destination):
    destination.mkdir()
    with tarfile.open(archive, "r:gz") as package:
        entries = package.getmembers()
        for entry in entries:
            path = Path(entry.name)
            if path.is_absolute() or ".." in path.parts or not (entry.isdir() or entry.isfile()):
                raise ValueError(f"Unexpected package entry: {entry.name}")
            entry.mode = 0o755 if entry.isdir() or entry.mode & 0o111 else 0o644
            entry.uid, entry.gid = os.getuid(), os.getgid()
        package.extractall(destination, members=entries, numeric_owner=True)


def spare_port():
    with socket.socket() as reservation:
        reservation.bind(("127.0.0.1", 0))
        port = reservation.getsockname()[1]
        if port == LIVE_PORT:
            raise ValueError("OS allocated the live gateway port as a spare port")
        return port


def health(port, sha, timeout=2):
    connection = http.client.HTTPConnection("127.0.0.1", port, timeout=timeout)
    try:
        connection.request("GET", "/health", headers={"Connection": "close"})
        response = connection.getresponse()
        release = json.loads(response.read())["release"]
        identity = (release["git_sha"], release["deployment_id"],
                    response.getheader("x-uos-git-sha"), response.getheader("x-uos-deployment-id"))
        deployment = "mac-" + sha
        if response.status != 200 or identity != (sha, deployment, sha, deployment):
            raise ValueError(f"Spare-port health did not report the packaged release {sha}")
    finally:
        connection.close()


def handoff(control_path, supervisor, command, selected, timeout=2):
    with socket.socket(socket.AF_UNIX) as control:
        control.settimeout(timeout)
        control.connect(str(control_path))
        peer, = struct.unpack("i", control.getsockopt(0, 0x002, 4))  # Darwin LOCAL_PEERPID
        if peer != supervisor:
            raise ValueError("Smoke handoff socket belongs to a different supervisor")
        control.sendall((command + "\n").encode("ascii"))
        with control.makefile("rb") as reply:
            result = reply.readline(256).decode("ascii").strip()
    fields = result.split()
    if (len(fields) != 4 or fields[:2] != ["UOS_MAC_HANDOFF_V1", str(supervisor)]
            or not fields[2].isdigit() or int(fields[2]) <= 1 or int(fields[2]) == supervisor
            or fields[3] != selected):
        raise ValueError(f"Unexpected response to {command}: {result}")
    return int(fields[2])


def exercise(process, service, port, sha, candidate):
    control = service / ".handoff.sock"
    started = time.monotonic()
    while True:
        if process.poll() is not None:
            raise ValueError(f"Packaged supervisor exited during startup ({process.returncode})")
        try:
            health(port, sha, timeout=0.25)
            break
        except OSError as error:
            if error.errno not in (None, errno.ECONNREFUSED, errno.ECONNRESET):
                raise
            if time.monotonic() - started >= 20:
                raise TimeoutError(f"Packaged service did not answer health on loopback:{port} within 20 seconds") from error
            time.sleep(0.05)

    first = handoff(control, process.pid, "STATUS", sha)
    stop = threading.Event()
    probing = threading.Event()

    def probe_until_stopped():
        while not stop.is_set():
            health(port, sha)
            probing.set()
            stop.wait(0.025)

    with ThreadPoolExecutor(max_workers=1) as pool:
        probes = pool.submit(probe_until_stopped)
        try:
            if not probing.wait(3):
                probes.result(timeout=0)
                raise ValueError("Continuous health probes failed to start")
            time.sleep(1)
            if handoff(control, process.pid, "STATUS", sha) != first:
                raise ValueError("Packaged worker restarted before SWITCH")
            second = handoff(control, process.pid, f"SWITCH {sha} {candidate}", candidate, timeout=12)
            if second == first or os.readlink(service / "current") != "releases/" + candidate:
                raise ValueError("SWITCH did not replace the worker and select the candidate")
            health(port, sha)
            time.sleep(1)
            if handoff(control, process.pid, "STATUS", candidate) != second:
                raise ValueError("Packaged worker restarted after SWITCH")
        finally:
            stop.set()
            probes.result(timeout=3)
    return first, second


def smoke(source, root, expected_sha):
    data = root / ".data"
    data.mkdir(mode=0o700)
    service = data / "cpp-gateway"
    releases = service / "releases"
    releases.mkdir(parents=True)
    for name in ("home", "tmp"):
        (root / name).mkdir()
    (root / ".env").write_text("# Package smoke fixture\n")
    database = data / "kv-bun.sqlite3"
    database.touch(mode=0o600)
    with closing(sqlite3.connect(database)) as connection:
        connection.executescript("""
            CREATE TABLE uos_kv_metadata (key TEXT PRIMARY KEY, value TEXT NOT NULL) WITHOUT ROWID;
            INSERT INTO uos_kv_metadata VALUES ('codec', 'bun-jsc-v1');
        """)

    package = releases / "package"
    if source.is_dir():
        for entry in source.rglob("*"):
            if entry.is_symlink() or not (entry.is_dir() or entry.is_file()):
                raise ValueError(f"Unexpected release entry: {entry}")
        # Preserve Mach-O bytes and mode. Execution takes place in the private copy.
        shutil.copytree(source, package, symlinks=True)
    else:
        extract(source, package)
    sha = json.loads((package / "VERSION").read_text())["gitCommit"]
    if not re.fullmatch(r"[0-9a-f]{40}", sha) or (expected_sha and expected_sha != sha):
        raise ValueError("VERSION does not identify the expected gateway package")
    first = releases / sha
    candidate = ("1" if sha[0] == "0" else "0") + sha[1:]
    package.rename(first)
    shutil.copytree(first, releases / candidate)
    (service / "current").symlink_to("releases/" + sha)

    port = spare_port()
    endpoint = f'ip "localhost:{port}"'
    sandbox = ('(version 1)(allow default)(deny network*)'
               f'(allow network-bind (local {endpoint}))'
               f'(allow network-inbound (local {endpoint}))'
               '(allow network* (local unix-socket) (remote unix-socket))')
    env = {"PATH": "/usr/bin:/bin", "HOME": str(root / "home"), "TMPDIR": str(root / "tmp"),
           "LC_ALL": "C", "UOS_MAC_SERVICE_TEST_PORT": str(port)}
    binary = first / "bin/uos-gateway"
    # Check both packaged copies with their original embedded signatures.
    for release in (first, releases / candidate):
        subprocess.run(["/usr/bin/codesign", "--verify", "--strict", release / "bin/uos-gateway"],
                       env=env, check=True, timeout=5)

    # Darwin compares the file's mtime and ctime to the supervisor's start time.
    time.sleep(0.05)
    log_path = root / "service.log"
    with log_path.open("w") as log:
        process = subprocess.Popen(
            ["/usr/bin/sandbox-exec", "-p", sandbox, binary, "--mac-service", root, first],
            cwd=root, env=env, stdout=log, stderr=subprocess.STDOUT, start_new_session=True)
        try:
            old_worker, new_worker = exercise(process, service, port, sha, candidate)
            process.terminate()
            if process.wait(timeout=6) != 0 or (service / ".handoff.sock").exists():
                raise ValueError("Packaged supervisor did not shut down cleanly")
            try:
                os.killpg(process.pid, 0)
            except ProcessLookupError:
                pass
            else:
                raise ValueError("A packaged worker survived supervisor shutdown")
        except BaseException:
            if process.poll() is None:
                process.terminate()
                try:
                    process.wait(timeout=5)
                except subprocess.TimeoutExpired:
                    pass
            # Clean up only the process group created for this smoke.
            try:
                os.killpg(process.pid, signal.SIGKILL)
            except ProcessLookupError:
                pass
            process.wait(timeout=5)
            sys.stderr.write(log_path.read_text(errors="replace"))
            raise
    print(f"macOS package smoke passed for {sha} on loopback:{port}, "
          f"supervisor {process.pid}, worker {old_worker} -> {new_worker}")


def deadline(_signal, _frame):
    raise TimeoutError("macOS package smoke exceeded 60 seconds")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("package", type=Path, help="Packaged .tar.gz archive or installed release directory")
    parser.add_argument("--expect-sha")
    args = parser.parse_args()
    if sys.platform != "darwin":
        parser.error("Requires macOS")
    signal.signal(signal.SIGALRM, deadline)
    signal.alarm(60)
    try:
        # Darwin Unix socket paths are limited to 103 bytes, including runner scratch prefixes.
        with tempfile.TemporaryDirectory(prefix="uos-smoke-", dir="/tmp") as temporary:
            smoke(args.package.resolve(strict=True), Path(temporary).resolve(), args.expect_sha)
    finally:
        signal.alarm(0)


if __name__ == "__main__":
    try:
        main()
    except (OSError, ValueError, KeyError, TypeError, http.client.HTTPException,
            tarfile.TarError, sqlite3.Error, subprocess.SubprocessError) as error:
        sys.exit(f"macOS package smoke failed: {error}")
