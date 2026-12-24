# Native runtime and package

The C++20 gateway lives on `development` and `main` and serves on Linux ARM64. The portable archive targets ARMv8-A with glibc 2.36 or newer.
The Apple Silicon archive supplies the offline version check and native development build. [Release packages](RELEASES.md)

## Build and package

Follow [CI.md](CI.md) to prepare the dependencies and run scoped release tests in Linux namespaces. To build an
installable archive from a committed Linux ARM64 checkout with Docker Buildx, use a new path outside the checkout.

```sh
bash cpp/gateway/packaging/portable/build.sh /var/tmp/uos-gateway-linux-arm64.tar.gz
bash cpp/gateway/packaging/portable/verify.sh /var/tmp/uos-gateway-linux-arm64.tar.gz /var/tmp/uos-gateway-proof
```

The archive contains the C++ executable, browser assets, both favicons, licenses, the launcher and package metadata.
On the target host, `seal.py` verifies the payload and binds the canonical loader and shared libraries to the release.
The local Arch CMake `package` target binds the building host instead. It takes a qualified release build and a new
`UOS_PACKAGE_OUTPUT` below the checkout's canonical `.data`. [Native build profile](BUILD.md) · [Install and seal](RELEASES.md)

The sealed directory contains `bin/uos-gateway`, `static/`, the favicons, `licenses/`, `ops/launch-native.sh`,
`runtime/launch-schema.json`, `package-info.json`, `build-profile.json`, `runtime-closure.json`,
`operator-closure.json` and `manifest.sha256`. The manifest covers every other regular file in relative path order.
The package metadata binds the build profile. The runtime closure records the interpreter, library paths and hashes,
and ELF version requirements. Seal into a new directory after a shared-library change. [Vendor registry](../cmake/vendors.json)

## Memory on small Linux ARM64 hosts

On Ubuntu ARM64 with a 540,000-row, roughly 1 GB SQLite fixture, the Release gateway used about 29 MiB resident at startup. One Codex session with a 535-model catalog and a 63 kB streamed request settled at about 55 MiB resident, including 23 MiB anonymous. Both readings stayed flat from 100 to 1,000 serial sessions, with a peak of about 68 MiB resident. Startup fixes glibc's mmap threshold at 128 KiB so freed large buffers can release their mappings.

Allow at least 90 MiB of RAM headroom for this serial workload on a small board, alongside memory for the OS and other services. Size additional headroom for concurrent streams and larger inputs, and leave disk space for the SQLite state and WAL. The Release benchmark enforces a 68 MiB post-trim resident budget after one catalog and 100 completions. [Codex memory check](../bench/codex_memory/README.md) · [Measurements](findings/cppgw-memory-20261121.md)

With the real Codex CLI and 512,231 fixture rows, the current Release gateway
used about 10–11 MiB anonymous after the first tool session and about 13 MiB
after 500 mixed sessions. The quiet runs peaked at about 45–46 MiB resident. Release shard 1
caps its 20-session check at 17 MiB anonymous and 58 MiB peak resident.
[Real-client benchmark](../bench/codex_real/README.md) · [Comparison](findings/cppgw-memory-2-20261121.md)

Native glibc service disables transparent huge pages for the gateway process
so the kernel keeps discarded heap pages out of RSS. A one-second timer checks
for at least 8 MiB in free arena chunks and anonymous RSS more than 5 MiB above
live allocator bytes. It calls `malloc_trim(0)` after allocator samples
stabilize, or under sustained pressure more than 24 MiB above live bytes.
The timer skips an unchanged post-trim sample and ends with the serving
lifetime. AddressSanitizer builds skip the trimming policy. The existing
seccomp policy permits `prctl`, `madvise`, `munmap` and `brk` under Landlock.
[Allocator measurements](findings/cppgw-memory-3-allocator-20261122.md)

### Process memory telemetry

`GET /health` and the request terminal log include a `memory` object. Its
`resident_bytes` and `anonymous_bytes` fields describe the gateway process.
Health uses Linux `smaps_rollup` when readable, and terminals use the fast
`statm` counters. On glibc, `allocator_in_use_bytes` includes active heap
blocks and direct mappings. `allocator_free_bytes` counts free allocator
blocks and `allocator_mmap_bytes` reports the directly mapped bytes. On macOS, all five process and allocator fields are present as null. The cache counters remain available.

Each named entry in `memory.caches` has an `entries` count and a retained
`bytes` estimate. Estimates include owned payload capacity where available.
SQLite reports pager bytes and estimates resident page count from the page
size. The counters expose sizes and counts. [Real-client measurements](findings/cppgw-memory-2-20261121.md)

`runtime_timers` counts queued timer states and their queue nodes.
`runtime_pending_promises` counts promises with waiting reactions. Its byte
estimate includes promise bookkeeping and reaction slots. The two estimates
exclude data owned by callbacks and derived promise states.
[Live heap measurements](findings/cppgw-memory-4-live-growth-20261123.md)

## Input limits

The shared constants in [limits.hpp](../include/uos/rt/limits.hpp) record the target defaults. The enforced limits below apply at the parser, library or transport boundary. Keep smaller existing limits on the same operation and record a larger allowance only for a proven application flow. Map failures to the boundary's established status, close code or exception. Source wiring and executed acceptance are recorded separately below.

