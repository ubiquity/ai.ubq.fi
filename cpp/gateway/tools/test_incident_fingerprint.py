#!/usr/bin/env python3
"""Offline regression tests for the Sentinel v1 incident fingerprint diagnostic."""
import contextlib
import hashlib
import importlib.util
import io
import json
from pathlib import Path
import re
import tempfile
import unittest
from unittest.mock import patch

SPEC = importlib.util.spec_from_file_location(
    "incident_fingerprint", Path(__file__).with_name("incident-fingerprint.py")
)
DIAGNOSTIC = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(DIAGNOSTIC)

GATEWAY = Path(__file__).resolve().parents[1]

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

INCIDENT_1456 = "4997bf62c2bf94ff4b5592dc053cea95303895f322df8fd880df2733f7bfc553"
CANONICAL_1456 = (
    '{"endpoint":"/v1/chat/completions","method":"POST","status":400,"stream":false,'
    '"completed":false,"framing_valid":true,"terminal":"response_failed"}'
)

INCIDENT_1459 = "feaa702a90e74f863885b3fbd42794e0c2749ec60e942171eab11e6d07aaecb1"
CLASSIFICATION_1459 = {
    "endpoint": "/v1/responses",
    "method": "POST",
    "status": 402,
    "stream": False,
    "completed": False,
    "framing_valid": True,
    "terminal": "error",
}

INCIDENT_1464 = "2a0bdf60a2e88f7730c03d05ee1fdfc795e7c2e04f677ef530ed4d094f0e1676"
CANONICAL_1464 = (
    '{"endpoint":"/v1/responses","method":"POST","status":503,"stream":false,'
    '"completed":false,"framing_valid":true,"terminal":"http_error"}'
)

INCIDENT_1466 = "0bec554848db42e5a37bbfa351b296fa57869ff56bf134ac8b9c5eb5b8172ea8"
CANONICAL_1466 = (
    '{"endpoint":"/v1/chat/completions","method":"POST","status":429,"stream":false,'
    '"completed":false,"framing_valid":true,"terminal":"http_error"}'
)


