#ifndef CLUSTER_TOOLS_DOMAIN_FORWARDER_BOOK_LADDER_H
#define CLUSTER_TOOLS_DOMAIN_FORWARDER_BOOK_LADDER_H

#include <cstdint>

#include "cluster_tools/domain/forwarder/MarketData.h"

// BookLadder - the per-market top-20 ladder the forwarder stitches from the ME's BookSnapshot 22 / BookDelta 25
// stream, the per-market TradeMark from LastTrade 30, and the BookStitcher that routes decoded frames to the market's
// ladder (4.2 market range, malformed without a market) and empties every ladder when an ME session ends or a new
// leadership term begins (4.1 rule 6). Pure: no Aeron, no SBE, no allocation after construction, no wall clock (every
// `nowNs` is handed in by the duty cycle).
//
// Heap only, a restart starts EMPTY. An OK ladder equals the ME's visible top-20 at `version`; a ladder that
// cannot prove that is BROKEN and emits nothing. 4.2: the frame validation rule (validateBookFrame /
// validateTradeFrame, MarketData.cpp) is applied in every state before any state rule. 4.1 rule 5: BROKEN is never a
// latch, the next well-formed snapshot of the market that is not OLD clears it.

namespace cluster_tools { namespace domain { namespace forwarder {

enum class LadderState : std::uint8_t
{
    EMPTY = 0, // no versioned state known: no snapshot yet (start, session end, new term), or the ME says the market
               // never had an order (rule U); hasSnapshot() tells the two apart
    OK = 1,    // equals the ME's visible top-20 at `version`
    BROKEN = 2 // the chain cannot be trusted; only a snapshot leaves it
};

enum class BreakCause : std::uint8_t
{
    NONE = 0,
    FROM_MISMATCH, // 4.1 rule 3: a delta whose fromVersion is not the ladder's version
    LEVEL_OP,      // 4.1 rule 2: NEW of a present price, UPDATE / DELETE of an absent one
    DEPTH,         // 4.1 rule 2: more than 20 levels on a side at the frame end (or no slot left mid frame)
    CROSSED,       // 4.1 rule 2 / E9: bestBid >= bestAsk with both sides non-empty
    MALFORMED,     // 4.2: a malformed 22 / 25 of this market (also an unordered snapshot)
    COUNT
};

const char *nameOf(LadderState state) noexcept;
const char *nameOf(BreakCause cause) noexcept;

// What a frame did to a ladder (the caller's touched set and the per-template counters of 10.1 come from it).
enum class LadderOutcome : std::uint8_t
{
    SNAPSHOT_APPLIED,  // rule 1: the ladder is OK at the frame's bookVersion
    DELTA_APPLIED,     // rule 2
    UNVERSIONED,       // rule U: the ladder is EMPTY
    IGNORED,           // rule 4: a delta while EMPTY or BROKEN
    OLD,               // a frame from before the ladder's version; nothing changed, not even its age
    BROKE              // rules 2, 3 or 4.2: the ladder is BROKEN (breakCause says why)
};

struct LadderCounters
{
    std::uint64_t snapshots = 0;                                      // forwarder_book_frames_total{template="22"}
    std::uint64_t deltas = 0;                                         // forwarder_book_frames_total{template="25"}
    std::uint64_t ignored = 0;                                        // forwarder_book_frames_ignored_total
    std::uint64_t chainBreaks[static_cast<unsigned>(BreakCause::COUNT)] = {}; // forwarder_book_chain_breaks_total{cause}
    std::uint64_t recoveries = 0;                                     // forwarder_book_recoveries_total (BROKEN -> OK)
    std::uint64_t old = 0;                                            // forwarder_book_old_frames_total
    std::uint64_t unversioned = 0;                                    // forwarder_book_unversioned_total (rule U)
    std::int64_t brokenNsTotal = 0;                                   // forwarder_book_broken_seconds_total (closed episodes)

    std::uint64_t breaks(BreakCause c) const noexcept { return chainBreaks[static_cast<unsigned>(c)]; }
    std::uint64_t breaksTotal() const noexcept
    {
        std::uint64_t sum = 0;
        for (auto v : chainBreaks)
        {
            sum += v;
        }
        return sum;
    }
};

class BookLadder
{
public:
    BookLadder() noexcept = default;

