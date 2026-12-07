#!/bin/bash
# A history-only clone of a repository's main (commits and trees, no file contents: --filter=blob:none), or a fetch of
# main into such a clone when <dest> already holds one. Blobs are fetched on demand. Transient errors are retried: up
# to 6 retries, 5 s apart, the policy of every pinned download here. Nothing read from the clone is trusted by name:
# callers check what they take (a blob id, an ancestry, a sha256).
#
# Usage: scripts/clone-main.sh <https-url> <dest>
# With CLONE_OFFLINE=1 nothing is downloaded: <dest> must already be a clone.
set -euo pipefail

[ $# -eq 2 ] || { echo "usage: $0 <https-url> <dest>" >&2; exit 64; }
URL=$1
DEST=$2

if [ "${CLONE_OFFLINE:-0}" = "1" ]; then
    git -C "$DEST" rev-parse --verify --quiet refs/remotes/origin/main >/dev/null \
        || { echo "FATAL: CLONE_OFFLINE=1 and $DEST holds no clone of $URL" >&2; exit 1; }
    exit 0
fi
for attempt in 1 2 3 4 5 6 7; do
    if [ -d "$DEST/.git" ]; then
        git -C "$DEST" fetch --quiet --filter=blob:none origin +refs/heads/main:refs/remotes/origin/main && exit 0
    else
        rm -rf "$DEST"
        git clone --quiet --filter=blob:none --no-checkout "$URL" "$DEST" && exit 0
    fi
    [ "$attempt" -lt 7 ] || break
    echo "clone-main: $URL failed (attempt $attempt), retrying in 5 s" >&2
    sleep 5
done
echo "FATAL: could not clone or fetch main of $URL" >&2
exit 1
