"""Summarize one intake campaign using its local, content-free SQLite observations."""
from collections import Counter, deque
from datetime import datetime, timezone
import heapq
import json
import re


RECENT_LIMIT = 16
FINISH_GRACE_SECONDS = 600
REQUEST_ID = re.compile(r"[0-9a-fA-F]{8}(?:-[0-9a-fA-F]{4}){3}-[0-9a-fA-F]{12}")
METRICS = {
    "process": ("rss_bytes", "anonymous_bytes", "swap_bytes", "fd_count"),
    "health": ("resident_bytes", "allocator_in_use_bytes", "pending_promises", "timers"),
    "cgroup": ("current_bytes", "peak_bytes"),
}


def _utc(ts):
    return datetime.fromtimestamp(ts, timezone.utc).isoformat(timespec="seconds")


def _lane_result(row):
    result = {k: _count(row.get(k)) for k in ("lane", "http_status", "headers_ms", "first_event_ms", "total_ms")}
    result.update({k: row.get(k) is True for k in ("ok", "completed", "marker_match")})
    result["scenario"] = row["scenario"]
    result["failure"] = _category(row.get("failure")) if row.get("failure") else None
    result["error_code"] = _category(row["error_code"]) if row.get("error_code") else None
    req = row.get("request_id")
    sha = row.get("git_sha")
    result["request_id"] = req if isinstance(req, str) and REQUEST_ID.fullmatch(req) else None
    result["git_sha"] = sha if isinstance(sha, str) and re.fullmatch("[0-9a-f]{40}", sha) else None
    result["upstream"] = row.get("upstream") if row.get("upstream") in ("claude_code", "other") else None
    return result


def _object(value):
    return value if isinstance(value, dict) else {}


def _decode(raw):
    try:
        return _object(json.loads(raw))
    except (ValueError, TypeError, RecursionError):
        return {}


def _count(value):
    return value if type(value) is int and value >= 0 else None


def _category(value):
    # The writer supplies exception classes and fixed failure categories.
    return value if isinstance(value, str) and re.fullmatch("[A-Za-z_]{1,48}", value) else "unclassified"


def _scenario_counts():
    return dict(expected=0, observed=0, accepted=0, completed=0, marker_match=0, passed=0, failed=0)


def _identity(sample):
    proc = _object(sample.get("process"))
    sha = _object(sample.get("health")).get("git_sha")
    if sample.get("process_sample_stable") is not True or not isinstance(sha, str) or not sha:
        return None
    identity = {"boot_id": proc.get("boot_id"), "pid": _count(proc.get("pid")),
                "start_ticks": _count(proc.get("start_ticks")), "git_sha": sha}
    return identity if all(identity.values()) else None


def _trend_sample(trend, sample, ts):
    if sample.get("phase") not in ("idle", "settled"):
        return
    trend["samples"] += 1
    if trend["first_ts"] is None:
        trend["first_ts"] = ts
    trend["latest_ts"] = ts
    for group, fields in METRICS.items():
        for field in fields:
            value = _count(_object(sample.get(group)).get(field))
            if value is None:
                continue
            name = group + "." + field
            values = trend["metrics"].setdefault(name, dict(first=value, peak=value, first_ts=ts, observations=0))
            values.update(latest=value, peak=max(values["peak"], value), delta=value - values["first"],
                          latest_ts=ts, observations=values["observations"] + 1)


def _sample_reasons(sample, prior_counters):
    health = _object(sample.get("health"))
    svc = _object(sample.get("service"))
    group = _object(sample.get("cgroup"))
    reasons = []
    if svc.get("active_state") != "active":
        reasons.append("service_inactive" if svc.get("active_state") else "service_state_unknown")
    if health.get("http_status") != 200 or health.get("status") != "available":
        reasons.append("health_unavailable")
    if sample.get("process_sample_stable") is not True:
        reasons.append("process_sample_unstable")
    for name, value in (("oom", group.get("oom")), ("oom_kill", group.get("oom_kill")), ("restarts", svc.get("restarts"))):
        value = _count(value)
        if value is not None:
            if value > prior_counters.get(name, 0):
                reasons.append(name)
            prior_counters[name] = value
    return reasons


