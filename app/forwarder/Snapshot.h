#ifndef CLUSTER_TOOLS_APP_FORWARDER_SNAPSHOT_H
#define CLUSTER_TOOLS_APP_FORWARDER_SNAPSHOT_H

#include <cstdint>
#include <type_traits>

#include "cluster_tools/domain/forwarder/BookLadder.h"
#include "cluster_tools/domain/forwarder/Counters.h"
#include "cluster_tools/domain/forwarder/ResyncMachine.h"
#include "cluster_tools/domain/forwarder/TickEmitter.h"
#include "cluster_tools/runtime/IdleMode.h"

// ForwarderSnapshot - everything /health, /ready and /metrics show, written by
// the duty thread every 100 ms into the StatusBoard and read by fwd-http and main. Plain data: trivially
// copyable, no pointers, no strings; pure (WITH_AERON=OFF) so MetricsRender tests build everywhere.

namespace cluster_tools { namespace app { namespace forwarder {

// The 4.4 conjuncts of ready, one bit each (a bit SET = that conjunct fails).
namespace not_ready {
inline constexpr std::uint32_t CORE_NOT_REGISTERED = 1u << 0;
inline constexpr std::uint32_t NOT_LIVE = 1u << 1;
inline constexpr std::uint32_t ME_NOT_BOUND = 1u << 2;
inline constexpr std::uint32_t ME_EGRESS_STALE = 1u << 3;
inline constexpr std::uint32_t NO_RECENT_ANSWER = 1u << 4;
inline constexpr std::uint32_t RING_DEEP = 1u << 5;
inline constexpr std::uint32_t STOPPING = 1u << 6;
inline constexpr std::uint32_t RING_HEAD_STALE = 1u << 7; // The head waited 30 s for the ME
inline constexpr std::uint32_t CORE_NO_LEADER = 1u << 8;  // The core client awaits a new leader
inline constexpr std::uint32_t STORAGE_STARVED = 1u << 9; // An ingress publication refused for storage space
inline constexpr std::uint32_t MATCH_UNPROVED = 1u << 10; // The ME is older than the core, or not proved not to be
inline constexpr unsigned COUNT = 11;
}

inline const char *notReadyName(unsigned bit) noexcept
{
    switch (bit)
    {
        case 0: return "core_not_registered";
        case 1: return "not_live";
        case 2: return "me_not_bound";
        case 3: return "me_egress_stale";
        case 4: return "no_probe_or_resync_answer_15s";
        case 5: return "ring_depth_above_32768";
        case 6: return "stopping";
        case 7: return "ring_head_unsent_30s";
        case 8: return "core_no_leader";
        case 9: return "storage_starved";
        case 10: return "match_not_proved";
    }
    return "?";
}

// Core link (4.1) and ME link (4.2) states.
enum class CoreLink : std::uint8_t
{
    DOWN = 0,
    CONNECTING = 1,
    UNREGISTERED = 2,
    REGISTERED = 3,
};

enum class MeLink : std::uint8_t
{
    DOWN = 0,
    CONNECTING = 1,
    UNVERIFIED = 2,
    BOUND = 3,
};

// BOOK_STALE is a TICK-readiness condition: it drives forwarder_ticks_ready, /health.ticksReady
// and ForwarderTicksNotReady, never a bit of the dispatch /ready mask above.
namespace ticks_not_ready {
inline constexpr std::uint8_t NONE = 0;
inline constexpr std::uint8_t BROKEN_30S = 1;        // a ladder BROKEN for >= 30 s
inline constexpr std::uint8_t PENDING_5S = 2;        // E11 pending age >= 5 s (a stuck emitter)
inline constexpr std::uint8_t SNAPSHOT_AGE_30S = 3;  // the market's snapshots stopped (SNAPSHOT_OVERDUE_NS): its ticks are held
inline constexpr std::uint8_t MARKET_DATA_SILENT_30S = 4; // no market data frame for >= 30 s while a market is known (market 0)
inline constexpr std::uint8_t MARKET_DATA_DOWN_30S = 5;   // no market data publication of the ME leader for >= 30 s (market 0)
// The ME sends a full book of every listed market when a leader or a session starts: none since then for SNAPSHOT_OVERDUE_NS
inline constexpr std::uint8_t SNAPSHOT_MISSING_30S = 6;
inline constexpr std::uint8_t MARKET_DATA_UNREADABLE = 7; // frames this binary cannot read, until 30 s pass without one (market 0)
// Neither a frame of the ME nor an order of the core has named a market: a new exchange without one, or a stream that has
// been mute from the start. Nothing here can tell the two apart, so it is unknown, never ready (market 0). An own gauge,
// forwarder_ticks_unknown, keeps it apart from a known fault.
inline constexpr std::uint8_t NO_MARKET_NAMED = 8;
inline constexpr std::int64_t MARKET_DATA_CONNECT_NS = 30'000'000'000LL;
inline constexpr std::int64_t BROKEN_NS = 30'000'000'000LL;
inline constexpr std::int64_t PENDING_NS = 5'000'000'000LL;
}

inline const char *ticksNotReadyName(std::uint8_t condition) noexcept
{
    switch (condition)
    {
        case ticks_not_ready::NONE: return "none";
        case ticks_not_ready::BROKEN_30S: return "book_stale_broken_30s";
        case ticks_not_ready::PENDING_5S: return "book_stale_tick_pending_5s";
        case ticks_not_ready::SNAPSHOT_AGE_30S: return "book_stale_snapshot_age_30s";
        case ticks_not_ready::SNAPSHOT_MISSING_30S: return "no_snapshot_since_leader_change_30s";
        case ticks_not_ready::MARKET_DATA_SILENT_30S: return "market_data_silent_30s";
        case ticks_not_ready::MARKET_DATA_UNREADABLE: return "market_data_unreadable";
        case ticks_not_ready::MARKET_DATA_DOWN_30S: return "market_data_not_connected_30s";
        case ticks_not_ready::NO_MARKET_NAMED: return "unknown_no_market_named";
    }
    return "?";
}

// One market's ladder, trade mark and emitter slot as the render shows them (10.1, 10.2).
struct BookView
{
    std::uint8_t state = 0;              // LadderState: 0 EMPTY, 1 OK, 2 BROKEN
    std::int64_t version = 0;            // 0 when EMPTY
    std::int64_t brokenAgeMs = 0;        // 0 unless BROKEN
    std::int64_t snapshotAgeMs = -1;     // -1 never
    std::int64_t brokenNsTotal = 0;      // closed episodes plus the open one
    std::int64_t lastOfferedVersion = 0;
    std::int64_t pendingAgeMs = 0;       // E11
    std::int64_t lastTradeId = 0;
    std::uint64_t tradeMalformed = 0;
    std::uint64_t tradeOld = 0;
    domain::forwarder::LadderCounters ladder;
    domain::forwarder::TickSlotCounters tick;
};

// The ME market data stream (client/MarketDataStream.h).
struct MarketDataView
{
    bool connected = false;           // the leader's publication reaches this forwarder
    bool live = false;                // the ladders of this session may be used
    std::int64_t silentMs = 0;        // since the last accepted frame
    std::uint64_t frames = 0;
    std::uint64_t staleTerm = 0;
    std::uint64_t foreignEpoch = 0;
    std::uint64_t sessionsBehind = 0; // sessions a leader of an ended term opened
    std::uint64_t reconnects = 0;     // of such sessions
    std::uint64_t renewals = 0;       // new subscriptions because the stream was silent; the session stayed
    bool unreadable = false;
    std::uint64_t unreadableFrames = 0;
    std::uint64_t subscriptionFailures = 0;
};

struct ClusterStats
{
    std::uint8_t clientState = 0; // ClientState code
    std::uint64_t newLeaderEvents = 0;
    std::uint64_t sessionsOpened = 0;
    std::uint64_t sessionsClosed = 0;
    std::uint64_t keepAlivesSent = 0;
    std::uint64_t keepAliveFailures = 0;
    std::uint64_t connectClusterErrors = 0;
    std::int64_t clusterSessionId = -1;
    std::int64_t leadershipTermId = -1;
};

struct ForwarderSnapshot
{
    std::uint64_t sequence = 0;       // publish count (0 = never published)
    std::int64_t nowNs = 0;           // duty clock at publish
    std::uint64_t dutyHeartbeat = 0;  // the duty iteration counter at publish
    std::int64_t identity = 0;
    std::int64_t meEpoch = 0;         // bound E, 0 until bound
    char version[48] = {};
    char build[48] = {};              // The binary's source_sha (compile-time), /health.build

