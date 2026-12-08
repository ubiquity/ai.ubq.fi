#!/usr/bin/env python3
"""Watch gateway health and memory, inspect observations, or manually test inference."""

import argparse
import concurrent.futures
import contextlib
import datetime
import fcntl
import json
import os
from pathlib import Path
import signal
import sqlite3
import subprocess
import threading
import time
import tomllib
import uuid

from intake_metrics import sample
from intake_phone import gateway_records, utc as parse_utc
from intake_report import summarize
from intake_stream import run_burst


DEFAULT_STATE = Path.home() / ".local/state/ai-gateway-intake-monitor"
DB_NAME = "observations.sqlite3"
SCHEMA = """
CREATE TABLE IF NOT EXISTS campaign(start REAL NOT NULL, end REAL, config TEXT NOT NULL);
CREATE TABLE IF NOT EXISTS events(id INTEGER PRIMARY KEY, ts REAL NOT NULL, kind TEXT NOT NULL, run TEXT, data TEXT NOT NULL);
CREATE UNIQUE INDEX IF NOT EXISTS burst_start ON events(run) WHERE kind='start';
CREATE INDEX IF NOT EXISTS events_run ON events(run);
CREATE INDEX IF NOT EXISTS events_ts ON events(ts);
"""


def utc(seconds):
    return datetime.datetime.fromtimestamp(seconds, datetime.timezone.utc).isoformat(timespec="seconds")


def bounded_int(low, high):
    def validate(value):
        number = int(value)
        if not low <= number <= high:
            raise argparse.ArgumentTypeError(f"expected {low} through {high}")
        return number
    return validate


def parse_args():
    parser = argparse.ArgumentParser(description=__doc__)
    commands = parser.add_subparsers(dest="command", required=True)
    for name in ("watch", "burst", "report"):
        cmd = commands.add_parser(name)
        cmd.add_argument("--state-dir", type=Path, default=DEFAULT_STATE)
        if name == "report":
            cmd.add_argument("--at", type=parse_utc, help="show the observations available through this UTC timestamp")
            continue
        cmd.add_argument("--port", type=bounded_int(1, 65535), default=7999)
        cmd.add_argument("--unit", default="ai-ubq-fi.service")
        if name == "watch":
            cmd.add_argument("--days", type=bounded_int(1, 30), help="stop after this many days (default: keep sampling)")
            cmd.add_argument("--sample-seconds", type=bounded_int(30, 3600), default=300)
            continue
        cmd.add_argument("--model", default="claude-fable-5-2")
        cmd.add_argument("--concurrency", type=bounded_int(1, 4), default=3)
        cmd.add_argument("--timeout", type=bounded_int(1, 120), default=75, help="per-stream deadline in seconds")
        cmd.add_argument("--settle-seconds", type=bounded_int(0, 90), default=15)
        cmd.add_argument("--codex-config", type=Path, default=Path.home() / ".codex/config.toml")
    return parser.parse_args()


def open_database(state, read_only=False):
    path = state / DB_NAME
    if read_only:
        return sqlite3.connect(path.resolve().as_uri() + "?mode=ro", uri=True)
    state.mkdir(mode=0o700, parents=True, exist_ok=True)
    info = state.stat()
    if info.st_uid != os.getuid() or info.st_mode & 0o077:
        raise ValueError("--state-dir must be a private directory owned by this user")
    db = sqlite3.connect(path, isolation_level=None)
    db.executescript(SCHEMA)
    return db


@contextlib.contextmanager
def try_lock(state, name):
    with (state / name).open("a") as handle:
        try:
            fcntl.flock(handle, fcntl.LOCK_EX | fcntl.LOCK_NB)
        except BlockingIOError:
            yield False
        else:
            yield True


def add_event(db, kind, run, data):
    db.execute("INSERT INTO events(ts, kind, run, data) VALUES (?,?,?,?)",
               (time.time(), kind, run, json.dumps(data, separators=(",", ":"))))


