#!/usr/bin/env python3
"""Owner-invoked native cutover and independent, credential-free health checks."""
import argparse
import fcntl
import http.client
import json
import math
import os
from pathlib import Path
import re
import stat
import subprocess
import sys
import tempfile
import time
import urllib.request


class Failure(RuntimeError):
    pass


CHECK_ERRORS = (OSError, ValueError, TypeError, AttributeError, Failure,
                http.client.HTTPException, subprocess.SubprocessError)


class NoRedirect(urllib.request.HTTPRedirectHandler):
    def redirect_request(self, req, fp, code, msg, headers, newurl):
        return None


# Do not send loopback probes or notifications through inherited proxy settings.
HTTP = urllib.request.build_opener(urllib.request.ProxyHandler({}), NoRedirect())
SYSTEM_ENV = {"PATH": "/usr/bin:/bin", "LC_ALL": "C"}


def regular(path, private=False, owner=None):
    info = path.lstat()
    if not stat.S_ISREG(info.st_mode) or info.st_nlink != 1:
        raise Failure(f"Not a regular, single-link file: {path}")
    if private and stat.S_IMODE(info.st_mode) != 0o600:
        raise Failure(f"File must have mode 0600: {path}")
    if owner is not None and info.st_uid != owner:
        raise Failure(f"Unexpected file owner: {path}")
    return info


def sync_directory(path):
    fd = os.open(path, os.O_RDONLY | os.O_DIRECTORY)
    try:
        os.fsync(fd)
    finally:
        os.close(fd)


def write_new(path, data, uid, gid, mode=0o600):
    fd = os.open(path, os.O_WRONLY | os.O_CREAT | os.O_EXCL | os.O_NOFOLLOW, 0o600)
    try:
        with os.fdopen(fd, "wb") as stream:
            if (os.fstat(stream.fileno()).st_uid, os.fstat(stream.fileno()).st_gid) != (uid, gid):
                os.fchown(stream.fileno(), uid, gid)
            os.fchmod(stream.fileno(), mode)
            stream.write(data)
            stream.flush()
            os.fsync(stream.fileno())
        regular(path, private=mode == 0o600, owner=uid)
        sync_directory(path.parent)
    except BaseException:
        path.unlink()
        raise


def replace_file(path, data, uid, gid, mode=0o600):
    fd, name = tempfile.mkstemp(prefix=".native-release-", dir=path.parent)
    temporary = Path(name)
    try:
        with os.fdopen(fd, "wb") as stream:
            if (os.fstat(stream.fileno()).st_uid, os.fstat(stream.fileno()).st_gid) != (uid, gid):
                os.fchown(stream.fileno(), uid, gid)
            os.fchmod(stream.fileno(), mode)
            stream.write(data)
            stream.flush()
            os.fsync(stream.fileno())
        regular(temporary, private=mode == 0o600, owner=uid)
        os.replace(temporary, path)
        sync_directory(path.parent)
    finally:
        temporary.unlink(missing_ok=True)


def systemctl(*arguments, timeout=30):
    return subprocess.run(["/usr/bin/systemctl", "--no-ask-password", *arguments],
                          env=SYSTEM_ENV, capture_output=True, timeout=timeout, check=False)


def require_systemctl(*arguments):
    if systemctl(*arguments).returncode:
        raise Failure("systemctl " + arguments[0] + " failed")


# Deliberate bound: a longer drain outlives the mobile client's pending-steer
# retry tolerance, so activation must never restart under a raised value
# (e.g. a transient runtime drop-in overriding the packaged unit).
STOP_TIMEOUT = "15s"


def require_stop_timeout(service):
    result = systemctl("show", "-p", "TimeoutStopUSec", "--value", service)
    output = getattr(result, "stdout", b"") or b""
    value = output.decode("utf-8", "replace").strip() if isinstance(output, bytes) else str(output).strip()
    if result.returncode or value != STOP_TIMEOUT:
        raise Failure(
            f"Effective TimeoutStopUSec must be {STOP_TIMEOUT} before restart, got {value or 'unknown'}")


