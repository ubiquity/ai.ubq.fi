#!/usr/bin/env python3
"""Correlate a reported phone submission with retained Codex and gateway observations."""
import argparse
import contextlib
from datetime import datetime, timedelta, timezone
import json
from pathlib import Path
import re
import sqlite3
import subprocess
from uuid import UUID


UUID_PATTERN = r"[0-9a-f]{8}-[0-9a-f]{4}-[0-9a-f]{4}-[0-9a-f]{4}-[0-9a-f]{12}"
LIMIT = 128


def utc(value):
    try:
        stamp = datetime.fromisoformat(value.replace("Z", "+00:00"))
        if stamp.utcoffset() == timedelta(0):
            return int(stamp.timestamp())
    except (ValueError, OverflowError):
        pass
    raise argparse.ArgumentTypeError("use a UTC timestamp such as 2026-12-08T19:23:00Z")


def stamp(ts):
    return datetime.fromtimestamp(ts, timezone.utc).isoformat(timespec="seconds").replace("+00:00", "Z")


def source(path, table, columns, sql, args, project):
    if not path.exists():
        return {"status": "missing_database"}
    try:
        with contextlib.closing(sqlite3.connect(path.resolve().as_uri() + "?mode=ro", uri=True, timeout=1)) as db:
            db.execute("PRAGMA query_only=ON")
            available = {row[1] for row in db.execute(f"PRAGMA table_info({table})")}
            if not set(columns) <= available:
                return {"status": "unsupported_schema"}
            rows = db.execute(sql, args).fetchall()
    except (OSError, sqlite3.Error):
        return {"status": "unavailable"}
    records = [record for row in rows[:LIMIT] if (record := project(*row)) is not None]
    return {"status": "truncated" if len(rows) > LIMIT else ("observed" if records else "no_match"), "records": records}


def turn_records(path, thread, lo, hi):
    def project(turn, started, finished, state, user_item):
        if not isinstance(started, int) or not re.fullmatch(UUID_PATTERN, turn or "", re.I):
            return None
        return {"turn_id": turn.lower(), "started_utc": stamp(started), "started_in_window": started >= lo,
                "completed_utc": stamp(finished) if isinstance(finished, int) else None,
                "status": state if state in ("completed", "failed", "inProgress", "interrupted", "cancelled") else "other",
                "has_user_item": bool(user_item)}

    return source(path, "thread_turns", ("thread_id", "turn_id", "started_at", "completed_at", "status", "first_user_item_id"),
                  """SELECT turn_id, started_at, completed_at, status, first_user_item_id IS NOT NULL
                     FROM thread_turns WHERE thread_id=? AND started_at<=?
                     AND (completed_at IS NULL OR completed_at>=?) ORDER BY started_at DESC LIMIT ?""",
                  (thread, hi, lo, LIMIT + 1), project)


def http_records(path, thread, lo, hi, *, port=7999):
    if type(port) is not int or not 1 <= port <= 65535:
        return {"status": "invalid_port"}
    endpoint = f"http://127.0.0.1:{port}/v1/responses"

    def project(ts, message):
        if not isinstance(message, str) or endpoint not in message:
            return None

        def field(name, pattern):
            match = re.search(r"\b" + name + r"""["':\s=]{1,16}(""" + pattern + r")\b", message, re.I)
            return match[1].lower() if match else None

        status = field("status", r"[1-5]\d\d")
        return {"utc": stamp(ts), "turn_id": field("turn_id", UUID_PATTERN),
                "http_status": int(status) if status else None, "request_id": field("x-uos-request-id", UUID_PATTERN),
                "release_sha": field("x-uos-git-sha", r"[0-9a-f]{40}")}

    return source(path, "logs", ("ts", "target", "thread_id", "feedback_log_body"),
                  """SELECT ts, substr(feedback_log_body,1,65536) FROM logs
                     WHERE thread_id=? AND ts BETWEEN ? AND ? AND target='codex_http_client::client'
                     ORDER BY ts LIMIT ?""", (thread, lo, hi, LIMIT + 1), project)