def bearer_for(args):
    token = os.environ.get("INTAKE_GATEWAY_TOKEN")
    if not token:
        with args.codex_config.open("rb") as stream:
            profile = tomllib.load(stream)
        provider = profile["model_providers"][profile["model_provider"]]
        if provider["base_url"].rstrip("/") != f"http://127.0.0.1:{args.port}/v1":
            raise ValueError("credential origin mismatch")
        auth = provider["auth"]
        proc = subprocess.run([auth["command"], *auth.get("args", [])], stdout=subprocess.PIPE,
                              stderr=subprocess.DEVNULL, timeout=12, check=True)
        token = proc.stdout.decode("ascii").strip()
    if not token or not token.isascii() or not token.isprintable() or any(c.isspace() for c in token):
        raise ValueError("invalid credential output")
    return token


def take_sample(db, args, phase, run=None):
    reading = sample(args.port, args.unit)
    add_event(db, "sample", run, dict(reading, phase=phase))


def _server_failure(record):
    if record.get("delivery_outcome") == "interrupted":
        return "server_delivery_interrupted"
    if record.get("http_status") is not None and record["http_status"] != 200:
        return "server_http_error"
    if record.get("stream_terminal") in ("response.failed", "response.incomplete", "error"):
        return "server_terminal_failure"
    return None


def correlate_delivery(lanes, unit, started, finished):
    """Record terminal observations for all client lanes with one bounded journal read."""
    ids = [row["request_id"].lower() for row in lanes if row.get("request_id")]
    journal = gateway_records(sorted(set(ids)), int(started) - 1, int(finished), unit=unit) if ids else {}
    for lane in lanes:
        request_id = (lane.get("request_id") or "").lower()
        matches = [row for row in journal.get("records", []) if row.get("request_id") == request_id]
        # A duplicate request ID or contradictory terminal rows cannot verify a
        # success. Preserve any explicit failure even when the evidence conflicts.
        failure_row = next((row for row in matches if _server_failure(row)), None)
        terminal = failure_row or (matches[0] if matches else {})
        if not request_id:
            evidence = "no_request_id"
        elif ids.count(request_id) != 1 or any(row != terminal for row in matches):
            evidence = "ambiguous"
        elif journal.get("status") == "truncated":
            evidence = "truncated"
        elif terminal:
            evidence = "matched"
        elif journal.get("status") in ("observed", "no_match_in_readable_journal"):
            evidence = "no_match"
        else:
            evidence = "journal_unavailable"
        client_ok = lane["ok"]
        server_failure = _server_failure(terminal)
        outcome = terminal.get("delivery_outcome")
        http_status = terminal.get("http_status")
        stream_terminal = terminal.get("stream_terminal")
        if not client_ok or server_failure:
            status = "failed"
        elif evidence == "matched" and outcome == "delivered" and http_status == 200 and stream_terminal == "response.completed":
            status = "passed"
        else:
            status = "unverified"
        lane.update(status=status, ok=status == "passed", client_ok=client_ok,
                    delivery_evidence=evidence, delivery_outcome=outcome,
                    server_http_status=http_status, server_terminal=stream_terminal, server_failure=server_failure)
        if client_ok:
            lane["failure"] = server_failure


def burst(db, args, stop, run):
    # Commit the manual run ID before dispatch so interrupted runs remain visible.
    with try_lock(args.state_dir, "burst.lock") as acquired:
        if not acquired:
            return "busy"
        if db.execute("SELECT 1 FROM events WHERE run=? AND kind='start'", (run,)).fetchone():
            return "recorded"
        add_event(db, "start", run, {"concurrency": args.concurrency, "source": "manual", "model": args.model})
        take_sample(db, args, "before", run)
        result = {"error": None, "lanes": []}
        try:
            token = bearer_for(args)
        except (OSError, UnicodeError, KeyError, ValueError, TypeError, subprocess.SubprocessError):
            result["error"] = "credential_unavailable"
        else:
            dispatched_at = time.time()
            add_event(db, "dispatch", run, {"concurrency": args.concurrency})
            print(json.dumps({"time": utc(time.time()), "run": run, "sending": args.concurrency}), flush=True)
            with concurrent.futures.ThreadPoolExecutor(max_workers=1) as worker:
                pending = worker.submit(run_burst, args.port, args.model, token, run, args.concurrency, args.timeout)
                if not concurrent.futures.wait([pending], timeout=0.5).done:
                    take_sample(db, args, "during", run)
                result["lanes"] = pending.result()
                # Preserve the client observations even if the monitor is stopped
                # while waiting for terminal records. The finish row adds correlation.
                add_event(db, "client_finish", run, {"lanes": result["lanes"]})
        after = time.monotonic()
        take_sample(db, args, "after", run)
        # Allow the gateway's terminal logger to drain, including for a manual
        # burst with no requested post-burst resource settling interval.
        journal_grace = 2 if any(lane.get("request_id") for lane in result["lanes"]) else 0
        delay = max(0, after + max(args.settle_seconds, journal_grace) - time.monotonic())
        if not stop.wait(delay):
            take_sample(db, args, "settled", run)
        if result["lanes"]:
            correlate_delivery(result["lanes"], args.unit, dispatched_at, time.time())
        states = {lane["status"] for lane in result["lanes"]}
        outcome = "failed" if not states or "failed" in states else ("unverified" if "unverified" in states else "passed")
        result["status"] = outcome
        add_event(db, "finish", run, result)
        print(json.dumps({"time": utc(time.time()), "run": run, "outcome": outcome, **result}), flush=True)
        return outcome


