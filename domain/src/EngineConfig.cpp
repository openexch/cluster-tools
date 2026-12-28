#include "cluster_tools/domain/EngineConfig.h"

#include <algorithm>
#include <climits>
#include <cstdlib>
#include <string>

namespace cluster_tools { namespace domain {

namespace
{
// Seamed test build only (ct_domain_seamed): CT_TEST_DISABLE_GENESIS_ID_POSITIVE=1 reverts the rule to the old
// "== 0 only" (the RED of domain.engine_config_negative_controls).
#ifdef CT_TEST_SEAMS
bool genesisIdRuleReverted() noexcept
{
    static const bool reverted = nullptr != std::getenv("CT_TEST_DISABLE_GENESIS_ID_POSITIVE");
    return reverted;
}
#else
constexpr bool genesisIdRuleReverted() noexcept
{
    return false;
}
#endif
}

namespace
{

// INT32_MAX is the engine's cap for the count-like fields, commandLedgerCapacity included
// (EngineConfigState.invalidReason bounds them to Integer.MAX_VALUE).
// configVersion stops one below: 4294967295 is the SBE uint32 null value, and the ME refuses it
// (match EngineConfigState.java:61 UINT32_MAX_VALUE = 4294967294, applied to configVersion at :175).
constexpr std::int64_t CONFIG_VERSION_MAX = 4294967294LL;
constexpr std::int64_t INT32_MAX_VALUE = INT32_MAX;
// The one ingress wire version this tool can name as a ceiling: order schema 15, the wire floor of the clean
// genesis (the ME drops every earlier header) and the version this build is generated from.
constexpr std::int64_t WIRE_VERSION = 15;
// The one behaviour the ME runs: behaviour 1 is retired and no behaviour above 2 exists.
constexpr std::int64_t BEHAVIOR_VERSION = 2;

std::string marketAt(std::size_t index, const MarketDef &market)
{
    return "markets[" + std::to_string(index) + "] (marketId=" +
        std::to_string(market.marketId) + ")";
}

}

EngineConfig normalized(EngineConfig config)
{
    // Stable, like the engine's normalization (EngineConfigState.of): equal marketIds
    // keep their relative order, so the duplicate check names the same entry.
    std::stable_sort(config.markets.begin(), config.markets.end(),
        [](const MarketDef &a, const MarketDef &b)
        {
            return a.marketId < b.marketId;
        });
    return config;
}

std::string invalidReason(const EngineConfig &config)
{
    // The engine's rule (see the header): 0 is unset on the uint32 wire field and 4294967295 is its null value.
    if (config.configVersion < 1 || config.configVersion > CONFIG_VERSION_MAX)
    {
        return "configVersion=" + std::to_string(config.configVersion) +
            " must be in [1, " + std::to_string(CONFIG_VERSION_MAX) +
            "] (0 is unset and 4294967295 is the null value of the uint32 wire field)";
    }

    // The v12 root fields: tool-side, refused here as the engine refuses them. No defaults anywhere: a zero here is a
    // missing key upstream.
    if (BEHAVIOR_VERSION != config.behaviorVersion)
    {
        return "behaviorVersion=" + std::to_string(config.behaviorVersion) + " must be " +
            std::to_string(BEHAVIOR_VERSION) + " (the only behaviour the ME runs; behaviour 1 is retired)";
    }
    // The ME's own bound (match EngineConfigState.java:186): the uint32 wire field is capped to Integer.MAX_VALUE.
    if (config.commandLedgerCapacity < 1 || config.commandLedgerCapacity > INT32_MAX_VALUE)
    {
        return "commandLedgerCapacity=" + std::to_string(config.commandLedgerCapacity) +
            " must be in [1, " + std::to_string(INT32_MAX_VALUE) + "]";
    }
    // genesisId in [1, 2^63-1] everywhere (meEpoch := genesisId; the core and the bridge treat an
    // epoch < 1 as unset or invalid). 0 is also indistinguishable from unset on the int64 wire field.
    if (genesisIdRuleReverted() ? 0 == config.genesisId : config.genesisId < 1)
    {
        return "genesisId=" + std::to_string(config.genesisId) +
            " must be in [1, 2^63-1] (an operator-generated random nonce; 0 is indistinguishable from unset on the "
            "int64 wire field)";
    }
    if (WIRE_VERSION != config.maxWireVersion)
    {
        return "maxWireVersion=" + std::to_string(config.maxWireVersion) + " must be " +
            std::to_string(WIRE_VERSION) + " (order schema 15: the wire floor of the genesis and of this build)";
    }

    // From here on: the engine's own rules, in the engine's order.
    if (EngineImpl::ARRAY != config.impl)
    {
        return "impl is missing or unknown (must be array)";
    }
    if (config.maxMatchesPerOrder < 1 || config.maxMatchesPerOrder > INT32_MAX_VALUE)
    {
        return "maxMatchesPerOrder=" + std::to_string(config.maxMatchesPerOrder) +
            " must be in [1, " + std::to_string(INT32_MAX_VALUE) + "]";
    }
    if (config.bookCapacity < 1 || config.bookCapacity > INT32_MAX_VALUE)
    {
        return "bookCapacity=" + std::to_string(config.bookCapacity) +
            " must be in [1, " + std::to_string(INT32_MAX_VALUE) + "]";
    }
    if (0 != config.maxOrdersPerLevel)
    {
        return "maxOrdersPerLevel=" + std::to_string(config.maxOrdersPerLevel) +
            " must be 0 (the array book has no per-level cap)";
    }
    if (config.markets.empty())
    {
        return "markets is empty — a cluster with no markets cannot create engines";
    }

    // Market checks run on the normalized (sorted) view, exactly like the engine: it
    // sorts on decode before validating, so wire order can never change the outcome.
    const std::vector<MarketDef> markets = normalized(config).markets;
    for (std::size_t i = 0; i < markets.size(); i++)
    {
        const MarketDef &market = markets[i];
        const std::string at = marketAt(i, market);
        if (market.marketId <= 0)
        {
            return at + ": marketId must be positive";
        }
        if (i > 0 && markets[i - 1].marketId == market.marketId)
        {
            return at + ": duplicate marketId";
        }
        if (market.symbol.empty() || market.symbol.size() > 16)
        {
            return at + ": symbol must be 1..16 ASCII chars (was \"" + market.symbol + "\")";
        }
        for (std::size_t c = 0; c < market.symbol.size(); c++)
        {
            // unsigned compare: a UTF-8 byte in a (signed) char must land in the
            // reject branch, not wrap negative past it. 0x21..0x7E = printable ASCII
            // minus space; NUL specifically is the wire's padding byte.
            const unsigned char ch = static_cast<unsigned char>(market.symbol[c]);
            if (ch < 0x21 || ch > 0x7E)
            {
                return at + ": symbol contains a non-printable or non-ASCII char at index " +
                    std::to_string(c);
            }
        }
        if (market.tickSize <= 0)
        {
            return at + ": tickSize=" + std::to_string(market.tickSize) + " must be positive";
        }
        if (market.minPrice <= 0)
        {
            return at + ": minPrice=" + std::to_string(market.minPrice) + " must be positive";
        }
        if (market.maxPrice <= market.minPrice)
        {
            return at + ": maxPrice=" + std::to_string(market.maxPrice) +
                " must exceed minPrice=" + std::to_string(market.minPrice);
        }
        // No overflow: 0 < minPrice < maxPrice implies the difference fits int64, and
        // tickSize >= 1 keeps the quotient at or below it.
        const std::int64_t levels = (market.maxPrice - market.minPrice) / market.tickSize + 1;
        if (levels > INT32_MAX_VALUE)
        {
            return at + ": (maxPrice-minPrice)/tickSize+1 = " + std::to_string(levels) +
                " price levels does not fit an int";
        }
    }
    return std::string();
}

std::string listingRefusal(const EngineConfig &config, const MarketDef &market)
{
    const EngineConfig recorded = normalized(config);
    const std::size_t count = recorded.markets.size();
    if (count >= MAX_LISTED_MARKETS)
    {
        return "the engine holds " + std::to_string(count) + " markets (the limit is " +
            std::to_string(MAX_LISTED_MARKETS) + ")";
    }
    const std::int32_t highest = recorded.markets.empty() ? 0 : recorded.markets.back().marketId;
    if (market.marketId != static_cast<std::int64_t>(count) + 1 || market.marketId <= highest)
    {
        return "marketId=" + std::to_string(market.marketId) + " is not the next one (" + std::to_string(count) +
            " markets, highest id " + std::to_string(highest) + ")";
    }
    for (const MarketDef &live : recorded.markets)
    {
        if (live.symbol == market.symbol)
        {
            return "symbol " + market.symbol + " is market " + std::to_string(live.marketId);
        }
    }
    EngineConfig appended = recorded;
    appended.configVersion++;
    appended.markets.push_back(market);
    return invalidReason(appended);
}

const char *implName(EngineImpl impl) noexcept
{
    switch (impl)
    {
        case EngineImpl::ARRAY: return "array";
        case EngineImpl::UNKNOWN: return "unknown";
    }
    return "?";
}

}}