def health(service, url, expected_sha=None, timeout=3):
    if systemctl("is-active", "--quiet", service, timeout=timeout).returncode:
        raise Failure("Service is not active")
    with HTTP.open(url, timeout=timeout) as response:
        if response.status != 200:
            raise Failure("Health did not return HTTP 200")
        data = response.read(65537)
        if len(data) > 65536:
            raise Failure("Health response exceeded limit")
        body = json.loads(data)
        release = body.get("release", {})
        sha = release.get("git_sha", "")
        if (body.get("status") != "available" or not re.fullmatch(r"[0-9a-f]{40}", sha)
                or release.get("deployment_id") != "vps-" + sha
                or response.headers.get("x-uos-git-sha") != sha
                or response.headers.get("x-uos-deployment-id") != "vps-" + sha
                or (expected_sha is not None and sha != expected_sha)):
            raise Failure("Health availability or release identity mismatch")
        return sha


def wait_ready(service, url, sha, timeout):
    deadline = time.monotonic() + timeout
    while True:
        remaining = deadline - time.monotonic()
        if remaining <= 0:
            raise Failure("Readiness deadline exceeded")
        try:
            return health(service, url, sha, timeout=min(3, remaining / 2))
        except CHECK_ERRORS:
            time.sleep(min(0.5, max(0, deadline - time.monotonic())))


def notify(url, message):
    try:
        request = urllib.request.Request(url, data=message.encode("utf-8"), method="POST",
                                         headers={"Title": "Native gateway health alert", "Priority": "high"})
        with HTTP.open(request, timeout=5) as response:
            if not 200 <= response.status < 300:
                raise Failure("ntfy rejected notification")
    except (OSError, ValueError, Failure, http.client.HTTPException):
        print("Failed to deliver ntfy alerts notification", file=sys.stderr)


def canonical(path):
    if not path.is_absolute() or path.resolve(strict=True) != path:
        raise Failure(f"Path must be absolute, canonical and present: {path}")
    return path


def manifest(path):
    regular(canonical(path), private=True)
    data = json.loads(path.read_bytes())
    fields = {"schema", "packageRoot", "stateRoot", "packageManifestSha256", "hostname", "port"}
    if (not isinstance(data, dict) or set(data) != fields or data["schema"] != "uos-gateway-launch-v1"
            or data["hostname"] != "127.0.0.1" or type(data["port"]) is not int
            or not 1 <= data["port"] <= 65535
            or not re.fullmatch(r"[0-9a-f]{64}", data["packageManifestSha256"])):
        raise Failure("Invalid production launch manifest")
    for name in ("packageRoot", "stateRoot"):
        if not canonical(Path(data[name])).is_dir():
            raise Failure("Manifest roots must be directories")
    return data


def quote(value):
    if any(ord(character) < 32 or ord(character) == 127 for character in value):
        raise Failure("Control characters in systemd argument")
    return '"' + value.replace("\\", "\\\\").replace('"', '\\"').replace("%", "%%").replace("$", "$$") + '"'


