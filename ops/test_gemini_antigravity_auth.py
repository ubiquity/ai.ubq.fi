#!/usr/bin/env python3
"""Unit tests for the Antigravity sign-in helpers.

Covers the two pieces that are easy to break and hard to notice: recovering the
auth URL from the wrapping TUI stream, and the shell script's credential and
token-file handling. A fake CLI and keychain exercise the real pty harness;
a real sign-in remains the end-to-end check. Non-blocking browser launches are
also covered.
"""

import base64
import importlib.util
import json
import os
from pathlib import Path
import re
import shutil
import signal
import stat
import subprocess
import sys
import tempfile
import time
import unittest
from unittest.mock import patch


HERE = Path(__file__).resolve().parent
PY_HELPER = HERE / "agy-login-pty.py"
SH = HERE / "gemini-antigravity-auth.sh"


def load_helper():
    spec = importlib.util.spec_from_file_location("agy_login_pty", PY_HELPER)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


class ExtractUrlTest(unittest.TestCase):
    """The CLI hard-wraps the URL across rows; whitespace is layout, not data."""

    def setUp(self):
        self.helper = load_helper()

    def flatten(self, raw: bytes) -> bytes:
        flat = self.helper.ANSI.sub(b" ", raw).replace(b"\r", b" ").replace(b"\n", b" ")
        return re.sub(rb" {2,}", b" ", flat)

    URL = (b"https://accounts.google.com/o/oauth2/auth?access_type=offline&"
           b"client_id=1071006060591-tmhssin2h21lcre235vtolojh4g403ep.apps.googleusercontent.com&"
           b"code_challenge=GllfsJ3iMSg50BuVaaFWOzDE-rrA9Vbx2P9AN5VS3w4&"
           b"code_challenge_method=S256&prompt=consent&"
           b"redirect_uri=https%3A%2F%2Fantigravity.google%2Foauth-callback&"
           b"response_type=code&scope=openid&state=Pg43pLn2Lx5FncD_cndBwQ")

    def test_unwrapped_url_round_trips(self):
        self.assertEqual(self.helper.extract(self.flatten(self.URL)), self.URL)

    def test_wrapped_rows_rejoin(self):
        wrapped = b"\r\n".join(self.URL[i:i + 70] for i in range(0, len(self.URL), 70))
        self.assertEqual(self.helper.extract(self.flatten(wrapped)), self.URL)

    def test_trailing_tui_furniture_is_trimmed(self):
        raw = self.URL + b"\r\n\r\n  (1-20 of 24 lines)\r\n  shift+up/down Navigate\r\n"
        self.assertEqual(self.helper.extract(self.flatten(raw)), self.URL)

    def test_ansi_colour_inside_url_is_ignored(self):
        raw = self.URL.replace(b"prompt=consent", b"\x1b[1mprompt\x1b[0m=consent")
        self.assertEqual(self.helper.extract(self.flatten(raw)), self.URL)

    def test_absent_url_returns_none(self):
        self.assertIsNone(self.helper.extract(b"Welcome to the Antigravity CLI"))


