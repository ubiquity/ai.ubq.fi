#!/usr/bin/env python3
"""Exercise the executable helper with fake GPG commands under OS test isolation."""

import os
from pathlib import Path
import subprocess
import tempfile
import unittest


HELPER = Path(__file__).resolve().with_name("gpg-dsh.sh")


class LegacyHomedirTest(unittest.TestCase):
    def setUp(self):
        scratch = tempfile.TemporaryDirectory(prefix="gpg-dsh test ")
        self.addCleanup(scratch.cleanup)
        self.root = Path(scratch.name)
        self.home = self.root / "home"
        self.real_home = self.home / ".gnupg"
        self.bin = self.root / "bin"
        self.tmp = self.root / "tmp"
        for path in (self.home, self.real_home, self.bin, self.tmp):
            path.mkdir(mode=0o700)
        self.keyring = self.real_home / "pubring.kbx"
        self.keyring.write_text("fixture public keyring\n")
        self.legacy_base = self.tmp / "dsh-gnupg"
        self.legacy_base.mkdir(mode=0o700)
        self.legacy_seed = self.legacy_base / str(os.getuid())
        self.seed = self.tmp / f"dsh-gnupg-{os.getuid()}" / "seed"
        self.conf_log = self.root / "gpgconf.log"
        self.gpg_log = self.root / "gpg.log"
        self.env = {
            "PATH": f"{self.bin}:/usr/bin:/bin",
            "HOME": str(self.home),
            "GNUPGHOME": str(self.real_home),
            "TMPDIR": str(self.tmp),
            "LC_ALL": "C",
            "TEST_GPGCONF_LOG": str(self.conf_log),
            "TEST_GPG_LOG": str(self.gpg_log),
        }
        # Force the sandbox branch without depending on the invoking user's permissions.
        self.stub("mktemp", '''case "$1" in
  "$GNUPGHOME"/.gpg-dsh-probe.*) exit 1 ;;
esac
exec /usr/bin/mktemp "$@"
''')
        self.stub("gpgconf", '''printf '%s\\n' "$@" >> "$TEST_GPGCONF_LOG"
exit "${TEST_GPGCONF_STATUS:-0}"
''')
        self.stub("gpg", '''printf '%s\\n' "$GNUPGHOME" "$@" > "$TEST_GPG_LOG"
''')

    def stub(self, name, body):
        path = self.bin / name
        path.write_text("#!/bin/sh\n" + body)
        path.chmod(0o700)

    def owned_copy(self, suffix):
        path = Path(str(self.legacy_seed) + suffix)
        path.mkdir(mode=0o700)
        (path / "marker").write_text("legacy fixture\n")
        return path

    def run_helper(self, expected_homedir=None, conf_status=0):
        self.conf_log.unlink(missing_ok=True)
        result = subprocess.run(
            [str(HELPER), "--detach-sign", "fixture"],
            cwd=self.root,
            env=dict(self.env, TEST_GPGCONF_STATUS=str(conf_status)),
            capture_output=True,
            text=True,
            timeout=10,
            check=False,
        )
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(result.stdout, "")
        self.assertEqual(
            self.gpg_log.read_text().splitlines(),
            [str(self.seed), "--detach-sign", "fixture"],
        )
        self.assertEqual((self.seed / "pubring.kbx").read_text(), self.keyring.read_text())
        calls = self.conf_log.read_text().splitlines() if self.conf_log.exists() else []
        expected = [] if expected_homedir is None else [
            "--homedir", str(expected_homedir), "--kill", "gpg-agent",
        ]
        self.assertEqual(calls, expected)
        self.assertFalse(Path(str(self.seed) + ".lock").exists())
        self.assertFalse(Path(str(self.seed) + ".lock.break").exists())

    def test_interrupted_gate_acquisition_removes_its_own_gate(self):
        gate = Path(str(self.seed) + ".lock.break")
        interrupted = self.root / "interrupted-acquisition"
        # An inherited DEBUG trap signals the first parent command after noclobber succeeds,
        # before the caller can record ownership. This reproduces the window without sleeps.
        script = """set -T
trap 'if [ "$BASH_SUBSHELL" -eq 0 ] && [ -f "$TEST_GATE" ] && [ ! -e "$TEST_INTERRUPTED" ]; then
  : >"$TEST_INTERRUPTED"
  kill -"$TEST_SIGNAL" "$$"
fi' DEBUG
helper=$1
shift
. "$helper"
"""
        for signal in ("HUP", "INT", "TERM"):
            with self.subTest(signal=signal):
                self.run_helper()
                self.keyring.write_text(f"changed public keyring {signal}\n")
                self.gpg_log.unlink()
                interrupted.unlink(missing_ok=True)
                result = subprocess.run(
                    ["/bin/bash", "--posix", "-c", script, "gate-acquisition-test",
                     str(HELPER), "--detach-sign", "fixture"],
                    cwd=self.root,
                    env=dict(self.env, TEST_GATE=str(gate), TEST_INTERRUPTED=str(interrupted),
                             TEST_SIGNAL=signal),
                    capture_output=True,
                    text=True,
                    timeout=10,
                    check=False,
                )
                self.assertTrue(interrupted.exists(), "signal was injected after gate creation")
                self.assertEqual(result.returncode, 2, result.stderr)
                self.assertEqual(result.stdout, "")
                self.assertIn("gpg-dsh: interrupted", result.stderr)
                self.assertFalse(self.gpg_log.exists(), "interrupted signing must not invoke gpg")
                self.assertFalse(gate.exists(), "cleanup must remove the acquired gate")
                self.run_helper(self.seed)

    def test_linked_seed_with_each_owned_sibling_does_not_stop_agent(self):
        self.legacy_seed.symlink_to(self.real_home, target_is_directory=True)
        for suffix in (".lock", ".lock.break", ".new.fixture", ".old.fixture"):
            with self.subTest(suffix=suffix):
                sibling = self.owned_copy(suffix)
                self.run_helper()
                self.assertFalse(sibling.exists())
                self.assertTrue(self.legacy_seed.is_symlink())
                self.assertEqual(self.legacy_seed.resolve(), self.real_home)
                self.assertEqual(self.keyring.read_text(), "fixture public keyring\n")

    def test_owned_seed_stops_agent_and_cleans_only_owned_directories(self):
        linked_copy = Path(str(self.legacy_seed) + ".new.link")
        linked_copy.symlink_to(self.real_home, target_is_directory=True)
        regular_copy = Path(str(self.legacy_seed) + ".old.file")
        regular_copy.write_text("leave this file alone\n")
        for status in (0, 1):
            with self.subTest(gpgconf_status=status):
                copies = [self.owned_copy(suffix) for suffix in (
                    "", ".lock", ".lock.break", ".new.fixture", ".old.fixture",
                )]
                self.run_helper(self.legacy_seed, conf_status=status)
                for path in copies:
                    self.assertFalse(path.exists())
                self.assertTrue(linked_copy.is_symlink())
                self.assertEqual(regular_copy.read_text(), "leave this file alone\n")
                self.assertEqual(self.keyring.read_text(), "fixture public keyring\n")

    def test_missing_seed_still_cleans_owned_sibling(self):
        sibling = self.owned_copy(".old.fixture")
        self.run_helper()
        self.assertFalse(sibling.exists())
        self.assertFalse(self.legacy_base.exists())

    def test_regular_file_seed_is_left_alone_while_sibling_is_cleaned(self):
        self.legacy_seed.write_text("not a homedir\n")
        sibling = self.owned_copy(".new.fixture")
        self.run_helper()
        self.assertFalse(sibling.exists())
        self.assertEqual(self.legacy_seed.read_text(), "not a homedir\n")

    def test_linked_seed_without_owned_siblings_is_left_alone(self):
        self.legacy_seed.symlink_to(self.real_home, target_is_directory=True)
        self.run_helper()
        self.assertTrue(self.legacy_seed.is_symlink())
        self.assertEqual(self.keyring.read_text(), "fixture public keyring\n")

    def test_linked_legacy_parent_is_left_alone(self):
        self.legacy_base.rmdir()
        self.legacy_base.symlink_to(self.real_home, target_is_directory=True)
        sibling = self.owned_copy(".old.fixture")
        self.run_helper()
        self.assertTrue(self.legacy_base.is_symlink())
        self.assertEqual((sibling / "marker").read_text(), "legacy fixture\n")


if __name__ == "__main__":
    unittest.main()
