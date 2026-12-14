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
// The core genesis is one CoreConfig: configVersion CORE_GENESIS_CONFIG_VERSION at CORE_GENESIS_BEHAVIOR (the only
// behaviour the core runs, ADOPTed directly on a virgin ledger) with the genesisId and the core tables. The ME record
// is behaviour 2 (the only behaviour the ME runs) at maxWireVersion 13 (order schema 13, the ME's wire floor).

namespace cluster_tools { namespace app { namespace genesis {

inline constexpr std::uint32_t CORE_GENESIS_CONFIG_VERSION = 1; // the one CoreConfig of a genesis
inline constexpr std::uint32_t CORE_GENESIS_BEHAVIOR = 4;       // ADOPTed directly: the core runs behaviour 4 only
inline constexpr std::int64_t ME_GENESIS_BEHAVIOR = 2;          // the ME runs behaviour 2 only
inline constexpr std::int64_t ME_MAX_WIRE_VERSION = 13;         // order schema 13: the ME drops every earlier header

// The core runs markets 1..Market.MAX_ID only (core-common Market.MAX_ID = 5, the one source of the bound: the order
// engine's markets and the per-user risk slots derive from it). The core refuses a CoreConfig marketId above it and a
// RiskConfigSet for a higher id is UNKNOWN_MARKET, so every marketId of the input (core.markets, risk.markets,
// me.markets) is refused outside [1, CORE_MAX_MARKET_ID].
inline constexpr std::int32_t CORE_MAX_MARKET_ID = 5;
// The one asset scale the core records: CoreConfigStateMachine.SCALE (core CoreConfigStateMachine.java:40); any other
// scale makes the CoreConfig INVALID.
inline constexpr std::int64_t CORE_ASSET_SCALE = 8;
// The highest basis-point value of the risk collar and the market-buy slippage: 100% (core MarketRisk.valid).
inline constexpr std::int64_t MAX_BPS = 10'000;

// The core's compiled tables. After it ADOPTs a CoreConfig, every core node cross-checks the recorded tables against
// the ones compiled into its jar (core CoreConfigStateMachine.crossCheck) and halts on any difference: exactly these
// five markets (core-common Market.ALL: id, symbol, base and quote asset id) and these six assets (core-common Asset:
// the enum order is the asset id, the name the code). The genesis input must carry them exactly, so a genesis that
// would halt the core after its ADOPT is refused before anything is sent.
struct CompiledMarket
{
    std::int32_t marketId;
    const char *symbol;
    std::int32_t baseAssetId;
    std::int32_t quoteAssetId;
};
inline constexpr CompiledMarket CORE_COMPILED_MARKETS[] = {
    { 1, "BTC-USD", 1, 0 },
    { 2, "ETH-USD", 2, 0 },
    { 3, "SOL-USD", 3, 0 },
    { 4, "XRP-USD", 4, 0 },
    { 5, "DOGE-USD", 5, 0 },
};
struct CompiledAsset
{
    std::int32_t assetId;
    const char *code;
};
inline constexpr CompiledAsset CORE_COMPILED_ASSETS[] = {
    { 0, "USD" }, { 1, "BTC" }, { 2, "ETH" }, { 3, "SOL" }, { 4, "XRP" }, { 5, "DOGE" },
};
static_assert(sizeof(CORE_COMPILED_MARKETS) / sizeof(CORE_COMPILED_MARKETS[0]) == CORE_MAX_MARKET_ID,
    "the core compiles one market per id 1..CORE_MAX_MARKET_ID");

inline constexpr std::int32_t MAX_ORDER_EVENT_RING_CAPACITY = 11'184'810; // CoreLimitsSet (money v12): the core refuses above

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
};

struct CoreAsset
{
    std::int32_t assetId = 0;
    std::string code;
    std::uint8_t scale = 0;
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
