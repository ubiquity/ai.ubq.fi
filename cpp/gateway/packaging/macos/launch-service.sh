#!/bin/sh
# Owner-local native C++ Mac service launcher.
# This is not the sealed Linux production launcher. It selects one immutable
# extracted macOS package and keeps mutable KV state in the repository's .data.
set -eu
state_root=/Users/nv/repos/ubiquity/ai.ubq.fi
service_root="$state_root/.data/cpp-gateway"
release=$(CDPATH= cd -P -- "$service_root/current" && pwd)
case "$release" in "$service_root"/releases/*) ;; *) echo 'Invalid C++ gateway release selector' >&2; exit 78 ;; esac
binary="$release/bin/uos-gateway"
if ! test -f "$binary" || test -L "$binary" || ! test -x "$binary"; then echo 'C++ gateway executable is unavailable' >&2; exit 78; fi
if ! test -f "$state_root/.env" || test -L "$state_root/.env"; then echo 'Gateway environment file is unavailable' >&2; exit 78; fi
set -a
. "$state_root/.env"
set +a
unset DENO_DEPLOY DENO_DEPLOYMENT_ID DENO_DEPLOY_BUILD_ID DENO_REGION DENO_TIMELINE
exec "$binary" --mac-service "$state_root" "$release"