def summarize(connection, now):
    """Report persisted events through Unix time `now`. Reading never changes the campaign."""
    campaign = connection.execute("SELECT start, end, config FROM campaign ORDER BY start DESC LIMIT 1").fetchone()
    bursts = dict(total=0, manual=0, scheduled=0, finished=0, partial=0, missing_finish=0, in_flight=0, late_finishes=0)
    scenarios = {name: _scenario_counts() for name in ("fresh", "mixed_history")}
    errors = Counter()
    recent_errors = []
    error_sequence = 0
    abnormal = deque(maxlen=RECENT_LIMIT)
    result = {"as_of": now, "as_of_utc": _utc(now), "last_burst": None, "campaign": {"status": "not_configured"}, "bursts": bursts, "scenarios": scenarios,
              "error_counts": errors, "recent_errors": [], "latest_sample": None, "abnormal_sample_count": 0,
              "recent_abnormal_samples": [], "memory_trend": None}
    if campaign is not None:
        start, end, config = campaign
        result["campaign"] = {"start": start, "start_utc": _utc(start), "end": end, "end_utc": _utc(end), "config": _decode(config),
                              "status": "scheduled" if now < start else ("active" if now < end else "ended")}
    result["observation_scope"] = "all observations in the state directory through as_of"

    def error(ts, category, run, detail=None):
        nonlocal error_sequence
        errors[category] += 1
        issue = {"ts": ts, "utc": _utc(ts), "category": category, "run": run}
        if detail is not None:
            issue.update(detail)
        # Missing finishes are identified after the scan and can be older than other errors.
        error_sequence += 1
        heapq.heappush(recent_errors, (ts, error_sequence, issue))
        if len(recent_errors) > RECENT_LIMIT:
            heapq.heappop(recent_errors)

    pending = {}
    trend = None
    counters = {}
    events = connection.execute("SELECT ts, kind, run, data FROM events WHERE ts <= ? ORDER BY ts, id", (now,))
    for ts, kind, run, raw in events:
        data = _decode(raw)
        if kind == "start":
            concurrency = _count(data.get("concurrency"))
            if concurrency not in (1, 2, 3, 4) or not isinstance(run, str) or run in pending:
                error(ts, "invalid_burst_start", run)
                continue
            pending[run] = (ts, concurrency)
            result["last_burst"] = {"run": run, "started_utc": _utc(ts), "concurrency": concurrency,
                                    "source": data.get("source"), "model": data.get("model"), "lanes": [],
                                    "status": "in_flight"}
            bursts["total"] += 1
            if data.get("source") in ("scheduled", "manual"):
                bursts[data["source"]] += 1
            scenarios["fresh"]["expected"] += (concurrency + 1) // 2
            scenarios["mixed_history"]["expected"] += concurrency // 2
        elif kind == "finish" and run in pending:
            started, concurrency = pending.pop(run)
            bursts["finished"] += 1
            if ts - started > FINISH_GRACE_SECONDS:
                bursts["late_finishes"] += 1
            if data.get("error"):
                error(ts, _category(data["error"]), run)
            seen = set()
            lanes = []
            rows = data.get("lanes")
            for row in rows if isinstance(rows, list) else []:
                row = _object(row)
                lane = _count(row.get("lane"))
                if lane is None or lane >= concurrency or lane in seen:
                    error(ts, "invalid_lane", run)
                    continue
                name = "mixed_history" if lane % 2 else "fresh"
                if row.get("scenario") != name:
                    error(ts, "invalid_lane_scenario", run)
                    continue
                seen.add(lane)
                detail = _lane_result(row)
                lanes.append(detail)
                counts = scenarios[name]
                counts["observed"] += 1
                counts["accepted"] += row.get("http_status") == 200
                counts["completed"] += row.get("completed") is True
                counts["marker_match"] += row.get("marker_match") is True
                if row.get("ok") is True:
                    counts["passed"] += 1
                else:
                    counts["failed"] += 1
                    error(ts, _category(row.get("failure")), run, detail)
            if len(seen) != concurrency:
                bursts["partial"] += 1
                error(ts, "missing_lanes", run)
            if result["last_burst"]["run"] == run:
                if len(seen) < concurrency:
                    status = "partial"
                else:
                    status = "passed" if not data.get("error") and all(lane["ok"] for lane in lanes) else "failed"
                result["last_burst"].update(finished_utc=_utc(ts), status=status, lanes=lanes,
                                            error=_category(data["error"]) if data.get("error") else None)
        elif kind == "finish":
            error(ts, "finish_without_pending_start", run)
        elif kind == "sample":
            result["latest_sample"] = {**data, "ts": ts, "utc": _utc(ts)}
            identity = _identity(data)
            if identity is not None:
                if trend is None or identity != trend["identity"]:
                    trend = {"identity": identity, "samples": 0, "first_ts": None, "latest_ts": None, "metrics": {}}
                    counters = {}
                _trend_sample(trend, data, ts)
            reasons = _sample_reasons(data, counters)
            if reasons:
                result["abnormal_sample_count"] += 1
                abnormal.append({"ts": ts, "utc": _utc(ts), "phase": data.get("phase"), "reasons": reasons})

    for run, (started, _) in pending.items():
        if now - started > FINISH_GRACE_SECONDS:
            bursts["missing_finish"] += 1
            error(started + FINISH_GRACE_SECONDS, "missing_finish", run)
            if result["last_burst"]["run"] == run:
                result["last_burst"]["status"] = "missing_finish"
        else:
            bursts["in_flight"] += 1
    result.update(memory_trend=trend, recent_abnormal_samples=list(reversed(abnormal)),
                  recent_errors=[entry[2] for entry in sorted(recent_errors, reverse=True)])
    latest = result["latest_sample"]
    if latest is not None:
        latest["age_seconds"] = round(now - latest["ts"])
    if campaign and result["campaign"]["status"] == "active":
        period = result["campaign"]["config"].get("sample_seconds", 300)
        result["campaign"]["samples_overdue"] = latest is None or latest["age_seconds"] > 2 * period
    return result
