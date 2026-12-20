#!/usr/bin/env bash
# In-memory GitHub responses only.
set -euo pipefail
export GITHUB_REPOSITORY=example/component
export commit=aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa
export objectID=bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb
export fixture_tag=v1.2.3
gh() {
    [[ $1 == api && $2 == repos/example/component/* ]] || return 2
    case "$2" in
        */git/ref/tags/"$fixture_tag")
            echo "{\"object\":{\"type\":\"${kind:-tag}\",\"sha\":\"$objectID\"}}" ;;
        */git/tags/"$objectID")
            echo "{\"tag\":\"$fixture_tag\",\"object\":{\"type\":\"commit\",\"sha\":\"${target:-$commit}\"}}" ;;
        */compare/"$commit"...main\?per_page=1)
            echo "{\"merge_base_commit\":{\"sha\":\"${base:-$commit}\"}}" ;;
        */actions/workflows/*.yml/runs\?event=push\&branch=main\&head_sha="$commit"\&per_page=1)
            [[ $2 != *"/${missing:-none}.yml/"* ]] || return 1
            echo "{\"workflow_runs\":[{\"event\":\"push\",\"head_branch\":\"main\",\"head_sha\":\"${built:-$commit}\",\"status\":\"completed\",\"conclusion\":\"${result:-success}\"}]}" ;;
        *) return 2 ;;
    esac
}
export -f gh
gate() { bash .github/scripts/release-gate.sh "${1:-refs/tags/v1.2.3}" "$commit"; }
reject() { if gate "$@" >/dev/null 2>&1; then echo "unexpected release approval on line ${BASH_LINENO[0]}"; exit 1; fi; }
# Simulate a completed tag request. No live tag, deployment or credentials.
fixture=$(mktemp)
trap 'rm -f "$fixture"' EXIT
export GITHUB_EVENT_PATH="$fixture" GITHUB_EVENT_NAME=workflow_run GITHUB_REF=refs/heads/main
request() {
    jq -n --arg sha "$commit" '{workflow_run: {
        head_repository: {full_name:"example/component"}, event:"push",
        path:".github/workflows/release-tag.yml", conclusion:"success",
        actor:{id:328772}, display_title:"v1.2.3", head_sha:$sha
    }}' | jq "$1" >"$fixture"
}
request '.'
gate
GITHUB_REF=refs/heads/other reject
GITHUB_EVENT_NAME=workflow_dispatch reject
for change in 'actor.id = 1' 'head_repository.full_name = "other/component"' \
              'path = ".github/workflows/ci.yml"' 'event = "pull_request"' \
              'conclusion = "failure"' 'display_title = "v1.2.4"' 'head_sha = "different"'; do
    request ".workflow_run.$change"
    reject
done
request '.'
reject refs/heads/main
reject refs/tags/v01.2.3
reject refs/tags/v1.2.3-rc1
kind=commit reject
target=$objectID reject
base=$objectID reject
built=$objectID reject
result=failure reject
missing=ci reject
missing=aeron reject

# Keep the mock ref, tag object and event consistent even for malformed
# tags so an unrelated lookup failure cannot hide a parser regression.
for fixture_tag in v1.0.0-rc.1 v1.2.3-rc.10 v1.2.3-rc.0 v1.2.3-rc.01 v1.2.3-rc. v1.2.3-rc.1.extra v1.2.3-nightly.1 v1.2.3-rc1; do
    request '.workflow_run.display_title = env.fixture_tag'
    case "$fixture_tag" in
        v1.0.0-rc.1|v1.2.3-rc.10)
            gate "refs/tags/$fixture_tag"
            kind=commit reject "refs/tags/$fixture_tag"
            result=failure reject "refs/tags/$fixture_tag" ;;
        *) reject "refs/tags/$fixture_tag" ;;
    esac
done
python3 -I - <<'PYTEST'
import runpy
pattern = runpy.run_path(".github/scripts/package.py")["VERSION_RE"]
for version in ("1.2.3", "1.0.0-rc.1", "1.2.3-rc.10"):
    assert pattern.fullmatch(version), version
for version in ("1.2.3-rc1", "1.2.3-rc.0", "1.2.3-rc.01", "1.2.3-rc.1.extra", "1.2.3-nightly.1"):
    assert not pattern.fullmatch(version), version
PYTEST
