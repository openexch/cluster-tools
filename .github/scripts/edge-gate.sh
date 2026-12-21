#!/usr/bin/env bash
# Check again just before writing the public SHA tag. Never resolve a moving ref here.
# Usage: edge-gate.sh <sha> <ci.yml run id> <aeron.yml run id>
set -euo pipefail
refuse() { echo "::error::$*" >&2; exit 1; }
[[ $# -eq 3 ]] || refuse "Expected a commit SHA and the ci.yml and aeron.yml run IDs"
sha=$1
shift
[[ ${GITHUB_EVENT_NAME:-} == workflow_dispatch && ${GITHUB_REF:-} == refs/heads/main &&
   ${DRY_RUN:-} == false ]] || refuse "Edge publication requires a manual non-dry run on main"
[[ $sha =~ ^[0-9a-f]{40}$ && ${INPUT_REF:-} == "$sha" ]] || refuse "Use the full requested commit SHA for Edge"
repo="repos/$GITHUB_REPOSITORY"
gh api "$repo/compare/$sha...main?per_page=1" | jq -e --arg sha "$sha" \
    '.merge_base_commit.sha == $sha' >/dev/null || refuse "$sha is not on main"
for workflow in ci.yml aeron.yml; do
    run=$1
    shift
    [[ $run =~ ^[1-9][0-9]*$ ]] || refuse "Expected the $workflow run ID"
    gh api "$repo/actions/workflows/$workflow/runs?branch=main&head_sha=$sha&per_page=100" |
        jq -e --arg sha "$sha" --arg run "$run" '[.workflow_runs[] | select(.event == "schedule" or .event == "workflow_dispatch")] | max_by(.id) |
            (.id | tostring) == $run and .head_sha == $sha and .head_branch == "main" and
            .status == "completed" and .conclusion == "success"' >/dev/null ||
        refuse "The latest full $workflow run on main for $sha must be successful and match run $run"
done
