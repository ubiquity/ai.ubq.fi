"""Bounded, privacy-preserving summaries of native request_terminal fixtures."""
import json
import sys
import unittest
from unittest.mock import patch

import intake_journal as journal


REQUEST = "a28451bf-fe64-46d9-b456-c28f9fda8f39"


def row(ts, **event):
    message = journal.PREFIX + json.dumps({"request_id": REQUEST, **event})
    return json.dumps({"__REALTIME_TIMESTAMP": str(ts), "MESSAGE": message}).encode()


def summary(*lines, cutoff=None):
    with patch.object(journal, "_journal", return_value=(b"\n".join(lines), cutoff)):
        return journal.terminal_summary(100, 101)


class JournalTests(unittest.TestCase):
    def test_terminal_schema_and_redaction(self):
        ok = row(100000000, status=200, provider="lithos", delivery_outcome="delivered",
                 stream_terminal_type="response.completed", latency_ms=32)
        failed = row(101999999, status=200, provider="claude_code", delivery_outcome="delivered",
                     stream_terminal_type="response.failed", account_cohort_id="secret-value", latency_ms=75, git_sha="ab"*20,
                     memory={"resident_bytes": 7712, "anonymous_bytes": 1512, "allocator_in_use_bytes": 1000, "secret-value": "secret-value"},
                     native_http_failure={"status": 400, "headers": {"request": "secret-value"},
                                          "error": {"code": "claude_code_request_invalid", "message": "secret-value"}})
        unobserved = row(101000000, status=200, delivery_outcome="unobserved", stream_terminal_type=None,
                         provider="secret-value", latency_ms=False, failure_kind="secret-value")
        cancelled = row(101000000, status=499, delivery_outcome="interrupted", stream_terminal_type="cancelled",
                        error_code="secret-value", latency_ms=105, request_id="secret-value")
        out = summary(failed, unobserved, cancelled, ok, row(102000000, status=503), row(99999999, status=500))
        self.assertEqual(out["status"], "observed")
        self.assertEqual(out["observed"], 4)
        self.assertEqual(out["by_http_status"], {"200": 3, "499": 1})
        self.assertEqual(out["by_provider"], {"lithos": 1, "claude_code": 1, "other": 1, "missing": 1})
        self.assertEqual(out["by_delivery"], {"delivered": 2, "unobserved": 1, "interrupted": 1})
        self.assertEqual(out["by_stream_terminal"]["cancelled"], 1)
        self.assertEqual(out["failed"], 2)
        self.assertEqual(out["max_latency_ms"], 105)
        self.assertEqual(out["failure_examples_omitted"], 1)
        self.assertEqual(out["failed_requests"], [{"utc": "1970-01-01T00:01:41Z", "request_id": REQUEST, "http_status": 200,
                                                  "native_http_status": 400, "provider": "claude_code", "delivery_outcome": "delivered",
                                                  "stream_terminal": "response.failed", "error_code": "claude_code_request_invalid",
                                                  "latency_ms": 75, "git_sha": "ab"*20,
                                                  "memory": {"resident_bytes": 7712, "anonymous_bytes": 1512, "allocator_in_use_bytes": 1000}}])
        self.assertNotIn("secret-value", json.dumps(out))

    def test_normal_buffered_body_and_premature_stream_eof(self):
        ok = row(100000000, status=200, stream=False, stream_terminal_type=None)
        eof = row(100100000, status=200, stream=True, stream_terminal_type="eof", git_sha="secret-value",
                  latency_ms=-7, memory={"anonymous_bytes": False, "resident_bytes": -3, "allocator_in_use_bytes": "secret-value"})
        out = summary(ok, eof)
        self.assertEqual((out["observed"], out["failed"]), (2, 1))
        example = out["failed_requests"][0]
        self.assertEqual((example["stream_terminal"], example["git_sha"], example["memory"], example["latency_ms"]),
                         ("eof", None, {}, None))
        self.assertNotIn("secret-value", json.dumps(out))

    def test_limits_and_unreadable_journal_are_explicit(self):
        one = row(100000000, status=502, error_code="openrouter_upstream_error")
        with patch.object(journal, "MAX_RECORDS", 3), patch.object(journal, "MAX_EXAMPLES", 1):
            out = summary(one, one, one, one)
        self.assertEqual((out["status"], out["incomplete_reason"], out["failed"]), ("truncated", "record_limit", 3))
        self.assertEqual(out["failed_requests"][0]["error_code"], "openrouter_upstream_error")
        self.assertEqual(out["failure_examples_omitted"], 2)
        self.assertEqual(summary(b"not JSON")["unreadable_records"], 1)
        self.assertEqual(summary()["status"], "no_match_in_readable_journal")
        self.assertEqual(summary(cutoff="journal_unavailable")["status"], "journal_unavailable")
        self.assertEqual(summary(one, cutoff="timeout")["status"], "truncated")
        with patch.object(journal, "_journal", side_effect=FileNotFoundError):
            self.assertEqual(journal.terminal_summary(100, 101)["status"], "journal_unavailable")
        with patch.object(journal, "_journal") as read:
            self.assertEqual(journal.terminal_summary(0, 7201)["status"], "invalid_window")
            self.assertEqual(journal.terminal_summary(0, 1, unit="*.service")["status"], "invalid_unit")
            read.assert_not_called()

    def test_subprocess_timeout_and_byte_cap(self):
        with patch.object(journal, "MAX_BYTES", 3):
            data, reason = journal._journal([sys.executable, "-c", "print('A'); print('BB')"])
        self.assertEqual((data, reason), (b"A", "byte_limit"))
        with patch.object(journal, "TIMEOUT", 0.1):
            _, reason = journal._journal([sys.executable, "-c", "import time; time.sleep(10)"])
        self.assertEqual(reason, "timeout")
