#!/bin/sh
# Offline check that a packaged client carries the embedded FIPS node: asked
# for it, the client gets as far as running its own node. A build without the
# node refuses the mode instead. The STUN and relay addresses are dead
# loopback ones and the peer key is a throwaway, so no session can start.
# The caller chooses a disposable XDG_STATE_HOME (the node's key goes there).
set -eu
[ "$#" -ge 1 ] || { echo 'usage: verify-client-node.sh CLIENT_COMMAND...' >&2; exit 2; }
status=0
out=$(timeout 60 "$@" --no-display --fips-mode embedded --fips-stun stun:127.0.0.1:9 \
    --relay ws://127.0.0.1:9 \
    --npub npub10xlxvlhemja6c4dqv22uapctqupfhlxm9h8z3k2e72q4k9hcz7vqpkge6d 2>&1) || status=$?
# 1 is the client's own "could not connect"; a hang, crash or launch failure is not.
[ "$status" = 1 ] || { printf '%s\nclient exited with %s\n' "$out" "$status" >&2; exit 1; }
printf '%s\n' "$out" | grep -F 'embedded FIPS node running as' ||
    { printf '%s\nclient did not start an embedded FIPS node\n' "$out" >&2; exit 1; }
