#!/usr/bin/env python3
"""Exercise the intake monitor with synthetic loopback Responses streams."""
import contextlib
import http.server
import io
import json
import os
from pathlib import Path
import re
import sqlite3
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
    def test_cumulative_events_need_a_prior_sample_of_the_same_process(self):
        with tempfile.TemporaryDirectory() as work, contextlib.closing(monitor.open_database(Path(work))) as db:
            def sample(ts, pid, stable, oom, kills, restarts, sha=SHA):
                data = {"phase": "idle", "process_sample_stable": stable,
                        "health": {"http_status": 200, "status": "available", "git_sha": sha},
                        "process": {"boot_id": "boot", "pid": pid, "start_ticks": 100},
                        "service": {"active_state": "active", "restarts": restarts},
                        "cgroup": {"oom": oom, "oom_kill": kills}}
                db.execute("INSERT INTO events (ts, kind, data) VALUES (?, 'sample', ?)", (ts, json.dumps(data)))

            sample(1, None, False, None, None, 12)
            sample(2, 10, True, 2, None, 4)   # First stable observations establish the baseline.
            sample(3, 10, True, 2, 5, 4)      # First readable kill count also establishes a baseline.
            sample(4, 10, True, 3, 6, 5)
            sample(5, None, False, 25, 26, 40)
            sample(6, 10, True, 4, 6, 5)      # Same confirmed identity on both sides of the gap.
            sample(6.5, None, False, None, None, None)
            sample(7, 20, True, 10, 18, 22, None)   # Newly observed process, with historical counts.
            sample(8, 20, True, 10, 19, 22)
            sample(9, 20, True, 10, 19, 22, "a" * 40)  # Release identity alone does not identify a restart.
            result = monitor.summarize(db, 10)
            self.assertEqual([(row["ts"], row["reasons"]) for row in result["recent_abnormal_samples"]], [
                (8, ["oom_kill"]), (7, ["gateway_process_changed"]), (6.5, ["process_sample_unstable"]),
                (6, ["oom"]), (5, ["process_sample_unstable"]),
                (4, ["oom", "oom_kill", "restarts"]), (1, ["process_sample_unstable"])])

    def test_watch_cli_rejects_inference_settings(self):
        for option, argument in (("--model", MODEL), ("--concurrency", "2"), ("--timeout", "5"),
                                 ("--settle-seconds", "5"), ("--codex-config", "unused"), ("--burst-hours", "6")):
            with self.subTest(option=option), patch.object(sys, "argv", ["intake_monitor", "watch", option, argument]):
                with contextlib.redirect_stderr(io.StringIO()), self.assertRaises(SystemExit) as rejected:
                    monitor.parse_args()
                self.assertEqual(rejected.exception.code, 2)

    def seed_legacy_watch(self, state):
        start = 100
        end = start + 7 * 86400
        legacy = dict(port=7999, unit="fixture.service", days=7, sample_seconds=300, model=MODEL,
                      burst_hours=6, concurrency=3, timeout=75, settle_seconds=15)
        # Exercise the original NOT NULL constraint, including the first open by the new watcher.
        with contextlib.closing(sqlite3.connect(state / monitor.DB_NAME, isolation_level=None)) as db:
            db.execute("CREATE TABLE campaign(start REAL NOT NULL, end REAL NOT NULL, config TEXT NOT NULL)")
            db.execute("CREATE TABLE events(id INTEGER PRIMARY KEY, ts REAL NOT NULL, kind TEXT NOT NULL, run TEXT, data TEXT NOT NULL)")
            db.execute("INSERT INTO campaign VALUES (?,?,?)", (start, end, json.dumps(legacy)))
            for kind, data in (("sample", {"phase": "idle"}), ("start", {"source": "scheduled", "concurrency": 1}),
                               ("dispatch", {"concurrency": 1}), ("finish", {"lanes": []})):
                db.execute("INSERT INTO events(ts,kind,run,data) VALUES (?,?,?,?)", (start, kind, RUN_ID, json.dumps(data)))
            original = db.execute("SELECT * FROM events ORDER BY id").fetchall()
        return start, end, legacy, original

    def test_passive_watch_remains_active_across_restart_and_original_deadline(self):
        with tempfile.TemporaryDirectory() as work:
            state = Path(work)
            start, old_end, legacy, original = self.seed_legacy_watch(state)
            with patch.object(sys, "argv", ["intake_monitor", "watch", "--state-dir", work, "--unit", legacy["unit"]]):
                args = monitor.parse_args()
            self.assertIsNone(args.days)
            with patch.object(monitor, "sample", return_value={}) as metrics, \
                 patch.object(monitor, "burst", side_effect=AssertionError("watch started inference")), \
                 patch.object(monitor, "bearer_for", side_effect=AssertionError("watch loaded a credential")), \
                 patch.object(monitor, "run_burst", side_effect=AssertionError("watch sent a request")):
                for resume_at in (start + 21600, old_end + 86400):
                    current_time = resume_at
                    stop = threading.Event()

                    def advance(seconds):
                        nonlocal current_time
                        self.assertEqual(seconds, args.sample_seconds)
                        current_time += seconds
                        if current_time >= resume_at + 2 * seconds:
                            stop.set()
                        return stop.is_set()

                    with contextlib.closing(monitor.open_database(state)) as db, \
                         patch.object(monitor.time, "time", side_effect=lambda: current_time), \
                         patch.object(stop, "wait", side_effect=advance):
                        monitor.watch(db, args, stop)

            self.assertEqual(metrics.call_count, 4)
            with contextlib.closing(monitor.open_database(state)) as db:
                passive = dict(port=args.port, unit=args.unit, days=None, sample_seconds=args.sample_seconds, mode="passive")
                campaigns = db.execute("SELECT start,end,config FROM campaign").fetchall()
                self.assertEqual([(s, e, json.loads(c)) for s, e, c in campaigns], [(start, None, passive)])
                rows = db.execute("SELECT * FROM events ORDER BY id").fetchall()
                self.assertEqual(rows[:len(original)], original)
                new_rows = rows[len(original):]
                self.assertEqual([r[2] for r in new_rows], ["watch_upgraded", "sample", "sample", "sample", "sample"])
                self.assertEqual(json.loads(new_rows[0][4]),
                                 {"previous_end": old_end, "previous_config": legacy, "mode": "passive"})
                self.assertTrue(all(r[3] is None and json.loads(r[4])["phase"] == "idle" for r in new_rows[1:]))
                report = monitor.summarize(db, current_time)
                self.assertEqual(report["campaign"]["status"], "active")
                self.assertIsNone(report["campaign"]["end_utc"])
                self.assertEqual(report["campaign"]["inference"], "manual_only")
                historic = monitor.summarize(db, start + 60)
                self.assertEqual(historic["campaign"]["end"], old_end)
                self.assertEqual(historic["campaign"]["config"], legacy)

    def test_explicit_duration_preserves_the_legacy_deadline_and_rejects_changed_target(self):
        with tempfile.TemporaryDirectory() as work:
            state = Path(work)
            start, end, legacy, _ = self.seed_legacy_watch(state)
            args = SimpleNamespace(state_dir=state, port=legacy["port"], unit=legacy["unit"], days=7, sample_seconds=300)
            with contextlib.closing(monitor.open_database(state)) as db:
                with self.assertRaises(ValueError):
                    monitor.campaign(db, SimpleNamespace(**(vars(args) | {"port": 8002})), start + 1)
                self.assertEqual(json.loads(db.execute("SELECT config FROM campaign").fetchone()[0]), legacy)
                self.assertEqual(monitor.campaign(db, args, start + 1), (start, end))
                with patch.object(monitor.time, "time", return_value=end), patch.object(monitor, "take_sample") as metrics:
                    monitor.watch(db, args, threading.Event())
                    metrics.assert_not_called()
                self.assertEqual(monitor.summarize(db, end)["campaign"]["status"], "ended")

    def test_report_separates_confirmed_delivery_from_legacy_and_untrusted_fields(self):
        with tempfile.TemporaryDirectory() as work, contextlib.closing(monitor.open_database(Path(work))) as db:
            monitor.add_event(db, "start", RUN_ID, {"concurrency": 4})
            success = {"http_status": 200, "ok": True, "completed": True, "marker_match": True}
            server = {"delivery_evidence": "matched", "delivery_outcome": "delivered",
                      "server_http_status": 200, "server_terminal": "response.completed", "client_ok": True}
            rows = [
                dict(success, **server, lane=0, scenario="fresh"),
                dict(success, lane=1, scenario="mixed_history"),  # Historical client-only acknowledgment.
                dict(success, lane=2, scenario="fresh", delivery_evidence=PRIVATE_TEXT,
                     delivery_outcome=PRIVATE_TEXT, server_failure=PRIVATE_TEXT, server_terminal=PRIVATE_TEXT),
                dict(success | server, lane=3, scenario="mixed_history", ok=False, status="failed",
                     delivery_outcome="interrupted", server_failure="server_delivery_interrupted"),
            ]
            monitor.add_event(db, "finish", RUN_ID, {"lanes": rows})
            report = monitor.summarize(db, time.time())
            self.assertEqual(report["last_burst"]["status"], "failed")
            lanes = report["last_burst"]["lanes"]
            self.assertEqual([lane["status"] for lane in lanes], ["passed", "unverified", "unverified", "failed"])
            self.assertEqual(lanes[0]["delivery_evidence"], "matched")
            self.assertEqual(lanes[0]["delivery_outcome"], "delivered")
            self.assertEqual(lanes[1]["delivery_evidence"], "not_recorded")
            self.assertEqual(lanes[2]["delivery_evidence"], "not_recorded")
            self.assertIsNone(lanes[2]["server_terminal"])
            self.assertEqual(lanes[3]["delivery_outcome"], "interrupted")
            self.assertEqual(report["scenarios"]["fresh"]["passed"], 1)
            self.assertEqual(report["scenarios"]["fresh"]["unverified"], 1)
            self.assertEqual(report["scenarios"]["mixed_history"]["failed"], 1)
            self.assertEqual(report["scenarios"]["mixed_history"]["client_passed"], 2)
            self.assertNotIn(PRIVATE_TEXT, json.dumps(report))

    def test_client_results_survive_missing_finish_without_incrementing_final_counts(self):
        with tempfile.TemporaryDirectory() as work, contextlib.closing(monitor.open_database(Path(work))) as db:
            def add(ts, kind, data):
                db.execute("INSERT INTO events (ts, kind, run, data) VALUES (?, ?, ?, ?)",
                           (ts, kind, RUN_ID, json.dumps(data)))

            lane = {"lane": 0, "scenario": "fresh", "ok": True, "http_status": 200,
                    "completed": True, "marker_match": True, "request_id": RUN_ID, "total_ms": 20}
            add(100, "start", {"concurrency": 1})
            add(105, "client_finish", {"lanes": [lane]})
            for now, status in ((110, "in_flight"), (705, "missing_finish")):
                report = monitor.summarize(db, now)
                burst = report["last_burst"]
                self.assertEqual(burst["status"], status)
                self.assertFalse(burst["lanes_finalized"])
                self.assertTrue(burst["lanes"][0]["client_ok"])
                self.assertEqual(burst["lanes"][0]["status"], "unverified")
                self.assertEqual(burst["lanes"][0]["request_id"], RUN_ID)
                self.assertEqual(report["scenarios"]["fresh"]["observed"], 0)

            add(710, "finish", {"lanes": [dict(lane, client_ok=True, status="passed", delivery_evidence="matched",
                                               delivery_outcome="delivered", server_http_status=200,
                                               server_terminal="response.completed")]})
            report = monitor.summarize(db, 715)
            self.assertEqual(report["bursts"]["late_finishes"], 1)
            self.assertEqual(report["bursts"]["missing_finish"], 0)
            self.assertTrue(report["last_burst"]["lanes_finalized"])
            self.assertEqual(report["last_burst"]["status"], "passed")
            self.assertEqual(report["scenarios"]["fresh"]["observed"], 1)

    def test_manual_burst_records_samples_and_complete_lanes(self):
        def reply(handler, marker, request_id, _stop):
            handler.stream_headers(request_id)
            handler.wfile.write(completed(marker))

        with tempfile.TemporaryDirectory() as work, contextlib.closing(monitor.open_database(Path(work))) as db:
            with endpoint(reply, concurrency=2) as (port, requests):
                args = SimpleNamespace(state_dir=Path(work), port=port, unit="fixture.service", model=MODEL,
                                       concurrency=2, timeout=3, settle_seconds=0)
                with patch.object(monitor, "sample", return_value={}), patch.dict(os.environ, INTAKE_GATEWAY_TOKEN=BEARER):
                    self.assertEqual(monitor.burst(db, args, threading.Event(), RUN_ID), "unverified")
                with patch.object(monitor, "bearer_for", side_effect=AssertionError("unexpected repeat request")):
                    self.assertEqual(monitor.burst(db, args, threading.Event(), RUN_ID), "recorded")
                    with monitor.try_lock(args.state_dir, "burst.lock") as acquired:
                        self.assertTrue(acquired)
                        self.assertEqual(monitor.burst(db, args, threading.Event(), "another"), "busy")
                self.assertEqual(len(requests), 2)
            phases = [json.loads(row[0])["phase"] for row in db.execute("SELECT data FROM events WHERE kind='sample' ORDER BY id")]
            self.assertEqual([phase for phase in phases if phase != "during"], ["before", "after", "settled"])
            report = monitor.summarize(db, time.time())
            self.assertEqual(report["last_burst"]["status"], "unverified")
            self.assertEqual(report["scenarios"]["mixed_history"]["client_passed"], 1)
            self.assertEqual(report["scenarios"]["mixed_history"]["unverified"], 1)
            self.assertNotIn(BEARER, json.dumps(report))