def cutover(options):
    current = manifest(options.current_launch)
    owner = regular(options.current_launch, private=True)
    candidate = manifest(options.candidate)
    if any(candidate[key] != current[key] for key in ("stateRoot", "hostname", "port")):
        raise Failure("Cutover must preserve the authoritative state and listening address")
    canonical(options.drop_in.parent)
    if options.drop_in.parent.name != options.service + ".d" or options.drop_in.suffix != ".conf":
        raise Failure("Drop-in must be a .conf file in the selected service's .d directory")
    previous = None
    if options.drop_in.is_symlink() or options.drop_in.exists():
        previous_info = regular(options.drop_in, owner=os.geteuid())
        previous = options.drop_in.read_bytes()
    url = f"http://127.0.0.1:{current['port']}/health"
    previous_sha = health(options.service, url)
    # Fail closed before any mutation or restart if a drop-in has raised
    # the effective stop timeout above the packaged 15-second bound.
    require_stop_timeout(options.service)
    launch = options.current_launch.parent / ("launch." + options.release + ".json")
    launcher = canonical(Path(candidate["packageRoot"]) / "ops/launch-native.sh")
    regular(launcher)
    selection = ("[Service]\nExecStart=\nExecStart=" + quote(str(launcher)) + " " + quote(str(launch)) +
                 "\n# Pin the mobile-retry stop bound; see require_stop_timeout.\nTimeoutStopSec=15\n").encode()
    write_new(launch, (json.dumps(candidate, indent=2) + "\n").encode(), owner.st_uid, owner.st_gid)
    restarted = False
    try:
        replace_file(options.drop_in, selection, os.geteuid(), os.getegid())
        require_systemctl("daemon-reload")
        # Recheck after reload: another drop-in may still win over the pin.
        require_stop_timeout(options.service)
        # Recheck the installed inode immediately before any service restart.
        regular(launch, private=True, owner=owner.st_uid)
        restarted = True
        require_systemctl("restart", options.service)
        wait_ready(options.service, url, options.git_sha, options.timeout)
    except (Exception, KeyboardInterrupt) as failure:
        if not restarted and isinstance(failure, Failure) and "TimeoutStopUSec" in str(failure):
            # Guard tripped before any restart: restore the previous
            # selection without restarting under the raised timeout.
            try:
                if previous is None:
                    options.drop_in.unlink(missing_ok=True)
                    sync_directory(options.drop_in.parent)
                else:
                    replace_file(options.drop_in, previous, previous_info.st_uid, previous_info.st_gid,
                                 stat.S_IMODE(previous_info.st_mode))
                require_systemctl("daemon-reload")
            except (Exception, KeyboardInterrupt) as restore:
                raise Failure("Stop-timeout guard tripped AND previous selection could not be restored; "
                              "operator action required") from restore
            raise Failure(str(failure) + "; no restart attempted") from failure
        try:
            if previous is None:
                options.drop_in.unlink(missing_ok=True)
                sync_directory(options.drop_in.parent)
            else:
                replace_file(options.drop_in, previous, previous_info.st_uid, previous_info.st_gid,
                             stat.S_IMODE(previous_info.st_mode))
            require_systemctl("daemon-reload")
            require_stop_timeout(options.service)
            regular(options.current_launch, private=True, owner=owner.st_uid)
            require_systemctl("reset-failed", options.service)
            require_systemctl("restart", options.service)
            wait_ready(options.service, url, previous_sha, options.timeout)
        except (Exception, KeyboardInterrupt) as rollback:
            raise Failure("Cutover failed AND rollback did not become healthy; operator action required") from rollback
        raise Failure("Cutover failed; previous service selection restored and healthy") from failure
    print(f"Cutover ready: {options.service} {options.git_sha}")


def locked_cutover(options):
    canonical(options.lock.parent)
    fd = os.open(options.lock, os.O_RDWR | os.O_CREAT | os.O_NOFOLLOW, 0o600)
    try:
        regular(options.lock, private=True, owner=None if os.geteuid() == 0 else os.geteuid())
        fcntl.flock(fd, fcntl.LOCK_EX | fcntl.LOCK_NB)
        cutover(options)
    finally:
        os.close(fd)


def positive_timeout(value):
    number = float(value)
    if not math.isfinite(number) or number <= 0:
        raise argparse.ArgumentTypeError("timeout must be finite and positive")
    return number


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    commands = parser.add_subparsers(dest="command", required=True)
    deploy = commands.add_parser("cutover", help="Requires separate owner authorization and systemd access")
    for name in ("current-launch", "candidate", "drop-in", "lock"):
        deploy.add_argument("--" + name, type=Path, required=True)
    deploy.add_argument("--release", required=True)
    deploy.add_argument("--git-sha", required=True)
    deploy.add_argument("--timeout", type=positive_timeout, default=45)
    monitor = commands.add_parser("check", help="Alert on an inactive or unhealthy gateway")
    monitor.add_argument("--url", default="http://127.0.0.1:7999/health")
    for command in (deploy, monitor):
        command.add_argument("--service", default="ai-ubq-fi.service")
        command.add_argument("--ntfy-url", required=True, help="Approved ntfy alerts topic URL")
    options = parser.parse_args()
    if not re.fullmatch(r"[A-Za-z0-9_][A-Za-z0-9_.@-]*\.service", options.service):
        parser.error("expected a systemd .service name")
    if options.command == "cutover" and (not re.fullmatch(r"[A-Za-z0-9][A-Za-z0-9._-]{0,159}", options.release)
                                        or not re.fullmatch(r"[0-9a-f]{40}", options.git_sha)):
        parser.error("expected a safe release name and full lowercase Git SHA")
    try:
        if options.command == "cutover":
            locked_cutover(options)
        else:
            health(options.service, options.url)
    except CHECK_ERRORS as error:
        # Neither response bodies nor subprocess output (possibly credentials) are logged or notified.
        message = str(error) if isinstance(error, Failure) else "Gateway operation failed"
        print(message, file=sys.stderr)
        notify(options.ntfy_url, options.service + ": " + message)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