    // A decoded 22 or 25 of THIS market (the stitcher routed it; the frame's marketId is not re-checked here).
    // Validation (4.2) first in every state, then the rule of 4.1 for the frame's template and the ladder's state.
    // Old frames: within one session and term the versions of a market only rise, but a reader that came back on its old
    // address can still receive the backlog of the stream it had before, after the first frames of the new one. A
    // snapshot below the ladder's version, or a delta that ends at or below it, is that backlog: OLD. It also does not
    // repair a BROKEN ladder, which keeps its last good version. A snapshot AT the version is the periodic one: it
    // renews the age and changes nothing else. Versions may start lower after reset(), and only there.
    LadderOutcome apply(const BookFrame &frame, std::int64_t nowNs) noexcept;

    // 4.1 rule 6: EMPTY, contents and version gone, counters kept. Closes a BROKEN episode. Whoever owns the ladder calls
    // it on every new session, leadership term and epoch: a member that restarted can lead with lower versions.
    void reset(std::int64_t nowNs) noexcept;

    // E9 (TickEmitter): a candidate the stitcher itself produced failed validation. The ladder becomes BROKEN with
    // `cause`; contents discarded; counted as a chain break like any other.
    void breakFor(BreakCause cause, std::int64_t nowNs) noexcept;

    LadderState state() const noexcept { return m_state; }
    BreakCause breakCause() const noexcept { return m_cause; }
    std::int64_t version() const noexcept { return m_version; } // 0 when EMPTY; the last good version while BROKEN
    int bidCount() const noexcept { return m_bidCount; }
    int askCount() const noexcept { return m_askCount; }
    const BookLevel &bid(int i) const noexcept { return m_bids[i]; } // i < bidCount(), best first
    const BookLevel &ask(int i) const noexcept { return m_asks[i]; }
    std::int64_t bestBid() const noexcept { return m_bidCount > 0 ? m_bids[0].price : 0; }
    std::int64_t bestAsk() const noexcept { return m_askCount > 0 ? m_asks[0].price : 0; }

    // 0 when not BROKEN; else nowNs - the entry into BROKEN.
    std::int64_t brokenAgeNs(std::int64_t nowNs) const noexcept;
    // False until the first accepted snapshot after the start or a reset(), one of version 0 with no levels included.
    bool hasSnapshot() const noexcept { return m_lastSnapshotNs >= 0; }
    // -1 while !hasSnapshot(); else nowNs - the last accepted snapshot.
    std::int64_t snapshotAgeNs(std::int64_t nowNs) const noexcept;
    // The market's snapshots stopped (SNAPSHOT_OVERDUE_NS). Deltas do not help: they need the snapshots as an anchor.
    bool snapshotOverdue(std::int64_t nowNs) const noexcept { return snapshotAgeNs(nowNs) >= SNAPSHOT_OVERDUE_NS; }
    // brokenNsTotal plus the open BROKEN episode, for the render (10.1 forwarder_book_broken_seconds_total).
    std::int64_t brokenNsIncludingOpen(std::int64_t nowNs) const noexcept;
    const LadderCounters &counters() const noexcept { return m_counters; }

#ifdef CT_TEST_SEAMS
    // Test builds only: load an arbitrary (possibly defective) OK ladder without validation, so the emitter's own
    // validation (E9) can be exercised against a state the ladder's rules would never produce.
    void adoptUnchecked(const BookLevel *bids, int nBids, const BookLevel *asks, int nAsks, std::int64_t version) noexcept;
#endif

private:
    LadderOutcome applySnapshot(const BookFrame &f, std::int64_t nowNs) noexcept;
    LadderOutcome applyDelta(const BookFrame &f, std::int64_t nowNs) noexcept;
    bool applyChange(const BookChange &c) noexcept; // false = LEVEL_OP or DEPTH (m_pendingCause set)
    LadderOutcome enterBroken(BreakCause cause, std::int64_t nowNs) noexcept;
    void leaveBroken(std::int64_t nowNs) noexcept;
    static bool sideOrdered(const BookLevel *levels, int n, bool descending) noexcept;
    bool crossed() const noexcept;

