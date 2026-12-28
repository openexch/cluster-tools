// The scout: how the bridge notices that the source it follows lags, without ever leaving a healthy one to look.
//
// Silence is never proof: a quiet market and a stuck member look the same from here. While the followed source says
// nothing, a second reader looks at one other source and stops at the record the bridge needs next (e = last + 1). If
// the followed source does not deliver e within the grace, e goes through the ordinary forward FROM the scout's read, and
// only when it was forwarded does the scout become the followed source and the old one get released. Everything before
// that moment leaves the followed source, `last` and the staging as they were.
//
// Not used while silence does decide (silenceDecides): halted at e, e refused by the core, or no epoch bound yet.
#include "cluster_tools/domain/bridge/BridgeDomain.h"
#include "cluster_tools/domain/bridge/TestSeams.h"

#include <algorithm>

namespace cluster_tools { namespace domain { namespace bridge {

using archive::HoleDecision;
using archive::RefusalAction;
using archive::SinkAction;
using test_seams::Rule;
using test_seams::disabled;

namespace {

// 30 s, doubled at each look that finds the source still unusable, up to 8 minutes
constexpr int SCOUT_LOOK_DOUBLINGS = 4;

// The source holds something at e that is not e: a hole, a frame nobody can read, another epoch.
bool strong(VerdictKind k) noexcept
{
    return VerdictKind::HOLED == k || VerdictKind::BAD == k || VerdictKind::FOREIGN_EPOCH == k;
}

}

// Silence decides where e is known to exist (or no epoch tells an own record from a foreign one), or there is no other source to look at.
bool BridgeDomain::silenceDecides() const noexcept
{
    return m_settings.sourceCount < 2 || m_halt.active || 0 == m_syncEpoch ||
        (m_storm.active && m_last <= m_storm.cursor);
}

bool BridgeDomain::recordKnownToExist() const noexcept
{
    for (std::size_t i = 0; i < m_settings.sourceCount; ++i)
    {
        const Verdict &v = m_verdicts.at(i);
        if (VerdictKind::HOLED == v.kind || v.provesE || (disabled(Rule::REFUSAL_PROVES_E) && strong(v.kind)))
        {
            return true;
        }
    }
    return false;
}

bool BridgeDomain::othersJudged() const noexcept
{
    for (std::size_t i = 0; i < m_settings.sourceCount; ++i)
    {
        if (i != m_current && VerdictKind::UNKNOWN == m_verdicts.at(i).kind)
        {
            return false;
        }
    }
    return true;
}

void BridgeDomain::noteUnusable(std::size_t source, const Verdict &v) noexcept
{
    if (strong(v.kind))
    {
        m_unusableAt[source] = e();
    }
}

// ------------------------------------------------------------------ the scout's read

SinkAction BridgeDomain::scoutFrame(const archive::JournalFrame &frame) noexcept
{
    Read &read = m_scout.read;
    if (!read.attached || m_scoutCommand.any())
    {
        return SinkAction::ABORT;
    }
    const archive::Peek &p = frame.peek;
    const std::int64_t seq = p.journalSeq;
    read.admittedAny = true;
    Verdict v;
    v.seq = seq;
    if (p.meEpoch != m_syncEpoch && !disabled(Rule::SCOUT_ANY_EPOCH))
    {
        // as row 1 of onFrame: it proves nothing about e, and it is this source's verdict
        v.kind = read.ownEpochSeen ? VerdictKind::FOREIGN_EPOCH : VerdictKind::BAD;
        v.bad = read.ownEpochSeen ? BadReason::FOREIGN_EPOCH : BadReason::STALE_EPOCH_PREFIX;
        v.epoch = read.ownEpochSeen ? p.meEpoch : 0;
        scoutVerdict(v);
        return SinkAction::ABORT;
    }
    if (seq <= m_last)
    {
        notePassed(frame);
        noteAccepted(frame, read);
        m_scout.movedAt = m_now;
        m_scout.heldSeq = 0;
        return SinkAction::CONTINUE;
    }
    if (seq > e())
    {
        if (HoleDecision::VERIFY_FROM_CHAIN_START == m_memo.onHole(frame.sourceIndex, e(), frame.readWasMemoFree))
        {
            BridgeMetrics::add(m_metrics.holeVerifications);
            reattachScout();
            return SinkAction::ABORT;
        }
        v.kind = VerdictKind::HOLED;
        scoutVerdict(v);
        return SinkAction::ABORT;
    }
    if (1 == seq && archive::TEMPLATE_CONFIG != p.templateId)
    {
        v.kind = VerdictKind::BAD;
        v.bad = BadReason::HEAD_NOT_CONFIG;
        v.provesE = true;
        scoutVerdict(v);
        return SinkAction::ABORT;
    }
    // The needed record is here. The followed source gets the grace to deliver it itself.
    if (m_scout.heldSeq != seq)
    {
        m_scout.heldSeq = seq;
        m_scout.heldAt = m_now;
        if (!disabled(Rule::SCOUT_GRACE_OFF))
        {
            return SinkAction::ABORT;
        }
    }
    const auto grace = disabled(Rule::SCOUT_GRACE_OFF) ? std::chrono::milliseconds(0)
        : m_settings.scoutGrace + (0 != (m_settings.identity & 1) ? m_settings.scoutStagger : std::chrono::milliseconds(0));
    if (m_presentHolds == seq || m_ring.full() || m_keysFull || m_confirming)
    {
        m_scout.heldAt = m_now; // it is the core that does not take it, not the followed source that lacks it
        return SinkAction::ABORT;
    }
    if (m_now - m_scout.heldAt < grace)
    {
        return SinkAction::ABORT;
    }
    const CursorEntry entry = cursorEntry(frame.sourceIndex);
    if (CursorEntry::OPEN == entry)
    {
        return SinkAction::ABORT; // both reads rest until the core has answered
    }
    if (CursorEntry::DIFFERS == entry)
    {
        scoutVerdict(otherHistory());
        return SinkAction::ABORT;
    }
    const Read present = m_read;
    const std::size_t old = m_current;
    m_read = read;
    m_current = frame.sourceIndex;
    const SinkAction action = forwardFrame(frame);
    if (m_last < seq && !disabled(Rule::SCOUT_ADOPT_BLIND))
    {
        m_read = present; // not forwarded: still on the old source, nothing moved
        m_current = old;
        return SinkAction::ABORT;
    }
    const Read forwarded = m_read;
    m_current = old;
    m_scout.read = forwarded;
    Verdict lagged;
    lagged.kind = VerdictKind::BEHIND;
    logVerdict(old, lagged, seq);
    takeOver();
    BridgeMetrics::add(m_metrics.sourceFailovers);
    return action;
}

RefusalAction BridgeDomain::scoutRefused(const archive::RefusedFrame &frame) noexcept
{
    const std::size_t s = frame.sourceIndex;
    const Read &read = m_scout.read;
    if (!read.memoFree && m_refusalVerifiedAt[s] != e() && !disabled(Rule::REFUSAL_VERIFY_OFF))
    {
        m_refusalVerifiedAt[s] = e(); // as in onRefused: a refusal on a memo read is read again from the chain start
        m_memo.invalidate(s, archive::MemoReason::HOLE_VERIFY);
        BridgeMetrics::add(m_metrics.refusalVerifications);
        reattachScout();
        return RefusalAction::CLOSE_REPLAY;
    }
    Verdict v;
    v.kind = VerdictKind::BAD;
    v.bad = badFor(frame.reason);
    v.seq = frame.hasPeek ? frame.peek.journalSeq : 0;
    if (archive::Refusal::SCHEMA == frame.reason && !read.admittedAny && read.memoFree && frame.readWasMemoFree)
    {
        m_foreignSchema = schemaIdOf(frame);
        v.bad = BadReason::FOREIGN_JOURNAL_HEAD;
        v.seq = 0;
    }
    else
    {
        v.provesE = provesE(frame);
    }
    scoutVerdict(v);
    return RefusalAction::CLOSE_REPLAY;
}

// What the scout found is its source's verdict at e. It never halts: a decision needs every source judged, the followed
// one by its own read (behindDwell), and any record the followed source delivers clears them all.
void BridgeDomain::scoutVerdict(const Verdict &v) noexcept
{
    if (!strong(v.kind) || !disabled(Rule::SCOUT_VERDICT_OFF))
    {
        setVerdict(m_scout.source, v);
    }
    // Every new record clears the verdicts. Without a wait a member with a lasting hole would be opened, and its chain
    // read from the start to verify the hole, once per record.
    const std::size_t s = m_scout.source;
    if (!disabled(Rule::SCOUT_LOOKS_AGAIN_AT_ONCE))
    {
        m_lookAgainAt[s] = m_now + m_settings.scoutStay * (1 << (strong(v.kind) ? std::min(m_looks[s]++, SCOUT_LOOK_DOUBLINGS) : 0));
    }
    if (disabled(Rule::SCOUT_VERDICT_HALTS) && othersJudged() && recordKnownToExist())
    {
        Verdict own;
        own.kind = VerdictKind::BEHIND;
        setVerdict(m_current, own); // RED shape: the followed source is judged by what the others lack
        enterHalting(BridgeHalt::GAP, e() + 1, 0);
        return;
    }
    moveScout();
}

// ------------------------------------------------------------------ opening, moving, handing over

void BridgeDomain::reattachScout() noexcept
{
    m_scout.read.attached = false;
    m_scout.read.acceptedSinceAttach = false;
    m_scout.read.resumePending = true;
    m_scout.heldSeq = 0;
    m_scoutCommand.reattach = true;
}

void BridgeDomain::openScout(std::size_t source) noexcept
{
    m_scout = Scout{};
    m_scout.open = true;
    m_scout.source = source;
    m_scout.since = m_now;
    m_scout.movedAt = m_now;
    m_scoutFrom = source;
    m_strikes[source] = 0;
    m_regressions[source] = 0;
    m_scoutCommand.open = true;
    m_scoutCommand.index = source;
    m_scoutCommand.reattach = false;
    BridgeMetrics::add(m_metrics.scoutOpens);
}

void BridgeDomain::closeScout() noexcept
{
    if (!m_scout.open)
    {
        return;
    }
    m_scout.open = false;
    m_scoutCommand.close = true;
    m_scoutCommand.open = false;
    m_scoutCommand.reattach = false;
}

// The next source worth a look after `from`, in configured order: not the followed one, not one already judged at e. A
// source known to lag is worth it (it may catch up); an unreachable one again when its verdict expired. One that was
// unusable a moment ago waits (m_lookAgainAt), unless a record is known to be missing.
std::size_t BridgeDomain::nextScout(std::size_t from) const noexcept
{
    const bool urgent = lanePastLast() || recordKnownToExist();
    for (std::size_t k = 1; k <= m_settings.sourceCount; ++k)
    {
        const std::size_t i = (from + k) % m_settings.sourceCount;
        const Verdict &v = m_verdicts.at(i);
        const bool open = VerdictKind::UNKNOWN == v.kind || VerdictKind::BEHIND == v.kind;
        // Unusable, and nothing says that e exists: no halt follows, whose re-scan would ask it again. A member that was
        // repaired is found by looking again. Never one with another history: each look raises the core's count.
        const bool again = (VerdictKind::BAD == v.kind || VerdictKind::FOREIGN_EPOCH == v.kind) && !recordKnownToExist() &&
            BadReason::OTHER_HISTORY != v.bad && m_now >= m_lookAgainAt[i] && !disabled(Rule::SCOUT_UNUSABLE_FOR_GOOD);
        if (i != m_current && ((open && (urgent || m_now >= m_lookAgainAt[i])) || again))
        {
            return i;
        }
    }
    return NO_SOURCE;
}

void BridgeDomain::moveScout() noexcept
{
    const std::size_t next = nextScout(m_scout.source);
    if (next == m_scout.source)
    {
        m_scout.since = m_now; // the only one left: it stays, no replay is opened again
        return;
    }
    closeScout();
    if (NO_SOURCE != next)
    {
        openScout(next);
    }
}

// The scout's running read is the followed one from now on; the source set releases the old source.
void BridgeDomain::takeOver() noexcept
{
    m_read = m_scout.read;
    m_current = m_scout.source;
    m_scout.open = false;
    m_scoutCommand = ScoutCommand{};
    m_scoutCommand.adopt = true;
    m_command = {};
    m_presentHolds = 0;
    m_progressAt = m_now;
    m_sourceSince = m_now;
    m_dwellRunning = false;
}

void BridgeDomain::scoutTick() noexcept
{
    if (State::STREAMING != m_state || Fatal::NONE != m_fatal || silenceDecides() || disabled(Rule::SCOUT_OFF))
    {
        closeScout();
        return;
    }
    if (m_switchInFlight && !disabled(Rule::SCOUT_DURING_A_SWITCH))
    {
        m_progressAt = m_now; // the scout must not take the attach of the source being switched to for its own
        return;
    }
    if (m_lastLimit <= 0 || !feeding() || !m_stager.empty() || SourceCommandKind::NONE != m_command.kind ||
        m_presentHolds == e())
    {
        m_progressAt = m_now; // the silence is ours (a pause, a back-pressured core), not the source's
        return;
    }
    // The core has a record this bridge does not: it exists. It says nothing about which source has it, so it only makes
    // the scout look at once and stay short.
    const bool missing = lanePastLast();
    const auto silence = m_now - m_progressAt;
    const bool silent = silence >= (missing ? m_settings.scoutGrace : m_settings.scoutAfter);
    if (silent)
    {
        m_silentAt = m_now;
    }
    if (!missing)
    {
        m_degraded &= ~bit(Degraded::NO_SOURCE_BEYOND_E);
    }
    if (!m_scout.open)
    {
        const std::size_t next = silent ? nextScout(m_scoutFrom) : NO_SOURCE;
        if (NO_SOURCE != next)
        {
            openScout(next);
            m_scoutOpenedAt = m_now;
        }
    }
    else if (!silent && ((m_now - m_scoutOpenedAt >= m_settings.scoutStay && m_now - m_silentAt >= m_settings.scoutStay) ||
        disabled(Rule::SCOUT_CLOSES_AT_ONCE)))
    {
        closeScout(); // the followed source is clearly busy
    }
    else
    {
        const std::size_t s = m_scout.source;
        const bool reading = m_scout.read.attached || m_scout.read.exhausted;
        const auto still = m_now - m_scout.movedAt;
        const bool holds = m_scout.heldSeq == e();
        if (reading && !holds && still >= m_settings.scoutGrace)
        {
            m_lookedAt[s] = e(); // at its head, and e is not there
        }
        // Lagging like the followed one: a verdict only where e is known to exist, by the same dwell
        if (reading && !holds && recordKnownToExist() && VerdictKind::UNKNOWN == m_verdicts.at(s).kind &&
            m_now - m_scout.since >= m_settings.probeInterval + m_settings.behindDwell && still >= m_settings.behindDwell &&
            ((m_scout.read.exhausted && !disabled(Rule::SCOUT_NEEDS_BACKLOG_ZERO)) ||
                m_archive.sourceBacklogBytes[s].load(std::memory_order_relaxed) <= 0))
        {
            Verdict v;
            v.kind = VerdictKind::BEHIND;
            setVerdict(s, v);
        }
        // where e is known to exist the visit lasts until the source can be judged
        auto stay = recordKnownToExist() ? std::max(m_settings.scoutStay, m_settings.probeInterval + 2 * m_settings.behindDwell)
            : m_settings.scoutStay;
        if (missing && silent && !disabled(Rule::SCOUT_NEVER_HURRIES))
        {
            const int rounds = m_scoutRound / static_cast<int>(m_settings.sourceCount - 1);
            stay = std::min(stay, m_settings.scoutHurriedStay * (1 << std::min(rounds, 10)));
        }
        const bool catchingUp = reading && still < m_settings.scoutGrace;
        if (!holds && !catchingUp && m_now - m_scout.since >= stay)
        {
            ++m_scoutRound;
            moveScout();
        }
    }
    if (missing && silent)
    {
        bool nowhere = true;
        for (std::size_t i = 0; i < m_settings.sourceCount; ++i)
        {
            nowhere = nowhere && (i == m_current || m_lookedAt[i] == e() || VerdictKind::UNKNOWN != m_verdicts.at(i).kind);
        }
        if (nowhere)
        {
            m_degraded |= bit(Degraded::NO_SOURCE_BEYOND_E);
        }
    }
}

}}}
