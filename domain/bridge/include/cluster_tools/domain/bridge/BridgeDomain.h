#ifndef CLUSTER_TOOLS_DOMAIN_BRIDGE_BRIDGE_DOMAIN_H
#define CLUSTER_TOOLS_DOMAIN_BRIDGE_BRIDGE_DOMAIN_H

// The bridge domain: the composition the archive follower calls as its FrameSink and
// FollowObserver, and duty loop calls with the core's egress and the clock. One thread (B) only; every call
// is noexcept and allocates nothing after construction (the memo's own bookkeeping is the archive side's).
//
// The rules it obeys: a record is fed exactly once, in order, or the bridge halts loudly.
//   Within one sync starting at the report cursor C, last := C; a record is forwarded only when
//       journalSeq == last + 1; last rises only by a forward; seq <= last is a SKIP; seq > last + 1 is a hole.
//   RAM only; the core's lastAppliedJournalSeq is the only cursor.
//   The domain reads the peek only (template, journalSeq, meEpoch, egressSeq); the core is the one judge.
//   Nothing silent: a SKIP, a hole, a refusal and a halt are each counted, and a halt is a FeedHalt.
//   A staged or encoded record leaves only by an OK offer or a fence.
//
// The frozen duty iteration:
//   1. egress -> onReport / onSettleRejected / onAdminAck; NewLeader -> onFence(NEW_LEADER); registration accepted
//      this term -> onSessionUp; session lost -> onSessionDown
//   2. client.doWork()
//   3. n = sources.doWork(domain, domain.fragmentLimit(), now)
//   4. domain.onPollDone(n, now)
//   5. scout = domain.takeScoutCommand(): adopt, close, open, reattach, in this order; then
//      cmd = domain.takeSourceCommand(): SWITCH(i) -> sources.switchTo(i, now); REATTACH -> sources.reattach(now)
//   6. domain.tick(now)
//   7. heartbeat; idle; domain.fatal() != NONE -> exit 70

#include "cluster_tools/archive/ArchiveMetrics.h"
#include "cluster_tools/archive/Follow.h"
#include "cluster_tools/archive/ResumeMemo.h"
#include "cluster_tools/domain/bridge/BridgeMetrics.h"
#include "cluster_tools/domain/bridge/BridgeSettings.h"
#include "cluster_tools/domain/bridge/HaltMachine.h"
#include "cluster_tools/domain/bridge/InflightRing.h"
#include "cluster_tools/domain/bridge/Ports.h"
#include "cluster_tools/domain/bridge/Stager.h"
#include "cluster_tools/domain/bridge/Sync.h"
#include "cluster_tools/domain/bridge/Types.h"
#include "cluster_tools/domain/bridge/Verdicts.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <utility>

namespace cluster_tools { namespace domain { namespace bridge {

class BridgeDomain final : public archive::FrameSink, public archive::FollowObserver
{
public:
    // `archive`: the series the behind dwell reads.
    BridgeDomain(const BridgeSettings &settings, archive::ResumeMemo &memo, const archive::ArchiveMetrics &archive,
        FrameEncoder &encoder, CorePort &core, BridgeMetrics &metrics);

    BridgeDomain(const BridgeDomain &) = delete;
    BridgeDomain &operator=(const BridgeDomain &) = delete;

    // core session
    void onSessionUp(TimePoint now) noexcept;
    void onSessionDown(TimePoint now) noexcept;
    void onFence(FenceTrigger trigger, TimePoint now) noexcept;
    void onReport(const FeedPositionReport &report, TimePoint now) noexcept;
    void onSettleRejected(const SettleRejected &reject, TimePoint now) noexcept;
    void onAdminAck(const AdminAck &ack, TimePoint now) noexcept;
    // A 17 / 110 / 114 the codec could not decode (5.2 MALFORMED): a malformed 17 counts bridge_report_invalid_total.
    void onMalformedEgress(std::uint16_t templateId, TimePoint now) noexcept;

    // duty loop (steps 3-6)
    int fragmentLimit() const noexcept;
    void onPollDone(int fragments, TimePoint now) noexcept;
    SourceCommand takeSourceCommand() noexcept;
    ScoutCommand takeScoutCommand() noexcept { return std::exchange(m_scoutCommand, ScoutCommand{}); }
    void tick(TimePoint now) noexcept;

