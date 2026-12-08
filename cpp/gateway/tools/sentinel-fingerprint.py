#!/usr/bin/env python3
"""Recover the safe, finite classification behind a gateway incident fingerprint.

This enumerates sentinelIncidentClassification's v1 domain, not capture contents.
It needs no network, gateway process, credentials, state database or dependencies.
"""

import argparse
import hashlib
import itertools
import json
import re
import sys

ENDPOINTS = ("/v1/responses", "/v1/chat/completions", "other")
METHODS = ("POST", "other")
TERMINALS = (
    "http_error", "response_failed", "response_incomplete", "error",
    "deadline", "eof", "unknown",
)


def find_classification(fingerprint):
    """Return a v1 preimage, or None; a match says nothing about the error body."""
    if not re.fullmatch(r"[0-9a-f]{64}", fingerprint):
        raise ValueError("fingerprint must be exactly 64 lowercase hexadecimal characters")
    for endpoint, method, status, stream, completed, framing in itertools.product(
        ENDPOINTS, METHODS, range(600), (False, True), (False, True), (False, True),
    ):
        # Invalid streaming framing takes precedence over every terminal type.
        terminals = ("stream_framing",) if stream and not framing else TERMINALS
        for terminal in terminals:
            classification = {
                "endpoint": endpoint,
                "method": method,
                "status": status,
                "stream": stream,
                "completed": completed,
                "framing_valid": framing,
                "terminal": terminal,
            }
            canonical = json.dumps(classification, separators=(",", ":"))
            if hashlib.sha256(canonical.encode("utf-8")).hexdigest() == fingerprint:
                return classification
    return None


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("fingerprint", help="v1 incident SHA-256, not an evidence digest")
    args = parser.parse_args(argv)
    try:
        classification = find_classification(args.fingerprint)
    except ValueError as error:
        parser.error(str(error))
    if classification is None:
        print(
            "No matching gateway v1 classification; verify the fingerprint and contract version.",
            file=sys.stderr,
        )
        return 1
    print(json.dumps({"fingerprint": args.fingerprint, "classification": classification}, indent=2))
    return 0


if __name__ == "__main__":
    sys.exit(main())
