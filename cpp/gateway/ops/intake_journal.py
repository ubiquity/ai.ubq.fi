"""Summarize retained gateway terminal observations in a UTC window."""
from collections import Counter
import json
import os
import re
import selectors
import subprocess
import time

from intake_phone import UUID_PATTERN, stamp


PREFIX = "[ai.ubq.fi] request_terminal "
MAX_RECORDS = 512
MAX_BYTES = 4 * 1024 * 1024
MAX_EXAMPLES = 12
TIMEOUT = 8
PROVIDERS = ("gateway", "chatgpt_codex", "claude_code", "gemini", "deepseek", "surplus", "openrouter",
             "lithos", "cerebras", "removed_provider", "metered", "openai", "venice", "voyage")
DELIVERIES = ("delivered", "interrupted", "unobserved")
TERMINALS = ("response.completed", "response.failed", "response.incomplete", "error", "eof", "cancelled", "deadline")
ERROR_CODES = ("claude_code_request_invalid", "invalid_request_error", "request_cancelled", "gateway_timeout",
               "claude_code_credential_missing", "claude_code_upstream_unreachable", "openrouter_api_key_missing",
               "openrouter_upstream_unreachable", "openrouter_upstream_error", "openrouter_upstream_invalid_response",
               "inactivity_timeout", "premature_eof", "empty_upstream_completion", "gateway_stream_read_error",
               "downstream_delivery_interrupted", "rate_limit_exceeded", "server_error")


def _journal(command):
    """Read at most MAX_BYTES. Return only complete lines after a cutoff."""
    deadline = time.monotonic() + TIMEOUT
    output = bytearray()
    diagnostics = False
    proc = subprocess.Popen(command, stdin=subprocess.DEVNULL, stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                            env={"PATH": "/usr/bin:/bin", "LC_ALL": "C", "SYSTEMD_COLORS": "0"})
    with proc, proc.stdout, proc.stderr, selectors.DefaultSelector() as selector:
        try:
            for pipe in (proc.stdout, proc.stderr):
                selector.register(pipe, selectors.EVENT_READ)
            while selector.get_map():
                ready = selector.select(max(0, deadline - time.monotonic()))
                if not ready or time.monotonic() >= deadline:
                    return bytes(output).rpartition(b"\n")[0], "timeout"
                for key, _ in ready:
                    chunk = os.read(key.fd, 65536)
                    if not chunk:
                        selector.unregister(key.fileobj)
                    elif key.fileobj is proc.stderr:
                        diagnostics = True
                    else:
                        remaining = MAX_BYTES - len(output)
                        output.extend(chunk[:remaining])
                        if len(chunk) > remaining:
                            return bytes(output).rpartition(b"\n")[0], "byte_limit"
            rc = proc.wait(timeout=max(0, deadline - time.monotonic()))
            # journalctl --grep exits 1 on no matches. Any diagnostic or other
            # exit code makes coverage uncertain, even when it printed some rows.
            if diagnostics or rc not in (0, 1) or (rc and output):
                return bytes(output), "journal_unavailable"
            return bytes(output), None
        finally:
            if proc.poll() is None:
                proc.kill()


def _label(value, allowed):
    if value is None:
        return "missing"
    return value if value in allowed else "other"


def _http_status(value):
    return value if type(value) is int and 100 <= value < 600 else None


