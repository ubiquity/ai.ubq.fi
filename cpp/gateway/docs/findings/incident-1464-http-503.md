# Incident #1464: confirmed HTTP 503 classification

Investigated offline on December 8, 2026, at base
`be0ac6d3c8bc81a4b1dae58885804c02d539390d`.

## Confirmed evidence

The supplied incident fingerprint
`2a0bdf60a2e88f7730c03d05ee1fdfc795e7c2e04f677ef530ed4d094f0e1676`
is SHA-256 of this exact canonical classification (without a trailing newline):

```json
{"endpoint":"/v1/responses","method":"POST","status":503,"stream":false,"completed":false,"framing_valid":true,"terminal":"http_error"}
```

This is an HTTP 503 observation, not an SSE framing failure. The supplied count
is 410; the observation window is September 23, 2026, 07:36:08.730 UTC through
November 30, 2026, 13:39:46.959 UTC. These are historical observations, not a
current service-health check.

`sentinelIncidentClassification` and `classifySentinelIncidentTerminal` in
`src/sentinel/incident_outbox.cpp` hash only the safe endpoint, method, status,
stream/completion/framing flags and terminal category. They do **not** hash the
provider, model, upstream error code/body or revision. The classification source
and header are unchanged between the reported failing revision
`4a46d31988708390055e074fcc947fedfa8542c6` and this base. The fingerprint alone
therefore cannot attribute these failures to one provider or establish that a
particular revision introduced them.

## Reproduce without a service or credentials

```sh
python3 -I -B cpp/gateway/tools/incident-fingerprint.py --compact \
  2a0bdf60a2e88f7730c03d05ee1fdfc795e7c2e04f677ef530ed4d094f0e1676
python3 -I -B cpp/gateway/tools/test_incident_fingerprint.py
```

Run the regression suite only under the qualified Linux fixture boundary
described in [CI.md](../CI.md).

The lookup enumerates only the bounded public v1 classification domain and
prints a classification only after its hash matches. Its tests use the existing
Bun-recorded gateway differential vectors, including framing precedence and
status boundaries. An unmatched fingerprint exits unsuccessfully; it does not
mean the incident recovered. This is not a capture-decryption or replay tool.

## Diagnosis still requires private evidence

The referenced artifact is not present in this checkout. An authorized owner
needs to retrieve the exact evidence reference from the issue, verify its
supplied digest, and inspect the captured response error code, provider-attempt
sequence and request classification privately. Those facts are needed to
distinguish an intentional unavailable-capacity response from a transient
upstream or local dispatch failure and to construct a loopback regression case.
Do not copy credentials, prompts or raw capture bodies into the public issue.

No production recovery or root cause is claimed. No live request, credential
refresh, provider-selection change or paid fallback was attempted. Changing
routing or treating every 503 as quota exhaustion would not be justified by
this aggregate fingerprint.
