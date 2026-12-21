#!/usr/bin/env bash
# Sign in to the Antigravity CLI and install that account into the production
# gateway's Gemini subscription roster.
#
# Why this exists: the gateway calls the Gemini Cloud Code endpoint directly and
# owns OAuth refresh from its durable KV roster, so it needs the refresh token
# once. There is no portable session export, so the only supported way to obtain
# a credential for the account is a real CLI sign-in on a trusted host.
#
# Phases (each is idempotent and safe to re-run):
#   login    run the CLI sign-in, wait for the token file
#   client   write the OAuth client document the gateway requires
#   push     POST the credential to the admin roster and activate it
#   verify   prove refresh works and one real gemini-4-neon turn succeeds
#   url      print the URL the pending sign-in captured
#   code     deliver the pasted authorization code to the pending sign-in
#   all      login, client, push, verify (default)
#
# The token and client secret never print. Everything lands owner-private (0600).
#
# Config via environment (defaults are the values confirmed on 2026-12-10):
#   GATEWAY       base URL                        https://ai.ubq.fi
#   ADMIN_TOKEN   admin bearer; else read from $ADMIN_TOKEN_FILE or the
#                 deno-deploy token file
#   AGY           CLI binary                      auto-detected
#   ACCOUNT_ID    roster account id               gemini-main
#   OAUTH_CLIENT_ID                             Antigravity installed client
#   OAUTH_CLIENT_SECRET                         environment or repo-root .env
#   LOGIN_WAIT    seconds to wait for sign-in     300
#   NO_OPEN       set to skip launching a browser
#   BROWSER_PROFILE  browser profile dir for opening
#
# Typical use, and what to do when the browser cannot finish:
#   ./ops/gemini-antigravity-auth.sh            # login, client, push, verify
#   ./ops/gemini-antigravity-auth.sh url        # re-print the pending URL
#   ./ops/gemini-antigravity-auth.sh verify     # after a manual fix
#
# If Google bounces off antigravity.google (a browser that cannot resolve it),
# load the URL in a normal browser, and once it lands on the callback page paste
# the line here as:  $0 code '<pasted line>'   (a bare code works too; the CLI
# takes it from a file, so no terminal plumbing is needed). Only one tab should
# use a given URL; a second use is a state mismatch.
#
# Where the credential lives, and known traps:
#   - This CLI build keeps the session in the login keychain (service "gemini",
#     account "antigravity") as base64 JSON. The JSON token file is often never
#     written, so push imports from the keychain when needed.
#   - A live keychain session makes the CLI boot straight into the app with no
#     login menu, so `login` then short-circuits deliberately.
#   - The first run walks a wizard (welcome, theme, terms, folder trust). Terms
#     focus starts on the checkbox; Tab Tab reaches [Done].
#   - Go on this Mac failed TLS until the local directory-service node was
#     repaired ("x509: OSStatus -26276"). Check with `security list-keychains`.
#   - The account only advertises Gemini 4 Neon/Carbon/Hydrogen. gemini-3.8-flash
#     returns "Requested entity was not found" on this subscription; use neon.
#
# Note: the roster also holds a dead "cli-shared" account that reports
# gemini_credential_file_missing. This script leaves it alone; the new kv
# account is what serves. Remove it afterwards if it is in the way:
#   $0 remove cli-shared
set -euo pipefail
umask 077

GATEWAY="${GATEWAY:-https://ai.ubq.fi}"
ACCOUNT_ID="${ACCOUNT_ID:-gemini-main}"
AGY="${AGY:-}"
CLI_DIR="$HOME/.gemini/antigravity-cli"
TOKEN_FILE="$CLI_DIR/antigravity-oauth-token"
CLIENT_FILE="$CLI_DIR/oauth-client.json"
CLIENT_ID="${OAUTH_CLIENT_ID:-1071006060591-tmhssin2h21lcre235vtolojh4g403ep.apps.googleusercontent.com}"
CLIENT_SECRET="${OAUTH_CLIENT_SECRET:-}"
LOGIN_WAIT="${LOGIN_WAIT:-300}"
REAL_HOME="${REAL_HOME:-$HOME}"

log() { printf '%s %s\n' "$(date +%H:%M:%S)" "$*" >&2; }
die() { log "FAIL: $*"; exit 1; }

need() { command -v "$1" >/dev/null 2>&1 || die "missing dependency: $1"; }
need curl; need jq

