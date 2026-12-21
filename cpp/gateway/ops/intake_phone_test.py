#!/usr/bin/env python3
"""Read-only phone correlation controls with synthetic Codex records."""
import json
from pathlib import Path
import sqlite3
import subprocess
import tempfile
import unittest
from unittest.mock import patch
from uuid import uuid4

import intake_phone as phone


class PhoneTests(unittest.TestCase):
    def test_missing_and_unsupported_sources_are_distinct(self):
        with tempfile.TemporaryDirectory() as work:
            db = Path(work) / "logs.sqlite"
            self.assertEqual(phone.http_records(db, str(uuid4()), 10, 20), {"status": "missing_database"})
            self.assertFalse(db.exists())
            sqlite3.connect(db).close()
            self.assertEqual(phone.http_records(db, str(uuid4()), 10, 20), {"status": "unsupported_schema"})

    def test_only_correlated_metadata_leaves_records(self):
        thread, turn, request, unrelated = map(str, (uuid4(), uuid4(), uuid4(), uuid4()))
        secret = "synthetic-private-message"
        with tempfile.TemporaryDirectory() as work:
            db = Path(work) / "logs.sqlite"
            conn = sqlite3.connect(db)
            conn.execute("CREATE TABLE logs(ts, target, thread_id, feedback_log_body)")
            conn.execute("CREATE TABLE thread_turns(thread_id,turn_id,started_at,completed_at,status,first_user_item_id)")
            conn.execute("INSERT INTO thread_turns VALUES(?,?,?,?,?,?)", (thread, turn, 8, 16, "completed", secret))
            msg = (f'http://127.0.0.1:7999/v1/responses turn_id={turn} status=200 '
                   f'"x-uos-request-id": "{request}", "authorization": "{secret}"')
            conn.executemany("INSERT INTO logs VALUES(?,?,?,?)", [
                (12, "codex_http_client::client", thread, msg),
                (12, "codex_http_client::client", unrelated, msg.replace(request, unrelated)),
                (15, "codex_http_client::client", thread, msg.replace("7999/", "7200/").replace(request, unrelated)),
                (30, "codex_http_client::client", thread, msg.replace(request, unrelated))])
            conn.commit()
            conn.close()
            turns = phone.turn_records(db, thread, 10, 20)
            self.assertFalse(turns["records"][0]["started_in_window"])
            http = phone.http_records(db, thread, 10, 20)
            alternate = phone.http_records(db, thread, 10, 20, port=7200)
            self.assertEqual([r["request_id"] for r in alternate["records"]], [unrelated])
            self.assertEqual(phone.http_records(db, thread, 10, 20, port=None)["status"], "invalid_port")
            self.assertEqual([(r["request_id"], r["turn_id"], r["http_status"]) for r in http["records"]],
                             [(request, turn, 200)])
            journal = b"\n".join(("[ai.ubq.fi] request_terminal " + json.dumps({
                "request_id": rid, "status": 200, "stream_terminal_type": "response.completed",
                "delivery_outcome": "delivered", "attempted_providers": [], "first_provider_dispatch_ms": 0, "sensitive_text": secret})).encode() for rid in (request, unrelated))
            with patch.object(phone.subprocess, "run", return_value=subprocess.CompletedProcess([], 0, journal, b"")):
                gateway = phone.gateway_records([request], 10, 20)
            self.assertEqual(gateway["records"], [{"request_id": request, "http_status": 200,
                                                   "stream_terminal": "response.completed", "delivery_outcome": "delivered", "upstream_attempted": True}])
            self.assertNotIn(secret, json.dumps([http, turns, gateway]))

    def test_journal_delivery_allowlist_and_limits(self):
        request = str(uuid4())
        for value, expected in (("interrupted", "interrupted"), ("unobserved", "unobserved"),
                                ("sensitive-value", None), (None, None)):
            record = json.dumps({"request_id": request, "delivery_outcome": value}).encode()
            lines = (b"[ai.ubq.fi] request_terminal " + record + b"\n") * (phone.LIMIT + 1)
            with patch.object(phone.subprocess, "run", return_value=subprocess.CompletedProcess([], 0, lines, b"")) as run:
                result = phone.gateway_records([request], 10, 20, unit="fixture.service")
                self.assertIn("--unit=fixture.service", run.call_args.args[0])
                self.assertIn(f"--lines={phone.LIMIT + 1}", run.call_args.args[0])
            self.assertEqual(result["status"], "truncated")
            self.assertEqual(len(result["records"]), phone.LIMIT)
            self.assertTrue(all(row["delivery_outcome"] == expected for row in result["records"]))
        with patch.object(phone.subprocess, "run") as run:
            self.assertEqual(phone.gateway_records([request], 10, 1000)["status"], "invalid_window")
            self.assertEqual(phone.gateway_records([".*"], 10, 20)["status"], "invalid_request_ids")
            self.assertEqual(phone.gateway_records([request], 10, 20, unit="*.service")["status"], "invalid_unit")
            run.assert_not_called()


if __name__ == "__main__":
    unittest.main()
