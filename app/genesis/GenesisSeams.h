#ifndef CLUSTER_TOOLS_APP_GENESIS_GENESIS_SEAMS_H
#define CLUSTER_TOOLS_APP_GENESIS_GENESIS_SEAMS_H

#include <cstdint>

// Negative-control seams of ct-genesis (the mechanism of the forwarder's AppSeams.h). Each rule a test pins can be
// switched off in a TEST build only (CT_TEST_SEAMS: the seamed library, the test binaries and ct_genesis_tc), so the
// suite proves the test fails for the stated reason when the rule is gone. In the production ct-genesis disabled() is
// a constexpr false and the branch is removed. In a seamed build a rule is off when CT_TEST_DISABLE_<RULE>=1. No seam
// is reachable from a setting.

namespace cluster_tools { namespace app { namespace genesis { namespace seams {

enum class Rule : unsigned
{
    EMPTINESS_CHECK, // me_genesis runs on a cluster that is not empty
    PREFIX_CHECK,    // a phase verb runs on any state (no exact-prefix rule)
    LIMITS_STEP,     // core_genesis does not send CoreLimitsSet (and does not judge the limits record)
    BUILD_CHECK,     // a phase verb runs whatever builds the members report
    SERVICES_CHECK,  // no verb asks whether a forwarder and a bridge are registered with the core
    LISTING_BUILD,   // add-market sends whatever builds the members run
    LISTING_JUDGEMENT, // add-market sends a row the ME would refuse
    LISTING_CONFIG,  // add-market sends while the ME members report different configs, or one that changed since it read
    OPEN_ONE_MARKET, // add-market open names market 0 (the whole exchange) instead of the one it was given
    LISTING_PREPARED, // add-market core sends a row that no ME member has prepared
    LISTING_ROOM,    // add-market prepares a row that does not fit the heap of an ME member
    GENESIS_ROWS,    // status takes any first rows for the genesis ones, whatever their values
    LISTING_PROOF,        // add-market sends to an ME without asking whether it is older than the core
    LISTING_PROOF_LEADER, // add-market sends to the leader of now, whichever one was proved
    PAUSE_CHECK,     // a refusal of a paused core is retried like any other
    LEDGER_PAGE_COUNTS, // a ledger page is taken with rows missing
    LEDGER_ONE_MOMENT,  // a ledger read over more than one page counts as one moment
    SWITCH_MEMBERS,  // switch-behaviour sends whatever the members run and have recorded
    SWITCH_FOLLOWED, // switch-behaviour match sends without asking whether the core follows the new behaviour
    COUNT
};

const char *ruleName(Rule rule) noexcept;

#ifdef CT_TEST_SEAMS
bool disabled(Rule rule) noexcept;
void resetForTest() noexcept;
// ct_genesis_tc only: CT_GENESIS_TC_EXIT_AFTER_SENDS=<n> ends the process (exit 137, the SIGKILL code) right after the
// n-th command was offered: the "genesis killed in the middle" drill. 0 = never.
std::int64_t exitAfterSends() noexcept;
#else
constexpr bool disabled(Rule) noexcept
{
    return false;
}
constexpr std::int64_t exitAfterSends() noexcept
{
    return 0;
}
#endif

}}}}

#endif
