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


def _allowed(value, values, default=None):
    return value if value in values else default


def _lane_result(row):
    result = {k: _count(row.get(k)) for k in ("lane", "http_status", "headers_ms", "first_event_ms", "total_ms")}
    result.update({k: row.get(k) is True for k in ("completed", "marker_match")})
    result["scenario"] = row["scenario"]
    result["failure"] = _category(row.get("failure")) if row.get("failure") else None
    result["error_code"] = _category(row["error_code"]) if row.get("error_code") else None
    req = row.get("request_id")
    sha = row.get("git_sha")
    result["request_id"] = req if isinstance(req, str) and REQUEST_ID.fullmatch(req) else None
    result["git_sha"] = sha if isinstance(sha, str) and re.fullmatch("[0-9a-f]{40}", sha) else None
    result["upstream"] = row.get("upstream") if row.get("upstream") in ("claude_code", "other") else None
    result["client_ok"] = row.get("client_ok", row.get("ok")) is True
    evidence = _allowed(row.get("delivery_evidence"), ("matched", "no_request_id", "no_match", "journal_unavailable",
                                                        "truncated", "ambiguous"), "not_recorded")
    result["delivery_evidence"] = evidence
    server = row if evidence in ("matched", "ambiguous") else {}
    outcome = _allowed(server.get("delivery_outcome"), ("delivered", "interrupted", "unobserved"))
    terminal = _allowed(server.get("server_terminal"), ("response.completed", "response.incomplete", "response.failed", "error"))
    status = _count(server.get("server_http_status"))
    status = status if status is not None and 100 <= status <= 599 else None
    failure = _allowed(server.get("server_failure"),
                       ("server_delivery_interrupted", "server_http_error", "server_terminal_failure"))
    result.update(delivery_outcome=outcome, server_terminal=terminal, server_http_status=status, server_failure=failure)
    recorded = _allowed(row.get("status"), ("passed", "failed", "unverified"))
    if recorded == "failed" or not result["client_ok"] or failure:
        verification = "failed"
    elif recorded != "unverified" and evidence == "matched" and outcome == "delivered" and status == 200 and terminal == "response.completed":
        verification = "passed"
    else:
        verification = "unverified"
    result.update(status=verification, ok=verification == "passed")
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
    return dict(expected=0, observed=0, accepted=0, completed=0, marker_match=0, client_passed=0,
                server_delivered=0, server_interrupted=0, server_unobserved=0, delivery_unknown=0,
                passed=0, failed=0, unverified=0)


def _process_identity(sample):
    proc = _object(sample.get("process"))
    if sample.get("process_sample_stable") is not True:
        return None
    identity = {"boot_id": proc.get("boot_id"), "pid": _count(proc.get("pid")),
                "start_ticks": _count(proc.get("start_ticks"))}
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
    # A PID transition during sampling makes cumulative counters ambiguous.
    # Preserve the previous stable baseline until its identity can be checked.
    if prior_counters is None:
        return reasons
    for name, value in (("oom", group.get("oom")), ("oom_kill", group.get("oom_kill")), ("restarts", svc.get("restarts"))):
        value = _count(value)
        if value is not None:
            if name in prior_counters and value > prior_counters[name]:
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
        config = _decode(config)
        # Upgrades edit the single campaign row in place. The first subsequent
        # change carries the settings that applied at the requested snapshot.
        upgrade = connection.execute(
            "SELECT data FROM events WHERE kind='watch_upgraded' AND ts>=? AND ts>? ORDER BY ts,id LIMIT 1",
            (start, now),
        ).fetchone()
        if upgrade:
            prior = _decode(upgrade[0])
            previous_config = prior.get("previous_config")
            if isinstance(previous_config, str):
                previous_config = _decode(previous_config)
            if isinstance(previous_config, dict) and "previous_end" in prior:
                config, end = previous_config, prior["previous_end"]
        passive = config.get("mode") == "passive" or end is None
        result["campaign"] = {"start": start, "start_utc": _utc(start), "end": end, "end_utc": _utc(end) if end is not None else None,
                              "config": config, "mode": "passive" if passive else "scheduled_bursts",
                              "inference": "manual_only" if passive else "scheduled_and_manual",
                              "status": "scheduled" if now < start else ("active" if end is None or now < end else "ended")}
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
    last_process = None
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
                                    "source": data.get("source"), "model": data.get("model"), "lanes": [], "lanes_finalized": False,
                                    "status": "in_flight"}
            bursts["total"] += 1
            if data.get("source") in ("scheduled", "manual"):
                bursts[data["source"]] += 1
            scenarios["fresh"]["expected"] += (concurrency + 1) // 2
            scenarios["mixed_history"]["expected"] += concurrency // 2
        elif kind == "client_finish" and run in pending and result["last_burst"]["run"] == run:
            # These rows precede journal correlation. Keep them visible across an
            # interrupted run without adding a second observation to the totals.
            rows = data.get("lanes")
            lanes = {}
            for row in rows if isinstance(rows, list) else []:
                row = _object(row)
                lane = _count(row.get("lane"))
                if lane is None or lane >= pending[run][1] or lane in lanes:
                    continue
                if row.get("scenario") != ("mixed_history" if lane % 2 else "fresh"):
                    continue
                observed = dict(row, status=None, delivery_evidence=None, client_ok=row.get("ok"))
                lanes[lane] = _lane_result(observed)
            result["last_burst"].update(client_finished_utc=_utc(ts), lanes=[lanes[i] for i in sorted(lanes)])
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
                counts["client_passed"] += detail["client_ok"]
                delivery = detail["delivery_outcome"]
                counts["server_" + delivery if delivery else "delivery_unknown"] += 1
                counts[detail["status"]] += 1
                if detail["status"] == "failed":
                    error(ts, detail["failure"] or detail["server_failure"] or "unclassified", run, detail)
            if len(seen) != concurrency:
                bursts["partial"] += 1
                error(ts, "missing_lanes", run)
            if result["last_burst"]["run"] == run:
                if len(seen) < concurrency:
                    status = "partial"
                elif data.get("error") or any(lane["status"] == "failed" for lane in lanes):
                    status = "failed"
                else:
                    status = "passed" if all(lane["ok"] for lane in lanes) else "unverified"
                result["last_burst"].update(finished_utc=_utc(ts), status=status, lanes=lanes, lanes_finalized=True,
                                            error=_category(data["error"]) if data.get("error") else None)
        elif kind == "finish":
            error(ts, "finish_without_pending_start", run)
        elif kind == "sample":
            result["latest_sample"] = {**data, "ts": ts, "utc": _utc(ts)}
            process = _process_identity(data)
            changed = process is not None and last_process is not None and process != last_process
            if changed:
                counters = {}
                trend = None
            if process is not None:
                last_process = process
                sha = _object(data.get("health")).get("git_sha")
                if isinstance(sha, str) and sha:
                    identity = dict(process, git_sha=sha)
                    if trend is None or identity != trend["identity"]:
                        trend = {"identity": identity, "samples": 0, "first_ts": None, "latest_ts": None, "metrics": {}}
                    _trend_sample(trend, data, ts)
            reasons = _sample_reasons(data, counters if process is not None else None)
            if changed:
                reasons.append("gateway_process_changed")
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
