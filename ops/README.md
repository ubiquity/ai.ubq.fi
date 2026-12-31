# ops

Host-side helpers that are not part of the runtime build. Nothing here is linked into the gateway.

## deploy-mac-gateway.sh

Installs and activates the owner-local gateway on Apple Silicon. From a clean checkout of the release commit, verify the hosted artifact against its `SHA256SUMS` and check that the archive's `VERSION` identifies the exact Git commit and tree. Supply the verified archive to the deploy script.

```sh
bash ops/deploy-mac-gateway.sh --archive "$archive" --dry-run
bash ops/deploy-mac-gateway.sh --archive "$archive"
```

Dry-run stages the release without switching the listener. A first installation over the legacy gateway restarts the existing LaunchAgent. During later compatible upgrades the supervisor retains port 7999 while the handoff v2 worker drains. Deployment checks the health body and headers for the exact commit and `mac-<full-commit>` deployment ID. On a supervised release the deployment also verifies that the listener owners are the LaunchAgent supervisor and its active worker. The deployment log, `status.json`, and `DEPLOY-RECEIPT.json` record the new and previous identities and outcome.

Exit 20 records a verified rollback. Exit 21 means gateway activation succeeded and the Codex sync needs attention. Exit 22 means the active worker remained busy and continued serving. Exit 23 means the selected environment changed or could not be verified, so the active release stayed selected. Applying the changed environment requires an owner-approved restart. Check the deployment status and health identity before deciding whether to retry. [Mac listener handoff](../cpp/gateway/docs/RUNTIME.md#mac-listener-handoff)

The Mac gateway shows active repeated prompt-cache misses on the authenticated Analytics tab. For an optional high-priority push, put the existing private topic name in `UOS_GATEWAY_CACHE_NTFY_TOPIC` in the Mac service's owner-local `.env`. The gateway accepts 1–64 ASCII letters, digits, underscores and hyphens and sends the fixed warning text to that topic on `https://ntfy.sh`. With the setting omitted or invalid, the Analytics warning still works. The configuration loads on the next authorized service start.

The post-activation smoke sends the installed `codex --version` as `client_version` to `POST /admin/models/refresh`, so the stored Codex snapshot follows the real CLI instead of a synthetic version.

The deploy is owner-local only. It does not touch the VPS, Cloudflare, or production KV. A successful deploy prints the new release, the previous release and the receipt path.

## gemini-antigravity-auth.sh

Obtains an Antigravity Gemini credential through a real CLI sign-in and installs it into the production gateway's KV subscription roster. Use it whenever Gemini inference fails with `gemini_credential_file_missing`, `gemini_auth_rejected`, or "No Antigravity account can sign in".

The gateway calls the Gemini Cloud Code endpoint directly and owns OAuth refresh from the durable roster, so it needs the refresh token exactly once. There is no portable session export, so a CLI sign-in on a trusted host is the only supported way to get one. [Why the gateway does not run the CLI](https://github.com/ubiquity/ai.ubq.fi/blob/development/DECISIONS.md).

### Use

```sh
cd /Users/nv/repos/ubiquity/ai.ubq.fi
./ops/gemini-antigravity-auth.sh
```

`all` = `login`, `client`, `push`, `verify`. Each phase is idempotent and re-runnable. If a sign-in is already pending, `login` prints the captured URL; nothing else is needed.

A live keychain session short-circuits the CLI entirely, so a renewal takes seconds and never opens a TUI.

### Phases

| Command | Effect |
| --- | --- |
| `all` | login, client, push, verify (default) |
| `login` | run the CLI sign-in and wait for a session |
| `client` | write the OAuth client document the gateway needs |
| `push` | POST the credential to the admin roster and activate it |
| `verify` | force a gateway refresh, send one real `gemini-4-neon` turn, print Gemini health |
| `status` | list the roster accounts with state, source, expiry and reason |
| `url` | re-print the URL captured by the pending sign-in |
| `code '<x>'` | deliver a pasted authorization code or callback URL to the pending sign-in |
| `remove <id>` | delete one roster account |

### Configuration

| Variable | Default | Meaning |
| --- | --- | --- |
| `GATEWAY` | `https://ai.ubq.fi` | Base URL |
| `ADMIN_TOKEN` | unset | Admin bearer; otherwise read from `ADMIN_TOKEN_FILE` or the deno-deploy token file |
| `ADMIN_TOKEN_FILE` | unset | File containing `DENO_DEPLOY_TOKEN=` |
| `AGY` | auto-detected | CLI binary (`*` glob under `/private/tmp/gemini-login-mac.*/agy`) |
| `ACCOUNT_ID` | `gemini-main` | Roster account id; post a replacement with the same id to rotate |
| `OAUTH_CLIENT_ID` | pinned Antigravity client id | Installed-application client id |
| `OAUTH_CLIENT_SECRET` | unset | Required for `client`, `push`, and `all`; operator environment, otherwise repository-root `.env` |
| `LOGIN_WAIT` | `300` | Seconds to wait for a session |
| `NO_OPEN` | unset | Do not launch a browser (`NO_OPEN=1`) |

Set `OAUTH_CLIENT_SECRET` in the operator environment or add an `OAUTH_CLIENT_SECRET=...` line to the untracked repository-root `.env`, using the installed-application value from the trusted Antigravity client configuration. A nonempty environment value takes precedence. The `.env` entry may be unquoted, single-quoted, or double-quoted, optionally prefixed with `export`; the file is read as data, not executed, and variable expansion is not performed. The path is relative to the script, not the working directory. Missing or empty values stop `client`, `push`, and `all` before credential writes, upload, or sign-in. Keep this value out of Git.

History decision: the original installed-application value remains in shared commit `f195439533ff115c11a183c74a160bbbc177b2df`. Because installed-application secrets are not strictly confidential, shared history is left intact rather than rewritten; the current-tree default is removed and no broad scanner exception is added.

### The human step

The script picks Google OAuth, prints the URL, and waits. The operator signs in, and one of two things happens:

1. The CLI's own callback page completes the flow; the token file or keychain entry appears and the script continues.
2. Google bounces off `antigravity.google` (or the browser cannot resolve it). Load the URL in a normal browser, and once the address bar is on the callback page run `./ops/gemini-antigravity-auth.sh code '<whole line>'`. A bare `code=` value works too. The pty wrapper takes it from a file, so no terminal plumbing is required.

Only one tab may use a given URL. Reusing it is a `state` mismatch; get a fresh URL by re-running `login`.

### How it fits together

- `gemini-antigravity-auth.sh` is the operator interface and owns all roster and HTTP work.
- `agy-login-pty.py` is a thin pty driver. The CLI is a Bubble Tea TUI that dies with `device not configured` without a terminal, so the helper allocates one, walks the first-run wizard (welcome, theme, terms, folder trust), captures the URL, and forwards a staged code.
- The code handoff is the sibling file `<token-file>.code`; the shell truncates it at start so a code from an older challenge cannot be replayed.

### Behaviour worth knowing

- This CLI build keeps the session in the login keychain (service `gemini`, account `antigravity`) as base64 JSON and often never writes the JSON token file. `import_from_keychain` reads and normalises it, and `push` calls it when the file is missing or stale.
- `security` resolves the login keychain through `$HOME`, so the import uses `REAL_HOME` rather than an overridden `HOME`.
- The account advertises Gemini 4 Neon/Carbon/Hydrogen only. `gemini-3.8-flash` returns `Requested entity was not found`; use `gemini-4-neon`.
- `verify` proves gateway-owned rotation by requiring the stored expiry to advance strictly.

### When it fails

| Symptom | Cause and fix |
| --- | --- |
| `x509: OSStatus -26276` in the CLI | Go cannot read the system keychain because the local directory-service node is broken. Confirm with `id -un` (must print a name, not a uid) and `security list-keychains` (must list a keychain). Repair, then re-run. |
| `no admin token` | Set `ADMIN_TOKEN` or `ADMIN_TOKEN_FILE`, or place `DENO_DEPLOY_TOKEN=` in a deno-deploy token file. |
| `code= parameter` rejected | The argument was a URL with no `code=` in it. Copy the full callback line. |
| `gemini_upstream_error` "Requested entity was not found" | Model not on this subscription; use `gemini-4-neon`. |
| `state` mismatch | URL reused or stale. Re-run `login` for a fresh one. |

### Test

```sh
python3 -m unittest ops.test_gemini_antigravity_auth
```

Covers URL recovery from the wrapping stream, expiry parsing forms, credential handoff, admin-token lookup and keychain decoding. A fake CLI and keychain cover pty session detection, including keychain-only sign-in; a real sign-in remains the end-to-end check.

### Cleanup

A successful install leaves one enabled `kv` account. The legacy `cli-shared` account reports `gemini_credential_file_missing` once the CLI has adopted the file away and is safe to drop:

```sh
./ops/gemini-antigravity-auth.sh remove cli-shared
```

## Gateway subscription alerts

The Mac gateway sends a private ntfy push to the `UOS_GATEWAY_CACHE_NTFY_TOPIC` topic when the GPT or Claude subscription breaks. The gateway admin page cannot sign in to either provider.

- "ChatGPT sign-in required": run `codex login` on the Mac. If the gateway account was uploaded to admin rather than bound to the Codex CLI, upload the new `auth.json` there too.
- "Claude sign-in required": save a new token (from `claude setup-token`) or API key as the Claude credential in gateway admin. The gateway does not refresh Claude credentials.
- "requests are failing": five or more failures over at least two minutes with no success.
- "is working again": sent once after the first successful request.

A continuing outage reminds at most once per 24 hours. With a Codex CLI owned login, the ChatGPT sign-in push needs two failed refreshes: the second must come at least 1 minute and at most 30 minutes after the first. A later one starts the window again. A login that expires while no request arrives is noticed at the next request or credential refresh, because no timer or probe is installed. The exact rules are in [DECISIONS.md](../DECISIONS.md).
