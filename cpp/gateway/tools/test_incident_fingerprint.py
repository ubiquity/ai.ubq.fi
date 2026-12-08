#!/usr/bin/env python3
"""Offline regression tests for the Sentinel v1 incident fingerprint diagnostic."""
import contextlib
import hashlib
import importlib.util
import io
import json
from pathlib import Path
import unittest

SPEC = importlib.util.spec_from_file_location(
    "incident_fingerprint", Path(__file__).with_name("incident-fingerprint.py")
)
DIAGNOSTIC = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(DIAGNOSTIC)

INCIDENT_1451 = "07c0b02fefc1faa3d4e0e714b8d49efb010cd4991b648c5c952050393e4f79c8"
CLASSIFICATION_1451 = {
    "endpoint": "/v1/chat/completions",
    "method": "POST",
    "status": 403,
    "stream": False,
    "completed": False,
    "framing_valid": True,
    "terminal": "error",
}


class IncidentFingerprintTests(unittest.TestCase):
    def test_incident_1451_matches_the_frozen_canonical_bytes(self):
        # Independent literal: key order, compact JSON and lowercase booleans are
        # part of the hash contract, not merely equivalent parsed JSON.
        canonical = (
            '{"endpoint":"/v1/chat/completions","method":"POST","status":403,'
            '"stream":false,"completed":false,"framing_valid":true,"terminal":"error"}'
        )
        self.assertEqual(hashlib.sha256(canonical.encode("ascii")).hexdigest(), INCIDENT_1451)
        self.assertEqual(DIAGNOSTIC.decode(INCIDENT_1451), CLASSIFICATION_1451)

    def test_enumeration_preserves_normalization_and_framing_precedence(self):
        count = 0
        for classification in DIAGNOSTIC.classifications():
            count += 1
            self.assertIn(classification["endpoint"], ("/v1/responses", "/v1/chat/completions", "other"))
            self.assertIn(classification["method"], ("POST", "other"))
            self.assertLessEqual(0, classification["status"])
            self.assertLessEqual(classification["status"], 599)
            invalid_sse = classification["stream"] and not classification["framing_valid"]
            self.assertEqual(classification["terminal"] == "stream_framing", invalid_sse)
        self.assertEqual(count, 158400)

    def test_other_endpoint_method_and_status_boundaries(self):
        for status in (0, 599):
            canonical = (
                '{"endpoint":"other","method":"other","status":' + str(status) + ','
                '"stream":true,"completed":false,"framing_valid":false,"terminal":"stream_framing"}'
            )
            fingerprint = hashlib.sha256(canonical.encode("ascii")).hexdigest()
            self.assertEqual(DIAGNOSTIC.decode(fingerprint), json.loads(canonical))

    def test_invalid_fingerprints_are_rejected(self):
        for fingerprint in ("", "0" * 63, "0" * 65, "g" * 64, INCIDENT_1451.upper(), INCIDENT_1451 + "\n"):
            with self.subTest(fingerprint=fingerprint), self.assertRaises(ValueError):
                DIAGNOSTIC.decode(fingerprint)

    def test_cli_outputs_only_safe_classification(self):
        output = io.StringIO()
        with contextlib.redirect_stdout(output):
            result = DIAGNOSTIC.main([INCIDENT_1451])
        self.assertEqual(result, 0)
        self.assertEqual(json.loads(output.getvalue()), CLASSIFICATION_1451)

    def test_cli_rejects_malformed_fingerprints_without_output(self):
        output, errors = io.StringIO(), io.StringIO()
        with contextlib.redirect_stdout(output), contextlib.redirect_stderr(errors):
            with self.assertRaises(SystemExit) as failure:
                DIAGNOSTIC.main(["not-a-fingerprint"])
        self.assertEqual(failure.exception.code, 2)
        self.assertEqual(output.getvalue(), "")
        self.assertIn("64 lowercase hexadecimal", errors.getvalue())

    def test_cli_does_not_guess_when_the_digest_is_not_in_the_v1_domain(self):
        output, errors = io.StringIO(), io.StringIO()
        with contextlib.redirect_stdout(output), contextlib.redirect_stderr(errors):
            result = DIAGNOSTIC.main(["0" * 64])
        self.assertEqual(result, 1)
        self.assertEqual(output.getvalue(), "")
        self.assertIn("No matching v1 incident classification", errors.getvalue())


if __name__ == "__main__":
    unittest.main()
