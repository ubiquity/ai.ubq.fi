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
                (30, "codex_http_client::client", thread, msg.replace(request, unrelated))])
            conn.commit()
            conn.close()
            turns = phone.turn_records(db, thread, 10, 20)
            self.assertFalse(turns["records"][0]["started_in_window"])
            http = phone.http_records(db, thread, 10, 20)
            self.assertEqual([(r["request_id"], r["turn_id"], r["http_status"]) for r in http["records"]],
                             [(request, turn, 200)])
            journal = b"\n".join(("[ai.ubq.fi] request_terminal " + json.dumps({
                "request_id": rid, "status": 200, "stream_terminal_type": "response.completed",
                "attempted_providers": ["claude_code"], "sensitive_text": secret})).encode() for rid in (request, unrelated))
            with patch.object(phone.subprocess, "run", return_value=subprocess.CompletedProcess([], 0, journal, b"")):
                gateway = phone.gateway_records(http, 10, 20)
            self.assertEqual(gateway["records"], [{"request_id": request, "http_status": 200,
                                                   "stream_terminal": "response.completed", "upstream_attempted": True}])
            self.assertNotIn(secret, json.dumps([http, turns, gateway]))


if __name__ == "__main__":
    unittest.main()
