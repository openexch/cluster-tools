#!/bin/bash
# The RED control of aeron_driver.partial_send: the test binary built with the pristine files must fail as an assertion
# (doctest exit status 1, never a crash) whose output carries every expected text, one for each patch.
# Usage: check-unpatched-control.sh <test binary> <expected text> ...
set -uo pipefail
if [ $# -lt 2 ]; then
    echo "usage: $0 <test binary> <expected text> ..." >&2
    exit 64
fi
BIN=$1
shift
OUT=$("$BIN" --no-colors=true 2>&1)
status=$?
echo "$OUT"
if [ "$status" -ne 1 ]; then
    echo "FAIL the unpatched driver has to fail an assertion, got exit status $status"
    exit 1
fi
for text in "$@"; do
    if ! grep -qF -- "$text" <<< "$OUT"; then
        echo "FAIL the unpatched run does not say: $text"
        exit 1
    fi
done
echo "RED  the unpatched driver fails, as it has to"
