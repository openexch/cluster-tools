#include "cluster_tools/domain/bridge/Sync.h"

#include <limits>

#include "cluster_tools/domain/bridge/TestSeams.h"

namespace cluster_tools { namespace domain { namespace bridge {

using test_seams::Rule;
using test_seams::disabled;

const char *reportFaultName(ReportFault fault) noexcept
{
    switch (fault)
    {
        case ReportFault::NONE: return "none";
        case ReportFault::NEGATIVE_CURSOR: return "negative_cursor";
        case ReportFault::CURSOR_LIMIT: return "cursor_limit";
        case ReportFault::NEGATIVE_EPOCH: return "negative_epoch";
        case ReportFault::EPOCH_CURSOR_PAIR: return "epoch_cursor_pair";
        case ReportFault::HALT_REASON_RANGE: return "halt_reason_range";
        case ReportFault::HALTED_RAW: return "halted_raw";
        case ReportFault::HALTED_MISMATCH: return "halted_mismatch";
        case ReportFault::DIFFERING_COUNT: return "differing_count";
        case ReportFault::COMPARABLE_RANGE: return "comparable_range";
    }
    return "?";
}

ReportFault validateReport(const FeedPositionReport &r) noexcept
{
    if (disabled(Rule::REPORT_VALIDATION_OFF))
    {
        return ReportFault::NONE;
    }
    if (r.lastAppliedJournalSeq < 0)
    {
        return ReportFault::NEGATIVE_CURSOR;
    }
    if (std::numeric_limits<std::int64_t>::max() == r.lastAppliedJournalSeq)
    {
        return ReportFault::CURSOR_LIMIT; // the next sequence, cursor + 1, does not exist
    }
    if (r.meEpoch < 0)
    {
        return ReportFault::NEGATIVE_EPOCH;
    }
    if ((0 == r.meEpoch) != (0 == r.lastAppliedJournalSeq))
    {
        return ReportFault::EPOCH_CURSOR_PAIR;
    }
    if (r.haltReasonRaw > static_cast<std::uint8_t>(HaltReason::CORE_BEHIND))
    {
        return ReportFault::HALT_REASON_RANGE;
    }
    if (r.feedHaltedRaw > 1)
    {
        return ReportFault::HALTED_RAW;
    }
    if ((1 == r.feedHaltedRaw) != (0 != r.haltReasonRaw))
    {
        return ReportFault::HALTED_MISMATCH;
    }
    if (r.differingDuplicates < 0 || (0 == r.differingDuplicates) != (0 == r.lastDifferingSeq))
    {
        return ReportFault::DIFFERING_COUNT;
    }
    if (r.lastComparableSeq < 0 || r.lastComparableSeq > r.lastAppliedJournalSeq)
    {
        return ReportFault::COMPARABLE_RANGE;
    }
    return ReportFault::NONE;
}

ReportRule periodicRule(std::int64_t cursor, std::int64_t epoch, std::int64_t coversSeq, std::int64_t syncEpoch,
    std::int64_t previousCursor) noexcept
{
    if (cursor < coversSeq && !disabled(Rule::LOSS_RULE_OFF))
    {
        return ReportRule::LOSS;
    }
    if (0 != syncEpoch && 0 != epoch && epoch != syncEpoch)
    {
        return ReportRule::EPOCH_CHANGED;
    }
    if (previousCursor >= 0 && cursor < previousCursor)
    {
        return ReportRule::CURSOR_REGRESSED;
    }
    return ReportRule::ACCEPT;
}

}}}
