#ifndef CLUSTER_TOOLS_APP_GENESIS_GENESIS_PLAN_H
#define CLUSTER_TOOLS_APP_GENESIS_GENESIS_PLAN_H

#include <cstdint>
#include <string>
#include <vector>

#include "cluster_tools/domain/EngineConfig.h"

// The genesis input file: one JSON document that says everything the phases send. Strict (adapters/json house
// style): every key is required unless stated, unknown and duplicate keys are refused by name, numbers are integers.
//
//   {
//     "genesisId": 7301...,                 // [1, 2^63-1], the ME meEpoch and the core genesisId (one value)
//     "catalogVersion": 1,                 // required: the version of this input; the core records the catalog (behaviour 5)
//     "gate": "HELD_FOR_GO_LIVE",           // or "OPEN_AT_GENESIS": who opens the global order-entry gate (GateMode)
//     "me": { the EngineConfig of adapters/json without "genesisId" (configVersion, impl, bookCapacity,
//             maxMatchesPerOrder, maxOrdersPerLevel, behaviorVersion, commandLedgerCapacity, maxWireVersion,
//             markets[{marketId, symbol, minPrice, maxPrice, tickSize}]) },
//     "core": { "markets": [{marketId, symbol, baseAssetId, quoteAssetId, tickSize, minPrice, maxPrice, lotSize}],
//               "assets":  [{assetId, code, scale}] },
//     "risk": { "configVersion": 1,
//               "markets": [{marketId, minQuantity, maxQuantity, minNotional, maxNotional, priceCollarBps,
//                            maxOrdersPerSec, maxOrdersPerMin, maxOpenOrders, maxPositionPerMarket,
//                            marketBuySlippageBps}] },
//     "limits": { "configVersion": 1, "requestTtlMs": 900000, "requestPerUserCap": 2048,
//                 "orderEventRingCapacity": 65536 },          // required, every key: the plan sets the record
//     "funding": [{userId, assetId, amount, requestIdHigh, requestIdLow}]
//   }
//
// A genesis sends one CoreConfig on a virgin ledger. The ME uses behaviour 2 and order schema 14.

namespace cluster_tools { namespace app { namespace genesis {

// The version of this input file ("catalogVersion"), declared as genesis-input in the package manifest
// (.github/scripts/package.py reads this line).
inline constexpr std::int64_t GENESIS_INPUT_VERSION = 1;
inline constexpr std::uint32_t CORE_GENESIS_CONFIG_VERSION = 1; // the one CoreConfig of a genesis
inline constexpr std::uint32_t CORE_BEHAVIOR = 5;               // the core runs behaviour 5 only (the recorded catalog)
inline constexpr std::int64_t CORE_SNAPSHOT_LAYOUT = 12;        // the one snapshot layout of such a core (/health layouts=)
inline constexpr std::int32_t CATALOG_MAX_MARKETS = 64;
inline constexpr std::int32_t CATALOG_MAX_ASSETS = 64;
inline constexpr std::uint16_t CORE_MAX_WIRE_VERSION = 14;
inline constexpr std::int64_t ME_GENESIS_BEHAVIOR = 2;          // the ME runs behaviour 2 only
inline constexpr std::int64_t ME_MAX_WIRE_VERSION = 14;         // order schema 14: the ME drops every earlier header

// The one asset scale the core records: CoreConfigStateMachine.SCALE (core CoreConfigStateMachine.java:40); any other
// scale makes the CoreConfig INVALID.
inline constexpr std::int64_t CORE_ASSET_SCALE = 8;
// The highest basis-point value of the risk collar and the market-buy slippage: 100% (core MarketRisk.valid).
inline constexpr std::int64_t MAX_BPS = 10'000;

inline constexpr std::int32_t MAX_ORDER_EVENT_RING_CAPACITY = 11'184'810; // CoreLimitsSet: the core refuses above

struct CoreMarket
{
    std::int32_t marketId = 0;
    std::string symbol;
    std::int32_t baseAssetId = 0;
    std::int32_t quoteAssetId = 0;
    std::int64_t tickSize = 0;
    std::int64_t minPrice = 0;
    std::int64_t maxPrice = 0;
    std::int64_t lotSize = 0;
    bool operator==(const CoreMarket &) const = default;
};

struct CoreAsset
{
    std::int32_t assetId = 0;
    std::string code;
    std::uint8_t scale = 0;
    bool operator==(const CoreAsset &) const = default;
};

struct RiskRow
{
    std::int32_t marketId = 0;
    std::int64_t minQuantity = 0;
    std::int64_t maxQuantity = 0;
    std::int64_t minNotional = 0;
    std::int64_t maxNotional = 0;
    std::uint32_t priceCollarBps = 0;
    std::int32_t maxOrdersPerSec = 0;
    std::int32_t maxOrdersPerMin = 0;
    std::int32_t maxOpenOrders = 0;
    std::int64_t maxPositionPerMarket = 0;
    std::uint32_t marketBuySlippageBps = 0;
};

struct Limits
{
    std::uint32_t configVersion = 0;
    std::int64_t requestTtlMs = 0;
    std::int32_t requestPerUserCap = 0;
    std::int32_t orderEventRingCapacity = 0;
};

struct Funding
{
    std::int64_t userId = 0;
    std::int32_t assetId = 0;
    std::int64_t amount = 0;
    std::int64_t requestIdHigh = 0;
    std::int64_t requestIdLow = 0;
};

// Who opens the core's global order-entry gate. OPEN_AT_GENESIS: core_genesis sends the ADMIN OPEN itself (a fresh
// cluster trades once the genesis is done). HELD_FOR_GO_LIVE: core_genesis leaves the gate SUSPENDED with exactly the
// GENESIS reason, and `open_gate` sends the one ADMIN OPEN later (a go-live approval). Required in the input, no
// default: every verb judges the same cluster with the same rule, so it travels with the one document all of them read.
enum class GateMode : std::uint8_t
{
    OPEN_AT_GENESIS,
    HELD_FOR_GO_LIVE,
};

const char *gateModeName(GateMode mode) noexcept;

struct GenesisPlan
{
    std::int64_t genesisId = 0;
    GateMode gate = GateMode::OPEN_AT_GENESIS; // always set by parsePlan from the required "gate" key
    domain::EngineConfig me;          // normalized, genesisId = genesisId
    std::vector<CoreMarket> markets;  // ascending marketId
    std::vector<CoreAsset> assets;    // ascending assetId
    std::uint32_t riskConfigVersion = 0;
    std::vector<RiskRow> risk;        // ascending marketId
    Limits limits;
    std::vector<Funding> funding;     // in document order (the order the deposits are sent)
};

struct PlanResult
{
    GenesisPlan plan;
    std::vector<std::string> errors; // every problem found, in document order
    bool ok() const { return errors.empty(); }
};

PlanResult parsePlan(const std::string &text);

}}}

#endif
