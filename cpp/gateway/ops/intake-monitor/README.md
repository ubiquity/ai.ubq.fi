# VPS intake monitor

The seven-day watch tests whether the running gateway accepts concurrent Codex-style sends
and streams usable replies. Every six hours it sends three simultaneous synthetic requests
to `http://127.0.0.1:7999/v1/responses` for `claude-fable-5-2`. The burst includes
fresh input and a conversation with tool history. Each lane must reach `response.completed`
and return its own expected text from the Claude Code upstream. These are live provider
requests. The regular five-minute health and memory samples consume no inference capacity.

The monitor samples the gateway immediately before and after a burst, during a burst
that lasts at least half a second, and again 15 seconds after completion. Samples,
burst results and manual runs are stored in the monitor user's private
`~/.local/state/ai-gateway-intake-monitor/observations.sqlite3`.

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

The monitor can obtain a bearer through the active Codex profile's configured auth command
when the profile points to the same loopback endpoint. It also accepts
`INTAKE_GATEWAY_TOKEN` in its process environment. Keep tokens out of the unit file and
command line. The unit uses the Python standard library.

```sh
app="$HOME/.local/share/ai-gateway-intake-monitor"
state="$HOME/.local/state/ai-gateway-intake-monitor"
units="$HOME/.config/systemd/user"
unit=ai-gateway-intake-monitor.service
install -d -m 0700 "$app" "$state"
mkdir -p "$units"
install -m 0600 cpp/gateway/ops/intake_monitor.py cpp/gateway/ops/intake_metrics.py \
  cpp/gateway/ops/intake_stream.py cpp/gateway/ops/intake_report.py cpp/gateway/ops/intake_phone.py "$app/"
install -m 0600 cpp/gateway/ops/intake-monitor/README.md "$app/README.md"
install -m 0644 "cpp/gateway/ops/intake-monitor/$unit" "$units/$unit"
systemctl --user daemon-reload
test "$(loginctl show-user "$(id -un)" --property=Linger --value)" = yes &&
  systemctl --user enable --now "$unit"
systemctl --user status "$unit" --no-pager
```

Future operators can read the installed runbook at
`~/.local/share/ai-gateway-intake-monitor/README.md`. Unexpected process failures trigger
a restart after 60 seconds. A successful end to the observation period leaves the unit inactive. To stop early and keep it disabled
across reboots, run `systemctl --user disable --now ai-gateway-intake-monitor.service`.
Use `systemctl --user enable --now ai-gateway-intake-monitor.service` to resume an
unfinished watch with its existing observation directory.

## Review results or reproduce a burst

```sh
app="$HOME/.local/share/ai-gateway-intake-monitor"
state="$HOME/.local/state/ai-gateway-intake-monitor"
python3 -B "$app/intake_monitor.py" report --state-dir "$state"
journalctl --user -u ai-gateway-intake-monitor.service --utc --no-pager -n 30
```

For an immediate live check, use the command below. The report accounts for these manual
bursts separately from the 28 scheduled bursts (84 scheduled requests over seven days).
To check the phone during a burst, have the conversation open first. Send a short
message when the command prints the UTC timestamp and `"sending": 3`. Record whether
the phone shows a sent turn, a retry banner, or a streaming reply.

```sh
python3 -B "$app/intake_monitor.py" burst --state-dir "$state"
```

For each request, `client_ok` records whether the probe received the expected streamed
answer. A full `passed` also requires the gateway to log HTTP 200, `response.completed`
and `delivered` for the same `request_id`. A client or server failure yields `failed`.
A successful client response with missing or inconclusive server evidence yields
`unverified`. Each result includes its UTC burst time, latency and release SHA when
available. A server can deliver an HTTP error, so `delivered` alone cannot establish
that inference succeeded.

To investigate memory growth, compare pre-burst, immediate and settled anonymous RSS
and allocator in-use bytes across bursts
on the same boot and gateway process. Use the five-minute samples for the trend between
bursts. Changes in process identity, service restarts and cgroup OOM counters help locate
interruptions in that trend.

For repeatable load against a sealed gateway with synthetic state and a loopback provider,
the existing isolated Codex benchmark exercises concurrent streams and allocator retention.
[Codex memory benchmark and burst commands](../../bench/codex_real/README.md)

## Correlate a phone send

At the phone, record the exact UTC time of the tap (including seconds), the thread UUID,
and what the UI did. On the VPS, substitute that UUID and timestamp below.

```sh
app="$HOME/.local/share/ai-gateway-intake-monitor"
python3 -B "$app/intake_phone.py" --thread "$thread_uuid" --at "$tap_utc" --window-seconds 60
python3 -B "$app/intake_monitor.py" report --at "$tap_utc"
```

Use ISO 8601 UTC, such as `2026-12-08T20:14:07Z`. The helper searches one minute either
side of the tap and reports retained thread turns, thread-associated HTTP requests and
gateway terminal records matched by request ID. If the stream was slow, widen the window
up to 300 seconds on each side. Check each section's status before interpreting an empty
result. A tap with no retained turn or HTTP request leaves no server-side proof that the
send reached the gateway. For a match, read `delivery_outcome` from the corresponding
`gateway.records` entry alongside `http_status` and `stream_terminal`. Compare the
server's recorded delivery with the observed phone UI, the retained turn and the HTTP
client record. A server-reported delivery alone cannot establish that the phone
rendered the reply. Compare the same window with the watch's nearby samples and burst outcomes.
The point-in-time report shows the latest observation at or before the tap. Run the
ordinary report after the burst to see its results. To inspect all recorded observations
near the tap, query the monitor database with UTC bounds:

```sh
sqlite3 -readonly "$state/observations.sqlite3" \
  "SELECT datetime(ts,'unixepoch'),kind,run,data FROM events
   WHERE ts BETWEEN unixepoch('$tap_utc')-300 AND unixepoch('$tap_utc')+300 ORDER BY ts,id;"
```

The directly replayable transport tests use synthetic data, a private Linux network
namespace, a real HTTP listener, and cases for silent streams and connections that
drop or keep sending heartbeats. From the source checkout run
`python3 -B cpp/gateway/ops/intake_monitor_test.py`.
