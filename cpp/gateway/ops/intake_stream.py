"""Bounded, loopback-only Responses streaming probes for the gateway operator."""

import concurrent.futures
import hashlib
import http.client
import json
import math
import re
import socket
import threading
import time


class ProbeFailure(Exception):
    """Contains only a fixed failure classification suitable for the journal."""


def _request(model, marker, mixed_history):
    prompt = {"role": "user", "content": "Reply with exactly this marker and nothing else: " + marker}
    request = {"model": model, "store": False, "stream": True, "max_output_tokens": 2048, "input": [prompt]}
    if mixed_history:
        # This order exercises the historical failure: retired and retained calls
        # in parallel, followed by the retired result before the retained one.
        request["input"] = [
            {"role": "user", "content": "Read the two synthetic labels."},
            {"type": "function_call", "namespace": "retired_probe", "name": "label",
             "call_id": "call_retired", "arguments": "{}"},
            {"type": "function_call", "name": "probe_label", "call_id": "call_retained", "arguments": "{}"},
            {"type": "function_call_output", "call_id": "call_retired", "output": "blue"},
            {"type": "function_call_output", "call_id": "call_retained", "output": marker},
            {"role": "user", "content": "Return exactly the recorded output of the earlier probe_label call, with no other text. Do not call any tools."},
        ]
        request["tools"] = [{
            "type": "function", "name": "probe_label", "description": "A synthetic label fixture.",
            "parameters": {"type": "object", "properties": {}, "additionalProperties": False},
        }]
    return json.dumps(request, separators=(",", ":")).encode()


def _events(response, deadline):
    """Read bounded SSE frames, including comments and multiline data fields."""
    event_name = ""
    fields = []
    frame_bytes = 0
    received = 0
    while True:
        if time.monotonic() >= deadline:
            raise ProbeFailure("timeout")
        line = response.readline(65537)
        if not line:
            if fields or event_name:
                raise ProbeFailure("invalid_stream")
            return
        received += len(line)
        frame_bytes += len(line)
        if len(line) > 65536 or frame_bytes > 262144 or received > 1048576:
            raise ProbeFailure("invalid_stream")
        if not line.endswith(b"\n"):
            raise ProbeFailure("invalid_stream")
        line = line.rstrip(b"\r\n")
        if not line:
            if fields:
                payload = b"\n".join(fields)
                if payload == b"[DONE]":
                    return
                try:
                    value = json.loads(payload)
                except (UnicodeError, ValueError, RecursionError):
                    raise ProbeFailure("invalid_stream") from None
                if not isinstance(value, dict):
                    raise ProbeFailure("invalid_stream")
                kind = value.get("type", event_name)
                if not isinstance(kind, str) or not kind or (event_name and kind != event_name):
                    raise ProbeFailure("invalid_stream")
                yield kind, value
            fields = []
            event_name = ""
            frame_bytes = 0
        else:
            field, _, content = line.partition(b":")
            content = content.removeprefix(b" ")
            if field == b"event":
                try:
                    event_name = content.decode("ascii")
                except UnicodeDecodeError:
                    raise ProbeFailure("invalid_stream") from None
            elif field == b"data":
                fields.append(content)


def _check_stream(response, started, deadline, marker, evidence):
    deltas = []
    for kind, value in _events(response, deadline):
        if evidence["first_event_ms"] is None:
            evidence["first_event_ms"] = round((time.monotonic() - started) * 1000)
        if kind in ("error", "response.error", "response.failed") or value.get("error"):
            raise ProbeFailure("upstream_error")
        if kind in ("response.incomplete", "response.cancelled"):
            raise ProbeFailure("incomplete")
        if evidence["completed"]:
            raise ProbeFailure("invalid_stream")
        if kind == "response.output_text.delta":
            if not isinstance(value.get("delta"), str):
                raise ProbeFailure("invalid_stream")
            deltas.append(value["delta"])
        elif kind == "response.completed":
            terminal = value.get("response")
            if not isinstance(terminal, dict) or terminal.get("status") != "completed":
                raise ProbeFailure("incomplete")
            if terminal.get("error") or terminal.get("incomplete_details"):
                raise ProbeFailure("upstream_error")
            output = terminal.get("output")
            if not isinstance(output, list):
                raise ProbeFailure("invalid_stream")
            text = []
            for item in output:
                if not isinstance(item, dict):
                    raise ProbeFailure("invalid_stream")
                if item.get("type") == "reasoning":
                    continue
                if item.get("type") != "message" or item.get("role") != "assistant" or not isinstance(item.get("content"), list):
                    raise ProbeFailure("invalid_stream")
                for part in item["content"]:
                    if not isinstance(part, dict) or part.get("type") != "output_text" or not isinstance(part.get("text"), str):
                        raise ProbeFailure("invalid_stream")
                    text.append(part["text"])
            evidence["completed"] = True
            evidence["marker_match"] = "".join(text) == marker and (not deltas or "".join(deltas) == marker)
    if not evidence["completed"]:
        raise ProbeFailure("missing_completion")
    if not evidence["marker_match"]:
        raise ProbeFailure("marker_mismatch")


