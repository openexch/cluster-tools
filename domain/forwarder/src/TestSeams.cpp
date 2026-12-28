#include "cluster_tools/domain/forwarder/TestSeams.h"

#include <array>
#include <atomic>
#include <cstdlib>
#include <cstdio>
#include <cstring>
#include <string>

namespace cluster_tools { namespace domain { namespace forwarder { namespace test_seams {

const char *ruleName(Rule rule) noexcept
{
    switch (rule)
    {
        case Rule::RULE_V12: return "RULE_V12";
        case Rule::RULE_R1: return "RULE_R1";
        case Rule::RULE_R2: return "RULE_R2";
        case Rule::RULE_R3: return "RULE_R3";
        case Rule::RULE_R4: return "RULE_R4";
        case Rule::RULE_R5: return "RULE_R5";
        case Rule::RULE_B1: return "RULE_B1";
        case Rule::RULE_B2: return "RULE_B2";
        case Rule::RULE_B3: return "RULE_B3";
        case Rule::RULE_B4: return "RULE_B4";
        case Rule::RULE_B5: return "RULE_B5";
        case Rule::RULE_B6: return "RULE_B6";
        case Rule::RULE_V1: return "RULE_V1";
        case Rule::RULE_X1: return "RULE_X1";
        case Rule::RULE_X2: return "RULE_X2";
        case Rule::RULE_A1: return "RULE_A1";
        case Rule::RULE_ORDER_B_BEFORE_R: return "RULE_ORDER_B_BEFORE_R";
        case Rule::CARRIER: return "CARRIER";
        case Rule::CARRIER_TIF: return "CARRIER_TIF";
        case Rule::RING_GROUP_CAP_48: return "RING_GROUP_CAP_48";
        case Rule::RING_RX_ISOLATION: return "RING_RX_ISOLATION";
        case Rule::RING_GROUP_RELEASES: return "RING_GROUP_RELEASES";
        case Rule::RESYNC_REPLY_LAST: return "RESYNC_REPLY_LAST";
        case Rule::RESYNC_FINAL_DROP: return "RESYNC_FINAL_DROP";
        case Rule::RESYNC_SHAPE_S1: return "RESYNC_SHAPE_S1";
        case Rule::RESYNC_SHAPE_S2: return "RESYNC_SHAPE_S2";
        case Rule::RESYNC_SHAPE_S3: return "RESYNC_SHAPE_S3";
        case Rule::RESYNC_T9_RESTART: return "RESYNC_T9_RESTART";
        case Rule::RESYNC_T9: return "RESYNC_T9";
        case Rule::RESYNC_D0_CLEARS_HOLD: return "RESYNC_D0_CLEARS_HOLD";
        case Rule::RESYNC_ZERO_CLEARS_RING: return "RESYNC_ZERO_CLEARS_RING";
        case Rule::RESYNC_T5_GAP: return "RESYNC_T5_GAP";
        case Rule::RESYNC_GAP_HELD: return "RESYNC_GAP_HELD";
        case Rule::RESYNC_DUPLICATE_DROP: return "RESYNC_DUPLICATE_DROP";
        case Rule::RESYNC_HEAD_PROBE: return "RESYNC_HEAD_PROBE";
        case Rule::RESYNC_T7: return "RESYNC_T7";
        case Rule::RESYNC_PROBE_COUNT: return "RESYNC_PROBE_COUNT";
        case Rule::RESYNC_D3_RESUME: return "RESYNC_D3_RESUME";
        case Rule::RESYNC_D3_ZERO_AT_ONCE: return "RESYNC_D3_ZERO_AT_ONCE";
        case Rule::RESYNC_CURSOR_MAX_HEAD: return "RESYNC_CURSOR_MAX_HEAD";
        case Rule::RESYNC_ALL_TRIGGERS: return "RESYNC_ALL_TRIGGERS";
        case Rule::EPOCH_ZERO_IGNORED: return "EPOCH_ZERO_IGNORED";
        case Rule::EPOCH_ZERO_FATAL: return "EPOCH_ZERO_FATAL";
        case Rule::EPOCH_MISMATCH_FATAL: return "EPOCH_MISMATCH_FATAL";
        case Rule::EPOCH_WAIT: return "EPOCH_WAIT";
        case Rule::EPOCH_PER_SESSION: return "EPOCH_PER_SESSION";
        case Rule::ADMISSION_ORIGIN_BASELINE: return "ADMISSION_ORIGIN_BASELINE";
        case Rule::ADMISSION_GLOBAL_ONLY: return "ADMISSION_GLOBAL_ONLY";
        case Rule::ADMISSION_REASON_BITS: return "ADMISSION_REASON_BITS";
        case Rule::AGENT_STALE_TERM_FILTER: return "AGENT_STALE_TERM_FILTER";
        case Rule::AGENT_EPOCH_BEFORE_REGISTER: return "AGENT_EPOCH_BEFORE_REGISTER";
        case Rule::AGENT_RELEASE_RELAY: return "AGENT_RELEASE_RELAY";
        case Rule::AGENT_SEND_INVALID: return "AGENT_SEND_INVALID";
        case Rule::AGENT_ONE_ATTEMPT_PER_CYCLE: return "AGENT_ONE_ATTEMPT_PER_CYCLE";
        case Rule::AGENT_CLUSTER_ERROR_RETRY: return "AGENT_CLUSTER_ERROR_RETRY";
        case Rule::AGENT_PROBE_AT_C3: return "AGENT_PROBE_AT_C3";
        case Rule::AGENT_ME_SESSION_BEFORE_POLL: return "AGENT_ME_SESSION_BEFORE_POLL";
        case Rule::AGENT_T2: return "AGENT_T2";
        case Rule::RESYNC_SEQ_BELOW_ONE: return "RESYNC_SEQ_BELOW_ONE";
        case Rule::STITCH_HEADER_BLOCK: return "STITCH_HEADER_BLOCK";
        case Rule::STITCH_GROUP_BLOCK_LENGTH: return "STITCH_GROUP_BLOCK_LENGTH";
        case Rule::STITCH_COUNT_CAP: return "STITCH_COUNT_CAP";
        case Rule::STITCH_FRAME_LENGTH: return "STITCH_FRAME_LENGTH";
        case Rule::STITCH_UNVERSIONED_EMPTY: return "STITCH_UNVERSIONED_EMPTY";
        case Rule::STITCH_VALUE_CHECK: return "STITCH_VALUE_CHECK";
        case Rule::STITCH_DELTA_VERSION: return "STITCH_DELTA_VERSION";
        case Rule::STITCH_RAW_ENUM_CHECK: return "STITCH_RAW_ENUM_CHECK";
        case Rule::STITCH_TRADE_VALIDATE: return "STITCH_TRADE_VALIDATE";
        case Rule::STITCH_CHAIN_CHECK: return "STITCH_CHAIN_CHECK";
        case Rule::LADDER_UNVERSIONED_IS_LIFE: return "LADDER_UNVERSIONED_IS_LIFE";
        case Rule::LADDER_OLD_FRAMES: return "LADDER_OLD_FRAMES";
        case Rule::STITCH_STRICT_LEVEL_OPS: return "STITCH_STRICT_LEVEL_OPS";
        case Rule::STITCH_DEPTH_CHECK: return "STITCH_DEPTH_CHECK";
        case Rule::STITCH_40_SLOTS: return "STITCH_40_SLOTS";
        case Rule::LADDER_RESET_ON_SESSION_END: return "LADDER_RESET_ON_SESSION_END";
        case Rule::LADDER_RESET_KEEPS_MARKS: return "LADDER_RESET_KEEPS_MARKS";
        case Rule::TICK_SNAPSHOT_OVERDUE: return "TICK_SNAPSHOT_OVERDUE";
        case Rule::TICK_BROKEN_HOLD: return "TICK_BROKEN_HOLD";
        case Rule::TICK_VALIDATE: return "TICK_VALIDATE";
        case Rule::TICK_TOP_ONLY: return "TICK_TOP_ONLY";
        case Rule::TICK_TRADE_ONLY_SILENT: return "TICK_TRADE_ONLY_SILENT";
        case Rule::TICK_LEADING_EDGE: return "TICK_LEADING_EDGE";
        case Rule::TICK_TRAILING_NEWEST: return "TICK_TRAILING_NEWEST";
        case Rule::TICK_TRAILING_EDGE: return "TICK_TRAILING_EDGE";
        case Rule::TICK_RATE_CAP: return "TICK_RATE_CAP";
        case Rule::TICK_VERSION_ABOVE: return "TICK_VERSION_ABOVE";
        case Rule::TICK_CONFIRMED_ONLY: return "TICK_CONFIRMED_ONLY";
        case Rule::TICK_REOFFER_ON_REGISTER: return "TICK_REOFFER_ON_REGISTER";
        case Rule::TICK_REOFFER_OUTSIDE_RATE: return "TICK_REOFFER_OUTSIDE_RATE";
        case Rule::TICK_PENDING_AGE_GATED: return "TICK_PENDING_AGE_GATED";
        case Rule::TICK_EPISODE_RESET: return "TICK_EPISODE_RESET";
        case Rule::AGENT_MARKET_DATA_LIVE_GATE: return "AGENT_MARKET_DATA_LIVE_GATE";
        case Rule::AGENT_MARKET_DATA_LAST: return "AGENT_MARKET_DATA_LAST";
        case Rule::AGENT_MARKET_DATA_RENEW: return "AGENT_MARKET_DATA_RENEW";
        case Rule::AGENT_MARKET_DATA_NEVER_HALTS: return "AGENT_MARKET_DATA_NEVER_HALTS";
        case Rule::AGENT_ME_SESSION_HAS_LEADER: return "AGENT_ME_SESSION_HAS_LEADER";
        case Rule::AGENT_SNAPSHOT_MISSING: return "AGENT_SNAPSHOT_MISSING";
        case Rule::AGENT_NO_MARKET_IS_UNKNOWN: return "AGENT_NO_MARKET_IS_UNKNOWN";
        case Rule::AGENT_TICK_GATE: return "AGENT_TICK_GATE";
        case Rule::AGENT_TICK_AFTER_POLL: return "AGENT_TICK_AFTER_POLL";
        case Rule::AGENT_BOOK_STALE: return "AGENT_BOOK_STALE";
        case Rule::AGENT_TICK_BEFORE_REQUEST: return "AGENT_TICK_BEFORE_REQUEST";
        case Rule::AGENT_TICK_REJECT_HANDLED: return "AGENT_TICK_REJECT_HANDLED";
        case Rule::MATCH_PROOF_HOLDS: return "MATCH_PROOF_HOLDS";
        case Rule::MATCH_PROOF_COMPARES: return "MATCH_PROOF_COMPARES";
        case Rule::MATCH_PROOF_PER_LEADER: return "MATCH_PROOF_PER_LEADER";
        case Rule::MATCH_PROOF_CURSOR_FIRST: return "MATCH_PROOF_CURSOR_FIRST";
        case Rule::MATCH_PROOF_NUMBERED: return "MATCH_PROOF_NUMBERED";
        case Rule::MATCH_PROOF_STAYS_FOR_CHECK: return "MATCH_PROOF_STAYS_FOR_CHECK";
        case Rule::MATCH_PROOF_ENDS_ON_CHECK: return "MATCH_PROOF_ENDS_ON_CHECK";
        case Rule::START_CHECK_NAMED_BY_TIME: return "START_CHECK_NAMED_BY_TIME";
        case Rule::START_CHECK_NEWER_DROPS_ANSWER: return "START_CHECK_NEWER_DROPS_ANSWER";
        case Rule::START_CHECK_MATCH_CHANGE_ASKS: return "START_CHECK_MATCH_CHANGE_ASKS";
        case Rule::START_CHECK_FRESH_HEAD: return "START_CHECK_FRESH_HEAD";
        case Rule::AGENT_JOURNAL_HEAD_STALE_TERM: return "AGENT_JOURNAL_HEAD_STALE_TERM";
        case Rule::AGENT_START_CHECK_CORE_TERM: return "AGENT_START_CHECK_CORE_TERM";
        case Rule::AGENT_LEAVE_CORE_WITHOUT_MATCH: return "AGENT_LEAVE_CORE_WITHOUT_MATCH";
        case Rule::AGENT_LEAVE_CORE_WAITS: return "AGENT_LEAVE_CORE_WAITS";
        case Rule::AGENT_LEAVE_CORE_ONE_CLOCK: return "AGENT_LEAVE_CORE_ONE_CLOCK";
        case Rule::AGENT_UNPROVED_HOLDS_RING: return "AGENT_UNPROVED_HOLDS_RING";
        case Rule::AGENT_UNPROVED_HOLDS_TICKS: return "AGENT_UNPROVED_HOLDS_TICKS";
        case Rule::AGENT_UNPROVED_LEAVES_CORE: return "AGENT_UNPROVED_LEAVES_CORE";
        case Rule::AGENT_UNPROVED_REGISTERS: return "AGENT_UNPROVED_REGISTERS";
        case Rule::RESYNC_LEFT_CLEARS_RING: return "RESYNC_LEFT_CLEARS_RING";
        case Rule::COUNT: break;
    }
    return "?";
}

#ifdef CT_TEST_SEAMS
namespace {
// 0 = not read yet, 1 = active, 2 = disabled.
std::array<std::atomic<int>, static_cast<unsigned>(Rule::COUNT)> g_state{};
}

bool disabled(Rule rule) noexcept
{
    auto &slot = g_state[static_cast<unsigned>(rule)];
    int value = slot.load(std::memory_order_relaxed);
    if (0 == value)
    {
        char name[96]; // no allocation: the first lookup of a rule may happen inside a counted zero-alloc window
        std::snprintf(name, sizeof(name), "CT_TEST_DISABLE_%s", ruleName(rule));
        const char *env = std::getenv(name);
        value = (nullptr != env && std::strcmp(env, "1") == 0) ? 2 : 1;
        slot.store(value, std::memory_order_relaxed);
    }
    return 2 == value;
}

bool forceDisable(const char *names) noexcept
{
    bool ok = true;
    std::string all = nullptr == names ? "" : names;
    std::size_t start = 0;
    while (start <= all.size())
    {
        const std::size_t comma = all.find(',', start);
        const std::string name = all.substr(start, comma == std::string::npos ? std::string::npos : comma - start);
        if (!name.empty())
        {
            bool found = false;
            for (unsigned i = 0; i < static_cast<unsigned>(Rule::COUNT); i++)
            {
                if (name == ruleName(static_cast<Rule>(i)))
                {
                    g_state[i].store(2, std::memory_order_relaxed);
                    found = true;
                }
            }
            ok = ok && found;
        }
        if (comma == std::string::npos)
        {
            break;
        }
        start = comma + 1;
    }
    return ok;
}
#endif

}}}}