def campaign(db, args, now):
    settings = {"mode": "passive", "port": args.port, "unit": args.unit,
                "days": args.days, "sample_seconds": args.sample_seconds}
    with db:
        db.execute("BEGIN IMMEDIATE")
        # The first monitor required an end date. Allow NULL for continuous sampling.
        if any(col[1] == "end" and col[3] for col in db.execute("PRAGMA table_info(campaign)")):
            db.execute("CREATE TABLE campaign_next(start REAL NOT NULL, end REAL, config TEXT NOT NULL)")
            db.execute("INSERT INTO campaign_next SELECT start,end,config FROM campaign")
            db.execute("DROP TABLE campaign")
            db.execute("ALTER TABLE campaign_next RENAME TO campaign")
        row = db.execute("SELECT start,end,config FROM campaign").fetchone()
        if row is None:
            end = None if args.days is None else now + args.days * 86400
            db.execute("INSERT INTO campaign VALUES (?,?,?)", (now, end, json.dumps(settings)))
            return now, end
        start, end, raw = row
        prior = json.loads(raw)
        if prior == settings:
            return start, end
        if ("burst_hours" not in prior or any(prior.get(k) != settings[k] for k in ("port", "unit", "sample_seconds"))
                or (args.days is not None and args.days != prior.get("days"))):
            raise ValueError("watch settings differ from the recorded campaign; select a new state directory")
        add_event(db, "watch_upgraded", None, {"mode": "passive", "previous_config": prior, "previous_end": end})
        end = None if args.days is None else end
        db.execute("UPDATE campaign SET end=?,config=?", (end, json.dumps(settings)))
        return start, end


def watch(db, args, stop):
    with try_lock(args.state_dir, "watch.lock") as acquired:
        if not acquired:
            raise ValueError("a watcher already owns this state directory")
        start, end = campaign(db, args, time.time())
        until = f" until {utc(end)}" if end is not None else ""
        print(f"Passive telemetry since {utc(start)}{until}", flush=True)
        while not stop.is_set():
            if end is not None and time.time() >= end:
                return
            take_sample(db, args, "idle")
            elapsed = max(0, time.time() - start)
            next_tick = start + (int(elapsed // args.sample_seconds) + 1) * args.sample_seconds
            if end is not None:
                next_tick = min(next_tick, end)
            stop.wait(max(0, next_tick - time.time()))


def main():
    args = parse_args()
    os.umask(0o077)
    if args.command == "report":
        if not (args.state_dir / DB_NAME).is_file():
            raise SystemExit("No observations database in the selected state directory")
        with contextlib.closing(open_database(args.state_dir, read_only=True)) as db:
            print(json.dumps(summarize(db, args.at if args.at is not None else time.time()), indent=2))
        return 0
    stop = threading.Event()
    signal.signal(signal.SIGTERM, lambda *_: stop.set())
    signal.signal(signal.SIGINT, lambda *_: stop.set())
    with contextlib.closing(open_database(args.state_dir)) as db:
        if args.command == "watch":
            watch(db, args, stop)
            return 0
        outcome = burst(db, args, stop, str(uuid.uuid4()))
        if outcome == "busy":
            print("Another burst is already running in this state directory.")
        return 0 if outcome == "passed" else 1


if __name__ == "__main__":
    try:
        raise SystemExit(main())
    except (ValueError, OSError, sqlite3.Error) as exc:
        raise SystemExit(str(exc))
