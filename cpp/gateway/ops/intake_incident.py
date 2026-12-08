#!/usr/bin/env python3
"""Show recorded gateway and optional Codex thread evidence around a UTC incident."""
import argparse
import contextlib
from datetime import datetime, timedelta, timezone
import json
from pathlib import Path
import re
import sqlite3
import time
from uuid import UUID

import intake_journal
import intake_phone
from intake_report import METRICS, REQUEST_ID, _count, _decode, _lane_result, _object


EVENT_LIMIT = 512
DEFAULT_UNIT = "ai-ubq-fi.service"
PHONE_PORT = 7999
SAMPLE_FIELDS = {
    **METRICS,
    "process": (*METRICS["process"], "pid", "start_ticks", "uptime_seconds"),
    "cgroup": (*METRICS["cgroup"], "oom", "oom_kill"),
    "health": (*METRICS["health"], "http_status", "anonymous_bytes"),
    "service": ("restarts", "main_pid"),
    "host": ("mem_available_bytes", "swap_total_bytes", "swap_free_bytes"),
}
LANE_FAILURES = ("timeout", "transport_error", "invalid_stream", "upstream_error", "incomplete",
                 "missing_completion", "marker_mismatch", "http_error", "wrong_upstream", "invalid_identity",
                 "server_delivery_interrupted", "server_http_error", "server_terminal_failure")
ERROR_CODES = ("claude_code_request_invalid", "claude_code_upstream_unreachable", "claude_code_credential_missing",
               "invalid_request_error", "invalid_api_key", "rate_limit_error", "context_length_exceeded")


def parse_time(value):
    try:
        instant = datetime.fromisoformat(value.replace("Z", "+00:00"))
        if instant.utcoffset() == timedelta(0):
            return instant.timestamp()
    except (ValueError, OverflowError):
        pass
    raise argparse.ArgumentTypeError("supply a UTC time such as 2026-12-08T19:23:00Z")


def timestamp(seconds):
    return datetime.fromtimestamp(seconds, timezone.utc).isoformat().replace("+00:00", "Z")


def uuid_string(value):
    return value if isinstance(value, str) and REQUEST_ID.fullmatch(value) else None


def sample_record(ts, raw, at):
    data = _decode(raw)
    record = {"utc": timestamp(ts), "offset_seconds": round(ts - at, 3),
              "phase": data.get("phase") if data.get("phase") in ("idle", "before", "during", "after", "settled") else None,
              "process_sample_stable": data.get("process_sample_stable") if type(data.get("process_sample_stable")) is bool else None}
    for group, fields in SAMPLE_FIELDS.items():
        source = _object(data.get(group))
        record[group] = {key: _count(source.get(key)) for key in fields}
    health, proc, service = (_object(data.get(key)) for key in ("health", "process", "service"))
    sha = health.get("git_sha")
    record["health"]["git_sha"] = sha if isinstance(sha, str) and re.fullmatch("[0-9a-f]{40}", sha) else None
    record["health"]["available"] = health.get("status") == "available" if health.get("status") else None
    record["process"]["boot_id"] = uuid_string(proc.get("boot_id"))
    record["service"]["active_state"] = service.get("active_state") if service.get("active_state") in (
        "active", "inactive", "failed", "reloading", "activating", "deactivating", "maintenance") else None
    return record


def burst_event(ts, kind, run, raw):
    data = _decode(raw)
    record = {"utc": timestamp(ts), "kind": kind, "run": run}
    if kind == "start":
        record["source"] = data.get("source") if data.get("source") in ("manual", "scheduled") else None
    if kind in ("start", "dispatch"):
        record["concurrency"] = _count(data.get("concurrency"))
    if kind in ("client_finish", "finish"):
        record["status"] = data.get("status") if data.get("status") in ("passed", "failed", "unverified") else None
        record["credential_unavailable"] = data.get("error") == "credential_unavailable"
        record["lanes"] = []
        rows = data.get("lanes")
        for row in rows[:4] if isinstance(rows, list) else []:
            if not isinstance(row, dict) or row.get("scenario") not in ("fresh", "mixed_history"):
                continue
            lane = _lane_result(row)
            for key, allowed in (("failure", LANE_FAILURES), ("error_code", ERROR_CODES)):
                if lane[key] and lane[key] not in allowed:
                    lane[key] = "unclassified"
            record["lanes"].append(lane)
    return record