    // FrameSink / FollowObserver
    archive::SinkAction onFrame(const archive::JournalFrame &frame) noexcept override;
    archive::RefusalAction onRefused(const archive::RefusedFrame &frame) noexcept override;
    void onFault(const archive::SourceFault &fault) noexcept override;
    void onAttached(const archive::AttachInfo &info) noexcept override;
    void onRecordingEnded(std::size_t source, const archive::Recording &recording) noexcept override;
    void onChainEmpty(std::size_t source) noexcept override;
    void onChainExhausted(std::size_t source) noexcept override;
    void onSourceRefused(std::size_t source, const archive::Recording &recording) noexcept override;
    void onArchiveWait(std::size_t source, archive::ArchiveWait wait, const archive::RecordingKey &key) noexcept override;

    BridgeView view() const noexcept;
    Fatal fatal() const noexcept { return m_fatal; }

    // The verdict log (8.1: each verdict logged once): the app drains it into its log after every duty iteration.
    std::size_t drainVerdictEvents(VerdictEvent *out, std::size_t max) noexcept;

    // Read-only state for the tests and /health detail.
    const InflightRing &ring() const noexcept { return m_ring; }
    const Stager &stager() const noexcept { return m_stager; }
    const VerdictTable &verdicts() const noexcept { return m_verdicts; }
    const HaltRecord &halt() const noexcept { return m_halt; }
    DecisionRow waiting() const noexcept { return m_waitRow; }
    std::size_t current() const noexcept { return m_current; }
    std::size_t scouting() const noexcept { return m_scout.open ? m_scout.source : NO_SOURCE; }
    std::uint64_t syncs() const noexcept { return m_syncs; }
    std::int64_t syncCursor() const noexcept { return m_syncCursor; }
    std::int64_t coversSeq() const noexcept { return m_query.coversSeq; }
    bool registeredThisTerm() const noexcept { return m_registered; }
    std::int64_t stormCursor() const noexcept { return m_storm.active ? m_storm.cursor : -1; }
    int stormCount() const noexcept { return m_storm.active ? m_storm.count : 0; }
    std::uint32_t stormTried() const noexcept { return m_storm.active ? m_storm.tried : 0; }
    bool confirming() const noexcept { return m_confirming; }
    bool feedingForTest() const noexcept { return feeding(); } // a re-scan (or streaming) is reading

private:
    class Output final : public FrameOutput
    {
    public:
        explicit Output(BridgeDomain &d) noexcept : m_d(d) {}
        StepResult emit(const std::uint8_t *frame, std::size_t length, std::uint16_t moneyTemplate,
            const OfferedRecord *records, std::size_t n) noexcept override;

    private:
        BridgeDomain &m_d;
    };

    struct StormRecord
    {
        bool active = false;
        std::int64_t cursor = 0;
        int count = 0;
        std::uint32_t tried = 0;   // sources that OFFERED C' + 1 (bit per source; the 2026-10-31 9.6 amendment)
        std::uint32_t visited = 0; // sources the storm guard switched to for this cursor
    };

    // What is known about ONE running read (the followed source's, the scout's)
    struct Read
    {
        bool attached = false;
        bool live = false;
        bool exhausted = false;
        // A frame was accepted since the read last started from a resume point (an attach after a SWITCH or REATTACH the
        // domain issued, or after a fault, when the follower resumes from the memo). The follower going on in the next
        // recording does NOT reset it: the read position is then past the last accepted
        // frame, and a sync start must rewind (7.2).
        bool acceptedSinceAttach = false;
        bool resumePending = true;
        // An own-epoch frame was accepted since the read last started from a resume point (or the read
        // resumed from a proof, which implies one); a foreign frame before it is a stale prefix, not a re-genesis
        bool ownEpochSeen = false;
        bool memoFree = true; // the read started at chain index 0 (the resume point's AttachInfo.memoFree)
        // A frame of this read was admitted by the follower (decodable, any epoch, forwarded or
        // not) since the read last started from a resume point; the next recording keeps it. A SCHEMA refusal while it is
        // false is the first frame of the read: a foreign journal head, never a bad copy
        bool admittedAny = false;
        bool attachMemoFree = true;
        archive::RecordingKey key{};
    };

    // The second reader. Its read obeys the same checks as the followed one, but it stops AT the record the bridge needs:
    // it never forwards (the hand-over does), never halts, and never clears another source's verdict.
    struct Scout
    {
        bool open = false;
        std::size_t source = 0;
        TimePoint since{};   // the visit to this source
        TimePoint movedAt{}; // the last accepted frame (or the attach)
        std::int64_t heldSeq = 0; // the needed record is under the reader (0: not seen)
        TimePoint heldAt{};
        Read read;
    };

