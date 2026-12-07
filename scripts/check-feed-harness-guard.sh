#!/bin/bash
# Negative controls of the feed harness pin: cmake/VerifyFeedHarness.cmake accepts a jar whose bytes, money and journal
# schema sha256, main_tree_id and clean build match the lock, and refuses each mismatch by name; and
# scripts/check-harness-on-main.sh accepts a jar built from a main commit and refuses one built from a branch commit.
# Fake jars and a fake core repository in a scratch directory: no network.
#
# Usage: scripts/check-feed-harness-guard.sh <cmake>
set -uo pipefail
[ $# -eq 1 ] || { echo "usage: $0 <cmake>" >&2; exit 64; }
CMAKE=$1
HERE=$(cd "$(dirname "$0")/.." && pwd)
WORK=$(mktemp -d -t ct-harness-guard.XXXXXX)
trap 'rm -rf "$WORK"' EXIT
FAILURES=0
pass() { echo "PASS $1"; }
fail() { echo "FAIL $1: $2"; FAILURES=$((FAILURES + 1)); }

MONEY=5e3e59148ec72438805f6ae872315e4a1de49fe94da9c3a93e39425c18850a00
JOURNAL=e59dcca1bd105f0d1485fb1e81c9b6125f3f415c7ca575bed8637ecca01f0597
TREE=3b5024ba54a70e0896c54d3d4bc937c75c99388d2e9d8c7e7fece3f5a5a1d9f0

# jar <out> <properties text>: a zip holding only META-INF/feed-harness.properties
jar() {
    python3 -I - "$1" "$2" <<'PY'
import sys, zipfile
with zipfile.ZipFile(sys.argv[1], "w") as z:
    z.writestr("META-INF/feed-harness.properties", sys.argv[2])
PY
}
props() { # <commit> <money> <journal> <tree|-> <dirty>
    local p="core_commit=$1"$'\n'"core_worktree_dirty=$5"$'\n'"money_schema_sha256=$2"$'\n'"me_journal_schema_sha256=$3"$'\n'
    [ "$4" = "-" ] || p+="main_tree_id=$4"$'\n'
    printf '%s' "$p"
}
# lock <out> <jar-sha256>
lock() {
    cat > "$1" <<JSON
{"money_schema_sha256": "$MONEY", "me_journal_schema_sha256": "$JOURNAL",
 "feed_harness_sha256": "$2", "feed_harness_main_tree_id": "$TREE"}
JSON
}
# verify <case> <jar> <lock> <expected refusal text or "">
verify() {
    "$CMAKE" -DCT_FEED_HARNESS_JAR="$2" -DCT_LOCK_FILE="$3" -DCT_WORK_DIR="$WORK/w-$1" \
        -P "$HERE/cmake/VerifyFeedHarness.cmake" > "$WORK/$1.out" 2>&1
    local rc=$?
    local text
    text=$(tr '\n' ' ' < "$WORK/$1.out" | tr -s ' ')
    if [ -z "$4" ]; then
        if [ $rc -eq 0 ] && grep -q "(verified)" <<<"$text"; then pass "verify.$1"; else fail "verify.$1" "$text"; fi
    elif [ $rc -eq 0 ]; then
        fail "verify.$1" "accepted"
    elif grep -qF -- "$4" <<<"$text"; then
        pass "verify.$1"
    else
        fail "verify.$1" "refused without '$4': $text"
    fi
}
# case_jar <case> <properties>: a jar and a lock that pins that jar's sha256
case_jar() {
    jar "$WORK/$1.jar" "$2"
    lock "$WORK/$1.lock" "$(sha256sum "$WORK/$1.jar" | cut -d' ' -f1)"
}

C=1111111111111111111111111111111111111111
case_jar good "$(props $C $MONEY $JOURNAL $TREE false)"
verify accepts_the_pinned_jar "$WORK/good.jar" "$WORK/good.lock" ""
case_jar tree "$(props $C $MONEY $JOURNAL 4444444444444444444444444444444444444444444444444444444444444444 false)"
verify refuses_another_main_tree_id "$WORK/tree.jar" "$WORK/tree.lock" "dependencies.lock feed_harness_main_tree_id is $TREE"
case_jar notree "$(props $C $MONEY $JOURNAL - false)"
verify refuses_a_jar_without_main_tree_id "$WORK/notree.jar" "$WORK/notree.lock" "main_tree_id ''"
case_jar dirty "$(props $C $MONEY $JOURNAL $TREE true)"
verify refuses_a_dirty_build "$WORK/dirty.jar" "$WORK/dirty.lock" "core_worktree_dirty='true'"
case_jar money "$(props $C 5555555555555555555555555555555555555555555555555555555555555555 $JOURNAL $TREE false)"
verify refuses_another_money_schema "$WORK/money.jar" "$WORK/money.lock" "dependencies.lock money_schema_sha256 is $MONEY"
case_jar journal "$(props $C $MONEY 6666666666666666666666666666666666666666666666666666666666666666 $TREE false)"
verify refuses_another_journal_schema "$WORK/journal.jar" "$WORK/journal.lock" "the lock pins $JOURNAL"
lock "$WORK/sha.lock" 7777777777777777777777777777777777777777777777777777777777777777
verify refuses_another_jar_sha256 "$WORK/good.jar" "$WORK/sha.lock" "dependencies.lock feed_harness_sha256 is 7777"
python3 -I -c 'import json,sys; l=json.load(open(sys.argv[1])); del l["feed_harness_main_tree_id"]; json.dump(l, open(sys.argv[2], "w"))' \
    "$WORK/good.lock" "$WORK/nokey.lock"
verify refuses_a_lock_without_the_tree_pin "$WORK/good.jar" "$WORK/nokey.lock" "feed_harness_main_tree_id is missing"
python3 -I - "$WORK/nojar.jar" <<'PY'
import sys, zipfile
with zipfile.ZipFile(sys.argv[1], "w") as z:
    z.writestr("META-INF/MANIFEST.MF", "Manifest-Version: 1.0\n")
PY
verify refuses_a_jar_without_properties "$WORK/nojar.jar" "$WORK/good.lock" "not a feed harness jar"

# check-harness-on-main.sh: a fake core whose main has one commit and a branch another
CORE="$WORK/core"
git init -q -b main "$CORE"
git -C "$CORE" -c user.name=t -c user.email=t@t -c commit.gpgsign=false commit -q --allow-empty -m main
MAIN_SHA=$(git -C "$CORE" rev-parse HEAD)
git -C "$CORE" update-ref refs/remotes/origin/main "$MAIN_SHA"
git -C "$CORE" checkout -q -b topic
git -C "$CORE" -c user.name=t -c user.email=t@t -c commit.gpgsign=false commit -q --allow-empty -m branch
BRANCH_SHA=$(git -C "$CORE" rev-parse HEAD)
on_main() { # <case> <commit> <expected refusal text or "">
    jar "$WORK/on-$1.jar" "$(props "$2" $MONEY $JOURNAL $TREE false)"
    "$HERE/scripts/check-harness-on-main.sh" "$WORK/on-$1.jar" "$CORE" > "$WORK/on-$1.out" 2>&1
    local rc=$?
    if [ -z "$3" ]; then
        if [ $rc -eq 0 ]; then pass "on_main.$1"; else fail "on_main.$1" "$(cat "$WORK/on-$1.out")"; fi
    elif [ $rc -eq 0 ]; then
        fail "on_main.$1" "accepted"
    elif grep -qF -- "$3" "$WORK/on-$1.out"; then
        pass "on_main.$1"
    else
        fail "on_main.$1" "$(cat "$WORK/on-$1.out")"
    fi
}
on_main accepts_a_main_commit "$MAIN_SHA" ""
on_main refuses_a_branch_commit "$BRANCH_SHA" "which is not on core main's history"
on_main refuses_an_unknown_commit 2222222222222222222222222222222222222222 "which is not on core main's history"
on_main refuses_a_short_commit abc1234 "not a 40-hex commit"

if [ "$FAILURES" -ne 0 ]; then
    echo "check-feed-harness-guard: $FAILURES failure(s)"
    exit 1
fi
echo "check-feed-harness-guard: PASS"