def gateway_records(request_ids, lo, hi, *, unit="ai-ubq-fi.service"):
    """Read bounded, request-ID-matched terminal observations from the native gateway journal."""
    if type(lo) is not int or type(hi) is not int or lo < 0 or not 0 <= hi - lo <= 900:
        return {"status": "invalid_window"}
    if not isinstance(unit, str) or not re.fullmatch(r"[A-Za-z0-9_@.:-]{1,240}\.service", unit):
        return {"status": "invalid_unit"}
    ids = set()
    for i, request_id in enumerate(request_ids):
        if i >= LIMIT or not isinstance(request_id, str) or not re.fullmatch(UUID_PATTERN, request_id, re.I):
            return {"status": "invalid_request_ids"}
        ids.add(request_id.lower())
    if not ids:
        return {"status": "no_request_ids"}
    prefix = "[ai.ubq.fi] request_terminal "
    match = "^" + re.escape(prefix) + r'\{"request_id":"(' + "|".join(sorted(ids)) + ')"'
    try:
        result = subprocess.run(["journalctl", f"--unit={unit}", "--no-pager", "--quiet", "--output=cat",
                                 f"--since=@{lo}", f"--until=@{hi + 1}", f"--grep={match}", f"--lines={LIMIT + 1}"],
                                capture_output=True, timeout=8, check=False)
    except (OSError, subprocess.TimeoutExpired):
        return {"status": "journal_unavailable"}
    if result.returncode not in (0, 1) or result.stderr.strip():
        return {"status": "journal_unavailable"}
    records = []
    lines = result.stdout.splitlines()
    for line in lines[:LIMIT]:
        if not line.startswith(prefix.encode()):
            continue
        try:
            event = json.loads(line[len(prefix):])
        except (ValueError, UnicodeError):
            continue
        if not isinstance(event, dict) or not isinstance(event.get("request_id"), str) or event["request_id"] not in ids:
            continue
        status = event.get("status")
        terminal = event.get("stream_terminal_type")
        delivery = event.get("delivery_outcome")
        providers = event.get("attempted_providers")
        dispatched = type(event.get("first_provider_dispatch_ms")) in (int, float)
        attempted = None
        if dispatched or (isinstance(providers, list) and providers):
            attempted = True
        elif providers == [] and event.get("provider") == "gateway" and "first_provider_dispatch_ms" in event:
            attempted = False
        records.append({"request_id": event["request_id"], "http_status": status if type(status) is int and 100 <= status < 600 else None,
                        "stream_terminal": terminal if terminal in ("response.completed", "response.incomplete", "response.failed", "error") else None,
                        "delivery_outcome": delivery if delivery in ("delivered", "interrupted", "unobserved") else None,
                        "upstream_attempted": attempted})
    status = "truncated" if len(lines) > LIMIT else ("observed" if records else "no_match_in_readable_journal")
    return {"status": status, "records": records}


def main():
    parser = argparse.ArgumentParser(description=__doc__, epilog="A missing VPS record cannot establish whether a phone sent a request.")
    parser.add_argument("--thread", required=True, type=UUID, help="affected Codex thread UUID")
    parser.add_argument("--at", required=True, type=utc, help="phone observation time in UTC")
    parser.add_argument("--window-seconds", type=int, default=60, help="seconds on each side of the observation (1–300)")
    parser.add_argument("--codex-home", type=Path, default=Path.home() / ".codex", help="directory containing the Codex SQLite databases")
    args = parser.parse_args()
    if not 1 <= args.window_seconds <= 300:
        parser.error("--window-seconds must be between 1 and 300")
    lo, hi = args.at - args.window_seconds, args.at + args.window_seconds
    thread = str(args.thread)
    turns = turn_records(args.codex_home / "thread_history_1.sqlite", thread, lo, hi)
    http = http_records(args.codex_home / "logs_2.sqlite", thread, lo, hi)
    request_ids = [row["request_id"] for row in http.get("records", []) if row["request_id"]]
    print(json.dumps({"thread_id": thread, "window_start": stamp(lo), "window_end": stamp(hi),
                      "turns": turns, "http": http, "gateway": gateway_records(request_ids, lo, hi)}))


if __name__ == "__main__":
    main()
