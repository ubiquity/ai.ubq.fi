#!/usr/bin/env python3
"""Offline contract tests for the safe incident classification lookup."""
import contextlib
import hashlib
import importlib.util
import io
import json
from pathlib import Path
import re
import unittest
from unittest.mock import patch

SPEC = importlib.util.spec_from_file_location(
    "incident_classification", Path(__file__).with_name("incident-classification.py")
)
incident = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(incident)
GATEWAY = Path(__file__).resolve().parents[1]
FINGERPRINT = "2a0bdf60a2e88f7730c03d05ee1fdfc795e7c2e04f677ef530ed4d094f0e1676"
CLASSIFICATION = (
    '{"endpoint":"/v1/responses","method":"POST","status":503,"stream":false,'
    '"completed":false,"framing_valid":true,"terminal":"http_error"}'
)


class IncidentClassificationTests(unittest.TestCase):
    def test_issue_1464(self):
        self.assertEqual(incident.decode_fingerprint(FINGERPRINT), CLASSIFICATION)
        self.assertEqual(hashlib.sha256(CLASSIFICATION.encode("ascii")).hexdigest(), FINGERPRINT)

    def test_recorded_gateway_differential_vectors(self):
        source = (GATEWAY / "tests/sentinel_incident_outbox_vectors.inc").read_text()
        match = re.search(r'R"vectors\((.*)\)vectors"', source, re.S)
        self.assertIsNotNone(match)
        vectors = json.loads(match.group(1))["classifications"]
        self.assertTrue(vectors)
        for vector in vectors:
            with self.subTest(fingerprint=vector["fingerprint"]):
                self.assertEqual(
                    incident.decode_fingerprint(vector["fingerprint"]), vector["classification"]
                )

    def test_framing_precedence_and_bounded_domain(self):
        count = 0
        for text in incident.classifications():
            value = json.loads(text)
            self.assertEqual(
                value["terminal"] == "stream_framing",
                value["stream"] and not value["framing_valid"],
            )
            count += 1
        self.assertEqual(count, 3 * 2 * 600 * (6 * 7 + 2))

    def test_terminal_allowlist_tracks_native_contract(self):
        header = (GATEWAY / "include/uos/sentinel/incident_outbox.hpp").read_text()
        match = re.search(r"SENTINEL_INCIDENT_TERMINAL_CATEGORIES\{([^}]+)\}", header)
        self.assertIsNotNone(match)
        self.assertEqual(tuple(re.findall(r'"([a-z_]+)"', match.group(1))), incident.TERMINALS)

    def test_cli_emits_only_the_verified_classification(self):
        output = io.StringIO()
        with contextlib.redirect_stdout(output):
            self.assertEqual(incident.main([FINGERPRINT]), 0)
        self.assertEqual(output.getvalue(), CLASSIFICATION + "\n")

    def test_invalid_fingerprints_are_rejected_before_enumeration(self):
        for value in ("", "a" * 63, "a" * 65, "G" * 64, "A" * 64, "0" * 64 + "\n"):
            with self.subTest(value=value), patch.object(incident, "classifications") as candidates:
                with self.assertRaises(ValueError):
                    incident.decode_fingerprint(value)
                candidates.assert_not_called()
        with contextlib.redirect_stderr(io.StringIO()), self.assertRaises(SystemExit) as stopped:
            incident.main(["invalid"])
        self.assertEqual(stopped.exception.code, 2)

    def test_unmatched_fingerprint_is_not_reported_as_recovered(self):
        output, errors = io.StringIO(), io.StringIO()
        with contextlib.redirect_stdout(output), contextlib.redirect_stderr(errors):
            with self.assertRaises(SystemExit) as stopped:
                incident.main(["0" * 64])
        self.assertEqual(stopped.exception.code, 1)
        self.assertEqual(output.getvalue(), "")
        self.assertIn("does not establish incident recovery", errors.getvalue())


if __name__ == "__main__":
    unittest.main()
