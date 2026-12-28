#!/bin/bash
# Sourced by run-forwarder-it.sh: the scenario "late-orders" (IT_HARNESS needed). Orders accepted by the core just before
# every forwarder, or the whole match engine, is gone for 15 to 22 seconds. Four results, each judged by
# late-orders-check.py from balances, holds, order states and metrics:
#   late-in-time     nothing is stopped: a MARKET, an IOC and a FOK trade
#   late-forwarders  both forwarders are stopped (SIGTERM): the same three end REJECTED / ME_REJECTED / meReason 19 with their
#                    holds released and nothing filled; a LIMIT GTC accepted beside them rests; a stop order that fired
#                    in the pause has no time limit and executes; an older resting LIMIT is not touched
#   late-match       the same with the three match engine members stopped (SIGTERM) and gone for 18 s
#   late-match-lost  the same with the three members killed (SIGKILL) and gone for 22 s
# Order entry closes with NO_MATCHING and opens again without an operator: 5 s after the forwarders stop, about 11 s after
# the match engine stops, and about 17 s after it is killed: Aeron needs 5 s to see that nobody is there. Orders accepted
# until then are the ones the time limit is for.
# The stop order fires through one MarketTick of the runner's own FORWARDER session: with every forwarder or the match
# engine gone no real tick exists. The cluster runs on one host, so on ONE clock: a difference between the clocks of the
# core and the match engine is not tested here.
LATE_ONE=100000000
late_px() { echo $(($1 * LATE_ONE / 100)); } # hundredths -> 8 decimals
late_say() { echo "$*" >&"$LATE_IN"; }
late_answer() { # tag timeout_s -> LATE_ANSWER (the fields after the tag)
    LATE_ANSWER=""
    for _ in $(seq 1 $(($2 * 20))); do
        LATE_ANSWER=$(sed -n "s/^ANSWER $1 //p" "$LATE/shell.log" | head -1)
        [ -n "$LATE_ANSWER" ] && return 0
        sleep 0.05
    done
    return 1
}
late_order() { # case name user side type tif priceHundredths quantity stopHundredths
    late_say "order $1.$2 $3 $4 $5 $6 $(late_px "$7") $(($8 * LATE_ONE)) $(late_px "$9")"
}
late_order_id() { # case name -> its order id, empty when it was refused
    late_answer "$1.$2" 10; [[ "$LATE_ANSWER" == ACK* ]] && awk '{ print $2 }' <<< "$LATE_ANSWER"
}
late_wait_end() { # orderId timeout_s: any terminal status
    for _ in $(seq 1 $(($2 * 10))); do
        awk -v o="$1" '$1 == "EVENT" && $2 == o { l = $5 } END { exit l !~ /^(FILLED|CANCELLED|REJECTED|EXPIRED)$/ }' "$LATE/shell.log" && return 0
        sleep 0.1
    done
    return 1
}
late_wait_status() { # orderId status timeout_s
    for _ in $(seq 1 $(($3 * 10))); do
        awk -v o="$1" -v s="$2" '$1 == "EVENT" && $2 == o { l = $5 } END { exit l != s }' "$LATE/shell.log" && return 0
        sleep 0.1
    done
    return 1
}
late_quiet() { # nothing pending at the core and every journal record settled
    local l next
    for _ in $(seq 1 120); do
        l=$(leader_of me) && next=$(metric "http://127.0.0.1:$(node_port $ME_BASE "$l")/metrics" match_engine_next_journal_seq) &&
            [ "$(ae_counter core_pending_commands)" = 0 ] && [ "$(ae_counter core_release_backlog)" = 0 ] &&
            [ -n "$next" ] && [ "$(bridge_metric bridge_core_cursor)" = $((next - 1)) ] && return 0
        sleep 0.5
    done
    return 1
}
late_snap() { # name: balances with holds, every order, the resting legs, the metrics of all six members
    local i
    t1core invariants > "$LATE/$1.invariants" 2>&1
    sed -n 's/^ANSWER .* ACK \([0-9]*\) .*/\1/p' "$LATE/shell.log" | sort -un > "$LATE/$1.ids"
    t1core dump --orders "$LATE/$1.ids" > "$LATE/$1.dump" 2>&1
    leader_of me > /dev/null && open_orders "$LATE/$1.open" 2> "$LATE/$1.open.log"
    for i in 0 1 2; do
        curl -s --max-time 2 "http://127.0.0.1:$(node_port $CORE_BASE $i)/metrics" > "$LATE/$1.core$i"
        curl -s --max-time 2 "http://127.0.0.1:$(node_port $ME_BASE $i)/metrics" > "$LATE/$1.match$i"
    done
}
late_gate_bg() { # file: "<ms> <reason bits of the global gate>" ten times a second
    python3 -I - "http://127.0.0.1:$(node_port $CORE_BASE "$(leader_of ae)")/metrics" > "$1" <<'PY' &
import sys, time, urllib.request
while True:
    try:
        for l in urllib.request.urlopen(sys.argv[1], timeout=1).read().decode().splitlines():
            if l.startswith("core_order_entry_gate_reasons "):
                print(int(time.time() * 1000), int(float(l.split()[1])), flush=True)
    except OSError:
        pass
    time.sleep(0.1)
PY
    PID[late-gate]=$!
}
late_now() { date +%s%3N; }

