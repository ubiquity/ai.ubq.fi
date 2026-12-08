#!/usr/bin/env python3
"""Exercise the intake monitor with synthetic loopback Responses streams."""
import contextlib
import http.server
import io
import json
import os
from pathlib import Path
import re
import sys
import tempfile
import threading
import time
import unittest
from types import SimpleNamespace
from unittest.mock import patch
import uuid

import intake_monitor as monitor
from intake_stream import run_burst


BEARER = "synthetic-bearer-never-include-in-evidence"
PRIVATE_TEXT = "synthetic-private-diagnostic-never-include-in-evidence"
SHA = "b" * 40
MODEL = "claude-fable-5-2"
RUN_ID = "748342ad-dead-4eaf-83a5-41f741aecc1c"


def event(kind, **fields):
    data = json.dumps({"type": kind, **fields})
    return f"event: {kind}\ndata: {data}\n\n".encode()


def completed(text):
    return event("response.completed", response={
        "status": "completed", "output": [{"type": "message", "role": "assistant",
                                          "content": [{"type": "output_text", "text": text}]}]})


@contextlib.contextmanager
def endpoint(reply, concurrency=1):
    requests = []
    barrier = threading.Barrier(concurrency)
    stop = threading.Event()

    class Handler(http.server.BaseHTTPRequestHandler):
        def log_message(self, *args):
            pass

        def do_POST(self):
            size = int(self.headers["Content-Length"])
            body = json.loads(self.rfile.read(size))
            marker = re.search(r"INTAKE_[0-9A-F]{16}", json.dumps(body["input"])).group()
            request_id = str(uuid.uuid4())
            requests.append((self.path, self.headers["Authorization"], body, marker, request_id))
            try:
                barrier.wait(timeout=3)
                reply(self, marker, request_id, stop)
            except (BrokenPipeError, ConnectionResetError):
                pass  # A client that hit its deadline can close before the next heartbeat.

        def stream_headers(self, request_id, status=200, upstream="claude_code", sha=SHA):
            self.send_response(status)
            self.send_header("Content-Type", "text/event-stream")
            self.send_header("x-uos-upstream", upstream)
            self.send_header("x-uos-request-id", request_id)
            self.send_header("x-uos-git-sha", sha)
            self.end_headers()

    server = http.server.ThreadingHTTPServer(("127.0.0.1", 0), Handler)
    worker = threading.Thread(target=server.serve_forever, kwargs={"poll_interval": 0.01})
    worker.start()
    try:
        yield server.server_port, requests
    finally:
        stop.set()
        server.shutdown()
        server.server_close()
        worker.join()


