#!/usr/bin/env python3
"""Offline contract and CLI tests for the incident fingerprint inspector."""

from contextlib import redirect_stderr, redirect_stdout
import hashlib
import importlib.util
import io
import json
from pathlib import Path
import unittest

TOOLS = Path(__file__).resolve().parent
SPEC = importlib.util.spec_from_file_location(
    "sentinel_fingerprint", TOOLS / "sentinel-fingerprint.py",
)
fingerprint = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(fingerprint)
INCIDENT = "0bec554848db42e5a37bbfa351b296fa57869ff56bf134ac8b9c5eb5b8172ea8"


class FingerprintTests(unittest.TestCase):
    def test_incident_1466(self):
        self.assertEqual(fingerprint.find_classification(INCIDENT), {
            "endpoint": "/v1/chat/completions",
            "method": "POST",
            "status": 429,
            "stream": False,
            "completed": False,
            "framing_valid": True,
            "terminal": "http_error",
        })

    def test_recorded_native_classifications(self):
        # Reuse the native suite's immutable Bun-recorded classification/hash pairs.
        source = (TOOLS.parent / "tests/sentinel_incident_outbox_vectors.inc").read_text()
        recorded = json.loads(source.split('R"vectors(', 1)[1].split(')vectors"', 1)[0])
        for row in recorded["classifications"]:
            with self.subTest(fingerprint=row["fingerprint"]):
                recovered = fingerprint.find_classification(row["fingerprint"])
                self.assertEqual(
                    json.dumps(recovered, separators=(",", ":")), row["classification"],
                )

    def test_framing_precedence(self):
        impossible = {
            "endpoint": "/v1/chat/completions", "method": "POST", "status": 429,
            "stream": True, "completed": False, "framing_valid": False, "terminal": "http_error",
        }
        digest = hashlib.sha256(json.dumps(impossible, separators=(",", ":")).encode()).hexdigest()
        self.assertIsNone(fingerprint.find_classification(digest))

    def test_rejects_invalid_fingerprints(self):
        for value in ("", "0" * 63, "0" * 65, "g" * 64, INCIDENT.upper(), INCIDENT + "\n"):
            with self.subTest(value=value), self.assertRaises(ValueError):
                fingerprint.find_classification(value)

    def test_cli_success(self):
        output = io.StringIO()
        with redirect_stdout(output):
            self.assertEqual(fingerprint.main([INCIDENT]), 0)
        result = json.loads(output.getvalue())
        self.assertEqual(result["fingerprint"], INCIDENT)
        self.assertEqual(result["classification"], fingerprint.find_classification(INCIDENT))

    def test_cli_unknown_digest(self):
        output, error = io.StringIO(), io.StringIO()
        with redirect_stdout(output), redirect_stderr(error):
            self.assertEqual(fingerprint.main(["0" * 64]), 1)
        self.assertEqual(output.getvalue(), "")
        self.assertIn("No matching gateway v1 classification", error.getvalue())

    def test_cli_invalid_digest(self):
        output, error = io.StringIO(), io.StringIO()
        with (
            redirect_stdout(output), redirect_stderr(error),
            self.assertRaises(SystemExit) as exited,
        ):
            fingerprint.main(["invalid"])
        self.assertEqual(exited.exception.code, 2)
        self.assertEqual(output.getvalue(), "")
        self.assertIn("64 lowercase hexadecimal", error.getvalue())


if __name__ == "__main__":
    unittest.main()
