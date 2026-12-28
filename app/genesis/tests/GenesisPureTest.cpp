// ct-genesis pure parts: the strict input file, the strict settings, and the judgement of a state (emptiness on
// replicated facts, the phase lines, the exact-prefix rule and its refusal texts).
#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include "doctest/doctest.h"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <functional>
#include <fstream>
#include <thread>
#include <vector>
#include <map>
#include <set>
#include <sstream>
#include <string>

#include "genesis/GenesisPlan.h"
#include "genesis/GenesisSettings.h"
#include "genesis/GenesisState.h"
#include "genesis/Json.h"
#include "genesis/MemberHealth.h"

namespace gn = cluster_tools::app::genesis;

namespace {

std::string example()
{
    std::ifstream in(CT_GENESIS_EXAMPLE);
    std::stringstream s;
    s << in.rdbuf();
    return s.str();
}

std::string replaced(std::string text, const std::string &from, const std::string &to)
{
    const auto at = text.find(from);
    REQUIRE(std::string::npos != at);
    return text.replace(at, from.size(), to);
}

bool anyContains(const std::vector<std::string> &errors, const std::string &needle)
{
    for (const std::string &e : errors)
    {
        if (std::string::npos != e.find(needle))
        {
            return true;
        }
    }
    return false;
}

// the example's core market 1 ladder, and the same text with other values
std::string coreBtc()
{
    return "\"quoteAssetId\": 0,\n        \"tickSize\": 1000000,\n        \"minPrice\": 1000000,\n        \"maxPrice\": 10000000000,";
}

std::string coreBtcLadder(const char *tick, const char *minPrice, const char *maxPrice)
{
    return std::string("\"quoteAssetId\": 0,\n        \"tickSize\": ") + tick + ",\n        \"minPrice\": " + minPrice +
        ",\n        \"maxPrice\": " + maxPrice + ",";
}

// the example without market 5 in me.markets, core.markets and risk.markets (the last row of each)
std::string withoutMarket5()
{
    std::string text = example();
    for (int i = 0; i < 3; ++i)
    {
        const auto at = text.find("\"marketId\": 5,");
        REQUIRE(std::string::npos != at);
        const auto start = text.rfind(",\n      {", at);
        const auto end = text.find("\n      }", at);
        REQUIRE((std::string::npos != start && std::string::npos != end));
        text.erase(start, end + 8 - start);
    }
    return text;
}

gn::GenesisPlan plan()
{
    gn::PlanResult r = gn::parsePlan(example());
    REQUIRE_MESSAGE(r.ok(), (r.errors.empty() ? "" : r.errors.front()));
    return r.plan;
}

// The observed state after each phase of `p`, as the clusters would report it.
gn::Observed after(const gn::GenesisPlan &p, gn::Phase last)
{
    gn::Observed o;
    o.core.gateReasons = gn::GATE_REASON_GENESIS_BIT;
    const auto at = static_cast<int>(last);
    if (at >= static_cast<int>(gn::Phase::ME_GENESIS))
    {
        o.meEpoch = p.genesisId;
    }
    if (at >= static_cast<int>(gn::Phase::ARM_MONEY_JOURNAL))
    {
        o.core.journalEnabled = true;
    }
    if (at >= static_cast<int>(gn::Phase::CORE_GENESIS))
    {
        o.core.configVersion = gn::CORE_GENESIS_CONFIG_VERSION;
        o.core.behaviorVersion = gn::CORE_BEHAVIOR;
        o.core.maxWireVersion = gn::CORE_MAX_WIRE_VERSION;
        o.core.marketDefs = p.markets;
        o.core.assets = p.assets;
        o.core.genesisId = p.genesisId;
        o.core.limits = p.limits;
        o.core.gateState = gn::GATE_OPEN;
        o.core.gateReasons = 0;
        o.core.feedMeEpoch = p.genesisId;
        o.core.lastAppliedJournalSeq = 1;
        for (const auto &m : p.markets)
        {
            o.core.markets.push_back({ m.marketId, 0, 0, 0, 0, 0 });
        }
    }
    if (at >= static_cast<int>(gn::Phase::CONFIGURE_RISK))
    {
        for (auto &m : o.core.markets)
        {
            for (const auto &r : p.risk)
            {
                if (r.marketId == m.marketId)
                {
                    m = { m.marketId, p.riskConfigVersion, r.minQuantity, r.maxQuantity, r.minNotional, r.maxNotional };
                }
            }
        }
        o.core.riskDigest = gn::catalogRiskDigest(p);
    }
    if (at >= static_cast<int>(gn::Phase::FUND))
    {
        for (const auto &[key, amount] : gn::expectedBalances(p))
        {
            o.core.balances[key] = { amount, 0 };
        }
    }
    if (at >= static_cast<int>(gn::Phase::ACTIVATE))
    {
        o.activation.present = true;
        o.activation.genesisId = p.genesisId;
    }
    return o;
}

}

// ------------------------------------------------------------------ json

TEST_CASE("json: integers only, duplicate keys refused, offsets named")
{
    CHECK(gn::json::parse("{\"a\": 1, \"b\": [true, null, \"x\"]}").ok());
    CHECK_FALSE(gn::json::parse("{\"a\": 1.5}").ok());
    CHECK_FALSE(gn::json::parse("{\"a\": 1e3}").ok());
    CHECK_FALSE(gn::json::parse("{\"a\": 01}").ok());
    CHECK_FALSE(gn::json::parse("{\"a\": -0}").ok());
    CHECK_FALSE(gn::json::parse("{\"a\": 9223372036854775808}").ok());
    CHECK(gn::json::parse("{\"a\": -9223372036854775808}").ok());
    const auto dup = gn::json::parse("{\"a\": 1, \"a\": 2}");
    REQUIRE_FALSE(dup.ok());
    CHECK(std::string::npos != dup.error.find("duplicate key \"a\""));
    CHECK(std::string::npos != gn::json::parse("{} x").error.find("at byte 3"));
}

// ------------------------------------------------------------------ the input file

namespace {

const std::string EXAMPLE_LIMITS = "  \"limits\": {\n"
                                   "    \"configVersion\": 1,\n"
                                   "    \"orderRequestTtlMs\": 60000,\n"
                                   "    \"moneyRequestTtlMs\": 900000,\n"
                                   "    \"orderEventRingCapacity\": 65536,\n"
                                   "    \"maxRememberedRequests\": 200000,\n"
                                   "    \"maxUsers\": 20000,\n"
                                   "    \"maxOpenOrders\": 20000\n"
                                   "  },\n";

constexpr const char *LIMIT_KEYS[] = { "configVersion", "orderRequestTtlMs", "moneyRequestTtlMs", "orderEventRingCapacity",
    "maxRememberedRequests", "maxUsers", "maxOpenOrders" };

std::string limitsBlock(const char *version, const char *order, const char *money, const char *ring, const char *remembered,
    const char *users, const char *openOrders)
{
    const char *values[] = { version, order, money, ring, remembered, users, openOrders };
    std::string block = "  \"limits\": {";
    for (std::size_t i = 0; i < 7; ++i)
    {
        block += std::string(0 == i ? "" : ", ") + "\"" + LIMIT_KEYS[i] + "\": " + values[i];
    }
    return block + "},\n";
}

std::string withLimits(const std::string &block)
{
    return replaced(example(), EXAMPLE_LIMITS, block);
}

// the example with one key of the limits block set to another JSON value
std::vector<std::string> limitErrors(const std::string &key, const std::string &value)
{
    const auto at = EXAMPLE_LIMITS.find("\"" + key + "\": ") + key.size() + 4;
    const auto end = EXAMPLE_LIMITS.find_first_of(",\n", at);
    return gn::parsePlan(withLimits(EXAMPLE_LIMITS.substr(0, at) + value + EXAMPLE_LIMITS.substr(end))).errors;
}

std::string fixture(const char *name)
{
    std::ifstream in(std::string(CT_GENESIS_FIXTURES) + "/" + name);
    REQUIRE(in.good());
    return { std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>() };
}

}

TEST_CASE("plan: the limits block and the status line are the shared fixtures")
{
    const gn::PlanResult r = gn::parsePlan(withLimits("  \"limits\": " + fixture("limits-plan.json") + ",\n"));
    REQUIRE_MESSAGE(r.ok(), (r.errors.empty() ? "" : r.errors.front()));
    CHECK(gn::Limits{ 1, 60'000, 900'000, 65'536, 200'000, 20'000, 20'000 } == r.plan.limits);
    CHECK("limits: " + gn::limitsText(r.plan.limits) + "\n" == fixture("limits-status.txt"));
}

TEST_CASE("plan: limits too small for the funding table are refused before anything is sent")
{
    // the example funds four users with six deposits
    CHECK(gn::parsePlan(withLimits(limitsBlock("1", "60000", "900000", "65536", "200000", "4", "1"))).ok());
    const auto errors = limitErrors("maxUsers", "3");
    REQUIRE(1 == errors.size());
    CHECK("limits.maxUsers 3 is below the 4 users the funding table funds" == errors.front());

    // the deposits stay remembered for minutes: orders need room beside them
    CHECK(limitErrors("maxRememberedRequests", "1006").empty());
    const auto room = limitErrors("maxRememberedRequests", "1005");
    REQUIRE(1 == room.size());
    CHECK("limits.maxRememberedRequests 1005 leaves too little room for orders beside the 6 deposits of the funding table: "
          "at least 1006" == room.front());
}

TEST_CASE("plan: the open orders stay under four fifths of the ME's order table")
{
    CHECK(limitErrors("maxOpenOrders", "79999").empty());
    const auto errors = limitErrors("maxOpenOrders", "80000");
    REQUIRE(1 == errors.size());
    CHECK("limits.maxOpenOrders 80000 is too high for me.commandLedgerCapacity 100000: at most 79999 "
          "(a core that has recorded this pair cannot lower it: start a new genesis)" == errors.front());

    CHECK("" == gn::openOrdersRule(3, 4));
    CHECK("maxOpenOrders 4 is too high for me.commandLedgerCapacity 5: at most 3" == gn::openOrdersRule(4, 5));
    CHECK("maxOpenOrders 1 is too high for me.commandLedgerCapacity 1: at most 0" == gn::openOrdersRule(1, 1));
    CHECK("" == gn::openOrdersRule(1'717'986'917, 2'147'483'647)); // no 32-bit product
    CHECK("" != gn::openOrdersRule(1'717'986'918, 2'147'483'647));
}