class PtyLoginTest(unittest.TestCase):
    """Exercise session detection over a real pty without real credentials."""

    def setUp(self):
        scratch = tempfile.TemporaryDirectory(prefix="agy-pty test ")
        self.addCleanup(scratch.cleanup)
        self.root = Path(scratch.name)
        self.home = self.root / "home"
        self.real_home = self.root / "real-home"
        self.bin = self.root / "bin"
        self.tmp = self.root / "tmp"
        for directory in (self.home, self.real_home, self.bin, self.tmp):
            directory.mkdir()
        self.token = self.home / "token"
        self.keychain = self.real_home / "keychain-entry"
        self.cli = self.bin / "agy"
        self.security = self.bin / "security"
        self.write_script(self.security, """
import os
from pathlib import Path
import sys
if sys.argv[1:] != ["find-generic-password", "-s", "gemini", "-a", "antigravity"]:
    sys.exit(1)
entry = Path(os.environ["HOME"]) / "keychain-entry"
if not entry.exists():
    sys.exit(44)
sys.stdout.write(entry.read_text())
""")
        self.env = {"PATH": str(self.bin), "HOME": str(self.home),
                    "REAL_HOME": str(self.real_home), "TMPDIR": str(self.tmp),
                    "PYTHONDONTWRITEBYTECODE": "1", "LC_ALL": "C"}

    def write_script(self, path, body):
        path.write_text(f"#!{sys.executable}\n" + body)
        path.chmod(0o755)

    def run_helper(self, action="pass", *, wait=5, exit_after=False):
        self.write_script(self.cli, f"""
import os
from pathlib import Path
import time
print("Sign-in started", flush=True)
time.sleep(0.2)
keychain = Path(os.environ["REAL_HOME"]) / "keychain-entry"
{action}
{"" if exit_after else "time.sleep(30)"}
""")
        started = time.monotonic()
        out = subprocess.run(
            [sys.executable, "-B", str(PY_HELPER), str(self.cli), str(self.token),
             str(self.root / "raw.log"), str(wait)],
            stdin=subprocess.DEVNULL, capture_output=True, text=True,
            env=self.env, timeout=10)
        return out, time.monotonic() - started

    def test_keychain_only_login_is_prompt_and_honours_real_home(self):
        out, elapsed = self.run_helper("keychain.write_text('new item attributes')")
        self.assertEqual(out.returncode, 0, out.stderr)
        self.assertLess(elapsed, 4)
        self.assertFalse(self.token.exists())
        self.assertFalse((self.home / "keychain-entry").exists())
        self.assertNotIn("new item attributes", (self.root / "raw.log").read_text())

    def test_changed_existing_keychain_entry_completes_login(self):
        self.keychain.write_text("old item attributes")
        out, _ = self.run_helper("keychain.write_text('updated item attributes')")
        self.assertEqual(out.returncode, 0, out.stderr)

    def test_unchanged_keychain_entry_does_not_complete_login(self):
        self.keychain.write_text("old item attributes")
        out, _ = self.run_helper(wait=0.3)
        self.assertEqual(out.returncode, 2, out.stderr)

    def test_keychain_login_is_detected_when_cli_exits(self):
        out, _ = self.run_helper("keychain.write_text('new item attributes')", exit_after=True)
        self.assertEqual(out.returncode, 0, out.stderr)

    def test_cli_exit_without_session_is_not_success(self):
        out, _ = self.run_helper(exit_after=True)
        self.assertEqual(out.returncode, 3, out.stderr)

    def test_token_file_still_completes_without_security(self):
        self.security.unlink()
        out, _ = self.run_helper(f"Path({str(self.token)!r}).write_text('test session')")
        self.assertEqual(out.returncode, 0, out.stderr)

    def test_no_session_without_security_times_out(self):
        self.security.unlink()
        out, _ = self.run_helper(wait=0.3)
        self.assertEqual(out.returncode, 2, out.stderr)

    def test_keychain_probe_errors_are_not_sessions(self):
        helper = load_helper()
        failures = (FileNotFoundError(), subprocess.TimeoutExpired("security", 1))
        for failure in failures:
            with self.subTest(failure=type(failure).__name__):
                with patch.object(helper.subprocess, "run", side_effect=failure) as run:
                    self.assertIsNone(helper.keychain_entry())
                    self.assertEqual(run.call_args.kwargs["timeout"], 1.0)
        with patch.object(helper.subprocess, "run", return_value=subprocess.CompletedProcess(
                [], 1, stdout=b"not an entry")):
            self.assertIsNone(helper.keychain_entry())


