# shellcheck shell=bash
# Killing an engine member and bringing it back, for the integration runs. Source it after scripts/engine-env.sh.
#
# An engine member refuses to start (or its archive does) while its directories still look used: the heartbeat of the
# killed process' media driver and its archive mark file count as alive for 10 s. A member started earlier exits, and a
# run that does not look goes on with two members of three. So a restart waits until the bound has passed, counted from
# the kill, and the run then checks that the member is back: its process lives, it is a follower, and it has applied the
# log up to where the leader was at that moment.
#
# The runner has: PID[<kind><node>], start_ae / start_me <node>, node_port, metric, wait_exit or its own stop, CORE_BASE
# (and ME_BASE), log. A kind is ae (core) or me (match engine).

MEMBER_ALIVE_BOUND_S=10
MEMBER_DOWN_S=$((MEMBER_ALIVE_BOUND_S + 2))
declare -A MEMBER_DOWN_AT # ms: when the process was last seen to end
MEMBER_BACK=""            # what the last check saw, for the result line

member_down() { MEMBER_DOWN_AT[$1]=$(date +%s%3N); } # name: its process has just ended

kill_member() { # name: SIGKILL, reaped
    local p=${PID[$1]}
    kill -9 "$p"; wait "$p" 2> /dev/null; unset "PID[$1]"
    member_down "$1"
}

member_metric() { # kind node cluster_role|log_position
    local base prefix=core_
    if [ "$1" = me ]; then base=$ME_BASE; prefix=match_; else base=$CORE_BASE; fi
    metric "http://127.0.0.1:$(node_port "$base" "$2")/metrics" "$prefix$3"
}

member_runs() { # name (an ended child is a zombie until it is waited for)
    local st; st=$(ps -o stat= -p "${PID[$1]:-0}" 2> /dev/null)
    [ -n "$st" ] && [[ "$st" != Z* ]]
}

# member_follows <kind> <node> <nodes of the cluster> [timeout_s] -> 0 when the node follows and has applied the log up to
# the leader's position, read when the node first showed itself as a follower
member_follows() {
    local kind=$1 node=$2 nodes=$3 name=$1$2 end=$((SECONDS + ${4:-60})) i role="" at="" target="" rc
    while [ $SECONDS -lt "$end" ]; do
        if ! member_runs "$name"; then
            rc=none
            [ -n "${PID[$name]:-}" ] && { wait "${PID[$name]}" 2> /dev/null; rc=$?; unset "PID[$name]"; member_down "$name"; }
            MEMBER_BACK="$name NOT BACK: its process ended (exit $rc)"
            return 1
        fi
        role=$(member_metric "$kind" "$node" cluster_role)
        if [ "$role" = 0 ]; then
            for ((i = 0; i < nodes && ${#target} == 0; i++)); do
                [ "$(member_metric "$kind" "$i" cluster_role)" = 2 ] && target=$(member_metric "$kind" "$i" log_position)
            done
            at=$(member_metric "$kind" "$node" log_position)
            if [ -n "$target" ] && [ -n "$at" ] && [ "$at" -ge "$target" ]; then
                MEMBER_BACK="$name follows at log position $at (the leader was at $target)"
                return 0
            fi
        fi
        sleep 0.2
    done
    MEMBER_BACK="$name NOT BACK: role ${role:-none}, log position ${at:-none}, the leader was at ${target:-unknown}"
    return 1
}

# restart_member <kind> <node> <nodes> -> 0 when the killed member is back. MEMBER_DOWN_S counts from its end.
restart_member() {
    local name=$1$2 left
    left=$((${MEMBER_DOWN_AT[$name]:?"$name was not recorded as down"} + MEMBER_DOWN_S * 1000 - $(date +%s%3N)))
    [ $left -le 0 ] || sleep "$((left / 1000)).$(printf '%03d' $((left % 1000)))"
    "start_$1" "$2"
    member_follows "$1" "$2" "$3"
    local rc=$?
    log "$MEMBER_BACK"
    return $rc
}

# cluster_whole <kind> <nodes> -> 0 when one node leads and every other one follows it to its position
cluster_whole() {
    local kind=$1 nodes=$2 i leader="" text=""
    for _ in $(seq 1 120); do
        for ((i = 0; i < nodes; i++)); do [ "$(member_metric "$kind" "$i" cluster_role)" = 2 ] && leader=$i; done
        [ -n "$leader" ] && break
        sleep 0.5
    done
    [ -n "$leader" ] && member_runs "$kind$leader" || { MEMBER_BACK="$kind NOT WHOLE: no leader"; return 1; }
    for ((i = 0; i < nodes; i++)); do
        [ "$i" = "$leader" ] && continue
        member_follows "$kind" "$i" "$nodes" || return 1
        text="$text, $MEMBER_BACK"
    done
    MEMBER_BACK="$nodes of $nodes $kind members: $kind$leader leads$text"
}
