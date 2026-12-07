#!/bin/bash
# The feed harness jar must be a build of a core main commit: its META-INF/feed-harness.properties names core_commit,
# and that commit must be on main's history of the given core clone. core's feed-harness workflow refuses any other
# commit, but a workflow run is not proof; this is checked on the consumer side as well, so the jar's core can always
# be checked out, rebuilt and its main_tree_id recomputed, with no branch kept alive.
#
# Usage: scripts/check-harness-on-main.sh <harness.jar> <core-clone>
# <core-clone> needs main's history (scripts/clone-main.sh, or a checkout with fetch-depth 0 and filter blob:none).
set -euo pipefail

[ $# -eq 2 ] || { echo "usage: $0 <harness.jar> <core-clone>" >&2; exit 64; }
JAR=$1
REPO=$2

COMMIT=$(python3 -I - "$JAR" <<'PY'
import sys, zipfile
with zipfile.ZipFile(sys.argv[1]) as z:
    props = z.read("META-INF/feed-harness.properties").decode("utf-8")
for line in props.splitlines():
    if line.startswith("core_commit="):
        print(line[len("core_commit="):])
        break
PY
) || { echo "FATAL: $JAR carries no META-INF/feed-harness.properties: not a feed harness jar" >&2; exit 1; }
[[ "$COMMIT" =~ ^[0-9a-f]{40}$ ]] || { echo "FATAL: $JAR names core_commit '$COMMIT', not a 40-hex commit" >&2; exit 1; }
git -C "$REPO" rev-parse --verify --quiet "refs/remotes/origin/main^{commit}" >/dev/null \
    || { echo "FATAL: $REPO has no refs/remotes/origin/main (clone core with main's history)" >&2; exit 1; }
if ! git -C "$REPO" merge-base --is-ancestor "$COMMIT" refs/remotes/origin/main 2>/dev/null; then
    echo "FATAL: the feed harness $JAR was built from core $COMMIT, which is not on core main's history" >&2
    exit 1
fi
echo "verified feed harness core_commit $COMMIT is on core main" >&2