late_case() { # case (in-time | forwarders | match | match-lost) seconds
    local c=$1 pause=$(($2 * 1000)) sent=0 stop market ioc fok gtc version t0 t1 i
    # a market that reopened fires no stop before its next trade: one trade first, then a fresh stop order
    late_order "$c" first 2 BUY MARKET GTC 0 1 0
    late_wait_status "$(late_order_id "$c" first)" FILLED 20 || log "late-orders $c: the first MARKET did not fill"
    late_order "$c" stop 3 SELL STOP_LOSS GTC 0 1 "$([ "$c" = in-time ] && echo 800 || echo 950)" # the tick of the pauses: bid 9.00
    stop=$(late_order_id "$c" stop); late_wait_status "$stop" PENDING_TRIGGER 10
    late_quiet || log "late-orders $c: not quiet before the case"
    [ "$c" = in-time ] || sleep 11 # the resting LIMIT is older than the limit in every case
    late_snap "$c.before"
    version=$(ae_counter 'core_market_book_version{market="1"}')
    late_gate_bg "$LATE/$c.gate"
    t0=$(late_now)
    case "$c" in
    forwarders) kill -TERM "${PID[fwdA]}" "${PID[fwdB]}"; wait_exit fwdA 5; wait_exit fwdB 5 ;;
    match) for i in 0 1 2; do kill -TERM "${PID[me$i]}"; done; for i in 0 1 2; do wait_exit "me$i" 10 || log "me$i did not stop"; member_down "me$i"; done ;;
    match-lost) for i in 0 1 2; do kill -9 "${PID[me$i]}"; done; for i in 0 1 2; do kill_member "me$i"; done ;;
    esac
    late_order "$c" market 2 BUY MARKET GTC 0 1 0
    late_order "$c" fok 2 BUY LIMIT FOK 1100 3 0
    # the last command with a time limit, then two without one: the fired stop and the LIMIT GTC
    late_order "$c" ioc 2 BUY LIMIT IOC 1100 2 0
    [ "$c" = in-time ] || late_say "tick $c.tick $((version + 1)) $(late_px 900) $(late_px 1100)"
    late_order "$c" gtc 2 BUY LIMIT GTC 970 1 0
    for i in market ioc fok gtc; do late_order_id "$c" $i > /dev/null; done
    if [ "$c" != in-time ]; then
        late_answer "$c.tick" 10; late_wait_status "$stop" PENDING_NEW 5
        t1=$(late_now)
        late_snap "$c.paused"
        while [ $(($(late_now) - t0)) -lt "$pause" ]; do
            if [ $sent = 0 ] && tail -n 1 "$LATE/$c.gate" | grep -qv ' 0$'; then
                sent=1; late_order "$c" closed 2 BUY LIMIT GTC 960 1 0; late_answer "$c.closed" 5
            fi
            sleep 0.05
        done
        if [ "$c" = forwarders ]; then
            start_fwd fwdA "$FWD" "$FWDA_CORE" "$FWDA_ME" 24001; start_fwd fwdB "$FWD" "$FWDB_CORE" "$FWDB_ME" 24002
        else for i in 0 1 2; do start_me "$i"; done; fi
        late_wait_status "$stop" FILLED 90 || log "late-orders $c: the fired stop did not fill"
    fi
    for i in market ioc fok; do late_wait_end "$(late_order_id "$c" $i)" 90 || log "late-orders $c: $i did not end"; done
    late_wait_status "$(late_order_id "$c" gtc)" NEW 30 || log "late-orders $c: gtc does not rest"
    wait_ready 24001 60; wait_ready 24002 60
    for _ in $(seq 1 120); do [ "$(ae_counter core_order_entry_gate_reasons)" = 0 ] && break; sleep 0.5; done
    if ! kill -0 "${PID[bridge]}" 2> /dev/null; then
        wait_exit bridge 1; log "late-orders $c: the bridge exited $WAIT_RC and is started again"; start_bridge; sleep 5
    fi
    late_quiet || log "late-orders $c: not quiet after the case"
    OTHER_LEGS=$((OTHER_LEGS + 1)) # the LIMIT GTC rests; the first MARKET, the three immediate orders and the stop never do
    [ "$c" = in-time ] || EXPECT_TOO_LATE=$((${EXPECT_TOO_LATE:-0} + 3))
    late_snap "$c.after"
    kill "${PID[late-gate]}"; wait_exit late-gate 2
    echo "$t0 ${t1:-0}" > "$LATE/$c.times"
    local whole=1; [[ "$c" != match* ]] || cluster_whole me 3 || whole=0
    local out rc; out=$(python3 -I "$HERE/late-orders-check.py" "$LATE" "$c" 2>&1); rc=$?
    while IFS= read -r i; do log "  $i"; done <<< "$out"
    oracle "late-$c" 24001 24002 || { rc=1; log "  FAIL the delivery oracle"; }
    [[ "$c" != match* ]] || log "  $MEMBER_BACK"
    [ $whole = 1 ] || { rc=1; out="$out"$'\n'"FAIL $MEMBER_BACK"; }
    if [ $rc = 0 ]; then result "late-$c" ok "$(grep -c '^ok' <<< "$out") checks; $ORACLE_DETAIL"
    else result "late-$c" fail "$(grep '^FAIL' <<< "$out" | tr '\n' ';') $ORACLE_DETAIL"; fi
}

