# VPS intake monitor

The unattended `watch` samples the gateway every five minutes until stopped. It reads
loopback `/health`, systemd service state, and process and cgroup counters. These samples
track memory, restarts and resource pressure, and require no inference credentials.

Live inference runs only when an operator invokes `burst` explicitly. Both passive
samples and manual burst evidence are stored in the monitor user's private
`~/.local/state/ai-gateway-intake-monitor/observations.sqlite3`. An existing state
directory keeps its original start time and observations when upgraded from a seven-day
watch. A report may include bursts marked
`scheduled` from an older monitor version. Those counts describe historical requests.

## Install and run

Run these commands on the VPS as the gateway's Codex operator from the repository root.
Before installing, check that the operator's user manager can start at boot and keep
running after the last SSH session closes.

```sh
loginctl show-user "$(id -un)" --property=Linger
```

The production VPS returned `Linger=yes` for `codex` on 2026-12-08. If the check
returns `Linger=no`, enable lingering for that account with
`loginctl enable-linger "$(id -un)"` (a login administrator can run
`sudo loginctl enable-linger codex` for the production account). Rerun the check
and confirm `Linger=yes` before enabling the unit.

When upgrading the monitor, stop its existing process before replacing the scripts.
Keep the state directory to retain the original start time and earlier samples.

```sh
app="$HOME/.local/share/ai-gateway-intake-monitor"
state="$HOME/.local/state/ai-gateway-intake-monitor"
units="$HOME/.config/systemd/user"
unit=ai-gateway-intake-monitor.service
if systemctl --user cat "$unit" >/dev/null 2>&1; then
  systemctl --user stop "$unit"
fi
install -d -m 0700 "$app" "$state"
mkdir -p "$units"
install -m 0600 cpp/gateway/ops/intake_monitor.py cpp/gateway/ops/intake_metrics.py \
  cpp/gateway/ops/intake_stream.py cpp/gateway/ops/intake_report.py cpp/gateway/ops/intake_phone.py \
  cpp/gateway/ops/intake_incident.py cpp/gateway/ops/intake_journal.py "$app/"
install -m 0600 cpp/gateway/ops/intake-monitor/README.md "$app/README.md"
install -m 0644 "cpp/gateway/ops/intake-monitor/$unit" "$units/$unit"
systemctl --user daemon-reload
test "$(loginctl show-user "$(id -un)" --property=Linger --value)" = yes &&
  systemctl --user enable --now "$unit"
systemctl --user status "$unit" --no-pager
```

Future operators can read the installed runbook at
`~/.local/share/ai-gateway-intake-monitor/README.md`. The unit has no end date.
Unexpected process failures trigger a restart after 60 seconds. To stop it across
reboots, run `systemctl --user disable --now ai-gateway-intake-monitor.service`.
To resume, run `systemctl --user enable --now ai-gateway-intake-monitor.service`.
For a new watch with a fixed duration, invoke `watch --days N --state-dir PATH`
with a new private state directory. The installed unit uses the persistent default.

## Review the memory watch

```sh
app="$HOME/.local/share/ai-gateway-intake-monitor"
state="$HOME/.local/state/ai-gateway-intake-monitor"
python3 -B "$app/intake_monitor.py" report --state-dir "$state"
journalctl --user -u ai-gateway-intake-monitor.service --utc --no-pager -n 30
```

Compare idle anonymous RSS, allocator in-use bytes and available host memory across
samples for the same boot, process start and release. Check PID changes, service restarts
and cgroup OOM counters where that trend breaks. Read the UTC observation times to see
any gaps in coverage.

## Investigate a reported failure

Record the UTC time of the send including seconds, what appeared on the phone, and the
thread UUID or exact title if available. On the VPS as the monitor operator, replace the
example time below. A timestamp alone is enough to inspect shared gateway traffic and health.

```sh
app="$HOME/.local/share/ai-gateway-intake-monitor"
state="$HOME/.local/state/ai-gateway-intake-monitor"
tap_utc='2026-12-08T20:14:07Z'
python3 -B "$app/intake_incident.py" --at "$tap_utc"
```

