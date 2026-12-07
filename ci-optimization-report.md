# Gateway CI runner minutes

Base branch `development` at `db8f091d3f2d7e3cd6b2b9c248837abb73bd5ee5`, tree `a8a6fbd44a1108eb31ad724afc455904fe8c3db9`. The checkout contains two workflow files and no local composite actions. The public Actions catalog can include workflows from other revisions and workflows managed by GitHub.

## Checklist

- [x] Read project guidance, CI documentation and the two tracked workflow definitions. Assign workflow inventory, implementation and independent validation.
- [x] Reconcile the public catalog and record job costs.
- [x] Serialize overlapping package requests for the same ref and commit. Both tag and manual triggers still build and verify both archives.
- [x] Scope the PR and push checks.
- [x] Verify workflow syntax, check names, changed-path decisions and native registration. Record commands, estimates and owner actions.

## Workflow inventory

The starting `development` tree `db8f091d3f2d7e3cd6b2b9c248837abb73bd5ee5` contains two workflow YAML definitions and zero local composite actions. The public Actions API describes 20 workflow records as `active`. Its latest 30 runs, dated 2026-11-26 through 2026-12-02 UTC, contain 23 C++ CI runs and seven package runs. The other 18 records have historical or GitHub-managed definitions, described below. [Workflow records](https://api.github.com/repos/ubiquity/ai.ubq.fi/actions/workflows?per_page=100) · [Recent runs](https://api.github.com/repos/ubiquity/ai.ubq.fi/actions/runs?per_page=30)

### Workflow files in the starting tree

Runner minutes sum job `completed_at` minus `started_at` and therefore include parallel runners separately. The C++ CI measurements are medians from six successful PR runs and five successful `development` pushes between 2026-11-30 and 2026-12-02 UTC. The package measurements use five successful dispatches on 2026-11-30 UTC. These are elapsed job times from the public endpoints, over the requested job samples. [Example PR jobs](https://api.github.com/repos/ubiquity/ai.ubq.fi/actions/runs/46817705750/jobs?per_page=100) · [Example development push jobs](https://api.github.com/repos/ubiquity/ai.ubq.fi/actions/runs/46824361859/jobs?per_page=100) · [Example packaging jobs](https://api.github.com/repos/ubiquity/ai.ubq.fi/actions/runs/46537710078/jobs?per_page=100)

| Workflow and starting triggers | Job or matrix | Runner | Verification | Measured runner minutes per run |
| --- | --- | --- | --- | ---: |
| `cpp-gateway-ci.yml` · push to `development`, `main`, `claude/cpp-gateway-port`, `pool-merge/**`, and `agent-jobs/**`. PR to `development`, `main`, or `claude/cpp-gateway-port`. Manual dispatch. | `release suite (shard 1/4)` through `release suite (shard 4/4)` | `ubuntu-26.04-arm` | Compile and link the complete registered C++ suite across four shards against pinned SQLite. Run each test in isolated Linux namespaces and publish results. Release shard 1 also builds a sealed package and checks Codex session, concurrent burst, and Lithos/catalog live heap use against loopback mocks. | 27.8 PR / 18.9 development push |
| `cpp-gateway-ci.yml` · same triggers | `asan suite (shard 1/4)` through `asan suite (shard 4/4)` | `ubuntu-26.04-arm` | Run all the registered tests across four shards with AddressSanitizer, UndefinedBehaviorSanitizer and LeakSanitizer and publish receipts. | 64.3 PR / 29.7 development push |
| `cpp-gateway-ci.yml` · same triggers | `Discover robustness targets` | `ubuntu-26.04-arm` | Read the nonempty harness registry and publish a sorted matrix and evidence. | 0.13 |
| `cpp-gateway-ci.yml` · same triggers | `robustness (<target>)`, 25 jobs | `ubuntu-26.04-arm` | Compile each registered harness and run a credential-free, network-isolated libFuzzer campaign with four workers. Require full duration and preserve findings and logs. Campaigns run for five minutes on PRs and dispatches, and 40 minutes on pushes to `development`, `main` or `claude/cpp-gateway-port`. | 146.5 PR / 1,025.5 development push |
| `cpp-gateway-release.yml` · manual dispatch or push of a `cpp-gateway-v*` tag | `Linux ARM64 package` | `ubuntu-24.04-arm` | Build a fresh pinned Bookworm package. Prove Debian 12 and 13 runtime, ABI and artifact compatibility in isolated containers with two memory limits. Upload the archive, checksum and proof. | 23.1 |
| `cpp-gateway-release.yml` · same triggers | `macOS ARM64 package` | `macos-26` | Build and run the native runtime suite, verify architecture, system dylibs and code signing, and check the extracted package’s version offline. Upload the archive and checksum. | 11.6 |

The registered robustness targets are `base64`, `bigint_library`, `console_format`, `date_parse`, `env_file`, `fetch_response`, `fetch_response_library`, `headers_library`, `http_request`, `http_server_library`, `json`, `kv_jsc`, `passkeys`, `passkeys_asn1_library`, `passkeys_cbor_library`, `posix_path`, `regex`, `regex_library`, `sse`, `string_icu_library`, `url`, `url_library`, `utf8`, `websocket` and `websocket_library`. [Registry](cpp/gateway/fuzz/targets.json)

The median measured total was **237.2 ARM64 runner minutes per successful PR run** (range 189.0–295.8) and **1,077.9 per successful `development` push** (range 1,073.3–1,186.4). Rounding each started job up to a whole minute puts the medians at about 253 and 1,093. The package workflow used a median 35.5 runner minutes across both jobs, or about 139 Linux-equivalent minutes at a 10× macOS multiplier. Durations vary with the change and cache state. [PR sample](https://api.github.com/repos/ubiquity/ai.ubq.fi/actions/runs/46803698455/jobs?per_page=100) · [Development sample](https://api.github.com/repos/ubiquity/ai.ubq.fi/actions/runs/46808330705/jobs?per_page=100) · [Package sample](https://api.github.com/repos/ubiquity/ai.ubq.fi/actions/runs/46518770242/jobs?per_page=100)

### Historical and GitHub-managed workflow records

Each row uses a historical YAML definition at a recorded run’s commit and public Actions job metadata. GitHub provides the three `dynamic/` definitions and exposes their jobs and observed event through the public API. `Failed sample` gives the observed elapsed time before failure. Estimates describe full runs separately where the early failure affects the timing. [Actions workflow registry](https://api.github.com/repos/ubiquity/ai.ubq.fi/actions/workflows?per_page=100)

| Workflow record | Historical triggers | Job and runner | Purpose and verification | Runner minutes per run |
| --- | --- | --- | --- | ---: |
| `apply-context-window-patch.yml` | Push to `feature/recent-model-context-windows`, excluding workflow-bot actors at job level | `apply` · `ubuntu-latest` | Apply a one-off context metadata integration patch, then format, lint, build and test the Deno gateway before committing. | [0.93](https://github.com/ubiquity/ai.ubq.fi/actions/runs/32753261804) |
| `catalog-audit.yml` | Push to `feature/recent-model-reasoning-levels` | `catalog` · `ubuntu-latest` | Fetch the live catalog and extract model identity and reasoning capability metadata. | [0.07 failed sample](https://github.com/ubiquity/ai.ubq.fi/actions/runs/32735484955), under 1 estimated for a healthy fetch |
| `cleanup-context-snapshot.yml` | Push to `feature/recent-model-reasoning-levels` | `cleanup` · `ubuntu-latest` | Remove one-shot snapshot scaffolding and self-remove. | [0.10](https://github.com/ubiquity/ai.ubq.fi/actions/runs/32755600874) |
| `context-catalog-audit.yml` | PR to any base and push to `feature/recent-model-context-windows` | `catalog` · `ubuntu-latest` | Fetch the live public catalog with a reader fallback and report the response. | [0.05](https://github.com/ubiquity/ai.ubq.fi/actions/runs/32753265531) |
| `cpp-gateway-fuzz.yml` | Push to `claude/cpp-gateway-port` when the workflow or `cpp/gateway/fuzz/**` changed, and manual dispatch with duration input | `targets` and `fuzz (<target>)` · `ubuntu-26.04-arm` | Generate a registry matrix and run libFuzzer with sanitizers per harness. Upload findings and logs. Folded into C++ CI by `a29d7b41`. | [17.83 failed sample](https://github.com/ubiquity/ai.ubq.fi/actions/runs/44205132258), about 450–470 estimated for 11 full 40-minute campaigns with setup |
| `cpp-gateway-sanitizers.yml` | Push to `claude/cpp-gateway-port` when its workflow, list or driver changed | `sanitize` · `ubuntu-26.04-arm` | Run the then-listed native tests with ASan, UBSan and LeakSanitizer and upload results. Folded into C++ CI by `a29d7b41`. | [16.72](https://github.com/ubiquity/ai.ubq.fi/actions/runs/44183482817) |
| `finalize-recent-model-capabilities.yml` | Push to `feature/recent-model-reasoning-levels` and manual dispatch, with a commit-message loop guard | `finalize` · `ubuntu-latest` | Wire backend capabilities, remove scaffolding, format, lint, build and test, then commit and publish the audit. | [0.15 failed sample](https://github.com/ubiquity/ai.ubq.fi/actions/runs/32756816598), about 1–2 estimated from comparable Deno jobs |
| `pi-kernel-landlock.yml` | Push to `claude/pi-kernel-landlock` | `build` · `ubuntu-24.04-arm`, Debian Bookworm container | Build the Pi ARM64 kernel with Landlock enabled and upload the archive, checksum and configuration diff. | [23.13](https://github.com/ubiquity/ai.ubq.fi/actions/runs/44909968691) |
| `post-context-audit.yml` | Push to `feature/recent-model-reasoning-levels` | `publish` · `ubuntu-latest` | Post the generated audit to PR #126 and remove its publisher workflow. | [0.12 failed sample](https://github.com/ubiquity/ai.ubq.fi/actions/runs/32756816514), under 1 estimated for checkout, comment and push |
| `pr127-finalize.yml` | Push to `feature/recent-model-context-windows`, excluding workflow-bot actors at job level | `finalize` · `ubuntu-latest` | Apply final PR #127 changes, format, lint, build, run Deno tests, commit and self-remove. | [0.93](https://github.com/ubiquity/ai.ubq.fi/actions/runs/32860462520) |
| `pr127-format-final.yml` | Push to `feature/recent-model-context-windows`, excluding workflow-bot actors at job level | `finalize` · `ubuntu-latest` | Merge the current base, fix inherited validation findings, format, lint, build, run Deno tests, commit and self-remove. | [1.05](https://github.com/ubiquity/ai.ubq.fi/actions/runs/32861135071) |
| `pr127-p1-fix.yml` | Push to `feature/recent-model-context-windows`, excluding workflow-bot actors at job level | `fix` · `ubuntu-latest` | Patch capability compaction, format and run focused model-context tests, then commit. | [0.28](https://github.com/ubiquity/ai.ubq.fi/actions/runs/32857047088) |
| `pr127-review-fixes.yml` | Push to `feature/recent-model-context-windows`, excluding workflow-bot actors at job level | `fix` · `ubuntu-latest` | Apply Codex and CodeRabbit review fixes, format and run focused Deno tests, then commit and self-remove. | [0.17 failed sample](https://github.com/ubiquity/ai.ubq.fi/actions/runs/32857144322), about 1 estimated from comparable focused jobs |
| `snapshot-recent-model-contexts.yml` | Push to `feature/recent-model-reasoning-levels` and manual dispatch, with a commit-message loop guard | `snapshot` · `ubuntu-latest` | Snapshot live provider limits, format generated web assets and audit documentation, then commit. | [0.15 failed sample](https://github.com/ubiquity/ai.ubq.fi/actions/runs/32755531134), about 1–2 estimated for setup, upstream calls and writing results |
| `wire-recent-model-capabilities.yml` | Push to `feature/recent-model-reasoning-levels`, with a commit-message loop guard | `wire` · `ubuntu-latest` | Wire capability data to API responses, remove the one-shot wiring files, format and validate, then commit. | [0.17 failed sample](https://github.com/ubiquity/ai.ubq.fi/actions/runs/32756816531), about 1–2 estimated from comparable Deno jobs |
| `dynamic/agents/copilot-pull-request-reviewer` | GitHub Copilot PR review request, observed API event `dynamic` | `copilot-pull-request-reviewer` · `ubuntu-latest` | Set up GitHub’s review agent, process a review and clean up its environment. | [1.22](https://github.com/ubiquity/ai.ubq.fi/actions/runs/37047784976) |
| `dynamic/copilot-pull-request-reviewer/copilot-pull-request-reviewer` | GitHub Copilot PR review request, observed API event `dynamic` | `Prepare`, `Autovalidate`, `Agent`, `CodeQL analysis`, `Upload results`, `Cleanup artifacts` · `ubuntu-latest` | Prepare and execute Copilot code review, with conditional validation and CodeQL, and publish results and clean up. | [0.43 failed sample](https://github.com/ubiquity/ai.ubq.fi/actions/runs/22106634855), time for a full review varies with scope |
| `dynamic/copilot-swe-agent/copilot` | GitHub Copilot coding-agent task, observed API event `dynamic` | `copilot` · `ubuntu-latest` | Run the coding agent on its task branch under GitHub’s managed workflow. | [9.52](https://github.com/ubiquity/ai.ubq.fi/actions/runs/22106754671) |

The latest runs for the file-based historical workflows were in August or November 2026. The latest observed GitHub-managed events were on 2026-10-02 for `dynamic/agents/copilot-pull-request-reviewer` and 2026-02-17 for the other two. Each absent workflow’s current cost on `development` is zero runner minutes attributable to definitions in this checkout. GitHub-managed reviews and agent sessions are controlled through their service settings. [Registry](https://api.github.com/repos/ubiquity/ai.ubq.fi/actions/workflows?per_page=100)

## Dependency reuse

- [x] Cache the two expensive SQLite compilation outputs. Every suite runner still downloads and verifies the pinned SHA-256, configures SQLite 3.54.0, runs Make, links the shared library, installs it, and runs the driver's in-namespace version probe. Exact cache keys cover the ARM runner image/version, installed packages, source archive, Makefile, generated configuration header and CI workflow. The existing C++ compiler caches and fresh release builds remain independent.
- Local x86_64 reproduction used two clean extractions of the verified tarball at the same build path. For each, run `./configure --prefix=/usr/local --disable-static --disable-readline CFLAGS='-O2 -DSQLITE_DQS=3'`, `make -j4` and `make install DESTDIR="$stage"`. Restore only `sqlite3.o` and `sqlite3` before the second Make. The keys matched, Make took 38.40 s cold and 0.03 s restored, and `diff -rq "$cold/usr" "$restored/usr"` found identical installed trees. Both installations returned `3.54.0|double-quoted-string` for the version and DQS probe.

## When a check runs

`pull_request` has no path, branch, actor or draft filter. Each PR gets the five-minute-limit `changes` job on `ubuntu-latest`, with the existing display name **Discover robustness targets**. It compares the event's base and head SHAs from their merge base, then loads the registries from the checked-out merge result used by the native jobs. The full-history checkout is confined to discovery. NUL-delimited paths preserve unusual filenames and disabling rename detection counts both sides of a move. A missing or ambiguous comparison selects full verification. A broken registry fails discovery.

| PR files changed | Discover robustness targets | Release and ASan suite | Robustness campaigns | Gateway CI result |
| --- | --- | --- | --- | --- |
| `cpp/gateway/docs/CI.md` alone | Runs | Skipped | Skipped | Skipped on success |
| `cpp/gateway/src/auth/passkeys.cpp` alone | Runs | All eight shards, including the memory checks | `passkeys`, `passkeys_asn1_library`, `passkeys_cbor_library` | Fails on an upstream failure or cancellation |
| `.github/workflows/cpp-gateway-ci.yml` alone | Runs | All eight shards | All 25 | Same |
| A seed under `cpp/gateway/fuzz/corpus/json/` alone | Runs | Skipped | `json` | Same |
| `cpp/gateway/bench/codex_real/measure.py`, `runtime/startup.cpp` or `entrypoints/gateway.cpp` under the gateway, each alone | Runs | Release shard 1, including all three memory workloads | Skipped | Same |
| Root `README.md` or `static/docs/llms-agents.md` alone | Runs | All eight shards | Skipped | Same |

The classifier takes native and fuzz inputs from the repository. The fuzz builder and selector share the same target source list, including the link declarations resolved from test files. The selector also follows quoted includes. Shared headers, the link registry, vendor or toolchain inputs, the CI workflow, the selector and unrecognized root configuration select broad verification. A change confined to a harness or its corpus selects that campaign. Pure package inputs used only in the memory check select its existing Release shard on PRs. Shards still use the driver's full registered test inventory when native source or fixtures change. Its link lists omit runtime file reads and some tests inherit other tests' declarations, so substring filtering would give incomplete coverage.

Pushes to `development`, `main` and `claude/cpp-gateway-port` compare the before and after trees. Any applicable suite runs all eight shards. Any applicable fuzz campaign runs the full registered matrix at 40 minutes per target. This retains the three branches' longer qualification runs. PRs and manual dispatches retain five-minute campaigns, and dispatch selects every shard and target. Removing `pool-merge/**` and `agent-jobs/**` push triggers leaves their PRs as the verification entry point. There are no scheduled jobs in the checkout.

A new PR run cancels its predecessor. On branch pushes, cancellation groups include the ref and native shard or fuzz target. A documentation-only push therefore lets an in-flight code verification finish. Package runs use non-cancelling concurrency by ref and SHA. The Linux and macOS package jobs retain their tag and manual triggers and 60-minute limits. The suites retain their 240-minute limits, fuzz jobs their 120-minute limits, and all native jobs keep their ARM64 runners for the platform contracts. Discovery and the failure-reporting job each have a five-minute limit.

## Verification

The workflow and script checks below apply to commit `688b448b48f7cb0b70d762860b11249f6a592f34`, tree `733297f1acf091ae0c1693c5b1bdc661b8a10555`. The baseline is the `development` SHA above.

| Local command or comparison | Result |
| --- | --- |
| `actionlint -config-file cpp/gateway/tools/ci-actionlint.yaml .github/workflows/*.yml` | Exit 0, zero diagnostics on both files, with ShellCheck available. Used the official actionlint 1.7.12 Linux amd64 release, verified against its published SHA-256. The existing config supplies the qualified ARM runner label. |
| `python3 -c 'from pathlib import Path; import yaml; [yaml.load(p.read_bytes(), Loader=yaml.BaseLoader) for p in Path(".github/workflows").glob("*.yml")]'` | Parsed both files. A separate comparison rejected duplicate YAML keys and compared job names, runnable commands, release artifacts and permissions against the base. |
| `python3 -B cpp/gateway/tools/links.py --check` and `bash cpp/gateway/tools/ci-build.sh --list` | Exit 0 for both. All 459 registrations resolve. The four driver shards list 115, 115, 115 and 114 unique tests. The extracted fuzz source-list function produced the original ordered compiler inputs for each of the 25 registered targets. |
| `CXX=clang++ python3 -B cpp/gateway/cmake/ci/test_driver.py` repeated with `UOS_CI_SELFTEST_CONFIG=asan` | 7/7 passed in each run on x86_64 with Clang 21.1.8. Used `env -i` with an empty home and fresh temp directory and the driver's Linux namespaces. |
| `git diff --check origin/development..HEAD` | Passed. The diff contains workflow files, two CI-only Python scripts and this report. |

In a temporary Git repository, `python3 -B cpp/gateway/tools/ci-changes.py --event "$event" --base "$base" --head "$head" --matrix-file "$matrix"` produced the expected flags, exact matrix rows and target artifact in 34 cases. These covered distinct PR and force-push comparisons, multiple or missing merge bases, a new branch, renames and deletions, tabs and newlines in paths, inherited link declarations, packaged docs, vendor-consumer deletion, manual dispatch and unknown shared inputs. Two reproducible PR comparisons from this history are `f8e4a8de..0392817d` (report only) and `0392817d..688b448b` (CI workflow and selector). Pass the full SHAs from `git rev-parse` to the command.

On Ubuntu 26.04.1 x86_64, the real JSON campaign used the workflow's four workers, fresh home and temp directory, stripped environment and private Linux network namespace. The source snapshot's fuzz runner and compilation inputs matched the verification commit. The command below exited 0. The build took 201.9 seconds, the campaign recorded 304 fuzzed seconds, and there were zero findings. The ARM64 suites, memory qualification and platform package jobs require the hosted runners. Their definitions were checked locally.

```sh
fuzz_out=$(mktemp -d)
mkdir -p "$fuzz_out/home" "$fuzz_out/tmp"
timeout --kill-after=15s 9m sudo -n unshare --net -- setpriv --reuid="$(id -u)" --regid="$(id -g)" --clear-groups --no-new-privs \
  env -i PATH=/usr/local/bin:/usr/bin:/bin LANG=C.UTF-8 HOME="$fuzz_out/home" TMPDIR="$fuzz_out/tmp" \
  python3 -B cpp/gateway/fuzz/ci.py json --seconds 300 --jobs 4 --out "$fuzz_out"
```

## Committed-diff review

`codex review --base origin/development` completed with model `ubiquity/deepseek-flash` against base `db8f091d3f2d7e3cd6b2b9c248837abb73bd5ee5`, head `688b448b48f7cb0b70d762860b11249f6a592f34`. The head and tree were checked before and after review. The workflow trigger and cache descriptions in `cpp/gateway/docs/CI.md` predate this change. That document is outside the owned paths. The workflow and this report describe the new behavior.

<details>
<summary>Original review findings</summary>

> - [P2] CI.md still documents removed push triggers and old cancellation — /home/runner/work/_temp/agent-jobs/ci-opt-ai-ubq-fi-1207/checkout/.github/workflows/cpp-gateway-ci.yml:5-9
>   This hunk drops the `pool-merge/**` and `agent-jobs/**` push triggers and the `pull_request` branch filter, and lines 11-13 key push concurrency by `github.run_id` so "a newer run for the same ref cancels the older run" no longer holds for pushes (only per-shard/per-target groups cancel). The two new jobs also run on `ubuntu-latest`. `cpp/gateway/docs/CI.md:108` still states the old trigger set, PR branch filter, whole-run cancellation and "All jobs run on `ubuntu-26.04-arm`", and its check table omits `Gateway CI result` and the per-target fuzz selection; the compiler-cache section (`CI.md:86`) also does not mention the new SQLite object cache. Since `AGENTS.md:6` points at CI.md as the qualified reference, it should be updated alongside this workflow.
>
> - [P3] Entrypoint/startup changes select all eight suite shards — /home/runner/work/_temp/agent-jobs/ci-opt-ai-ubq-fi-1207/checkout/cpp/gateway/tools/ci-changes.py:29-34
>   `entrypoints/` and `runtime/` fall through to `suite = True`, so a PR touching `entrypoints/gateway.cpp`, `runtime/startup.cpp` or `runtime/launch-schema.json` runs all eight shards. The driver only builds `cpp_inventory("src", ...)` and hashes `src/`, `include/`, `tests/` and `cmake/ci`, so these files are compiled/read only by the release shard-1 memory step (`bench/codex_real/build.py` compiles the entrypoint and startup, and the packaged run consumes the launch schema). Selecting the memory suite for them keeps the existing verification and avoids seven extra shards (~200 ARM minutes) per such PR, matching the report's "pure package inputs select the memory shard" rule.

</details>

Follow-up checks traced the package-only entrypoint, startup implementation, startup header and launch schema to the Release memory build. Each now selects one PR shard and the full native suite on an affected push. The shared `runtime/paths.hpp` still selects all native shards because `src/static.cpp` and `tests/static_differential_test.cpp` include it. The final implementation is commit `f5b5e3c973f876c596d9b3375fcdd70dadb7aee7`, tree `db1f9162156f3c9f4e3571fe8a016e3ad2546996`. Re-ran all 34 Git fixtures, checked the five paths on both push and PR (10/10 exact matrices), and repeated actionlint, the YAML comparisons, registration, historical savings replay and whitespace checks after this refinement.

## Estimated savings and owner settings

The table replays the five distinct merged changes represented in the successful PR sample. For each replay, run `python3 -B cpp/gateway/tools/ci-changes.py --event pull_request --base "$(git rev-parse "$merge^1")" --head "$(git rev-parse "$merge")"` at the verification commit. The after estimate sums the original durations of selected jobs and allows one runner-minute for discovery. It excludes savings from a warm SQLite cache. A negative saving reflects this conservative discovery allowance.

| Merged change (`merge`) | Full PR runner minutes | Estimated after | Estimated saved |
| --- | ---: | ---: | ---: |
| Sentinel issue 1210, root operator tool (`db8f091d`) | 238.7 | 1.0 | 237.7 |
| Sentinel issue 1211, root operator tool (`00308e7f`) | 235.7 | 1.0 | 234.7 |
| Sentinel issue 1430, packaged operations README and release tooling (`a42daa73`) | 188.9 | 4.2 | 184.7 |
| Subscription pools and shared inputs (`4fe878eb`) | 295.8 | 296.7 | −0.9 |
| Venice provider and shared inputs (`5edc78b6`) | 251.6 | 252.5 | −0.9 |

**Estimated saving per typical PR run is 185 runner-minutes**, the median of these five distinct changes. The mean is 131 minutes. The mix matters: a shared-header change retains every job. [Issue 1210 run](https://github.com/ubiquity/ai.ubq.fi/actions/runs/46817705750) · [Issue 1211 run](https://github.com/ubiquity/ai.ubq.fi/actions/runs/46803698455) · [Issue 1430 run](https://github.com/ubiquity/ai.ubq.fi/actions/runs/46622485941) · [Subscription pools run](https://github.com/ubiquity/ai.ubq.fi/actions/runs/46607986574) · [Venice run](https://github.com/ubiquity/ai.ubq.fi/actions/runs/46353802481)

**Estimated monthly saving is about 6,000 runner-minutes** at the observed volume and sample mix. From November 8 through December 7, Actions recorded 34 PR runs, including 18 successes. Applying the 131-minute sample mean to 18 gives about 2,360 minutes. Separately, 13 `pool-merge/**` or `agent-jobs/**` push runs shared a head SHA with a PR run in the same window. Their public jobs used 3,667 minutes. The estimate adds those two disjoint groups and excludes savings from failed PRs, scoped post-merge pushes and cache hits. These are summed elapsed runner-minutes. Actual billing depends on plan and job-level rounding. [PR runs in the window](https://api.github.com/repos/ubiquity/ai.ubq.fi/actions/workflows/cpp-gateway-ci.yml/runs?event=pull_request&created=2026-11-08..2026-12-07&per_page=100) · [Push runs in the window](https://api.github.com/repos/ubiquity/ai.ubq.fi/actions/workflows/cpp-gateway-ci.yml/runs?event=push&created=2026-11-08..2026-12-07&per_page=100)

**Owner settings.** Public metadata for `development`, `main` and `claude/cpp-gateway-port` showed protection off and empty required-check lists. Existing display names are preserved when their jobs run. GitHub evaluates a job condition before expanding its matrix, so a skipped shard or target may have no individual child context. For any ruleset or external merge policy that requires each expanded matrix name, require **Gateway CI result** in their place. This job waits for discovery and both matrices, fails on a failed or cancelled prerequisite, and reports skipped on success, an accepted required-check conclusion. Sentinel still receives a PR check from discovery on every change. Updating the older trigger and cache descriptions in `cpp/gateway/docs/CI.md` requires a separately scoped documentation change. No secret, workflow dispatch, deployment or Copilot setting change is required. [Branch metadata](https://api.github.com/repos/ubiquity/ai.ubq.fi/branches/development) · [Required check conclusions](https://docs.github.com/en/repositories/configuring-branches-and-merges-in-your-repository/managing-protected-branches/about-protected-branches#require-status-checks-before-merging)