    bool ready = false;
    std::uint32_t notReady = 0;       // not_ready bits
    bool stopping = false;
    std::uint8_t coreLink = 0;
    std::uint8_t meLink = 0;
    bool registered = false;
    ClusterStats core;
    ClusterStats me;

    std::uint64_t registrationAccepted = 0;
    std::uint64_t registrationDuplicate = 0;
    std::uint64_t registrationRejected = 0;
    std::uint64_t registrationSends = 0;
    std::uint64_t meEpochReconnects = 0;
    bool startCheckOpen = false;          // the core's last StartCheckState shows an open check
    std::int64_t startCheckOpenAgeMs = 0; // how long, as seen by this forwarder on this core session
    bool matchProved = false;             // the ME is proved not older than the core: commands may go
    bool matchOlder = false;              // the last answers: its journal ends below the core's cursor
    std::int64_t matchOlderAgeMs = 0;
    std::int64_t matchOlderCoreCursor = 0; // the two numbers compared last
    std::int64_t matchOlderMatchHead = 0;
    std::uint64_t matchProofs = 0;
    std::uint64_t matchProofUnanswered = 0;
    std::uint64_t matchProofAnswersDropped = 0;
    std::int64_t matchProofLastUs = 0;    // from an ME leader seen to its proof
    std::int64_t meEgressAgeMs = -1;

