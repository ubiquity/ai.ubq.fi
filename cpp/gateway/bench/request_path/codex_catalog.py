"""Conditional upstream responses and exact-version catalog assertions."""

import hashlib

from driver import require


class CatalogFixture:
    def __init__(self, body):
        self.body = body
        self.etag = '"fixture-' + hashlib.sha256(body).hexdigest() + '"'

    def reply(self, handler, version):
        validator = handler.headers.get("If-None-Match")
        unchanged = validator == self.etag
        status = 304 if unchanged else 200
        handler.server.catalog_calls.append({"version": version, "if_none_match": validator, "status": status})
        handler.send_response(status)
        handler.send_header("ETag", self.etag)
        if not unchanged:
            handler.send_header("Content-Type", "application/json")
            handler.send_header("Content-Length", str(len(self.body)))
        handler.end_headers()
        if not unchanged:
            handler.wfile.write(self.body)


def read_catalog(response, expected_cache, *, expected=None, coalesced=False):
    state = response.getheader("x-uos-cache")
    allowed = (expected_cache, "wait", "stale") if coalesced else (expected_cache,)
    require(response.status == 200 and state in allowed,
            f"Expected exact-version catalog cache state {allowed}, received HTTP {response.status} with {state}")
    body = response.read()
    etag = response.getheader("etag")
    require(etag, "Exact-version catalog omitted its ETag")
    identity = {"bytes": len(body), "etag": etag, "sha256": hashlib.sha256(body).hexdigest()}
    if expected is not None:
        require(all(expected[key] == value for key, value in identity.items()), "Exact-version catalog body or ETag changed")
    return body, identity


def check_revalidations(calls, version, etag):
    require(all(call == {"version": version, "if_none_match": etag, "status": 304} for call in calls),
            "Expected conditional upstream 304s for the measured versioned catalog")
