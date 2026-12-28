# shellcheck shell=bash
# The settings every launcher in this repo passes to a core or match process that the process has no default for: an
# unset one refuses the start (exit 78). This file is their one copy in this repo.
#
# Source it, then pass the array of the process kind to env, before the launcher's own keys (a later key wins):
#   KIT_PROCESS_ENV    every process (cluster-kit EngineLifecycle.install): a replica, a projector, a tool
#   KIT_MEMBER_ENV     every member (cluster-kit EngineLifecycle.installMember and JournalRetention.Settings.fromEnv)
#   CORE_MEMBER_ENV    a core member: KIT_MEMBER_ENV, the core's journals (money, order), its role and driver mode
#   MATCH_MEMBER_ENV   a match member: KIT_MEMBER_ENV and the settlement journal
# and start a member with "${MEMBER_JAVA[@]}" in place of java. The key table of a member's cluster must hold
# MEMBER_KEY_ENTRY, the key of the credential the arrays carry.
# The launcher still sets what is its own per process: CLUSTER_NODE, CLUSTER_ADDRESSES, CLUSTER_PORT_BASE, an absolute
# BASE_DIR, a core member's AERON_DIR (required in both driver modes), and TRANSPORT_DRIVER_MODE=external (after the array) where it runs the engine on an aeronmd.
#
# The kit values are cluster-kit's deploy values (its README, "Configuration pointers").
# KIT_PORT_STRIDE: every integration run here puts all members of a cluster on one host, so the stride is 100.
#
# A member serves /health, /ready and /metrics only from a CPU whose physical core the engine does not run on: the first
# CPU this shell may use is the endpoint's, the others that are not its hyperthread siblings are the engines'.

KIT_PORT_STRIDE=100

expand_cpus() { local r; for r in ${1//,/ }; do seq "${r%-*}" "${r#*-}"; done | sort; }
ALLOWED_CPUS=$(awk '/^Cpus_allowed_list:/ {print $2}' /proc/self/status)
HTTP_CPU=${ALLOWED_CPUS%%[,-]*}
ENGINE_CPUS=$(comm -23 <(expand_cpus "$ALLOWED_CPUS") \
    <(expand_cpus "$(cat "/sys/devices/system/cpu/cpu$HTTP_CPU/topology/thread_siblings_list")") | paste -sd,)
[ -n "$ENGINE_CPUS" ] || { echo "FATAL: at least two physical CPU cores are required" >&2; exit 1; }

# java with what every engine process needs: its CPUs, and the JDK packages Aeron and the archive's record checksum use
# shellcheck disable=SC2034 # used by the scripts that source this file
MEMBER_JAVA=(taskset -c "$ENGINE_CPUS" java --add-opens java.base/jdk.internal.misc=ALL-UNNAMED
    --add-opens java.base/java.nio=ALL-UNNAMED --add-opens java.base/sun.nio.ch=ALL-UNNAMED
    --add-opens java.base/java.util.zip=ALL-UNNAMED)

# The key a member presents to its peers' archives (class REPLICA)
MEMBER_CREDENTIAL="77:REPLICA:$(printf 'd7%.0s' {1..32})"
# shellcheck disable=SC2034
MEMBER_KEY_ENTRY="$MEMBER_CREDENTIAL::users=*"

KIT_PROCESS_ENV=(
    ENGINE_SHUTDOWN_TIMEOUT_MS=4000
    ENGINE_FATAL_EXIT_GRACE_MS=5000
    TRANSPORT_EXTERNAL_DRIVER_TIMEOUT_MS=30000
)

KIT_MEMBER_ENV=(
    "${KIT_PROCESS_ENV[@]}"
    CLUSTER_PORT_STRIDE=$KIT_PORT_STRIDE
    CLUSTER_TIME_UNIT=us
    NODE_HTTP_CPU_SET="$HTTP_CPU"
    ARCHIVE_FILE_SYNC_LEVEL=0
    ARCHIVE_HOST_RESTART_VERIFY=recent
    ARCHIVE_HOST_RESTART_MIN_SEGMENTS=2
    ARCHIVE_EVIDENCE_MAX_BYTES=268435456
    ENGINE_QUORUM_WAIT_MS=120000
    ENGINE_REJOIN_WAIT_MS=60000
    ENGINE_REJOIN_PEER_WINDOW_MS=10000
    ENGINE_LEADER_ELECT_WAIT_MS=300000
    ENGINE_REJOIN_PROBE_TERM_LENGTH=65536
    ENGINE_REJOIN_PROBE_STREAM_ID=4306
    ENGINE_CATCHUP_REFUSALS=3
    ENGINE_CATCHUP_REFUSAL_WAIT_MS=30000
    RETENTION_FLOOR=apply
    RETENTION_MEMBER_WAIT_MS=1800000
    RETENTION_MEMBER_WAIT_BYTES=2147483648
    RETENTION_PROBE_TIMEOUT_MS=5000
    RETENTION_RECHECK_MAX_MS=60000
    RETENTION_OFFBOX=off
    RETENTION_OFFBOX_ALARM_BYTES=2147483648
    RETENTION_OFFBOX_STALE_MS=3600000
    JOURNAL_RETENTION_POLL_MS=60000
    JOURNAL_RETENTION_PASS_TIMEOUT_MS=10000
    JOURNAL_RETENTION_ALARM_BYTES=2147483648
    JOURNAL_RETENTION_STALE_MS=3600000
)

CORE_MEMBER_ENV=(
    "${KIT_MEMBER_ENV[@]}"
    JOURNAL_RETENTION_MONEY=off
    JOURNAL_RETENTION_ORDER=off
    JOURNAL_RETENTION_REQUIRED_READERS_MONEY=money-projector
    JOURNAL_RETENTION_REQUIRED_READERS_ORDER=oe-projector
    TRANSPORT_DRIVER_CLIENT_LIVENESS_MS=5000
    TRANSPORT_DRIVER_PUBLICATION_UNBLOCK_MS=10000
    CORE_AUTH_CREDENTIAL="$MEMBER_CREDENTIAL"
    CORE_ROLE=member
    CORE_MAX_CLIENT_SESSIONS=100
    TRANSPORT_DRIVER_MODE=embedded
)

MATCH_MEMBER_ENV=(
    "${KIT_MEMBER_ENV[@]}"
    JOURNAL_RETENTION_SETTLEMENT=off
    JOURNAL_RETENTION_REQUIRED_READERS_SETTLEMENT=ct-bridge
    ME_AUTH_CREDENTIAL="$MEMBER_CREDENTIAL"
    MATCH_MAX_CLIENT_SESSIONS=100
)