def _error_code(response):
    # The body can contain user text, credentials or provider diagnostics. Keep
    # only recognized classifications from a bounded JSON object.
    raw = response.read(8193)
    if len(raw) > 8192:
        return None
    try:
        body = json.loads(raw)
    except (UnicodeError, ValueError, RecursionError):
        return None
    error = body.get("error") if isinstance(body, dict) else None
    code = error.get("code") if isinstance(error, dict) else None
    allowed = ("claude_code_request_invalid", "claude_code_upstream_unreachable",
               "claude_code_credential_missing", "invalid_request_error",
               "invalid_api_key", "rate_limit_error", "context_length_exceeded")
    return code if isinstance(code, str) and code in allowed else None


def _interrupt(sock):
    try:
        sock.shutdown(socket.SHUT_RDWR)
    except OSError:
        pass


def _lane(port, model, bearer, run_id, lane, timeout, gate):
    mixed = lane % 2 == 1
    marker = "INTAKE_" + hashlib.sha256(f"{run_id}/{lane}".encode()).hexdigest()[:16].upper()
    body = _request(model, marker, mixed)
    evidence = {"lane": lane, "scenario": "mixed_history" if mixed else "fresh", "ok": False, "failure": None,
                "http_status": None, "upstream": None, "request_id": None, "git_sha": None,
                "headers_ms": None, "first_event_ms": None, "total_ms": None, "completed": False,
                "marker_match": False, "error_code": None}
    started = time.monotonic()
    deadline = started + timeout
    try:
        gate.wait(timeout=timeout)
    except threading.BrokenBarrierError:
        evidence["failure"] = "timeout"
        evidence["total_ms"] = round((time.monotonic() - started) * 1000)
        return evidence
    connection = http.client.HTTPConnection("127.0.0.1", port, timeout=timeout)
    try:
        with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as sock, sock.dup() as interrupter:
            # Socket timeouts reset after each successful read. This watchdog
            # also bounds slow headers, partial chunks and continuous heartbeats.
            timer = threading.Timer(max(0.0, deadline - time.monotonic()), _interrupt, (interrupter,))
            timer.start()
            try:
                sock.settimeout(timeout)
                sock.connect(("127.0.0.1", port))
                connection.sock = sock
                connection.request("POST", "/v1/responses", body=body, headers={
                    "Authorization": "Bearer " + bearer, "Content-Type": "application/json",
                    "Accept": "text/event-stream", "Connection": "close",
                })
                with connection.getresponse() as response:
                    evidence["headers_ms"] = round((time.monotonic() - started) * 1000)
                    evidence["http_status"] = response.status
                    sha = response.getheader("x-uos-git-sha", "")
                    request_id = response.getheader("x-uos-request-id", "")
                    if re.fullmatch(r"[0-9a-f]{40}", sha):
                        evidence["git_sha"] = sha
                    if re.fullmatch(r"[0-9a-fA-F]{8}(?:-[0-9a-fA-F]{4}){3}-[0-9a-fA-F]{12}", request_id):
                        evidence["request_id"] = request_id
                    upstream = response.getheader("x-uos-upstream")
                    evidence["upstream"] = "claude_code" if upstream == "claude_code" else ("other" if upstream else None)
                    if response.status != 200:
                        evidence["error_code"] = _error_code(response)
                        raise ProbeFailure("http_error")
                    if upstream != "claude_code":
                        raise ProbeFailure("wrong_upstream")
                    if not evidence["request_id"] or not evidence["git_sha"]:
                        raise ProbeFailure("invalid_identity")
                    if response.getheader("content-type", "").partition(";")[0].lower().strip() != "text/event-stream":
                        raise ProbeFailure("invalid_stream")
                    _check_stream(response, started, deadline, marker, evidence)
                evidence["ok"] = True
            finally:
                timer.cancel()
                timer.join()
    except ProbeFailure as exc:
        evidence["failure"] = str(exc)
    except TimeoutError:
        evidence["failure"] = "timeout"
    except (OSError, http.client.HTTPException):
        evidence["failure"] = "transport_error"
    finally:
        connection.close()
    if time.monotonic() >= deadline:
        evidence["ok"] = False
        evidence["failure"] = "timeout"
    evidence["total_ms"] = round((time.monotonic() - started) * 1000)
    return evidence


def run_burst(port, model, bearer, run_id, concurrency, timeout):
    """Run one bounded burst and return only fixed-schema evidence, ordered by lane."""
    if type(port) is not int or not 1 <= port <= 65535:
        raise ValueError("invalid loopback port")
    if type(concurrency) is not int or not 1 <= concurrency <= 4:
        raise ValueError("concurrency must be between one and four")
    if type(timeout) not in (int, float) or not math.isfinite(timeout) or timeout <= 0:
        raise ValueError("timeout must be positive and finite")
    if not isinstance(model, str) or not model or not isinstance(run_id, str) or not run_id:
        raise ValueError("model and run ID must be nonempty strings")
    if not isinstance(bearer, str) or not re.fullmatch(r"[!-~]+", bearer):
        raise ValueError("invalid bearer")
    gate = threading.Barrier(concurrency)
    with concurrent.futures.ThreadPoolExecutor(max_workers=concurrency) as executor:
        futures = [executor.submit(_lane, port, model, bearer, run_id, lane, timeout, gate)
                   for lane in range(concurrency)]
        return [future.result() for future in futures]