    // Which record it is and what it says
    struct EntryId
    {
        std::int64_t seq = 0; // 0: none
        std::size_t source = 0;
        archive::RecordingKey key{};
        std::uint64_t digest = 0; // of the journal bytes (contentDigest); the core compares by a digest of 64 bits too

        bool sameRecord(const EntryId &o) const noexcept { return seq == o.seq && source == o.source && key == o.key; }
        bool sameContent(const EntryId &o) const noexcept { return 0 != seq && seq == o.seq && digest == o.digest; }
    };

    // One record as a read passed it, with the bytes to offer it again
    struct EntryCopy
    {
        EntryId id;   // the record at m_compareAt
        EntryId last; // the seq and the recording of the record at `last`
        bool agreed = false; // the core has it: forwarded in this sync, or compared
        std::size_t length = 0;
        std::array<std::uint8_t, OUTPUT_BUFFER> bytes{};
    };

    enum class CursorCheck : std::uint8_t
    {
        NONE,
        SETTLING, // records up to `last` are on their way to the core: its cursor is asked for first
        ASKED // offered, the report behind it is not here yet
    };
    enum class CursorEntry : std::uint8_t
    {
        AGREES, // the read may go on
        OPEN,   // hold the frame at last + 1
        DIFFERS // this source holds another history than the core
    };

    // frame path
    archive::SinkAction forwardFrame(const archive::JournalFrame &frame) noexcept;
    archive::SinkAction defer(DeferReason why) noexcept;
    void noteAccepted(const archive::JournalFrame &frame, Read &read) noexcept;
    void noteForward(const archive::JournalFrame &frame) noexcept;
    StepResult flushStaging() noexcept;
    bool handleStep(StepResult r) noexcept; // true when OK; counts back-pressure, sets CLOSED / fatal

    // the record at the core's cursor (CursorEntry.cpp)
    CursorEntry cursorEntry(std::size_t source) noexcept;
    bool cursorEntryAnswered(std::int64_t rise) noexcept; // on a report; true: it halted, or a new sync
    std::int64_t noteDiffering(const FeedPositionReport &report) noexcept;
    void forgetDifferences() noexcept;
    bool knownToDiffer(std::size_t source) const noexcept;
    Verdict otherHistory() const noexcept;
    bool otherHistorySeen() const noexcept;
    bool coreShowsDifference() const noexcept;
    void notePassed(const archive::JournalFrame &frame) noexcept;
    void noteForwarded(const archive::JournalFrame &frame, std::uint64_t digest) noexcept;
    void cursorEntrySync(bool otherJournal) noexcept;
    void forgetPassed(std::size_t source, std::int64_t from) noexcept;
    bool provesE(const archive::RefusedFrame &frame) const noexcept;

    // offers
    void wantQueryNow() noexcept;
    void tryOfferQuery() noexcept;
    void offerQueryFrame() noexcept;
    void offerFeedHalt() noexcept;
    std::int64_t nextCorrelation() noexcept { return ++m_correlation; }

    // reports and syncs
    void acceptReport(std::int64_t cursor, std::int64_t epoch) noexcept;
    void popAndProve(std::int64_t cursor) noexcept;
    void syncStart(std::int64_t cursor, std::int64_t epoch) noexcept;
    void beginNormalSync(std::int64_t cursor, std::int64_t epoch) noexcept;
    void fence(FenceTrigger trigger, bool external) noexcept;
    void streamingReport(std::int64_t cursor, std::int64_t epoch, std::int64_t coversSeq, std::int64_t previous,
        std::int64_t rise) noexcept;
    void haltedReport(std::int64_t cursor, std::int64_t epoch, std::int64_t previous) noexcept;
    void relatchIfCleared(std::int64_t cursor) noexcept;
    bool haltExitReached(std::int64_t cursor) const noexcept;
    void leaveHalt(bool recovered) noexcept;

    // the scout (BridgeScout.cpp)
    bool scouting(std::size_t source) const noexcept { return m_scout.open && source == m_scout.source; }
    Read &readOf(std::size_t source) noexcept { return scouting(source) ? m_scout.read : m_read; }
    bool silenceDecides() const noexcept;
    bool recordKnownToExist() const noexcept;
    bool othersJudged() const noexcept;
    archive::SinkAction scoutFrame(const archive::JournalFrame &frame) noexcept;
    archive::RefusalAction scoutRefused(const archive::RefusedFrame &frame) noexcept;
    void scoutVerdict(const Verdict &v) noexcept;
    void reattachScout() noexcept;
    void openScout(std::size_t source) noexcept;
    void closeScout() noexcept;
    void moveScout() noexcept;
    std::size_t nextScout(std::size_t from) const noexcept;
    void takeOver() noexcept;
    void scoutTick() noexcept;
    void noteUnusable(std::size_t source, const Verdict &v) noexcept;

