#!/usr/bin/env python3
"""Recover the bounded, public classification hashed by a v1 Sentinel incident.

This is not a replay/capture fingerprint decoder. Incident fingerprints contain
only a small allowlisted classification, never provider identity or request data.
A local native observation can also be checked against the incident group.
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
MAX_OBSERVATION_BYTES = 65536
TERMINAL_TYPES = {
    "http.error": "http_error",
    "response.failed": "response_failed",
    "response.incomplete": "response_incomplete",
    "error": "error",
    "deadline": "deadline",
    "eof": "eof",
}


def classification_fingerprint(classification: Classification) -> str:
    canonical = json.dumps(classification, separators=(",", ":"))
    return hashlib.sha256(canonical.encode("ascii")).hexdigest()


def classify_observation(value: object) -> Classification:
    """Project a native SentinelIncidentClassificationInput onto public fields.

    This consumes an already-observed terminal, not an upstream SSE event or a
    response body. In particular, changing an error body cannot change its group.
    """
    if not isinstance(value, dict) or not isinstance(value.get("observation"), dict):
        raise ValueError("expected a native incident classification input object")
    if not isinstance(value.get("endpoint"), str) or not isinstance(value.get("method"), str):
        raise ValueError("observation endpoint and method must be strings")
    observation = value["observation"]
    status = observation.get("status")
    if type(status) not in (int, float) or not 0 <= status <= 599 or status != int(status):
        raise ValueError("observation status must be an integer from 0 to 599")
    for field in ("stream", "completed", "framing_valid"):
        if type(observation.get(field)) is not bool:
            raise ValueError("observation stream, completed and framing_valid must be booleans")
    terminal = observation.get("terminal_type")
    if terminal is not None and not isinstance(terminal, str):
        raise ValueError("observation terminal_type must be a string or null")
    endpoint = value["endpoint"].split("?", 1)[0]
    return {
        "endpoint": endpoint if endpoint in ENDPOINTS else "other",
        "method": "POST" if value["method"] == "POST" else "other",
        "status": int(status),
        "stream": observation["stream"],
        "completed": observation["completed"],
        "framing_valid": observation["framing_valid"],
        "terminal": (
            "stream_framing" if observation["stream"] and not observation["framing_valid"]
            else TERMINAL_TYPES.get(terminal, "unknown")
        ),
    }


def _unique_json_object(pairs: list[tuple[str, object]]) -> dict[str, object]:
    result = {}
    for key, value in pairs:
        if key in result:
            raise ValueError("observation JSON must not contain duplicate keys")
        result[key] = value
    return result


def _reject_json_constant(_value: str) -> None:
    raise ValueError("observation JSON must not contain non-finite numbers")


def check_observation(path: str, fingerprint: str, expected_digest: str | None = None) -> dict:
    """Read bounded local JSON, never echoing paths, bodies or provider fields."""
    if not re.fullmatch(r"[0-9a-f]{64}", fingerprint):
        raise ValueError("fingerprint must be exactly 64 lowercase hexadecimal characters")
    if expected_digest is not None and not re.fullmatch(r"[0-9a-f]{64}", expected_digest):
        raise ValueError("observation SHA-256 must be exactly 64 lowercase hexadecimal characters")
    try:
        with open(path, "rb") as source:
            raw = source.read(MAX_OBSERVATION_BYTES + 1)
    except OSError:
        raise ValueError("cannot read observation file") from None
    if len(raw) > MAX_OBSERVATION_BYTES:
        raise ValueError("observation file exceeds the 64 KiB limit")
    digest = hashlib.sha256(raw).hexdigest()
    if expected_digest is not None and digest != expected_digest:
        raise ValueError("observation SHA-256 does not match")
    try:
        value = json.loads(
            raw.decode("utf-8"), object_pairs_hook=_unique_json_object,
            parse_constant=_reject_json_constant,
        )
    except (UnicodeError, ValueError, RecursionError):
        raise ValueError("observation must be strict UTF-8 JSON") from None
    classification = classify_observation(value)
    observed_fingerprint = classification_fingerprint(classification)
    return {
        "fingerprint": fingerprint,
        "observation_sha256": digest,
        "observation_fingerprint": observed_fingerprint,
        "matches_incident": fingerprint == observed_fingerprint,
        "classification": classification,
    }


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
        if classification_fingerprint(classification) == fingerprint:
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
    parser.add_argument(
        "--observation", metavar="PATH",
        help="compare local native classification-input JSON; no network or replay is performed",
    )
    parser.add_argument(
        "--observation-sha256", metavar="DIGEST",
        help="verify the exact local observation bytes before classification",
    )
    options = parser.parse_args(argv)
    if options.observation_sha256 is not None and options.observation is None:
        parser.error("--observation-sha256 requires --observation")
    if options.observation is not None:
        if options.matches or any(
            value is not None for value in (options.endpoint, options.method, options.terminal)
        ):
            parser.error("--observation cannot be combined with enumeration constraints or --matches")
        try:
            result = check_observation(
                options.observation, options.fingerprint, options.observation_sha256
            )
        except ValueError as error:
            parser.error(str(error))
        print(
            json.dumps(result, separators=(",", ":")) if options.compact
            else json.dumps(result, indent=2)
        )
        # A mismatch is not proof of recovery (another failure group may match).
        return 0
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
