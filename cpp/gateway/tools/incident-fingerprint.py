#!/usr/bin/env python3
"""Recover the bounded, public classification hashed by a v1 Sentinel incident.

This is not a replay/capture fingerprint decoder. Incident fingerprints contain
only a small allowlisted classification, never provider identity or request data.
No network, credentials, state database or third-party modules are needed.
"""
import argparse
import hashlib
import itertools
import json
import re
import sys
from collections.abc import Iterator


ENDPOINTS = ("/v1/responses", "/v1/chat/completions", "other")
METHODS = ("POST", "other")
TERMINALS = ("http_error", "response_failed", "response_incomplete", "error", "deadline", "eof", "unknown")
TERMINAL_CATEGORIES = ("stream_framing",) + TERMINALS
Classification = dict[str, str | int | bool]


def classifications(
    endpoint: str | None = None,
    method: str | None = None,
    terminal: str | None = None,
) -> Iterator[Classification]:
    """Enumerate exactly the v1 domain, optionally narrowing bounded fields.

    Keep the field order and terminal precedence aligned with
    src/sentinel/incident_outbox.cpp:sentinelIncidentClassification. In particular,
    invalid SSE framing overrides the terminal category only for streams.
    """
    endpoints = tuple(value for value in ENDPOINTS if endpoint is None or value == endpoint)
    methods = tuple(value for value in METHODS if method is None or value == method)
    for route, verb, status, stream, completed, framing in itertools.product(
        endpoints, methods, range(600), (False, True), (False, True), (False, True)
    ):
        terminals = ("stream_framing",) if stream and not framing else TERMINALS
        for category in terminals:
            if terminal is not None and category != terminal:
                continue
            yield {
                "endpoint": route,
                "method": verb,
                "status": status,
                "stream": stream,
                "completed": completed,
                "framing_valid": framing,
                "terminal": category,
            }


def _matching_classifications(
    fingerprint: str,
    endpoint: str | None = None,
    method: str | None = None,
    terminal: str | None = None,
) -> Iterator[Classification]:
    if not re.fullmatch(r"[0-9a-f]{64}", fingerprint):
        raise ValueError("fingerprint must be exactly 64 lowercase hexadecimal characters")
    for classification in classifications(endpoint, method, terminal):
        canonical = json.dumps(classification, separators=(",", ":"))
        if hashlib.sha256(canonical.encode("ascii")).hexdigest() == fingerprint:
            yield classification


def decode(fingerprint: str) -> Classification | None:
    """Return a matching safe classification, or None for a different schema."""
    return next(_matching_classifications(fingerprint), None)


def find_classifications(
    fingerprint: str,
    endpoint: str | None = None,
    method: str | None = None,
    terminal: str | None = None,
) -> list[Classification]:
    """Return every matching classification within the optional constraints."""
    return list(_matching_classifications(fingerprint, endpoint, method, terminal))


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("fingerprint", help="the incident index fingerprint, not an evidence digest")
    parser.add_argument("--compact", action="store_true", help="print compact JSON")
    parser.add_argument(
        "--matches", action="store_true",
        help="include the fingerprint and all matches even without constraints",
    )
    parser.add_argument(
        "--endpoint", choices=ENDPOINTS, help="normalized path, not the gateway URL"
    )
    parser.add_argument("--method", choices=METHODS)
    parser.add_argument(
        "--terminal", choices=TERMINAL_CATEGORIES, help="the incident's error_type, if known"
    )
    options = parser.parse_args(argv)
    report_matches = options.matches or any(
        value is not None for value in (options.endpoint, options.method, options.terminal)
    )
    try:
        matches = find_classifications(
            options.fingerprint, options.endpoint, options.method, options.terminal
        )
    except ValueError as error:
        parser.error(str(error))
    if report_matches or matches:
        result = {"fingerprint": options.fingerprint, "matches": matches} if report_matches else matches[0]
        if options.compact:
            print(json.dumps(result, separators=(",", ":")))
        else:
            print(json.dumps(result, indent=2))
    if not matches:
        message = (
            "No v1 classification matches; check the constraints and source revision. "
            if report_matches else
            "No matching v1 incident classification; do not infer a failure cause from this digest. "
        )
        print(message + "This does not establish incident recovery.", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
