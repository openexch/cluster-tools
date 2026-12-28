#ifndef CLUSTER_TOOLS_DOMAIN_BRIDGE_TYPES_H
#define CLUSTER_TOOLS_DOMAIN_BRIDGE_TYPES_H

// The bridge domain's value types: the egress the core sends the bridge, the fence
// triggers, the offer outcome maps the client's OfferStatus onto, the staged trade, the source commands,
// the state, halt, fatal and degraded codes and the read-only view renders. Pure: no SBE, no Aeron.

#include "cluster_tools/archive/ArchiveMetrics.h"
#include "cluster_tools/archive/Follow.h"

#include <array>
#include <cstddef>
#include <cstdint>

namespace cluster_tools { namespace domain { namespace bridge {

using archive::TimePoint;

// The wire FeedHaltReason of a FeedHalt the bridge sends and of a report's haltReason.
enum class HaltReason : std::uint8_t
{
    NONE = 0,
    GAP = 1,
    EPOCH_MISMATCH = 2,
    SOURCE_SCHEMA = 3,
    SOURCE_UNBOUND = 4,
    SETTLE_REFUSED = 5,
    CORE_BEHIND = 6 // the core lost a part of its own log: only ever reported, never sent, never cleared by a bridge
};
const char *haltReasonName(HaltReason reason) noexcept;

// The wire SettleRejectReason (money v7). Raw bytes are kept in the structs below; this names the codes.
enum class RejectReason : std::uint8_t
{
    UNKNOWN_MARKET = 0,
    INVALID_PRICE,
    INVALID_QUANTITY,
    NOTIONAL_OVERFLOW,
    INVALID_PARTY,
    TRADE_GAP = 5,
    FEED_GAP = 6,
    ME_EPOCH_MISMATCH = 7,
    FEED_UNBOUND = 8,
    LANE_DIFFERS = 9, // a record of this bridge is not the one the core applied: it books nothing more from this bridge
    OTHER = 255
};

// FeedPositionReport 17. Raw bytes for the two enum-like fields: validation is the
// domain's (7.2), never a decode exception.
// The core compares a copy with what it applied for its newest records only: a seq s is held while cursor - s is below this.
inline constexpr std::int64_t CORE_COMPARE_WINDOW = 65'536;

struct FeedPositionReport
{
    std::int64_t correlationId = 0;
    std::int64_t consumePosition = 0;
    std::int64_t lastAppliedTradeId = 0;
    bool journalEnabled = false;
    std::int64_t meEpoch = 0;
    std::int64_t lastAppliedJournalSeq = 0;
    bool feedHalted = false;          // derived from feedHaltedRaw == 1 (kept for readers)
    std::uint8_t haltReasonRaw = 0;
    std::uint8_t feedHaltedRaw = 0;   // the raw BoolFlag byte: 2..255 is invalid, never `true`
    // Records at or below the cursor, from any bridge, that were not the ones the core applied. It only grows; a lower
    // count is another core history. The last one's seq and the identity its sender registered with.
    std::int64_t differingDuplicates = 0;
    std::int64_t lastDifferingSeq = 0;
    std::int64_t lastDifferingIdentity = 0;
    // The highest seq at or below the cursor whose record the core knows: it compares a copy of that one. It is the cursor,
    // except behind records that an operator skipped. 0: none.
    std::int64_t lastComparableSeq = 0;
};

// SettleRejected 114: the core's refusal of a feed entry, ORIGIN egress of the bridge session. For a feed entry
// the core fills tradeId = marketId = journalPosition = the entry's journalSeq and `detail` = c + 1 (a gap) or the
// bound epoch (a foreign epoch).
struct SettleRejected
{
    std::int64_t tradeId = 0;
    std::int32_t marketId = 0;
    std::int64_t journalPosition = 0;
    std::uint8_t reasonRaw = 0;
    std::int64_t detail = 0;
};

// AdminAck 110 (the domain reads the acks of its FeedHalt 66; the app reads the RegisterSession 80 ones).
struct AdminAck
{
    std::int64_t correlationId = 0;
    std::uint16_t refTemplateId = 0;
    std::uint8_t resultRaw = 0; // AdminResult: ACCEPTED 0, DUPLICATE 1, REJECTED 2, ADOPTED 3, STALE 4
    std::uint8_t reason = 0;
};

inline constexpr std::uint8_t ADMIN_ACCEPTED = 0;
inline constexpr std::uint8_t ADMIN_DUPLICATE = 1;
inline constexpr std::uint8_t ADMIN_REJECTED = 2;

enum class FenceTrigger : std::uint8_t
{
    NEW_LEADER,
    SESSION_REESTABLISHED,
    SETTLE_REJECTED_GAP,
    SETTLE_REJECTED_UNBOUND,
    SETTLE_REJECTED_EPOCH,
    SETTLE_REJECTED_DIFFERS,
    REPORT_LOSS,
    REPORT_EPOCH_CHANGED,
    REPORT_CURSOR_REGRESSED,
    REPORT_DIFFERS, // the core's count of differing records changed
    LANE_AHEAD,
    COUNT
};
const char *fenceTriggerName(FenceTrigger trigger) noexcept;
// A refusal fence (9.6): the only fences the storm guard counts.
constexpr bool isRefusalFence(FenceTrigger t) noexcept
{
    return FenceTrigger::SETTLE_REJECTED_GAP == t || FenceTrigger::SETTLE_REJECTED_UNBOUND == t ||
        FenceTrigger::SETTLE_REJECTED_EPOCH == t || FenceTrigger::REPORT_LOSS == t;
}

// The client's OfferStatus as the domain sees it (the app maps: OK; BACK_PRESSURED, NOT_CONNECTED, NOT_READY ->
// RETRY; CLOSED, MAX_POSITION_EXCEEDED -> CLOSED; TRANSPORT_ERROR -> REFUSED).
enum class OfferOutcome : std::uint8_t
{
    OK,
    RETRY,   // back-pressure, not connected, not ready
    CLOSED,  // closed, max position: reconnects
    REFUSED  // transport error: a frame the client cannot send
};

inline constexpr std::size_t TRADE_RECORD_LENGTH = 117; // schema 4 header 8 + Trade block 109

struct StagedTrade
{
    std::uint8_t record[TRADE_RECORD_LENGTH];
    std::int64_t seq;
    std::int64_t startPosition;
    std::int64_t endPosition;
    std::uint16_t source;
    std::uint32_t keyIndex;
};

enum class SourceCommandKind : std::uint8_t
{
    NONE,
    SWITCH,
    REATTACH
};

struct SourceCommand
{
    SourceCommandKind kind = SourceCommandKind::NONE;
    std::size_t index = 0;
};

// What the source set does with the scout, executed every iteration BEFORE the SourceCommand, in this order.
struct ScoutCommand
{
    bool adopt = false;    // the scout is the followed source from now on; the old one is released
    bool close = false;
    bool open = false;     // beside the followed source, at `index`
    bool reattach = false; // rewind the scout to its memo
    std::size_t index = 0;

