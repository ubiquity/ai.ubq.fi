"""Read a bounded, credential-free sample of one local systemd gateway."""
import http.client
import json
import os
from pathlib import Path
import re
import socket
import subprocess
import threading


PROC = Path("/proc")
CGROUP = Path("/sys/fs/cgroup")
HEALTH_LIMIT = 128 * 1024
SERVICE_FIELDS = "MainPID,ActiveState,SubState,NRestarts"


def _text(path, limit=4096):
    try:
        with path.open("rb") as stream:
            data = stream.read(limit + 1)
        if len(data) <= limit:
            return data.decode("ascii")
    except (OSError, UnicodeError):
        pass
    return ""


def _number(text):
    if isinstance(text, str) and re.fullmatch(r"[0-9]{1,20}", text):
        return int(text)
    if type(text) is int and 0 <= text <= 2**64 - 1:
        return text
    return None


def _label(text):
    if isinstance(text, str) and re.fullmatch(r"[A-Za-z0-9_.-]{1,128}", text):
        return text
    return None


def _dict(value):
    return value if isinstance(value, dict) else {}


def _service(unit):
    values = {}
    try:
        result = subprocess.run(
            ["systemctl", "show", "--property=" + SERVICE_FIELDS, "--", unit],
            capture_output=True, timeout=3, check=False,
            env={"PATH": "/usr/bin:/bin", "LC_ALL": "C"}, stdin=subprocess.DEVNULL,
        )
        if result.returncode == 0 and len(result.stdout) <= 4096:
            values = dict(line.split("=", 1) for line in result.stdout.decode("ascii").splitlines() if "=" in line)
    except (OSError, UnicodeError, subprocess.TimeoutExpired):
        pass
    return {"unit": unit, "active_state": _label(values.get("ActiveState")),
            "sub_state": _label(values.get("SubState")), "main_pid": _number(values.get("MainPID")) or None,
            "restarts": _number(values.get("NRestarts"))}


def _health(port):
    body, status = {}, None
    try:
        with socket.create_connection(("127.0.0.1", port), timeout=2) as sock:
            # Socket-level timeouts cover inactivity. This also bounds headers or
            # bodies arriving a byte at a time so a sick gateway cannot stall sampling.
            def interrupt():
                try:
                    sock.shutdown(socket.SHUT_RDWR)
                except OSError:
                    pass
            deadline = threading.Timer(3, interrupt)
            deadline.start()
            try:
                sock.sendall(b"GET /health HTTP/1.1\r\nHost: 127.0.0.1\r\nConnection: close\r\n\r\n")
                with http.client.HTTPResponse(sock) as response:
                    response.begin()
                    status = response.status
                    if status == 200:
                        data = response.read(HEALTH_LIMIT + 1)
                        if len(data) <= HEALTH_LIMIT:
                            body = _dict(json.loads(data))
            finally:
                deadline.cancel()
                deadline.join()
    except (OSError, http.client.HTTPException, ValueError, RecursionError):
        pass
    release = _dict(body.get("release"))
    memory = _dict(body.get("memory"))
    caches = _dict(memory.get("caches"))
    admission = _dict(body.get("admission"))
    counts = {k: admission[k] for k in ("active", "in_flight", "available", "queued", "limit", "capacity", "rejected")
              if type(admission.get(k)) is int and _number(admission[k]) is not None}
    return {"http_status": status, "status": _label(body.get("status")),
            "git_sha": _label(release.get("git_sha")), "deployment_id": _label(release.get("deployment_id")),
            "resident_bytes": _number(memory.get("resident_bytes")), "anonymous_bytes": _number(memory.get("anonymous_bytes")),
            "allocator_in_use_bytes": _number(memory.get("allocator_in_use_bytes")),
            "pending_promises": _number(_dict(caches.get("runtime_pending_promises")).get("entries")),
            "timers": _number(_dict(caches.get("runtime_timers")).get("entries")), "admission": counts or None}