class ShellTest(unittest.TestCase):
    """Exercise real functions from the script in an isolated HOME."""

    def setUp(self):
        self.dir = Path(tempfile.mkdtemp(prefix="agy-auth test "))
        self.addCleanup(shutil.rmtree, self.dir)
        self.repo = self.dir / "repo"
        self.sh = self.repo / "ops" / SH.name
        self.sh.parent.mkdir(parents=True)
        shutil.copyfile(SH, self.sh)
        self.home = self.dir / "home"
        (self.home / ".config/deno-deploy/tokens").mkdir(parents=True, mode=0o700)
        self.token = self.home / ".gemini/antigravity-cli/antigravity-oauth-token"
        self.token.parent.mkdir(parents=True, mode=0o700)
        token = self.dir / "deno"
        token.write_text("DENO_DEPLOY_TOKEN=ddo_test\n")

    def run_bash(self, snippet: str, *, script_name=SH, **env) -> subprocess.CompletedProcess:
        script = (f'set -euo pipefail\nsource "{self.sh}" __source_only__\n{snippet}\n')
        merged = {**os.environ, "HOME": str(self.home), "PATH": os.environ["PATH"],
                  "REAL_HOME": str(self.home),
                  "ADMIN_TOKEN_FILE": str(self.dir / "deno")}
        merged.update(env)
        return subprocess.run(["bash", "-c", script, str(script_name)],
                              capture_output=True, text=True, env=merged, cwd=self.home, timeout=10)

    def write_token(self, expiry):
        self.token.write_text(json.dumps({"token": {"access_token": "a", "expiry": expiry}}))
        self.token.chmod(0o600)

    def test_client_secret_from_environment(self):
        out = self.run_bash("phase_client", OAUTH_CLIENT_SECRET="test-from-environment")
        self.assertEqual(out.returncode, 0, out.stderr)
        client = self.token.parent / "oauth-client.json"
        self.assertEqual(json.loads(client.read_text())["client_secret"], "test-from-environment")
        self.assertEqual(stat.S_IMODE(client.stat().st_mode), 0o600)
        self.assertNotIn("test-from-environment", out.stdout + out.stderr)

    def test_client_secret_from_repository_env(self):
        for value in ("test-from-file", "'test-from-file'", '"test-from-file"'):
            with self.subTest(value=value):
                (self.repo / ".env").write_text(f"export OAUTH_CLIENT_SECRET={value}\r\n")
                out = self.run_bash("phase_client", OAUTH_CLIENT_SECRET="")
                self.assertEqual(out.returncode, 0, out.stderr)
                client = self.token.parent / "oauth-client.json"
                self.assertEqual(json.loads(client.read_text())["client_secret"], "test-from-file")
                self.assertNotIn("test-from-file", out.stdout + out.stderr)

    def test_environment_client_secret_wins_over_repository_env(self):
        (self.repo / ".env").write_text("OAUTH_CLIENT_SECRET=test-from-file\n")
        out = self.run_bash("phase_client", OAUTH_CLIENT_SECRET="test-from-environment")
        self.assertEqual(out.returncode, 0, out.stderr)
        client = self.token.parent / "oauth-client.json"
        self.assertEqual(json.loads(client.read_text())["client_secret"], "test-from-environment")

    def test_repository_env_is_not_executed(self):
        marker = self.dir / "executed"
        (self.repo / ".env").write_text(
            f'touch "{marker}"\nOAUTH_CLIENT_SECRET=test-from-file\n')
        out = self.run_bash("phase_client", OAUTH_CLIENT_SECRET="")
        self.assertEqual(out.returncode, 0, out.stderr)
        self.assertFalse(marker.exists())

    def test_missing_client_secret_fails_before_writes_or_upload(self):
        for phase in ("phase_client", "phase_push"):
            with self.subTest(phase=phase):
                out = self.run_bash(phase, OAUTH_CLIENT_SECRET="")
                self.assertNotEqual(out.returncode, 0)
                self.assertIn("OAUTH_CLIENT_SECRET is required", out.stderr)
                self.assertIn("repository-root .env", out.stderr)
                self.assertFalse((self.token.parent / "oauth-client.json").exists())

    def test_all_requires_client_secret_before_sign_in(self):
        out = self.run_bash(f'bash "{self.sh}" all', OAUTH_CLIENT_SECRET="", AGY="/bin/false")
        self.assertNotEqual(out.returncode, 0)
        self.assertIn("OAUTH_CLIENT_SECRET is required", out.stderr)
        self.assertFalse((self.token.parent / "oauth-client.json").exists())

    def test_empty_repository_client_secret_fails(self):
        for value in ("", "''", '""'):
            with self.subTest(value=value):
                (self.repo / ".env").write_text(f"OAUTH_CLIENT_SECRET={value}\n")
                out = self.run_bash("phase_client", OAUTH_CLIENT_SECRET="")
                self.assertNotEqual(out.returncode, 0)
                self.assertIn("OAUTH_CLIENT_SECRET is required", out.stderr)
                self.assertFalse((self.token.parent / "oauth-client.json").exists())

    def test_admin_token_comes_from_file(self):
        out = self.run_bash("admin_token")
        self.assertEqual(out.stdout, "ddo_test")

    def test_admin_token_from_environment_wins(self):
        out = self.run_bash("admin_token", ADMIN_TOKEN="ddo_env")
        self.assertEqual(out.stdout, "ddo_env")

    def test_expiry_parses_rfc3339(self):
        self.write_token("2026-12-10T18:11:28.45435-05:00")
        out = self.run_bash("token_expiry_ms", TOKEN_FILE=str(self.token))
        self.assertEqual(out.stdout.strip(), "1796944288454")

    def test_expiry_accepts_numeric_seconds(self):
        self.write_token(1796951108)
        out = self.run_bash("token_expiry_ms", TOKEN_FILE=str(self.token))
        self.assertEqual(out.stdout.strip(), "1796951108000")

    def test_expiry_accepts_numeric_millis(self):
        self.write_token(1796951108000)
        out = self.run_bash("token_expiry_ms", TOKEN_FILE=str(self.token))
        self.assertEqual(out.stdout.strip(), "1796951108000")

    def test_missing_expiry_is_zero_not_a_crash(self):
        self.write_token(None)
        out = self.run_bash("token_expiry_ms", TOKEN_FILE=str(self.token))
        self.assertEqual(out.stdout.strip(), "0")

    def test_valid_secs_is_negative_when_expired(self):
        self.write_token("2020-01-01T00:00:00Z")
        out = self.run_bash("token_valid_secs", TOKEN_FILE=str(self.token))
        self.assertLess(int(out.stdout.strip()), 0)

    def run_login(self, helper_status, *, helper_body="", keychain_body="return 1"):
        # The shell resolves its helper relative to $0; use a fixture, not a live CLI.
        helper = self.dir / "agy-login-pty.py"
        helper.write_text("import os, sys\n"
                          "print('https://example.invalid/oauth', flush=True)\n"
                          f"{helper_body}\nraise SystemExit({helper_status})\n")
        snippet = ("find_agy() { printf '%s' /unused/agy; }\n"
                   f"import_from_keychain() {{ {keychain_body}; }}\n"
                   "phase_login")
        return self.run_bash(snippet, script_name=self.dir / "auth.sh", NO_OPEN="1")

    def test_login_rejects_expired_existing_token_when_helper_fails(self):
        for status in (2, 3):
            with self.subTest(helper_status=status):
                self.write_token("2020-01-01T00:00:00Z")
                out = self.run_login(status)
                self.assertNotEqual(out.returncode, 0, out.stderr)
                self.assertIn("sign-in did not complete", out.stderr)
                self.assertNotIn("session available", out.stderr)

    def test_login_rejects_nearly_expired_token_when_helper_fails(self):
        self.write_token(time.time() + 60)
        out = self.run_login(3)
        self.assertNotEqual(out.returncode, 0, out.stderr)
        self.assertIn("sign-in did not complete", out.stderr)
        self.assertNotIn("session available", out.stderr)

    def test_login_accepts_successful_helper(self):
        self.write_token("2020-01-01T00:00:00Z")
        out = self.run_login(0)
        self.assertEqual(out.returncode, 0, out.stderr)
        self.assertIn("session available", out.stderr)

    def test_login_accepts_token_newer_than_start_when_helper_fails(self):
        self.write_token("2020-01-01T00:00:00Z")
        out = self.run_login(3, helper_body="os.utime(sys.argv[2], None)")
        self.assertEqual(out.returncode, 0, out.stderr)
        self.assertIn("session available", out.stderr)

    def test_login_keychain_fallback_requires_positive_validity(self):
        for expiry, valid in (("2020-01-01T00:00:00Z", False), (None, False),
                              (time.time() + 60, True)):
            with self.subTest(expiry=expiry):
                self.write_token("2020-01-01T00:00:00Z")
                document = json.dumps({"token": {"access_token": "a", "expiry": expiry}})
                # Only the post-helper import succeeds, updating the file's mtime.
                keychain = ("calls=$((${calls:-0} + 1)); "
                            '[ "$calls" -gt 1 ] || return 1; '
                            f"printf '%s\\n' '{document}' > \"$TOKEN_FILE\"")
                out = self.run_login(2, keychain_body=keychain)
                if valid:
                    self.assertEqual(out.returncode, 0, out.stderr)
                    self.assertIn("session available", out.stderr)
                else:
                    self.assertNotEqual(out.returncode, 0, out.stderr)
                    self.assertIn("sign-in did not complete", out.stderr)
                    self.assertNotIn("session available", out.stderr)

    def test_code_argument_strips_a_callback_url(self):
        out = self.run_bash("phase_code 'https://antigravity.google/oauth-callback?state=x&code=4%2Fabc&scope=y'",
                            TOKEN_FILE=str(self.token))
        self.assertEqual(out.returncode, 0, out.stderr)
        self.assertEqual((self.token.parent / "antigravity-oauth-token.code").read_text().strip(), "4/abc")

    def test_code_argument_accepts_a_bare_code(self):
        out = self.run_bash("phase_code '4/0Abc'", TOKEN_FILE=str(self.token))
        self.assertEqual(out.returncode, 0, out.stderr)
        self.assertEqual((self.token.parent / "antigravity-oauth-token.code").read_text().strip(), "4/0Abc")

    def test_code_argument_preserves_percent_escapes_in_a_bare_code(self):
        out = self.run_bash("phase_code '4%2F0Abc'", TOKEN_FILE=str(self.token))
        self.assertEqual(out.returncode, 0, out.stderr)
        self.assertEqual((self.token.parent / "antigravity-oauth-token.code").read_text().strip(), "4%2F0Abc")

    def test_code_argument_without_code_fails(self):
        out = self.run_bash("phase_code 'https://x/y'", TOKEN_FILE=str(self.token))
        self.assertNotEqual(out.returncode, 0)

    def test_login_instructions_print_while_browser_is_running(self):
        apps = self.dir / "Applications"
        browser = apps / "Chromium.app/Contents/MacOS/Chromium"
        browser.parent.mkdir(parents=True)
        browser.write_text("#!/bin/sh\n"
                           "printf '%s\\n' \"$@\" > \"$BROWSER_ARGS_FILE\"\n"
                           "printf '%s\\n' \"$$\" > \"$BROWSER_PID_FILE\"\n"
                           "exec sleep 30\n")
        browser.chmod(0o755)
        pid_file = self.dir / "browser.pid"
        args_file = self.dir / "browser.args"
        profile = self.dir / "browser profile"
        # Remap macOS app locations to the fixture, keeping the real launch logic.
        snippet = r'''
eval "$(declare -f maybe_open | sed "s|/Applications/|$TEST_APPLICATIONS/|g")"
import_from_keychain() { return 1; }
find_agy() { printf 'unused\n'; }
token_valid_secs() { echo 3600; }
python3() {
  printf 'https://example.invalid/auth\n'
  : > "$TOKEN_FILE"
}
phase_login
for i in {1..100}; do
  [ -s "$BROWSER_PID_FILE" ] && break
  sleep 0.01
done
kill -0 "$(cat "$BROWSER_PID_FILE")"
'''
        try:
            out = self.run_bash(snippet, NO_OPEN="", TEST_APPLICATIONS=str(apps),
                                BROWSER_PID_FILE=str(pid_file), BROWSER_ARGS_FILE=str(args_file),
                                BROWSER_PROFILE=str(profile))
            self.assertEqual(out.returncode, 0, out.stderr)
            self.assertIn("copy the full address bar URL", out.stderr)
            self.assertIn("paste it into this terminal", out.stderr)
            self.assertEqual(args_file.read_text().splitlines(),
                             [f"--user-data-dir={profile}", "https://example.invalid/auth"])
        finally:
            if pid_file.exists():
                os.kill(int(pid_file.read_text()), signal.SIGTERM)