class IntakeStreamTests(unittest.TestCase):
    def burst(self, reply, *, concurrency=1, timeout=4):
        stdout, stderr = io.StringIO(), io.StringIO()
        with endpoint(reply, concurrency) as (port, requests):
            with contextlib.redirect_stdout(stdout), contextlib.redirect_stderr(stderr):
                rows = run_burst(port, MODEL, BEARER, RUN_ID, concurrency, timeout)
        evidence = json.dumps(rows) + stdout.getvalue() + stderr.getvalue()
        self.assertNotIn(BEARER, evidence)
        self.assertNotIn(PRIVATE_TEXT, evidence)
        for _, _, _, marker, _ in requests:
            self.assertNotIn(marker, evidence)
        self.assertEqual(len(rows), concurrency)
        self.assertEqual(len(requests), concurrency)
        return rows, requests

    def test_concurrent_lanes_validate_their_own_reply(self):
        def success(handler, marker, request_id, _stop):
            handler.stream_headers(request_id)
            for part in (marker[:7], marker[7:]):
                handler.wfile.write(event("response.output_text.delta", delta=part))
            handler.wfile.write(completed(marker))

        rows, received = self.burst(success, concurrency=4)
        self.assertEqual([row["lane"] for row in rows], [0, 1, 2, 3])
        self.assertEqual([row["scenario"] for row in rows], ["fresh", "mixed_history"] * 2)
        self.assertEqual(len({marker for _, _, _, marker, _ in received}), 4)
        self.assertEqual({r["request_id"] for r in rows}, {request_id for *_, request_id in received})
        scenarios = {row["request_id"]: row["scenario"] for row in rows}
        for path, authorization, body, marker, request_id in received:
            self.assertEqual(path, "/v1/responses")
            self.assertEqual(authorization, "Bearer " + BEARER)
            self.assertEqual(body["model"], MODEL)
            self.assertIs(body["stream"], True)
            self.assertEqual(body["max_output_tokens"], 2048)
            self.assertEqual(json.dumps(body).count(marker), 1)
            if scenarios[request_id] == "mixed_history":
                calls = [item for item in body["input"] if item.get("type") == "function_call"]
                results = [item for item in body["input"] if item.get("type") == "function_call_output"]
                self.assertEqual(len(calls), 2)
                self.assertEqual([item["call_id"] for item in calls], [item["call_id"] for item in results])
                active = {tool["name"] for tool in body["tools"]}
                self.assertNotIn(calls[0]["name"], active)
                self.assertIn(calls[1]["name"], active)
                self.assertEqual(results[1]["output"], marker)
                self.assertIn(calls[1]["name"], body["input"][-1]["content"])
                self.assertNotIn("tool_choice", body)
            else:
                self.assertEqual(len(body["input"]), 1)
                self.assertIn(marker, body["input"][0]["content"])
        for row in rows:
            self.assertTrue(row["ok"], row)
            self.assertTrue(row["completed"])
            self.assertTrue(row["marker_match"])
            self.assertEqual(row["http_status"], 200)
            self.assertEqual(row["upstream"], "claude_code")
            self.assertEqual(row["git_sha"], SHA)
            self.assertGreaterEqual(row["first_event_ms"], row["headers_ms"])
            self.assertGreaterEqual(row["total_ms"], row["first_event_ms"])
            self.assertIsNone(row["error_code"])

    def test_http_success_requires_semantic_completion_and_exact_text(self):
        cases = [
            ("incomplete", lambda marker: event("response.incomplete", response={"status": "incomplete"})),
            ("upstream_error", lambda marker: event("response.failed", response={
                "status": "failed", "error": {"message": PRIVATE_TEXT}})),
            ("missing_completion", lambda marker: event("response.output_text.delta", delta=marker) + b"data: [DONE]\n\n"),
            ("invalid_stream", lambda marker: b"data: malformed-reply\n\n"),
            ("invalid_stream", lambda marker: completed(marker) + completed(marker)),
            ("marker_mismatch", lambda marker: completed("extra " + marker)),
            ("marker_mismatch", lambda marker: completed(marker + "\n")),
            ("marker_mismatch", lambda marker: event("response.output_text.delta", delta=" " + marker) + completed(marker)),
            ("marker_mismatch", lambda marker: event("response.output_text.delta", delta="wrong") + completed(marker)),
        ]
        for reason, stream in cases:
            with self.subTest(reason=reason):
                def respond(handler, marker, request_id, _stop):
                    handler.stream_headers(request_id)
                    handler.wfile.write(stream(marker))

                rows, _ = self.burst(respond)
                self.assertFalse(rows[0]["ok"])
                self.assertEqual(rows[0]["failure"], reason)

    def test_untrusted_headers_are_validated_before_becoming_evidence(self):
        for field, reason in (("upstream", "wrong_upstream"), ("request_id", "invalid_identity"), ("sha", "invalid_identity")):
            with self.subTest(field=field):
                def invalid(handler, marker, request_id, _stop):
                    headers = {"request_id": request_id}
                    headers[field] = PRIVATE_TEXT
                    handler.stream_headers(**headers)
                    handler.wfile.write(completed(marker))

                rows, _ = self.burst(invalid)
                self.assertFalse(rows[0]["ok"])
                self.assertEqual(rows[0]["failure"], reason)

    def test_only_known_codes_from_bounded_http_errors_reach_evidence(self):
        known = "claude_code_request_invalid"
        cases = [
            ({"code": known, "message": PRIVATE_TEXT}, known),
            ({"code": PRIVATE_TEXT, "message": BEARER}, None),
            ({"code": known, "message": PRIVATE_TEXT * 512}, None),
            ({"message": PRIVATE_TEXT}, None),
        ]
        for index, (error, expected) in enumerate(cases):
            with self.subTest(case=index):
                def reject(handler, _marker, request_id, _stop):
                    handler.stream_headers(request_id, status=400)
                    handler.wfile.write(json.dumps({"error": error}).encode())

                rows, _ = self.burst(reject)
                self.assertFalse(rows[0]["ok"])
                self.assertEqual(rows[0]["http_status"], 400)
                self.assertEqual(rows[0]["failure"], "http_error")
                self.assertEqual(rows[0]["error_code"], expected)
                self.assertIsNone(rows[0]["first_event_ms"])

    def test_dropped_connection_has_no_success(self):
        # HTTP/1.0 closes this socket before sending a status line.
        rows, _ = self.burst(lambda *_: None)
        self.assertFalse(rows[0]["ok"])
        self.assertEqual(rows[0]["failure"], "transport_error")

    def test_deadline_bounds_silent_and_continuously_active_streams(self):
        for mode in ("no_headers", "silent_body", "heartbeats"):
            with self.subTest(mode=mode):
                def stall(handler, _marker, request_id, stop):
                    if mode != "no_headers":
                        handler.stream_headers(request_id)
                    if mode != "heartbeats":
                        stop.wait(4)
                        return
                    deadline = time.monotonic() + 4
                    while time.monotonic() < deadline and not stop.wait(0.025):
                        handler.wfile.write(b": still here\n\n")
                        handler.wfile.flush()

                start = time.monotonic()
                rows, _ = self.burst(stall, timeout=0.35)
                self.assertLess(time.monotonic() - start, 2)
                self.assertFalse(rows[0]["ok"])
                self.assertEqual(rows[0]["failure"], "timeout")
                self.assertIsNone(rows[0]["first_event_ms"])