    bool any() const noexcept { return adopt || close || open || reattach; }
};

enum class State : std::uint8_t
{
    DOWN,
    SYNCING,
    STREAMING,
    HALTING,
    HALTED
};
const char *stateName(State state) noexcept;

enum class BridgeHalt : std::uint8_t
{
    NONE,
    GAP,
    EPOCH_MISMATCH,
    SOURCE_SCHEMA,
    CORE_REFUSED,
    CORE_BEHIND, // the core reports haltReason CORE_BEHIND: the bridge waits until the core reports another state
    CORE_COMPARES_NOTHING // the core has applied records and knows none of them, so no journal can be compared with it
};
const char *bridgeHaltName(BridgeHalt halt) noexcept;

enum class Fatal : std::uint8_t
{
    NONE,
    FEEDHALT_REJECTED,
    ENCODER_OVERFLOW,
    OFFER_REFUSED
};
const char *fatalName(Fatal fatal) noexcept;

enum class Degraded : std::uint32_t
{
    NONE = 0,
    NO_REACHABLE_SOURCE = 1,
    NO_SOURCE_BEYOND_E = 2,
    HOLE_WITH_LAGGING_SOURCE = 4,
    REPORT_INVALID = 8,
    REPORT_TIMEOUT = 16
};

constexpr std::uint32_t bit(Degraded d) noexcept
{
    return static_cast<std::uint32_t>(d);
}

// What /health reports next to the halt reason (additive "haltDetail" key).
enum class HaltDetail : std::uint8_t
{
    NONE,
    FOREIGN_JOURNAL_HEAD, // a SOURCE_SCHEMA halt whose every source refused the first frame of its read (wipe required)
    CURSOR_ENTRY_DIFFERS  // the source holds another record at the core's cursor than the core applied: two histories
};
const char *haltDetailName(HaltDetail detail) noexcept;

// Read by for /health, /ready, logs (copied; single writer, the duty thread B).
struct BridgeView
{
    State state = State::DOWN;
    BridgeHalt halt = BridgeHalt::NONE; // the halt in force (also a kept halt while DOWN or re-syncing)
    HaltReason coreMirror = HaltReason::NONE;
    std::int64_t syncEpoch = 0;
    std::int64_t cursor = 0;   // C of the last report
    std::int64_t last = 0;     // the forward rule's last
    std::int64_t expected = 0; // e = last + 1
    std::size_t attached = 0;
    bool reportThisTerm = false;
    std::uint32_t degraded = 0;
    std::size_t ringDepth = 0;
    std::size_t staged = 0;
    TimePoint lastForwardAt{};
    Fatal fatal = Fatal::NONE;
    // (additive, read-only; bits 4 and 8):
    TimePoint lastReportAt{};       // the domain's time of its last accepted report (reset by onSessionDown)
    std::int64_t consumedPosition = 0; // the follower's consumed replay position as the domain last saw it
                                       // (JournalFrame.endPosition of an accepted frame, AttachInfo.from)
    // (additive): the cursor the current sync started from (a lane_ahead fence moves it: progress, 3.6)
    std::int64_t syncCursor = 0;
    // (additive): FOREIGN_JOURNAL_HEAD while the halt in force is a foreign journal head
    HaltDetail haltDetail = HaltDetail::NONE;
    // Per source: why its archive gives no record for now (NONE: it does)
    std::array<archive::ArchiveWait, archive::MAX_SOURCES> archiveWaits{};
};

// One source verdict (8.1), logged once per (source, e, kind); the app drains them into the log.
enum class VerdictKind : std::uint8_t
{
    UNKNOWN,
    HOLED,
    BAD,
    FOREIGN_EPOCH,
    BEHIND,
    UNREACHABLE,
    REFUSED_STATIC
};
const char *verdictName(VerdictKind kind) noexcept;

// BAD detail labels (bridge_source_bad_total{reason}): the 4.4 refusal labels first, then the domain's own.
enum class BadReason : std::uint8_t
{
    REFUSAL_FRAGMENTED,
    REFUSAL_LENGTH,
    REFUSAL_SCHEMA,
    REFUSAL_TEMPLATE,
    REFUSAL_BLOCK,
    REFUSAL_FRAME_LENGTH,
    REFUSAL_HEAD,
    HEAD_NOT_CONFIG,
    SEQ_REGRESSION,
    FOREIGN_EPOCH,
    MALFORMED_EXTENT,
    STALE_EPOCH_PREFIX, // A foreign-epoch frame before any own-epoch frame of the read
    FOREIGN_JOURNAL_HEAD, // The first frame of a read refused SCHEMA (a journal of another schema)
    OTHER_HISTORY, // the source's record at the core's cursor is not the one the core applied
    COUNT
};
const char *badReasonLabel(BadReason reason) noexcept;

struct VerdictEvent
{
    std::size_t source = 0;
    std::int64_t e = 0;
    VerdictKind kind = VerdictKind::UNKNOWN;
    BadReason bad = BadReason::COUNT;  // for BAD and FOREIGN_EPOCH
    std::int64_t seq = 0;              // HOLED seen, BAD/FOREIGN seq
    std::int64_t epoch = 0;            // FOREIGN_EPOCH
    archive::FaultKind fault = archive::FaultKind::NONE; // UNREACHABLE
};

}}}

#endif