TEST_CASE("plan: a book side smaller than the open orders is named and refuses nothing")
{
    gn::GenesisPlan p = plan();
    CHECK("" == gn::bookNote(p));
    p.limits.maxOpenOrders = static_cast<std::int32_t>(p.me.bookCapacity);
    CHECK("" == gn::bookNote(p));
    const auto larger = gn::parsePlan(withLimits(limitsBlock("1", "60000", "900000", "65536", "200000", "20000", "65537")));
    REQUIRE(larger.ok());
    CHECK("note: me.bookCapacity 65536 is below limits.maxOpenOrders 65537: one side of one market can be full (BOOK_FULL) "
          "before that many orders are open" == gn::bookNote(larger.plan));
}

TEST_CASE("plan: the example input parses with its limits record")
{
    const gn::GenesisPlan p = plan();
    CHECK(7301000000000001 == p.genesisId);
    CHECK(p.me.genesisId == p.genesisId);
    CHECK(5 == p.markets.size());
    CHECK(6 == p.assets.size());
    CHECK(5 == p.risk.size());
    CHECK(6 == p.funding.size());
    CHECK(gn::Limits{ 1, 60'000, 900'000, 65'536, 200'000, 20'000, 20'000 } == p.limits);

    // values other than the example's are read as written, the ring's 0 (replay off) included
    // (five million open orders need a larger order table than the example's)
    const std::string text = replaced(withLimits(limitsBlock("7", "10000", "60000", "0", "1006", "6", "5000000")),
        "\"commandLedgerCapacity\": 100000", "\"commandLedgerCapacity\": 6250001");
    const gn::PlanResult r = gn::parsePlan(text);
    REQUIRE_MESSAGE(r.ok(), (r.errors.empty() ? "" : r.errors.front()));
    CHECK(gn::Limits{ 7, 10'000, 60'000, 0, 1'006, 6, 5'000'000 } == r.plan.limits);
}

TEST_CASE("plan: the limits block and each of its keys are required, no default stands in")
{
    REQUIRE(std::string::npos != example().find(EXAMPLE_LIMITS));

    SUBCASE("the block missing")
    {
        const gn::PlanResult r = gn::parsePlan(withLimits(""));
        CHECK_FALSE(r.ok());
        CHECK(anyContains(r.errors, "the genesis input.limits is required"));
    }
    SUBCASE("the block empty: every key is named")
    {
        const gn::PlanResult r = gn::parsePlan(withLimits("  \"limits\": {},\n"));
        CHECK(std::size(LIMIT_KEYS) == r.errors.size());
        for (const char *key : LIMIT_KEYS)
        {
            CHECK(anyContains(r.errors, std::string("limits.") + key + " is required"));
        }
    }
    SUBCASE("each key missing alone")
    {
        for (const char *key : LIMIT_KEYS)
        {
            CAPTURE(key);
            const auto at = EXAMPLE_LIMITS.find("    \"" + std::string(key) + "\"");
            std::string block = EXAMPLE_LIMITS;
            block.erase(at, block.find('\n', at) + 1 - at);
            if (const auto comma = block.find("20000,\n  }"); std::string::npos != comma)
            {
                block.erase(comma + 5, 1);
            }
            const gn::PlanResult r = gn::parsePlan(withLimits(block));
            REQUIRE(1 == r.errors.size());
            CHECK(std::string("limits.") + key + " is required" == r.errors.front());
        }
    }
    SUBCASE("wrong types are refused by name, never read as a default")
    {
        CHECK(anyContains(gn::parsePlan(withLimits("  \"limits\": null,\n")).errors,
            "the genesis input.limits must be an object, got null"));
        CHECK(anyContains(gn::parsePlan(withLimits("  \"limits\": [],\n")).errors,
            "the genesis input.limits must be an object, got an array"));
        for (const char *key : LIMIT_KEYS)
        {
            CAPTURE(key);
            const std::string name = std::string("limits.") + key;
            CHECK(anyContains(limitErrors(key, "null"), name + " must be an integer, got null"));
            CHECK(anyContains(limitErrors(key, "\"20000\""), name + " must be an integer, got a string"));
            CHECK(anyContains(limitErrors(key, "true"), name + " must be an integer, got a boolean"));
            CHECK(anyContains(limitErrors(key, "{}"), name + " must be an integer, got an object"));
            // a fraction is not an integer: the JSON reader refuses the document
            CHECK(anyContains(limitErrors(key, "60000.5"), "not valid JSON"));
        }
    }
    SUBCASE("ambiguous: a duplicate key, an unknown key and the two keys of the record before this one")
    {
        CHECK(anyContains(limitErrors("maxUsers", "20000, \"maxUsers\": 20001"), "duplicate key \"maxUsers\""));
        for (const char *key : { "cap", "requestTtlMs", "requestPerUserCap" })
        {
            const auto errors = limitErrors("maxUsers", std::string("20000, \"") + key + "\": 2048");
            REQUIRE(1 == errors.size());
            CHECK(std::string("limits has an unknown key \"") + key + "\"" == errors.front());
        }
    }
    SUBCASE("boundaries: each value just outside its range is refused with the range and the value")
    {
        const struct
        {
            const char *key;
            std::int64_t low, high;
        } ranges[] = {
            { "configVersion", 1, 4294967294 }, // 4294967295 is the SBE uint32 null value: refused, never sent
            { "orderRequestTtlMs", 10'000, 900'000 },
            { "moneyRequestTtlMs", 60'000, 86'400'000 },
            { "orderEventRingCapacity", 0, 11'184'810 },
            { "maxRememberedRequests", 1'000, 16'000'000 },
            { "maxUsers", 1, 10'000'000 },
            { "maxOpenOrders", 1, 5'000'000 },
        };
        for (const auto &r : ranges)
        {
            CAPTURE(r.key);
            const std::string range =
                std::string("limits.") + r.key + " must be in [" + std::to_string(r.low) + ", " + std::to_string(r.high) + "], got ";
            for (const std::int64_t outside : { r.low - 1, r.high + 1 })
            {
                const auto errors = limitErrors(r.key, std::to_string(outside));
                REQUIRE(1 == errors.size());
                CHECK(range + std::to_string(outside) == errors.front());
            }
            // the most open orders the core takes need a larger order table than the example's
            const auto high = limitErrors(r.key, std::to_string(r.high));
            CHECK(high.size() == (std::string("maxOpenOrders") == r.key ? 1U : 0U));
            CHECK_FALSE(anyContains(high, "must be in"));
            for (const std::string &error : limitErrors(r.key, std::to_string(r.low)))
            {
                CHECK(std::string::npos == error.find("must be in")); // maxUsers 1 is below the funded users
            }
        }
    }
}

TEST_CASE("plan: me.configVersion and risk.configVersion stop below the uint32 null value")
{
    struct Key
    {
        const char *name;
        std::string from; // unique in the example: the key's line with its neighbour
        std::string to;   // the same text with VALUE in place of the version
    };
    const Key keys[] = {
        { "me.configVersion", "\"me\": {\n    \"configVersion\": 1,", "\"me\": {\n    \"configVersion\": VALUE," },
        { "risk.configVersion", "\"risk\": {\n    \"configVersion\": 1,", "\"risk\": {\n    \"configVersion\": VALUE," },
    };
    for (const Key &k : keys)
    {
        CAPTURE(k.name);
        const auto with = [&](const std::string &value) {
            return gn::parsePlan(replaced(example(), k.from, replaced(k.to, "VALUE", value)));
        };
        for (const char *bad : { "0", "4294967295", "4294967296" })
        {
            CAPTURE(bad);
            CHECK(anyContains(with(bad).errors,
                std::string(k.name) + " must be in [1, 4294967294], got " + bad));
        }
        const gn::PlanResult top = with("4294967294");
        REQUIRE_MESSAGE(top.ok(), (top.errors.empty() ? "" : top.errors.front()));
        CHECK(4294967294 == ("me.configVersion" == std::string(k.name) ? top.plan.me.configVersion :
                                static_cast<std::int64_t>(top.plan.riskConfigVersion)));
    }
}

TEST_CASE("plan: me and risk values the engines refuse are refused here")
{
    const auto errorsOf = [](const std::string &from, const std::string &to) {
        return gn::parsePlan(replaced(example(), from, to)).errors;
    };
    const auto accepted = [](const std::string &from, const std::string &to) {
        const gn::PlanResult r = gn::parsePlan(replaced(example(), from, to));
        CHECK_MESSAGE(r.ok(), (r.errors.empty() ? "" : r.errors.front()));
        return r;
    };

    // ME: commandLedgerCapacity in [1, Integer.MAX_VALUE] (EngineConfigState.java:186)
    const std::string ledger = "\"commandLedgerCapacity\": 100000";
    for (const char *bad : { "0", "2147483648", "4294967295" })
    {
        CAPTURE(bad);
        CHECK(anyContains(errorsOf(ledger, std::string("\"commandLedgerCapacity\": ") + bad),
            std::string("me.commandLedgerCapacity must be in [1, 2147483647], got ") + bad));
    }
    CHECK(2147483647 == accepted(ledger, "\"commandLedgerCapacity\": 2147483647").plan.me.commandLedgerCapacity);

    // core risk (MarketRisk.valid), on the first risk row; each key's first occurrence in the example is that row
    struct Bound
    {
        const char *key;
        const char *example; // the example's value
        const char *refused; // just outside the core's range
        const char *range;   // the refusal's range text
        const char *edge;    // the core's own edge: accepted
    };
    const Bound bounds[] = {
        { "minQuantity", "1", "0", "[1, 9223372036854775807]", "1" },
        { "maxQuantity", "100000000000000", "0", "[1, 9223372036854775807]", "1" },
        { "priceCollarBps", "5000", "10001", "[0, 10000]", "10000" },
        { "maxOrdersPerSec", "1000", "0", "[1, 2147483647]", "1" },
        { "maxOrdersPerMin", "30000", "0", "[1, 2147483647]", "1000" },
        { "maxOpenOrders", "5000", "0", "[1, 2147483647]", "1" },
        { "maxPositionPerMarket", "9223372036854775807", "0", "[1, 9223372036854775807]", "1" },
        { "marketBuySlippageBps", "100", "10001", "[0, 10000]", "10000" },
    };
    for (const Bound &b : bounds)
    {
        CAPTURE(b.key);
        const std::string from = std::string("\"") + b.key + "\": " + b.example;
        CHECK(anyContains(errorsOf(from, std::string("\"") + b.key + "\": " + b.refused),
            std::string("risk.markets[0].") + b.key + " must be in " + b.range + ", got " + b.refused));
        accepted(from, std::string("\"") + b.key + "\": " + b.edge);
    }
    // the collar's uint32 null value and a value the core would read as negative
    CHECK(anyContains(errorsOf("\"priceCollarBps\": 5000", "\"priceCollarBps\": 4294967295"),
        "risk.markets[0].priceCollarBps must be in [0, 10000], got 4294967295"));
    CHECK(anyContains(errorsOf("\"priceCollarBps\": 5000", "\"priceCollarBps\": 2147483648"),
        "risk.markets[0].priceCollarBps must be in [0, 10000], got 2147483648"));

    // maxOrdersPerMin at least maxOrdersPerSec
    CHECK(anyContains(errorsOf("\"maxOrdersPerMin\": 30000", "\"maxOrdersPerMin\": 999"),
        "risk row of market 1: maxOrdersPerMin below maxOrdersPerSec"));
}

TEST_CASE("plan: every marketId is in [1, 64], the most markets the core runs")
{
    // the example's market 5 in each table: the marketId line and what follows it
    struct Table
    {
        const char *where;
        std::string rest;
    };
    const Table tables[] = {
        { "me.markets[4]", ",\n        \"symbol\": \"DOGE-USD\",\n        \"minPrice\"" },
        { "core.markets[4]", ",\n        \"symbol\": \"DOGE-USD\",\n        \"baseAssetId\"" },
        { "risk.markets[4]", ",\n        \"minQuantity\": 1,\n        \"maxQuantity\": 100000000000000,\n        \"minNotional\": 0,\n        \"maxNotional\": 9223372036854775807,\n        \"priceCollarBps\": 5000,\n        \"maxOrdersPerSec\": 1000,\n        \"maxOrdersPerMin\": 30000,\n        \"maxOpenOrders\": 5000,\n        \"maxPositionPerMarket\": 9223372036854775807,\n        \"marketBuySlippageBps\": 100\n      }\n    ]" },
    };
    for (const Table &t : tables)
    {
        CAPTURE(t.where);
        for (const char *bad : { "0", "65", "2147483647" })
        {
            CAPTURE(bad);
            const std::string from = "\"marketId\": 5" + t.rest;
            const std::string to = std::string("\"marketId\": ") + bad + t.rest;
            CHECK(anyContains(gn::parsePlan(replaced(example(), from, to)).errors,
                std::string(t.where) + ".marketId must be in [1, 64], got " + bad));
        }
    }
    // the edges: the example runs markets 1..5 in all three tables
    const gn::GenesisPlan p = plan();
    CHECK(1 == p.markets.front().marketId);
    CHECK(5 == p.markets.back().marketId);
    CHECK(1 == p.risk.front().marketId);
    CHECK(5 == p.risk.back().marketId);
    CHECK(5 == p.me.markets.back().marketId);
}

TEST_CASE("plan: the core section follows the core's CoreConfig rule")
{
    CHECK(8 == gn::CORE_ASSET_SCALE);
    // asset scale: exactly the core's SCALE (CoreConfigStateMachine.java:40)
    const std::string usd = "\"code\": \"USD\",\n        \"scale\": 8";
    for (const char *bad : { "0", "7", "9", "18" })
    {
        CAPTURE(bad);
        CHECK(anyContains(gn::parsePlan(replaced(example(), usd, std::string("\"code\": \"USD\",\n        \"scale\": ") + bad)).errors,
            std::string("core.assets[0].scale must be in [8, 8], got ") + bad));
    }
    CHECK(8 == plan().assets.front().scale);

    // the band edges on the tick grid (core market 1: tick 1000000, band [1000000, 10000000000], the ME's ladder)
    const auto band = [&](const char *minPrice, const char *maxPrice) {
        return gn::parsePlan(replaced(example(), coreBtc(), coreBtcLadder("1000000", minPrice, maxPrice)));
    };
    // edges off the grid: the grid rule names each edge, and the band is no longer the ME's
    CHECK(anyContains(band("999999", "10000000000").errors, "core market 1: minPrice 999999 is not a multiple of tickSize 1000000"));
    CHECK(anyContains(band("1000000", "10000000001").errors,
        "core market 1: maxPrice 10000000001 is not a multiple of tickSize 1000000"));
    const gn::PlanResult both = band("999999", "10000000001");
    CHECK(3 == both.errors.size());
    CHECK(anyContains(both.errors, "ME market 1: band [1000000, 10000000000] at the ME is not the core band [999999, 10000000001]"));
    const gn::PlanResult edge = band("1000000", "10000000000");
    REQUIRE_MESSAGE(edge.ok(), (edge.errors.empty() ? "" : edge.errors.front()));
    CHECK(1000000 == edge.plan.markets.front().minPrice);
    CHECK(10000000000 == edge.plan.markets.front().maxPrice);
}

TEST_CASE("plan: the catalog comes from the input alone; its version is required")
{
    // four of the example's five markets are as good a catalog as five
    const gn::PlanResult four = gn::parsePlan(withoutMarket5());
    REQUIRE_MESSAGE(four.ok(), (four.errors.empty() ? "" : four.errors.front()));
    CHECK(4 == four.plan.markets.size());
    CHECK(6 == four.plan.assets.size());
    CHECK(anyContains(gn::parsePlan(replaced(example(), "\"catalogVersion\": 2,", "")).errors, "catalogVersion is required"));
}

TEST_CASE("plan: the ME ladder is the core's ladder (same tick, the same band)")
{
    const auto ladder = [](const char *tick, const char *minPrice, const char *maxPrice) {
        return gn::parsePlan(replaced(example(), coreBtc(), coreBtcLadder(tick, minPrice, maxPrice)));
    };
    // the ME's BTC ladder: tick 1000000, band [1000000, 10000000000]
    CHECK(anyContains(ladder("1", "1000000", "10000000000").errors,
        "ME market 1: tickSize 1000000 at the ME and 1 at the core (one price unit on both sides: the ticks must be equal)"));
    CHECK(anyContains(ladder("1000000", "2000000", "10000000000").errors,
        "ME market 1: band [1000000, 10000000000] at the ME is not the core band [2000000, 10000000000] "
        "(one ladder: the bands must be equal)"));
    CHECK(anyContains(ladder("1000000", "1000000", "9999000000").errors,
        "ME market 1: band [1000000, 10000000000] at the ME is not the core band [1000000, 9999000000]"));
    // only the equal ladder is accepted
    CHECK(ladder("1000000", "1000000", "10000000000").ok());
    // a core band wider than the ME's is refused too: one ladder, not a ladder inside another
    CHECK(anyContains(ladder("1000000", "1000000", "1000000000000000").errors,
        "ME market 1: band [1000000, 10000000000] at the ME is not the core band [1000000, 1000000000000000]"));
    // the old example's core ladder (tick 1, band [1, 10^15]) is a tick mismatch, not a unit difference
    CHECK(anyContains(ladder("1", "1", "1000000000000000").errors, "ME market 1: tickSize 1000000 at the ME and 1 at the core"));
}

TEST_CASE("plan: an ME minPrice off the tick grid is refused (min-phase)")
{
    const std::string meBtc = "\"symbol\": \"BTC-USD\",\n        \"minPrice\": 1000000";
    const std::string meBtcHalf = "\"symbol\": \"BTC-USD\",\n        \"minPrice\": 1500000";
    // the ME alone moved half a tick: off its grid, and no longer the core band
    const gn::PlanResult meOnly = gn::parsePlan(replaced(example(), meBtc, meBtcHalf));
    CHECK(anyContains(meOnly.errors, "ME market 1: minPrice 1500000 is not a multiple of tickSize 1000000"));
    CHECK(anyContains(meOnly.errors, "ME market 1: band [1500000, 10000000000] at the ME is not the core band"));
    // both sides moved together: the bands agree, the grid refuses both
    const gn::PlanResult both = gn::parsePlan(
        replaced(replaced(example(), meBtc, meBtcHalf), coreBtc(), coreBtcLadder("1000000", "1500000", "10000000000")));
    CHECK(anyContains(both.errors, "ME market 1: minPrice 1500000 is not a multiple of tickSize 1000000"));
    CHECK(anyContains(both.errors, "core market 1: minPrice 1500000 is not a multiple of tickSize 1000000"));
    CHECK_FALSE(anyContains(both.errors, "is not the core band"));
}

TEST_CASE("plan: every core market has exactly one ME market and vice versa")
{
    // me.markets comes first in the example: the first market-5 block is the ME's
    std::string noMe5 = example();
    const auto at = noMe5.find("\"marketId\": 5,");
    REQUIRE(std::string::npos != at);
    REQUIRE(noMe5.find("\"marketId\": 5,") < noMe5.find("\"core\""));
    const auto start = noMe5.rfind(",\n      {", at);
    const auto end = noMe5.find("\n      }", at);
    REQUIRE((std::string::npos != start && std::string::npos != end));
    noMe5.erase(start, end + 8 - start);
    const gn::PlanResult missing = gn::parsePlan(noMe5);
    CHECK(anyContains(missing.errors,
        "core market 5 (DOGE-USD) has no ME market: every core market needs exactly one in me.markets"));
    // an ME market twice (market 2 relabelled 1): the duplicate is named, and core market 2 is left without one
    const gn::PlanResult twice = gn::parsePlan(replaced(example(), "\"marketId\": 2,\n        \"symbol\": \"ETH-USD\",\n        \"minPrice\"",
        "\"marketId\": 1,\n        \"symbol\": \"ETH-USD\",\n        \"minPrice\""));
    CHECK(anyContains(twice.errors, "me.markets: marketId 1 appears twice"));
    CHECK(anyContains(twice.errors, "core market 2 (ETH-USD) has no ME market"));
}

TEST_CASE("plan: unknown, missing and out-of-range keys are named")
{
    CHECK(anyContains(gn::parsePlan(replaced(example(), "\"genesisId\"", "\"genesisld\"")).errors,
        "the genesis input.genesisId is required"));
    CHECK(anyContains(gn::parsePlan(replaced(example(), "\"genesisId\"", "\"extra\": 1, \"genesisId\"")).errors,
        "unknown key \"extra\""));
    // an unknown key inside a nested object is refused too: in core, and in a funding row
    const gn::PlanResult inCore = gn::parsePlan(replaced(example(), "\"core\": {", "\"core\": {\n    \"extra\": 1,"));
    CHECK(anyContains(inCore.errors, "core has an unknown key \"extra\""));
    const gn::PlanResult inFunding = gn::parsePlan(replaced(example(), "\"funding\": [\n    {", "\"funding\": [\n    {\n      \"extra\": 1,"));
    CHECK(anyContains(inFunding.errors, "funding[0] has an unknown key \"extra\""));
    for (const std::string key : { "\"impl\": \"array\"", "\"behaviorVersion\": 2", "\"maxWireVersion\": 15" })
    {
        const std::string name = key.substr(1, key.find('"', 1) - 1);
        CAPTURE(name);
        const auto errors = gn::parsePlan(replaced(example(), "\"bookCapacity\":", key + ", \"bookCapacity\":")).errors;
        REQUIRE(1 == errors.size());
        CHECK("me." + name + " is not read: ct-genesis sets it (remove it)" == errors.front());
    }
    CHECK(anyContains(gn::parsePlan(replaced(example(), "\"genesisId\": 7301000000000001", "\"genesisId\": 0")).errors,
        "genesisId must be in [1,"));
    CHECK(anyContains(limitErrors("maxOpenOrders", "0"), "limits.maxOpenOrders must be in [1,"));
    CHECK(anyContains(gn::parsePlan(replaced(example(), "\"requestIdLow\": 2", "\"requestIdLow\": 1")).errors,
        "appears twice"));
    CHECK(anyContains(gn::parsePlan(replaced(example(), "\"assetId\": 1,\n      \"amount\"", "\"assetId\": 9,\n      \"amount\"")).errors,
        "is not a core asset"));
    CHECK(anyContains(gn::parsePlan(replaced(example(), "\"symbol\": \"BTC-USD\",\n        \"minPrice\": 1000000",
                                       "\"symbol\": \"BTC-EUR\",\n        \"minPrice\": 1000000")).errors,
        "ME market 1 is \"BTC-EUR\" at the ME"));
    CHECK(anyContains(gn::parsePlan("{\"genesisId\": 5}").errors, "the genesis input.me is required"));
    CHECK(anyContains(gn::parsePlan("[1]").errors, "must be an object"));
    CHECK(anyContains(gn::parsePlan("{").errors, "not valid JSON"));
}

// ------------------------------------------------------------------ settings

namespace {

std::map<std::string, std::string> baseEnv()
{
    return { { "GENESIS_DRIVER_MODE", "external" }, { "AERON_DIR", "/dev/shm/aeron-host" },
        { "GENESIS_CORE_INGRESS", "0=localhost:22002,1=localhost:22102,2=localhost:22202" },
        { "GENESIS_ME_INGRESS", "0=localhost:23002,1=localhost:23102,2=localhost:23202" },
        { "GENESIS_CORE_NODE_ENDPOINTS", "0=localhost:22006,1=localhost:22106,2=localhost:22206" },
        { "GENESIS_ME_NODE_ENDPOINTS", "0=localhost:23006,1=localhost:23106,2=localhost:23206" },
        { "GENESIS_RESPONSE_CHANNEL", "aeron:udp?endpoint=127.0.0.1:0" },
        { "GENESIS_CORE_ADMIN_CREDENTIAL", "1:ADMIN:" + std::string(64, '1') },
        { "GENESIS_CORE_TOOL_CREDENTIAL", "2:TOOL:" + std::string(64, '2') },
        { "GENESIS_ME_ADMIN_CREDENTIAL", "4:ADMIN:" + std::string(64, '4') },
        { "GENESIS_ACTIVATION_RECORD", "/var/lib/genesis/activation.json" } };
}

gn::SettingsResult parse(const std::map<std::string, std::string> &env, bool tool = false, bool record = true)
{
    cluster_tools::runtime::DirProbe probe;
    probe.isDirectory = [](const std::string &p) { return p != "/missing"; };
    probe.isWritable = [](const std::string &) { return true; };
    return gn::parseGenesisSettings(
        [&env](const char *key) -> const char * {
            const auto it = env.find(key);
            return env.end() == it ? nullptr : it->second.c_str();
        },
        tool, probe, record);
}

}

TEST_CASE("settings: the driver mode is required, both modes take their own keys, timeouts default")
{
    auto env = baseEnv();
    gn::SettingsResult ok = parse(env);
    REQUIRE_MESSAGE(ok.ok(), (ok.errors.empty() ? "" : ok.errors.front()));
    CHECK(gn::DriverMode::EXTERNAL == ok.settings.driverMode);
    CHECK(600 == ok.settings.timeouts.gateOpenRetries);
    CHECK(100 == ok.settings.timeouts.gateOpenRetryIntervalMs);
    CHECK(30000 == ok.settings.timeouts.replyMs);
    CHECK(60000 == ok.settings.timeouts.connectMs);
    CHECK(30000 == ok.settings.timeouts.meEpochMs);
    CHECK(30000 == ok.settings.timeouts.journalArmMs);
    CHECK(10000 == ok.settings.driverTimeoutMs);
    CHECK(std::string("aeron:udp") == ok.settings.ingressChannel);
    CHECK(5000 == ok.settings.nodeEndpointTimeoutMs);
    CHECK(std::string("0=localhost:23006,1=localhost:23106,2=localhost:23206") == ok.settings.meNodeEndpoints);

    env.erase("GENESIS_DRIVER_MODE");
    CHECK(anyContains(parse(env).errors, "GENESIS_DRIVER_MODE is required (no default)"));
    env["GENESIS_DRIVER_MODE"] = "both";
    CHECK(anyContains(parse(env).errors, "GENESIS_DRIVER_MODE must be exactly embedded or external, got 'both'"));

    env = baseEnv();
    env.erase("AERON_DIR");
    CHECK(anyContains(parse(env).errors, "AERON_DIR is required with GENESIS_DRIVER_MODE=external"));
    env["AERON_DIR"] = "/missing";
    CHECK(anyContains(parse(env).errors, "is not an existing directory"));

    env = baseEnv();
    env["GENESIS_DRIVER_MODE"] = "embedded";
    CHECK(anyContains(parse(env).errors, "GENESIS_DRIVER_DIR is required with GENESIS_DRIVER_MODE=embedded"));
    CHECK(anyContains(parse(env).errors, "AERON_DIR is set but GENESIS_DRIVER_MODE=embedded"));
    env.erase("AERON_DIR");
    env["GENESIS_DRIVER_DIR"] = "/dev/shm";
    gn::SettingsResult embedded = parse(env);
    REQUIRE_MESSAGE(embedded.ok(), (embedded.errors.empty() ? "" : embedded.errors.front()));
    CHECK(gn::DriverMode::EMBEDDED == embedded.settings.driverMode);
    CHECK(1 == embedded.settings.instanceId);
}

TEST_CASE("settings: a bad value names its key; the TOOL key is required by fund only; classes are asserted")
{
    auto env = baseEnv();
    env["GENESIS_GATE_OPEN_RETRIES"] = "0";
    CHECK(anyContains(parse(env).errors, "GENESIS_GATE_OPEN_RETRIES must be an integer in 1..1000000, got '0'"));
    env["GENESIS_GATE_OPEN_RETRIES"] = "25";
    env["GENESIS_REPLY_TIMEOUT_MS"] = "fast";
    gn::SettingsResult r = parse(env);
    CHECK(anyContains(r.errors, "GENESIS_REPLY_TIMEOUT_MS must be an integer"));
    env.erase("GENESIS_REPLY_TIMEOUT_MS");
    r = parse(env);
    REQUIRE(r.ok());
    CHECK(25 == r.settings.timeouts.gateOpenRetries);

    env.erase("GENESIS_CORE_TOOL_CREDENTIAL");
    CHECK(parse(env, false).ok());
    CHECK(anyContains(parse(env, true).errors, "GENESIS_CORE_TOOL_CREDENTIAL is required"));
    env["GENESIS_CORE_TOOL_CREDENTIAL"] = "2:GATEWAY:" + std::string(64, '2');
    CHECK(anyContains(parse(env, true).errors, "GENESIS_CORE_TOOL_CREDENTIAL must be a TOOL key, got GATEWAY"));
    env = baseEnv();
    env["GENESIS_DRIVER_TIMEOUT_MS"] = "100";
    CHECK(anyContains(parse(env).errors, "GENESIS_DRIVER_TIMEOUT_MS must be an integer in 3000..60000"));
    env = baseEnv();
    env["GENESIS_ACTIVATION_RECORD"] = "/missing/activation.json";
    CHECK(anyContains(parse(env).errors, "the directory /missing does not exist"));
    // add-market writes and reads no activation record
    CHECK(parse(env, false, false).ok());
    env.erase("GENESIS_ACTIVATION_RECORD");
    CHECK(parse(env, false, false).ok());
    CHECK(anyContains(parse(env).errors, "GENESIS_ACTIVATION_RECORD is required"));
}

TEST_CASE("settings: the node endpoints are required and name exactly the members of their ingress list")
{
    auto env = baseEnv();
    env.erase("GENESIS_CORE_NODE_ENDPOINTS");
    CHECK(anyContains(parse(env).errors, "GENESIS_CORE_NODE_ENDPOINTS is required"));
    env = baseEnv();
    env["GENESIS_ME_NODE_ENDPOINTS"] = "0=localhost:23006,1=localhost:23106";
    CHECK(anyContains(parse(env).errors, "GENESIS_ME_NODE_ENDPOINTS must name exactly the members of GENESIS_ME_INGRESS"));
    env["GENESIS_ME_NODE_ENDPOINTS"] = "0=localhost:23006,1=localhost:23106,3=localhost:23306";
    CHECK(anyContains(parse(env).errors, "GENESIS_ME_NODE_ENDPOINTS must name exactly the members of GENESIS_ME_INGRESS"));
    env["GENESIS_ME_NODE_ENDPOINTS"] = "0=localhost";
    CHECK(anyContains(parse(env).errors, "GENESIS_ME_NODE_ENDPOINTS: "));
    env = baseEnv();
    env["GENESIS_NODE_ENDPOINT_TIMEOUT_MS"] = "50";
    CHECK(anyContains(parse(env).errors, "GENESIS_NODE_ENDPOINT_TIMEOUT_MS must be an integer in 100..60000"));
}

TEST_CASE("builds: the build= token of a node endpoint body, and the one-build rule per cluster")
{
    CHECK(gn::buildToken("live leader=1 commit=42 version=0.1.0 build=4f2c9a1 caps=7") == "4f2c9a1");
    CHECK(gn::buildToken("ok version=unknown build=unknown") == "unknown");
    CHECK(gn::buildToken("ok version=1 build=abc\n") == "abc");
    CHECK(gn::buildToken("ok rebuild=abc").empty()); // a token, not a suffix
    CHECK(gn::buildToken("ok").empty());

    auto member = [](const char *cluster, std::int32_t id, const char *build, const char *problem = "") {
        return gn::MemberBuild{ cluster, id, "h" + std::to_string(id) + ":9006", build, problem };
    };
    CHECK(gn::buildRefusal({ member("core", 0, "a"), member("core", 1, "a"), member("ME", 0, "b") }).empty());
    CHECK(gn::buildRefusal({ member("core", 0, "a"), member("core", 1, "c") }) ==
        "core members run different builds: member 0 (h0:9006) build a; member 1 (h1:9006) build c");
    CHECK(gn::buildRefusal({ member("ME", 0, "unknown") }) ==
        "ME members do not all name a build: member 0 (h0:9006) build unknown");
    CHECK(gn::buildRefusal({ member("ME", 0, "", "/health answered 503") }) ==
        "ME members do not all name a build: member 0 (h0:9006) /health answered 503");
    CHECK(gn::buildRefusal({ member("ME", 0, "") }) == "ME members do not all name a build: member 0 (h0:9006) no build");
}

TEST_CASE("builds: /health is read over HTTP from every member; no answer and no build are problems")
{
    // one loopback server answering one connection per accept with the body it is given
    const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    REQUIRE(fd >= 0);
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    REQUIRE(0 == ::bind(fd, reinterpret_cast<sockaddr *>(&a), sizeof(a)));
    socklen_t len = sizeof(a);
    REQUIRE(0 == ::getsockname(fd, reinterpret_cast<sockaddr *>(&a), &len));
    REQUIRE(0 == ::listen(fd, 8));
    const int port = ntohs(a.sin_port);
    const std::vector<std::string> replies = { "HTTP/1.1 200 OK\r\n\r\nlive version=1 build=4f2c9a1\n",
        "HTTP/1.1 503 Service Unavailable\r\n\r\nstalled version=1 build=4f2c9a1",
        "HTTP/1.1 200 OK\r\n\r\nlive" };
    std::thread server([fd, &replies] {
        for (const std::string &reply : replies)
        {
            const int c = ::accept(fd, nullptr, nullptr);
            if (c < 0)
            {
                return;
            }
            char buf[1024];
            std::string request;
            while (std::string::npos == request.find("\r\n\r\n"))
            {
                const ssize_t n = ::recv(c, buf, sizeof(buf), 0);
                if (n <= 0)
                {
                    break;
                }
                request.append(buf, static_cast<std::size_t>(n));
            }
            const bool get = 0 == request.rfind("GET /health HTTP/1.0\r\n", 0);
            const std::string out = get ? reply : "HTTP/1.1 400 Bad Request\r\n\r\n";
            (void)::send(c, out.data(), out.size(), MSG_NOSIGNAL);
            ::close(c);
        }
    });
    const std::string ep = "127.0.0.1:" + std::to_string(port);
    const std::vector<gn::MemberBuild> b = gn::readMemberBuilds("core", "0=" + ep + ",1=" + ep + ",2=" + ep, 5000);
    server.join();
    ::close(fd);
    REQUIRE(3 == b.size());
    CHECK(b[0].build == "4f2c9a1");
    CHECK(b[0].problem.empty());
    CHECK(b[1].problem == "/health answered 503");
    CHECK(b[2].problem == "/health names no build");
    // a closed port is a problem, not a build
    const std::vector<gn::MemberBuild> none = gn::readMemberBuilds("ME", "0=127.0.0.1:" + std::to_string(port), 1000);
    REQUIRE(1 == none.size());
    CHECK(0 == none[0].problem.rfind("no /health reply: ", 0));
    CHECK(gn::buildRefusal(b).find("core members do not all name a build") == 0);
}

// ------------------------------------------------------------------ the judgement

TEST_CASE("state: a limits record that is not the planned one stops the genesis, and both values are named")
{
    for (const gn::GateMode mode : { gn::GateMode::OPEN_AT_GENESIS, gn::GateMode::HELD_FOR_GO_LIVE })
    {
        gn::GenesisPlan p = plan();
        p.gate = mode;
        gn::Observed o = after(p, gn::Phase::CORE_GENESIS);
        if (gn::GateMode::HELD_FOR_GO_LIVE == mode)
        {
            o.core.gateState = gn::GATE_SUSPENDED;
            o.core.gateReasons = gn::GATE_REASON_GENESIS_BIT;
        }
        CHECK(gn::PhaseStatus::DONE == gn::assess(p, o).lines[2].status);

        gn::Observed none = o;
        none.core.limits = { 0, 60'000, 900'000, 65'536, 0, 0, 0 };
        CHECK(gn::PhaseStatus::PARTIAL == gn::assess(p, none).lines[2].status);
        CHECK(anyContains({ gn::assess(p, none).lines[2].detail }, ", no limits record"));
        CHECK(gn::Overall::NOT_A_PREFIX == gn::assess(p, none).overall);

        gn::Observed other = o;
        other.core.limits.maxUsers = 30'000;
        const gn::Assessment a = gn::assess(p, other);
        CHECK(gn::Overall::NOT_A_PREFIX == a.overall);
        CHECK("core_genesis is FOREIGN: the core's limits record is not the planned one: maxUsers 30000 (plan 20000)" == a.detail);

        // before the opening the core takes only a raise, with a later version: the genesis goes on over it
        gn::Observed raised = after(p, gn::Phase::VERIFY_FUNDED);
        raised.core.gateState = o.core.gateState;
        raised.core.gateReasons = o.core.gateReasons;
        raised.core.limits = p.limits;
        raised.core.limits.configVersion++;
        raised.core.limits.maxUsers++;
        CHECK("" == gn::fundedCheck(p, raised));
        CHECK(gn::PhaseStatus::DONE == gn::assess(p, raised).lines[2].status);
        raised.core.limits.maxOpenOrders = 79'999;
        CHECK("" == gn::fundedCheck(p, raised));
        gn::Observed tooHigh = raised;
        tooHigh.core.limits.maxOpenOrders = 80'000;
        CHECK("the core's limits record: maxOpenOrders 80000 is too high for me.commandLedgerCapacity 100000: at most 79999; it cannot be "
              "lowered, start a new genesis" == gn::fundedCheck(p, tooHigh));
        CHECK(gn::PhaseStatus::FOREIGN == gn::assess(p, tooHigh).lines[2].status);
        raised.core.limits.maxOpenOrders = p.limits.maxOpenOrders;
        for (const auto &change : std::vector<std::function<void(gn::Limits &)>>{
                 [](gn::Limits &l) { l.orderRequestTtlMs++; }, [](gn::Limits &l) { l.moneyRequestTtlMs--; },
                 [](gn::Limits &l) { l.orderEventRingCapacity++; }, [](gn::Limits &l) { l.maxRememberedRequests--; },
                 [](gn::Limits &l) { l.maxUsers -= 2; }, [](gn::Limits &l) { l.maxOpenOrders--; },
                 [](gn::Limits &l) { l.configVersion--; } })
        {
            gn::Observed no = raised;
            change(no.core.limits);
            CHECK(0 == gn::fundedCheck(p, no).rfind("the core's limits record is not the planned one: ", 0));
            CHECK(gn::PhaseStatus::FOREIGN == gn::assess(p, no).lines[2].status);
        }

        // after the opening an operator may set others with a later version; the same version is never another record
        gn::Observed live = after(p, gn::Phase::ACTIVATE);
        live.core.limits = { 2, 60'000, 900'000, 65'536, 400'000, 40'000, 40'000 };
        CHECK(gn::Overall::COMPLETE == gn::assess(p, live).overall);
        live.core.limits.configVersion = 1;
        CHECK(gn::Overall::NOT_A_PREFIX == gn::assess(p, live).overall);
    }
}

TEST_CASE("state: emptiness is judged on replicated facts, each one alone makes the cluster not empty")
{
    const gn::GenesisPlan p = plan();
    gn::Observed empty;
    empty.core.gateReasons = gn::GATE_REASON_GENESIS_BIT;
    gn::Assessment a = gn::assess(p, empty);
    CHECK(gn::Overall::EMPTY == a.overall);
    CHECK(gn::Phase::ME_GENESIS == *a.next);
    CHECK_FALSE(gn::admit(gn::Phase::ME_GENESIS, a).refused());

    using Mutate = void (*)(gn::Observed &);
    const std::pair<const char *, Mutate> facts[] = {
        { "ME epoch", [](gn::Observed &o) { o.meEpoch = 99; } },
        { "journal", [](gn::Observed &o) { o.core.journalEnabled = true; } },
        { "config", [](gn::Observed &o) { o.core.configVersion = 1; } },
        { "gate open", [](gn::Observed &o) { o.core.gateState = gn::GATE_OPEN; o.core.gateReasons = 0; } },
        { "gate admin", [](gn::Observed &o) { o.core.gateReasons = 1; } },
        { "limits", [](gn::Observed &o) { o.core.limits.configVersion = 1; } },
        { "balance", [](gn::Observed &o) { o.core.balances[{ 1, 0 }] = { 5, 0 }; } },
        { "hold", [](gn::Observed &o) { o.core.holds = 1; } },
        { "order", [](gn::Observed &o) { o.core.orders = 1; } },
        { "trade", [](gn::Observed &o) { o.core.lastAppliedTradeId = 1; } },
        { "feed epoch", [](gn::Observed &o) { o.core.feedMeEpoch = 5; } },
        { "feed cursor", [](gn::Observed &o) { o.core.lastAppliedJournalSeq = 1; } },
        { "halt", [](gn::Observed &o) { o.core.feedHalted = true; } },
    };
    for (const auto &[name, mutate] : facts)
    {
        CAPTURE(name);
        gn::Observed o = empty;
        mutate(o);
        const gn::Assessment n = gn::assess(p, o);
        CHECK(gn::Overall::EMPTY != n.overall);
        const gn::Refusal r = gn::admit(gn::Phase::ME_GENESIS, n);
        CHECK(std::string("cluster is not empty: genesis refused") == r.line);
    }
}

TEST_CASE("state: after each phase k, status names k and the next verb is admitted, every other verb refused")
{
    const gn::GenesisPlan p = plan();
    const gn::Phase stateful[] = { gn::Phase::ME_GENESIS, gn::Phase::ARM_MONEY_JOURNAL, gn::Phase::CORE_GENESIS,
        gn::Phase::CONFIGURE_RISK, gn::Phase::FUND };
    for (std::size_t k = 0; k < 5; ++k)
    {
        CAPTURE(gn::phaseName(stateful[k]));
        const gn::Assessment a = gn::assess(p, after(p, stateful[k]));
        REQUIRE(gn::Overall::PREFIX == a.overall);
        CHECK(stateful[k] == *a.lastComplete);
        const gn::Phase next = k < 4 ? stateful[k + 1] : gn::Phase::VERIFY_FUNDED;
        CHECK(next == *a.next);
        for (gn::Phase verb : gn::ALL_PHASES)
        {
            const gn::Refusal r = gn::admit(verb, a);
            const bool allowed = verb == next || (4 == k && gn::Phase::ACTIVATE == verb);
            CAPTURE(gn::phaseName(verb));
            CHECK(allowed == !r.refused());
            if (r.refused() && gn::Phase::ME_GENESIS != verb)
            {
                CHECK(0 == r.line.rfind("genesis state is not a prefix of the plan: ", 0));
            }
        }
    }
    const gn::Assessment done = gn::assess(p, after(p, gn::Phase::ACTIVATE));
    CHECK(gn::Overall::COMPLETE == done.overall);
    CHECK(gn::Phase::ACTIVATE == *done.lastComplete);
    CHECK(std::string("cluster is not empty: genesis refused") == gn::admit(gn::Phase::ME_GENESIS, done).line);
}

TEST_CASE("state: a partial phase is not a prefix; the refusal names it and the recovery is wipe and redo")
{
    const gn::GenesisPlan p = plan();
    struct Case
    {
        const char *name;
        gn::Phase verb;
        gn::Observed state;
    };
    std::vector<Case> cases;
    {
        gn::Observed o = after(p, gn::Phase::CORE_GENESIS);
        o.core.gateState = gn::GATE_SUSPENDED;
        o.core.gateReasons = gn::GATE_REASON_GENESIS_BIT;
        o.core.feedMeEpoch = 0;
        o.core.lastAppliedJournalSeq = 0;
        cases.push_back({ "core_genesis stopped before the gate OPEN", gn::Phase::CORE_GENESIS, o });
        cases.push_back({ "core_genesis stopped before the gate OPEN, next verb", gn::Phase::CONFIGURE_RISK, o });
        o.core.behaviorVersion = 4;
        cases.push_back({ "a CoreConfig at another behaviour is not the genesis record", gn::Phase::CONFIGURE_RISK, o });
        o.core.behaviorVersion = gn::CORE_BEHAVIOR;
        o.core.configVersion = 2;
        cases.push_back({ "a second CoreConfig is not part of a genesis", gn::Phase::CONFIGURE_RISK, o });
    }
    {
        gn::Observed o = after(p, gn::Phase::CORE_GENESIS);
        o.core.markets[0].riskConfigVersion = p.riskConfigVersion;
        o.core.markets[0].maxQuantity = p.risk[0].maxQuantity;
        o.core.markets[0].minQuantity = p.risk[0].minQuantity;
        o.core.markets[0].maxNotional = p.risk[0].maxNotional;
        cases.push_back({ "configure_risk after one row", gn::Phase::CONFIGURE_RISK, o });
    }
    {
        gn::Observed o = after(p, gn::Phase::CONFIGURE_RISK);
        o.core.balances[{ 1, 0 }] = { p.funding[0].amount, 0 };
        cases.push_back({ "fund in the middle of the deposits", gn::Phase::FUND, o });
    }
    {
        gn::Observed o = after(p, gn::Phase::FUND);
        o.meEpoch = p.genesisId + 2;
        cases.push_back({ "a foreign ME genesis", gn::Phase::VERIFY_FUNDED, o });
    }
    {
        gn::Observed o = after(p, gn::Phase::FUND);
        o.core.lastAppliedTradeId = 4;
        cases.push_back({ "trading during a genesis", gn::Phase::ACTIVATE, o });
    }
    for (const Case &c : cases)
    {
        CAPTURE(c.name);
        const gn::Assessment a = gn::assess(p, c.state);
        CHECK(gn::Overall::NOT_A_PREFIX == a.overall);
        const gn::Refusal r = gn::admit(c.verb, a);
        CHECK(0 == r.line.rfind("genesis state is not a prefix of the plan: ", 0));
        CHECK(std::string::npos != r.recovery.find("wipe both clusters and redo"));
        CHECK(std::string("cluster is not empty: genesis refused") == gn::admit(gn::Phase::ME_GENESIS, a).line);
    }
}

TEST_CASE("state: after verify_funded activate follows; a leftover record judges nothing; a record alone is foreign")
{
    const gn::GenesisPlan p = plan();
    gn::Observed o = after(p, gn::Phase::ACTIVATE);
    o.activation = {};
    gn::Assessment a = gn::assess(p, o);
    CHECK(gn::Overall::PREFIX == a.overall);
    CHECK(gn::Phase::VERIFY_FUNDED == *a.next); // activate sends nothing: the state is the funded genesis
    CHECK_FALSE(gn::admit(gn::Phase::ACTIVATE, a).refused());
    CHECK(gn::admit(gn::Phase::FUND, a).refused());

    // a leftover record (unreadable, or of another genesis) judges nothing: activate rewrites it
    for (const bool unreadable : { true, false })
    {
        o.activation = {};
        if (unreadable)
        {
            o.activation.problem = "not JSON";
        }
        else
        {
            o.activation.present = true;
            o.activation.genesisId = 42;
        }
        a = gn::assess(p, o);
        CHECK(gn::Overall::PREFIX == a.overall);
        CHECK(gn::Phase::VERIFY_FUNDED == *a.next);
        CHECK_FALSE(gn::admit(gn::Phase::ACTIVATE, a).refused());
    }

    gn::Observed record = after(p, gn::Phase::ARM_MONEY_JOURNAL); // no genesis record on the core
    record.activation.present = true;
    record.activation.genesisId = p.genesisId;
    CHECK(gn::Overall::NOT_A_PREFIX == gn::assess(p, record).overall);

    // a record of an earlier genesis does not count, and does not block a new one
    gn::Observed stale;
    stale.core.gateReasons = gn::GATE_REASON_GENESIS_BIT;
    stale.activation.present = true;
    stale.activation.genesisId = 42;
    CHECK(gn::Overall::EMPTY == gn::assess(p, stale).overall);
}

TEST_CASE("state: an activated cluster is COMPLETE while it trades; funding is not judged after the activation")
{
    const gn::GenesisPlan p = plan();
    gn::Observed o = after(p, gn::Phase::ACTIVATE);
    o.core.orders = 12;
    o.core.lastAppliedTradeId = 40;
    o.core.lastAppliedJournalSeq = 300;
    o.core.balances.clear();
    o.core.balances[{ 1, 0 }] = { 3, 9 };
    const gn::Assessment a = gn::assess(p, o);
    CHECK(gn::Overall::COMPLETE == a.overall);
    CHECK(std::string("cluster is not empty: genesis refused") == gn::admit(gn::Phase::ME_GENESIS, a).line);
}

TEST_CASE("state: the prefix and emptiness switches (the negative-control seams) admit anything")
{
    const gn::GenesisPlan p = plan();
    gn::Observed o = after(p, gn::Phase::CONFIGURE_RISK);
    o.core.balances[{ 1, 0 }] = { 1, 0 };
    const gn::Assessment a = gn::assess(p, o);
    CHECK(gn::admit(gn::Phase::FUND, a).refused());
    CHECK_FALSE(gn::admit(gn::Phase::FUND, a, true, false).refused());
    CHECK(gn::admit(gn::Phase::ME_GENESIS, a).refused());
    CHECK_FALSE(gn::admit(gn::Phase::ME_GENESIS, a, false, true).refused());
}

TEST_CASE("settings: an unknown GENESIS_ variable is refused by name")
{
    // every GENESIS_* name the parser looks up is on the strict list (so a real setting is never refused) ...
    std::set<std::string> asked;
    for (const bool tool : { false, true })
    {
        for (const char *mode : { "external", "embedded" })
        {
            auto env = baseEnv();
            env["GENESIS_DRIVER_MODE"] = mode;
            cluster_tools::runtime::DirProbe probe;
            probe.isDirectory = [](const std::string &) { return true; };
            probe.isWritable = [](const std::string &) { return true; };
            gn::parseGenesisSettings(
                [&](const char *key) -> const char * {
                    asked.insert(key);
                    const auto it = env.find(key);
                    return env.end() == it ? nullptr : it->second.c_str();
                },
                tool, probe);
        }
    }
    const std::vector<std::string> &keys = gn::genesisSettingKeys();
    for (const std::string &name : asked)
    {
        if (0 == name.compare(0, 8, "GENESIS_"))
        {
            CAPTURE(name);
            CHECK(std::find(keys.begin(), keys.end(), name) != keys.end());
        }
    }
    // ... and the list is exactly what the parser reads (the package manifest's settings come from it)
    CHECK(std::set<std::string>(keys.begin(), keys.end()) == asked);
    CHECK(keys.size() == asked.size());
    // ... a valid environment has nothing to refuse, and a typo is refused by name
    std::vector<std::string> names;
    for (const auto &kv : baseEnv())
    {
        names.push_back(kv.first);
    }
    names.push_back("BRIDGE_TYPO");
    CHECK(gn::unknownGenesisSettings(names).empty());
    names.push_back("GENESIS_REPLY_TIMEOUT");
    const std::vector<std::string> refused = gn::unknownGenesisSettings(names);
    REQUIRE(refused.size() == 1);
    CHECK(refused[0].find("GENESIS_REPLY_TIMEOUT is not a ct-genesis setting") != std::string::npos);
}

// ------------------------------------------------------------------ the gate mode

TEST_CASE("plan: the gate mode is required, one of two strings, never defaulted")
{
    CHECK(gn::GateMode::OPEN_AT_GENESIS == gn::parsePlan(example()).plan.gate);
    const gn::PlanResult held = gn::parsePlan(replaced(example(), "\"OPEN_AT_GENESIS\"", "\"HELD_FOR_GO_LIVE\""));
    REQUIRE(held.ok());
    CHECK(gn::GateMode::HELD_FOR_GO_LIVE == held.plan.gate);
    CHECK(anyContains(gn::parsePlan(replaced(example(), "  \"gate\": \"OPEN_AT_GENESIS\",\n", "")).errors,
        "the genesis input.gate is required"));
    CHECK(anyContains(gn::parsePlan(replaced(example(), "\"OPEN_AT_GENESIS\"", "\"OPEN\"")).errors,
        "the genesis input.gate must be \"HELD_FOR_GO_LIVE\" or \"OPEN_AT_GENESIS\", got \"OPEN\""));
    CHECK(anyContains(gn::parsePlan(replaced(example(), "\"OPEN_AT_GENESIS\"", "1")).errors,
        "the genesis input.gate must be \"HELD_FOR_GO_LIVE\" or \"OPEN_AT_GENESIS\", got "));
    CHECK(anyContains(gn::parsePlan(replaced(example(), "\"gate\": \"OPEN_AT_GENESIS\",",
                                       "\"gate\": \"OPEN_AT_GENESIS\", \"gate\": \"HELD_FOR_GO_LIVE\",")).errors,
        "duplicate key \"gate\""));
}

TEST_CASE("state: a held genesis is done at SUSPENDED/GENESIS exactly; any other reason is foreign")
{
    gn::GenesisPlan p = plan();
    p.gate = gn::GateMode::HELD_FOR_GO_LIVE;
    gn::Observed o;
    o = after(p, gn::Phase::CORE_GENESIS);
    o.core.gateState = gn::GATE_SUSPENDED;
    o.core.gateReasons = gn::GATE_REASON_GENESIS_BIT;
    const auto coreLine = [&](const gn::GenesisPlan &plan_) { return gn::assess(plan_, o).lines[2]; };
    CHECK(gn::PhaseStatus::DONE == coreLine(p).status);
    CHECK(std::string::npos != coreLine(p).detail.find("held for the go-live"));
    o.core.gateReasons = gn::GATE_REASON_GENESIS_BIT | (1u << 2); // BRIDGE_HALT beside GENESIS
    CHECK(gn::PhaseStatus::FOREIGN == coreLine(p).status);
    CHECK(coreLine(p).detail == "the global gate is SUSPENDED (reasons 0x24: BRIDGE_HALT, GENESIS), a held genesis expects SUSPENDED/GENESIS (0x20)");
    // the same held gate under an OPEN_AT_GENESIS plan is a core_genesis that has not opened it yet
    o.core.gateReasons = gn::GATE_REASON_GENESIS_BIT;
    CHECK(gn::PhaseStatus::PARTIAL == coreLine(plan()).status);
}

TEST_CASE("state: the funded check takes the gate rule of the plan's mode")
{
    gn::GenesisPlan held = plan();
    held.gate = gn::GateMode::HELD_FOR_GO_LIVE;
    gn::CoreObserved c;
    c.gateState = gn::GATE_SUSPENDED;
    c.gateReasons = gn::GATE_REASON_GENESIS_BIT;
    CHECK(gn::gateRule(held, c).empty());
    CHECK(gn::gateRule(plan(), c) == "the global gate is SUSPENDED (reasons 0x20: GENESIS)");
    c.gateReasons = gn::GATE_REASON_GENESIS_BIT | (1u << 1);
    CHECK(gn::gateRule(held, c) == "the global gate is SUSPENDED (reasons 0x22: RETENTION_BUDGET, GENESIS), a held genesis expects SUSPENDED/GENESIS (0x20) or OPEN");
    c.gateState = gn::GATE_OPEN;
    c.gateReasons = 0;
    CHECK(gn::gateRule(held, c).empty());
    CHECK(gn::gateRule(plan(), c).empty());
    // the start check's reasons, and a state this build does not know: named, never OPEN
    c.gateState = gn::GATE_SUSPENDED;
    c.gateReasons = (1u << 9) | (1u << 10) | (1u << 11);
    CHECK(gn::gateRule(plan(), c) == "the global gate is SUSPENDED (reasons 0xe00: START_CHECK, CORE_BEHIND, MATCH_BEHIND)");
    c.gateState = 2;
    c.gateReasons = 0;
    CHECK(gn::gateRule(plan(), c) == "the global gate is unknown 2 (reasons 0x0: none)");
    CHECK_FALSE(gn::gateRule(held, c).empty());
    // fundedCheck reads it: a funded held state passes at SUSPENDED/GENESIS
    gn::Observed o = after(held, gn::Phase::FUND);
    o.core.gateState = gn::GATE_SUSPENDED;
    o.core.gateReasons = gn::GATE_REASON_GENESIS_BIT;
    CHECK(gn::fundedCheck(held, o).empty());
    CHECK(gn::fundedCheck(plan(), o) == "the global gate is SUSPENDED (reasons 0x20: GENESIS)");
}

TEST_CASE("catalog: a plan requires dense IDs, named pairs, identical ladders and all risk rows")
{
    std::ifstream file(CT_GENESIS_CATALOG);
    std::stringstream text;
    text << file.rdbuf();
    const std::string input = text.str();
    const auto valid = gn::parsePlan(input);
    REQUIRE_MESSAGE(valid.ok(), (valid.errors.empty() ? "" : valid.errors.front()));
    const auto &p = valid.plan;
    REQUIRE(2 == p.markets.size());
    REQUIRE(3 == p.assets.size());
    CHECK("X1-ETH" == p.markets[1].symbol);
    CHECK("ETH" == p.assets[p.markets[1].quoteAssetId].code);
    CHECK(p.funding.empty());
    CHECK(p.markets.size() == p.risk.size());

    const auto refused = [&](const std::string &from, const std::string &to, const std::string &why) {
        CAPTURE(from);
        CAPTURE(to);
        CAPTURE(why);
        CHECK(anyContains(gn::parsePlan(replaced(input, from, to)).errors, why));
    };
    refused("\"catalogVersion\": 2,", "", "catalogVersion is required");
    refused("\"catalogVersion\": 2", "\"catalogVersion\": 1", "catalogVersion must be in [2, 2]");
    refused("\"catalogVersion\": 2", "\"catalogVersion\": \"2\"", "catalogVersion must be an integer");
    refused("\"assetId\": 2", "\"assetId\": 5", "expected consecutive assetId");
    refused("\"assetId\": 2", "\"assetId\": 64", "assetId must be in [0, 63]");
    refused("\"assetId\": 2", "\"assetId\": 0", "assetId 0 appears twice");
    for (const std::string code : { "", "x1", "X-", "X*1" })
    {
        refused("\"code\": \"X1\"", "\"code\": \"" + code + "\"", "code must match [A-Z0-9]");
    }
    refused("\"code\": \"X1\"", "\"code\": \"ETH\"", "duplicate code ETH");
    refused("\"code\": \"X1\"", "\"code\": \"AAA\"", "symbol must be AAA-ETH");
    refused("\"scale\": 8", "\"scale\": 1", "scale must be in [8, 8]");
    refused("\"baseAssetId\": 2", "\"baseAssetId\": 99", "asset that core.assets does not list");
    refused("\"baseAssetId\": 2", "\"baseAssetId\": 1", "same base and quote");
    refused("\"lotSize\": 100000", "\"lotSize\": 0", "lotSize must be in [1,");
    refused("\"marketId\": 2", "\"marketId\": 65", "marketId must be in [1, 64]");
    refused("\"marketId\": 2", "\"marketId\": 1", "me.markets: marketId 1 appears twice");
    refused("\"tickSize\": 1000000", "\"tickSize\": 1000", "ticks must be equal");
    refused("\"priceCollarBps\": 5000", "\"priceCollarBps\": 10001", "priceCollarBps must be in [0, 10000]");
    refused("\"funding\": []", "\"extra\": []", "funding is required");
    refused("\"me\": {", "\"matchingClusters\": [], \"me\": {", "unknown key \"matchingClusters\"");
    const std::string gap = replaced(replaced(replaced(input, "\"marketId\": 2", "\"marketId\": 7"),
        "\"marketId\": 2", "\"marketId\": 7"), "\"marketId\": 2", "\"marketId\": 7");
    CHECK(anyContains(gn::parsePlan(gap).errors, "expected consecutive marketId"));
    auto missingRisk = input;
    const auto last = missingRisk.rfind("\"marketId\": 2");
    const auto start = missingRisk.rfind(",\n      {", last);
    const auto end = missingRisk.find("\n      }", last);
    REQUIRE((start != std::string::npos && end != std::string::npos));
    missingRisk.erase(start, end + 8 - start);
    CHECK(anyContains(gn::parsePlan(missingRisk).errors, "core market 2 has no risk row"));
    refused("\"funding\": []", R"("funding": [
        {"userId":1,"assetId":2,"amount":9223372036854775807,"requestIdHigh":1,"requestIdLow":1},
        {"userId":1,"assetId":2,"amount":1,"requestIdHigh":1,"requestIdLow":2}])", "funding for this user and asset would overflow");
}

TEST_CASE("catalog: core-risk-v1 uses the same two-market vector as the core and requires one proof per member")
{
    std::ifstream file(CT_GENESIS_CATALOG);
    std::stringstream text;
    text << file.rdbuf();
    auto parsed = gn::parsePlan(text.str());
    REQUIRE(parsed.ok());
    const auto digest = gn::catalogRiskDigest(parsed.plan);
    CHECK("cfdc435ad43f3491d1bc801e92690ec0403c251af613a73bd999c9d34e35e8d4" == digest);
    ++parsed.plan.genesisId;
    CHECK(digest != gn::catalogRiskDigest(parsed.plan));
    --parsed.plan.genesisId;
    ++parsed.plan.riskConfigVersion;
    CHECK(digest != gn::catalogRiskDigest(parsed.plan));

    const std::string token = "riskSha256=" + digest;
    const gn::MemberBuild first{ "core", 0, "a:1", "build", "", token };
    gn::MemberBuild second{ "core", 1, "b:1", "build", "", token };
    CHECK(digest == gn::commonRiskDigest({ first, second }));
    for (const auto &bad : std::vector<std::string>{ "", "riskSha256=none", token + " " + token,
             token.substr(0, token.size() - 1), "riskSha256=" + std::string(64, 'a'), "riskSha256=" + std::string(64, 'g') })
    {
        second.health = bad;
        CHECK(gn::commonRiskDigest({ first, second }).empty());
    }
}

TEST_CASE("catalog: hash of the recorded ME ladders uses the canonical engine-config-v1 test vector")
{
    auto me = plan().me;
    me.bookCapacity = 4096;
    me.maxMatchesPerOrder = 100;
    me.markets = { { 7, "AAA-USD", 500000000, 1500000000, 500000 },
                   { 42, "ZZZ-USD", 1000000000, 2000000000, 1000000 } };
    CHECK("251824785580910312" == gn::engineConfigHash(me));
    const std::string key = "match_engine_effective_config_hash";
    const std::string sample = key + " 18014398509481984123\n";
    CHECK("18014398509481984123" == gn::effectiveConfigHash("# TYPE " + key + " gauge\n" + sample));
    CHECK("0" == gn::effectiveConfigHash(key + " 0\n"));
    CHECK(gn::effectiveConfigHash("other_" + sample).empty());
    CHECK(gn::effectiveConfigHash(sample + sample).empty());
    CHECK(gn::effectiveConfigHash(key + " 1e6\n").empty());
}

TEST_CASE("services: core_sessions is read by class; a member without the class says nothing")
{
    const std::string page = "# TYPE core_sessions gauge\ncore_sessions{class=\"BRIDGE\"} 2\ncore_sessions{class=\"FORWARDER\"} 0\n";
    CHECK(2.0 == gn::coreSessions(page, "BRIDGE").value());
    CHECK(0.0 == gn::coreSessions(page, "FORWARDER").value());
    CHECK_FALSE(gn::coreSessions(page, "PROJECTOR").has_value());
    CHECK_FALSE(gn::coreSessions("core_sessions{class=\"BRIDGE\"} x\n", "BRIDGE").has_value());
    CHECK(gn::missingServices({ true, true, "" }).empty());
    CHECK("BRIDGE" == gn::missingServices({ true, false, "" }));
    CHECK("FORWARDER" == gn::missingServices({ false, true, "" }));
    CHECK("FORWARDER and BRIDGE" == gn::missingServices({ true, true, "core member 1: cannot read /metrics: 503" }));
}

TEST_CASE("services: the gate rules with NO_MATCHING")
{
    gn::CoreObserved c;
    c.gateState = gn::GATE_SUSPENDED;
    c.gateReasons = 0x2020;
    CHECK(gn::heldGate(c));
    CHECK_FALSE(gn::openedGate(c));
    CHECK("SUSPENDED (reasons 0x2020: GENESIS, NO_MATCHING)" == gn::gateNamed(c));
    c.gateReasons = 0x2000;
    CHECK_FALSE(gn::heldGate(c));
    CHECK(gn::openedGate(c));
    c.gateReasons = 0x2004; // a bridge halt beside it does not lift by itself
    CHECK_FALSE(gn::heldGate(c));
    CHECK_FALSE(gn::openedGate(c));
}

// ------------------------------------------------------------------ the versions a genesis records

namespace {

std::string withVersions(const std::string &block)
{
    return replaced(example(), "\"catalogVersion\": 2,", "\"catalogVersion\": 2, \"versions\": " + block + ",");
}

}

TEST_CASE("versions: an input without them has this build's, and its own line reads back as named")
{
    const gn::PlanResult bare = gn::parsePlan(example());
    REQUIRE(bare.ok());
    CHECK_FALSE(bare.plan.versionsNamed);
    CHECK(gn::otherVersions(bare.plan).empty());
    const std::string line = gn::versionsJson(bare.plan.versions);
    CHECK("{\"meImpl\":\"array\",\"meBehavior\":2,\"meMaxWire\":15,\"coreBehavior\":5,\"coreMaxWire\":15}" == line);
    const gn::PlanResult full = gn::parsePlan(withVersions(line));
    REQUIRE(full.ok());
    CHECK(full.plan.versionsNamed);
    CHECK(full.plan.versions == bare.plan.versions);
    CHECK(gn::otherVersions(full.plan).empty());
}

TEST_CASE("versions: another build's are read, named, and not sent")
{
    const gn::PlanResult r = gn::parsePlan(
        withVersions("{\"meImpl\":\"array\",\"meBehavior\":2,\"meMaxWire\":14,\"coreBehavior\":5,\"coreMaxWire\":14}"));
    REQUIRE(r.ok());
    CHECK("versions.meMaxWire is 14, this ct-genesis writes 15: start a new genesis" == gn::otherVersions(r.plan));
    CHECK(15 == r.plan.me.maxWireVersion);
    gn::GenesisPlan direct = plan();
    direct.versions.meImpl = "direct";
    CHECK("versions.meImpl is direct, this ct-genesis writes array: start a new genesis" == gn::otherVersions(direct));
    CHECK(anyContains(gn::parsePlan(withVersions("{\"meBehavior\":2,\"meMaxWire\":0,\"coreBehavior\":\"5\",\"coreMaxWire\":65535,\"x\":1}")).errors,
        "versions.meImpl is required"));
    const auto errors = gn::parsePlan(withVersions("{\"meImpl\":\"\",\"meBehavior\":2,\"meMaxWire\":0,\"coreBehavior\":\"5\",\"coreMaxWire\":65535,\"x\":1}")).errors;
    CHECK(5 == errors.size());
}

TEST_CASE("versions: an exchange is judged by the ones it recorded, not by this build's")
{
    gn::GenesisPlan p = plan();
    p.versions.coreMaxWire = 14;
    p.versions.meMaxWire = 14;
    p.versionsNamed = true;
    gn::Observed o = after(p, gn::Phase::ACTIVATE);
    o.core.maxWireVersion = 14;
    CHECK(gn::catalogMismatch(p, o.core).empty());
    CHECK(gn::coreGrowthIssue(p, o.core).empty());
    CHECK(gn::changedAfterGenesis(p, o.core).empty());
    CHECK(gn::activatedGenesis(p, o));
    o.core.maxWireVersion = 15; // raised by a later update
    CHECK(gn::coreGrowthIssue(p, o.core).empty());
    CHECK_FALSE(gn::changedAfterGenesis(p, o.core).empty());
    o.core.maxWireVersion = 13;
    CHECK(std::string::npos != gn::coreGrowthIssue(p, o.core).find("13 is below the genesis one, 14"));
    // the members must write what was recorded; a build that stopped at it is enough, one that dropped it is not
    const std::string hash = gn::engineConfigHash(p.me);
    std::vector<gn::MemberBuild> members{ { "core", 0, "h:1", "c0", "", "wire=14-14 behaviors=5 layouts=12 riskSha256=none" },
        { "ME", 0, "h:2", "m0", "", "wire=14-16 behaviors=2", hash } };
    CHECK("" == gn::catalogMemberRefusal(p, members, false));
    members[1].health = "wire=15-16 behaviors=2";
    CHECK(std::string::npos != gn::catalogMemberRefusal(p, members, false).find("wire 14"));
}
