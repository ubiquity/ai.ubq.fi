#!/usr/bin/env python3
"""Drive the Antigravity CLI sign-in over a real pty.

Why a pty: the CLI is a Bubble Tea TUI and dies with "device not configured"
when /dev/tty is absent. A pty gives it a terminal without needing one from the
caller, which lets the wrapper drive the first-run wizard, capture the Google
URL and forward an authorization code.

argv: <agy> <token-file> <raw-log-file> [timeout-seconds]

Prints the auth URL on stdout as soon as it appears. A code is taken from
<token-file>.code (written by the shell) once that file is newer than this run,
so the operator can paste it from any shell instead of the pty. Exits 0 once the
token file changes or a new keychain session appears, 2 on timeout, 3 if the
CLI exits first.
"""
import os, re, select, subprocess, sys, time

START = b"https://accounts.google.com/o/oauth2/auth?"
ALLOWED = set(b"abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789"
              b"-._~:/?#[]@!$&'*+,;=%")
ANSI = re.compile(rb"\x1b\[[0-9;?]*[a-zA-Z]|\x1b\][^\x07]*\x07")
# The terms page is the one screen whose focused control is not the confirm
# button: focus starts on the consent checkbox.
TERMS = re.compile(rb"Terms of Service")
STATE = re.compile(rb"state=[A-Za-z0-9_-]{16,64}")

def extract(flat: bytes):
    """Recover the auth URL from the wrapping TUI.

    The CLI hard-wraps long lines, so whitespace inside the URL is layout, not
    content: drop it and stop at the first byte that cannot appear in a URL.
    State is the final parameter, so trim there.
    """
    at = flat.find(START)
    if at < 0:
        return None
    out = bytearray()
    for byte in flat[at:]:
        if byte in (0x20, 0x09, 0x0a, 0x0d):
            continue
        if byte not in ALLOWED:
            break
        out.append(byte)
    match = STATE.search(bytes(out))
    return bytes(out)[:match.end()] if match else None

def keychain_entry():
    """Read item attributes, not the password; unavailable keychains are optional."""
    env = os.environ.copy()
    if env.get("REAL_HOME"):
        env["HOME"] = env["REAL_HOME"]
    try:
        result = subprocess.run(
            ["security", "find-generic-password", "-s", "gemini", "-a", "antigravity"],
            stdout=subprocess.PIPE, stderr=subprocess.DEVNULL, env=env, timeout=1.0)
    except (OSError, subprocess.TimeoutExpired):
        return None
    return result.stdout if result.returncode == 0 else None


def main() -> int:
    agy, token_file, raw_log = sys.argv[1], sys.argv[2], sys.argv[3]
    wait = float(sys.argv[4]) if len(sys.argv) > 4 else 300.0
    if os.path.exists(raw_log):
        os.truncate(raw_log, 0)
    # A sibling file lets another shell hand over the code even when this
    # process owns the pty only.
    code_file = token_file + ".code"
    code_sent = False
    # Ignore a code staged before this run started; it is bound to an older
    # challenge. The shell clears the file when it launches a sign-in.
    try:
        code_mtime = os.stat(code_file).st_mtime
    except OSError:
        code_mtime = 0
    before = os.stat(token_file).st_mtime if os.path.exists(token_file) else 0
    before_keychain = keychain_entry()

    pid, fd = os.forkpty()
    if pid == 0:
        os.execv(agy, [agy, "--log-file", "/dev/null"])

    log = open(raw_log, "wb", buffering=0)
    # Prefer the caller's terminal; fall back to stdin when this process has no
    # controlling tty (the exec harness gives one only sometimes).
    tty_in = None
    try:
        tty_in = os.open("/dev/tty", os.O_RDONLY | os.O_NONBLOCK)
    except OSError:
        if not sys.stdin.isatty():
            try:
                tty_in = os.dup(0)
                os.set_blocking(tty_in, False)
            except OSError:
                tty_in = None

    buffer = bytearray()
    next_key = 0.0
    next_keychain = 0.0
    announced = False
    deadline = time.time() + wait
    status = 1

    while time.time() < deadline:
        watch = [fd] + ([tty_in] if tty_in is not None else [])
        ready, _, _ = select.select(watch, [], [], 0.5)
        if fd in ready:
            try:
                chunk = os.read(fd, 65536)
            except OSError:
                chunk = b""
            if not chunk:
                break
            log.write(chunk)
            buffer.extend(chunk)
            # Only the tail matters: the stream accumulates every redraw.
            tail = bytes(buffer[-4096:])
            flat = ANSI.sub(b" ", tail).replace(b"\r", b" ").replace(b"\n", b" ")
            flat = re.sub(rb" {2,}", b" ", flat)
            # Before the URL exists we are in the first-run wizard: welcome,
            # theme, a terms page (focus starts on the checkbox, so Tab Tab
            # reaches [Done]) and a folder-trust prompt. The pages animate, so
            # quiet periods are unreliable: confirm the focused control on a
            # fixed beat until the auth URL appears.
            if not announced and time.time() >= next_key:
                if TERMS.search(flat):
                    for key in (b"\t", b"\t"):
                        os.write(fd, key); time.sleep(0.2)
                os.write(fd, b"\r")
                next_key = time.time() + 2.0
            if not announced:
                match = extract(flat)
                if match:
                    print(match.decode(), flush=True)
                    announced = True
        if announced and not code_sent and os.path.exists(code_file):
            try:
                code = open(code_file).read().strip()
            except OSError:
                code = ""
            if code and os.stat(code_file).st_mtime >= code_mtime:
                os.write(fd, (code + "\r").encode())
                code_sent = True
        if tty_in is not None and tty_in in ready:
            try:
                keys = os.read(tty_in, 4096)
            except OSError:
                keys = b""
            if keys:
                os.write(fd, keys)
        if os.path.exists(token_file) and os.stat(token_file).st_mtime != before:
            time.sleep(1.0)
            if os.stat(token_file).st_size > 0:
                status = 0
                break
        # Redraws can arrive continuously, so rate-limit the external probe.
        if time.monotonic() >= next_keychain:
            current_keychain = keychain_entry()
            if current_keychain and current_keychain != before_keychain:
                status = 0
                break
            next_keychain = time.monotonic() + 1.0
    else:
        status = 2

    # A successful CLI may close the pty before the next scheduled probe.
    if status != 0:
        current_keychain = keychain_entry()
        if current_keychain and current_keychain != before_keychain:
            status = 0

    log.close()
    try:
        os.kill(pid, 15)
    except OSError:
        pass
    _, wait_status = os.waitpid(pid, 0)
    if status == 1 and not announced:
        status = 3
    return status

if __name__ == "__main__":
    sys.exit(main())