late_scenario() {
    [ -n "$HARNESS" ] || { result late-orders fail "NOT RUN: IT_HARNESS is not set"; return; }
    LATE="$W/late"; rm -rf "$LATE"; mkdir -p "$LATE"
    start_fwd fwdB "$FWD" "$FWDB_CORE" "$FWDB_ME" 24002; wait_ready 24002 60 || log "fwdB not ready"
    local u
    for u in 1 2 3; do t1core deposit $u 1 $((1000 * LATE_ONE)) >> "$LATE/deposit.log" 2>&1; done
    mkfifo "$LATE/in"
    java "${JAVA_OPTS[@]}" -cp "$CORE_JAR" "$HERE/ItCoreDriver.java" shell "$DRIVER_DIR" "$CORE_INGRESS" "$GENESIS" \
        < "$LATE/in" > "$LATE/shell.log" 2> "$LATE/shell.err" &
    PID[late-shell]=$!
    exec {LATE_IN}> "$LATE/in"
    for _ in $(seq 1 600); do grep -q '^SHELL armed' "$LATE/shell.log" && break; sleep 0.1; done
    late_order book bid 1 BUY LIMIT GTC 1000 100 0
    late_order book ask 1 SELL LIMIT GTC 1100 100 0
    late_order book rest 4 BUY LIMIT GTC 980 3 0
    for u in bid ask rest; do late_wait_status "$(late_order_id book $u)" NEW 20 || log "late-orders: $u does not rest"; done
    OTHER_LEGS=$((OTHER_LEGS + 3))
    # a MARKET order needs a quote of the core's own
    for _ in $(seq 1 100); do [ "$(ae_counter 'core_market_best_ask{market="1"}')" = "$(late_px 1100)" ] && break; sleep 0.1; done
    late_case in-time 0
    late_case forwarders 15
    late_case match 18
    late_case match-lost 22
    late_say quit; exec {LATE_IN}>&-; wait_exit late-shell 10
    kill -TERM "${PID[fwdB]}"; wait_exit fwdB 5
}