    BookLevel m_bids[LADDER_SLOTS] = {};
    BookLevel m_asks[LADDER_SLOTS] = {};
    int m_bidCount = 0;
    int m_askCount = 0;
    std::int64_t m_version = 0;
    LadderState m_state = LadderState::EMPTY;
    BreakCause m_cause = BreakCause::NONE;
    BreakCause m_pendingCause = BreakCause::NONE;
    std::int64_t m_brokenSinceNs = 0;
    std::int64_t m_lastSnapshotNs = -1;
    LadderCounters m_counters;
};

// Section 5: the highest tradeId seen in the market with its price. Rides on ticks only. Trade ids come from the ME's
// log, so the mark holds for the whole epoch: across terms and sessions, and when a new leader does not know it.
class TradeMark
{
public:
    std::int64_t tradeId() const noexcept { return m_tradeId; }
    std::int64_t price() const noexcept { return m_price; }

    // A well-formed 30 (the stitcher validated it): max by tradeId; an older or repeated trade is a no-op.
    void onTrade(const TradeFrame &frame) noexcept
    {
        if (frame.tradeId > m_tradeId)
        {
            m_tradeId = frame.tradeId;
            m_price = frame.price;
        }
    }
    void reset() noexcept
    {
        m_tradeId = 0;
        m_price = 0;
    }

private:
    std::int64_t m_tradeId = 0;
    std::int64_t m_price = 0;
};

// The ladders and trade marks of every market the ME can have (ids 1..64), the routing of 4.2 and the reset of 4.1 rule 6.
class BookStitcher
{
public:
    struct Counters
    {
        std::uint64_t foreignMarket = 0;                 // forwarder_book_foreign_market_total (id outside 1..64)
        std::uint64_t malformedNoMarket = 0;             // forwarder_book_malformed_total (no readable market)
        std::uint64_t tradeMalformed[MAX_TICK_MARKETS] = {}; // forwarder_trade_malformed_total{market}
        std::uint64_t trades[MAX_TICK_MARKETS] = {};         // well-formed 30
        std::uint64_t tradeOld[MAX_TICK_MARKETS] = {};       // forwarder_trade_old_total{market}: below the known trade, dropped
    };

    // The highest market id a frame has named since the start, 0 before the first one. Ids are dense, so the markets
    // are 1..highestMarket(); a market added while the process runs is known from its first frame. It never goes back:
    // a session end empties the ladders, not the set of markets.
    int highestMarket() const noexcept { return m_highestMarket; }
    static bool marketInRange(std::int32_t marketId) noexcept { return marketId >= 1 && marketId <= MAX_TICK_MARKETS; }

    // Routes a decoded 22 / 25. Returns the 1-based market whose ladder was touched (applied, broke, unversioned,
    // ignored or old), or 0 when the frame was dropped before any ladder (foreign market, no readable market).
    int onBookFrame(const BookFrame &frame, std::int64_t nowNs, LadderOutcome *outcome = nullptr) noexcept;
    // Routes a decoded 30: a malformed frame is dropped whole (counted), a foreign market is counted, a trade
    // below the known one is dropped (counted), else the mark moves. Returns the 1-based market, or 0 when dropped.
    int onTradeFrame(const TradeFrame &frame) noexcept;
    // 4.1 rule 6: every ladder EMPTY. The marks stay (TradeMark).
    void resetLadders(std::int64_t nowNs) noexcept;

    BookLadder &ladder(int market) noexcept { return m_ladders[market - 1]; }
    const BookLadder &ladder(int market) const noexcept { return m_ladders[market - 1]; }
    TradeMark &mark(int market) noexcept { return m_marks[market - 1]; }
    const TradeMark &mark(int market) const noexcept { return m_marks[market - 1]; }
    const Counters &counters() const noexcept { return m_counters; }

private:
    void seen(int market) noexcept
    {
        if (market > m_highestMarket)
        {
            m_highestMarket = market;
        }
    }

    int m_highestMarket = 0;
    BookLadder m_ladders[MAX_TICK_MARKETS];
    TradeMark m_marks[MAX_TICK_MARKETS];
    Counters m_counters;
};

}}}

#endif