def terminal_summary(lo, hi, unit="ai-ubq-fi.service"):
    """Summarize the gateway unit, across threads, for inclusive Unix seconds."""
    if type(lo) is not int or type(hi) is not int or not 0 <= lo <= hi <= 253402300798 or hi - lo > 7200:
        return {"status": "invalid_window"}
    if not isinstance(unit, str) or not re.fullmatch(r"[A-Za-z0-9_@.:-]{1,240}\.service", unit):
        return {"status": "invalid_unit"}
    summary = {"window_start_utc": stamp(lo), "window_end_utc": stamp(hi), "observed": 0, "failed": 0,
               "by_http_status": Counter(), "by_delivery": Counter(), "by_stream_terminal": Counter(), "by_provider": Counter(),
               "max_latency_ms": None, "failed_requests": [], "failure_examples_omitted": 0, "unreadable_records": 0}
    # --all prevents journalctl's JSON renderer from replacing MESSAGE fields
    # longer than 4096 bytes with null. Limit bytes and time in the reader.
    command = ["journalctl", f"--unit={unit}", "--no-pager", "--reverse", "--all", "--output=json", "--output-fields=MESSAGE",
               f"--since=@{lo}", f"--until=@{hi + 1}", "--grep=^" + re.escape(PREFIX), f"--lines={MAX_RECORDS + 1}"]
    try:
        raw, cutoff = _journal(command)
    except (OSError, subprocess.TimeoutExpired):
        raw, cutoff = b"", "journal_unavailable"
    lines = raw.split(b"\n", MAX_RECORDS + 1)
    if len(lines) > MAX_RECORDS and lines[MAX_RECORDS]:
        cutoff = cutoff or "record_limit"
    for line in lines[:MAX_RECORDS]:
        if not line:
            continue
        try:
            row = json.loads(line)
            micros = int(row["__REALTIME_TIMESTAMP"])
            if not lo * 1000000 <= micros < (hi + 1) * 1000000:
                continue
            message = row["MESSAGE"]
            if not isinstance(message, str) or not message.startswith(PREFIX):
                raise ValueError("missing terminal message")
            event = json.loads(message[len(PREFIX):])
            if not isinstance(event, dict):
                raise ValueError("missing terminal object")
        except (ValueError, TypeError, UnicodeError, KeyError, RecursionError, OverflowError):
            summary["unreadable_records"] += 1
            continue
        status = _http_status(event.get("status"))
        delivery = _label(event.get("delivery_outcome"), DELIVERIES)
        terminal = _label(event.get("stream_terminal_type"), TERMINALS)
        provider = _label(event.get("provider"), PROVIDERS)
        summary["observed"] += 1
        summary["by_http_status"][str(status) if status is not None else "missing"] += 1
        summary["by_delivery"][delivery] += 1
        summary["by_stream_terminal"][terminal] += 1
        summary["by_provider"][provider] += 1
        latency = event.get("latency_ms")
        latency = latency if type(latency) in (float, int) and 0 <= latency <= 2**63 else None
        if latency is not None:
            summary["max_latency_ms"] = max(summary["max_latency_ms"] or 0, latency)
        native = event.get("native_http_failure")
        native = native if isinstance(native, dict) else {}
        native_status = _http_status(native.get("status"))
        # The native stream telemetry uses "eof" for premature EOF. A normal
        # non-streaming body close has no stream_terminal_type.
        if ((status or 0) < 400 and (native_status or 0) < 400 and delivery != "interrupted"
                and terminal not in TERMINALS[1:]):
            continue
        summary["failed"] += 1
        request_id = event.get("request_id")
        if not isinstance(request_id, str) or not re.fullmatch(UUID_PATTERN, request_id, re.I) or len(summary["failed_requests"]) >= MAX_EXAMPLES:
            summary["failure_examples_omitted"] += 1
            continue
        native_error = native.get("error")
        codes = (event.get("error_code"), native_error.get("code") if isinstance(native_error, dict) else None, event.get("failure_kind"))
        sha = event.get("git_sha")
        memory = event.get("memory")
        memory = memory if isinstance(memory, dict) else {}
        sample = {k: memory[k] for k in ("resident_bytes", "anonymous_bytes", "allocator_in_use_bytes")
                  if type(memory.get(k)) is int and 0 <= memory[k] < 2**64}
        summary["failed_requests"].append({"utc": stamp(micros // 1000000), "request_id": request_id.lower(),
                                           "http_status": status, "native_http_status": native_status, "provider": provider,
                                           "delivery_outcome": delivery, "stream_terminal": terminal,
                                           "latency_ms": latency, "memory": sample,
                                           "git_sha": sha if isinstance(sha, str) and re.fullmatch(r"[0-9a-f]{40}", sha) else None,
                                           "error_code": next((code for code in codes if code in ERROR_CODES), None)})
    if cutoff or summary["unreadable_records"]:
        summary["status"] = "journal_unavailable" if not summary["observed"] and cutoff in ("timeout", "journal_unavailable") else "truncated"
        summary["incomplete_reason"] = cutoff or "unreadable_records"
    else:
        summary["status"] = "observed" if summary["observed"] else "no_match_in_readable_journal"
    return summary
