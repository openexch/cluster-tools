#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include "doctest/doctest.h"

#include <climits>
#include <cstdint>
#include <string>
#include <utility>
#include <vector>

#include "cluster_tools/domain/EngineConfig.h"

// The validation matrix for the engine-creation config: one case per rule (each rule
// violated once), a valid config, and the normalization contract. The
// rules mirror match's EngineConfigState.invalidReason (engine side), plus the ONE
// deliberately tool-side rule (configVersion) — see the header for why.

using cluster_tools::domain::EngineConfig;
using cluster_tools::domain::EngineImpl;
using cluster_tools::domain::MarketDef;
using cluster_tools::domain::implName;
using cluster_tools::domain::invalidReason;
using cluster_tools::domain::listingRefusal;
using cluster_tools::domain::normalized;

namespace
{

MarketDef btc()
{
    return { 1, "BTC-USD", 5'000'000'000'000LL, 15'000'000'000'000LL, 100'000'000LL };
}

MarketDef eth()
{
    return { 2, "ETH-USD", 100'000'000'000LL, 1'000'000'000'000LL, 50'000'000LL };
}

// A valid array-impl config (the demo shape: today's compiled market table's head).
EngineConfig validArray()
{
    EngineConfig config;
    config.configVersion = 1;
    config.impl = EngineImpl::ARRAY;
    config.bookCapacity = 131072;
    config.maxMatchesPerOrder = 10000;
    config.maxOrdersPerLevel = 0;
    config.behaviorVersion = 2;
    config.commandLedgerCapacity = 100000;
    config.genesisId = 0x0102030405060708LL;
    config.maxWireVersion = 15;
    config.markets = { btc(), eth() };
    return config;
}

}

TEST_CASE("a valid config has no invalid reason")
{
    CHECK(invalidReason(validArray()) == "");
}

TEST_CASE("configVersion must be a positive uint32 (tool-side rule)")
{
    // The engine records any uint32 configVersion, 0 included; the TOOL refuses 0
    // (indistinguishable from unset) and anything a uint32 cannot carry.
    EngineConfig config = validArray();

    config.configVersion = 0;
    CHECK(invalidReason(config).find("configVersion=0") == 0);

    config.configVersion = -1;
    CHECK_FALSE(invalidReason(config).empty());

    config.configVersion = 4294967294LL; // the largest non-null uint32 is accepted...
    CHECK(invalidReason(config) == "");

    config.configVersion = 4294967295LL; // ...the uint32 null value is refused, as the ME refuses it
    CHECK(invalidReason(config).find("configVersion=4294967295 must be in [1, 4294967294]") == 0);

    config.configVersion = 4294967296LL; // ...and so is a value a uint32 cannot carry
    CHECK(invalidReason(config).find("configVersion=4294967296 must be in [1, 4294967294]") == 0);
}

TEST_CASE("behaviorVersion must be exactly 2 (tool-side)")
{
    EngineConfig config = validArray();
    config.behaviorVersion = 2;
    CHECK(invalidReason(config) == "");
    for (const std::int64_t v : { 0LL, -1LL, 1LL, 3LL, 4294967295LL, 4294967296LL })
    {
        config.behaviorVersion = v;
        CHECK(invalidReason(config).find("behaviorVersion=" + std::to_string(v) + " must be 2") == 0);
    }
}

TEST_CASE("commandLedgerCapacity must be in [1, INT32_MAX] (the ME's rule)")
{
    EngineConfig config = validArray();
    config.commandLedgerCapacity = 0;
    CHECK(invalidReason(config).find("commandLedgerCapacity=0 must be in [1, 2147483647]") == 0);
    config.commandLedgerCapacity = -1;
    CHECK_FALSE(invalidReason(config).empty());
    config.commandLedgerCapacity = 1;
    CHECK(invalidReason(config) == "");
    config.commandLedgerCapacity = 2147483647LL;
    CHECK(invalidReason(config) == "");
    for (const std::int64_t v : { 2147483648LL, 4294967295LL, 4294967296LL })
    {
        config.commandLedgerCapacity = v;
        CHECK(invalidReason(config).find("commandLedgerCapacity=" + std::to_string(v) + " must be in [1, 2147483647]") == 0);
    }
}

TEST_CASE("genesisId must be at least 1 and at most 2^63-1 (tool-side since 2026-11-01)")
{
    EngineConfig config = validArray();
    config.genesisId = 0;
    CHECK(invalidReason(config).find("genesisId=0 must be in [1, 2^63-1]") == 0);
    config.genesisId = 1;
    CHECK(invalidReason(config) == "");
    config.genesisId = INT64_MAX;
    CHECK(invalidReason(config) == "");
    config.genesisId = -1;
    const bool minusOneRefused = invalidReason(config).find("genesisId=-1 must be in [1, 2^63-1]") == 0;
    CHECK(minusOneRefused); // GENESIS_ID_POSITIVE RED: the old "== 0 only" rule takes -1 as a nonce
    config.genesisId = INT64_MIN;
    CHECK(invalidReason(config).find("genesisId=-9223372036854775808 must be in [1, 2^63-1]") == 0);
}

TEST_CASE("maxWireVersion must be exactly 15 (tool-side)")
{
    EngineConfig config = validArray();
    config.maxWireVersion = 15;
    CHECK(invalidReason(config) == "");
    for (const std::int64_t v : { 0LL, 12LL, 13LL, 14LL, 16LL, 65534LL })
    {
        config.maxWireVersion = v;
        CHECK(invalidReason(config).find("maxWireVersion=" + std::to_string(v) + " must be 15") == 0);
    }
}

TEST_CASE("impl must be array")
{
    EngineConfig config = validArray();
    config.impl = EngineImpl::UNKNOWN;
    CHECK(invalidReason(config) == "impl is missing or unknown (must be array)");
}

TEST_CASE("maxMatchesPerOrder must be in [1, INT32_MAX]")
{
    EngineConfig config = validArray();

    config.maxMatchesPerOrder = 0;
    CHECK(invalidReason(config).find("maxMatchesPerOrder=0") == 0);

    config.maxMatchesPerOrder = static_cast<std::int64_t>(INT32_MAX) + 1;
    CHECK_FALSE(invalidReason(config).empty());

    config.maxMatchesPerOrder = INT32_MAX;
    CHECK(invalidReason(config) == "");
}

TEST_CASE("bookCapacity in [1, INT32_MAX] and maxOrdersPerLevel is 0")
{
    EngineConfig config = validArray();

    config.bookCapacity = 0;
    CHECK(invalidReason(config).find("bookCapacity=0") == 0);

    config.bookCapacity = static_cast<std::int64_t>(INT32_MAX) + 1;
    CHECK_FALSE(invalidReason(config).empty());

    config = validArray();
    config.maxOrdersPerLevel = 64; // a per-level cap on the array book is a mistake
    CHECK(invalidReason(config).find("maxOrdersPerLevel=64 must be 0") == 0);
}

TEST_CASE("at least one market is required")
{
    EngineConfig config = validArray();
    config.markets.clear();
    CHECK(invalidReason(config) ==
        "markets is empty — a cluster with no markets cannot create engines");
}

TEST_CASE("marketId must be positive")
{
    EngineConfig config = validArray();
    config.markets[0].marketId = 0;
    CHECK(invalidReason(config).find("marketId must be positive") != std::string::npos);

    config.markets[0].marketId = -3;
    CHECK(invalidReason(config).find("marketId must be positive") != std::string::npos);
}

TEST_CASE("duplicate marketIds are rejected even when the input order hides the pair")
{
    // 2, 1, 2 — the duplicates are not adjacent as given; normalization makes them
    // adjacent, exactly like the engine's decode-then-sort path.
    EngineConfig config = validArray();
    MarketDef dupe = eth();
    dupe.symbol = "ETH-USD-B";
    config.markets = { eth(), btc(), dupe };
    CHECK(invalidReason(config).find("duplicate marketId") != std::string::npos);
}

TEST_CASE("symbol must be 1..16 printable-ASCII chars")
{
    EngineConfig config = validArray();

    config.markets[0].symbol = "";
    CHECK(invalidReason(config).find("symbol must be 1..16 ASCII chars") != std::string::npos);

    config.markets[0].symbol = "ABCDEFGHIJKLMNOPQ"; // 17 chars
    CHECK(invalidReason(config).find("symbol must be 1..16 ASCII chars") != std::string::npos);

    config.markets[0].symbol = "ABCDEFGHIJKLMNOP"; // exactly 16 is fine
    CHECK(invalidReason(config) == "");

    config.markets[0].symbol = "BTC USD"; // space (0x20) is below the printable band
    CHECK(invalidReason(config).find("non-printable or non-ASCII char at index 3")
        != std::string::npos);

    config.markets[0].symbol = "BTC\xC3\x9CUSD"; // a UTF-8 byte must not wrap past the check
    CHECK(invalidReason(config).find("non-printable or non-ASCII") != std::string::npos);
}

TEST_CASE("price band and tick rules")
{
    EngineConfig config = validArray();

    config.markets[0].tickSize = 0;
    CHECK(invalidReason(config).find("tickSize=0 must be positive") != std::string::npos);

    config = validArray();
    config.markets[0].minPrice = 0;
    CHECK(invalidReason(config).find("minPrice=0 must be positive") != std::string::npos);

    config = validArray();
    config.markets[0].maxPrice = config.markets[0].minPrice; // equal is as wrong as inverted
    CHECK(invalidReason(config).find("must exceed minPrice") != std::string::npos);
}

TEST_CASE("the price-level count must fit an int32")
{
    EngineConfig config = validArray();
    config.markets[0].minPrice = 1;
    config.markets[0].maxPrice = 5'000'000'000LL; // 5e9 levels at tick 1
    config.markets[0].tickSize = 1;
    CHECK(invalidReason(config).find("price levels does not fit an int") != std::string::npos);
}

TEST_CASE("normalized sorts markets ascending by marketId and validation is order-blind")
{
    EngineConfig config = validArray();
    config.markets = { eth(), btc() }; // wire order reversed

    const EngineConfig sorted = normalized(config);
    REQUIRE(sorted.markets.size() == 2);
    CHECK(sorted.markets[0].marketId == 1);
    CHECK(sorted.markets[1].marketId == 2);

    // Same outcome for both orders: the engine sorts before validating, so must we.
    CHECK(invalidReason(config) == "");
    CHECK(invalidReason(sorted) == "");
}

TEST_CASE("implName names every impl")
{
    CHECK(std::string(implName(EngineImpl::ARRAY)) == "array");
    CHECK(std::string(implName(EngineImpl::UNKNOWN)) == "unknown");
}

// ---- a market added to a running engine: every rule at its limit. The same examples as match ListingRefusalTest: a row
// that this tool lets through and the engine refuses would hold its market id for good.
namespace
{

MarketDef listed(std::int32_t id, std::string symbol)
{
    return { id, std::move(symbol), 10, 100, 1 };
}

EngineConfig running(std::vector<MarketDef> markets)
{
    EngineConfig config = validArray();
    config.bookCapacity = 80;
    config.maxMatchesPerOrder = 10;
    config.markets = std::move(markets);
    return config;
}

EngineConfig ofSize(int n)
{
    std::vector<MarketDef> markets;
    for (int i = 1; i <= n; ++i)
    {
        markets.push_back(listed(i, "M" + std::to_string(i)));
    }
    return running(markets);
}

bool refused(const char *why, const EngineConfig &config, const MarketDef &market)
{
    const std::string refusal = listingRefusal(config, market);
    INFO(refusal);
    CHECK(refusal.find(why) != std::string::npos);
    return !refusal.empty();
}

}

TEST_CASE("a listed market has the next dense id")
{
    CHECK(listingRefusal(ofSize(3), listed(4, "NEW")) == "");
    for (std::int32_t id : { INT_MIN, -1, 0, 1, 3, 5, INT_MAX })
    {
        CHECK(refused("not the next one", ofSize(3), listed(id, "NEW")));
    }
    // a genesis with holes takes no listing: 3 is count + 1 and below 7 and 42, 43 is above them and not count + 1
    const EngineConfig holes = running({ listed(7, "A"), listed(42, "B") });
    CHECK(refused("not the next one", holes, listed(3, "NEW")));
    CHECK(refused("not the next one", holes, listed(43, "NEW")));
}

TEST_CASE("sixty-four markets are the limit of a listing")
{
    CHECK(listingRefusal(ofSize(63), listed(64, "NEW")) == "");
    CHECK(refused("the limit is 64", ofSize(64), listed(65, "NEW")));
}

TEST_CASE("a listed market has a free symbol")
{
    CHECK(refused("symbol M2 is market 2", ofSize(3), listed(4, "M2")));
    CHECK(listingRefusal(ofSize(3), listed(4, "m2")) == ""); // another case is another symbol
}

TEST_CASE("a listed row obeys the genesis rules")
{
    const EngineConfig one = ofSize(1);
    CHECK(refused("symbol must be", one, listed(2, "")));
    CHECK(refused("symbol must be", one, listed(2, "SEVENTEEN-CHARS-X")));
    CHECK(listingRefusal(one, listed(2, "SIXTEEN-CHARS-OK")) == "");
    CHECK(refused("non-printable", one, listed(2, "A B")));
    CHECK(refused("tickSize", one, { 2, "NEW", 10, 100, 0 }));
    CHECK(refused("minPrice", one, { 2, "NEW", 0, 100, 1 }));
    CHECK(refused("must exceed", one, { 2, "NEW", 100, 100, 1 }));
    CHECK(refused("does not fit an int", one, { 2, "NEW", 1, INT_MAX + 1LL, 1 }));
    CHECK(listingRefusal(one, { 2, "NEW", 1, INT_MAX, 1 }) == "");
    CHECK(listingRefusal(one, { 2, "NEW", 11, 100, 7 }) == ""); // bounds off the grid, as in a genesis
}

TEST_CASE("a listing needs a next configVersion")
{
    EngineConfig config = ofSize(1);
    config.configVersion = 4294967293LL;
    CHECK(listingRefusal(config, listed(2, "NEW")) == "");
    config.configVersion = 4294967294LL;
    CHECK(refused("configVersion", config, listed(2, "NEW")));
}
