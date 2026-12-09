#!/bin/bash
# Proves the strict start of the shipped binaries on the real executables: ct-forwarder and ct-bridge refuse any
# command-line argument (exit 64), and ct-forwarder, ct-bridge and ct-genesis refuse an environment variable under their
# own prefix that they do not read (exit 78, the line names the variable). Every refusal happens before a driver, a
# directory or a socket is touched; the runs are in a clean environment and write nothing. Registered as the ctest
# app.strict_start; runnable by hand too.
#
# Usage: scripts/check-strict-start.sh <ct-forwarder> <ct-bridge> <ct-genesis>
set -euo pipefail

if [ $# -ne 3 ]; then
    echo "usage: $0 <ct-forwarder> <ct-bridge> <ct-genesis>" >&2
    exit 64
fi
FORWARDER=$1
BRIDGE=$2
GENESIS=$3

FAILED=0
pass() { echo "PASS $1"; }
fail() { echo "FAIL $1"; FAILED=$((FAILED + 1)); }

expect() { # name want-exit needle command...
    local name=$1 want=$2 needle=$3
    shift 3
    local out code=0
    out=$("$@" 2>&1) || code=$?
    if [ "$code" -ne "$want" ]; then
        fail "$name: exit $code, want $want"
        printf '%s\n' "$out" | tail -5
    elif ! printf '%s\n' "$out" | grep -qF -- "$needle"; then
        fail "$name: exit $code but the output does not name '$needle':"
        printf '%s\n' "$out" | tail -5
    else
        pass "$name: exit $code ($needle)"
    fi
}

expect forwarder_argument 64 "ct-forwarder: takes no command-line arguments, got '--help'" \
    env -i "$FORWARDER" --help
expect forwarder_version_argument 64 "takes no command-line arguments, got '--version'" \
    env -i "$FORWARDER" --version
expect bridge_argument 64 "ct-bridge: takes no command-line arguments, got 'extra'" \
    env -i "$BRIDGE" extra
expect forwarder_unknown_variable 78 "the environment variable FWD_IDLE_MOD is not a ct-forwarder setting" \
    env -i FWD_IDLE_MOD=sleep "$FORWARDER"
expect bridge_unknown_variable 78 "the environment variable BRIDGE_JOURNAL_STREM is not a ct-bridge setting" \
    env -i BRIDGE_JOURNAL_STREM=4001 "$BRIDGE"
expect genesis_unknown_variable 78 "the environment variable GENESIS_REPLY_TIMEOUT is not a ct-genesis setting" \
    env -i GENESIS_REPLY_TIMEOUT=5000 "$GENESIS" status /nonexistent/genesis.json

echo
if [ "$FAILED" -eq 0 ]; then
    echo "STRICT START PASS"
else
    echo "STRICT START FAIL: $FAILED case(s)"
    exit 1
fi