require_client_secret() {
  if [ -z "$CLIENT_SECRET" ]; then
    local env_file
    env_file="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd)/.env"
    if [ -r "$env_file" ]; then
      CLIENT_SECRET=$(awk '
        /^[[:space:]]*(export[[:space:]]+)?OAUTH_CLIENT_SECRET[[:space:]]*=/ {
          sub(/^[^=]*=[[:space:]]*/, ""); sub(/[[:space:]]*$/, ""); print; exit
        }' "$env_file")
      case "$CLIENT_SECRET" in
        \"*\"|\'*\') CLIENT_SECRET="${CLIENT_SECRET:1:${#CLIENT_SECRET}-2}" ;;
      esac
    fi
  fi
  [ -n "$CLIENT_SECRET" ] || die "OAUTH_CLIENT_SECRET is required: export it or set it in the repository-root .env"
}

admin_token() {
  if [ -n "${ADMIN_TOKEN:-}" ]; then printf '%s' "$ADMIN_TOKEN"; return; fi
  if [ -n "${ADMIN_TOKEN_FILE:-}" ]; then
    sed -n 's/^DENO_DEPLOY_TOKEN=//p' "$ADMIN_TOKEN_FILE" | head -1 | tr -d '\n'
    return
  fi
  # HOME may be overridden for a dry run; also try the account's real home
  # uid 501 has no passwd entry on this Mac, so probe /Users/<name> too.
  local f
  for f in "$REAL_HOME/.config/deno-deploy/tokens/ubiquity-dao.env" "$REAL_HOME/.config/deno-deploy/tokens/0x4007.env" \
           /Users/*/.config/deno-deploy/tokens/ubiquity-dao.env /Users/*/.config/deno-deploy/tokens/0x4007.env; do
    [ -r "$f" ] || continue
    local t; t=$(sed -n 's/^DENO_DEPLOY_TOKEN=//p' "$f" | head -1 | tr -d '\n')
    if [ -n "$t" ]; then printf '%s' "$t"; return; fi
  done
  die "no admin token: set ADMIN_TOKEN or ADMIN_TOKEN_FILE"
}

api() { # method path [json]  -> body on stdout, non-2xx is fatal
  local method="$1" path="$2" body="${3:-}" code out
  out=$(mktemp)
  if [ -n "$body" ]; then
    code=$(curl -sS -o "$out" -w '%{http_code}' -X "$method" "$GATEWAY$path" \
      -H "authorization: Bearer $(admin_token)" -H 'content-type: application/json' -d "$body" || true)
  else
    code=$(curl -sS -o "$out" -w '%{http_code}' -X "$method" "$GATEWAY$path" \
      -H "authorization: Bearer $(admin_token)" || true)
  fi
  case "$code" in 2??) cat "$out"; rm -f "$out";; *) log "HTTP $code $method $path"; cat "$out" >&2; rm -f "$out"; return 1;; esac
}

find_agy() {
  if [ -n "$AGY" ] && [ -x "$AGY" ]; then printf '%s' "$AGY"; return; fi
  local c
  for c in "$(command -v agy 2>/dev/null || true)" /private/tmp/gemini-login-mac.*/agy; do
    [ -n "$c" ] && [ -x "$c" ] && { printf '%s' "$c"; return; }
  done
  die "no agy CLI: set AGY=/path/to/agy"
}

now_ms() { python3 -c 'import time;print(int(time.time()*1000))' 2>/dev/null || echo 0; }
token_expiry_ms() {
  # expiry is RFC3339 in the CLI file; occasionally a numeric epoch (s or ms)
  python3 - "$TOKEN_FILE" <<'PYX' 2>/dev/null || echo 0
import json, sys, datetime
try:
    v = json.load(open(sys.argv[1]))["token"].get("expiry", 0)
except Exception:
    print(0); raise SystemExit
if isinstance(v, (int, float)):
    print(int(v * 1000 if v < 10_000_000_000 else v)); raise SystemExit
try:
    d = datetime.datetime.fromisoformat(str(v).replace("Z", "+00:00"))
    print(int(d.timestamp() * 1000))
except Exception:
    print(0)
PYX
}
token_valid_secs() { local e; e=$(token_expiry_ms) || return 0; [ -n "$e" ] && [ "$e" != 0 ] && echo $(( (e - $(now_ms)) / 1000 )) || echo 0; }

# LaunchServices is unreliable on this host (open/kLSNoExecutableErr), so try a
# direct executable launch in the background when available, otherwise `open`.
# A direct launch can use the CLI's profile dir to avoid the ProcessSingleton clash.
maybe_open() {
  [ -n "${NO_OPEN:-}" ] && return 0
  local b
  for b in "/Applications/Chromium.app/Contents/MacOS/Chromium" \
           "/Applications/Google Chrome.app/Contents/MacOS/Google Chrome" \
           "/Applications/Brave Browser.app/Contents/MacOS/Brave Browser"; do
    [ -x "$b" ] || continue
    "$b" --user-data-dir="${BROWSER_PROFILE:-/tmp/agy-login-profile}" "$1" </dev/null >/dev/null 2>&1 &
    disown "$!"
    log "launched $(basename "$(dirname "$(dirname "$b")")")"
    return 0
  done
  if command -v open >/dev/null 2>&1 && open "$1" 2>/dev/null; then return 0; fi
  log "no browser launched automatically; open the URL below by hand"
  return 1
}

import_from_keychain() {
  local raw
  # security searches the login keychain via $HOME; ignore an overridden HOME.
  raw=$(HOME="$REAL_HOME" security find-generic-password -s gemini -a antigravity -w 2>/dev/null || true)
  [ -n "$raw" ] || return 1
  raw=${raw#go-keyring-base64:}
  local decoded
  decoded=$(printf '%s' "$raw" | base64 -d 2>/dev/null) || return 1
  printf '%s' "$decoded" | jq -e '.token.access_token' >/dev/null 2>&1 || return 1
  mkdir -p "$CLI_DIR"; printf '%s\n' "$decoded" > "$TOKEN_FILE"; chmod 600 "$TOKEN_FILE"
  log "imported the session from the login keychain"
}

phase_login() {
  mkdir -p "$CLI_DIR"; chmod 700 "$CLI_DIR" 2>/dev/null || true
  if [ -f "$TOKEN_FILE" ]; then
    chmod 600 "$TOKEN_FILE"
    local left; left=$(token_valid_secs)
    if [ "$left" -gt 120 ]; then log "existing token valid for ${left}s, skipping CLI sign-in"; return; fi
  fi
  # A live keychain session means the CLI boots straight into the app with no
  # login menu, so there is nothing to drive.
  if import_from_keychain; then
    local klef; klef=$(token_valid_secs)
    if [ "$klef" -gt 120 ]; then log "keychain session valid for ${klef}s; skipping CLI sign-in"; return; fi
  fi
  local agy; agy=$(find_agy)
  command -v python3 >/dev/null 2>&1 || die "python3 required for the pty wrapper"
  local helper; helper="$(dirname "$0")/agy-login-pty.py"
  [ -r "$helper" ] || die "missing helper $helper"
  local url_file="$CLI_DIR/.login-url"
  # A code staged by an older challenge must not be replayed into this run, and
  # the helper ignores codes older than its own start, so clear it here.
  : > "$TOKEN_FILE.code"
  : > "$url_file"
  log "starting Antigravity CLI sign-in"
  local started; started=$(python3 -c 'import time; print(time.time_ns())')
  python3 "$helper" "$agy" "$TOKEN_FILE" "$CLI_DIR/.login-raw.log" "$LOGIN_WAIT" >"$url_file" &
  local pid=$! i=0 url=""
  while [ "$i" -lt 30 ]; do
    sleep 1; i=$((i+1)); url=$(head -1 "$url_file" 2>/dev/null || true); [ -n "$url" ] && break
  done
  if [ -n "$url" ]; then
    maybe_open "$url" || true
    log "Google OAuth selected. Sign in with the Antigravity account."
    log "On the antigravity.google/oauth-callback page, copy the full address bar URL"
    log "and paste it into this terminal (the CLI reads it directly)."
  else
    log "no URL captured; run '$0 url' in another shell and open it by hand"
  fi
  local helper_status=0
  wait "$pid" 2>/dev/null || helper_status=$?
  # Check freshness before a keychain import can update the file's timestamp.
  if [ "$helper_status" -eq 0 ] ||
     python3 -c 'import os, sys; sys.exit(not (os.path.isfile(sys.argv[1]) and os.stat(sys.argv[1]).st_mtime_ns > int(sys.argv[2])))' "$TOKEN_FILE" "$started" ||
     { import_from_keychain && [ "$(token_valid_secs)" -gt 0 ]; }; then
    [ -f "$TOKEN_FILE" ] && chmod 600 "$TOKEN_FILE"
    log "session available"
    return
  fi
  die "sign-in did not complete; re-run '$0 login'"
}

phase_url() { cat "$CLI_DIR/.login-url" 2>/dev/null || die "no captured URL"; }

# Hand the authorization code (bare, or a whole callback URL) to the pending
# sign-in. The pty wrapper picks it up from this file.
phase_code() {
  local value="${1:-}"
  [ -n "$value" ] || die "usage: $0 code <code or callback URL>"
  case "$value" in
    *code=*)
      value="${value#*code=}"; value="${value%%&*}"
      value=$(python3 -c 'import sys; from urllib.parse import unquote; print(unquote(sys.argv[1]))' "$value")
      ;;
    *://*) die "no code= parameter in that URL" ;;
  esac
  [ -n "$value" ] || die "no code given"
  printf '%s\n' "$value" > "$TOKEN_FILE.code"
  chmod 600 "$TOKEN_FILE.code"
  log "code delivered; waiting for the token file"
}

phase_client() {
  require_client_secret
  mkdir -p "$CLI_DIR"
  printf '{"client_id":"%s","client_secret":"%s"}\n' "$CLIENT_ID" "$CLIENT_SECRET" > "$CLIENT_FILE"
  chmod 600 "$CLIENT_FILE"
  log "wrote $CLIENT_FILE"
}

# This CLI build keeps the session in the login keychain (service "gemini",
# account "antigravity") as base64 JSON, not in the JSON token file. Read it
# when the file is absent or stale so a completed sign-in is still usable.
phase_push() {
  require_client_secret
  if [ ! -f "$TOKEN_FILE" ] || [ "$(token_valid_secs)" -le 0 ]; then
    import_from_keychain || true
  fi
  [ -f "$TOKEN_FILE" ] || die "no credential; run '$0 login' first"
  chmod 600 "$TOKEN_FILE"
  local access refresh expiry body
  access=$(jq -r '.token.access_token' "$TOKEN_FILE")
  refresh=$(jq -r '.token.refresh_token // ""' "$TOKEN_FILE")
  expiry=$(token_expiry_ms)
  [ -n "$access" ] || die "token file has no access_token"
  [ -n "$refresh" ] || die "token file has no refresh_token (needed for gateway-owned rotation)"
  body=$(jq -n --arg id "$ACCOUNT_ID" --arg at "$access" --arg rt "$refresh" \
    --arg cid "$CLIENT_ID" --arg cs "$CLIENT_SECRET" --argjson exp "${expiry:-0}" \
    '{account_id:$id, access_token:$at, refresh_token:$rt,
      oauth_client_id:$cid, oauth_client_secret:$cs, expiry_ms:$exp,
      label:"Antigravity CLI"}')
  log "POSTing account '$ACCOUNT_ID' to $GATEWAY"
  api POST /admin/subscriptions/gemini/accounts "$body" | jq -c '{ok, account_id:.account.account_id, state:.account.state, source:.account.source, reason:(.account.reason // null)}'
  log "activating"
  api POST "/admin/subscriptions/gemini/accounts/$ACCOUNT_ID/activate" | jq -c '{ok, active:.account.active, state:.account.state}'
}

phase_verify() {
  local before after
  before=$(api GET /admin/subscriptions | jq -r --arg id "$ACCOUNT_ID" '.providers.gemini.accounts[] | select(.account_id==$id) | .expires_at_ms // 0')
  log "forcing a gateway refresh (expiry before: ${before})"
  api POST "/admin/subscriptions/gemini/accounts/$ACCOUNT_ID/refresh" | jq -c .
  after=$(api GET /admin/subscriptions | jq -r --arg id "$ACCOUNT_ID" '.providers.gemini.accounts[] | select(.account_id==$id) | .expires_at_ms // 0')
  log "expiry after: ${after}"
  if [ "$before" != "0" ] && [ "$after" != "0" ] && awk "BEGIN{exit !($after > $before)}"; then
    log "refresh rotated the stored expiry: gateway now owns rotation"
  else
    log "WARN: expiry did not advance (may be a short-lived access token; inspect the account view)"
  fi
  log "sending one real gemini-4-neon turn"
  api POST /v1/responses '{"model":"gemini-4-neon","input":"Reply with exactly: gateway ok","reasoning":{"effort":"low"}}' \
    | jq -r '(.output[0].content[0].text // .output_text // .error.message // .) | if type=="string" then . else tostring end'
  log "health:"
  curl -sS "$GATEWAY/health/providers" -H "authorization: Bearer $(admin_token)" \
    | jq -c '.gemini | {configured, state:(.accounts[]?.state // null), reason}'
}

phase_remove() {
  local id="${1:?usage: $0 remove <account_id>}"
  api DELETE "/admin/subscriptions/gemini/accounts/$id" | jq -c .
}

phase_status() {
  api GET /admin/subscriptions | jq -c '.providers.gemini.accounts[]? | {account_id, state, source, active, disabled, can_refresh, expires_at_ms, reason}'
}

# Sourcing (tests) just defines the functions and variables.
[ "${1:-}" = "__source_only__" ] && return 0 2>/dev/null
cmd="${1:-all}"
case "$cmd" in
  login) phase_login ;;
  client) phase_client ;;
  push) phase_push ;;
  verify) phase_verify ;;
  status) phase_status ;;
  url) phase_url ;;
  code) shift; phase_code "$@" ;;
  remove) shift; phase_remove "$@" ;;
  all) require_client_secret; phase_login; phase_client; phase_push; phase_verify ;;
  *) die "usage: $0 [all|login|code <x>|client|push|verify|status|url|remove <id>]" ;;
esac