class KeychainTest(unittest.TestCase):
    """The keychain document is base64 JSON with a go-keyring prefix."""

    def test_import_decodes_and_restricts_mode(self):
        with tempfile.TemporaryDirectory() as scratch:
            path = Path(scratch)
            home = path / "home"
            cli = home / ".gemini/antigravity-cli"
            cli.mkdir(parents=True)
            blob = base64.b64encode(json.dumps({"token": {"access_token": "a"}}).encode()).decode()
            fake = path / "bin"
            fake.mkdir()
            (fake / "security").write_text(f"#!/bin/sh\necho 'go-keyring-base64:{blob}'\n")
            (fake / "security").chmod(0o755)
            env = {**os.environ, "HOME": str(home), "REAL_HOME": str(home),
                   "PATH": f"{fake}:{os.environ['PATH']}"}
            script = f'set -euo pipefail\nsource "{SH}" __source_only__\nimport_from_keychain'
            out = subprocess.run(["bash", "-c", script], capture_output=True, text=True, env=env)
            self.assertEqual(out.returncode, 0, out.stderr)
            token = cli / "antigravity-oauth-token"
            self.assertEqual(json.loads(token.read_text())["token"]["access_token"], "a")
            self.assertEqual(stat.S_IMODE(token.stat().st_mode), 0o600)


if __name__ == "__main__":
    unittest.main()