    // failover
    void beginRead(Read &read, const archive::AttachInfo &info) noexcept;
    bool faultVerdict(const archive::SourceFault &fault, const Read &read, Verdict &v) noexcept;
    bool feeding() const noexcept;
    std::int64_t e() const noexcept { return m_last + 1; }
    void setVerdict(std::size_t source, Verdict v) noexcept;
    void rotate() noexcept;
    void runDecision() noexcept;
    void requestSwitch(std::size_t index, bool failover) noexcept;
    void requestReattach() noexcept;
    void switchDone(std::size_t source) noexcept;
    void clearWait() noexcept;
    void expireVerdicts() noexcept;
    void behindDwell() noexcept;
    bool lanePastLast() const noexcept { return m_haveReport && m_C > m_last; }

    // halt
    void confirmThenHalt(const Decision &d) noexcept;
    void enterHalting(BridgeHalt halt, std::int64_t seen, std::int64_t foreignEpoch) noexcept;
    void driveHalting() noexcept;
    void enterCoreRefused(std::int64_t refusedSeq) noexcept;
    void hold(BridgeHalt halt, std::int64_t cursor, std::int64_t epoch) noexcept;
    bool nothingToCompare(std::int64_t cursor) const noexcept;
    void syncOrHold(std::int64_t cursor, std::int64_t epoch) noexcept;
    void keepHalt() noexcept;
    void startRescan() noexcept;
    void startStormRetry() noexcept;
    bool stormRotatable() const noexcept;
    std::size_t untriedStormSource(bool allowCurrent) const noexcept;
    std::size_t ringSourceOf(std::int64_t seq) const noexcept;

    bool rescanReason() const noexcept;
    bool foreignHeadEverywhere() const noexcept;

    void publish() noexcept;
    void logVerdict(std::size_t source, const Verdict &v, std::int64_t at = 0) noexcept; // at: e, 0 = the current one
    static BadReason badFor(archive::Refusal r) noexcept;
    static int schemaIdOf(const archive::RefusedFrame &frame) noexcept;
    void dropStaging() noexcept;

    const BridgeSettings m_settings;
    archive::ResumeMemo &m_memo;
    const archive::ArchiveMetrics &m_archive;
    FrameEncoder &m_encoder;
    CorePort &m_core;
    BridgeMetrics &m_metrics;
    Output m_output;
    Stager m_stager;
    InflightRing m_ring;
    KeyTable m_keys;
    VerdictTable m_verdicts;
    std::uint8_t m_frame[OUTPUT_BUFFER]{};

    TimePoint m_now{};
    State m_state = State::DOWN;
    Fatal m_fatal = Fatal::NONE;
    bool m_registered = false;
    bool m_closed = false;
    mutable int m_lastLimit = 0;

    // reports
    QueryTracker m_query;
    bool m_awaitSync = false;   // the answer to the outstanding query starts a sync (or applies the resumption rule)
    bool m_rescanPending = false;
    bool m_haveReport = false;
    std::int64_t m_C = 0;
    std::int64_t m_E = 0;
    bool m_coreHalted = false;
    std::uint8_t m_coreHaltRaw = 0;
    bool m_reportThisTerm = false;
    TimePoint m_nextPeriodicAt{};
    std::int64_t m_correlation = 0;