def monitor_evidence(db, at, lo, hi, now):
    # Start one read snapshot so edges, samples and burst finishes agree while the watcher appends.
    db.execute("BEGIN")
    tables = {"events": {"id", "ts", "kind", "run", "data"}, "campaign": {"start", "end", "config"}}
    for table, columns in tables.items():
        if not columns <= {r[1] for r in db.execute(f"PRAGMA table_info({table})")}:
            return {"status": "unsupported_schema"}
    # The nearest stored campaign supplies a tentative target outside its own interval.
    campaign = db.execute("""SELECT start,end,config FROM campaign
                             ORDER BY CASE WHEN start>? THEN start-? WHEN end<? THEN ?-end ELSE 0 END,
                             start DESC LIMIT 1""", (at, at, at, at)).fetchone()
    config = _decode(campaign[2]) if campaign else {}
    overlaps = campaign and campaign[0] <= hi and (campaign[1] is None or campaign[1] >= lo)
    period = _count(config.get("sample_seconds")) if overlaps else None
    rows = db.execute("""SELECT ts,kind,run,data FROM events WHERE ts BETWEEN ? AND ?
                         ORDER BY ts,id LIMIT ?""", (lo, hi, EVENT_LIMIT + 1)).fetchall()
    times = []
    samples = []
    runs = set()
    for ts, kind, run, raw in rows[:EVENT_LIMIT]:
        if uuid_string(run):
            runs.add(run)
        if kind == "sample":
            times.append(ts)
            record = sample_record(ts, raw, at)
            record["run"] = uuid_string(run)
            samples.append(record)
    bursts = []
    clipped = len(rows) > EVENT_LIMIT
    if runs:
        params = ",".join("?" * len(runs))
        query = f"""SELECT ts,kind,run,data FROM events WHERE run IN ({params})
                    AND kind IN ('start','dispatch','client_finish','finish') ORDER BY ts,id LIMIT ?"""
        burst_rows = db.execute(query, (*sorted(runs), EVENT_LIMIT + 1)).fetchall()
        bursts = [burst_event(*row) for row in burst_rows[:EVENT_LIMIT]]
        clipped |= len(burst_rows) > EVENT_LIMIT

    def edge(condition, order, args):
        row = db.execute(f"SELECT ts,data FROM events WHERE kind='sample' {condition} ORDER BY ts {order},id {order} LIMIT 1",
                         args).fetchone()
        return sample_record(*row, at) if row else None

    before = edge("AND ts<=?", "DESC", (at,))
    after = edge("AND ts>?", "ASC", (at,))
    latest = db.execute("SELECT MAX(ts) FROM events WHERE kind='sample'").fetchone()[0]
    at_campaign = bool(campaign and campaign[0] <= at and (campaign[1] is None or at <= campaign[1]))
    unit = config.get("unit", DEFAULT_UNIT)
    port = config.get("port", PHONE_PORT)
    coverage = {"campaign_at_incident": at_campaign,
                "target_source": ("campaign_at_incident" if at_campaign else "nearest_campaign_unconfirmed")
                if campaign else "production_default",
                "gateway_unit": unit if isinstance(unit, str) and re.fullmatch(r"[A-Za-z0-9_@.:-]{1,240}\.service", unit) else None,
                "gateway_port": port if type(port) is int and 1 <= port <= 65535 else None,
                "expected_sample_interval_seconds": period,
                "samples_in_window": len(times), "latest_recorded_sample_utc": timestamp(latest) if latest is not None else None,
                "latest_sample_offset_seconds": round(latest - at, 3) if latest is not None else None,
                "gap_check_start_utc": None, "gap_check_end_utc": None, "gaps_over_two_intervals": None}
    if campaign and period and not clipped:
        start = max(lo, campaign[0])
        end = min(hi, now, campaign[1] if campaign[1] is not None else hi)
        if start <= end:
            coverage.update(gap_check_start_utc=timestamp(start), gap_check_end_utc=timestamp(end))
            bounds = [start, *(t for t in times if start <= t <= end), end]
            coverage["gaps_over_two_intervals"] = [
                {"from_utc": timestamp(a), "to_utc": timestamp(b), "seconds": round(b - a, 3)}
                for a, b in zip(bounds, bounds[1:]) if b - a > 2 * period]
    return {"status": "truncated" if clipped else ("observed" if rows else "no_events_in_window"),
            "coverage": coverage, "sample_at_or_before_incident": before, "sample_after_incident": after,
            "samples": samples, "related_burst_events": bursts}