class CampaignTests(unittest.TestCase):
    def test_durable_slot_survives_restart_and_does_not_extend_deadline(self):
        with tempfile.TemporaryDirectory() as work, contextlib.closing(monitor.open_database(Path(work))) as db:
            args = SimpleNamespace(state_dir=Path(work), port=7999, unit="fixture.service", model=MODEL,
                                   days=7, burst_hours=6, sample_seconds=300, concurrency=3, timeout=75, settle_seconds=0)
            start, end = monitor.campaign(db, args, 100)
            self.assertEqual(end - start, 7 * 86400)
            self.assertEqual(monitor.campaign(db, args, start + 86400), (start, end))
            monitor.add_event(db, "start", RUN_ID, {"source": "scheduled", "concurrency": 3})
            with patch.object(monitor, "bearer_for", side_effect=AssertionError("duplicate traffic")):
                self.assertEqual(monitor.burst(db, args, threading.Event(), RUN_ID, "scheduled"), "recorded")
            with monitor.try_lock(args.state_dir, "burst.lock") as acquired:
                self.assertTrue(acquired)
                self.assertEqual(monitor.burst(db, args, threading.Event(), "another", "manual"), "busy")
            with patch.object(monitor.time, "time", return_value=end), patch.object(monitor, "take_sample") as probe:
                monitor.watch(db, args, threading.Event())
                probe.assert_not_called()
            report = monitor.summarize(db, time.time() + 700)
            self.assertEqual(report["bursts"]["missing_finish"], 1)
            self.assertEqual(report["campaign"]["status"], "ended")

    def test_manual_burst_records_samples_and_complete_lanes(self):
        def reply(handler, marker, request_id, _stop):
            handler.stream_headers(request_id)
            handler.wfile.write(completed(marker))

        with tempfile.TemporaryDirectory() as work, contextlib.closing(monitor.open_database(Path(work))) as db:
            with endpoint(reply, concurrency=2) as (port, requests):
                args = SimpleNamespace(state_dir=Path(work), port=port, unit="fixture.service", model=MODEL,
                                       concurrency=2, timeout=3, settle_seconds=0)
                with patch.object(monitor, "sample", return_value={}), patch.dict(os.environ, INTAKE_GATEWAY_TOKEN=BEARER):
                    self.assertEqual(monitor.burst(db, args, threading.Event(), RUN_ID, "manual"), "passed")
                self.assertEqual(len(requests), 2)
            phases = [json.loads(row[0])["phase"] for row in db.execute("SELECT data FROM events WHERE kind='sample' ORDER BY id")]
            self.assertEqual([phase for phase in phases if phase != "during"], ["before", "after", "settled"])
            report = monitor.summarize(db, time.time())
            self.assertEqual(report["last_burst"]["status"], "passed")
            self.assertEqual(report["scenarios"]["mixed_history"]["passed"], 1)
            self.assertNotIn(BEARER, json.dumps(report))


def isolated_tests():
    sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "cmake/ci"))
    import driver

    with tempfile.TemporaryDirectory() as directory, tempfile.TemporaryDirectory() as scratch:
        build = Path(directory)
        (build / "bin").mkdir()
        environment = driver.clean_environment()
        boundary = driver.find_boundary(build, environment)
        wrapper = build / "bin/intake-tests"
        source = driver.FIXTURE_CHECKOUT / "cpp/gateway/ops/intake_monitor_test.py"
        wrapper.write_text(f"#!/bin/sh\nexec /usr/bin/python3 -B {source} --isolated\n")
        wrapper.chmod(0o700)
        command = driver.boundary_command(boundary, Path(scratch), build, wrapper.name, environment)
        log = build / "run.log"
        code, expired, _ = driver.execute(command, log, cwd=build, environment=environment, timeout=60)
        print(log.read_text())
        return 1 if expired else code


if __name__ == "__main__":
    if sys.argv[1:] == ["--isolated"]:
        if os.environ.get("HOME") != "/tmp/h" or os.environ.get("TMPDIR") != "/tmp/t" or Path.cwd() != Path("/tmp/w"):
            sys.exit("Run with the gateway test boundary")
        unittest.main(module=None, argv=[sys.argv[0], "__main__", "intake_phone_test"])
    else:
        sys.exit(isolated_tests())