INCIDENT_1469 = "fe1de74a9d28eec85723a4e6efe63e8a039e215155af58235f02707fa2afd43c"
CANONICAL_1469 = (
    '{"endpoint":"/v1/responses","method":"POST","status":502,"stream":false,'
    '"completed":false,"framing_valid":true,"terminal":"http_error"}'
)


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

    def test_incident_1456_is_a_non_streaming_http_400(self):
        # A response.failed terminal can come from the HTTP-error path too;
        # it does not establish that an upstream SSE stream failed.
        self.assertEqual(hashlib.sha256(CANONICAL_1456.encode("ascii")).hexdigest(), INCIDENT_1456)
        self.assertEqual(DIAGNOSTIC.decode(INCIDENT_1456), json.loads(CANONICAL_1456))
        output = io.StringIO()
        with contextlib.redirect_stdout(output):
            result = DIAGNOSTIC.main(["--compact", INCIDENT_1456])
        self.assertEqual(result, 0)
        self.assertEqual(output.getvalue(), CANONICAL_1456 + "\n")

    def test_incident_1459_with_and_without_constraints(self):
        self.assertEqual(DIAGNOSTIC.find_classifications(INCIDENT_1459), [CLASSIFICATION_1459])
        self.assertEqual(
            DIAGNOSTIC.find_classifications(INCIDENT_1459, "/v1/responses", "POST", "error"),
            [CLASSIFICATION_1459],
        )

    def test_incident_1464_matches_the_frozen_canonical_bytes(self):
        self.assertEqual(hashlib.sha256(CANONICAL_1464.encode("ascii")).hexdigest(), INCIDENT_1464)
        self.assertEqual(DIAGNOSTIC.decode(INCIDENT_1464), json.loads(CANONICAL_1464))

    def test_incident_1466_uses_the_shared_decoder_and_compact_cli(self):
        self.assertEqual(hashlib.sha256(CANONICAL_1466.encode("ascii")).hexdigest(), INCIDENT_1466)
        self.assertEqual(DIAGNOSTIC.decode(INCIDENT_1466), json.loads(CANONICAL_1466))
        output = io.StringIO()
        with contextlib.redirect_stdout(output):
            result = DIAGNOSTIC.main(["--compact", INCIDENT_1466])
        self.assertEqual(result, 0)
        self.assertEqual(output.getvalue(), CANONICAL_1466 + "\n")

    def test_incident_1469_is_the_exact_buffered_502_group(self):
        self.assertEqual(hashlib.sha256(CANONICAL_1469.encode("ascii")).hexdigest(), INCIDENT_1469)
        self.assertEqual(DIAGNOSTIC.decode(INCIDENT_1469), json.loads(CANONICAL_1469))
        output = io.StringIO()
        with contextlib.redirect_stdout(output):
            result = DIAGNOSTIC.main(["--compact", INCIDENT_1469])
        self.assertEqual(result, 0)
        self.assertEqual(output.getvalue(), CANONICAL_1469 + "\n")

    def test_recorded_gateway_differential_vectors(self):
        source = (GATEWAY / "tests/sentinel_incident_outbox_vectors.inc").read_text()
        match = re.search(r'R"vectors\((.*)\)vectors"', source, re.S)
        self.assertIsNotNone(match)
        vectors = json.loads(match.group(1))["classifications"]
        self.assertTrue(vectors)
        for vector in vectors:
            with self.subTest(fingerprint=vector["fingerprint"]):
                classification = DIAGNOSTIC.decode(vector["fingerprint"])
                self.assertEqual(DIAGNOSTIC.classify_observation(vector["input"]), classification)
                self.assertEqual(DIAGNOSTIC.classification_fingerprint(classification), vector["fingerprint"])
                self.assertEqual(
                    json.dumps(classification, separators=(",", ":")), vector["classification"]
                )

    def test_domains_and_field_order_track_native_contract(self):
        header = (GATEWAY / "include/uos/sentinel/incident_outbox.hpp").read_text()
        match = re.search(r"SENTINEL_INCIDENT_TERMINAL_CATEGORIES\{([^}]+)\}", header)
        self.assertIsNotNone(match)
        self.assertEqual(
            tuple(re.findall(r'"([a-z_]+)"', match.group(1))),
            ("stream_framing",) + DIAGNOSTIC.TERMINALS,
        )

        self.assertEqual(
            DIAGNOSTIC.TERMINAL_CATEGORIES, ("stream_framing",) + DIAGNOSTIC.TERMINALS
        )
        source = (GATEWAY / "src/sentinel/incident_outbox.cpp").read_text()
        endpoints = re.search(r"INDEX_ENDPOINTS\{([^}]+)\}", source)
        self.assertIsNotNone(endpoints)
        self.assertEqual(
            tuple(re.findall(r'"([^"]+)"', endpoints.group(1))) + ("other",),
            DIAGNOSTIC.ENDPOINTS,
        )
        function = source.split("std::string sentinelIncidentClassification(", 1)[1]
        function = function.split("return ", 1)[0]
        self.assertEqual(
            re.findall(r'classification\["([^"]+)"\]', function), list(CLASSIFICATION_1459)
        )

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

    def test_invalid_fingerprints_are_rejected_before_enumeration(self):
        for fingerprint in ("", "0" * 63, "0" * 65, "g" * 64, INCIDENT_1451.upper(), INCIDENT_1451 + "\n"):
            with (
                self.subTest(fingerprint=fingerprint),
                patch.object(DIAGNOSTIC, "classifications") as candidates,
            ):
                with self.assertRaises(ValueError):
                    DIAGNOSTIC.decode(fingerprint)
                candidates.assert_not_called()

    def test_cli_outputs_only_safe_classification(self):
        output = io.StringIO()
        with contextlib.redirect_stdout(output):
            result = DIAGNOSTIC.main([INCIDENT_1451])
        self.assertEqual(result, 0)
        self.assertEqual(json.loads(output.getvalue()), CLASSIFICATION_1451)
        self.assertEqual(output.getvalue(), json.dumps(CLASSIFICATION_1451, indent=2) + "\n")

    def test_cli_compact_output_matches_the_frozen_canonical_bytes(self):
        output = io.StringIO()
        with contextlib.redirect_stdout(output):
            result = DIAGNOSTIC.main(["--compact", INCIDENT_1464])
        self.assertEqual(result, 0)
        self.assertEqual(output.getvalue(), CANONICAL_1464 + "\n")

    def test_cli_constraints_emit_match_report(self):
        output = io.StringIO()
        with contextlib.redirect_stdout(output):
            result = DIAGNOSTIC.main(
                [INCIDENT_1459, "--endpoint", "/v1/responses", "--terminal", "error"]
            )
        self.assertEqual(result, 0)
        self.assertEqual(
            json.loads(output.getvalue()),
            {"fingerprint": INCIDENT_1459, "matches": [CLASSIFICATION_1459]},
        )

    def test_cli_matches_mode_can_search_the_full_domain(self):
        output = io.StringIO()
        with contextlib.redirect_stdout(output):
            result = DIAGNOSTIC.main([INCIDENT_1459, "--matches"])
        self.assertEqual(result, 0)
        self.assertEqual(
            json.loads(output.getvalue()),
            {"fingerprint": INCIDENT_1459, "matches": [CLASSIFICATION_1459]},
        )

    def test_cli_compact_mode_keeps_constrained_matches(self):
        output = io.StringIO()
        with contextlib.redirect_stdout(output):
            result = DIAGNOSTIC.main([INCIDENT_1459, "--method", "POST", "--compact"])
        self.assertEqual(result, 0)
        expected = {"fingerprint": INCIDENT_1459, "matches": [CLASSIFICATION_1459]}
        self.assertEqual(output.getvalue(), json.dumps(expected, separators=(",", ":")) + "\n")

    def test_cli_mismatched_constraint_reports_no_matches(self):
        output, errors = io.StringIO(), io.StringIO()
        with contextlib.redirect_stdout(output), contextlib.redirect_stderr(errors):
            result = DIAGNOSTIC.main([INCIDENT_1459, "--terminal", "http_error"])
        self.assertEqual(result, 1)
        self.assertEqual(json.loads(output.getvalue())["matches"], [])
        self.assertIn("No v1 classification matches", errors.getvalue())

    def test_cli_rejects_unbounded_constraints(self):
        for flag, value in (
            ("--endpoint", "https://ai.ubq.fi"),
            ("--method", "GET"),
            ("--terminal", "not-a-terminal"),
        ):
            with self.subTest(flag=flag), contextlib.redirect_stderr(io.StringIO()):
                with self.assertRaises(SystemExit) as failure:
                    DIAGNOSTIC.main([INCIDENT_1459, flag, value])
                self.assertEqual(failure.exception.code, 2)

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
        self.assertIn("does not establish incident recovery", errors.getvalue())