    std::uint8_t mode = 0;
    std::int64_t cursor = 0;
    std::int64_t lastSentSeq = 0;
    std::int64_t coreHead = 0;
    std::int64_t lastResyncEndSeq = 0;
    std::int64_t resyncDurationMs = 0;
    std::int64_t headProbeAgeMs = -1;
    std::uint64_t ringDepth = 0;
    std::int64_t ringHeadAgeMs = 0;
    std::uint64_t holdSize = 0;

    domain::forwarder::ResyncCounters resync;
    domain::forwarder::ForwarderCounters counters;

    std::uint64_t aeronErrors = 0;
    std::uint64_t dutyMaxCycleUs = 0;
    std::uint64_t logDropped = 0;

    // The media driver in force (DriverMode: 1 embedded, 2 external) and whether the embedded
    // per-instance dir was a stale one reused and cleaned at start
    std::uint8_t driverMode = 0;
    std::uint64_t driverDirReclaimed = 0;
    // The idle mode in force (FWD_IDLE_MODE, runtime::IdleMode: 0 busy_spin, 1 backoff, 2 sleep)
    std::uint8_t idleMode = static_cast<std::uint8_t>(runtime::IdleMode::BACKOFF);
    // Seconds an ingress publication has been refused for storage space (closed episodes + the current one)
    std::uint64_t storageStarvedSeconds = 0;

    // The ladders / emitter slots of markets 1..highestMarket (0 before the first ME market frame), the stitcher's
    // frame-level counters and the tick readiness
    int highestMarket = 0;
    BookView books[domain::forwarder::MAX_TICK_MARKETS];
    std::uint64_t bookForeignMarket = 0;
    std::uint64_t bookMalformedNoMarket = 0;
    MarketDataView marketData;
    bool ticksReady = true;
    std::int32_t ticksNotReadyMarket = 0;   // the first market that cleared it (0: none, or the whole stream)
    std::uint8_t ticksNotReadyCondition = 0; // ticks_not_ready::*
};

static_assert(std::is_trivially_copyable_v<ForwarderSnapshot>);

}}}

#endif