    // the record at the core's cursor
    std::array<EntryCopy, archive::MAX_SOURCES> m_passed; // per source: the record to compare, when its running read passed it
    std::int64_t m_covered = 0;         // up to here a report answered for everything this bridge sent
    // The record that the core is asked about: the highest one it knows at or below its cursor when a sync begins, then
    // the last one forwarded. A number that a report named as comparable stays that, so an answer holds for it however far
    // another bridge has moved the cursor since. 0: the core knows none.
    std::int64_t m_comparable = 0;      // the last report's
    std::int64_t m_compareAt = 0;
    bool m_compareStated = false;       // a report has named m_compareAt
    std::int64_t m_differing = 0;       // the last report's count of records that were not the ones the core applied
    std::int64_t m_lastDiffering = 0;   // the seq of the last one,
    bool m_lastDifferingMine = false;   // and whether this bridge sent it
    std::int64_t m_agreedCount = -1;    // the count at the last comparison that agreed (-1: none in this core history)
    bool m_mustAgree = false;           // a record of this bridge differed and no comparison has agreed since
    std::array<EntryId, archive::MAX_SOURCES> m_otherHistory{}; // per source: the record that differed
    TimePoint m_askAgainAt{};
    CursorCheck m_check = CursorCheck::NONE;
    std::size_t m_checkSource = 0;
    EntryId m_asked;                                      // what the core was asked about
    std::int64_t m_absentAt = 0;                          // counted once per cursor
    std::array<archive::ArchiveWait, archive::MAX_SOURCES> m_archiveWaits{};

    // the sync
    std::uint64_t m_syncs = 0;
    std::int64_t m_syncCursor = 0;
    std::int64_t m_last = 0;
    std::int64_t m_syncEpoch = 0;
    std::int64_t m_offeredTail = 0; // the highest seq offered OK in this sync (the ring tail)
    bool m_refusalFenceSinceSync = false;
    bool m_keysFull = false;
    StormRecord m_storm;

    // sources
    std::size_t m_current = 0;
    Read m_read;                        // of m_current
    std::int64_t m_presentHolds = 0;    // the followed source has this record, the core offer is back-pressured
    TimePoint m_progressAt{};           // the followed source last accepted a frame (or was not read by our own choice)
    TimePoint m_silentAt{};             // it was last seen silent for scoutAfter
    Scout m_scout;
    ScoutCommand m_scoutCommand;
    std::size_t m_scoutFrom = 0;        // the source visited last
    TimePoint m_scoutOpenedAt{};
    int m_scoutRound = 0;               // visits without a result while the core is ahead (since the last forward)
    std::array<std::int64_t, archive::MAX_SOURCES> m_lookedAt{};   // the e a scout found nothing for on the source
    std::array<TimePoint, archive::MAX_SOURCES> m_lookAgainAt{}; // the scout does not come back to an unusable source before
    std::array<int, archive::MAX_SOURCES> m_looks{};               // verdicts in a row, for the doubling
    std::array<std::int64_t, archive::MAX_SOURCES> m_unusableAt{}; // the e the source lacked or refused (0: usable)
    int m_foreignSchema = -1; // the schemaId of the last foreign head refused (the WARN line)
    std::array<std::int64_t, archive::MAX_SOURCES> m_refusalVerifiedAt{}; // the e a memo-read refusal was verified at
    bool m_switchInFlight = false;
    std::size_t m_switchTarget = 0;
    SourceCommand m_command;
    TimePoint m_sourceSince{};
    bool m_dwellRunning = false;
    TimePoint m_dwellStart{};
    std::array<int, archive::MAX_SOURCES> m_strikes{};
    std::array<int, archive::MAX_SOURCES> m_regressions{};
    std::size_t m_lastForwardSource = NO_SOURCE;
    TimePoint m_lastForwardAt{};
    TimePoint m_lastReportAt{};          // BridgeView.lastReportAt
    std::int64_t m_consumedPosition = 0; // BridgeView.consumedPosition

    // the decision wait (8.3 rows 1-3, the confirming report)
    DecisionRow m_waitRow = DecisionRow::UNDECIDED;
    bool m_confirming = false;
    Decision m_confirmDecision;
    std::int64_t m_confirmE = 0; // the e the outstanding confirmation is for (one query per (row, e))
    // the 9.6 amendment: a CORE_REFUSED retry restricts the rotation to the untried sources
    bool m_stormProbe = false;
    bool m_stormRetryPending = false;
    TimePoint m_behindRescanAt{};
    std::size_t m_rescanNext = 0; // the source the last all-behind rescan re-derived
    std::uint32_t m_degraded = 0;

    // the halt
    HaltRecord m_halt;
    bool m_rescan = false;   // a GAP re-scan sync is running (9.4 b)
    TimePoint m_nextRescanAt{};
    TimePoint m_nextHaltedQueryAt{};
    TimePoint m_haltingSince{}; // ct_bridge_tc_slowhalt (FEEDHALT_PROMPT off)

    // the verdict log
    static constexpr std::size_t VERDICT_LOG = 256;
    std::array<VerdictEvent, VERDICT_LOG> m_log{};
    std::size_t m_logHead = 0;
    std::size_t m_logSize = 0;
};

}}}

#endif