class BurstJournalTests(unittest.TestCase):
    def test_lanes_join_independent_receipts_in_one_bounded_lookup(self):
        ids = [str(uuid.uuid4()) for _ in range(4)]
        rows = [{"request_id": request_id, "ok": True, "failure": None} for request_id in ids]
        delivered = {"http_status": 200, "stream_terminal": "response.completed", "delivery_outcome": "delivered"}
        records = [
            dict(delivered, request_id=ids[1], delivery_outcome="interrupted"),
            dict(delivered, request_id=ids[0]),
            dict(delivered, request_id=ids[3], stream_terminal="response.incomplete"),
        ]
        with patch.object(monitor, "gateway_records", return_value={"status": "observed", "records": records}) as lookup:
            monitor.correlate_delivery(rows, "example.service", 100, 107)
        lookup.assert_called_once_with(sorted(ids), 99, 107, unit="example.service")
        self.assertEqual([r["status"] for r in rows], ["passed", "failed", "unverified", "failed"])
        self.assertTrue(all(r["client_ok"] for r in rows))
        self.assertEqual([r["ok"] for r in rows], [True, False, False, False])
        self.assertEqual(rows[1]["server_failure"], "server_delivery_interrupted")
        self.assertEqual(rows[2]["delivery_evidence"], "no_match")
        self.assertIsNone(rows[2]["failure"])
        self.assertEqual(rows[3]["failure"], "server_terminal_failure")

    def test_unknown_journal_preserves_explicit_client_failure_and_success(self):
        rows = [{"request_id": str(uuid.uuid4()), "ok": True, "failure": None},
                {"request_id": None, "ok": False, "failure": "timeout"}]
        with patch.object(monitor, "gateway_records", return_value={"status": "journal_unavailable"}):
            monitor.correlate_delivery(rows, "example.service", 100, 107)
        self.assertEqual(rows[0]["status"], "unverified")
        self.assertEqual(rows[0]["delivery_evidence"], "journal_unavailable")
        self.assertTrue(rows[0]["client_ok"])
        self.assertIsNone(rows[0]["failure"])
        self.assertEqual(rows[1]["delivery_evidence"], "no_request_id")
        self.assertEqual(rows[1]["status"], "failed")
        self.assertEqual(rows[1]["failure"], "timeout")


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
        unittest.main(module=None, argv=[sys.argv[0], "__main__", "intake_phone_test", "intake_incident_test", "intake_journal_test"])
    else:
        sys.exit(isolated_tests())
