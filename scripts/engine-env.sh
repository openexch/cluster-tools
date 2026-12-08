# shellcheck shell=bash
# The settings every launcher in this repo passes to a core or match process that the process has no default for: an
# unset one refuses the start (exit 78). This file is their one copy in this repo.
#
# Source it, then pass the array of the process kind to env, before the launcher's own keys (a later key wins):
#   KIT_PROCESS_ENV    every process (cluster-kit EngineLifecycle.install): a replica, a projector, a tool
#   KIT_MEMBER_ENV     every member (cluster-kit EngineLifecycle.installMember and JournalRetention.Settings.fromEnv)
#   CORE_MEMBER_ENV    a core member: KIT_MEMBER_ENV, the core's journals (money, order), its role and driver mode
#   MATCH_MEMBER_ENV   a match member: KIT_MEMBER_ENV and the settlement journal
# The launcher still sets what is its own per process: CLUSTER_NODE, CLUSTER_ADDRESSES, CLUSTER_PORT_BASE and an
# absolute BASE_DIR, and TRANSPORT_DRIVER_MODE=external (after the array) where it runs the engine on an aeronmd.
#
# The kit values are cluster-kit's deploy values (its README, "Configuration pointers").
# KIT_PORT_STRIDE: every integration run here puts all members of a cluster on one host, so the stride is 100.
#
# Not set yet: JOURNAL_RETENTION_REQUIRED_READERS_<JOURNAL>. Its value with no required reader is `none`, and the kit
# the engines run today reads `none` as the name of a reader. It is added here (`none` for each journal) together with
# the engines' move to the kit that requires it.

KIT_PORT_STRIDE=100

KIT_PROCESS_ENV=(
    ENGINE_SHUTDOWN_TIMEOUT_MS=4000
    ENGINE_FATAL_EXIT_GRACE_MS=5000
    TRANSPORT_EXTERNAL_DRIVER_TIMEOUT_MS=30000
)

KIT_MEMBER_ENV=(
    "${KIT_PROCESS_ENV[@]}"
    CLUSTER_PORT_STRIDE=$KIT_PORT_STRIDE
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
    CORE_ROLE=member
    TRANSPORT_DRIVER_MODE=embedded
)

MATCH_MEMBER_ENV=(
    "${KIT_MEMBER_ENV[@]}"
    JOURNAL_RETENTION_SETTLEMENT=off
)
