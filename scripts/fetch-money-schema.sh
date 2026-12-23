#!/bin/bash
# Extracts the money schema dependencies.lock pins, by content, from a core clone, and verifies it.
#
# Usage: scripts/fetch-money-schema.sh <core-clone> <dest> [<dependencies.lock>]
#
# The pin is a content id, never a commit: money_schema_blob (the git blob id of the file, `git hash-object`) and
# money_schema_sha256. The blob must be reachable from the clone's refs/remotes/origin/main at money_schema_path
# (the schema was on core main at some commit, so it stays fetchable and anyone can recompute both ids from main;
# no branch or tag has to be kept alive). The clone needs main's history but no file contents: a
# `git clone --filter=blob:none` is enough, the one blob is fetched on demand.
set -euo pipefail

if [ $# -lt 2 ] || [ $# -gt 3 ]; then
    echo "usage: $0 <core-clone> <dest> [<dependencies.lock>]" >&2
    exit 64
fi
REPO=$1
DEST=$2
LOCK=${3:-$(cd "$(dirname "$0")/.." && pwd)/dependencies.lock}

lock() {
    python3 -I -c 'import json,sys; print(json.load(open(sys.argv[1]))[sys.argv[2]])' "$LOCK" "$1"
}
BLOB=$(lock money_schema_blob)
WANT=$(lock money_schema_sha256)
SCHEMA_PATH=$(lock money_schema_path)
[[ "$BLOB" =~ ^[0-9a-f]{40}$ ]] || { echo "FATAL: money_schema_blob must be a 40-hex git blob id, got '$BLOB'" >&2; exit 1; }
[[ "$WANT" =~ ^[0-9a-f]{64}$ ]] || { echo "FATAL: money_schema_sha256 must be 64 hex, got '$WANT'" >&2; exit 1; }

MAIN=refs/remotes/origin/main
git -C "$REPO" rev-parse --verify --quiet "$MAIN^{commit}" >/dev/null \
    || { echo "FATAL: $REPO has no $MAIN (clone core with main's history)" >&2; exit 1; }
FIRST=$(git -C "$REPO" log --reverse --format=%H --find-object="$BLOB" "$MAIN" -- "$SCHEMA_PATH" | sed -n 1p)
if [ -z "$FIRST" ]; then
    echo "FATAL: money_schema_blob $BLOB was never $SCHEMA_PATH on core main ($REPO $MAIN)" >&2
    exit 1
fi
mkdir -p "$(dirname "$DEST")"
git -C "$REPO" cat-file blob "$BLOB" > "$DEST.tmp"
GOT=$(sha256sum "$DEST.tmp" | cut -d' ' -f1)
if [ "$GOT" != "$WANT" ]; then
    echo "FATAL: blob $BLOB has sha256 $GOT, the lock pins $WANT" >&2
    rm -f "$DEST.tmp"
    exit 1
fi
mv "$DEST.tmp" "$DEST"
echo "verified $(basename "$DEST") $GOT (blob $BLOB, on core main since $FIRST)" >&2
