#ifndef CLUSTER_TOOLS_DOMAIN_BRIDGE_TEST_SEAMS_H
#define CLUSTER_TOOLS_DOMAIN_BRIDGE_TEST_SEAMS_H

// Negative-control seams of the bridge domain and of its codec (the light method; the same
// mechanism as archive seams and forwarder seams). Each rule a test pins can be switched off in a
// TEST build only, so the suite proves that the test fails for the stated reason when the rule is gone. The seam
// exists only when the translation unit is compiled with CT_TEST_SEAMS (ct_bridge_domain_seamed,
// ct_bridge_codec_seamed); in every production target disabled() is a constexpr false and the branch is removed.
// In a seamed build a rule is off when the environment variable CT_TEST_DISABLE_<RULE> is 1 (read once per rule)
// or when forceDisable() named it.

namespace cluster_tools { namespace domain { namespace bridge { namespace test_seams {

enum class Rule : unsigned
{
    // 7.3 per-frame table and 7.2 reports (13.1, 13.4)
    FORWARD_GREATER,        // RED shape: seq > last forwards (a hole is forwarded)
    TERMINAL_INCLUSIVE,     // RED shape: the Java inclusive terminal boundary (a 63 at seq == last is offered)
    SKIP_OFF,               // seq <= last is offered again
    EPOCH_CHECK_OFF,        // row 1 off: a foreign epoch is forwarded / skipped
    EPOCH_DIRECT_HALT,      // RED shape (pre): the first foreign record halts EPOCH_MISMATCH at once
    ADOPT_OFF,              // an unbound sync never adopts the epoch of its seq 1
    HEAD_RULE_OFF,          // row 3 off: a non-config seq 1 is offered
    REPORT_VALIDATION_OFF,  // 7.2 validity off
    LOSS_RULE_OFF,          // 7.2 rule 1 off
    LAST_FOLLOWS_REPORT,    // RED shape: a report with C' > last moves last (a violation)
    // 6.1 staging (13.2)
    STAGE_TRUNCATES,        // RED shape: the staged copy loses its last byte
    FLUSH_BEFORE_NON_TRADE_OFF,
    CAP_OFF,                // the 64 cap is not flushed
    IDLE_FLUSH_OFF,         // an empty poll does not flush
    PRE_SWITCH_FLUSH_OFF,   // a source command is released while trades are staged
    BP_DROPS,               // RED shape: back-pressure drops (a staged batch, or the single record advances)
    TICK_FLUSHES_ALWAYS,    // RED shape (pre): tick flushes a healthy partial batch
    // 6.2 ring and key table (13.3)
    RING_PROOF_TRADES_ONLY,
    RING_PROOF_CURRENT_SOURCE,
    RING_UNBOUNDED,
    RING_KEEP_TAIL,
    KEYTABLE_UNBOUNDED,
    KEYTABLE_CLEAR_WITH_STAGING,
    RING_FULL_AT_ZERO,      // RED shape (pre): full means 0 free slots
    // Failover (13.5, 13.6)
    ROTATION_OFF,           // RED shape: halt on the first verdict
    GAP_SEEN_MAX,           // RED shape: GAP seen = the max over the holed sources
    HOLE_VERIFY_OFF,        // a memo-read hole is believed (a false GAP)
    REFUSAL_IGNORED,        // RED shape: a refused frame is skipped like Java T5
    Q2_GAP,                 // RED shape: a mixed rotation halts GAP
    S6_OFF,                 // a second memo-free SEQ_REGRESSION is not BAD (loops)
    UNREACHABLE_AS_HOLE,    // RED shape: an unreachable source counts as holed
    STRIKES_OFF,            // transient strikes never make a source unreachable
    EPOCH_REACHABLE_ONLY,   // RED shape (pre): EPOCH_MISMATCH when every REACHABLE source is foreign
    HALT_CONFIRM_OFF,       // RED shape (pre): no confirming report before a halt
    MALFORMED_AS_UNREACHABLE, // RED shape (pre)
    MEMO_FAULT_STRIKES,     // RED shape (pre): POSITION_REJECTED / RESUME_BELT count as strikes
    ROTATE_PAST_CURSOR,     // RED shape (pre): rotate although a report shows C' > last
    BEHIND_OFF,             // no BEHIND verdict (the 08-12 zombie)
    BEHIND_RESCAN_OFF,      // RED shape: an all-behind park is re-derived every dwell
    GRACE_OFF,              // RED shape: a hole with a lagging source halts at once
    BEHIND_PARK_FIRST_CONFIGURED, // RED shape (pre)
    DWELL_FROM_ATTACH,      // RED shape (pre): the dwell starts at the attach (a stale backlog counts)
    SCOUT_OFF,              // no second reader: a lagging source is never noticed
    SCOUT_UNUSABLE_FOR_GOOD, // RED shape: a source found unusable at e is not looked at again while the feed stands still
    SILENCE_IS_PROOF,       // RED shape: a quiet source is BEHIND, the bridge leaves it for the next one
    SCOUT_GRACE_OFF,        // RED shape: the scout takes over at once, the followed source gets no time
    SCOUT_ANY_EPOCH,        // RED shape: a record of another epoch is taken as the missing one
    SCOUT_ADOPT_BLIND,      // RED shape: the old source is released although the record was not forwarded
    SCOUT_CLOSES_AT_ONCE,   // RED shape: the scout is closed as soon as the followed source delivers
    SCOUT_NEVER_HURRIES,    // RED shape: a core cursor past ours does not shorten the visits
    SCOUT_VERDICT_OFF,      // RED shape: a hole the scout sees is no verdict: the bridge waits silently
    SCOUT_LOOKS_AGAIN_AT_ONCE, // RED shape: an unusable source is opened again at every new record
    SCOUT_DURING_A_SWITCH,  // RED shape: a scout opens on the source a switch is on its way to
    STRAY_ATTACH_FOLLOWED,  // RED shape: the late attach of a closed scout is taken for the followed source
    SCOUT_VERDICT_HALTS,    // RED shape: the scout's verdicts alone decide a halt
    // Halt machine (13.7)
    HALT_FIELDS_ZERO,       // RED shape: GAP with seen == expected
    HALT_FLUSH_OFF,         // RED shape: the FeedHalt is offered before the pre-halt staging
    HALT_RESEND_OFF,        // the FeedHalt is never re-offered
    REJECT_EXIT_AT_ONCE,    // RED shape (pre): fatal before the fallback FeedHalt is acked
    GAP_AUTO_RESUME_OFF,
    SCHEMA_PARK_FOREVER,
    HALTED_IGNORES_REPORT_RULES, // RED shape (pre)
    RESUME_RULE_OFF,        // RED shape (pre): a halted bridge streams after a reconnect
    // 9.6 storm guard (13.8)
    STORM_GUARD_OFF,
    UNBOUND_COUNTS_AS_STORM, // RED shape (BLOCKER-1)
    // Fences (13.9)
    FENCE_OFF,              // offers continue after NEW_LEADER
    FENCE_PER_REJECT,       // RED shape (pre): one fence (and query) per SettleRejected
    HALT_KEEP_ALWAYS,       // RED shape: a fence keeps the halt even when C' < e - 1
    REGISTRATION_GATE_OFF,  // a sync starts without the new term's registration
    // the 2026-10-31 review fixes
    CONFIRM_REQUERY,        // RED shape: every decision re-queries and the source keeps reading
    STORM_TRIED_AT_SWITCH,  // RED shape: a source is "tried" when switched to; no CORE_REFUSED retry
    STORM_TARGETS_CURRENT,  // RED shape: the storm rotation may target the current source
    STALE_PREFIX_FOREIGN,   // RED shape: a foreign frame before any own-epoch frame is FOREIGN
    REFUSAL_VERIFY_OFF,     // a refusal on a memo read is believed at once (a false SOURCE_SCHEMA)
    // 4.1 rule 8 and 3.3
    SCHEMA_RESCAN_OFF, // R0 off: HALTED(SOURCE_SCHEMA) never re-scans
    RELIST_ON_EPOCH_HALT, // RED shape: HALTED(EPOCH_MISMATCH) re-scans and re-lists
    RELIST_EVERY_TICK, // RED shape: a halted bridge re-lists its source on every tick
    GENESIS_EXIT_UNCOUNTED, // Off: the genesis exit of EPOCH_MISMATCH is not counted
    FEEDHALT_PROMPT, // a timing seam, not a rule (tc_slowhalt): off = the FeedHalt is offered 5 s after HALTING
    RESCAN_EXIT_A_OFF, // RED shape: a re-scan's reports never take exit (a) at a quiet head
    MIRROR_FIRST_HALT_REASON, // RED shape (4R rule 6): the core halt mirror keeps the first halted report's reason
    // the fixes
    GAP_RELATCH_OFF, // RED shape: an acked GAP FeedHalt is never re-offered after a premature 76 {GAP, 0}
    CORE_BEHIND_HOLD_OFF, // RED shape: a report halted with CORE_BEHIND is treated like any other halt of the core
    //
    FOREIGN_HEAD_WALKS, // RED shape (off): a SCHEMA refusal of the first frame of a read is an ordinary bad copy
    CURSOR_CHECK_OFF, // the record at the cursor is not offered again after a change of the source or its recording
    CURSOR_DIFFERENCE_IGNORED, // RED shape: whatever the core counts after that offer, the record agrees
    OLD_GENESIS_NOT_SEEN, // a new genesis is judged by the frames read alone
    CURSOR_CHECK_LATE,     // the record at the cursor is compared only when the next one is there
    CURSOR_ASKED_UNCOVERED, // the next record is offered although the core has not answered for what was sent before it
    CURSOR_ASKED_AHEAD,    // the record at `last` is offered although the core may not have it, or what was sent before it
    EARLY_ATTACH_KEPT, // an attach asked for before the cursor was known reads from the oldest recording
    CURSOR_CHECK_OVERTAKEN, // a source that agreed sends the next record while the core is asked about another one
    CURSOR_AGREED_ONCE, // RED shape: one agreement for all sources: two that hold the next record ask for ever
    CURSOR_SYNC_TRUSTED, // a new sync goes on without the comparison
    CURSOR_ANSWER_OF_ANY_LANE, // RED shape: another bridge's differing record is taken for this one's
    CURSOR_SKIPPED_ASKED, // RED shape: the record at the cursor is offered also where the core knows none (an operator skipped it)
    CURSOR_WINDOW_OFF, // an unchanged count agrees although the cursor may have left the record behind before it arrived
    CURSOR_NUMBER_GONE, // an unchanged count agrees although the core does not name the record any more
    NOTHING_TO_COMPARE_AGREES, // RED shape: a core that knows none of the records it applied is taken for one that agrees
    CURSOR_ABSENT_AGREES, // after a difference of its own, an archive without the record at the cursor is read on
    DIFFERENCES_IGNORED,  // a differing record that no question is open about is not noticed in the reports
    LANE_DIFFERS_IGNORED, // the core's refusal of a differing bridge is only counted
    QUERY_STATES_LAST_COUNT, // RED shape: every query states the last report's count, compared or not
    OTHER_HISTORY_FORGOTTEN, // the recording that differed is asked about at every re-scan
    OTHER_HISTORY_FOR_EVER,  // no re-scan of a halt for another history
    OTHER_HISTORY_HALTS_AGAIN, // RED shape: each such re-scan ends in a new FeedHalt
    REFUSAL_PROVES_E, // RED shape: any refusal of a source counts as proof that e exists
    SCOUT_NEEDS_BACKLOG_ZERO, // RED shape: an emptied archive is judged by its old backlog
    // adapters/sbe BridgeCodec (13.11-13.16)
    CODEC_SWAP_TAKER_MAKER_ORDER, // RED shape: takerOrderId and makerOrderId swapped
    CODEC_ENUM_GET,         // RED shape: an E::get path (raw 2..255 throws or clamps)
    CODEC_HEAD_NOT_PERMUTED, // RED shape: the head copied in schema 4 order
    EGRESS_VERSION_FLOOR,   // RED shape: a v6 report accepted
    COUNT
};

const char *ruleName(Rule rule) noexcept;

#ifdef CT_TEST_SEAMS
bool disabled(Rule rule) noexcept;
// Test builds only: switch rules off by name (comma-separated); false if a name is unknown.
bool forceDisable(const char *commaSeparatedNames) noexcept;
// Test builds only: switch every rule back on and forget the environment reads.
void resetForTest() noexcept;
#else
constexpr bool disabled(Rule) noexcept
{
    return false;
}
#endif

}}}}

#endif
