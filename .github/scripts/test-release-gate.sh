#!/usr/bin/env bash
# In-memory GitHub responses only.
set -euo pipefail
export GITHUB_REPOSITORY=example/component
export commit=aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa
export objectID=bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb
gh() {
    [[ $1 == api && $2 == repos/example/component/* ]] || return 2
    case "$2" in
        */git/ref/tags/v1.2.3)
            echo "{\"object\":{\"type\":\"${kind:-tag}\",\"sha\":\"$objectID\"}}" ;;
        */git/tags/"$objectID")
            echo "{\"tag\":\"v1.2.3\",\"object\":{\"type\":\"commit\",\"sha\":\"${target:-$commit}\"}}" ;;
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
