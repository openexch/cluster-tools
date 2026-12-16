#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
# check-bare-start.sh AERONMD: the media driver starts the way the host runs it, with no LD_* and nothing else in its
# environment but its own AERON_DIR, so it loads libaeron_driver.so and libaeron.so through its RUNPATH alone.
# aeronmd runs until killed: surviving the 2 s timeout (rc 124) is the pass; a library it cannot load exits 127 at once.
set -euo pipefail
aeronmd=${1:?usage: check-bare-start.sh AERONMD}
dir=$(mktemp -d)
trap 'rm -rf -- "$dir"' EXIT
rc=0
env -i AERON_DIR="$dir/aeron" timeout 2 "$aeronmd" > "$dir/aeronmd.log" 2>&1 || rc=$?
if [ "$rc" -ne 124 ]; then
    cat "$dir/aeronmd.log" >&2
    echo "FAIL: $aeronmd with an empty environment exited $rc (expected to stay up: 124)" >&2
    exit 1
fi
echo "ok: $aeronmd stays up with an empty environment"