class ObservationComparisonTests(unittest.TestCase):
    def setUp(self):
        self.value = {
            "endpoint": "/v1/responses",
            "method": "POST",
            "observation": {
                "status": 502, "stream": False, "completed": False,
                "framing_valid": True, "terminal_type": "http.error",
            },
        }
        self.directory = tempfile.TemporaryDirectory()
        self.addCleanup(self.directory.cleanup)
        self.path = Path(self.directory.name) / "observation.json"

    def write_observation(self):
        raw = json.dumps(self.value).encode("utf-8")
        self.path.write_bytes(raw)
        return hashlib.sha256(raw).hexdigest()

    def test_body_only_changes_still_match_incident_1469(self):
        for code, message in (("server_error", "Old message"), ("fixture_overloaded", "New message")):
            # The native index intentionally ignores these diagnostic fields.
            self.value["observation"]["error_code"] = code
            self.value["observation"]["terminal_body_base64"] = message
            self.value["classification"] = {"provider": "private-provider", "failure_kind": code}
            digest = self.write_observation()
            result = DIAGNOSTIC.check_observation(str(self.path), INCIDENT_1469, digest)
            self.assertTrue(result["matches_incident"])
            self.assertEqual(result["observation_fingerprint"], INCIDENT_1469)
            self.assertEqual(result["classification"], json.loads(CANONICAL_1469))
            self.assertNotIn(message, json.dumps(result))
            self.assertNotIn("private-provider", json.dumps(result))

    def test_changed_group_does_not_claim_recovery(self):
        for status, terminal, completed in (
            (200, "response.completed", True),
            (200, "response.failed", False),
            (503, "http.error", False),
        ):
            with self.subTest(status=status, terminal=terminal):
                self.value["observation"].update(status=status, terminal_type=terminal, completed=completed)
                self.write_observation()
                result = DIAGNOSTIC.check_observation(str(self.path), INCIDENT_1469)
                self.assertFalse(result["matches_incident"])
                self.assertNotEqual(result["observation_fingerprint"], INCIDENT_1469)
                self.assertNotIn("recovered", result)

    def test_cli_binds_report_to_exact_observation_bytes(self):
        digest = self.write_observation()
        output = io.StringIO()
        with contextlib.redirect_stdout(output):
            result = DIAGNOSTIC.main([
                INCIDENT_1469, "--compact", "--observation", str(self.path),
                "--observation-sha256", digest,
            ])
        self.assertEqual(result, 0)
        self.assertEqual(json.loads(output.getvalue()), {
            "fingerprint": INCIDENT_1469,
            "observation_sha256": digest,
            "observation_fingerprint": INCIDENT_1469,
            "matches_incident": True,
            "classification": json.loads(CANONICAL_1469),
        })
        self.assertNotIn(str(self.path), output.getvalue())

    def test_digest_mismatch_is_rejected_before_parsing(self):
        self.path.write_bytes(b"not JSON")
        with self.assertRaisesRegex(ValueError, "SHA-256 does not match"):
            DIAGNOSTIC.check_observation(str(self.path), INCIDENT_1469, "0" * 64)

    def test_normalization_and_terminal_precedence_track_native_contract(self):
        self.value["endpoint"] += "?not-printed"
        self.value["observation"]["status"] = 502.0
        self.assertEqual(DIAGNOSTIC.classify_observation(self.value), json.loads(CANONICAL_1469))
        self.value["endpoint"] = "https://private.example/v1/responses"
        self.value["method"] = "post"
        self.assertEqual(DIAGNOSTIC.classify_observation(self.value)["endpoint"], "other")
        self.assertEqual(DIAGNOSTIC.classify_observation(self.value)["method"], "other")
        for terminal, category in (
            ("http.error", "http_error"), ("response.failed", "response_failed"),
            ("response.incomplete", "response_incomplete"), ("error", "error"),
            ("deadline", "deadline"), ("eof", "eof"),
            ("response.completed", "unknown"), (None, "unknown"),
        ):
            self.value["observation"].update(terminal_type=terminal, stream=False, framing_valid=False)
            self.assertEqual(DIAGNOSTIC.classify_observation(self.value)["terminal"], category)
            self.value["observation"]["stream"] = True
            self.assertEqual(DIAGNOSTIC.classify_observation(self.value)["terminal"], "stream_framing")

    def test_invalid_observation_fields_are_not_coerced(self):
        for field, values in (
            ("status", (True, False, -1, 600, 502.5, "502", None, float("nan"), float("inf"))),
            ("stream", (0, "false", None)),
            ("completed", (1, "true", None)),
            ("framing_valid", (1, "true", None)),
            ("terminal_type", (0, [], {})),
        ):
            original = self.value["observation"][field]
            for value in values:
                with self.subTest(field=field, value=value), self.assertRaises(ValueError):
                    self.value["observation"][field] = value
                    DIAGNOSTIC.classify_observation(self.value)
            self.value["observation"][field] = original
        for value in (None, [], {}, {"observation": []}, {"observation": {}}):
            with self.subTest(value=value), self.assertRaises(ValueError):
                DIAGNOSTIC.classify_observation(value)

    def test_bounded_strict_json_errors_do_not_echo_input(self):
        for raw in (
            b"private-marker", b"\xffprivate-marker", b'{"private-marker":1,"private-marker":2}',
            b'{"private-marker":NaN}', b"[" * 2000 + b"]" * 2000,
            b"x" * (DIAGNOSTIC.MAX_OBSERVATION_BYTES + 1),
        ):
            self.path.write_bytes(raw)
            with self.subTest(length=len(raw)), self.assertRaises(ValueError) as failure:
                DIAGNOSTIC.check_observation(str(self.path), INCIDENT_1469)
            self.assertNotIn("private-marker", str(failure.exception))

    def test_cli_failures_emit_no_report_or_private_path(self):
        self.write_observation()
        for flags in (
            ["--observation-sha256", "0" * 64],
            ["--observation", str(self.path), "--matches"],
            ["--observation", str(self.path), "--endpoint", "/v1/responses"],
            ["--observation", str(self.path), "--observation-sha256", "bad-digest"],
            ["--observation", str(self.path), "--observation-sha256", "0" * 64],
            ["--observation", str(self.path / "private-marker")],
        ):
            output, errors = io.StringIO(), io.StringIO()
            with self.subTest(flags=flags), contextlib.redirect_stdout(output), contextlib.redirect_stderr(errors):
                with self.assertRaises(SystemExit) as failure:
                    DIAGNOSTIC.main([INCIDENT_1469, *flags])
            self.assertEqual(failure.exception.code, 2)
            self.assertEqual(output.getvalue(), "")
            self.assertNotIn(str(self.path), errors.getvalue())
            self.assertNotIn("private-marker", errors.getvalue())


if __name__ == "__main__":
    unittest.main()
