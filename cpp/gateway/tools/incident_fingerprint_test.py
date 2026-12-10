"""Offline regression tests for the Sentinel v1 incident fingerprint decoder."""

import contextlib
import hashlib
import importlib.util
import io
import json
from pathlib import Path
import re
import unittest


TOOLS = Path(__file__).resolve().parent
GATEWAY = TOOLS.parent
SPEC = importlib.util.spec_from_file_location(
    "incident_fingerprint", TOOLS / "incident-fingerprint.py"
)
assert SPEC is not None and SPEC.loader is not None
DECODER = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(DECODER)
FINGERPRINT = "feaa702a90e74f863885b3fbd42794e0c2749ec60e942171eab11e6d07aaecb1"
CLASSIFICATION = {
    "endpoint": "/v1/responses", "method": "POST", "status": 402,
    "stream": False, "completed": False, "framing_valid": True, "terminal": "error",
}


class IncidentFingerprintTest(unittest.TestCase):
    def test_incident_1459_with_and_without_constraints(self):
        self.assertEqual(DECODER.find_classifications(FINGERPRINT), [CLASSIFICATION])
        self.assertEqual(
            DECODER.find_classifications(FINGERPRINT, "/v1/responses", "POST", "error"),
            [CLASSIFICATION],
        )

    def test_domains_and_field_order_match_native_contract(self):
        source = (GATEWAY / "src/sentinel/incident_outbox.cpp").read_text()
        header = (GATEWAY / "include/uos/sentinel/incident_outbox.hpp").read_text()
        endpoints = re.search(r"INDEX_ENDPOINTS\{([^}]+)\}", source).group(1)
        terminals = re.search(r"SENTINEL_INCIDENT_TERMINAL_CATEGORIES\{([^}]+)\}", header).group(1)
        self.assertEqual(tuple(re.findall(r'"([^"]+)"', endpoints)) + ("other",), DECODER.ENDPOINTS)
        self.assertEqual(tuple(re.findall(r'"([^"]+)"', terminals)), DECODER.TERMINAL_CATEGORIES)
        function = source.split("std::string sentinelIncidentClassification(", 1)[1]
        function = function.split("return ", 1)[0]
        self.assertEqual(re.findall(r'classification\["([^"]+)"\]', function), list(CLASSIFICATION))

    def test_status_boundaries_and_framing_precedence(self):
        for status in (0, 599):
            value = dict(CLASSIFICATION, endpoint="other", method="other", status=status,
                         stream=True, framing_valid=False, terminal="stream_framing")
            canonical = json.dumps(value, separators=(",", ":")).encode()
            fingerprint = hashlib.sha256(canonical).hexdigest()
            self.assertEqual(
                DECODER.find_classifications(fingerprint, "other", "other", "stream_framing"),
                [value],
            )
        invalid = dict(CLASSIFICATION, stream=True, framing_valid=False)
        canonical = json.dumps(invalid, separators=(",", ":")).encode()
        fingerprint = hashlib.sha256(canonical).hexdigest()
        self.assertEqual(DECODER.find_classifications(fingerprint, terminal="error"), [])

    def test_cli_outputs_only_bounded_classification(self):
        output = io.StringIO()
        with contextlib.redirect_stdout(output):
            result = DECODER.main(
                [FINGERPRINT, "--endpoint", "/v1/responses", "--terminal", "error"]
            )
        self.assertEqual(result, 0)
        self.assertEqual(
            json.loads(output.getvalue()),
            {"fingerprint": FINGERPRINT, "matches": [CLASSIFICATION]},
        )

    def test_cli_unfiltered_preserves_shared_output(self):
        for flags in ([], ["--compact"]):
            with self.subTest(flags=flags):
                output = io.StringIO()
                with contextlib.redirect_stdout(output):
                    result = DECODER.main([FINGERPRINT, *flags])
                self.assertEqual(result, 0)
                self.assertEqual(json.loads(output.getvalue()), CLASSIFICATION)
                if flags:
                    canonical = json.dumps(CLASSIFICATION, separators=(",", ":"))
                    self.assertEqual(output.getvalue(), canonical + "\n")

    def test_cli_matches_mode_can_search_the_full_domain(self):
        output = io.StringIO()
        with contextlib.redirect_stdout(output):
            result = DECODER.main([FINGERPRINT, "--matches"])
        self.assertEqual(result, 0)
        self.assertEqual(
            json.loads(output.getvalue()),
            {"fingerprint": FINGERPRINT, "matches": [CLASSIFICATION]},
        )

    def test_cli_compact_mode_keeps_constrained_matches(self):
        output = io.StringIO()
        with contextlib.redirect_stdout(output):
            result = DECODER.main([FINGERPRINT, "--method", "POST", "--compact"])
        self.assertEqual(result, 0)
        expected = {"fingerprint": FINGERPRINT, "matches": [CLASSIFICATION]}
        self.assertEqual(output.getvalue(), json.dumps(expected, separators=(",", ":")) + "\n")

    def test_no_match_fails_explicitly(self):
        output, errors = io.StringIO(), io.StringIO()
        with contextlib.redirect_stdout(output), contextlib.redirect_stderr(errors):
            result = DECODER.main([FINGERPRINT, "--terminal", "http_error"])
        self.assertEqual(result, 1)
        self.assertEqual(json.loads(output.getvalue())["matches"], [])
        self.assertIn("No v1 classification matches", errors.getvalue())

    def test_invalid_fingerprints_and_unbounded_constraints_are_rejected(self):
        invalid = (
            ["bad"],
            [FINGERPRINT.upper()],
            [FINGERPRINT, "--endpoint", "https://ai.ubq.fi"],
        )
        for arguments in invalid:
            with self.subTest(arguments=arguments), contextlib.redirect_stderr(io.StringIO()):
                with self.assertRaises(SystemExit) as raised:
                    DECODER.main(arguments)
                self.assertEqual(raised.exception.code, 2)


if __name__ == "__main__":
    unittest.main()