| Boundary                  | Target default                                | Enforcement and qualification                                                                                                                                                                                                                                                                      |
| ------------------------- | --------------------------------------------- | -------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------- |
| HTTP header block         | 32 KiB                                        | The server refuses heads above 16,408 bytes or 198 fields with 431. The WebSocket client handshake head caps bytes at 16 KiB. Fetch uses a 1.5 MiB buffered-head guard.                                                                                                                            |
| HTTP request body         | 16 MiB of wire bytes                          | The application JSON reader and Decisions measure declared and received wire bytes. Decisions maps oversize to HTTP 413. Passkey, System One and live-call routes keep their lower caps of 64 KiB, 256 KiB and 1 MiB respectively.                                                                 |
| WebSocket message         | 16 MiB                                        | `Receiver::haveLength` checks cumulative frame lengths before reading payload bytes. The Beast adapter uses 100 MiB by default, with 4 MiB for live sideband, 1 MiB for the Codex supervisor and 64 KiB for native auth. [Stage 2a results](findings/cppgw-integrate-s2a-20261118.md)              |
| WebSocket idle            | 60 s                                          | Stage 2a exercises the existing handshake and close timers. The generic post-upgrade idle deadline still needs implementation and qualification.                                                                                                                                                   |
| Regex                     | 4 KiB pattern, 1 MiB generic subject, subject-sized work budget | QuickJS-ng libregexp uses a bounded count of interrupt callbacks, with larger subject allowances for fixed application patterns. [Regex limits](SECURITY-LIMITS.md#regular-expressions) |
| JSON document and nesting | 16 MiB of decoded UTF-8, depth 128            | simdjson applies both limits. A raw parse rejection raises `SyntaxError`. Request adapters preserve each route's error mapping. The image-edit exception follows below.                                                                                                                            |
| Passkey CBOR              | 1 MiB, depth 8                                | QCBOR and its adapter enforce both bounds and strict CTAP2 canonical form. The outer passkey request also has a 64 KiB cap.                                                                                                                                                                        |
| X.509 inputs              | 64 KiB per certificate, 256 KiB per chain     | The OpenSSL adapter validates DER structure and uses the existing 16 MiB input, 100-level nesting and 10,000-element limits. The tighter certificate and chain defaults still need qualification.                                                                                                  |

**Documented exceptions.** Image edits keep a wire and decoded JSON allowance of 70,953,644 bytes (about 67.7 MiB) for a 50 MiB image plus Base64 and metadata, and a 64 MiB wire limit for multipart. The route supplies the larger JSON allowance in C++ and compares the original wire size and decoded text separately. Overflow after UTF-8 decoding maps to invalid JSON through the existing body adapter. Sentinel capture keeps its independent 32 MiB storage cap even when the image request is admissible.

The WebSocket limit fixture sets a 1,024-byte message budget and verifies zero delivery and the route-defined 1011 close when a continuation header declares too many bytes. The fixture passed under Release and ASan on Linux ARM64. [Stage 2a results](findings/cppgw-integrate-s2a-20261118.md#test-decisions)

After each integration, update its row with the actual source entry point, effective limits and exception, boundary-test outcome and exact binary or tree. The final package includes the resulting table. [v40 implementation scope](/tmp/claude-1002/prod/assignment3/runtime/limits-v40/runtime-table.md)

## Failed request diagnostics

Use the gateway request ID to look up a failed request. Authenticated inference failures retain the received request body in the encrypted Sentinel store, including invalid JSON and streams that fail after HTTP 200. A cancelled or interrupted delivery can produce a diagnostic even when it has no replayable upstream trace. Authentication failures use metadata only. Live call diagnostics retain a projection of session fields to keep transport credentials private.

Payloads expire after 48 hours and share the existing 1 GiB retention budget. Requests that exceed the capture limit or end before the body arrives have an omission reason. On the VPS, `sentinel-gateway-replay inspect REQUEST_ID` reports the capture status and verified body size and digest. Use its explicit body export option for private access to the bytes.

## Launch and state

The executable serves with `--runtime-manifest <absolute-path>`. The launch manifest selects
`uos-gateway-launch-v1`, the canonical `packageRoot` and private `stateRoot`, the lowercase
`packageManifestSha256`, `hostname` equal to `127.0.0.1`, and an integer `port` other than 8000.
Port 7999 requires `DENO_TIMELINE=production`, a configured administrator token and the self-hosted runtime. Fixture and authentication follower startup require a separate port.
On port 7999 the Linux launcher also requires Landlock ABI 9 or later and the existing owner-private Codex home and local daemon control directory. It grants file reads under the primary Codex home and pathname socket resolution in the dedicated daemon directory.
Use disjoint package and state roots. The launch file must be owner-private, regular and singly linked. The
state root and its existing `.data` directory must be canonical and owner-private. [Launch schema](../runtime/launch-schema.json)

The launcher also accepts `<absolute-manifest-path> --import-codex-auth-from <absolute-state-directory>` in follower mode. This one-shot command verifies the same package, applies Linux confinement, and reads the source database under a read-only grant. It uses the Codex usage endpoint to validate incoming access tokens before updating the stopped follower's auth pool. [Side-by-side procedure](CUTOVER.md#running-side-by-side-on-one-host)

### Linux confinement

The synchronous bootstrap verifies the launch and package manifests, the executing binary, and the host-library closure. It loads the configured TLS trust stores, applies confinement, and installs the existing seccomp filter before starting the HTTP transport, event loop, or SQLite worker. In the default policy, the package and selected host runtime paths are readable and only `stateRoot/.data` is writable. Seccomp is thread-synchronized and denies subprocess execution by default. The reviewed launcher and its environment control the resources available before enforcement.

The default policy requires Linux ARM64 with Landlock ABI 8 or newer and applies the existing filesystem policy using Landlock thread synchronization. On a host with ABI 3–7, the operator can explicitly enable the reduced policy. Every mode requires seccomp with thread synchronization.

```sh
UOS_GATEWAY_ALLOW_REDUCED_CONFINEMENT=1 /absolute/path/to/package/ops/launch-native.sh /absolute/path/to/launch.json
```

For a service launch, put the assignment in the approved `EnvironmentFile=`. For a fixture unit that constructs its environment with `env -i`, supply the assignment explicitly. The launcher reads the exact value `1` from its process environment during bootstrap. It queries the ABI from Landlock itself, so kernel backports and kernel configuration determine the available controls.

| Landlock ABI | First Linux release | Protections with the opt-in                                                                                        |
| -----------: | ------------------: | ------------------------------------------------------------------------------------------------------------------ |
|          1–2 |                   — | Startup refuses                                                                                                    |
|            3 |                 6.2 | Filesystem restrictions, including rename/link and truncation, plus seccomp TSYNC and Landlock inheritance         |
|            4 |                 6.7 | ABI 3 protections plus TCP bind and connect restrictions                                                           |
|            5 |                6.10 | ABI 4 protections plus device `ioctl` restrictions                                                                 |
|            6 |                6.12 | ABI 5 protections plus scoping for abstract Unix sockets and signals                                               |
|            7 |                6.15 | ABI 6 protections. The kernel also supports audit controls. The launcher uses the kernel's default audit settings. |
|            8 |                 7.0 | ABI 6 protections with Landlock TSYNC                                                                              |
|           9+ |                 7.1 | ABI 8 protections plus the existing restriction on pathname Unix socket lookup                                     |

On ABI 3–7, the bootstrap verifies in `/proc/self/task` that it is the sole thread. The later resolver and SQLite threads inherit its Landlock domain. On ABI 4 and newer, the opt-in TCP policy permits binding the validated listener port, including `0` for kernel assignment. Outbound TCP permits DNS on port 53 and the gateway's HTTPS and WSS upstreams on port 443. An isolated fixture instead gets its verified loopback mock port. Landlock checks port numbers, so redirects to other TCP ports are denied under this policy.

The startup log and `LinuxPermissionsReceipt` report the queried ABI, active controls, and missing controls. A Pi with ABI 3 reports the filesystem filter, thread inheritance, and seccomp TSYNC as active. It reports TCP port controls, device `ioctl` restrictions, Unix socket controls, signal scoping, and Landlock TSYNC as missing. [Linux Landlock documentation](https://docs.kernel.org/userspace-api/landlock.html)

For an ARM64 kernel whose ABI query returns `ENOSYS` or `EOPNOTSUPP`, put `UOS_GATEWAY_ALLOW_NO_LANDLOCK=1` in the supplied hardened unit's `EnvironmentFile=`. A kernel reporting any Landlock ABI follows the existing Landlock rules. Startup on an absent kernel checks the read-only system and release mounts, the masked home directories and secret locations, the non-root user, empty capability sets, and `NoNewPrivileges` from inside the sandbox before opening SQLite or binding the listener. It then installs the default seccomp filter and logs one warning about the absence of Landlock and gateway outbound TCP port restrictions. [Hardened systemd unit](../ops/uos-gateway-native-no-landlock.service) · [Raspberry Pi setup](RASPBERRY-PI.md#start-under-systemd-without-landlock) · [Security limits](SECURITY-LIMITS.md#service-manager-confinement)

`GET /health` reports `confinement` as `landlock` for ABI 8+, `landlock-reduced` for ABI 3–7 with the reduced opt-in, or `service-manager` for the verified systemd confinement on a kernel without Landlock.

After enforcement, the gateway changes cwd to `stateRoot`, sets `SQLITE_TMPDIR` to the private `.data`, and
serves immutable assets from `packageRoot`. The linked C++ SQLite store opens the existing
`.data/kv-bun.sqlite3` after startup checks privacy and the store checks the `bun-jsc-v1` marker. The legacy
`.data/kv.sqlite3` stays in its original custody. SIGTERM or SIGINT drains requests and durable writes, then
closes telemetry and KV. [Durable KV](rt/kv-durable.md)

The only optional manifest field is `fixture:{syntheticOrigin:"http://127.0.0.1:<assigned-port>"}`. It requires a non-deploy runtime, gateway port 0, a real no-outbound network namespace, private task state and a loopback scripted upstream. `DENO_TIMELINE=production` is permitted inside these fences so the fixture exercises ordinary authentication instead of the source's legacy local-hostname bypass; deployment markers remain forbidden. The fixed DeepSeek completion URL maps to `/chat/completions`, the two Lithos URLs map to `/lithos/chat/completions` and `/lithos/models`, Codex maps to `/codex`, and live WebSocket sideband maps to `/live`. The real transport rejects unmapped initial destinations and forces the existing `redirect:"error"` mode for every fixture fetch, so a scripted-upstream redirect cannot introduce a second destination. Normal transport redirect behavior is unchanged. Provider request schemas and authentication are unchanged. Routing ownership lasts through the full serve lifetime. An initial fixture requires an empty `.data`; after all immutable and OS checks it exclusively writes a mode-0600 binding marker. Reopen requires that exact owner-private marker binding schema, package-manifest hash, stateRoot and syntheticOrigin. Markerless nonempty state is refused. This provides no authority to read production state.

## Environment

The gateway reads the process environment supplied by the approved launcher. For systemd, use an explicit
owner-controlled `EnvironmentFile=`. The binary does not discover dotenv files. The following switches include
the process flags and the environment read by the native build and test tooling.

| Switch | Default | Effect |
| --- | --- | --- |
| `UOS_GATEWAY_ALLOW_REDUCED_CONFINEMENT` | Unset | Exact value `1` opts in to the available Landlock policy starting at ABI 3. Startup still requires seccomp TSYNC. |
| `UOS_GATEWAY_ALLOW_NO_LANDLOCK` | Unset | Exact value `1` permits startup with verified service-manager confinement and seccomp TSYNC only when the Landlock ABI query returns `ENOSYS` or `EOPNOTSUPP`. |
| `UOS_GATEWAY_UPSTREAM_AUTH_FOLLOWER` | Unset | Exact value `1` serves Codex with the local KV auth pool, disables credential refresh, admin writes to the auth pool, the Codex app-server connection and Antigravity. |
| `UOS_GATEWAY_UPSTREAM_AUTH_LEADER_STATE` | Unset | Canonical absolute path to a separate same-host leader state root. Requires `UOS_GATEWAY_UPSTREAM_AUTH_FOLLOWER=1`. The follower can adopt validated Codex logins from the live leader database. [Read access and health fields](#live-codex-login-for-followers) |
| `UOS_GATEWAY_ENABLE_ANTIGRAVITY` | Retired | No effect. Gemini availability follows the KV subscription pool; this former opt-in is ignored. |
| `UOS_GATEWAY_ARTIFICIAL_ANALYSIS_API_KEY` | Unset | Optional key for the gateway-owned `ubiquity/orchestrator` ranking. It is sent only to `artificialanalysis.ai`; the gateway caches the last good ranking in KV and orders unscored live catalog candidates by release timestamp and exact ID when unset or unavailable. |
| `UOS_GATEWAY_LIQUID_MONTHLY_USD_CAP` | `2` | Hard monthly cap in USD for the pinned Liquid Decisions model. `0` disables Liquid dispatch; invalid or absent values use `2`. |
| `UOS_GATEWAY_ACTIVE_BUILD` | Set by `build.py` (compiler wrapper falls back to its working directory) | Locates the active profile owner and generated test registry. |
| `UOS_GATEWAY_BUILD_DIR` | Set by the native build owner | Selects the CMake presets' build directory. |
| `UOS_GATEWAY_BUILD_EVIDENCE` | Required and set by the build owner | Locates native build receipts and instruction snapshots. CMake refuses direct configuration without it. |
| `UOS_GATEWAY_BUILD_PROFILE` | Set by the native build owner | Identifies the selected profile for compiler and link admission checks. |
| `UOS_GATEWAY_CCACHE` | Empty when the owner disables caching | Selects the ccache executable for the compiler wrapper. |
| `UOS_GATEWAY_INSTRUCTION_SNAPSHOT` | Unset | Carries the reviewed instruction snapshot to bounded build or test subprocesses. |
| `UOS_GATEWAY_NOTES_SHA256` | Unset (required with an inherited reviewed snapshot) | Binds the instruction snapshot to the reviewed hash. |
| `UOS_GATEWAY_OUT` | `.data/cpp-gateway` under the repository | Selects output for the legacy single-test shell driver. |
| `UOS_GATEWAY_RESOURCE_LOG` | Unset | Selects the supervisor resource log for build and test admission. |
| `UOS_GATEWAY_RUN_ID` | Set by the build or test owner | Binds instructions and resource receipts to an invocation. |
| `UOS_GATEWAY_TOOL_ROOT` | Set by the native build owner | Selects the qualified compiler and dependency root for the native CMake profile. |
| `UOS_GATEWAY_TOOL_VIEW` | Set by the build owner | Selects the CMake profile's task-owned tool wrappers. |

| Environment surface              | Existing names                                                                                                                                                                                                                                                        |
| -------------------------------- | --------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------- |
| Runtime and identity             | `DENO_DEPLOY`, `DENO_DEPLOYMENT_ID`, `DENO_REGION`, `DENO_TIMELINE`, `DENO_DEPLOY_BUILD_ID`, `DENO_DEPLOY_APP_SLUG`, `DENO_DEPLOY_ORG_SLUG`                                                                                                                           |
| Gateway and native authority     | `UOS_AI_TOKEN`, `DENO_DEPLOY_TOKEN`, `CODEX_AUTH_JSON_B64`, `CODEX_HOME`, `HOME`, `UOS_AI_KERNEL_PUBLIC_KEY`                                                                                                                                                          |
| Provider credentials and scope   | `DEEPSEEK_API_KEY`, `SURPLUS_API_KEY`, `METERED_API_KEY`, `OPENLUX_API_KEY`, `OPENROUTER_API_KEY`, `CEREBRAS_API_KEY`, `LITHOSAI_API_KEY`, `VOYAGEAI_API_KEY`, `CLAUDE_API_KEY`, `CLAUDE_CODE_OAUTH_TOKEN`, `CLAUDE_CODE_WORKSPACE_ID`, `CLAUDE_CODE_ALLOWED_KEY_IDS`, `UOS_GATEWAY_ARTIFICIAL_ANALYSIS_API_KEY`, `UOS_GATEWAY_LIQUID_API_KEY` |
| Capture, TLS and process helpers | `SENTINEL_REPLAY_KEY`, `SSL_CERT_FILE`, `NODE_EXTRA_CA_CERTS`, `NODE_TLS_REJECT_UNAUTHORIZED`, `PATH`, `TMPDIR`, `TMP`, `TEMP`; startup supplies the existing SQLite-library variable `SQLITE_TMPDIR`                                                                 |

OpenSSL also reads its standard trust-store environment. The native TLS adapter retains its existing environment
names for client compatibility. Provider test environments use fresh home and temporary directories, synthetic
credentials and loopback mocks. [Test isolation](CI.md)

### Live Codex login for followers

The leader can run either gateway implementation on the same host with a marked `bun-jsc-v1` database on a local filesystem. The follower keeps its own initial copy of state. A startup check and later inference requests can adopt newer credentials for matching accounts after the same account-bound Codex usage check as the stopped import. Requests trigger another check when a bearer enters the two-minute JWT renewal margin or when Codex rejects it. Concurrent checks share one attempt and starts are at least five seconds apart. New logins are saved in the follower's auth pool. Account membership, slot order, quotas, API keys and other KV records stay with the follower. The leader handles OAuth renewal.

The follower's service user needs directory traversal and read access to the leader's `.data/kv-bun.sqlite3`, `kv-bun.sqlite3-wal` and `kv-bun.sqlite3-shm`. In Landlock mode the grant is read-file access below the leader's `.data` directory. File grants bind to inodes, and SQLite can recreate either sidecar when the leader restarts. The directory grant follows new files there without permitting enumeration or writes. Keep the directory inode in place across leader restarts. If the directory itself was absent when the follower started or was replaced, restart the follower after it is available. [Confinement limits](SECURITY-LIMITS.md#live-leader-state)

Pinned SQLite 3.54.0 uses `mode=ro` for the main file. Its Unix VFS normally tries opening or creating the WAL read-write and can try the same for shared memory. The live reader forces read-only opens for the main file and WAL and uses `readonly_shm=1` for a read-only shared-memory mapping. Directory write permission is unnecessary. The reader issues a single indexed SELECT and closes the connection before validation. Its busy timeout is five milliseconds and the WAL lock path also stops retrying after a ten-millisecond budget. It prohibits file creation, delete operations and checkpoint-on-close, and rejects a WAL index that would require recovery. The `immutable=1` option would ignore live WAL changes and is reserved for the stopped import.

A clean checkpointed database can be read after the leader closes and removes both sidecars. While a WAL exists, the follower needs a readable WAL and an initialized, readable shared-memory index. A missing or unreadable sidecar, a stale index left by an interrupted writer, or a leader requiring exclusive WAL access can prevent a safe read. The follower keeps its last saved login, and a later inference request can try again. A login still within its JWT lifetime can serve during the renewal margin unless Codex rejects it.

On a configured follower, `GET /health` adds `upstream_auth.leader_state`, `leader_last_success_age_ms` and `leader_last_read_outcome`. The age measures time since the last completed `ok` or `unchanged` check and is `null` before the first success. `ok` means the follower saved a validated replacement. `unchanged` means the checked pool offered no newer matching credential. Other outcomes are `busy`, `unreadable` and `invalid`. The existing `earliest_access_token_expires_in_ms` is the time to the earliest known local expiry, `0` for an expired token or `null` when expiry is unavailable. [Same-host setup and cutover](CUTOVER.md#running-side-by-side-on-one-host)

### Metered provider access

Metered upstreams are denied by default for every API key. The metered set is `openrouter`, `venice`, `deepseek`, `lithos`, `cerebras`, `surplus`, `metered` (OpenLux; `openlux` normalizes to it), `liquid` and the paid `voyage` embeddings provider. A denied dispatch returns HTTP 403 with error code `metered_route_not_allowed` before any provider transport. The synthetic `ubiquity/deepseek-flash` waterfall filters each hop, so an allowlist cannot fall through to an unapproved hop.

Administer the policy with the existing administrator token:

```sh
curl -H "Authorization: Bearer $DENO_DEPLOY_TOKEN" http://127.0.0.1:7999/admin/metered-access
curl -X POST -H "Authorization: Bearer $DENO_DEPLOY_TOKEN" -H "Content-Type: application/json" \
  http://127.0.0.1:7999/admin/metered-access \
  -d '{"key_id":"<api-key-id>","allowlist":[{"provider":"openrouter","model":"google/gemini-neo"}],"monthly_limit_usd":5}'
curl -X DELETE -H "Authorization: Bearer $DENO_DEPLOY_TOKEN" \
  "http://127.0.0.1:7999/admin/metered-access?key_id=<api-key-id>"
```

`allowlist` accepts only exact `(provider, model)` pairs. It is stored at `uos_ai/metered_access/v1/<key_id>` and is cached for five seconds. The optional `monthly_limit_usd` is a non-negative number or `null`; before dispatch the gateway compares it with the key's settled `paid_fallback_spent_microcredits + paid_fallback_reserved_microcredits` and returns HTTP 403 `metered_monthly_cap_exceeded` when exhausted. That accounting covers gateway-settled metered and Surplus charges; the allowlist remains the primary control for direct providers that do not report a settled cost.

The Codex, Claude Code and Gemini subscription providers are unaffected. The Codex model picker whitelist is a catalog visibility filter and is not an access control for direct model requests or the synthetic `ubiquity/orchestrator` route; the orchestrator derives its candidates from enabled provider catalogs and does not fail when the picker whitelist is absent, null, empty, malformed or unreadable. The Liquid decisions route is a separate owner-approved exception owned by its own branch.

### Liquid Decisions

When `UOS_GATEWAY_LIQUID_API_KEY` is set, `POST /v1/decisions` serves the pinned `~liquid/d1-ultra-latest` alias directly from Liquid's native TypeSafe System One endpoint at `https://api.liquid.ai/decisions/v1/systemone`. The gateway maps `~liquid/d1-ultra-latest`, `liquid/d1.3-ultra`, `liquid/d1.3-ultra-20261130` and `d1.3-ultra` to Liquid's exact `d1.3-ultra` model. No other decision model, route, provider selection id or synthetic waterfall can read the key. With the key absent the existing OpenRouter Decisions behavior is unchanged; with it present the pinned model never falls back to OpenRouter.

The native Liquid request drops OpenRouter-only metadata (`provider`, `session_id`, `trace`, `user`) and forwards only `model`, `state` and `questions`. State-contained image parts remain valid. The adapter has a 20-second total deadline, retries one 5xx response, and returns the upstream `answers` and `usage.cost` unchanged under `x-uos-upstream: liquid`.

`UOS_GATEWAY_LIQUID_MONTHLY_USD_CAP` is checked before dispatch against the gateway's monthly `provider_liquid` micro-USD KV accounting. A successful response's `usage.cost` is settled after completion. A reached cap returns 402 `liquid_monthly_cap_reached`; unavailable or malformed accounting fails closed with 503 `liquid_usage_unavailable`. Successful decisions emit the non-prompt journal event `decisions_provider` with `provider=liquid`.

### Gemini subscription

The Gemini provider is normal gateway behaviour. `gemini-4-neon` (low/medium/high/xhigh) and `gemini-3.8-flash` (low/medium/high) are advertised on Responses and Chat Completions whenever the durable subscription pool has at least one enabled Gemini account. There is no opt-in flag. `UOS_GATEWAY_ENABLE_ANTIGRAVITY` is retired: setting it to any value, including `1`, changes nothing. The client sends the usual reasoning effort (`reasoning.effort` or `reasoning_effort`); the adapter selects the matching upstream tier and `thinkingLevel`. Legacy tier ids remain resolvable but are not advertised.

Follower mode still excludes Gemini. A follower serves the leader's Codex pool and deliberately disables credential refresh and admin writes; the Gemini active subscription is a separate gateway-owned durable lease. A follower therefore reports the provider as unavailable instead of racing a leader for the same account.

Add or replace an account with the existing authenticated admin mutation. The page is Providers → Google Antigravity (Gemini) → Add account; it accepts a pasted credential document. The same payload can be sent to `POST /admin/subscriptions/gemini/accounts`:

```json
{
  "account_id": "gemini-main",
  "access_token": "...",
  "refresh_token": "...",
  "oauth_client_id": "....apps.googleusercontent.com",
  "oauth_client_secret": "...",
  "expiry_ms": 0,
  "email": "optional@example.com",
  "label": "Optional label"
}
```

`account_id` is derived from `email` or `label` when omitted. A client id and secret must be supplied together; both are optional when `UOS_GATEWAY_GEMINI_OAUTH_CLIENT_ID`/`_SECRET` is the installed-application fallback. The stored credential lives only in the durable KV roster at `uos_ai/subscription_pool/v1/gemini/roster`. The access token, refresh token and client secret are never returned by account views, health or admin responses. Rotate by posting a replacement with the same `account_id`, or use the account's explicit Refresh action after updating the stored credential. Remove with `DELETE /admin/subscriptions/gemini/accounts/<account_id-or-hash>` or the account's Remove button. Disable, enable and activate use the same account routes as the other subscription providers.

The gateway owns the refresh. It posts the stored refresh token to `https://oauth2.googleapis.com/token` and persists the rotated access token, expiry and any rotated refresh token to the KV roster for every account source under the existing per-account lease and compare-and-set discipline. It retries once on a 401. A rejected refresh reports `gemini_auth_rejected`; replace the account through the admin mutation. A `kv` account never reads or writes anything under `$HOME/.gemini`.

An existing roster account with `source: "cli-shared"` is adopted once when its token file and an OAuth client are readable and valid. The client may already be stored on the account, come from the environment, or come from the owner-private `$HOME/.gemini/antigravity-cli/oauth-client.json`. Adoption stores the refresh token, client id and client secret in the roster, changes the source to `kv`, records `cli_shared_adopted`, and stops reading or writing the legacy files. If the file or client is missing, the account and its models remain visible and health/admin report `gemini_credential_file_missing` or `gemini_oauth_client_missing`. A valid legacy token file can still be imported once when the roster key is absent, but that path is migration-only and immediately adopts when a client is available. The hardened unit masks the home directory, so production migration normally uses the admin mutation.

The adapter posts a native Gemini request to `https://daily-cloudcode-pa.googleapis.com/v1internal:streamGenerateContent?alt=sse` with the CLI's user agent. Responses are SSE; text, `thoughtSignature` markers and native `functionCall` parts are read from the stream, and declared OpenAI tools become `functionDeclarations`. Replayed calls send the recorded signature, or `skip_thought_signature_validator` when a client did not preserve one. No child process runs. [Official CLI documentation](https://antigravity.google/docs/cli/) remains only background for the wire shape.

Admin Analytics shows the measured subscription buckets from `v1internal:retrieveUserQuotaSummary` and exposes an explicit refresh. Quota also refreshes after each served turn.

### Signing in when the credential is missing

The gateway never runs the CLI, so a missing or rejected credential is repaired from a trusted host with `ops/gemini-antigravity-auth.sh`. It performs a real CLI sign-in, imports the session from the login keychain, posts it through the authenticated admin upsert, activates the account, forces a refresh and sends one live `gemini-4-neon` turn. Phases, configuration, the human callback step and each failure mode are documented in [ops/README.md](../../../ops/README.md). Two facts it encodes: this CLI build stores the session in the login keychain rather than the JSON token file, and the subscription offers Gemini 4 Neon/Carbon/Hydrogen only, so `gemini-3.8-flash` returns `Requested entity was not found`.


## Synthetic orchestrator

`ubiquity/orchestrator` is one gateway-owned Codex and Claude Code subscription route. Its pool is derived from the enabled, visible live provider catalogs rather than a static candidate list: every strict stable family ID (`claude-<family>-<numeric components>` or `gpt-<numeric components>-<family>`) contributes its newest numeric version, while an eligible conversation pin can retain an older version from the same catalog family. Trailing tags, effort suffixes, dated variants, hidden Codex rows and Google/Gemini are excluded. The gateway uses the raw provider context limit when known. Candidates with unknown limits remain in order. There is no static cold-catalog fallback. Candidate order is the Artificial Analysis intelligence index, with unscored candidates ordered by catalog release/created timestamp and exact ID. Ranking is lazy, cached at `["uos_ai","orchestrator_ranking","v1"]` for 24 hours, and never installed as a timer or cron; no key is needed when usable cached scores or a deterministic unscored order exist.

When `UOS_GATEWAY_ARTIFICIAL_ANALYSIS_API_KEY` is configured, ranking fetches up to eight pages, follows `has_more` and `total_pages`, stops on empty data, aborts the refresh on any page failure, and stores at most the 64 highest valid scores deterministically. A live strict stable ID without a score triggers an early refresh only after the cached ranking is at least one hour old; at most one refresh attempt occurs per hour, and a failed fetch retains the last-good ranking. The admin Codex model whitelist remains a catalog visibility filter; it does not gate orchestrator execution, and absent, empty, malformed or unreadable whitelists do not reject the route. The four `ubiquity/*-latest` aliases resolve their built-in numeric families from the same live visible catalogs without requiring the concrete resolved ID in the whitelist; their catalog rows are published only when the alias ID itself is selected.

Per-model availability state is stored at `["uos_ai","orchestrator_model_health","v1"]`. Claude rate limits are enforced by the subscription pool using account and model evidence. A Codex `429` stores the upstream `retry-after` deadline, `auth` stores the provider account generation, `model_not_found` stores 24 hours, and transient upstream failures get a short bounded cooldown. Updates re-read the row and commit with a versionstamp check, with bounded retries. Before dispatch, Codex candidates are checked against the current account/catalog evidence, and Claude candidates against the cached Claude model catalog and account/principal state. A candidate is skipped with a 24-hour `model_not_found` only when a non-empty, fresh provider catalog definitively lacks the id; a cold, empty, stale or failed catalog read leaves it eligible. A dispatch-time `404` is a short upstream cooldown, never `model_not_found`. A Claude candidate whose subscription quota is exhausted returns its provider `429` with the quota reset as `Retry-After` when the caller has no paid continuation. Conversation affinity uses a mutex-protected seven-day, 4,096-entry process-local first-level cache and durable sharded KV rows keyed by the same `prompt_cache_key` or Codex thread/session key, storing only the model and expiry/LRU timestamps so pins survive a worker handoff while KV failures fail open. Pin reads and writes share a 100 ms advisory budget; a timed-out or superseded update cannot replace a newer local or persisted pin. Repeated same-model turns reuse a row refreshed within one hour without reading or rewriting KV, while a model change writes immediately. A stale pin cannot reintroduce a model that is absent from the catalog or ineligible for its family, and a forced model switch strips `previous_response_id` and provider-specific reasoning input items.

The synthetic catalog advertises the union of the resolved pool's normalized reasoning tiers, with the closest tier to `medium` as default (the lower tier on a tie), mapping `ultra` to `max` and clamping each request to the closest advertised candidate tier. `none` and `minimal` are accepted and clamped; an unknown effort is still rejected. The context window is the largest known live limit in the current pool, capped at 1,000,000 tokens. The catalog keeps the existing 95 percent effective window and normal auto-compaction calculation. The ranking record persists the resolved contract, and cold catalog reads restore it with the same cap. With no known limit or restored contract the advertised window defaults to 1,000,000 tokens. The synthetic route disables the ordinary paid fallback for every candidate, including when the caller's context otherwise enables it.

Fallback is allowed only before response headers, a first byte, or a semantic item is committed. The native early-SSE header commit is disabled for this synthetic id, and SSE responses are buffered until semantic output or a terminal event. The gateway skips a candidate before dispatch when an estimable text prompt exceeds its live window and tries uncertain prompts in order. Candidate HTTP 400, 413 and 422 rejections before semantic output advance to the next candidate without a cooldown. If every available attempt rejects the request, the orchestrator preserves the original client error from the highest-ranked rejecting candidate. Gateway request validation runs before candidate dispatch. Chat omits empty instructions, and the Claude Messages adapter drops empty system text blocks. If every available candidate exceeds context, the gateway returns `context_length_exceeded` using the Responses compaction event for native Codex streams and an OpenAI HTTP error for other callers. A request-specific context miss leaves its conversation pin intact, and a fallback after a higher-ranked request rejection does not acquire a pin. The catalog advertises both Responses and Chat Completions while keeping the conservative shell/function tool shape and omitting apply-patch, web-search and parallel-tool claims. Enabling `ubiquity` in provider selection remains the route switch.

`request_terminal` carries an `orchestrator` object for these requests, correlated by `request_id` and emitted only when the orchestrator route handled the request. `ranking_source` is `artificial_analysis` when the Artificial Analysis API supplied the effective scores, `kv` when the stored `["uos_ai","orchestrator_ranking","v1"]` rows supplied them, and `builtin` when no scores exist or no candidate pool was available before ranking. `ranking_scored` counts the scored candidates and is zero when ranking was not evaluated. `pin` reports `state` (`none`, `applied`, `already_first`, `not_in_plan` or `not_evaluated`), the pinned model and its zero-based index in the filtered plan before rotation. `candidates` lists the post-pin decision order first, each with `model`, `provider`, `outcome` (`served`, `attempted`, `skipped` or `not_reached`) and `reason`, followed by candidates filtered out before the loop in ranking order with their skip reasons. Attempt reasons reuse the failure classes from `attempted_providers`; skip reasons are `provider_disabled`, `codex_accounts_unavailable`, `codex_catalog_missing`, `codex_model_unavailable`, `claude_accounts_unavailable`, `claude_key_not_allowed`, `claude_catalog_missing`, `cooldown`, `context_window` and `request_aborted`. A disabled route or an empty enabled-catalog pool returns HTTP 503 with an empty candidate list, `ranking_source` `builtin`, `ranking_scored` zero and `pin.state` `not_evaluated` without dispatching upstream. `served_model` names the candidate that delivered the response. The object never contains the conversation key, credentials or raw prompts, and adds no response header.

## Synthetic worker

`ubiquity/worker` selects a model and reasoning effort for Responses and Chat Completions from live Codex and Claude Code subscription catalogs and the eligible DeepSeek Flash waterfall. The gateway must be enabled in provider selection. Subscription candidates pass the ordinary account and catalog checks. Claude worker attempts use OAuth subscription credentials. A mixed pool can serve a worker on a healthy active OAuth account or select an eligible OAuth account when the ordinary pool rules permit replacement, with a generation check. A healthy Console-backed active account stays in place and the worker moves to another candidate without dispatching a Claude request. The worker ranks and tries subscription candidates first. It considers the DeepSeek route only when the caller's key permits paid continuation and explicitly authorizes an exact provider and model. The subscription plan must be complete and each eligible subscription must return authoritative current unavailability before any metered attempt. Missing discovery evidence, context or effort skips, and transient failures without proof leave the metered route unused. Ordinary key limits, provider quotas, request validation, and context checks still apply. Fallback stops at semantic commitment or a final caller or key-policy error.

When an effort is supplied, the gateway selects the supported effort for each candidate or omits that candidate when the requested `none` is unavailable. With effort omitted, it starts from the provider default and considers alternative advertised tiers when it has a tier benchmark or enough comparable observations. Artificial Analysis intelligence and output throughput are cold-start proxies. A version-matched DeepSeek score establishes the comparison floor when available. Unknown scores remain eligible, and below-floor candidates stay available behind the qualified candidates.

Delivery observations are process-local and bounded to six hours, 16 groups per route and 128 routes. Comparisons use provider, model, effort, funding type and comparable request shape, with at least three observations. When Codex supplies valid turn metadata, the gateway groups repeated requests on the same key and route within that turn. Other requests each form a group. Measurements include delivery rate, elapsed time, and fresh input, cached input, cache writes and output tokens when reported. A delivered request or turn is a proxy for useful work. It cannot measure task completion, correctness, or cross-provider work that falls outside its group.

The gateway compares actual metered charges per delivery only when all candidates in the comparison have complete charge data in the same unit. The live charge signal currently comes from billed Surplus microcredits. Missing charges remain unknown. Subscription capacity, time and token use carry opportunity cost without a per-request billed estimate. The `worker` object on `request_terminal` reports the benchmark source, candidate evidence and outcomes, verified serving route, and observed delivery and charge. It omits raw prompts, credentials and turn identifiers.

## Mac listener handoff

Run an authorized Mac release from a clean checkout of the candidate commit with `bash ops/deploy-mac-gateway.sh --archive <verified-archive>`. The deploy script verifies and stages the immutable package before activation, records the previous release, and requires both exact-release health and verified listener ownership. Use `--dry-run` to stage the verified release while leaving the current listener in place.

The first deployment from a legacy gateway restarts the existing LaunchAgent. After that migration, the LaunchAgent's supervisor holds the public socket, asks the old worker to drain, waits for it to release the database writer lock, and starts the candidate on the same socket. New connections can queue during the transition. Existing streams may finish on the old release. A worker still busy at the drain deadline keeps serving and the deploy exits 22. Handoff v2 waits for the retiring worker to release the writer before starting a replacement, with bounded retirement and deferred recovery if the writer remains held. If the selected environment changes or cannot be verified, the deploy keeps the prior release selected and exits 23. Applying the changed environment requires an owner-approved restart. A failed candidate recovers the prior handoff-capable release, which the script verifies before reporting rollback. A legacy package cannot take part in this handoff and requires the legacy restart procedure to restore. Verify exact health identity and listener ownership after the switch.

## Cutover requirements

Verify the target host, release identity and a consistent stopped database copy. Rehearse a rollback that opens
the latest writes. The historical conversion and round-trip tooling lives at [STATE A](https://github.com/ubiquity/ai.ubq.fi/tree/ca045a83ebaab6c50c20567d1a825638abac0891).
Follow the owner's [cutover checklist](CUTOVER.md) and preserve the required credential, ingress and Sentinel-reader approvals.