def report(state_dir, at, minutes, thread=None, codex_home=None):
    width = minutes * 60
    lo, hi = at - width, at + width
    now = time.time()
    path = state_dir / "observations.sqlite3"
    if not path.is_file():
        monitor = {"status": "missing_database"}
    else:
        try:
            with contextlib.closing(sqlite3.connect(path.resolve().as_uri() + "?mode=ro", uri=True, timeout=2)) as db:
                db.execute("PRAGMA query_only=ON")
                monitor = monitor_evidence(db, at, lo, hi, now)
        except (OSError, sqlite3.Error):
            monitor = {"status": "database_unavailable"}
    coverage = monitor.get("coverage", {})
    unit = coverage.get("gateway_unit", DEFAULT_UNIT)
    port = coverage.get("gateway_port", PHONE_PORT)
    result = {"incident_utc": timestamp(at), "window_start_utc": timestamp(lo), "window_end_utc": timestamp(hi),
              "window_extends_into_future": hi > now,
              "gateway_unit": unit, "gateway_loopback_port": port,
              "target_source": coverage.get("target_source", "production_default"), "monitor": monitor,
              "gateway_shared_traffic": intake_journal.terminal_summary(int(lo), int(hi), unit=unit)}
    if thread:
        # Codex and the gateway journal index these records in whole Unix seconds.
        if codex_home is None:
            codex_home = Path.home() / ".codex"
        seconds = min(width, 300)
        a, b = int(at) - seconds, int(at) + seconds
        http = intake_phone.http_records(codex_home / "logs_2.sqlite", thread, a, b, port=port)
        ids = [row["request_id"] for row in http.get("records", []) if row["request_id"]]
        result["phone"] = {"thread_id": thread, "http_loopback_port": port,
                           "window_start_utc": timestamp(a), "window_end_utc": timestamp(b),
                           "turns": intake_phone.turn_records(codex_home / "thread_history_1.sqlite", thread, a, b),
                           "http": http, "gateway": intake_phone.gateway_records(ids, a, b, unit=unit)}
    return result


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--at", type=parse_time, required=True, help="incident timestamp in UTC")
    parser.add_argument("--window-minutes", type=int, default=10, help="minutes on each side, 1–60 (default 10)")
    parser.add_argument("--state-dir", type=Path, default=Path.home() / ".local/state/ai-gateway-intake-monitor")
    parser.add_argument("--thread", type=UUID, help="include Codex thread observations for up to five minutes on each side")
    parser.add_argument("--codex-home", type=Path, default=Path.home() / ".codex")
    args = parser.parse_args()
    if not 1 <= args.window_minutes <= 60:
        parser.error("--window-minutes must be between 1 and 60")
    print(json.dumps(report(args.state_dir, args.at, args.window_minutes, str(args.thread) if args.thread else None, args.codex_home)))


if __name__ == "__main__":
    main()
