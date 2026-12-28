#include "cluster_tools/domain/bridge/BridgeDomain.h"

#include "cluster_tools/archive/FramePeek.h"
#include "cluster_tools/domain/bridge/TestSeams.h"

#include <algorithm>
#include <random>
#include <stdexcept>
#include <string>

namespace cluster_tools { namespace domain { namespace bridge {

using archive::FaultKind;
using archive::HoleDecision;
using archive::RefusalAction;
using archive::SinkAction;
using test_seams::Rule;
using test_seams::disabled;

namespace {

std::int64_t randomBase()
{
    std::random_device rd;
    const std::uint64_t hi = rd();
    const std::uint64_t lo = rd();
    // positive, with room below INT64_MAX for a process's lifetime of correlation ids
    return static_cast<std::int64_t>(((hi << 32) ^ lo) & 0x3fff'ffff'ffff'0000ULL);
}

constexpr std::uint32_t ROW_BITS = bit(Degraded::NO_REACHABLE_SOURCE) | bit(Degraded::HOLE_WITH_LAGGING_SOURCE);

std::size_t settleLabel(std::uint8_t raw) noexcept
{
    return raw <= 9 ? raw : SETTLE_REASON_LABELS - 1;
}

}

BadReason BridgeDomain::badFor(archive::Refusal r) noexcept
{
    switch (r)
    {
        case archive::Refusal::FRAGMENTED: return BadReason::REFUSAL_FRAGMENTED;
        case archive::Refusal::LENGTH: return BadReason::REFUSAL_LENGTH;
        case archive::Refusal::SCHEMA: return BadReason::REFUSAL_SCHEMA;
        case archive::Refusal::TEMPLATE: return BadReason::REFUSAL_TEMPLATE;
        case archive::Refusal::BLOCK: return BadReason::REFUSAL_BLOCK;
        case archive::Refusal::FRAME_LENGTH: return BadReason::REFUSAL_FRAME_LENGTH;
        case archive::Refusal::HEAD: return BadReason::REFUSAL_HEAD;
        case archive::Refusal::NONE:
        case archive::Refusal::COUNT: break;
    }
    return BadReason::REFUSAL_SCHEMA;
}

// the schemaId of a refused frame's header (bytes 4..5 little endian; -1 when the frame is too short to carry one)
int BridgeDomain::schemaIdOf(const archive::RefusedFrame &frame) noexcept
{
    if (nullptr == frame.bytes || frame.length < 6)
    {
        return -1;
    }
    return static_cast<int>(frame.bytes[4]) | (static_cast<int>(frame.bytes[5]) << 8);
}

// ------------------------------------------------------------------ construction

BridgeDomain::BridgeDomain(const BridgeSettings &settings, archive::ResumeMemo &memo,
    const archive::ArchiveMetrics &archive, FrameEncoder &encoder, CorePort &core, BridgeMetrics &metrics) :
    m_settings(settings), m_memo(memo), m_archive(archive), m_encoder(encoder), m_core(core), m_metrics(metrics),
    m_output(*this), m_stager(encoder), m_ring(settings.ringCapacity),
    m_keys(settings.sourceCount, settings.keyTableCapacity), m_verdicts(settings.sourceCount)
{
    if (settings.sourceCount == 0 || settings.sourceCount > archive::MAX_SOURCES)
    {
        throw std::invalid_argument("BridgeDomain: sourceCount must be 1.." + std::to_string(archive::MAX_SOURCES));
    }
    if (memo.sourceCount() != settings.sourceCount)
    {
        throw std::invalid_argument("BridgeDomain: the memo has another source count");
    }
    if (settings.fragmentLimit <= 0 || settings.transientStrikes < 1 || settings.stormFences < 1)
    {
        throw std::invalid_argument("BridgeDomain: fragmentLimit, transientStrikes and stormFences must be >= 1");
    }
    memo.resumeAtProvenRecord();
    m_correlation = 0 != settings.correlationBase ? settings.correlationBase : randomBase();
    m_lastForwardSource = NO_SOURCE;
    m_current = settings.startSource < settings.sourceCount ? settings.startSource : 0;
    publish();
}

// ------------------------------------------------------------------ helpers

bool BridgeDomain::feeding() const noexcept
{
    if (m_awaitSync || Fatal::NONE != m_fatal)
    {
        return false;
    }
    return State::STREAMING == m_state || (State::HALTED == m_state && m_rescan);
}

int BridgeDomain::fragmentLimit() const noexcept
{
    int limit = 0;
    if (Fatal::NONE == m_fatal && !m_closed && feeding() && SourceCommandKind::NONE == m_command.kind &&
        !m_switchInFlight && !m_ring.full() && !m_keysFull && CursorCheck::NONE == m_check && (!m_confirming || disabled(Rule::CONFIRM_REQUERY)))
    {
        // A confirming bridge pauses like one waiting for any outstanding answer, so the aborted
        // frame is not redelivered (and the decision not re-run) before the confirming report arrives
        limit = m_settings.fragmentLimit;
    }
    m_lastLimit = limit;
    return limit;
}

SinkAction BridgeDomain::defer(DeferReason why) noexcept
{
    BridgeMetrics::add(m_metrics.framesDeferred[static_cast<std::size_t>(why)]);
    return SinkAction::ABORT;
}

bool BridgeDomain::handleStep(StepResult r) noexcept
{
    switch (r)
    {
        case StepResult::OK:
            return true;
        case StepResult::RETRY:
        case StepResult::NO_ROOM:
            BridgeMetrics::add(m_metrics.backpressureAborts);
            return false;
        case StepResult::CLOSED:
            BridgeMetrics::add(m_metrics.backpressureAborts);
            m_closed = true; // no feed reads until reports onSessionDown / onSessionUp
            return false;
        case StepResult::REFUSED:
            m_fatal = Fatal::OFFER_REFUSED;
            return false;
        case StepResult::ENCODER_FAILED:
            m_fatal = Fatal::ENCODER_OVERFLOW;
            return false;
    }
    return false;
}

StepResult BridgeDomain::flushStaging() noexcept
{
    return m_stager.flush(m_output, m_core.wire());
}

void BridgeDomain::dropStaging() noexcept
{
    const std::size_t n = m_stager.drop();
    if (n > 0)
    {
        BridgeMetrics::add(m_metrics.stagedDropped, n);
    }
}

StepResult BridgeDomain::Output::emit(const std::uint8_t *frame, std::size_t length, std::uint16_t moneyTemplate,
    const OfferedRecord *records, std::size_t n) noexcept
{
    BridgeDomain &d = m_d;
    if (d.m_ring.freeSlots() < n && !disabled(Rule::RING_UNBOUNDED) && !disabled(Rule::RING_FULL_AT_ZERO))
    {
        return StepResult::NO_ROOM;
    }
    switch (d.m_core.tryOffer(frame, length))
    {
        case OfferOutcome::OK:
            break;
        case OfferOutcome::RETRY:
            return StepResult::RETRY;
        case OfferOutcome::CLOSED:
            return StepResult::CLOSED;
        case OfferOutcome::REFUSED:
            return StepResult::REFUSED;
    }
    for (std::size_t i = 0; i < n; ++i)
    {
        RingEntry e;
        e.seq = records[i].seq;
        e.startPosition = records[i].startPosition;
        e.endPosition = records[i].endPosition;
        e.sourceIndex = records[i].source;
        e.moneyTemplate = moneyTemplate;
        e.recordingKeyIndex = records[i].keyIndex;
        e.digest = records[i].digest;
        d.m_ring.push(e);
        d.m_offeredTail = std::max(d.m_offeredTail, records[i].seq);
        if (d.m_storm.active && records[i].seq == d.m_storm.cursor + 1 && !disabled(Rule::STORM_TRIED_AT_SWITCH))
        {
            d.m_storm.tried |= 1u << records[i].source; // the source offered C' + 1: tried (2026-10-31)
        }
    }
    const FrameKind kind = frameKindOf(moneyTemplate);
    if (FrameKind::COUNT != kind)
    {
        BridgeMetrics::add(d.m_metrics.forwarded[static_cast<std::size_t>(kind)]);
        BridgeMetrics::add(d.m_metrics.forwardedRecords[static_cast<std::size_t>(kind)], n);
    }
    BridgeMetrics::set(d.m_metrics.lastOfferedSeq, d.m_offeredTail);
    d.m_lastForwardAt = d.m_now;
    if (d.m_ring.full())
    {
        BridgeMetrics::add(d.m_metrics.ringFullPauses);
        if (!d.m_query.wanted)
        {
            d.wantQueryNow(); // 6.2: an immediate query, so the report that pops comes at once
        }
    }
    return StepResult::OK;
}

void BridgeDomain::logVerdict(std::size_t source, const Verdict &v, std::int64_t at) noexcept
{
    VerdictEvent ev;
    ev.source = source;
    ev.e = 0 != at ? at : m_verdicts.e();
    ev.kind = v.kind;
    ev.bad = v.bad;
    ev.seq = v.seq;
    ev.epoch = v.epoch;
    ev.fault = v.fault;
    if (m_logSize == VERDICT_LOG)
    {
        m_logHead = (m_logHead + 1) % VERDICT_LOG; // the oldest event is overwritten (counted)
        --m_logSize;
        BridgeMetrics::add(m_metrics.verdictLogDropped);
    }
    m_log[(m_logHead + m_logSize) % VERDICT_LOG] = ev;
    ++m_logSize;
}

std::size_t BridgeDomain::drainVerdictEvents(VerdictEvent *out, std::size_t max) noexcept
{
    std::size_t n = 0;
    while (n < max && m_logSize > 0)
    {
        out[n++] = m_log[m_logHead];
        m_logHead = (m_logHead + 1) % VERDICT_LOG;
        --m_logSize;
    }
    return n;
}

void BridgeDomain::publish() noexcept
{
    const bool halted = State::HALTED == m_state || State::HALTING == m_state;
    (void)halted;
    BridgeMetrics::set(m_metrics.halted, m_halt.active ? 1 : 0); // A kept halt is a halt
    BridgeMetrics::set(m_metrics.haltReason, static_cast<std::int64_t>(m_halt.active ? m_halt.halt : BridgeHalt::NONE));
    BridgeMetrics::set(m_metrics.coreHaltReason, m_coreHaltRaw);
    BridgeMetrics::set(m_metrics.coreDiffering, m_differing);
    BridgeMetrics::set(m_metrics.coreCursor, m_C);
    BridgeMetrics::set(m_metrics.meEpoch, m_syncEpoch);
    BridgeMetrics::set(m_metrics.inflightRingDepth, static_cast<std::int64_t>(m_ring.size()));
    BridgeMetrics::set(m_metrics.stagedTrades, static_cast<std::int64_t>(m_stager.size()));
    BridgeMetrics::set(m_metrics.degraded, m_degraded);
    for (std::size_t i = 0; i < m_settings.sourceCount; ++i)
    {
        BridgeMetrics::set(m_metrics.sourceVerdicts[i], static_cast<std::int64_t>(m_verdicts.at(i).kind));
        BridgeMetrics::set(m_metrics.sourceUnusable[i], 0 != m_unusableAt[i] ? 1 : 0);
    }
}

BridgeView BridgeDomain::view() const noexcept
{
    BridgeView v;
    v.state = m_state;
    v.halt = m_halt.active ? m_halt.halt : BridgeHalt::NONE;
    v.coreMirror = m_coreHaltRaw <= static_cast<std::uint8_t>(HaltReason::CORE_BEHIND) ? static_cast<HaltReason>(m_coreHaltRaw) : HaltReason::NONE;
    v.syncEpoch = m_syncEpoch;
    v.cursor = m_C;
    v.last = m_last;
    v.expected = m_last + 1;
    v.attached = m_current;
    v.reportThisTerm = m_reportThisTerm;
    v.degraded = m_degraded;
    v.ringDepth = m_ring.size();
    v.staged = m_stager.size();
    v.lastForwardAt = m_lastForwardAt;
    v.fatal = m_fatal;
    v.lastReportAt = m_lastReportAt;
    v.consumedPosition = m_consumedPosition;
    v.syncCursor = m_syncCursor;
    v.haltDetail = !m_halt.active ? HaltDetail::NONE
        : m_halt.foreignHead     ? HaltDetail::FOREIGN_JOURNAL_HEAD
        : m_halt.entryDiffers    ? HaltDetail::CURSOR_ENTRY_DIFFERS
                                 : HaltDetail::NONE;
    v.archiveWaits = m_archiveWaits;
    return v;
}

// ------------------------------------------------------------------ the frame path (7.3)

void BridgeDomain::noteAccepted(const archive::JournalFrame &frame, Read &read) noexcept
{
    if (&read == &m_read)
    {
        m_consumedPosition = frame.endPosition; // (bit 8: a skip walk is progress)
        m_dwellRunning = false;
        m_progressAt = m_now;
        m_presentHolds = 0;
    }
    if (0 != m_unusableAt[frame.sourceIndex] && frame.peek.journalSeq >= m_unusableAt[frame.sourceIndex])
    {
        m_unusableAt[frame.sourceIndex] = 0; // it delivers past the record it lacked
        m_looks[frame.sourceIndex] = 0;
    }
    read.acceptedSinceAttach = true;
    read.admittedAny = true;
    m_strikes[frame.sourceIndex] = 0;
    if (0 != m_syncEpoch && frame.peek.meEpoch == m_syncEpoch)
    {
        read.ownEpochSeen = true;
    }
}

void BridgeDomain::noteForward(const archive::JournalFrame &frame) noexcept
{
    m_verdicts.clearDynamic();
    m_verdicts.atE(e());
    clearWait();
    m_degraded &= ~(ROW_BITS | bit(Degraded::NO_SOURCE_BEYOND_E));
    m_regressions.fill(0);
    m_lastForwardSource = frame.sourceIndex;
    m_scoutRound = 0;
    if (m_rescan && m_halt.active && frame.peek.journalSeq >= m_halt.e)
    {
        // 9.4 (b): the re-scan delivered e; the core applies the exactly-next entry while latched and reach-clears
        // its latch (4R: a GAP reach-clear with no other holder reopens the gate; SOURCE_SCHEMA keeps it)
        leaveHalt(true);
        m_state = State::STREAMING;
    }
}

SinkAction BridgeDomain::onFrame(const archive::JournalFrame &frame) noexcept
{
    // row 0
    if (Fatal::NONE != m_fatal || !feeding())
    {
        return defer(DeferReason::STATE);
    }
    if (m_closed)
    {
        return defer(DeferReason::CLOSED);
    }
    if (SourceCommandKind::NONE != m_command.kind || m_switchInFlight)
    {
        return defer(DeferReason::COMMAND);
    }
    if (scouting(frame.sourceIndex))
    {
        return scoutFrame(frame);
    }
    if (!m_read.attached || frame.sourceIndex != m_current)
    {
        return defer(DeferReason::SOURCE);
    }
    if (m_ring.full())
    {
        BridgeMetrics::add(m_metrics.ringFullPauses);
        if (!m_query.wanted)
        {
            wantQueryNow();
        }
        return defer(DeferReason::RING_FULL);
    }
    if (m_keysFull)
    {
        return defer(DeferReason::KEYTABLE_FULL);
    }
    const archive::Peek &p = frame.peek;
    const std::int64_t seq = p.journalSeq;
    // The follower admitted a frame of this read (decodable, whatever the domain decides on it below: a
    // skip, a hole, a foreign epoch); a later SCHEMA refusal on this read is a bad copy, never a foreign head
    m_read.admittedAny = true;

    // row 1: a foreign epoch makes the source unusable for this sync, even where it would be a skip
    if (0 != m_syncEpoch && p.meEpoch != m_syncEpoch && !disabled(Rule::EPOCH_CHECK_OFF))
    {
        if (!handleStep(flushStaging()))
        {
            return SinkAction::ABORT;
        }
        if (disabled(Rule::EPOCH_DIRECT_HALT))
        {
            enterHalting(BridgeHalt::EPOCH_MISMATCH, seq, p.meEpoch); // RED shape: the first foreign record halts
            return SinkAction::ABORT;
        }
        Verdict v;
        if (!m_read.ownEpochSeen && !disabled(Rule::STALE_PREFIX_FOREIGN))
        {
            // (amended 2026-10-31): a foreign frame before any frame of the bound epoch on this read is
            // a stale prefix (an unwiped older recording at the chain head), not a re-genesis: BAD, so the outcome is
            // SOURCE_SCHEMA (admin class), never the genesis-only EPOCH_MISMATCH
            v.kind = VerdictKind::BAD;
            v.bad = BadReason::STALE_EPOCH_PREFIX;
        }
        else
        {
            v.kind = VerdictKind::FOREIGN_EPOCH;
            v.bad = BadReason::FOREIGN_EPOCH;
            v.epoch = p.meEpoch;
        }
        v.seq = seq;
        setVerdict(m_current, v);
        rotate();
        return SinkAction::ABORT;
    }

    // row 2: SKIP (the follower records the skip proof itself when seq <= C)
    if (seq <= m_last && !disabled(Rule::SKIP_OFF))
    {
        if (disabled(Rule::TERMINAL_INCLUSIVE) && archive::TEMPLATE_TERMINAL == p.templateId && seq == m_last)
        {
            // RED shape: the Java bridge's inclusive terminal boundary re-offers the 63 at the cursor
            const std::size_t n = m_encoder.encodeRecord(frame.bytes, frame.length, m_frame, sizeof(m_frame), m_core.wire());
            if (n > 0)
            {
                (void)m_core.tryOffer(m_frame, n);
            }
        }
        if (p.templateId >= 1 && p.templateId <= SKIP_KIND_LABELS)
        {
            BridgeMetrics::add(m_metrics.skipped[p.templateId - 1]);
        }
        notePassed(frame);
        noteAccepted(frame, m_read);
        if (seq == m_compareAt && !disabled(Rule::CURSOR_CHECK_LATE))
        {
            (void)cursorEntry(frame.sourceIndex); // another history is found in a quiet market too
        }
        return SinkAction::CONTINUE;
    }

    // row 3: only a 68 FRESH can bind; a well-formed seq 1 of any other kind would latch the core genesis-only
    if (seq == m_last + 1 && 0 == m_last && archive::TEMPLATE_CONFIG != p.templateId && !disabled(Rule::HEAD_RULE_OFF))
    {
        if (!handleStep(flushStaging()))
        {
            return SinkAction::ABORT;
        }
        Verdict v;
        v.kind = VerdictKind::BAD;
        v.bad = BadReason::HEAD_NOT_CONFIG;
        v.provesE = true; // it is e
        v.seq = seq;
        setVerdict(m_current, v);
        rotate();
        return SinkAction::ABORT;
    }

    // row 4: FORWARD (exactly last + 1, nothing else)
    const bool forward = disabled(Rule::FORWARD_GREATER) ? seq > m_last
        : (seq == m_last + 1 || (disabled(Rule::SKIP_OFF) && seq <= m_last));
    if (forward)
    {
        const CursorEntry entry = seq == m_last + 1 ? cursorEntry(frame.sourceIndex) : CursorEntry::AGREES;
        if (CursorEntry::OPEN == entry)
        {
            m_presentHolds = seq;
            return defer(DeferReason::CURSOR_ENTRY);
        }
        if (CursorEntry::DIFFERS == entry)
        {
            if (!handleStep(flushStaging()))
            {
                return SinkAction::ABORT;
            }
            setVerdict(m_current, otherHistory());
            rotate();
            return SinkAction::ABORT;
        }
        const SinkAction action = forwardFrame(frame);
        if (seq > m_last)
        {
            m_presentHolds = seq; // the source has it, the offer did not go out: no scout may take over
        }
        return action;
    }

    // row 5: a hole at e = last + 1, never a forward
    if (!handleStep(flushStaging()))
    {
        return SinkAction::ABORT;
    }
    const bool memoFree = disabled(Rule::HOLE_VERIFY_OFF) ? true : frame.readWasMemoFree;
    if (HoleDecision::VERIFY_FROM_CHAIN_START == m_memo.onHole(frame.sourceIndex, e(), memoFree))
    {
        BridgeMetrics::add(m_metrics.holeVerifications);
        requestReattach();
        return SinkAction::ABORT;
    }
    Verdict v;
    v.kind = VerdictKind::HOLED;
    v.seq = seq;
    setVerdict(m_current, v);
    rotate();
    return SinkAction::ABORT;
}

// The forward of row 4, for a frame of m_current that passed rows 1-3. ABORT with `last` unmoved: nothing happened.
SinkAction BridgeDomain::forwardFrame(const archive::JournalFrame &frame) noexcept
{
    const archive::Peek &p = frame.peek;
    const std::int64_t seq = p.journalSeq;
    std::uint32_t keyIndex = 0;
    if (!m_keys.intern(frame.sourceIndex, frame.key, keyIndex))
    {
        if (!handleStep(flushStaging()))
        {
            return SinkAction::ABORT;
        }
        m_keysFull = true; // cleared by the report that empties the ring (6.2)
        BridgeMetrics::add(m_metrics.ringFullPauses);
        if (!m_query.wanted)
        {
            wantQueryNow();
        }
        return defer(DeferReason::KEYTABLE_FULL);
    }
    OfferedRecord meta;
    meta.seq = seq;
    meta.startPosition = frame.startPosition;
    meta.endPosition = frame.endPosition;
    meta.source = static_cast<std::uint16_t>(frame.sourceIndex);
    meta.keyIndex = keyIndex;
    meta.digest = contentDigest(frame.bytes, frame.length);
    const ForwardResult r = m_stager.forward(frame.bytes, frame.length, p.templateId, meta, m_output, m_core.wire());
    if (!handleStep(r.step))
    {
        return SinkAction::ABORT; // back-pressure: nothing advanced, the frame is redelivered
    }
    if (seq > m_last)
    {
        m_last = seq;
        noteForwarded(frame, meta.digest);
    }
    if (0 == m_syncEpoch && !disabled(Rule::ADOPT_OFF))
    {
        m_syncEpoch = p.meEpoch; // an unbound sync adopts the epoch of its seq 1
    }
    noteForward(frame);
    (void)handleStep(r.flush); // a back-pressured cap flush keeps the 64; tick retries it
    noteAccepted(frame, m_read);
    return SinkAction::CONTINUE;
}

RefusalAction BridgeDomain::onRefused(const archive::RefusedFrame &frame) noexcept
{
    if (Fatal::NONE != m_fatal || !feeding())
    {
        return RefusalAction::CLOSE_REPLAY;
    }
    if (disabled(Rule::REFUSAL_IGNORED))
    {
        return RefusalAction::SKIP_AND_CONTINUE; // RED shape: skipped like the Java T5
    }
    if (scouting(frame.sourceIndex))
    {
        return scoutRefused(frame);
    }
    (void)handleStep(flushStaging()); // retried in tick if back-pressured; the switch waits for it
    if (frame.sourceIndex == m_current && !m_switchInFlight)
    {
        // a refused frame on a read that resumed from the memo is verified like a hole (8.6): a memo-free read may
        // reach a valid e in an earlier recording without crossing the refused copy (13.10 (c)); once per (source, e)
        if (!m_read.memoFree && m_refusalVerifiedAt[m_current] != e() && !disabled(Rule::REFUSAL_VERIFY_OFF))
        {
            m_refusalVerifiedAt[m_current] = e();
            m_memo.invalidate(m_current, archive::MemoReason::HOLE_VERIFY);
            BridgeMetrics::add(m_metrics.refusalVerifications);
            requestReattach();
            return RefusalAction::CLOSE_REPLAY;
        }
        if (archive::Refusal::SCHEMA == frame.reason && !m_read.admittedAny && m_read.memoFree && frame.readWasMemoFree &&
            !disabled(Rule::FOREIGN_HEAD_WALKS))
        {
            // The first frame of a memo-free read from the chain start is refused SCHEMA: a journal
            // of another schema left in place (a v0.5.0-beta ME archive); FRAGMENTED, LENGTH, HEAD, BLOCK and
            // FRAME_LENGTH can be a torn frame on one source
            m_foreignSchema = schemaIdOf(frame);
            Verdict v;
            v.kind = VerdictKind::BAD;
            v.bad = BadReason::FOREIGN_JOURNAL_HEAD;
            v.seq = 0;
            setVerdict(m_current, v);
            rotate();
            return RefusalAction::CLOSE_REPLAY;
        }
        Verdict v;
        v.kind = VerdictKind::BAD;
        v.bad = badFor(frame.reason);
        v.seq = frame.hasPeek ? frame.peek.journalSeq : 0;
        v.provesE = provesE(frame);
        setVerdict(m_current, v);
        rotate();
    }
    return RefusalAction::CLOSE_REPLAY;
}

void BridgeDomain::onPollDone(int fragments, TimePoint now) noexcept
{
    m_now = now;
    if (0 == fragments && m_lastLimit > 0 && !m_stager.empty() && feeding() && !disabled(Rule::IDLE_FLUSH_OFF))
    {
        (void)handleStep(flushStaging()); // the empty-poll flush
    }
}

SourceCommand BridgeDomain::takeSourceCommand() noexcept
{
    if (SourceCommandKind::NONE == m_command.kind)
    {
        return {};
    }
    if (!m_stager.empty() && !disabled(Rule::PRE_SWITCH_FLUSH_OFF))
    {
        return {}; // held until staging is empty; tick flushes
    }
    const SourceCommand cmd = m_command;
    m_command = {};
    if (SourceCommandKind::SWITCH == cmd.kind)
    {
        if (cmd.index == m_current && !m_switchInFlight)
        {
            return {};
        }
        m_switchInFlight = true;
        m_switchTarget = cmd.index;
        m_read.attached = false;
        m_sourceSince = m_now;
    }
    else
    {
        m_read.acceptedSinceAttach = false;
        m_read.attached = false; // frames resume at the new onAttached
    }
    m_read.resumePending = true;
    m_dwellRunning = false;
    return cmd;
}

// ------------------------------------------------------------------ observer (8.5)

void BridgeDomain::switchDone(std::size_t source) noexcept
{
    m_switchInFlight = false;
    m_current = source;
    m_read = Read{};
    m_progressAt = m_now;
    m_presentHolds = 0;
    m_sourceSince = m_now;
    m_dwellRunning = false;
}

void BridgeDomain::beginRead(Read &read, const archive::AttachInfo &info) noexcept
{
    read.attached = true;
    read.live = true;
    read.exhausted = false;
    if (read.resumePending)
    {
        if (info.source < m_settings.sourceCount)
        {
            forgetPassed(info.source, 0);
        }
        read.acceptedSinceAttach = false; // a read from a resume point; going on in the next recording keeps the flag
        read.admittedAny = false;         // Per read, as acceptedSinceAttach
        read.resumePending = false;
        read.ownEpochSeen = info.fromProof || !info.memoFree; // a memo resume (proof meEpoch == E) implies own-epoch frames
        read.memoFree = info.memoFree;
    }
    else if (info.source < m_settings.sourceCount && info.recording.name.named())
    {
        EntryCopy &passed = m_passed[info.source];
        if (info.recording.name.start <= passed.last.seq && !(info.recording.key == passed.last.key))
        {
            passed.last.seq = 0; // the read goes on in a recording that writes that record anew
        }
        if (info.recording.name.start <= passed.id.seq && !(info.recording.key == passed.id.key))
        {
            passed.id.seq = 0;
        }
    }
    // A new genesis takes back every older recording, so none of the bound epoch is read: its name still says that this
    // is the same member under another genesis, not a foreign journal.
    if (info.source < m_settings.sourceCount && 0 != m_syncEpoch && !disabled(Rule::OLD_GENESIS_NOT_SEEN))
    {
        for (const archive::Recording &r : m_memo.chain(info.source))
        {
            read.ownEpochSeen = read.ownEpochSeen || (r.name.named() && r.name.genesis == m_syncEpoch);
        }
    }
    read.attachMemoFree = info.memoFree;
    read.key = info.recording.key;
    if (info.source < m_settings.sourceCount && VerdictKind::REFUSED_STATIC == m_verdicts.at(info.source).kind)
    {
        m_verdicts.clearSource(info.source); // the source attached again: its static refusal is over
    }
}

void BridgeDomain::onAttached(const archive::AttachInfo &info) noexcept
{
    if (scouting(info.source))
    {
        beginRead(m_scout.read, info);
        m_scout.movedAt = m_now;
        m_scout.heldSeq = 0;
        return;
    }
    if (m_switchInFlight && info.source == m_switchTarget)
    {
        switchDone(info.source);
    }
    if (info.source != m_current && !disabled(Rule::STRAY_ATTACH_FOLLOWED))
    {
        return; // a scout closed in this same step: its source is still attached until the command is executed
    }
    m_current = info.source;
    m_consumedPosition = info.from;
    beginRead(m_read, info);
    m_presentHolds = 0; // it is read again: a record it had before counts when it delivers it again
    m_sourceSince = m_now;
    m_dwellRunning = false;
    if (info.memoFree && !m_awaitSync && !m_switchInFlight && SourceCommandKind::NONE == m_command.kind &&
        m_memo.coldStartMoved(m_current, info.recording.key) && !disabled(Rule::EARLY_ATTACH_KEPT))
    {
        requestReattach(); // asked for before the cursor was known: the read starts at the cursor's recording
    }
}

void BridgeDomain::onRecordingEnded(std::size_t, const archive::Recording &) noexcept
{
    BridgeMetrics::add(m_metrics.recordingsEnded);
}

void BridgeDomain::onChainEmpty(std::size_t source) noexcept
{
    if (scouting(source))
    {
        m_scout.read.exhausted = true;
        return;
    }
    if (m_switchInFlight && source == m_switchTarget)
    {
        switchDone(source);
    }
    if (source == m_current)
    {
        m_read.exhausted = true;
    }
}

void BridgeDomain::onChainExhausted(std::size_t source) noexcept
{
    onChainEmpty(source);
}

void BridgeDomain::onArchiveWait(std::size_t source, archive::ArchiveWait wait, const archive::RecordingKey &) noexcept
{
    if (source < m_settings.sourceCount)
    {
        m_archiveWaits[source] = wait;
    }
}

void BridgeDomain::onSourceRefused(std::size_t source, const archive::Recording &) noexcept
{
    if (m_switchInFlight && source == m_switchTarget)
    {
        switchDone(source);
    }
    if (source >= m_settings.sourceCount)
    {
        return;
    }
    Verdict v;
    v.kind = VerdictKind::REFUSED_STATIC;
    if (scouting(source))
    {
        scoutVerdict(v);
        return;
    }
    setVerdict(source, v);
    if (source == m_current)
    {
        m_read.attached = false;
        rotate();
    }
}

void BridgeDomain::onFault(const archive::SourceFault &fault) noexcept
{
    if (Fatal::NONE != m_fatal || fault.source >= m_settings.sourceCount)
    {
        return;
    }
    const std::size_t s = fault.source;
    if (scouting(s))
    {
        m_scout.read.live = false;
        m_scout.read.attached = false;
        m_scout.read.resumePending = true;
        m_scout.heldSeq = 0;
        Verdict v;
        if (feeding() && faultVerdict(fault, m_scout.read, v))
        {
            scoutVerdict(v);
        }
        return;
    }
    if (m_switchInFlight && s == m_switchTarget)
    {
        switchDone(s);
    }
    if (s == m_current)
    {
        m_read.live = false;
        m_read.attached = false;
        m_read.resumePending = true; // the follower backs off and resumes from the memo
        m_presentHolds = 0;
    }
    if (!feeding() || s != m_current)
    {
        return;
    }
    Verdict v;
    if (faultVerdict(fault, m_read, v))
    {
        setVerdict(s, v);
        rotate();
    }
}

// The verdict a fault of a running read is worth, if any (transient ones count strikes first).
bool BridgeDomain::faultVerdict(const archive::SourceFault &fault, const Read &read, Verdict &v) noexcept
{
    const std::size_t s = fault.source;
    auto unreachable = [&]() {
        v.kind = VerdictKind::UNREACHABLE;
        v.fault = fault.kind;
        m_strikes[s] = 0;
        return true;
    };
    switch (fault.kind)
    {
        case FaultKind::NONE:
        case FaultKind::FATAL:          // the conductor is exiting the process
        case FaultKind::SCHEMA_REFUSED: // the verdict came from onRefused
            return false;
        case FaultKind::CONNECT_FAILED:
        case FaultKind::LIST_FAILED:
        case FaultKind::ARCHIVE_GONE:
        case FaultKind::NEVER_CONNECTED:
        case FaultKind::ARCHIVE_ERROR:
            return unreachable();
        case FaultKind::MALFORMED_EXTENT:
            if (disabled(Rule::MALFORMED_AS_UNREACHABLE))
            {
                return unreachable();
            }
            v.kind = VerdictKind::BAD;
            v.bad = BadReason::MALFORMED_EXTENT;
            return true;
        case FaultKind::POSITION_REJECTED:
        case FaultKind::RESUME_BELT:
            if (!disabled(Rule::MEMO_FAULT_STRIKES))
            {
                return false; // Invalidated the memo and re-reads memo-free; not a strike
            }
            [[fallthrough]];
        case FaultKind::REPLAY_STORAGE:
        case FaultKind::REPLAY_ENDPOINT_UNRESOLVED:
        case FaultKind::REPLAY_OPEN:
        case FaultKind::EARLY_EOF:
        case FaultKind::IMAGE_LOST:
        case FaultKind::STALL:
        case FaultKind::STALL_AFTER_STOP:
        case FaultKind::STALL_BOUNDED_STUCK:
            if (++m_strikes[s] >= m_settings.transientStrikes && !disabled(Rule::STRIKES_OFF))
            {
                return unreachable();
            }
            return false;
        case FaultKind::SEQ_REGRESSION_IN_RECORDING:
            if (read.attachMemoFree && ++m_regressions[s] >= 2 && !disabled(Rule::S6_OFF))
            {
                v.kind = VerdictKind::BAD;
                v.bad = BadReason::SEQ_REGRESSION;
                return true;
            }
            return false;
    }
    return false;
}

// ------------------------------------------------------------------ failover (8.1-8.4)

void BridgeDomain::setVerdict(std::size_t source, Verdict v) noexcept
{
    m_verdicts.atE(e());
    if (m_verdicts.set(source, v, m_now))
    {
        if (VerdictKind::BAD == v.kind || VerdictKind::FOREIGN_EPOCH == v.kind)
        {
            BridgeMetrics::add(m_metrics.sourceBad[static_cast<std::size_t>(v.bad)]);
        }
        logVerdict(source, m_verdicts.at(source));
        noteUnusable(source, v);
    }
    publish();
}

void BridgeDomain::requestSwitch(std::size_t index, bool failover) noexcept
{
    if (index == m_current && !m_switchInFlight)
    {
        return;
    }
    closeScout();
    m_command.kind = SourceCommandKind::SWITCH;
    m_command.index = index;
    BridgeMetrics::add(failover ? m_metrics.sourceFailovers : m_metrics.sourceParks);
    if (!m_stager.empty())
    {
        (void)handleStep(flushStaging()); // the command is held until staging is empty
    }
}

void BridgeDomain::requestReattach() noexcept
{
    if (SourceCommandKind::SWITCH == m_command.kind)
    {
        return; // the switch attaches fresh from the memo anyway
    }
    m_command.kind = SourceCommandKind::REATTACH;
    m_command.index = m_current;
    if (!m_stager.empty())
    {
        (void)handleStep(flushStaging());
    }
}

void BridgeDomain::clearWait() noexcept
{
    m_waitRow = DecisionRow::UNDECIDED;
    m_confirming = false;
    m_degraded &= ~ROW_BITS;
}

void BridgeDomain::rotate() noexcept
{
    if (!feeding() || SourceCommandKind::SWITCH == m_command.kind || m_switchInFlight)
    {
        return; // a rotation is under way (or the bridge is not streaming)
    }
    if (disabled(Rule::ROTATION_OFF))
    {
        // RED shape: halt on the first verdict
        const Verdict &v = m_verdicts.at(m_current);
        if (VerdictKind::HOLED == v.kind)
        {
            enterHalting(BridgeHalt::GAP, v.seq, 0);
        }
        else if (VerdictKind::FOREIGN_EPOCH == v.kind)
        {
            enterHalting(BridgeHalt::EPOCH_MISMATCH, v.seq, v.epoch);
        }
        else if (VerdictKind::BAD == v.kind)
        {
            enterHalting(BridgeHalt::SOURCE_SCHEMA, e(), 0);
        }
        return;
    }
    if (lanePastLast() && !disabled(Rule::ROTATE_PAST_CURSOR))
    {
        fence(FenceTrigger::LANE_AHEAD, false); // Another lane is past last: a sync from C'
        return;
    }
    if (!silenceDecides() && VerdictKind::BEHIND == m_verdicts.at(m_current).kind && !disabled(Rule::SILENCE_IS_PROOF))
    {
        runDecision(); // a healthy source is never left to look elsewhere: the scout judges the others
        return;
    }
    if (m_scout.open && m_scout.read.attached && VerdictKind::UNKNOWN == m_verdicts.at(m_scout.source).kind)
    {
        takeOver(); // the followed source is unusable and the scout's is attached and good: no detour, no dark time
        BridgeMetrics::add(m_metrics.sourceFailovers);
        return;
    }
    const std::size_t n = m_settings.sourceCount;
    const bool probe = m_stormProbe && m_storm.active && m_last <= m_storm.cursor;
    for (std::size_t k = 1; k < n; ++k)
    {
        const std::size_t i = (m_current + k) % n;
        if (probe && 0 != (m_storm.tried & (1u << i)))
        {
            continue; // a CORE_REFUSED retry reads only the sources that never offered C' + 1
        }
        if (VerdictKind::UNKNOWN == m_verdicts.at(i).kind)
        {
            requestSwitch(i, true);
            return;
        }
    }
    if (probe)
    {
        enterCoreRefused(m_storm.cursor + 1); // no untried source can deliver C' + 1 now: park again, nothing re-offered
        return;
    }
    runDecision();
}

void BridgeDomain::runDecision() noexcept
{
    const bool graceExpired = m_verdicts.hasFirst() && m_now - m_verdicts.firstAt() >= m_settings.holeGrace;
    const Decision d = decide(m_verdicts, graceExpired, m_lastForwardSource);
    switch (d.row)
    {
        case DecisionRow::UNDECIDED:
            return;
        case DecisionRow::NO_REACHABLE:
            m_waitRow = d.row;
            m_degraded |= bit(Degraded::NO_REACHABLE_SOURCE);
            if (NO_SOURCE != d.target && d.target != m_current)
            {
                requestSwitch(d.target, false);
            }
            publish();
            return;
        case DecisionRow::ALL_BEHIND:
            if (DecisionRow::ALL_BEHIND != m_waitRow)
            {
                m_behindRescanAt = m_now + m_settings.behindRescan;
            }
            m_waitRow = d.row;
            m_degraded &= ~ROW_BITS;
            if (lanePastLast())
            {
                m_degraded |= bit(Degraded::NO_SOURCE_BEYOND_E);
            }
            if (disabled(Rule::BEHIND_RESCAN_OFF))
            {
                // RED shape: no rescan bound: every source is re-derived at the next dwell (a rotation every 10 s)
                m_verdicts.clearDynamic();
                m_waitRow = DecisionRow::UNDECIDED;
                return;
            }
            if (NO_SOURCE != d.target && d.target != m_current)
            {
                requestSwitch(d.target, false);
            }
            publish();
            return;
        case DecisionRow::HOLE_GRACE:
            m_waitRow = d.row;
            m_degraded |= bit(Degraded::HOLE_WITH_LAGGING_SOURCE);
            if (NO_SOURCE != d.target && d.target != m_current && VerdictKind::BEHIND != m_verdicts.at(m_current).kind)
            {
                requestSwitch(d.target, false);
            }
            publish();
            return;
        case DecisionRow::GAP:
        case DecisionRow::EPOCH:
        case DecisionRow::SCHEMA:
            confirmThenHalt(d);
            return;
    }
}

void BridgeDomain::expireVerdicts() noexcept
{
    bool expired = false;
    for (std::size_t i = 0; i < m_settings.sourceCount; ++i)
    {
        const Verdict &v = m_verdicts.at(i);
        if (VerdictKind::UNREACHABLE == v.kind && m_now - v.since >= m_settings.unreachableRetry)
        {
            m_verdicts.clearSource(i); // a returning source is tried again
            expired = true;
        }
    }
    if (expired && DecisionRow::UNDECIDED != m_waitRow && !m_confirming)
    {
        rotate();
    }
}

void BridgeDomain::behindDwell() noexcept
{
    if (disabled(Rule::BEHIND_OFF))
    {
        return;
    }
    const bool paused = m_lastLimit <= 0 || SourceCommandKind::NONE != m_command.kind || m_switchInFlight;
    const bool live = (m_read.attached && m_read.live) || m_read.exhausted;
    const bool backlogZero = m_read.exhausted || m_archive.sourceBacklogBytes[m_current].load(std::memory_order_relaxed) <= 0;
    const TimePoint earliest = m_sourceSince +
        (disabled(Rule::DWELL_FROM_ATTACH) ? std::chrono::milliseconds(0) : m_settings.probeInterval);
    if (paused || !live || !backlogZero || !m_stager.empty() || m_now < earliest ||
        VerdictKind::UNKNOWN != m_verdicts.at(m_current).kind)
    {
        m_dwellRunning = false;
        return;
    }
    if (!m_dwellRunning)
    {
        m_dwellRunning = true;
        m_dwellStart = m_now;
        return;
    }
    if (m_now - m_dwellStart >= m_settings.behindDwell)
    {
        if (!silenceDecides() && !(recordKnownToExist() && othersJudged()) && !disabled(Rule::SILENCE_IS_PROOF))
        {
            return; // a quiet source, nothing says a record is missing: it stays, and the dwell stays expired
        }
        m_dwellRunning = false;
        Verdict v;
        v.kind = VerdictKind::BEHIND;
        setVerdict(m_current, v);
        rotate();
    }
}

// ------------------------------------------------------------------ the halt machine

void BridgeDomain::confirmThenHalt(const Decision &d) noexcept
{
    if (disabled(Rule::HALT_CONFIRM_OFF))
    {
        enterHalting(DecisionRow::GAP == d.row ? BridgeHalt::GAP
                : DecisionRow::EPOCH == d.row ? BridgeHalt::EPOCH_MISMATCH : BridgeHalt::SOURCE_SCHEMA,
            d.seen, d.epochSeen);
        return;
    }
    // Confirm before halting: another lane may have delivered e meanwhile. Review BLOCKER-1: one query
    // per (row, e): while that confirmation is outstanding a re-derived decision keeps it (and its correlation id);
    // only a changed decision asks again
    if (m_confirming && d.row == m_confirmDecision.row && e() == m_confirmE && !disabled(Rule::CONFIRM_REQUERY))
    {
        m_confirmDecision = d;
        return;
    }
    m_waitRow = d.row;
    m_confirming = true;
    m_confirmDecision = d;
    m_confirmE = e();
    wantQueryNow();
}

void BridgeDomain::enterHalting(BridgeHalt halt, std::int64_t seen, std::int64_t foreignEpoch) noexcept
{
    clearWait();
    m_command = {};
    if (m_rescan && m_halt.active)
    {
        const bool sameDifference = m_halt.entryDiffers && BridgeHalt::SOURCE_SCHEMA == halt &&
            !disabled(Rule::OTHER_HISTORY_HALTS_AGAIN); // the core has moved on with another bridge, and is halted for its own reasons
        if ((halt == m_halt.halt && e() == m_halt.e) || sameDifference)
        {
            // 9.4 (b): the re-scan ended in the same verdict at the same e: back to HALTED, no new FeedHalt
            m_rescan = false;
            m_halt.foreignHead = BridgeHalt::SOURCE_SCHEMA == halt && foreignHeadEverywhere(); // This re-scan's verdicts
            m_halt.entryDiffers = sameDifference || otherHistorySeen();
            if (m_halt.foreignHead)
            {
                m_halt.foreignSchema = m_foreignSchema;
            }
            m_state = State::HALTED;
            m_nextRescanAt = m_now + m_settings.haltRescan;
            m_nextPeriodicAt = m_now + m_settings.reportIntervalHalted;
            publish();
            return;
        }
    }
    m_rescan = false;
    HaltRecord h;
    h.active = true;
    h.halt = halt;
    h.e = e();
    h.seen = seen;
    h.foreignEpoch = foreignEpoch;
    h.syncEpoch = m_syncEpoch;
    h.wire = feedHaltFor(halt, h.e, seen, m_syncEpoch, foreignEpoch);
    h.correlationId = nextCorrelation();
    h.needOffer = true;
    // Every source refused the first frame of its read (SCHEMA): the wire fields are unchanged (9.2),
    // the halt is sticky (no report exit) and /health names it
    h.foreignHead = BridgeHalt::SOURCE_SCHEMA == halt && foreignHeadEverywhere();
    h.entryDiffers = BridgeHalt::SOURCE_SCHEMA == halt && otherHistorySeen();
    h.foreignSchema = h.foreignHead ? m_foreignSchema : -1;
    m_halt = h;
    m_haltingSince = m_now;
    m_state = State::HALTING;
    publish();
    driveHalting();
}

void BridgeDomain::driveHalting() noexcept
{
    if (State::HALTING != m_state || Fatal::NONE != m_fatal)
    {
        return;
    }
    if (!disabled(Rule::HALT_FLUSH_OFF))
    {
        if (!handleStep(flushStaging())) // H2: the pre-halt trades go first (retried on back-pressure)
        {
            return;
        }
    }
    if (disabled(Rule::FEEDHALT_PROMPT) && m_now - m_haltingSince < std::chrono::milliseconds(5'000))
    {
        return; // ct_bridge_tc_slowhalt (a timing device): the FeedHalt 5 s after the confirming report
    }
    offerFeedHalt();
    if (m_halt.offeredOnce)
    {
        m_state = State::HALTED;
        m_nextPeriodicAt = m_now + m_settings.reportIntervalHalted;
        m_nextRescanAt = m_now + m_settings.haltRescan;
        publish();
    }
}

void BridgeDomain::offerFeedHalt() noexcept
{
    if (!m_halt.sendsFeedHalt())
    {
        return;
    }
    const FeedHaltFields &f = m_halt.wire;
    const std::size_t n = m_encoder.encodeFeedHalt(m_halt.correlationId, f.reason, f.meEpochSeen, f.expected, f.seen,
        m_settings.identity, m_frame, sizeof(m_frame), m_core.wire());
    if (0 == n)
    {
        m_fatal = Fatal::ENCODER_OVERFLOW;
        return;
    }
    const OfferOutcome o = m_core.tryOffer(m_frame, n);
    if (OfferOutcome::OK != o)
    {
        (void)handleStep(OfferOutcome::RETRY == o ? StepResult::RETRY
                : OfferOutcome::CLOSED == o ? StepResult::CLOSED : StepResult::REFUSED);
        return;
    }
    BridgeMetrics::add(m_metrics.feedHaltsSent[static_cast<std::size_t>(f.reason)]);
    m_halt.offeredOnce = true;
    m_halt.needOffer = false;
    m_halt.nextOfferAt = m_now + m_settings.feedHaltResend;
}

void BridgeDomain::enterCoreRefused(std::int64_t refusedSeq) noexcept
{
    clearWait();
    m_command = {};
    dropStaging();
    HaltRecord h;
    h.active = true;
    h.halt = BridgeHalt::CORE_REFUSED;
    h.e = refusedSeq;
    h.syncEpoch = m_syncEpoch;
    h.acked = true; // CORE_REFUSED sends no FeedHalt: the core already latched
    h.offeredOnce = true;
    m_halt = h;
    m_rescan = false;
    m_stormProbe = false;
    m_state = State::HALTED;
    m_nextPeriodicAt = m_now + m_settings.reportIntervalHalted;
    m_nextRescanAt = m_now + m_settings.haltRescan;
    BridgeMetrics::add(m_metrics.coreRefused);
    publish();
}

// What the core reports leaves nothing to offer: no entry, no FeedHalt, no re-scan. CORE_BEHIND: it lost a part of its own
// log, and its cursor is not the one this bridge streamed to. CORE_COMPARES_NOTHING: see nothingToCompare. The bridge stays
// up and halted and re-reads the core's state at the halted interval; only a report with another state ends the hold
// (onReport).
void BridgeDomain::hold(BridgeHalt halt, std::int64_t cursor, std::int64_t epoch) noexcept
{
    m_rescan = false;
    m_rescanPending = false;
    m_stormRetryPending = false;
    m_refusalFenceSinceSync = false;
    if (m_halt.active && halt == m_halt.halt)
    {
        acceptReport(cursor, epoch);
        m_syncCursor = cursor;
        m_syncEpoch = epoch;
        m_last = cursor;
        m_offeredTail = cursor;
        m_halt.e = cursor + 1;
        m_halt.syncEpoch = epoch;
    }
    else
    {
        m_halt = HaltRecord{}; // a halt of this bridge gives way: its FeedHalt must not be offered again
        beginNormalSync(cursor, epoch);
        clearWait();
        m_command = {};
        m_storm = StormRecord{};
        m_stormProbe = false;
        m_halt.active = true;
        m_halt.halt = halt;
        m_halt.e = cursor + 1;
        m_halt.syncEpoch = epoch;
        m_halt.correlationId = nextCorrelation(); // never sent: it tells this halt from the one before it
        m_halt.offeredOnce = true;
        m_halt.acked = true;
    }
    m_state = State::HALTED;
    m_nextPeriodicAt = m_now + m_settings.reportIntervalHalted;
}

// The core has applied records and knows none that a copy could be compared with. An unchanged count of differing records
// says nothing then, and no journal can be shown to be the core's: a person has to look at it.
bool BridgeDomain::nothingToCompare(std::int64_t cursor) const noexcept
{
    return cursor > 0 && 0 == m_comparable && !disabled(Rule::NOTHING_TO_COMPARE_AGREES);
}

void BridgeDomain::syncOrHold(std::int64_t cursor, std::int64_t epoch) noexcept
{
    if (nothingToCompare(cursor))
    {
        hold(BridgeHalt::CORE_COMPARES_NOTHING, cursor, epoch);
        return;
    }
    beginNormalSync(cursor, epoch);
}

void BridgeDomain::keepHalt() noexcept
{
    // a fence or a session loss while HALTING or HALTED: the halt is kept (H1); the resumption rule decides
    m_rescan = false;
    m_rescanPending = false;
    m_stormRetryPending = false;
    if (m_halt.sendsFeedHalt())
    {
        m_halt.needOffer = true;
        m_halt.acked = false;
    }
}

void BridgeDomain::leaveHalt(bool recovered) noexcept
{
    if (recovered && m_halt.active)
    {
        BridgeMetrics::add(m_metrics.haltRecovered[static_cast<std::size_t>(m_halt.halt)]);
    }
    m_halt = HaltRecord{};
    m_rescan = false;
    m_rescanPending = false;
}

// ------------------------------------------------------------------ re-list while halted

bool BridgeDomain::rescanReason() const noexcept
{
    if (m_halt.entryDiffers)
    {
        return !coreShowsDifference() && !disabled(Rule::OTHER_HISTORY_FOR_EVER);
    }
    switch (m_halt.halt)
    {
        case BridgeHalt::GAP: return true;
        case BridgeHalt::SOURCE_SCHEMA: return !disabled(Rule::SCHEMA_RESCAN_OFF); // R0
        case BridgeHalt::EPOCH_MISMATCH: return disabled(Rule::RELIST_ON_EPOCH_HALT); // never (RED shape: re-scans)
        case BridgeHalt::CORE_REFUSED: // the storm retry has its own cadence (9.6)
        case BridgeHalt::CORE_BEHIND:  // only the core's report ends it
        case BridgeHalt::CORE_COMPARES_NOTHING:
        case BridgeHalt::NONE: return false;
    }
    return false;
}

bool BridgeDomain::foreignHeadEverywhere() const noexcept
{
    for (std::size_t i = 0; i < m_settings.sourceCount; ++i)
    {
        const Verdict &v = m_verdicts.at(i);
        if (VerdictKind::BAD != v.kind || BadReason::FOREIGN_JOURNAL_HEAD != v.bad)
        {
            return false;
        }
    }
    return true;
}

bool BridgeDomain::otherHistorySeen() const noexcept
{
    for (std::size_t i = 0; i < m_settings.sourceCount; ++i)
    {
        const Verdict &v = m_verdicts.at(i);
        if (VerdictKind::BAD == v.kind && BadReason::OTHER_HISTORY == v.bad)
        {
            return true;
        }
    }
    return false;
}

bool BridgeDomain::haltExitReached(std::int64_t cursor) const noexcept
{
    if (m_halt.foreignHead)
    {
        // A report never ends a foreign-head halt (the re-scan's exit (a) BDM:1641, the resumption rule's
        // and the halted report's exit); only a re-scan that reads a source whose head is readable does (noteForward)
        return false;
    }
    if (m_halt.entryDiffers)
    {
        return false; // another bridge feeds the core: that says nothing about the journal this one reads
    }
    switch (m_halt.halt)
    {
        case BridgeHalt::GAP:
            return !disabled(Rule::GAP_AUTO_RESUME_OFF) && cursor >= m_halt.seen - 1;
        case BridgeHalt::SOURCE_SCHEMA:
        case BridgeHalt::CORE_REFUSED:
            return !disabled(Rule::SCHEMA_PARK_FOREVER) && cursor >= m_halt.e;
        case BridgeHalt::EPOCH_MISMATCH:
        case BridgeHalt::CORE_BEHIND: // no cursor ends it: onReport does, when the core reports another state
        case BridgeHalt::CORE_COMPARES_NOTHING:
        case BridgeHalt::NONE:
            return false;
    }
    return false;
}

void BridgeDomain::startRescan() noexcept
{
    m_rescanPending = true;
    m_awaitSync = true;
    m_nextRescanAt = m_now + m_settings.haltRescan;
    wantQueryNow();
}

void BridgeDomain::startStormRetry() noexcept
{
    m_stormRetryPending = true;
    m_awaitSync = true;
    m_nextRescanAt = m_now + m_settings.haltRescan;
    wantQueryNow();
}

bool BridgeDomain::stormRotatable() const noexcept
{
    return m_coreHalted && (static_cast<std::uint8_t>(HaltReason::SOURCE_SCHEMA) == m_coreHaltRaw ||
                               static_cast<std::uint8_t>(HaltReason::SETTLE_REFUSED) == m_coreHaltRaw);
}

std::size_t BridgeDomain::untriedStormSource(bool allowCurrent) const noexcept
{
    const std::size_t n = m_settings.sourceCount;
    // k < n: never the current source; the RED shape lets it wrap round to the current one
    const std::size_t last = disabled(Rule::STORM_TARGETS_CURRENT) ? n : n - 1;
    for (std::size_t k = 1; k <= last; ++k)
    {
        const std::size_t i = (m_current + k) % n;
        if (0 == (m_storm.tried & (1u << i)) && (allowCurrent || 0 == (m_storm.visited & (1u << i))))
        {
            return i;
        }
    }
    if (allowCurrent && 0 == (m_storm.tried & (1u << m_current)))
    {
        return m_current;
    }
    return NO_SOURCE;
}

std::size_t BridgeDomain::ringSourceOf(std::int64_t seq) const noexcept
{
    for (std::size_t i = 0; i < m_ring.size(); ++i)
    {
        const RingEntry &r = m_ring.at(i);
        if (r.seq == seq)
        {
            return r.sourceIndex;
        }
        if (r.seq > seq)
        {
            break;
        }
    }
    return NO_SOURCE;
}

// ------------------------------------------------------------------ queries and reports (7.2)

void BridgeDomain::wantQueryNow() noexcept
{
    m_query.reset();
    m_query.wanted = true;
    m_query.correlationId = nextCorrelation();
    tryOfferQuery();
}

void BridgeDomain::offerQueryFrame() noexcept
{
    const bool states = CursorCheck::ASKED == m_check || disabled(Rule::QUERY_STATES_LAST_COUNT);
    const std::size_t n = m_encoder.encodeQuery(m_query.correlationId, states ? m_differing : m_agreedCount, m_frame,
        sizeof(m_frame), m_core.wire());
    if (0 == n)
    {
        m_fatal = Fatal::ENCODER_OVERFLOW;
        return;
    }
    const OfferOutcome o = m_core.tryOffer(m_frame, n);
    if (OfferOutcome::OK == o)
    {
        BridgeMetrics::add(m_metrics.reportQueries);
        if (!m_query.offered)
        {
            m_query.offered = true;
            m_query.firstSentAt = m_now;
            m_query.coversSeq = m_offeredTail; // every seq offered OK before this query (ordering)
        }
        m_query.nextResendAt = m_now + m_settings.queryResend;
        return;
    }
    (void)handleStep(OfferOutcome::RETRY == o ? StepResult::RETRY
            : OfferOutcome::CLOSED == o ? StepResult::CLOSED : StepResult::REFUSED);
}

void BridgeDomain::tryOfferQuery() noexcept
{
    if (m_query.wanted && !m_query.offered && Fatal::NONE == m_fatal)
    {
        offerQueryFrame();
    }
}

void BridgeDomain::popAndProve(std::int64_t cursor) noexcept
{
    m_ring.popThrough(cursor, [&](const RingEntry &r) {
        if (disabled(Rule::RING_PROOF_TRADES_ONLY) && T_ME_JOURNAL_TRADE != r.moneyTemplate &&
            T_ME_JOURNAL_TRADE_BATCH != r.moneyTemplate)
        {
            return;
        }
        const std::size_t source = disabled(Rule::RING_PROOF_CURRENT_SOURCE) ? m_current : r.sourceIndex;
        (void)m_memo.prove(source, m_keys.key(r.sourceIndex, r.recordingKeyIndex), r.seq, m_syncEpoch, r.endPosition,
            r.startPosition);
    });
}

void BridgeDomain::acceptReport(std::int64_t cursor, std::int64_t epoch) noexcept
{
    // A read has to pass the record to compare, so none starts behind it: to the memo the core's cursor is there.
    m_memo.onReport(epoch, 0 != m_comparable && !disabled(Rule::CURSOR_SKIPPED_ASKED) ? m_comparable : cursor);
    m_compareStated = m_compareStated || m_comparable == m_compareAt;
    popAndProve(cursor); // with the epoch the entries were offered under (the sync's, before a new sync sets it)
    if (m_ring.empty() && (m_stager.empty() || disabled(Rule::KEYTABLE_CLEAR_WITH_STAGING)))
    {
        m_keys.clear();
        m_keysFull = false;
    }
    m_C = cursor;
    m_E = epoch;
    m_haveReport = true;
    if (m_storm.active && cursor > m_storm.cursor)
    {
        m_storm = StormRecord{}; // the record resets when C' advances
        m_stormProbe = false;
    }
    if (disabled(Rule::LAST_FOLLOWS_REPORT) && cursor > m_last)
    {
        m_last = cursor; // RED shape: a violation
    }
}

void BridgeDomain::beginNormalSync(std::int64_t cursor, std::int64_t epoch) noexcept
{
    acceptReport(cursor, epoch);
    if (!disabled(Rule::RING_KEEP_TAIL))
    {
        m_ring.clear(); // entries > C' are possibly lost: re-read
    }
    dropStaging(); // empty: dropped by the fence or never filled
    if (m_ring.empty())
    {
        m_keys.clear();
        m_keysFull = false;
    }
    m_memo.beginSync();
    if (epoch != m_syncEpoch)
    {
        m_unusableAt.fill(0); // seqs of another journal
        m_looks.fill(0);
        m_lookAgainAt.fill(TimePoint{});
    }
    m_syncCursor = cursor;
    m_last = cursor;
    cursorEntrySync(epoch != m_syncEpoch);
    m_syncEpoch = epoch;
    m_offeredTail = cursor;
    m_covered = cursor; // the sync's query went out behind everything sent before it
    ++m_syncs;
    BridgeMetrics::add(m_metrics.epochs);
    m_verdicts.clearDynamic();
    m_verdicts.atE(cursor + 1);
    clearWait();
    m_regressions.fill(0);
    m_strikes.fill(0);
    m_refusalVerifiedAt.fill(0);
    m_state = State::STREAMING;
    m_rescan = false;
    m_nextPeriodicAt = m_now + m_settings.reportInterval;
    closeScout(); // its read position belongs to the old cursor
    m_scoutRound = 0;
    m_lookedAt.fill(0);
    m_presentHolds = 0;
    m_progressAt = m_now;
    // rewind the current source to the memo proof for C whenever it accepted a frame since its attach: its read
    // position may be past C + 1, and the next frame would look like a hole. A cold read that began before the cursor was
    // known goes on at the cursor's recording.
    if ((m_read.acceptedSinceAttach || (m_read.attachMemoFree && m_memo.coldStartMoved(m_current, m_read.key))) &&
        !m_switchInFlight && SourceCommandKind::NONE == m_command.kind)
    {
        requestReattach();
    }
}

void BridgeDomain::syncStart(std::int64_t cursor, std::int64_t epoch) noexcept
{
    m_awaitSync = false;
    if (m_rescanPending)
    {
        // 9.4 (b): a GAP re-scan: a normal sync from C' with the halt kept (state HALTED, reading on)
        m_rescanPending = false;
        if (haltExitReached(cursor) && epoch == m_halt.syncEpoch && !disabled(Rule::RESCAN_EXIT_A_OFF))
        {
            leaveHalt(true); // the re-scan's own report shows exit (a): no walk needed
            beginNormalSync(cursor, epoch);
            publish();
            return;
        }
        const HaltRecord kept = m_halt;
        beginNormalSync(cursor, epoch);
        m_halt = kept;
        m_state = State::HALTED;
        m_rescan = true;
        if (kept.entryDiffers && !m_switchInFlight && SourceCommandKind::NONE == m_command.kind)
        {
            requestReattach(); // listed again; every record it can read on from is compared before it does
            publish();
            return;
        }
        if (BridgeHalt::SOURCE_SCHEMA == kept.halt)
        {
            // R0: the re-scan of a SOURCE_SCHEMA halt reads every source memo-free from its chain start (a memo
            // resume could land past a bad copy below e)
            for (std::size_t i = 0; i < m_settings.sourceCount; ++i)
            {
                m_memo.invalidate(i, archive::MemoReason::HOLE_VERIFY);
            }
        }
        if (!m_switchInFlight && SourceCommandKind::NONE == m_command.kind)
        {
            // every re-scan re-lists the current source's chain (a recording that gives e anew since the last listing
            // is seen), even when nothing was accepted since the attach, and reads it memo-free from its start (one
            // listing per re-scan instead of a memo read followed by the 8.6 verification)
            m_memo.invalidate(m_current, archive::MemoReason::HOLE_VERIFY);
            requestReattach();
        }
        publish();
        return;
    }
    if (m_stormRetryPending && m_halt.active && BridgeHalt::CORE_REFUSED == m_halt.halt)
    {
        // 9.6 as amended 2026-10-31: a rotatable CORE_REFUSED re-tries the sources that never offered
        // C' + 1, reading ONLY them (rotate() is restricted while m_stormProbe); nothing tried is re-offered
        m_stormRetryPending = false;
        m_refusalFenceSinceSync = false;
        if (haltExitReached(cursor) || epoch != m_halt.syncEpoch || (m_haveReport && cursor < m_C) || m_halt.foreignHead)
        {
            // the core moved on (or was replaced) meanwhile: the ordinary resumption below decides (a foreign-head halt is
            // never a CORE_REFUSED one; the guard keeps the leaveHalt below unreachable for it)
        }
        else
        {
            const std::size_t target = untriedStormSource(true);
            leaveHalt(false);
            beginNormalSync(cursor, epoch);
            if (NO_SOURCE == target)
            {
                enterCoreRefused(cursor + 1);
                publish();
                return;
            }
            m_stormProbe = true;
            m_storm.visited = 0;
            BridgeMetrics::add(m_metrics.stormRotations);
            if (target != m_current)
            {
                m_command = {};
                m_command.kind = SourceCommandKind::SWITCH;
                m_command.index = target;
            }
            publish();
            return;
        }
    }
    m_stormRetryPending = false;
    // 9.6: the storm counts sync starts that follow one or more refusal fences
    bool stormDue = false;
    if (m_refusalFenceSinceSync && !disabled(Rule::STORM_GUARD_OFF))
    {
        const bool unboundSilent = 0 == epoch && 0 == cursor && !m_coreHalted && !disabled(Rule::UNBOUND_COUNTS_AS_STORM);
        if (!unboundSilent) // the genesis race the core is designed to heal never counts
        {
            // the source that offered C' + 1 in the sync now ending (the ring still holds its entry: it is cleared
            // by beginNormalSync below)
            const std::size_t offeredBy = ringSourceOf(cursor + 1);
            const bool offeredNext = NO_SOURCE != offeredBy;
            if (offeredNext && m_storm.active && m_storm.cursor == cursor)
            {
                ++m_storm.count;
            }
            else
            {
                m_storm = StormRecord{};
                m_storm.active = true;
                m_storm.cursor = cursor;
                m_storm.count = 1;
                if (disabled(Rule::STORM_TRIED_AT_SWITCH))
                {
                    m_storm.tried = 1u << m_current;
                }
            }
            if (offeredNext)
            {
                m_storm.tried |= 1u << offeredBy; // 9.6 as amended 2026-10-31: tried = it offered C' + 1
            }
            stormDue = m_storm.count >= m_settings.stormFences;
        }
    }
    m_refusalFenceSinceSync = false;
    // 7.2 the resumption rule with a kept halt (one rule for onSessionUp after DOWN and for every fence)
    if (m_halt.active)
    {
        bool leave;
        if (disabled(Rule::RESUME_RULE_OFF))
        {
            leave = true; // RED shape: a halted bridge streams after a reconnect
        }
        else if (disabled(Rule::HALT_KEEP_ALWAYS))
        {
            leave = false;
        }
        else if (m_halt.foreignHead)
        {
            leave = false; // A foreign-head halt is kept by a reconnect or a fence (x7-v3 "halt left")
        }
        else if (m_halt.entryDiffers)
        {
            leave = epoch != m_halt.syncEpoch || (m_haveReport && cursor < m_C); // another core, or a restored one
            if (leave)
            {
                forgetDifferences();
            }
        }
        else
        {
            leave = cursor < m_halt.e - 1 || epoch != m_halt.syncEpoch || (m_haveReport && cursor < m_C);
        }
        if (!leave)
        {
            acceptReport(cursor, epoch);
            if (haltExitReached(cursor))
            {
                leaveHalt(true);
                beginNormalSync(cursor, epoch);
                publish();
                return;
            }
            m_state = State::HALTED;
            m_nextPeriodicAt = m_now + m_settings.reportIntervalHalted;
            // the re-scan cadence is NOT restarted by a fence or a reconnect: leader changes faster than haltRescan
            // would otherwise postpone the GAP re-scan and the CORE_REFUSED retry forever
            if (m_halt.sendsFeedHalt() && !disabled(Rule::HALT_RESEND_OFF))
            {
                m_halt.needOffer = true;
                m_halt.acked = false;
                offerFeedHalt(); // re-offered after the new term's report
            }
            publish();
            return;
        }
        // HALTED(EPOCH_MISMATCH) left on a report with a new epoch or a regressed cursor is the genesis
        // exit (the dual genesis of 4.1 rule 6): counted as a recovery; any other leave re-forwards below e uncounted
        const bool genesisExit = BridgeHalt::EPOCH_MISMATCH == m_halt.halt &&
            (epoch != m_halt.syncEpoch || (m_haveReport && cursor < m_C)) && !disabled(Rule::GENESIS_EXIT_UNCOUNTED);
        leaveHalt(genesisExit); // the prefix below e is re-forwarded, the verdict at e re-derived
    }
    beginNormalSync(cursor, epoch);
    if (stormDue)
    {
        // the next untried source the storm has not switched to yet, never the current one (a SWITCH
        // to the current source would drop the sync start's REATTACH)
        const std::size_t untried = stormRotatable() ? untriedStormSource(false) : NO_SOURCE;
        if (NO_SOURCE != untried)
        {
            m_storm.visited |= 1u << untried;
            if (disabled(Rule::STORM_TRIED_AT_SWITCH))
            {
                m_storm.tried |= 1u << untried; // RED shape
            }
            BridgeMetrics::add(m_metrics.stormRotations);
            m_command = {};
            m_command.kind = SourceCommandKind::SWITCH;
            m_command.index = untried;
        }
        else
        {
            enterCoreRefused(cursor + 1);
        }
    }
    publish();
}

void BridgeDomain::fence(FenceTrigger trigger, bool external) noexcept
{
    (void)external;
    BridgeMetrics::add(m_metrics.fences[static_cast<std::size_t>(trigger)]);
    if (disabled(Rule::FENCE_OFF))
    {
        return; // RED shape: offers continue after a fence
    }
    if (FenceTrigger::NEW_LEADER == trigger || FenceTrigger::SESSION_REESTABLISHED == trigger)
    {
        m_registered = false; // Calls onSessionUp again when the new term's registration is acknowledged
        m_reportThisTerm = false;
    }
    const bool refusal = isRefusalFence(trigger);
    if (refusal)
    {
        m_refusalFenceSinceSync = true;
        if (m_awaitSync && !m_rescanPending && !disabled(Rule::FENCE_PER_REJECT))
        {
            return; // The outstanding query was offered after every earlier offer, its answer covers them
        }
    }
    if (FenceTrigger::SETTLE_REJECTED_DIFFERS == trigger && m_awaitSync && !m_rescanPending)
    {
        return; // as above
    }
    if (State::DOWN == m_state)
    {
        return; // onSessionUp queries
    }
    dropStaging();
    m_check = CursorCheck::NONE;
    m_command = {};
    clearWait();
    if (State::HALTING == m_state || State::HALTED == m_state)
    {
        keepHalt();
        m_state = State::HALTED;
    }
    else
    {
        m_state = State::SYNCING;
    }
    m_rescan = false;
    m_rescanPending = false;
    m_awaitSync = true;
    wantQueryNow(); // a fresh correlation id: an answer to an older query is stale
    publish();
}

void BridgeDomain::streamingReport(std::int64_t cursor, std::int64_t epoch, std::int64_t covers,
    std::int64_t previous, std::int64_t rise) noexcept
{
    switch (periodicRule(cursor, epoch, covers, m_syncEpoch, previous))
    {
        case ReportRule::LOSS:
            fence(FenceTrigger::REPORT_LOSS, false);
            return;
        case ReportRule::EPOCH_CHANGED:
            fence(FenceTrigger::REPORT_EPOCH_CHANGED, false);
            return;
        case ReportRule::CURSOR_REGRESSED:
            fence(FenceTrigger::REPORT_CURSOR_REGRESSED, false);
            return;
        case ReportRule::ACCEPT:
            break;
    }
    acceptReport(cursor, epoch); // rule 4: last does NOT move
    m_covered = std::max(m_covered, covers);
    if (m_rescan && m_halt.active && haltExitReached(cursor) && !disabled(Rule::RESCAN_EXIT_A_OFF))
    {
        // A re-scan whose report shows the exit reached (9.4 (a): GAP C' >= seen - 1,
        // SOURCE_SCHEMA C' >= e) leaves the halt now, also at a quiet journal head where no record >= e is forwarded
        leaveHalt(true);
        syncOrHold(cursor, epoch);
        return;
    }
    if (cursorEntryAnswered(rise))
    {
        return; // halted, or a new sync
    }
    if (m_confirming)
    {
        const Decision d = m_confirmDecision;
        if (cursor >= e())
        {
            fence(FenceTrigger::LANE_AHEAD, false); // another lane delivered e meanwhile: no halt
            return;
        }
        enterHalting(DecisionRow::GAP == d.row ? BridgeHalt::GAP
                : DecisionRow::EPOCH == d.row ? BridgeHalt::EPOCH_MISMATCH : BridgeHalt::SOURCE_SCHEMA,
            d.seen, d.epochSeen);
        return;
    }
    if (cursor > m_last)
    {
        if (DecisionRow::ALL_BEHIND == m_waitRow)
        {
            m_degraded |= bit(Degraded::NO_SOURCE_BEYOND_E); // evidence that e exists: another lane delivered it
        }
        if (DecisionRow::UNDECIDED != m_waitRow)
        {
            rotate(); // 8.3 row 2 "at once when a report shows C' > last": with a sync from C'
        }
    }
    else if (DecisionRow::ALL_BEHIND == m_waitRow)
    {
        m_degraded &= ~bit(Degraded::NO_SOURCE_BEYOND_E);
    }
}

void BridgeDomain::haltedReport(std::int64_t cursor, std::int64_t epoch, std::int64_t previous) noexcept
{
    if (!disabled(Rule::HALTED_IGNORES_REPORT_RULES))
    {
        // An epoch change or a cursor regression fences a halted bridge too (a core re-genesis)
        if (0 != m_halt.syncEpoch && 0 != epoch && epoch != m_halt.syncEpoch)
        {
            fence(FenceTrigger::REPORT_EPOCH_CHANGED, false);
            return;
        }
        if (previous >= 0 && cursor < previous)
        {
            fence(FenceTrigger::REPORT_CURSOR_REGRESSED, false);
            return;
        }
    }
    acceptReport(cursor, epoch);
    if (haltExitReached(cursor))
    {
        leaveHalt(true); // 9.4: the core decided (another lane, an operator fill or skip)
        syncOrHold(cursor, epoch);
        return;
    }
    relatchIfCleared(cursor);
}

void BridgeDomain::relatchIfCleared(std::int64_t cursor) noexcept
{
    // "a premature 76 {GAP, 0} is self-healing". The 76 removes this lane's record while
    // its hole is open, and `open` reopens the gate; the halted report then shows feedHalted 0 with C' < seen - 1. The
    // acked FeedHalt is re-offered (the same wire and correlation id, at most once per feedHaltResend), so the open hole
    // re-latches within one halted report interval. GAP only: a non-GAP clear keeps NONGAP_AWAITING_OPEN, and the `open`
    // after it is the operator's decision (rule 4). The core's identity-0 record or another lane's record holding the
    // gate shows feedHalted 1: nothing is re-offered until that one clears.
    if (disabled(Rule::GAP_RELATCH_OFF) || State::HALTED != m_state || BridgeHalt::GAP != m_halt.halt ||
        !m_halt.sendsFeedHalt() || m_halt.fallback || !m_halt.acked || m_coreHalted || haltExitReached(cursor) ||
        m_now < m_halt.nextOfferAt)
    {
        return;
    }
    m_halt.acked = false;
    m_halt.needOffer = true; // tick offers it (State::HALTED, also during a re-scan)
}

void BridgeDomain::onReport(const FeedPositionReport &report, TimePoint now) noexcept
{
    m_now = now;
    if (Fatal::NONE != m_fatal)
    {
        return;
    }
    if (!m_query.offered || report.correlationId != m_query.correlationId)
    {
        BridgeMetrics::add(m_metrics.reportStale);
        return;
    }
    if (ReportFault::NONE != validateReport(report))
    {
        BridgeMetrics::add(m_metrics.reportInvalid);
        m_degraded |= bit(Degraded::REPORT_INVALID);
        m_query.nextResendAt = now + m_settings.invalidReportResend;
        publish();
        return;
    }
    const std::int64_t covers = m_query.coversSeq;
    m_query.reset();
    m_lastReportAt = now; // An accepted report (the outstanding query's correlation id, valid)
    m_degraded &= ~(bit(Degraded::REPORT_INVALID) | bit(Degraded::REPORT_TIMEOUT));
    const bool keepFirst = disabled(Rule::MIRROR_FIRST_HALT_REASON) && m_coreHalted && 0 != m_coreHaltRaw &&
        1 == report.feedHaltedRaw;
    m_coreHalted = 1 == report.feedHaltedRaw;
    if (!keepFirst)
    {
        m_coreHaltRaw = report.haltReasonRaw; // 4R rule 6: with a GAP record and a non-GAP slot, the higher exit class
    }
    const std::int64_t previous = m_haveReport ? m_C : -1;
    const std::int64_t rise = noteDiffering(report);
    m_comparable = report.lastComparableSeq;
    const std::int64_t cursor = report.lastAppliedJournalSeq;
    const std::int64_t epoch = report.meEpoch;
    const bool halted = State::HALTED == m_state || State::HALTING == m_state;
    m_nextPeriodicAt = now + (halted ? m_settings.reportIntervalHalted : m_settings.reportInterval);
    if (m_awaitSync)
    {
        if (!m_registered && !disabled(Rule::REGISTRATION_GATE_OFF))
        {
            publish();
            return; // no feed offer until the new term's registration and a report after it
        }
    }
    m_reportThisTerm = true;
    if (static_cast<std::uint8_t>(HaltReason::CORE_BEHIND) == report.haltReasonRaw &&
        !disabled(Rule::CORE_BEHIND_HOLD_OFF))
    {
        m_awaitSync = false;
        hold(BridgeHalt::CORE_BEHIND, cursor, epoch);
        publish();
        return;
    }
    const bool held = m_halt.active &&
        (BridgeHalt::CORE_BEHIND == m_halt.halt || BridgeHalt::CORE_COMPARES_NOTHING == m_halt.halt);
    if ((held || m_awaitSync) && nothingToCompare(cursor))
    {
        m_awaitSync = false;
        hold(BridgeHalt::CORE_COMPARES_NOTHING, cursor, epoch);
        publish();
        return;
    }
    if (held)
    {
        // the core reports another state: a sync from its cursor, as after a start
        m_awaitSync = false;
        leaveHalt(true);
        beginNormalSync(cursor, epoch);
        publish();
        return;
    }
    if (m_awaitSync)
    {
        syncStart(cursor, epoch);
        publish();
        return;
    }
    switch (m_state)
    {
        case State::STREAMING:
            streamingReport(cursor, epoch, covers, previous, rise);
            break;
        case State::HALTED:
            if (m_rescan)
            {
                streamingReport(cursor, epoch, covers, previous, rise);
                if (m_rescan && m_halt.active)
                {
                    relatchIfCleared(cursor); // a re-scan still holds the halt (no exit, no fence)
                }
            }
            else
            {
                haltedReport(cursor, epoch, previous);
            }
            break;
        case State::HALTING:
            haltedReport(cursor, epoch, previous);
            break;
        case State::DOWN:
        case State::SYNCING:
            break;
    }
    publish();
}

void BridgeDomain::onMalformedEgress(std::uint16_t templateId, TimePoint now) noexcept
{
    m_now = now;
    if (T_FEED_POSITION_REPORT == templateId)
    {
        BridgeMetrics::add(m_metrics.reportInvalid);
        m_degraded |= bit(Degraded::REPORT_INVALID);
        if (m_query.offered)
        {
            m_query.nextResendAt = now + m_settings.invalidReportResend;
        }
        publish();
    }
}

void BridgeDomain::onSettleRejected(const SettleRejected &reject, TimePoint now) noexcept
{
    m_now = now;
    BridgeMetrics::add(m_metrics.settleRejected[settleLabel(reject.reasonRaw)]);
    if (Fatal::NONE != m_fatal)
    {
        return;
    }
    switch (reject.reasonRaw)
    {
        case static_cast<std::uint8_t>(RejectReason::TRADE_GAP):
        case static_cast<std::uint8_t>(RejectReason::FEED_GAP):
            fence(FenceTrigger::SETTLE_REJECTED_GAP, false);
            break;
        case static_cast<std::uint8_t>(RejectReason::FEED_UNBOUND):
            fence(FenceTrigger::SETTLE_REJECTED_UNBOUND, false);
            break;
        case static_cast<std::uint8_t>(RejectReason::ME_EPOCH_MISMATCH):
            fence(FenceTrigger::SETTLE_REJECTED_EPOCH, false);
            break;
        case static_cast<std::uint8_t>(RejectReason::LANE_DIFFERS):
            // A record of ours is not the one the core applied, and it books nothing more from us until the record at its
            // cursor agrees. The reject of that comparison itself is left to the report behind it.
            if (!disabled(Rule::LANE_DIFFERS_IGNORED))
            {
                m_mustAgree = true;
                if (CursorCheck::ASKED != m_check)
                {
                    fence(FenceTrigger::SETTLE_REJECTED_DIFFERS, false);
                }
            }
            break;
        default:
            break; // counted only: the core latched SETTLE_REFUSED, the next report's C' < coversSeq fences
    }
}

void BridgeDomain::onAdminAck(const AdminAck &ack, TimePoint now) noexcept
{
    m_now = now;
    if (T_FEED_HALT != ack.refTemplateId || !m_halt.active || ack.correlationId != m_halt.correlationId ||
        Fatal::NONE != m_fatal)
    {
        return;
    }
    if (ADMIN_ACCEPTED == ack.resultRaw || ADMIN_DUPLICATE == ack.resultRaw)
    {
        if (m_halt.fallback)
        {
            m_fatal = Fatal::FEEDHALT_REJECTED; // the gate is closed; exits 70
        }
        m_halt.acked = true;
        m_halt.needOffer = false;
        publish();
        return;
    }
    if (ADMIN_REJECTED == ack.resultRaw)
    {
        // Any other reason is a bridge bug (9.2 makes every frame valid): the core did NOT latch, GLOBAL may be open
        BridgeMetrics::add(m_metrics.feedHaltRejected);
        if (m_halt.fallback || disabled(Rule::REJECT_EXIT_AT_ONCE))
        {
            m_fatal = Fatal::FEEDHALT_REJECTED;
            publish();
            return;
        }
        m_halt.fallback = true;
        m_halt.wire = fallbackFeedHalt(m_halt.e, m_halt.syncEpoch);
        m_halt.correlationId = nextCorrelation();
        m_halt.acked = false;
        m_halt.needOffer = true;
        if (State::HALTED == m_state)
        {
            offerFeedHalt();
        }
        publish();
    }
}

void BridgeDomain::onSessionUp(TimePoint now) noexcept
{
    m_now = now;
    if (Fatal::NONE != m_fatal)
    {
        return;
    }
    m_registered = true;
    m_closed = false;
    if (State::DOWN == m_state)
    {
        m_state = m_halt.active ? State::HALTED : State::SYNCING;
        m_awaitSync = true;
        wantQueryNow();
    }
    else if (m_awaitSync)
    {
        wantQueryNow(); // the answer must come after this term's registration
    }
    publish();
}

void BridgeDomain::onSessionDown(TimePoint now) noexcept
{
    m_now = now;
    dropStaging();
    m_check = CursorCheck::NONE;
    m_query.reset();
    m_registered = false;
    m_reportThisTerm = false;
    m_lastReportAt = TimePoint{}; // The report age restarts with the next session
    m_awaitSync = false;
    m_closed = false;
    m_command = {};
    clearWait();
    if (State::HALTING == m_state || State::HALTED == m_state)
    {
        keepHalt(); // a HALTING halt whose staging was dropped is a kept halt (7.2)
    }
    m_rescan = false;
    m_rescanPending = false;
    m_state = State::DOWN;
    publish();
}

void BridgeDomain::onFence(FenceTrigger trigger, TimePoint now) noexcept
{
    m_now = now;
    if (Fatal::NONE != m_fatal || FenceTrigger::COUNT == trigger)
    {
        return;
    }
    fence(trigger, true);
}

// ------------------------------------------------------------------ tick

void BridgeDomain::tick(TimePoint now) noexcept
{
    m_now = now;
    if (Fatal::NONE != m_fatal)
    {
        publish();
        return;
    }
    // the query: offer, re-send every 500 ms until answered, time out at 5 s (degraded, still re-sent)
    if (m_query.wanted && !m_query.offered)
    {
        tryOfferQuery();
    }
    else if (m_query.offered)
    {
        if (now >= m_query.nextResendAt)
        {
            offerQueryFrame();
        }
        if (!m_query.timeoutCounted && now - m_query.firstSentAt >= m_settings.reportTimeout)
        {
            m_query.timeoutCounted = true;
            BridgeMetrics::add(m_metrics.reportTimeouts);
            m_degraded |= bit(Degraded::REPORT_TIMEOUT);
        }
    }
    if (!m_query.wanted && !m_awaitSync &&
        (State::STREAMING == m_state || State::HALTED == m_state || State::HALTING == m_state) && now >= m_nextPeriodicAt)
    {
        const bool halted = State::HALTED == m_state || State::HALTING == m_state;
        m_nextPeriodicAt = now + (halted && !m_rescan ? m_settings.reportIntervalHalted : m_settings.reportInterval);
        wantQueryNow();
    }
    // staging: only a back-pressured flush is retried, or a held source command's pre-command flush
    if (!m_stager.empty() && (feeding() || State::HALTING == m_state))
    {
        if (m_stager.flushPending() || SourceCommandKind::NONE != m_command.kind ||
            disabled(Rule::TICK_FLUSHES_ALWAYS))
        {
            (void)handleStep(flushStaging());
        }
    }
    if (State::HALTING == m_state)
    {
        driveHalting();
    }
    if (State::HALTED == m_state && !m_awaitSync && Fatal::NONE == m_fatal)
    {
        if (m_halt.sendsFeedHalt() && !m_halt.acked && (m_halt.needOffer || now >= m_halt.nextOfferAt) &&
            !(disabled(Rule::HALT_RESEND_OFF) && m_halt.offeredOnce))
        {
            offerFeedHalt(); // every 5 s until the AdminAck (a v1/v2 core never acks: bounded, visible)
        }
        if (rescanReason() && !m_rescan && !m_rescanPending && now >= m_nextRescanAt)
        {
            startRescan(); // 9.4 (b); R0: SOURCE_SCHEMA re-scans too
        }
        if (disabled(Rule::RELIST_EVERY_TICK) && !m_rescan && !m_rescanPending && SourceCommandKind::NONE == m_command.kind)
        {
            m_command.kind = SourceCommandKind::REATTACH; // RED shape: a re-list on every tick while halted
            m_command.index = m_current;
        }
        if (BridgeHalt::CORE_REFUSED == m_halt.halt && !m_stormRetryPending && now >= m_nextRescanAt &&
            !disabled(Rule::STORM_TRIED_AT_SWITCH) && m_storm.active && stormRotatable() &&
            NO_SOURCE != untriedStormSource(true))
        {
            startStormRetry(); // 9.6 as amended 2026-10-31: re-try the untried sources on the haltRescan cadence
        }
    }
    if (feeding())
    {
        expireVerdicts();
        if (DecisionRow::HOLE_GRACE == m_waitRow && !m_confirming && m_verdicts.hasFirst() &&
            now - m_verdicts.firstAt() >= m_settings.holeGrace)
        {
            runDecision();
        }
        if (DecisionRow::ALL_BEHIND == m_waitRow && !m_confirming && now >= m_behindRescanAt &&
            !disabled(Rule::BEHIND_RESCAN_OFF))
        {
            // 8.3 row 2: one rotation per behindRescan: the next other source in configured order (cyclic, a rescan
            // pointer) is re-derived; when it is behind too the bridge parks back on the last live source
            const std::size_t n = m_settings.sourceCount;
            for (std::size_t k = 1; k < n; ++k)
            {
                const std::size_t i = (m_rescanNext + k) % n;
                if (i != m_current && VerdictKind::REFUSED_STATIC != m_verdicts.at(i).kind)
                {
                    m_verdicts.clearSource(i);
                    m_rescanNext = i;
                    break;
                }
            }
            m_behindRescanAt = now + m_settings.behindRescan;
            rotate();
        }
        behindDwell();
    }
    scoutTick();
    publish();
}

}}}
