// The record AT the core's cursor, or the highest one below it that the core knows: it does not know a record that an
// operator skipped, takes any copy of it, and says nothing about it. A journal source may hold another history than the one the core applied (its member
// lost the tail of its log and wrote other records under the same numbers). So the core is asked before a read goes on
// past the cursor on a recording this bridge has not forwarded from: the record at the cursor is offered once more, and
// the core compares it with the one it applied. Its answer is a count in its report: records at or below its cursor, from
// any bridge, that were not the ones it applied. The count is part of the replicated state and only grows, so no
// latch, no other bridge and no lost message can hide a difference that the core has seen.
//
// The core books nothing more from a session that sent such a record until a query of that session states the count as it
// is. Only the query behind the record at the cursor does that here: every other one states the count of the last
// comparison that agreed.
#include "cluster_tools/domain/bridge/BridgeDomain.h"
#include "cluster_tools/domain/bridge/TestSeams.h"

#include <algorithm>
#include <cstring>

namespace cluster_tools { namespace domain { namespace bridge {

using test_seams::Rule;
using test_seams::disabled;

namespace {

constexpr std::chrono::milliseconds ASK_AGAIN{ 100 };

}

void BridgeDomain::notePassed(const archive::JournalFrame &frame) noexcept
{
    if (frame.sourceIndex >= m_settings.sourceCount)
    {
        return;
    }
    EntryCopy &passed = m_passed[frame.sourceIndex];
    if (frame.peek.journalSeq == m_last)
    {
        passed.last = EntryId{ m_last, frame.sourceIndex, frame.key, 0 };
    }
    if (frame.peek.journalSeq != m_compareAt)
    {
        return;
    }
    passed.length = std::min(frame.length, passed.bytes.size());
    std::memcpy(passed.bytes.data(), frame.bytes, passed.length);
    const EntryId id{ frame.peek.journalSeq, frame.sourceIndex, frame.key, contentDigest(frame.bytes, frame.length) };
    passed.agreed = passed.agreed && passed.id.sameRecord(id) && passed.id.sameContent(id); // read once more
    passed.id = id;
}

void BridgeDomain::noteForwarded(const archive::JournalFrame &frame, std::uint64_t digest) noexcept
{
    EntryCopy &passed = m_passed[frame.sourceIndex];
    passed.id = EntryId{ frame.peek.journalSeq, frame.sourceIndex, frame.key, digest };
    passed.last = passed.id;
    passed.agreed = true;
    passed.length = 0; // never offered again
    m_compareAt = frame.peek.journalSeq;
    m_compareStated = false;
}

// The source is read again from `from` on, or everything was (0).
void BridgeDomain::forgetPassed(std::size_t source, std::int64_t from) noexcept
{
    EntryCopy &passed = m_passed[source];
    passed.last.seq = from <= passed.last.seq ? 0 : passed.last.seq;
    passed.id.seq = from <= passed.id.seq ? 0 : passed.id.seq;
}

// A new sync compares again: what was forwarded before it may be lost, and another lane may have fed the core meanwhile.
void BridgeDomain::cursorEntrySync(bool otherJournal) noexcept
{
    m_check = CursorCheck::NONE;
    m_askAgainAt = TimePoint{};
    m_compareAt = disabled(Rule::CURSOR_SKIPPED_ASKED) ? m_last : m_comparable;
    m_compareStated = true;
    if (otherJournal)
    {
        forgetDifferences();
    }
    for (std::size_t i = 0; i < m_passed.size(); ++i)
    {
        forgetPassed(i, 0);
        m_passed[i].agreed = false;
    }
}

// The core has another history now: what differed from the one before says nothing about it.
void BridgeDomain::forgetDifferences() noexcept
{
    m_mustAgree = false;
    m_agreedCount = -1;
    m_otherHistory.fill(EntryId{});
}

// The report's count. Returns how much it rose; below 0 it is another core history.
std::int64_t BridgeDomain::noteDiffering(const FeedPositionReport &report) noexcept
{
    const std::int64_t rise = m_haveReport ? report.differingDuplicates - m_differing : 0;
    m_differing = report.differingDuplicates;
    m_lastDiffering = report.lastDifferingSeq;
    m_lastDifferingMine = report.lastDifferingIdentity == m_settings.identity;
    if (rise < 0)
    {
        forgetDifferences();
    }
    else if (rise > 0 && m_lastDifferingMine)
    {
        m_mustAgree = true;
    }
    return rise;
}

// A recording that was found to hold another history is not asked about again: each answer would close the market once
// more, and no later record of it undoes the difference.
bool BridgeDomain::knownToDiffer(std::size_t source) const noexcept
{
    const EntryId &known = m_otherHistory[source];
    return 0 != known.seq && known.key == m_passed[source].id.key && !disabled(Rule::OTHER_HISTORY_FORGOTTEN);
}

BridgeDomain::CursorEntry BridgeDomain::cursorEntry(std::size_t source) noexcept
{
    if (0 == m_last || disabled(Rule::CURSOR_CHECK_OFF))
    {
        return CursorEntry::AGREES;
    }
    if (CursorCheck::ASKED == m_check && !disabled(Rule::CURSOR_CHECK_OVERTAKEN))
    {
        return CursorEntry::OPEN; // about whatever source: nothing goes out while the core is asked
    }
    EntryCopy &passed = m_passed[source];
    if (0 == m_compareAt || passed.id.seq != m_compareAt)
    {
        // This archive does not hold the record any more (purged behind a clean restart): there is nothing to compare,
        // and the recording's name says that it continues here. After a difference of this bridge's own that is not enough.
        if (m_mustAgree && !disabled(Rule::CURSOR_ABSENT_AGREES))
        {
            return CursorEntry::DIFFERS;
        }
        if (m_absentAt != m_last)
        {
            m_absentAt = m_last;
            BridgeMetrics::add(m_metrics.cursorEntryAbsent);
        }
        return CursorEntry::AGREES;
    }
    if (passed.agreed || (disabled(Rule::CURSOR_SYNC_TRUSTED) && m_syncs > 1))
    {
        return CursorEntry::AGREES;
    }
    if (knownToDiffer(source))
    {
        return CursorEntry::DIFFERS;
    }
    if (CursorCheck::NONE != m_check || m_now < m_askAgainAt)
    {
        return CursorEntry::OPEN;
    }
    if ((!m_compareStated && !disabled(Rule::CURSOR_ASKED_AHEAD)) ||
        (m_covered < m_last && !disabled(Rule::CURSOR_ASKED_UNCOVERED)))
    {
        // The core compares only what it has, and says which record that is. A record it refused from the source before
        // would be taken from this one now, as the next record. And what this bridge sent before is counted first: a report
        // from before that may name the same number, from another bridge. The next difference is the answer.
        if (handleStep(flushStaging()))
        {
            m_check = CursorCheck::SETTLING;
            wantQueryNow();
        }
        return CursorEntry::OPEN;
    }
    if (!handleStep(flushStaging()))
    {
        return CursorEntry::OPEN;
    }
    const std::size_t n = m_encoder.encodeRecord(passed.bytes.data(), passed.length, m_frame, sizeof(m_frame), m_core.wire());
    if (0 == n)
    {
        m_fatal = Fatal::ENCODER_OVERFLOW;
        return CursorEntry::OPEN;
    }
    const OfferOutcome o = m_core.tryOffer(m_frame, n);
    if (OfferOutcome::OK != o)
    {
        (void)handleStep(OfferOutcome::RETRY == o ? StepResult::RETRY
                : OfferOutcome::CLOSED == o ? StepResult::CLOSED : StepResult::REFUSED);
        return CursorEntry::OPEN;
    }
    BridgeMetrics::add(m_metrics.cursorEntryChecks);
    m_check = CursorCheck::ASKED;
    m_asked = passed.id;
    m_checkSource = source;
    wantQueryNow(); // behind the offer: every report accepted from now on was made after it
    return CursorEntry::OPEN;
}

// A report while the read streams. True: the read does not go on (halted, or a new sync).
bool BridgeDomain::cursorEntryAnswered(std::int64_t rise) noexcept
{
    const bool asked = CursorCheck::ASKED == m_check;
    const bool settled = CursorCheck::SETTLING == m_check && m_covered >= m_last;
    m_check = CursorCheck::NONE; // SETTLING: the read goes on, and looks again
    if (settled && 0 == rise && !m_compareStated)
    {
        // The core has everything up to `last`, and names another record as the highest one it knows: the cursor has moved
        // on, or `last` was skipped. Nobody says whether it compares `last`; a new sync asks about the one it names.
        fence(FenceTrigger::LANE_AHEAD, false);
        return true;
    }
    if (!asked || rise < 0)
    {
        if (0 == rise || disabled(Rule::DIFFERENCES_IGNORED))
        {
            return false;
        }
        // Whichever bridge sent it: one of them holds another history than the core, and it may be this one. Fewer than
        // before is a core with another history.
        fence(FenceTrigger::REPORT_DIFFERS, false);
        return true;
    }
    if (rise > 0 && !disabled(Rule::CURSOR_DIFFERENCE_IGNORED))
    {
        if ((m_lastDifferingMine && m_lastDiffering == m_asked.seq) || disabled(Rule::CURSOR_ANSWER_OF_ANY_LANE))
        {
            BridgeMetrics::add(m_metrics.cursorEntryDiffers);
            m_mustAgree = true;
            m_otherHistory[m_checkSource] = m_asked;
            setVerdict(m_checkSource, otherHistory());
            enterHalting(BridgeHalt::SOURCE_SCHEMA, e(), 0);
            return true;
        }
        // Another bridge's record differed meanwhile. The report names only the last one, and the core still waits for a
        // query with the count as it is.
        m_askAgainAt = m_now + ASK_AGAIN;
        return false;
    }
    if ((m_comparable < m_asked.seq && !disabled(Rule::CURSOR_NUMBER_GONE)) ||
        (m_C - m_asked.seq >= CORE_COMPARE_WINDOW && !disabled(Rule::CURSOR_WINDOW_OFF)))
    {
        // The core does not name that record any more, or another bridge has moved the cursor so far that the core may have
        // forgotten the record before the copy arrived: the count says nothing about it. A higher number alone is no doubt.
        // The cursor only grows, so what is inside the window now was inside it when the copy arrived.
        fence(FenceTrigger::REPORT_DIFFERS, false);
        return true;
    }
    for (std::size_t i = 0; disabled(Rule::CURSOR_AGREED_ONCE) && i < m_passed.size(); ++i)
    {
        m_passed[i].agreed = false; // RED shape: the agreement of one source ends the other's
    }
    // the source may have attached again since: its table entry is another one, the answer is about the record asked for
    EntryCopy &passed = m_passed[m_checkSource];
    passed.agreed = passed.id.sameRecord(m_asked) && passed.id.sameContent(m_asked);
    m_agreedCount = m_differing;
    m_mustAgree = false;
    m_otherHistory[m_checkSource] = EntryId{};
    if (m_rescan && m_halt.active && m_halt.entryDiffers)
    {
        leaveHalt(true); // a source holds the core's history
        m_state = State::STREAMING;
        clearWait();
    }
    return false;
}

Verdict BridgeDomain::otherHistory() const noexcept
{
    Verdict v;
    v.kind = VerdictKind::BAD;
    v.bad = BadReason::OTHER_HISTORY;
    v.provesE = true; // only asked for where e is there, or the core has just answered
    v.seq = m_last;
    return v;
}

// The latch that the core sets for a differing record is up: an operator looks at it first.
bool BridgeDomain::coreShowsDifference() const noexcept
{
    return m_coreHalted && (static_cast<std::uint8_t>(HaltReason::SOURCE_SCHEMA) == m_coreHaltRaw ||
                               static_cast<std::uint8_t>(HaltReason::EPOCH_MISMATCH) == m_coreHaltRaw);
}

// A refused frame proves that e exists when it names a seq of this journal at or past e, or when it stands directly
// behind the source's own record e - 1: something was written after that one. Anything else (a foreign head, a torn
// frame somewhere below) says nothing about e.
bool BridgeDomain::provesE(const archive::RefusedFrame &frame) const noexcept
{
    if (disabled(Rule::REFUSAL_PROVES_E))
    {
        return true;
    }
    if (frame.hasPeek && 0 != m_syncEpoch && frame.peek.meEpoch == m_syncEpoch && frame.peek.journalSeq >= e())
    {
        return true;
    }
    const EntryId &passed = m_passed[frame.sourceIndex].last;
    return 0 != m_last && passed.seq == m_last && passed.key == frame.key;
}

}}}
