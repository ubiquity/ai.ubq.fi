#!/usr/bin/env python3
"""Recover a Sentinel incident's bounded classification without network or KV access.

The fingerprint does not encode provider, model, error code, or request content.
See src/sentinel/incident_outbox.cpp for the canonical classification contract.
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
TERMINALS = (
    "stream_framing", "http_error", "response_failed", "response_incomplete",
    "error", "deadline", "eof", "unknown",
)
Classification = dict[str, str | int | bool]


def classifications(
    endpoint: str | None = None,
    method: str | None = None,
    terminal: str | None = None,
) -> Iterator[Classification]:
    """Enumerate only values the gateway's v1 classification can produce."""
    for route, verb, status, stream, completed, framing_valid, category in itertools.product(
        (endpoint,) if endpoint is not None else ENDPOINTS,
        (method,) if method is not None else METHODS,
        range(600),
        (False, True),
        (False, True),
        (False, True),
        (terminal,) if terminal is not None else TERMINALS,
    ):
        if (stream and not framing_valid) != (category == "stream_framing"):
            continue
        # Insertion order, integer status, and compact JSON are part of the hash.
        yield {
            "endpoint": route,
            "method": verb,
            "status": status,
            "stream": stream,
            "completed": completed,
            "framing_valid": framing_valid,
            "terminal": category,
        }


def find_classifications(
    fingerprint: str,
    endpoint: str | None = None,
    method: str | None = None,
    terminal: str | None = None,
) -> list[Classification]:
    matches = []
    for value in classifications(endpoint, method, terminal):
        canonical = json.dumps(value, separators=(",", ":"))
        if hashlib.sha256(canonical.encode("utf-8")).hexdigest() == fingerprint:
            matches.append(value)
    return matches


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("fingerprint", help="64-character lowercase SHA-256 from the incident")
    parser.add_argument(
        "--endpoint", choices=ENDPOINTS, help="normalized path, not the gateway URL"
    )
    parser.add_argument("--method", choices=METHODS)
    parser.add_argument(
        "--terminal", choices=TERMINALS, help="the incident's error_type, if known"
    )
    args = parser.parse_args(argv)
    if re.fullmatch(r"[0-9a-f]{64}", args.fingerprint) is None:
        parser.error("fingerprint must be 64 lowercase hexadecimal characters")
    matches = find_classifications(args.fingerprint, args.endpoint, args.method, args.terminal)
    print(json.dumps({"fingerprint": args.fingerprint, "matches": matches}, indent=2))
    if not matches:
        print(
            "No v1 classification matches; check the constraints and source revision.",
            file=sys.stderr,
        )
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
