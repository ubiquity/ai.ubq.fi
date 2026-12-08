#!/usr/bin/env python3
"""Record a bounded live gateway soak. Use report to inspect the private database."""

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
from intake_phone import utc as parse_utc
from intake_report import summarize
from intake_stream import run_burst


DEFAULT_STATE = Path.home() / ".local/state/ai-gateway-intake-monitor"
DB_NAME = "observations.sqlite3"
SCHEMA = """
CREATE TABLE IF NOT EXISTS campaign(start REAL NOT NULL, end REAL NOT NULL, config TEXT NOT NULL);
CREATE TABLE IF NOT EXISTS events(id INTEGER PRIMARY KEY, ts REAL NOT NULL, kind TEXT NOT NULL, run TEXT, data TEXT NOT NULL);
CREATE UNIQUE INDEX IF NOT EXISTS burst_start ON events(run) WHERE kind='start';
CREATE INDEX IF NOT EXISTS events_run ON events(run);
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
        cmd.add_argument("--model", default="claude-fable-5-2")
        cmd.add_argument("--unit", default="ai-ubq-fi.service")
        cmd.add_argument("--concurrency", type=bounded_int(1, 4), default=3)
        cmd.add_argument("--timeout", type=bounded_int(1, 120), default=75, help="per-stream deadline in seconds")
        cmd.add_argument("--settle-seconds", type=bounded_int(0, 90), default=15)
        cmd.add_argument("--codex-config", type=Path, default=Path.home() / ".codex/config.toml")
        if name == "watch":
            cmd.add_argument("--days", type=bounded_int(1, 30), default=7)
            cmd.add_argument("--burst-hours", type=bounded_int(1, 24), default=6)
            cmd.add_argument("--sample-seconds", type=bounded_int(30, 3600), default=300)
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


def burst(db, args, stop, run, source):
    # The start row is committed before any network request. A killed probe leaves
    # an observable unfinished burst and cannot replay the same scheduled slot.
    with try_lock(args.state_dir, "burst.lock") as acquired:
        if not acquired:
            return "busy"
        if db.execute("SELECT 1 FROM events WHERE run=? AND kind='start'", (run,)).fetchone():
            return "recorded"
        add_event(db, "start", run, {"concurrency": args.concurrency, "source": source, "model": args.model})
        take_sample(db, args, "before", run)
        result = {"error": None, "lanes": []}
        try:
            token = bearer_for(args)
        except (OSError, UnicodeError, KeyError, ValueError, TypeError, subprocess.SubprocessError):
            result["error"] = "credential_unavailable"
        else:
            add_event(db, "dispatch", run, {"concurrency": args.concurrency})
            print(json.dumps({"time": utc(time.time()), "run": run, "sending": args.concurrency}), flush=True)
            with concurrent.futures.ThreadPoolExecutor(max_workers=1) as worker:
                pending = worker.submit(run_burst, args.port, args.model, token, run, args.concurrency, args.timeout)
                if not concurrent.futures.wait([pending], timeout=0.5).done:
                    take_sample(db, args, "during", run)
                result["lanes"] = pending.result()
        add_event(db, "finish", run, result)
        take_sample(db, args, "after", run)
        if not stop.wait(args.settle_seconds):
            take_sample(db, args, "settled", run)
        outcome = "passed" if result["lanes"] and all(lane["ok"] for lane in result["lanes"]) else "failed"
        print(json.dumps({"time": utc(time.time()), "run": run, "outcome": outcome, **result}), flush=True)
        return outcome


def campaign(db, args, now):
    settings = {field: getattr(args, field) for field in (
        "port", "unit", "model", "days", "burst_hours", "sample_seconds", "concurrency", "timeout", "settle_seconds")}
    row = db.execute("SELECT start,end,config FROM campaign").fetchone()
    if row:
        if json.loads(row[2]) != settings:
            raise ValueError("watch settings differ from the recorded campaign; select a new state directory")
        return row[:2]
    end = now + args.days * 86400
    db.execute("INSERT INTO campaign VALUES (?,?,?)", (now, end, json.dumps(settings)))
    return now, end


def watch(db, args, stop):
    with try_lock(args.state_dir, "watch.lock") as acquired:
        if not acquired:
            raise ValueError("a watcher already owns this state directory")
        start, end = campaign(db, args, time.time())
        print(f"Campaign: {utc(start)} to {utc(end)}", flush=True)
        while not stop.is_set():
            now = time.time()
            if now >= end:
                return
            take_sample(db, args, "idle")
            slot = max(0, int((now - start) // (args.burst_hours * 3600)))
            run = str(uuid.uuid5(uuid.NAMESPACE_OID, f"intake:{start}:{slot}"))
            burst(db, args, stop, run, "scheduled")
            # Skip missed samples and bursts following downtime. Anchor intervals
            # to the original campaign so restarts cannot increase the budget.
            elapsed = max(0, time.time() - start)
            next_tick = start + (int(elapsed // args.sample_seconds) + 1) * args.sample_seconds
            stop.wait(max(0, min(next_tick, end) - time.time()))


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
        outcome = burst(db, args, stop, str(uuid.uuid4()), "manual")
        if outcome == "busy":
            print("Another burst is already running in this state directory.")
        return 0 if outcome == "passed" else 1


if __name__ == "__main__":
    try:
        raise SystemExit(main())
    except (ValueError, OSError, sqlite3.Error) as exc:
        raise SystemExit(str(exc))