This command reads stored evidence without sending inference. By default it includes
watch samples, burst events and a summary of gateway terminal records from ten minutes
before through ten minutes after the incident. The `gateway_shared_traffic` summary
covers all clients during that window. Check the nearest samples, event truncation and
sampling gaps before drawing a conclusion. Compare process identity, release SHA,
anonymous RSS, allocator usage, restarts and OOM counters on either side. Five-minute
sampling can miss a short-lived spike.

When the thread UUID is known, add `--thread "$thread_uuid"`. This also checks retained
Codex turns and HTTP records on the VPS, then matches their request IDs to gateway
terminal records in `phone.gateway` within five minutes of the reported time. These
request-ID matches identify traffic for that thread. If only the exact thread
title is available, the Codex account's local session index can identify matching UUIDs.

```sh
read -r thread_title
jq -r --arg title "$thread_title" 'select(.thread_name == $title) | .id' \
  "$HOME/.codex/session_index.jsonl" | sort -u
```

If titles match multiple UUIDs, confirm the UUID from the conversation link or match
the turn timestamp. Report the phone observation, retained turn, client HTTP status
and gateway `delivery_outcome` separately. A recorded HTTP request with a matching
gateway terminal establishes how the VPS handled the send. The phone UI supplies
evidence about what it rendered. Missing records can reflect retention, logging
coverage or a send that never reached the VPS.

Capture the incident while the Codex logs and system journal still cover the event.
Each follows its own retention policy independently of the monitor database.
The following command saves the report inside the operator's private state directory.
Omit `--thread "$thread_uuid"` if the thread is unknown.

```sh
evidence=$(mktemp --suffix=.json "$state/intake-incident-XXXXXXXX")
python3 -B "$app/intake_incident.py" --at "$tap_utc" --thread "$thread_uuid" > "$evidence" &&
  printf 'Incident report saved to %s\n' "$evidence"
```

Record the evidence path and exact UTC time for the next operator. For a fuller
memory baseline, run `intake_monitor.py report` against the same state directory.
The production VPS also keeps two December 8 reference reports in
`$state/known-cases/`. One matches the Anthropic HTTP 400 to a request ID. The
other covers the iPhone retry window where no corresponding turn or request was found.

## Run one manual burst

Run the command below when investigating a concurrent send. Each invocation sends three
simultaneous live provider requests by default to `http://127.0.0.1:7999/v1/responses`
for `claude-fable-5-2`. The requests include fresh input and mixed tool history. The
command obtains a bearer from the active Codex profile's auth command when the profile's
base URL matches the loopback endpoint, or from `INTAKE_GATEWAY_TOKEN` in its own
environment. Keep tokens out of the command line.

To check the phone during the burst, open the conversation first. Send a short message
when the command prints the UTC timestamp and `"sending": 3`. Record whether the
phone shows a sent turn, a retry banner, or a streaming reply.

```sh
app="$HOME/.local/share/ai-gateway-intake-monitor"
state="$HOME/.local/state/ai-gateway-intake-monitor"
python3 -B "$app/intake_monitor.py" burst --state-dir "$state"
```

For each request, `client_ok` records whether the probe received the expected streamed
answer. A full `passed` also requires the gateway to log HTTP 200, `response.completed`
and `delivered` for the same `request_id`. A client or server failure yields `failed`.
A successful client response with missing or inconclusive server evidence yields
`unverified`. Each result includes its UTC burst time, latency and release SHA when
available. A server can deliver an HTTP error, so `delivered` alone cannot establish
that inference succeeded.

The manual burst samples memory before and after dispatch, during a burst lasting at
least half a second, and 15 seconds after completion. Compare the settled anonymous
RSS and allocator in-use bytes with the pre-burst values and nearby passive samples.

For repeatable load against a sealed gateway with synthetic state and a loopback provider,
the existing isolated Codex benchmark exercises concurrent streams and allocator retention.
[Codex memory benchmark and burst commands](../../bench/codex_real/README.md)

The directly replayable transport tests use synthetic data, a private Linux network
namespace, a real HTTP listener, and cases for silent streams and connections that
drop or keep sending heartbeats. From the source checkout run
`python3 -B cpp/gateway/ops/intake_monitor_test.py`.
