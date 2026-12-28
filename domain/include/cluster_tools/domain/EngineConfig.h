#ifndef CLUSTER_TOOLS_DOMAIN_ENGINE_CONFIG_H
#define CLUSTER_TOOLS_DOMAIN_ENGINE_CONFIG_H

#include <cstdint>
#include <string>
#include <vector>

// EngineConfig — the engine-creation config a `send-config` command puts on the wire
// (match order-schema v15, template 8), as a pure domain value with deterministic
// validation. This header knows nothing about JSON, SBE, or Aeron: parsing a config
// file into this type is an input adapter's job, encoding it onto the wire is the SBE
// adapter's job, and THIS is where the rules live.
//
// The rules mirror match's engine-side validation (EngineConfigState.invalidReason on
// match main) so the tool refuses, before anything touches the network, exactly what
// the cluster would deterministically REJECT — one vocabulary, same reasons:
//
//   impl                is array, the only book
//   maxMatchesPerOrder  in [1, INT32_MAX]
//   bookCapacity        in [1, INT32_MAX]
//   maxOrdersPerLevel   exactly 0 (the array book has no per-level cap)
//   markets             at least one; per market: marketId > 0, unique, symbol 1..16
//                       printable-ASCII chars, tickSize > 0, minPrice > 0,
//                       maxPrice > minPrice, and (maxPrice-minPrice)/tickSize+1
//                       price levels must fit an int32
//
// The v12 root fields (behaviorVersion, commandLedgerCapacity, genesisId, maxWireVersion) are
// TOOL-SIDE rules too: S1 of the engine records whatever arrives, S2 adds its structural
// rules, and this tool refuses before the wire what S2 will:
//
//   behaviorVersion         exactly 2 (the only behaviour the ME runs; 1 is retired)
//   commandLedgerCapacity   in [1, 2147483647] (the ME caps the uint32 field to Integer.MAX_VALUE,
//                           match EngineConfigState.java:186)
//   genesisId               in [1, 2^63-1] (the operator's random nonce; meEpoch := genesisId, and 0
//                           is "never set" on the int64 wire field; the tool requires the
//                           key and never generates one)
//   maxWireVersion          exactly 15 (the recorded ingress ceiling: the genesis wire floor and this build)
//
// One further rule, the engine's own (match EngineConfigState.java:175):
//
//   configVersion       in [1, 4294967294]. On the uint32 wire field 0 is
//                       indistinguishable from "field never set" and 4294967295 is
//                       the SBE null value; a recorded null could never be followed
//                       by a later version. A value outside the range fails here,
//                       never truncates in the encoder.
//
// Like the engine, validation runs on the NORMALIZED view: the engine sorts markets by
// marketId the moment a command is decoded (EngineConfigState.of), so wire order can
// never change an outcome — invalidReason() normalizes internally for the same reason.
// Callers still encode `normalized(config)` so the bytes sent match the view validated
// and the indices in any reason text.

namespace cluster_tools { namespace domain {

// Order-book implementation: the wire's EngineImpl vocabulary plus UNKNOWN for every other value, which validation
// rejects like the engine does. The value 1 was a second book; it is not used again.
enum class EngineImpl : std::uint8_t
{
    ARRAY = 0,
    UNKNOWN = 255
};

// One market's engine-creation values. Prices are fixed-point with 8 decimals, the
// convention of every price field on this wire.
struct MarketDef
{
    std::int32_t marketId = 0;
    std::string symbol;             // 1..16 printable-ASCII chars on a valid config
    std::int64_t minPrice = 0;      // the engine's basePrice
    std::int64_t maxPrice = 0;
    std::int64_t tickSize = 0;
};

// The full engine-creation config. uint32 wire fields are carried as int64 so any
// parsed/decoded value is representable without truncation; range is validation's job.
struct EngineConfig
{
    std::int64_t configVersion = 0;
    EngineImpl impl = EngineImpl::UNKNOWN;
    std::int64_t bookCapacity = 0;
    std::int64_t maxMatchesPerOrder = 0;
    std::int64_t maxOrdersPerLevel = 0;
    std::int64_t behaviorVersion = 0;         // v12 wire field 6 (uint32)
    std::int64_t commandLedgerCapacity = 0;   // v12 wire field 7 (uint32)
    std::int64_t genesisId = 0;               // v12 wire field 8 (int64)
    std::int64_t maxWireVersion = 0;          // v12 wire field 9 (uint16)
    std::vector<MarketDef> markets;
};

// The canonical form: markets sorted ascending by marketId (stable, mirroring the
// engine's normalization). Encode THIS, so the wire carries what was validated.
EngineConfig normalized(EngineConfig config);

// Deterministic structural validation of the normalized view — a pure function of the
// config's fields. Returns the empty string when the config is valid, otherwise a
// human-readable reason the engine would REJECT it (or, for the configVersion rule,
// why this tool refuses to send it).
std::string invalidReason(const EngineConfig &config);

// The most markets one engine lists.
inline constexpr std::size_t MAX_LISTED_MARKETS = 64;

// Why the running engine whose recorded config is `config` would refuse to add `market` (match
// EngineConfigState.listingRefusal, the same rules in the same order), or empty: at most MAX_LISTED_MARKETS markets; the
// next dense marketId, above every recorded one; a symbol no recorded market has; the config with the row and
// configVersion + 1 passes invalidReason(). `config` is a recorded one, so it is valid.
std::string listingRefusal(const EngineConfig &config, const MarketDef &market);

// "array" / "unknown" — the engine's impl vocabulary, for messages.
const char *implName(EngineImpl impl) noexcept;

}}

#endif
