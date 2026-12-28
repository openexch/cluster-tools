#!/bin/bash
# The ct-genesis integration run on real processes, one host, serial. Each topology starts from wiped state:
#   - the C media driver built from the verified Aeron tree (the tool's external mode and the bridge),
#   - a 3-node core (core-cluster.jar), the key table of the runner (ADMIN 1, TOOL 2, BRIDGE 3, GATEWAY 5 and 8,
#     FORWARDER 6),
#   - a 3-node ME (match-cluster.jar, config mode, the settlement journal and its archive), ADMIN key 4,
#   - ct-bridge and ct-forwarder (this build) in external mode, started after arm_money_journal: core_genesis waits for
#     both,
#   - ct-genesis (this build) and ct_genesis_tc (the seams and CT_GENESIS_TC_EXIT_AFTER_SENDS) for the controls.
# The genesis input is the repo's genesis.example.json with a random genesisId per topology.
#
# Topologies (default all, in this order):
#   full-external   every phase in order with `status` after each (the last complete phase named, the previous verb
#                   refused), `verify` DONE (behaviour 5, the planned limits, gate OPEN, the record), a second me_genesis
#                   refused `cluster is not empty: genesis refused`, then the ME alone wiped beside the core with its
#                   history: still refused for the core's facts, and the RED of the emptiness check on the same pair
#                   (ct_genesis_tc EMPTINESS_CHECK off sends the EngineConfig: `genesis ran on a cluster with history`).
#                   Without the wipe the ME members' config hash would refuse first
#   killed-fund     phases to configure_risk, then ct_genesis_tc killed after the third deposit: status shows fund
#                   PARTIAL and NOT_A_PREFIX, fund refused `genesis state is not a prefix of the plan: ...` naming wipe and
#                   redo; the RED of the prefix check (PREFIX_CHECK off must continue: `genesis continued from an unknown
#                   state`)
#   killed-core     ct_genesis_tc killed after the genesis CoreConfig (before the gate OPEN): core_genesis PARTIAL, every
#                   later verb refused
#   held-limits     full-external with the gate held: the input with another limits record is refused after core_genesis and after
#                   fund with both values named, the first one goes on; the gate stays held, and open_gate straight after it repeats
#                   the OPEN until the bridge has bound the ME epoch
#   full-held       a held genesis whose forwarder starts last: core_genesis names it and sends nothing; then core_genesis as
#                   it ran without that look (ct_genesis_tc SERVICES_CHECK off), the core closes with NO_MATCHING beside
#                   GENESIS, and configure_risk, fund and verify_funded still go on; activate waits for the forwarder,
#                   verify is not DONE before it; then verify DONE with the gate held, and open_gate opens it
#   limits-red      a held genesis with ct_genesis_tc LIMITS_STEP off: the core refuses the first deposit with
#                   LIMITS_MISSING and nothing is booked, the RED of the CoreLimitsSet step
#   full-embedded   every phase with GENESIS_DRIVER_MODE=embedded, over the activation record the earlier topology left
#                   (a second genesis after a wipe starts clean)
#   full-external-engines  the full-external rows with the engines on the external driver: every core and ME node
#                   runs TRANSPORT_DRIVER_MODE=external on its own aeronmd (driver.properties + driver-dev.properties,
#                   the console's launch), the tool in external mode on the host aeronmd started the same way
#   add-market      after a whole genesis ct-forwarder runs under load on market 1 while market 6 is listed (prepare, core,
#                   match, open): the forwarder gets the new book without a new session or subscription, orders of the new
#                   market reach the core as quotes, and again after a new ME leader
#   hold-seal       a crossing order is in the core while ct-forwarder is frozen, then the core is paused (ExchangeHold): a
#                   new order is refused by name, the order from before reaches the ME and its trade is booked in the
#                   pause; the core is closed for good (ExchangeSeal), and ct-bridge and ct-forwarder go on
#   late-forwarder  a held genesis without a forwarder: core_genesis waits its whole default time (60 s) and is refused,
#                   nothing sent; the forwarder starts, and the same core_genesis on the same plan and the same members goes
#                   on to the end: balances as funded, verify DONE, open_gate opens
#   late-forwarder-ext-engines  the same with the engines on the external driver, as in full-external-engines
#   late-forwarder-open  the same with a genesis that opens the gate itself (OPEN_AT_GENESIS): refused without a forwarder,
#                   then core_genesis goes on and opens the gate; open_gate is not needed
#   order-path      the way of an order from the gateway to the fill on the user's stream, with load through the death of
#                   both leaders; every trade, balance and stream event is compared with the journals (order_path.py). In
#                   the default list only with IT_GATEWAY_BIN
#   order-path-restarts  the same comparison after snapshots of both engines under load (the core's in shadow mode), the restart
#                   of one member of each from its snapshot, and the restart of all six; the money part of the core's start
#                   check, and then the operator's, are passed with the operator's tool
#   order-path-money-database  the same with the money projector on a PostgreSQL of its own, which answers the start check;
#                   the operator passes his own part alone. In the default list only with IT_CORE_PROJECTOR_JAR too
#
# Engine driver modes: every topology above except the two -engines ones runs the engines on their embedded driver.
# Both need IT_DRIVER_PROPERTIES: the driver.properties dependencies.lock pins (its sha256 is
# checked against driver_properties_sha256; scripts/stage-driver-properties.sh stages it from a match checkout).
#
# Usage: app/genesis/it/run-genesis-it.sh <cmake-build-dir> <core-cluster.jar> <match-cluster.jar> [topology ...]
# Env: IT_WORK (work dir, default mktemp), IT_KEEP=1 keep it, IT_DRIVER_PROPERTIES (see above). For order-path:
#   IT_GATEWAY_BIN (the directory of oe-gateway and oe-stream), IT_GATEWAY_TESTS (tests/it of the gateway checkout they were
#   built from) and IT_CORE_PROBE_JAR (that checkout's CoreProbe); the two with restarts also IT_CORE_BRIDGE_JAR (the
#   core's core-bridge.jar, its operator tool), and order-path-money-database IT_CORE_PROJECTOR_JAR (core-projector.jar) and
#   IT_POSTGRES_BIN (the directory of initdb and postgres, default the newest under /usr/lib/postgresql).
set -uo pipefail

