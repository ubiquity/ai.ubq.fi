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

ENDPOINTS = ("/v1/responses", "/v1/chat/completions", "other")
METHODS = ("POST", "other")
TERMINALS = ("http_error", "response_failed", "response_incomplete", "error", "deadline", "eof", "unknown")


def classifications():
    """Enumerate exactly the v1 normalized classification domain.

    Keep the field order and terminal precedence aligned with
    src/sentinel/incident_outbox.cpp:sentinelIncidentClassification. In particular,
    invalid SSE framing overrides the terminal category only for streams.
    """
    for endpoint, method, status, stream, completed, framing in itertools.product(
        ENDPOINTS, METHODS, range(600), (False, True), (False, True), (False, True)
    ):
        terminals = ("stream_framing",) if stream and not framing else TERMINALS
        for terminal in terminals:
            yield {
                "endpoint": endpoint,
                "method": method,
                "status": status,
                "stream": stream,
                "completed": completed,
                "framing_valid": framing,
                "terminal": terminal,
            }


def decode(fingerprint):
    """Return a matching safe classification, or None for a different schema."""
    if not re.fullmatch(r"[0-9a-f]{64}", fingerprint):
        raise ValueError("fingerprint must be exactly 64 lowercase hexadecimal characters")
    for classification in classifications():
        canonical = json.dumps(classification, separators=(",", ":"))
        if hashlib.sha256(canonical.encode("ascii")).hexdigest() == fingerprint:
            return classification
    return None


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("fingerprint", help="the incident index fingerprint, not an evidence digest")
    parser.add_argument("--compact", action="store_true", help="print the canonical compact JSON")
    options = parser.parse_args(argv)
    try:
        classification = decode(options.fingerprint)
    except ValueError as error:
        parser.error(str(error))
    if classification is None:
        print(
            "No matching v1 incident classification; do not infer a failure cause from this digest. "
            "This does not establish incident recovery.",
            file=sys.stderr,
        )
        return 1
    if options.compact:
        print(json.dumps(classification, separators=(",", ":")))
    else:
        print(json.dumps(classification, indent=2))
    return 0


if __name__ == "__main__":
    sys.exit(main())
