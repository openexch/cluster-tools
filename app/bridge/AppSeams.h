#ifndef CLUSTER_TOOLS_APP_BRIDGE_APP_SEAMS_H
#define CLUSTER_TOOLS_APP_BRIDGE_APP_SEAMS_H

// Negative-control seams of ct-bridge's app layer (the light method; the same mechanism as the
// domain seams and the forwarder seams). Each rule a test pins can be switched off in a TEST build only,
// so the suite proves that the test fails for the stated reason when the rule is gone. The seam exists only when the
// translation unit is compiled with CT_TEST_SEAMS (ct_bridge_pure_seamed and the app test / nc / tc targets); in the
// production ct-bridge disabled() is a constexpr false and the branch is removed. In a seamed build a rule is off
// when CT_TEST_DISABLE_<RULE>=1 (read once per rule) or when forceDisable() named it. REGISTRATION_GATE_OFF carries
// the domain rule's name on purpose: one variable switches the gate off in both layers.

namespace cluster_tools { namespace app { namespace bridge { namespace app_seams {

enum class Rule : unsigned
{
    // 12.1 config, render, ack map
    CONFIG_DEFAULTS,            // a default fills BRIDGE_CORE_PORT_BASE
    CONFIG_HALT_ON_GAP_IGNORED, // BRIDGE_HALT_ON_GAP is not looked at
    CONFIG_CLASS_CHECK_OFF,     // a non-BRIDGE credential passes
    CONFIG_DRIVER_MODE_DEFAULT, // a missing BRIDGE_DRIVER_MODE becomes embedded
    CONFIG_PORT_FORMULA,        // the ingress port formula without the client-facing offset (+2)
    CONFIG_MTU_DEFAULT,         // the ingress channel without mtu=8192 (the 2026-09-02 B shape)
    CONFIG_RETIRED_NAMES_IGNORED, // a retired name (AE_AUTH_CREDENTIAL, BRIDGE_AE_*) is not looked at
    HEALTH_HALTED_FROM_STATE,   // /health halted from the state (DOWN with a kept halt reads false)
    // 12.2 the agent
    REGISTRATION_GATE_OFF,      // onSessionUp at CONNECTED, before the registration ack
    FENCE_WAITS_REPORT_OFF,     // a NewLeaderEvent re-ups the session (onSessionUp) instead of fencing
    FENCE_DEFERRED,             // the NewLeader fence is applied after poll() returned (a flag)
    UP_FLAG_NEVER_RESET,        // upReportedFor is never reset (a re-registration in the same term is not re-upped)
    C4_RESTORES_PREVIOUS,       // C4 -> CONNECTED restores C3 without the new term's ack
    TERM_FILTER_OFF,            // rule S off: frames of another term reach the domain
    UNREGISTERED_IGNORED,       // OrderReject UNREGISTERED_SESSION is only counted
    CLOSED_CORE_IS_A_BUG,       // the FeedHalt refusal of a closed core goes to the domain, which ends 70 (restarted)
    EXIT_CODES_ALL_70,          // every stop is 70 (the earlier reading)
    MALFORMED_IS_CONFIG_ERROR,  // a malformed 17 / 110 / 114 stops the process 78
    RECONNECT_WITHOUT_SESSION_DOWN, // a session loss reconnects without onSessionDown
    MAX_POSITION_IS_RETRY,      // MAX_POSITION_EXCEEDED maps to RETRY
    LATENCY_RECORDS_GARBAGE,    // a future / negative trade timestamp is recorded
    READY_IGNORES_REPORT_AGE,   // /ready has no report-age bit
    READY_COUNTS_FORWARDS_ONLY, // backlog progress = forwards only (a skip walk reads not ready)
    READY_IGNORES_SYNC_CURSOR,  // A confirm fence's sync cursor move is not progress (a lane-ahead lane 503)
    TAP_SWALLOWS,               // the observer tap counts a fault but does not forward it
    RESEND_NEW_CORRELATION,     // the app re-registers (new correlation id) when an ack is late
    DUPLICATE_IDENTITY_EXITS,   // A REJECTED DUPLICATE_IDENTITY exits 78 at once (no bounded retry)
    DUPLICATE_BUDGET_CONNECTED_ONLY, // RED shape: a session the core closes with its refusal adds next to nothing
    DUPLICATE_RETRY_GROWS,      // RED shape: the wait between two retries doubles up to 4 s
    ALL_SLOTS_FULL_SILENT,      // RED shape: nobody says that every member refuses
    REFUSED_REPLAY_EACH_LOGGED, // RED shape: every refused replay is logged
    DUPLICATE_BUDGET_WALL_CLOCK, // The 44 budget counts wall time (also disconnected), no new-session retry
    INFERRED_READS_LAST_ACK,    // The refusal kind is read from the cumulative acksRejected > 0
    DUP_EPISODE_NEVER_RESET,    // A registration does not end the DUPLICATE_IDENTITY episode
    // main
    WATCHDOG_OFF,               // the duty watchdog never fires
    CONDUCTOR_WATCH_OFF,        // the client-conductor heartbeat check never fires
    EMBEDDED_DIR_PER_PID,       // the embedded driver dir is per pid (a stale sibling is left behind)
    EMBEDDED_INSTANCE_LOCK,     // no instance lock: two same-id embedded starts both reclaim the dir
    CONDUCTOR_REVALIDATE_OFF,   // the heartbeat record is not re-validated: a reclaimed, re-used slot reads healthy
    STOP_DETACH_WHEN_LATE,      // a late stop still runs stopReplay: a blocked call + stopReplay pass the 7 s join bound
    STORAGE_STARVED_EXIT_OFF,   // Storage starvation never ends the process (alive and not ready forever)
    // test builds (never a test RED): ct_bridge_negctl
    NEGCTL_DROP_RECORDS_2_3,    // record templates 2 and 3 are dropped before the domain (the A02-T2 control)
    NEGCTL_DROP_RECORD_3,       // (ct_bridge_nc_legacy): the outcome (template 3) loses its command id, seq kept
    COUNT
};

const char *ruleName(Rule rule) noexcept;

#ifdef CT_TEST_SEAMS
bool disabled(Rule rule) noexcept;
// Test builds only: switch rules off by name (comma-separated); names the app layer does not know are ignored and
// reported through `unknown` (the domain's forceDisable takes the rest).
bool forceDisable(const char *commaSeparatedNames, bool allowUnknown = false) noexcept;
void resetForTest() noexcept;
#else
constexpr bool disabled(Rule) noexcept
{
    return false;
}
#endif

}}}}

#endif