if [ $# -lt 3 ]; then
    echo "usage: $0 <cmake-build-dir> <core-cluster.jar> <match-cluster.jar> [topology ...]" >&2
    exit 64
fi
BUILD=$(cd "$1" && pwd)
CORE_JAR=$(cd "$(dirname "$2")" && pwd)/$(basename "$2")
ME_JAR=$(cd "$(dirname "$3")" && pwd)/$(basename "$3")
shift 3
TOPOLOGIES=("$@")
[ ${#TOPOLOGIES[@]} -eq 0 ] && TOPOLOGIES=(full-external killed-fund killed-core limits-red full-held held-limits full-embedded full-external-engines add-market hold-seal late-forwarder late-forwarder-ext-engines late-forwarder-open ${IT_GATEWAY_BIN:+order-path order-path-restarts ${IT_CORE_PROJECTOR_JAR:+order-path-money-database}})
HERE=$(cd "$(dirname "$0")" && pwd)
# shellcheck source=SCRIPTDIR/../../../scripts/engine-env.sh
. "$HERE/../../../scripts/engine-env.sh"
# shellcheck source=SCRIPTDIR/../../../scripts/engine-member.sh
. "$HERE/../../../scripts/engine-member.sh"
EXAMPLE="$HERE/../genesis.example.json"
TOOL=$(find "$BUILD/app/genesis" -maxdepth 1 -name ct-genesis -type f -perm -u+x | head -1)
TC=$(find "$BUILD/app/genesis" -maxdepth 1 -name ct_genesis_tc -type f -perm -u+x | head -1)
BRIDGE=$(find "$BUILD/app/bridge" -maxdepth 1 -name ct-bridge -type f -perm -u+x | head -1)
FORWARDER=$(find "$BUILD/app/forwarder" -maxdepth 1 -name ct-forwarder -type f -perm -u+x | head -1)
AERONMD=$(find "$BUILD/aeron" -name aeronmd -type f | head -1)
for f in TOOL TC BRIDGE FORWARDER AERONMD; do [ -x "${!f}" ] || { echo "FATAL: $f not built" >&2; exit 1; }; done

W=${IT_WORK:-$(mktemp -d -t ct-genesis-it.XXXXXX)}
mkdir -p "$W"
W=$(cd "$W" && pwd) # an engine member refuses a relative BASE_DIR
declare -A PID
SHM=""; D=""
teardown() {
    for name in "${!PID[@]}"; do kill -9 "${PID[$name]}" 2>/dev/null || true; done
    local orphan
    for orphan in $(jobs -p); do kill -9 "$orphan" 2>/dev/null || true; done
    wait 2>/dev/null || true
    PID=()
    [ -n "$SHM" ] && rm -rf "$SHM"
    SHM=""
}
cleanup() {
    teardown
    if [ "${IT_KEEP:-0}" != "1" ]; then rm -rf "$W"; else echo "work dir kept: $W"; fi
}
trap cleanup EXIT
trap 'exit 143' TERM INT HUP

hex() { printf "$1%.0s" $(seq 1 32); }
CORE_KEYS="1:ADMIN:$(hex 11)::users=*;2:TOOL:$(hex 22)::users=*;3:BRIDGE:$(hex 33)::users=*;5:GATEWAY:$(hex 55)::users=*;6:FORWARDER:$(hex 66)::users=*;8:GATEWAY:$(hex 88)::users=*;$MEMBER_KEY_ENTRY"
ME_KEYS="4:ADMIN:$(hex 44)::users=*;6:FORWARDER:$(hex 6a)::users=*;12:GATEWAY:$(hex c2)::users=*;$MEMBER_KEY_ENTRY"
# The bridge's ME journal reader key (GATEWAY 12): the members name its id in SETTLEMENT_JOURNAL_READER_KEY_IDS and in
# SETTLEMENT_JOURNAL_BRIDGE_KEY_IDS.
ME_JOURNAL_READER="12:GATEWAY:$(hex c2)"
ME_JOURNAL_READER_KEY_ID=${ME_JOURNAL_READER%%:*}
# Every port stays below 32768: from there on the kernel gives ports to sockets that ask for any (the response
# channels, the replays, each client connection), and a member whose port is taken does not start.
CORE_BASE=30000
ME_BASE=31000
# An engine member's HTTP endpoint (/health, /ready, /metrics): base + node x CLUSTER_PORT_STRIDE (100 here) + the node
# endpoint offset of the cluster port rule (beside the UDP offsets 1..5)
NODE_ENDPOINT_OFFSET=6
node_port() { echo $(($1 + KIT_PORT_STRIDE * $2 + NODE_ENDPOINT_OFFSET)); }
BRIDGE_PORT=31909
FORWARDER_PORT=31910
CORE_INGRESS="0=localhost:$((CORE_BASE + 2)),1=localhost:$((CORE_BASE + 102)),2=localhost:$((CORE_BASE + 202))"
ME_INGRESS="0=localhost:$((ME_BASE + 2)),1=localhost:$((ME_BASE + 102)),2=localhost:$((ME_BASE + 202))"
CORE_NODES="0=localhost:$(node_port $CORE_BASE 0),1=localhost:$(node_port $CORE_BASE 1),2=localhost:$(node_port $CORE_BASE 2)"
ME_NODES="0=localhost:$(node_port $ME_BASE 0),1=localhost:$(node_port $ME_BASE 1),2=localhost:$(node_port $ME_BASE 2)"
JAVA_OPTS=(--add-opens java.base/jdk.internal.misc=ALL-UNNAMED --add-opens java.base/java.nio=ALL-UNNAMED -Xms128m -Xmx384m -XX:+UseZGC)
NODE_ENV=(TRANSPORT_IDLE_MODE=backoff TRANSPORT_DRIVER_THREADING=shared TRANSPORT_TERM_LENGTH=4m
    TRANSPORT_LOG_TERM_LENGTH=16m TRANSPORT_SNAPSHOT_TERM_LENGTH=8m)

log() { echo "[$(date +%H:%M:%S)] $*"; }
FAILED=()
PASSED=()
result() { # name ok|fail detail
    if [ "$2" = ok ]; then PASSED+=("$1"); log "PASS $1: $3"; return; fi
    FAILED+=("$1"); log "FAIL $1: $3"
    local f
    for f in bridge forwarder; do [ -f "$D/$f.log" ] && tail -n 15 "$D/$f.log" | sed "s/^/    $f.log: /"; done
    return 0
}

metric() { curl -s --max-time 2 "$1" 2>/dev/null | awk -v n="$2" '$1 == n { print $2; exit }'; }
leader_of() { # ae|me
    local base=$CORE_BASE name=core_cluster_role
    [ "$1" = me ] && { base=$ME_BASE; name=match_cluster_role; }
    for i in 0 1 2; do
        [ "$(metric "http://127.0.0.1:$(node_port $base $i)/metrics" "$name")" = "2" ] && { echo "$i"; return 0; }
    done
    return 1
}
wait_leader() { for _ in $(seq 1 600); do leader_of "$1" > /dev/null && return 0; sleep 0.2; done; return 1; }

ENGINE_DRIVER=embedded
DEV_OVERLAY="$HERE/../../../deploy/media-driver/driver-dev.properties"
start_driver() { # dir [name]: with ENGINE_DRIVER=external every driver runs the console's launch (properties + dev overlay)
    local name=${2:-driver} props=()
    [ "$ENGINE_DRIVER" = external ] && props=("$IT_DRIVER_PROPERTIES" "$DEV_OVERLAY")
    env AERON_DIR="$1" AERON_DIR_DELETE_ON_START=1 AERON_DIR_DELETE_ON_SHUTDOWN=1 "$AERONMD" "${props[@]}" > "$D/aeronmd-$name.log" 2>&1 &
    PID[$name]=$!
    for _ in $(seq 1 100); do [ -f "$1/cnc.dat" ] && return 0; sleep 0.1; done
    echo "FATAL: media driver $name did not start: $(tail -2 "$D/aeronmd-$name.log")" >&2
    return 1
}
engine_driver_env() { # ae|me index -> the engine's driver keys (embedded: the ME's in-process driver is at -Daeron.dir)
    if [ "$ENGINE_DRIVER" = external ]; then echo "TRANSPORT_DRIVER_MODE=external AERON_DIR=$SHM/drv-$1$2";
    else echo "TRANSPORT_DRIVER_MODE=embedded AERON_DIR=$SHM/$1$2"; fi
}
engine_dir_opt() { [ "$ENGINE_DRIVER" = external ] || echo "-Daeron.dir=$SHM/$1$2"; }
# External engines: every node's driver serves it (its dir holds the node's publications and images) and no node
# made a driver dir of its own.
check_engine_drivers() {
    local bad=""
    for e in ae me; do for i in 0 1 2; do
        [ -e "$SHM/$e$i" ] && bad="$bad $e$i:own-driver-dir"
        [ -n "$(ls -A "$SHM/drv-$e$i/publications" 2>/dev/null)" ] || bad="$bad $e$i:no-publication-on-its-aeronmd"
    done; done
    [ -z "$bad" ] || { echo "$bad"; return 1; }
}
# order-path-restarts: a snapshot every 300 kB of log, and the core's members take theirs as shadows and copy each other's.
# The image buffer is direct memory, which JAVA_OPTS bounds at the heap's 384 MB: its default of 512 MB does not fit.
SNAPSHOT_STORY=0
snapshot_env() { # ae|me index
    [ "$SNAPSHOT_STORY" = 1 ] || return 0
    echo "SNAPSHOT_LOG_BYTES=300000"
    [ "$1" = ae ] || return 0
    local n peers=""
    for n in 0 1 2; do [ "$n" = "$2" ] || peers="$peers,localhost:$((CORE_BASE + KIT_PORT_STRIDE * n + 1))"; done
    echo "SNAPSHOT_MODE=shadow SHADOW_PULL_SOURCES=${peers#,} SHADOW_PULL_PERIOD_MS=1000 SHADOW_PRODUCER_BUFFER_MB=64"
}
CORE_READERS=() # order-path-money-database: the money projector's archive key is admitted by the members' archives
start_ae() {
    local i=$1
    mkdir -p "$D/ae$i"
    # shellcheck disable=SC2046 # the driver keys are words
    env "${CORE_MEMBER_ENV[@]}" "${NODE_ENV[@]}" $(engine_driver_env ae "$i") $(snapshot_env ae "$i") "${CORE_READERS[@]}" CLUSTER_NODE="$i" \
        CLUSTER_ADDRESSES=localhost,localhost,localhost CLUSTER_PORT_BASE=$CORE_BASE BASE_DIR="$D/ae$i" \
        CORE_AUTH_KEYS="$CORE_KEYS" CORE_NODE_PORT=$(node_port $CORE_BASE $i) \
        "${MEMBER_JAVA[@]}" "${JAVA_OPTS[@]}" $(engine_dir_opt ae "$i") -jar "$CORE_JAR" >> "$D/ae$i.log" 2>&1 &
    PID[ae$i]=$!
}
start_me() {
    local i=$1
    mkdir -p "$D/me$i"
    # shellcheck disable=SC2046
    env "${MATCH_MEMBER_ENV[@]}" "${NODE_ENV[@]}" $(engine_driver_env me "$i") $(snapshot_env me "$i") SETTLEMENT_JOURNAL_ENABLED=true \
        SETTLEMENT_JOURNAL_READER_KEY_IDS="$ME_JOURNAL_READER_KEY_ID" \
        SETTLEMENT_JOURNAL_BRIDGE_KEY_IDS="$ME_JOURNAL_READER_KEY_ID" SETTLEMENT_JOURNAL_DIR="$D/me-journal$i" \
        CLUSTER_NODE="$i" CLUSTER_ADDRESSES=localhost,localhost,localhost \
        CLUSTER_PORT_BASE=$ME_BASE \
        BASE_DIR="$D/me$i" ME_AUTH_KEYS="$ME_KEYS" METRICS_PORT=$(node_port $ME_BASE $i) \
        "${MEMBER_JAVA[@]}" "${JAVA_OPTS[@]}" -Xmx768m $(engine_dir_opt me "$i") -jar "$ME_JAR" >> "$D/me$i.log" 2>&1 &
    PID[me$i]=$!
}
start_bridge() {
    env -i PATH="$PATH" BRIDGE_ME_JOURNAL_ARCHIVES="localhost:$((ME_BASE + 10)),localhost:$((ME_BASE + 110)),localhost:$((ME_BASE + 210))" \
        BRIDGE_JOURNAL_CONTROL_STREAM=4010 BRIDGE_JOURNAL_STREAM=4001 BRIDGE_JOURNAL_CHANNEL=aeron:ipc BRIDGE_REPLAY_STREAM=9101 \
        BRIDGE_JOURNAL_MTU=1408 BRIDGE_LOCAL_HOST=localhost BRIDGE_DRIVER_MODE=external AERON_DIR="$DRIVER_DIR" \
        BRIDGE_DRIVER_TIMEOUT_MS=5000 BRIDGE_CORE_CLUSTER_ADDRESSES=localhost,localhost,localhost \
        BRIDGE_CORE_PORT_BASE=$CORE_BASE CLUSTER_PORT_STRIDE=$KIT_PORT_STRIDE BRIDGE_CORE_EGRESS_ENDPOINT=127.0.0.1:0 \
        CORE_AUTH_CREDENTIAL="3:BRIDGE:$(hex 33)" ME_JOURNAL_READER_CREDENTIAL="$ME_JOURNAL_READER" BRIDGE_INSTANCE_ID=1 \
        BRIDGE_HTTP_BIND="127.0.0.1:$BRIDGE_PORT" \
        "$BRIDGE" >> "$D/bridge.log" 2>&1 &
    PID[bridge]=$!
}
start_forwarder() {
    env -i PATH="$PATH" FWD_CORE_INGRESS="$CORE_INGRESS" FWD_CORE_RESPONSE_CHANNEL="aeron:udp?endpoint=127.0.0.1:0" \
        CORE_AUTH_CREDENTIAL="6:FORWARDER:$(hex 66)" FWD_ME_INGRESS="$ME_INGRESS" \
        FWD_ME_RESPONSE_CHANNEL="aeron:udp?endpoint=127.0.0.1:0" ME_AUTH_CREDENTIAL="6:FORWARDER:$(hex 6a)" \
        FWD_INGRESS_CHANNEL="aeron:udp?term-length=4m|mtu=8192" FWD_DRIVER_MODE=external AERON_DIR="$DRIVER_DIR" \
        FWD_DRIVER_TIMEOUT_MS=5000 FWD_INSTANCE_ID=101 FWD_HTTP_BIND="127.0.0.1:$FORWARDER_PORT" \
        "$FORWARDER" >> "$D/forwarder.log" 2>&1 &
    PID[forwarder]=$!
}
start_services() { start_bridge; start_forwarder; }

GENESIS_ID=0
PLAN=""
RECORD="$W/activation.json" # one path for every topology: a later topology meets the earlier record
topology_up() { # name [the plan's gate mode]
    teardown
    D="$W/$1"; mkdir -p "$D"
    SHM=$(mktemp -d /dev/shm/ct-genesis-it.XXXXXX)
    DRIVER_DIR="$SHM/client-driver"
    mkdir -p "$SHM/embedded"
    start_driver "$DRIVER_DIR" || return 1
    if [ "$ENGINE_DRIVER" = external ]; then
        for i in 0 1 2; do start_driver "$SHM/drv-ae$i" "drv-ae$i" || return 1; start_driver "$SHM/drv-me$i" "drv-me$i" || return 1; done
    fi
    for i in 0 1 2; do start_ae "$i"; start_me "$i"; done
    wait_leader ae || { log "no core leader"; return 1; }
    wait_leader me || { log "no ME leader"; return 1; }
    GENESIS_ID=$(python3 -I -c "import secrets; print(secrets.randbits(62) | 1)")
    PLAN="$D/genesis.json"
    python3 -I - "$EXAMPLE" "$PLAN" "$GENESIS_ID" "${2:-OPEN_AT_GENESIS}" <<'PY'
import json, sys
plan = json.load(open(sys.argv[1]))
plan['genesisId'] = int(sys.argv[3])
plan['gate'] = sys.argv[4]
open(sys.argv[2], 'w').write(json.dumps(plan, indent=2) + '\n')
PY
    local versions
    versions=$("$TOOL" validate "$PLAN" | sed -n 's/^versions: //p')
    python3 -I - "$PLAN" "$versions" <<'PY' || { log "validate named no versions for the plan"; return 1; }
import json, sys
plan = json.load(open(sys.argv[1]))
plan['versions'] = json.loads(sys.argv[2])
open(sys.argv[1], 'w').write(json.dumps(plan, indent=2) + '\n')
PY
    log "topology $1 up (engines $ENGINE_DRIVER driver): core leader $(leader_of ae), ME leader $(leader_of me), genesis $GENESIS_ID"
}

MODE=external
tool_env() { # the environment of one ct-genesis call
    local env=(PATH="$PATH" GENESIS_CORE_INGRESS="$CORE_INGRESS" GENESIS_ME_INGRESS="$ME_INGRESS"
        GENESIS_CORE_NODE_ENDPOINTS="$CORE_NODES" GENESIS_ME_NODE_ENDPOINTS="$ME_NODES"
        GENESIS_RESPONSE_CHANNEL="aeron:udp?endpoint=127.0.0.1:0" GENESIS_CORE_ADMIN_CREDENTIAL="1:ADMIN:$(hex 11)"
        GENESIS_CORE_TOOL_CREDENTIAL="2:TOOL:$(hex 22)" GENESIS_ME_ADMIN_CREDENTIAL="4:ADMIN:$(hex 44)"
        GENESIS_ACTIVATION_RECORD="$RECORD" GENESIS_DRIVER_TIMEOUT_MS=10000)
    if [ "$MODE" = external ]; then env+=(GENESIS_DRIVER_MODE=external AERON_DIR="$DRIVER_DIR");
    else env+=(GENESIS_DRIVER_MODE=embedded GENESIS_DRIVER_DIR="$SHM/embedded"); fi
    printf '%s\n' "${env[@]}"
}
OUT=""; RC=0
g() { # [VAR=value ...] binary verb [plan] -> RC, OUT (stdout + stderr), logged to $D/tool.log
    local extra=()
    while [[ "$1" == *=* ]]; do extra+=("$1"); shift; done
    local bin=$1 verb=$2 plan=${3:-$PLAN}
    mapfile -t envs < <(tool_env)
    OUT=$(env -i "${envs[@]}" "${extra[@]}" timeout 600 "$bin" "$verb" "$plan" 2>&1); RC=$?
    { echo "\$ ${extra[*]} $(basename "$bin") $verb (exit $RC)"; echo "$OUT"; } >> "$D/tool.log"
}
has() { grep -qF -- "$1" <<< "$OUT"; }

PHASES=(me_genesis arm_money_journal core_genesis configure_risk fund verify_funded activate)
LAST_STATE=(me_genesis arm_money_journal core_genesis configure_risk fund fund activate)

# One phase (the bridge and the forwarder started before core_genesis, as the cut's order does), then status names it as the last
# complete phase and the previous verb is refused. Called in this shell (it starts the bridge): the reason is in WHY.
WHY=""
phase_step() { # index binary
    local k=$1 bin=$2
    local verb=${PHASES[$k]}
    [ "$verb" = core_genesis ] && [ -z "${PID[bridge]:-}" ] && start_services
    g "$bin" "$verb"
    if [ $RC -ne 0 ]; then WHY="$verb exit $RC: $(tail -3 <<< "$OUT")"; return 1; fi
    g "$TOOL" status
    if [ $RC -ne 0 ] || ! has "last complete phase: ${LAST_STATE[$k]}"; then
        WHY="status after $verb does not name ${LAST_STATE[$k]}: $(grep -E 'last complete|state:' <<< "$OUT")"; return 1
    fi
    if [ "$k" -gt 0 ]; then
        g "$TOOL" "${PHASES[$((k - 1))]}"
        if [ $RC -ne 3 ]; then WHY="${PHASES[$((k - 1))]} after $verb: exit $RC, not refused"; return 1; fi
    fi
    return 0
}

LIMITS_LINE="$(cat "$HERE/../tests/fixtures/limits-status.txt")"

other_limits() { # verb: with another maxUsers in the input it is refused, naming both values
    python3 -I - "$PLAN" "$D/other.json" <<'PY'
import json, sys
plan = json.load(open(sys.argv[1])); plan['limits']['maxUsers'] = 30000
open(sys.argv[2], 'w').write(json.dumps(plan, indent=2) + '\n')
PY
    g "$TOOL" "$1" "$D/other.json"
    if [ $RC -ne 3 ] || ! has "the core's limits record is not the planned one: maxUsers 20000 (plan 30000)"; then
        WHY="$1 with another limits record: exit $RC: $(tail -3 <<< "$OUT")"; return 1
    fi
}

full_genesis() { # label -> result lines
    local label=$1 want_gate=${2:-OPEN}
    for k in 0 1 2 3 4 5 6; do
        phase_step "$k" "$TOOL" || { result "$label" fail "$WHY"; return 1; }
        if [ "$want_gate" != OPEN ] && { [ "$k" = 2 ] || [ "$k" = 4 ]; }; then
            other_limits "${PHASES[$((k + 1))]}" || { result "$label" fail "$WHY"; return 1; }
        fi
    done
    g "$TOOL" verify
    if [ $RC -ne 0 ] || ! has "verify: genesis $GENESIS_ID DONE"; then result "$label" fail "verify exit $RC: $(tail -2 <<< "$OUT")"; return 1; fi
    g "$TOOL" status
    if ! has "state: COMPLETE" || ! has "$LIMITS_LINE" || ! has "config: version 1 behaviour 5 genesisId $GENESIS_ID, gate $want_gate" ||
        ! has "activation record: present, genesis $GENESIS_ID"; then
        result "$label" fail "status after activate: $(grep -E 'state:|limits:|config:|activation' <<< "$OUT" | tr '\n' ';')"; return 1
    fi
    result "$label" ok "every phase in order, status after each, previous verbs refused; verify DONE; $(grep -E '^limits:' <<< "$OUT"); $(grep -E '^config:' <<< "$OUT")"
}

stop() { # process names: ended and waited for
    local name
    for name in "$@"; do
        [ -n "${PID[$name]:-}" ] || continue
        kill -9 "${PID[$name]}" 2>/dev/null; wait "${PID[$name]}" 2>/dev/null
        unset "PID[$name]"
    done
}

wipe_me() { # the ME starts again with empty disks; the core keeps what it has
    stop bridge forwarder me0 me1 me2
    local i
    for i in 0 1 2; do rm -rf "${D:?}/me$i" "${D:?}/me-journal$i" "${SHM:?}/me$i"; done
    sleep 12 # an external driver drops the publications of the ended members
    for i in 0 1 2; do start_me "$i"; done
    cluster_whole me 3
}

wait_gate() { # reasons in hex -> 0 once `status` shows them (up to 30 s)
    for _ in $(seq 1 60); do
        g "$TOOL" status
        grep -qE "^config: .* reasons $1\$" <<< "$OUT" && return 0
        sleep 0.5
    done
    return 1
}

held_genesis() { # label -> result lines
    local label=$1 k why
    for k in 0 1; do phase_step "$k" "$TOOL" || { result "$label" fail "$WHY"; return 1; }; done
    start_bridge
    g GENESIS_SERVICES_TIMEOUT_MS=15000 "$TOOL" core_genesis
    if [ $RC -ne 3 ] || ! has "core_genesis refused: no FORWARDER registered with the core within 15000 ms"; then
        result "$label" fail "core_genesis without a forwarder: exit $RC: $(tail -2 <<< "$OUT")"; return 1
    fi
    g CT_TEST_DISABLE_SERVICES_CHECK=1 "$TC" core_genesis
    [ $RC -eq 0 ] || { result "$label" fail "core_genesis without the look: exit $RC: $(tail -2 <<< "$OUT")"; return 1; }
    wait_gate 0x2020 || { result "$label" fail "no NO_MATCHING without a forwarder: $(grep '^config' <<< "$OUT")"; return 1; }
    for k in 3 4 5; do phase_step "$k" "$TOOL" || { result "$label" fail "$WHY"; return 1; }; done
    wait_gate 0x2020 || { result "$label" fail "the phases did not run under NO_MATCHING: $(grep '^config' <<< "$OUT")"; return 1; }
    g GENESIS_SERVICES_TIMEOUT_MS=3000 "$TOOL" activate
    if [ $RC -ne 3 ] || ! has "activate refused: no FORWARDER registered with the core within 3000 ms"; then
        result "$label" fail "activate without a forwarder: exit $RC: $(tail -2 <<< "$OUT")"; return 1
    fi
    start_forwarder
    phase_step 6 "$TOOL" || { result "$label" fail "$WHY"; return 1; }
    stop forwarder
    wait_gate 0x2020 || { result "$label" fail "no NO_MATCHING after the forwarder ended: $(grep '^config' <<< "$OUT")"; return 1; }
    g "$TOOL" verify
    why="verify: genesis $GENESIS_ID NOT DONE: no FORWARDER registered with the core"
    if [ $RC -ne 1 ] || ! has "$why"; then result "$label" fail "verify without a forwarder: exit $RC: $(tail -2 <<< "$OUT")"; return 1; fi
    g GENESIS_SERVICES_TIMEOUT_MS=3000 "$TOOL" open_gate
    if [ $RC -ne 3 ] || ! has "open_gate refused: no FORWARDER registered with the core within 3000 ms"; then
        result "$label" fail "open_gate without a forwarder: exit $RC: $(tail -2 <<< "$OUT")"; return 1
    fi
    start_forwarder
    wait_gate 0x20 || { result "$label" fail "NO_MATCHING did not end with a forwarder: $(grep '^config' <<< "$OUT")"; return 1; }
    g "$TOOL" verify
    if [ $RC -ne 0 ] || ! has "verify: genesis $GENESIS_ID DONE"; then result "$label" fail "verify exit $RC: $(tail -2 <<< "$OUT")"; return 1; fi
    g "$TOOL" open_gate
    if [ $RC -ne 0 ] || ! has "open_gate: global gate OPEN (ACCEPTED)"; then result "$label" fail "open_gate exit $RC: $(tail -2 <<< "$OUT")"; return 1; fi
    result "$label" ok "configure_risk, fund and verify_funded under NO_MATCHING; activate, verify and open_gate only with a forwarder; $(grep '^open_gate: before' <<< "$OUT")"
}

fwd() { metric "http://127.0.0.1:$FORWARDER_PORT/metrics" "$1"; }
fwd_ready() { echo "$(fwd forwarder_ready) $(fwd forwarder_ticks_ready)"; }
fwd_sum() { curl -s --max-time 2 "http://127.0.0.1:$FORWARDER_PORT/metrics" | awk -v f="$1" 'index($1, f "{") == 1 || $1 == f { s += $2 } END { print s + 0 }'; }
until_is() { # seconds expected command...
    local n=$(($1 * 5)) want=$2; shift 2
    for _ in $(seq 1 "$n"); do [ "$("$@")" = "$want" ] && return 0; sleep 0.2; done
    return 1
}
has_snapshot() { [ "$(fwd 'forwarder_book_snapshot_age_ms{market="6"}')" -ge 0 ] 2> /dev/null && echo yes; }
core_metric() { metric "http://127.0.0.1:$(node_port $CORE_BASE "$(leader_of ae)")/metrics" "$1"; }
it_core() {
    if [ ! -f "$W/it-classes/ItCoreDriver.class" ]; then
        javac -nowarn -proc:none -d "$W/it-classes" -cp "$CORE_JAR" "$HERE/../../forwarder/it/ItCoreDriver.java" || return 1
    fi
    T1_GATEWAY_KEY="5:GATEWAY:$(hex 55)" T1_ADMIN_KEY="1:ADMIN:$(hex 11)" \
        java "${JAVA_OPTS[@]}" -cp "$W/it-classes:$CORE_JAR" ItCoreDriver "$@"
}
build_of() { python3 -I -c 'import re,sys,zipfile; print(re.search(r"Build-Sha: (\S+)", zipfile.ZipFile(sys.argv[1]).read("META-INF/MANIFEST.MF").decode()).group(1))' "$1"; }

field() { sed -n "s/^$1 .*\b$2=\([^ ]*\).*/\1/p" "$3"; } # line word, field, file
hold_seal() {
    local k bad="" fwd bridge held
    MODE=external
    topology_up hold-seal || { result hold-seal fail "topology did not come up"; return; }
    for k in 0 1 2 3 4 5 6; do phase_step "$k" "$TOOL" || { result hold-seal fail "$WHY"; return; }; done
    until_is 60 "1 1" fwd_ready || { result hold-seal fail "the forwarder or its ticks are not ready: $(tail -5 "$D/forwarder.log")"; return; }
    it_core place "$DRIVER_DIR" "$CORE_INGRESS" 2 71 1 1000000000 SELL > "$D/ask.log" 2>&1 || { result hold-seal fail "the ask: $(tail -1 "$D/ask.log")"; return; }
    until_is 20 0 core_metric core_pending_commands || { result hold-seal fail "the ask has no answer"; return; }
    fwd=${PID[forwarder]}; bridge=${PID[bridge]}
    kill -STOP "$fwd"
    it_core place "$DRIVER_DIR" "$CORE_INGRESS" 1 72 1 1000000000 BUY nowait > "$D/bid.log" 2>&1 || bad="$bad the bid: $(tail -1 "$D/bid.log");"
    it_core hold "$DRIVER_DIR" "$CORE_INGRESS" it-hold-0001 > "$D/hold.log" 2>&1 || bad="$bad hold: $(tail -1 "$D/hold.log");"
    log "$(grep HOLD "$D/hold.log")"
    [ "$(field HOLD state "$D/hold.log")" = HELD ] && [ "$(field HOLD pendingCommands "$D/hold.log")" = 1 ] || bad="$bad not held with one command in flight;"
    it_core place "$DRIVER_DIR" "$CORE_INGRESS" 1 73 1 1000000000 BUY > "$D/late.log" 2>&1
    grep -q 'refused: reason 52' "$D/late.log" || bad="$bad an order in the pause: $(grep DRIVER "$D/late.log");"
    held=$(field HOLD moneySeq "$D/hold.log")
    kill -CONT "$fwd"
    it_core seal "$DRIVER_DIR" "$CORE_INGRESS" it-hold-0001 it-branch-0001 60 > "$D/seal.log" 2>&1 || bad="$bad seal: $(grep 'DRIVER' "$D/seal.log");"
    log "$(grep -E '^(DRAINED|SEAL)' "$D/seal.log" | tr '\n' ' ')"
    [ "$(field SEAL state "$D/seal.log")" = SEALED ] || bad="$bad not sealed;"
    [ "$(field DRAINED moneySeq "$D/seal.log")" -gt "${held:-0}" ] 2> /dev/null || bad="$bad no trade was booked in the pause;"
    sleep 20
    kill -0 "$fwd" 2> /dev/null || bad="$bad ct-forwarder ended: $(tail -2 "$D/forwarder.log");"
    kill -0 "$bridge" 2> /dev/null || bad="$bad ct-bridge ended: $(tail -2 "$D/bridge.log");"
    grep -hE 'EXCHANGE_|paused|closed for good' "$D/forwarder.log" "$D/bridge.log" | tail -6
    if [ -z "$bad" ]; then result hold-seal ok "one command in flight at the pause, its trade booked in it (money sequence $held -> $(field DRAINED moneySeq "$D/seal.log")), a new order refused EXCHANGE_HELD, sealed; bridge and forwarder go on"
    else result hold-seal fail "$bad"; fi
}

add_market() {
    local k row load v bad="" before after builds envs live0 l
    MODE=external
    topology_up add-market || { result add-market fail "topology did not come up"; return; }
    for k in 0 1 2 3 4 5 6; do phase_step "$k" "$TOOL" || { result add-market fail "$WHY"; return; }; done
    until_is 60 "1 1" fwd_ready || { result add-market fail "the forwarder or its ticks are not ready: $(tail -5 "$D/forwarder.log")"; return; }
    row="$D/add-market.json"
    python3 -I - "$HERE/../add-market.example.json" "$row" "$GENESIS_ID" <<'PY'
import json, sys
a = json.load(open(sys.argv[1]))
a['genesisId'] = int(sys.argv[3])
a['market'].update(marketId=6, baseAssetId=6, quoteAssetId=0)
a['newAssets'] = [{'assetId': 6, 'code': 'X2', 'scale': 8}]
open(sys.argv[2], 'w').write(json.dumps(a))
PY
    builds=(--core-build "$(build_of "$CORE_JAR")" --match-build "$(build_of "$ME_JAR")")
    before="$(fwd_sum forwarder_session_reconnect_total) $(fwd forwarder_market_data_renewals_total)"
    it_core load "$DRIVER_DIR" "$CORE_INGRESS" 40 100 4 1 > "$D/load.log" 2>&1 & load=$!; PID[load]=$load
    (while :; do echo "$(date +%s%3N) $(fwd forwarder_ticks_ready) $(fwd forwarder_ready)"; sleep 0.1; done) > "$D/fwd-ready.txt" & PID[watch]=$!
    sleep 5
    mapfile -t envs < <(tool_env)
    for v in prepare core match open; do
        case "$v" in prepare|core) k=("$row") ;; *) k=(--market-id 6) ;; esac
        OUT=$(env -i "${envs[@]}" timeout 120 "$TOOL" add-market "$v" "${k[@]}" "${builds[@]}" 2>&1); RC=$?
        { echo "\$ add-market $v (exit $RC)"; echo "$OUT"; } >> "$D/tool.log"
        log "add-market $v: exit $RC $(tail -1 <<< "$OUT")"
        [ $RC -eq 0 ] || { result add-market fail "$v exit $RC: $(tail -2 <<< "$OUT")"; return; }
    done
    # the ME sends the empty book of the new market too, at the latest after 10 s
    until_is 15 yes has_snapshot || bad="$bad no full book of market 6 (snapshot age $(fwd 'forwarder_book_snapshot_age_ms{market="6"}') ms);"
    it_core place "$DRIVER_DIR" "$CORE_INGRESS" 1 61 6 100000000 > "$D/place1.log" 2>&1 || bad="$bad order of market 6: $(tail -1 "$D/place1.log");"
    until_is 5 1 fwd 'forwarder_book_state{market="6"}' || bad="$bad the book of market 6 is not live after its first order;"
    until_is 10 100000000 core_metric 'core_market_best_bid{market="6"}' || bad="$bad best bid of market 6 is $(core_metric 'core_market_best_bid{market="6"}');"
    wait "$load"; log "$(grep LOAD "$D/load.log")"
    after="$(fwd_sum forwarder_session_reconnect_total) $(fwd forwarder_market_data_renewals_total)"
    [ "$before" = "$after" ] || bad="$bad reconnects and renewed subscriptions $before -> $after;"
    until_is 20 0 core_metric core_pending_commands || bad="$bad commands still pending $(core_metric core_pending_commands);"
    until_is 10 1 fwd forwarder_ticks_ready || bad="$bad ticks not ready;"
    kill "${PID[watch]}"; wait "${PID[watch]}" 2> /dev/null; unset "PID[watch]"
    live0=$(awk '$2 != 1 { t++ } $3 != 1 { r++ } END { printf "%d samples, ticks not ready in %d, forwarder not ready in %d", NR, t, r }' "$D/fwd-ready.txt")
    l=$(leader_of me); log "SIGKILL ME leader $l"; kill -9 "${PID[me$l]}"; wait "${PID[me$l]}" 2> /dev/null; unset "PID[me$l]"
    wait_leader me || bad="$bad no new ME leader;"
    until_is 40 1 fwd forwarder_ticks_ready || bad="$bad ticks not ready after the new ME leader;"
    it_core place "$DRIVER_DIR" "$CORE_INGRESS" 2 62 6 110000000 > "$D/place2.log" 2>&1 || bad="$bad second order of market 6: $(tail -1 "$D/place2.log");"
    until_is 10 110000000 core_metric 'core_market_best_bid{market="6"}' || bad="$bad best bid of market 6 after the new leader is $(core_metric 'core_market_best_bid{market="6"}');"
    until_is 20 0 core_metric core_pending_commands || bad="$bad commands pending after the new leader;"
    [ "$(metric "http://127.0.0.1:$BRIDGE_PORT/metrics" bridge_halted)" = 0 ] || bad="$bad the bridge is halted;"
    if [ -z "$bad" ]; then result add-market ok "market 6 listed under load; $live0; quotes of market 6 reach the core before and after a new ME leader"
    else result add-market fail "$bad $live0"; fi
}

pinned_properties() { # IT_DRIVER_PROPERTIES is the file dependencies.lock pins, else the reason in WHY
    local want have
    want=$(python3 -I -c 'import json,sys; print(json.load(open(sys.argv[1]))["driver_properties_sha256"])' "$HERE/../../../dependencies.lock")
    have=$(sha256sum "${IT_DRIVER_PROPERTIES:-/nonexistent}" 2>/dev/null | cut -c1-64)
    [ -n "$have" ] && [ "$have" = "$want" ] && return 0
    WHY="IT_DRIVER_PROPERTIES must be the pinned driver.properties (sha256 $want), got '${have:-no file}'"
    return 1
}

late_forwarder() { # label [the gate mode] -> result lines
    local label=$1 mode=${2:-HELD_FOR_GO_LIVE} k began waited funded
    for k in 0 1; do phase_step "$k" "$TOOL" || { result "$label" fail "$WHY"; return 1; }; done
    start_bridge
    began=$SECONDS
    g "$TOOL" core_genesis
    waited=$((SECONDS - began))
    if [ $RC -ne 3 ] || [ "$waited" -lt 60 ] || ! has "core_genesis refused: no FORWARDER registered with the core within 60000 ms"; then
        result "$label" fail "core_genesis without a forwarder: exit $RC after $waited s: $(tail -2 <<< "$OUT")"; return 1
    fi
    g "$TOOL" status
    if [ $RC -ne 0 ] || ! has "last complete phase: arm_money_journal" || ! grep -qE '^  core_genesis +NOT_STARTED' <<< "$OUT"; then
        result "$label" fail "status after the refusal: $(grep -E 'core_genesis|last complete|state:' <<< "$OUT" | tr '\n' ';')"; return 1
    fi
    start_forwarder
    for k in 2 3 4 5; do phase_step "$k" "$TOOL" || { result "$label" fail "after the forwarder started: $WHY"; return 1; }; done
    g "$TOOL" verify_funded
    funded=$(grep 'balance line(s) equal the funding table' <<< "$OUT")
    if [ $RC -ne 0 ] || [ -z "$funded" ]; then result "$label" fail "balances: exit $RC: $(tail -2 <<< "$OUT")"; return 1; fi
    phase_step 6 "$TOOL" || { result "$label" fail "after the forwarder started: $WHY"; return 1; }
    g "$TOOL" verify
    if [ $RC -ne 0 ] || ! has "verify: genesis $GENESIS_ID DONE"; then result "$label" fail "verify exit $RC: $(tail -2 <<< "$OUT")"; return 1; fi
    if [ "$mode" = OPEN_AT_GENESIS ]; then
        g "$TOOL" status
        if [ $RC -ne 0 ] || ! has "genesisId $GENESIS_ID, gate OPEN"; then result "$label" fail "the gate after the genesis: $(grep 'config:' <<< "$OUT")"; return 1; fi
        result "$label" ok "core_genesis refused after $waited s without a forwarder, nothing sent; the same genesis $GENESIS_ID went on to its end and opened the gate: ${funded#ct-genesis: }"
        return 0
    fi
    g "$TOOL" open_gate
    if [ $RC -ne 0 ] || ! has "open_gate: global gate OPEN (ACCEPTED)"; then result "$label" fail "open_gate exit $RC: $(tail -3 <<< "$OUT")"; return 1; fi
    result "$label" ok "core_genesis refused after $waited s without a forwarder, nothing sent; the same genesis $GENESIS_ID went on to its end: ${funded#ct-genesis: }; $(grep '^open_gate: before' <<< "$OUT")"
}

order_path() { # topology story
    local f name pids="" database=()
    for f in IT_GATEWAY_BIN IT_GATEWAY_TESTS IT_CORE_PROBE_JAR $([ "$2" != restarts ] || echo IT_CORE_BRIDGE_JAR) \
        $([ "$1" != order-path-money-database ] || echo IT_CORE_PROJECTOR_JAR IT_POSTGRES_BIN); do
        [ -e "${!f:-}" ] || { result "$1" fail "$f names nothing: ${!f:-unset}"; return; }
    done
    [ "$1" != order-path-money-database ] || database=(--projector-jar "$IT_CORE_PROJECTOR_JAR" --postgres-bin "$IT_POSTGRES_BIN")
    MODE=external
    topology_up "$1" || { result "$1" fail "topology did not come up"; return; }
    full_genesis "$1-genesis" || return
    until_is 60 "1 1" fwd_ready || { result "$1" fail "the forwarder or its ticks are not ready: $(tail -5 "$D/forwarder.log")"; return; }
    for name in "${!PID[@]}"; do pids="$pids$name=${PID[$name]},"; done
    if env "${KIT_PROCESS_ENV[@]}" python3 -I "$HERE/order_path.py" --story "$2" --gateway-tests "$IT_GATEWAY_TESTS" --gateway-bin "$IT_GATEWAY_BIN" \
        --core-jar "$CORE_JAR" \
        ${IT_CORE_BRIDGE_JAR:+--core-bridge-jar "$IT_CORE_BRIDGE_JAR"} "${database[@]}" --genesis-id "$GENESIS_ID" \
        --probe-jar "$IT_CORE_PROBE_JAR" --driver-dir "$DRIVER_DIR" --work "$D" --pids "$pids" \
        --journal-tail "$BUILD/app/journal-tail/ct-journal-tail" --core-base "$CORE_BASE" --me-base "$ME_BASE" --bridge-port "$BRIDGE_PORT"; then
        result "$1" ok "every order, trade, balance and stream event agrees with the journals"
    else result "$1" fail "see the FAIL lines above"; fi
}

run_topology() {
    case "$1" in
    full-external|full-external-engines)
        MODE=external
        local sfx=""
        if [ "$1" = full-external-engines ]; then
            sfx="-ext-engines"
            pinned_properties || { result "$1" fail "$WHY"; return; }
            ENGINE_DRIVER=external
        fi
        topology_up "$1" || { ENGINE_DRIVER=embedded; result "$1" fail "topology did not come up"; return; }
        ENGINE_DRIVER=embedded # the drivers are up; later topologies start embedded engines
        if [ -n "$sfx" ]; then
            local why; why=$(check_engine_drivers) || { result "$1" fail "the engines are not on their external drivers:$why"; return; }
            result engines-on-external-drivers ok "6 nodes, each with publications on its own aeronmd ($(ls -d "$SHM"/drv-* | xargs -n1 basename | tr '\n' ' ')), no in-process driver dir"
        fi
        g "$TOOL" status
        if [ $RC -eq 0 ] && has "state: EMPTY (next: me_genesis)"; then result "empty-status$sfx" ok "status on the new pair: EMPTY";
        else result "empty-status$sfx" fail "exit $RC: $(tail -3 <<< "$OUT")"; fi
        full_genesis "$1" || return
        g "$TOOL" me_genesis
        if [ $RC -eq 3 ] && has "cluster is not empty: genesis refused"; then result "second-genesis-refused$sfx" ok "exit 3: $(head -2 <<< "$OUT" | tail -1)";
        else result "second-genesis-refused$sfx" fail "exit $RC: $(tail -3 <<< "$OUT")"; fi
        wipe_me || { result "emptiness-red$sfx" fail "the wiped ME is not back: $MEMBER_BACK"; return; }
        g "$TOOL" me_genesis
        if [ $RC -eq 3 ] && has "cluster is not empty: genesis refused" && has "what is there: arm_money_journal is DONE: journalEnabled (before it, me_genesis is NOT_STARTED)"; then
            result "me-wiped-alone-refused$sfx" ok "exit 3: $(tail -1 <<< "$OUT")"
        else result "me-wiped-alone-refused$sfx" fail "exit $RC: $(tail -3 <<< "$OUT")"; return; fi
        # the RED on the same pair: every other check passes there, so only the emptiness check stood in the way
        g CT_TEST_DISABLE_EMPTINESS_CHECK=1 "$TC" me_genesis
        if [ $RC -eq 0 ] && has "EngineConfig FRESH offered" && has "me_genesis DONE"; then
            result "emptiness-red$sfx" ok "RED: genesis ran on a cluster with history (ct_genesis_tc EMPTINESS_CHECK off): $(grep 'EngineConfig FRESH offered' <<< "$OUT")"
        else result "emptiness-red$sfx" fail "EMPTINESS_CHECK off: exit $RC: $(tail -3 <<< "$OUT")"; fi ;;
    killed-fund)
        MODE=external
        topology_up killed-fund || { result killed-fund fail "topology did not come up"; return; }
        for k in 0 1 2 3; do
            phase_step "$k" "$TOOL" || { result killed-fund fail "$WHY"; return; }
        done
        # the admission reads are four queries; the seventh command is the third deposit
        g CT_GENESIS_TC_EXIT_AFTER_SENDS=7 "$TC" fund
        [ $RC -eq 137 ] || { result killed-fund fail "the killed fund exited $RC"; return; }
        g "$TOOL" status
        if ! has "state: NOT_A_PREFIX" || ! grep -qE '^  fund +PARTIAL +3 of ' <<< "$OUT"; then
            result killed-fund fail "status after the kill: $(grep -E 'fund|state:' <<< "$OUT" | tr '\n' ';')"; return
        fi
        local st; st=$(grep -E '^  fund|^state:|^last complete' <<< "$OUT" | tr '\n' ';')
        g "$TOOL" fund
        if [ $RC -eq 3 ] && has "genesis state is not a prefix of the plan: fund is PARTIAL" && has "wipe both clusters and redo"; then
            local no; no=$(grep -A1 'not a prefix of the plan' <<< "$OUT" | tr '\n' ';')
            g "$TOOL" status # the refusal sent nothing: the same three are there
            grep -qE '^  fund +PARTIAL +3 of ' <<< "$OUT" || { result killed-fund fail "after the refused fund: $(grep -E '^  fund' <<< "$OUT")"; return; }
            result killed-fund ok "status: $st fund refused, nothing sent: $no"
        else result killed-fund fail "fund after the kill: exit $RC: $(tail -3 <<< "$OUT")"; fi
        for v in verify_funded activate me_genesis; do
            g "$TOOL" "$v"; [ $RC -eq 3 ] || result "killed-fund-$v" fail "$v exit $RC, not refused"
        done
        g CT_TEST_DISABLE_PREFIX_CHECK=1 "$TC" fund
        if [ $RC -eq 3 ] || ! has "deposit(s) acknowledged"; then result prefix-red fail "PREFIX_CHECK off: exit $RC: $(tail -3 <<< "$OUT")";
        else result prefix-red ok "RED: genesis continued from an unknown state (ct_genesis_tc PREFIX_CHECK off: exit $RC, $(grep -E 'deposit' <<< "$OUT" | head -1))"; fi ;;
    killed-core)
        MODE=external
        topology_up killed-core || { result killed-core fail "topology did not come up"; return; }
        for k in 0 1; do
            phase_step "$k" "$TOOL" || { result killed-core fail "$WHY"; return; }
        done
        start_services
        g CT_GENESIS_TC_EXIT_AFTER_SENDS=6 "$TC" core_genesis
        [ $RC -eq 137 ] || { result killed-core fail "the killed core_genesis exited $RC"; return; }
        g "$TOOL" status
        if ! grep -qE '^  core_genesis +PARTIAL +CoreConfig 1 recorded, the global gate is SUSPENDED' <<< "$OUT" || ! has "state: NOT_A_PREFIX"; then
            result killed-core fail "status: $(grep -E 'core_genesis|state:' <<< "$OUT" | tr '\n' ';')"; return
        fi
        local refused=0
        for v in core_genesis configure_risk fund verify_funded activate; do g "$TOOL" "$v"; [ $RC -eq 3 ] && refused=$((refused + 1)); done
        [ $refused -eq 5 ] && result killed-core ok "core_genesis PARTIAL (CoreConfig 1 at behaviour 5, the gate SUSPENDED), NOT_A_PREFIX, 5 of 5 later verbs refused" \
            || result killed-core fail "$refused of 5 verbs refused" ;;
    held-limits)
        MODE=external
        topology_up held-limits HELD_FOR_GO_LIVE || { result held-limits fail "topology did not come up"; return; }
        full_genesis held-limits "SUSPENDED reasons 0x20" || return
        g "$TOOL" open_gate
        if [ $RC -eq 0 ] && has "open_gate: global gate OPEN (ACCEPTED)"; then
            result held-open-gate ok "$(grep -E 'the bridge has bound|^open_gate: before' <<< "$OUT" | tr '\n' ';')"
        else result held-open-gate fail "exit $RC: $(tail -3 <<< "$OUT")"; fi ;;
    limits-red)
        MODE=external
        topology_up limits-red HELD_FOR_GO_LIVE || { result limits-red fail "topology did not come up"; return; }
        for k in 0 1 2 3; do
            [ "${PHASES[$k]}" = core_genesis ] && start_services
            g CT_TEST_DISABLE_LIMITS_STEP=1 "$TC" "${PHASES[$k]}"
            [ $RC -eq 0 ] || { result limits-red fail "${PHASES[$k]} with LIMITS_STEP off: exit $RC: $(tail -2 <<< "$OUT")"; return; }
        done
        g CT_TEST_DISABLE_LIMITS_STEP=1 "$TC" fund
        if [ $RC -ne 1 ] || ! has "deposit 1 (user " || ! has " LIMITS_MISSING" || has acknowledged; then
            result limits-red fail "fund without a limits record: exit $RC: $(tail -3 <<< "$OUT")"; return
        fi
        local why; why=$(grep -m1 'fund FAILED' <<< "$OUT")
        g "$TOOL" status
        if grep -qE '^  fund +NOT_STARTED' <<< "$OUT" && has "no limits record"; then
            result limits-red ok "RED: genesis left the limits unset, and nothing was booked: $why"
        else result limits-red fail "status: $(grep -E 'fund|core_genesis|limits:' <<< "$OUT" | tr '\n' ';')"; fi ;;
    full-held)
        MODE=external
        topology_up full-held HELD_FOR_GO_LIVE || { result full-held fail "topology did not come up"; return; }
        held_genesis full-held ;;
    full-embedded)
        MODE=embedded
        topology_up full-embedded || { result full-embedded fail "topology did not come up"; return; }
        if [ -f "$RECORD" ]; then log "an activation record of an earlier genesis is present: $(grep -m1 genesisId "$RECORD")"; fi
        g "$TOOL" status
        if [ $RC -eq 0 ] && has "state: EMPTY (next: me_genesis)"; then result empty-status-embedded ok "EMPTY over an old record";
        else result empty-status-embedded fail "exit $RC: $(tail -3 <<< "$OUT")"; fi
        full_genesis full-embedded ;;
    add-market) add_market ;;
    hold-seal) hold_seal ;;
    order-path) order_path "$1" elections ;;
    order-path-restarts) SNAPSHOT_STORY=1; order_path "$1" restarts; SNAPSHOT_STORY=0 ;;
    order-path-money-database)
        IT_POSTGRES_BIN=${IT_POSTGRES_BIN:-$(dirname "$(ls /usr/lib/postgresql/*/bin/initdb 2>/dev/null | sort -V | tail -1)")}
        # the two keys the projector is given: one opens its session, the other reads the archives and no session
        CORE_READERS=(CORE_ARCHIVE_READER_KEY_IDS=2147483647)
        local core_keys=$CORE_KEYS
        CORE_KEYS="13:PROJECTOR:$(hex d3)::users=*;2147483647:GATEWAY:$(hex 7f)::users=*;$CORE_KEYS"
        SNAPSHOT_STORY=1; order_path "$1" restarts; SNAPSHOT_STORY=0
        CORE_KEYS=$core_keys; CORE_READERS=() ;;
    late-forwarder|late-forwarder-ext-engines)
        MODE=external
        if [ "$1" = late-forwarder-ext-engines ]; then
            pinned_properties || { result "$1" fail "$WHY"; return; }
            ENGINE_DRIVER=external
        fi
        topology_up "$1" HELD_FOR_GO_LIVE || { ENGINE_DRIVER=embedded; result "$1" fail "topology did not come up"; return; }
        if [ "$ENGINE_DRIVER" = external ]; then
            ENGINE_DRIVER=embedded
            local late; late=$(check_engine_drivers) || { result "$1" fail "the engines are not on their external drivers:$late"; return; }
        fi
        late_forwarder "$1" ;;
    late-forwarder-open)
        MODE=external
        topology_up "$1" OPEN_AT_GENESIS || { result "$1" fail "topology did not come up"; return; }
        late_forwarder "$1" OPEN_AT_GENESIS ;;
    *) result "$1" fail "unknown topology" ;;
    esac
}

for t in "${TOPOLOGIES[@]}"; do run_topology "$t"; done
teardown
echo
echo "PASSED (${#PASSED[@]}): ${PASSED[*]}"
echo "FAILED (${#FAILED[@]}): ${FAILED[*]}"
[ ${#FAILED[@]} -eq 0 ]