def _start(pid):
    if not pid:
        return None
    # comm (the second field) can contain spaces and right parentheses.
    _, end, tail = _text(PROC / str(pid) / "stat", 8192).rpartition(")")
    fields = tail.split()
    return _number(fields[19]) if end and len(fields) > 19 else None


def _uptime_seconds(start_ticks):
    uptime = _text(PROC / "uptime", 256).split()
    if start_ticks is None or not uptime or not re.fullmatch(r"[0-9]{1,16}(?:\.[0-9]{1,9})?", uptime[0]):
        return None
    try:
        ticks_per_second = os.sysconf("SC_CLK_TCK")
    except (ValueError, OSError):
        return None
    if ticks_per_second <= 0:
        return None
    elapsed = float(uptime[0]) - start_ticks / ticks_per_second
    # /proc/uptime is truncated to hundredths of a second.
    return max(0, int(elapsed)) if elapsed >= -0.01 else None


def _bytes(path):
    values = {}
    for line in _text(path, 64 * 1024).splitlines():
        match = re.fullmatch(r"(\w+):\s+(\d{1,20}) kB", line)
        if match:
            values[match[1]] = int(match[2]) * 1024
    return values


def _fds(directory):
    try:
        with os.scandir(directory) as entries:
            count = 0
            for _ in entries:
                count += 1
                if count > 65536:
                    return None
            return count
    except OSError:
        return None


def _cgroup(pid):
    values = dict.fromkeys(("current_bytes", "peak_bytes", "oom", "oom_kill"))
    if not pid:
        return values
    for line in _text(PROC / str(pid) / "cgroup", 16384).splitlines():
        if line.startswith("0::/"):
            relative = Path(line[4:])
            if relative.is_absolute() or ".." in relative.parts:
                break
            group = CGROUP / relative
            values["current_bytes"] = _number(_text(group / "memory.current").strip())
            values["peak_bytes"] = _number(_text(group / "memory.peak").strip())
            for event in _text(group / "memory.events").splitlines():
                fields = event.split()
                if len(fields) == 2 and fields[0] in ("oom", "oom_kill"):
                    values[fields[0]] = _number(fields[1])
            break
    return values


def sample(port: int, unit: str) -> dict:
    """Sample the local listener and unit. Missing measurements are None."""
    if type(port) is not int or not 1 <= port <= 65535:
        raise ValueError("port must be between 1 and 65535")
    if not isinstance(unit, str) or not re.fullmatch(r"[A-Za-z0-9_@.:-]{1,240}\.service", unit):
        raise ValueError("a single systemd service unit is required")
    first = _service(unit)
    pid = first["main_pid"]
    start = _start(pid)
    boot = _text(PROC / "sys/kernel/random/boot_id", 128).strip() or None
    health = _health(port)
    host = _bytes(PROC / "meminfo")
    proc = PROC / str(pid)
    status = _bytes(proc / "status") if start is not None else {}
    process = {"pid": pid, "boot_id": boot, "start_ticks": start, "uptime_seconds": _uptime_seconds(start),
               "rss_bytes": status.get("VmRSS"),
               "anonymous_bytes": status.get("RssAnon"), "swap_bytes": status.get("VmSwap"),
               "fd_count": _fds(proc / "fd") if start is not None else None}
    group = _cgroup(pid if start is not None else None)
    last = _service(unit)
    stable = start is not None and last["main_pid"] == pid and _start(pid) == start
    if not stable:
        process = dict.fromkeys(process)
        process["boot_id"] = boot
        group = dict.fromkeys(group)
    return {"health": health, "service": last, "process": process, "cgroup": group,
            "host": {"mem_available_bytes": host.get("MemAvailable"), "swap_total_bytes": host.get("SwapTotal"),
                     "swap_free_bytes": host.get("SwapFree")}, "process_sample_stable": stable}
