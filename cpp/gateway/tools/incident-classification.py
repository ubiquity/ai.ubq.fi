#!/usr/bin/env python3
"""Recover the safe, coarse classification of a v1 Sentinel incident fingerprint.

Enumerates the bounded domain of sentinelIncidentClassification in
src/sentinel/incident_outbox.cpp. No network, credentials or captures are used;
the result cannot identify a provider, model, error body or root cause.
"""
import argparse
import hashlib
import itertools
import json
import re

ENDPOINTS = ("/v1/responses", "/v1/chat/completions", "other")
METHODS = ("POST", "other")
TERMINALS = (
    "stream_framing", "http_error", "response_failed", "response_incomplete",
    "error", "deadline", "eof", "unknown",
)


def classifications():
    """Yield exactly the canonical strings reachable by the v1 classifier."""
    for endpoint, method, status, stream, completed, framing in itertools.product(
        ENDPOINTS, METHODS, range(600), (False, True), (False, True), (False, True)
    ):
        # Invalid stream framing takes precedence over the observed terminal.
        terminals = ("stream_framing",) if stream and not framing else TERMINALS[1:]
        for terminal in terminals:
            yield json.dumps({
                "endpoint": endpoint,
                "method": method,
                "status": status,
                "stream": stream,
                "completed": completed,
                "framing_valid": framing,
                "terminal": terminal,
            }, separators=(",", ":"))


def decode_fingerprint(fingerprint):
    if not re.fullmatch(r"[0-9a-f]{64}", fingerprint):
        raise ValueError("expected a lowercase 64-character SHA-256 fingerprint")
    for classification in classifications():
        if hashlib.sha256(classification.encode("ascii")).hexdigest() == fingerprint:
            return classification
    return None


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("fingerprint", help="v1 incident index fingerprint, not the evidence digest")
    args = parser.parse_args(argv)
    try:
        classification = decode_fingerprint(args.fingerprint)
    except ValueError as error:
        parser.error(str(error))
    if classification is None:
        parser.exit(1, "No matching v1 classification; this does not establish incident recovery.\n")
    print(classification)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
