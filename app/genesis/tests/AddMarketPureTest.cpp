// ct-genesis add-market, the pure parts: the strict input, the command line, what the ME members report, the outcomes.
#include "doctest/doctest.h"

#include <fstream>
#include <limits>
#include <set>
#include <sstream>
#include <string>
#include <vector>

#include "genesis/AddMarket.h"
#include "genesis/MemberHealth.h"

namespace gn = cluster_tools::app::genesis;
namespace dm = cluster_tools::domain;
using Step = gn::AddMarketCommand::Step;

namespace {

std::string example()
{
    std::ifstream in(CT_ADD_MARKET_EXAMPLE);
    std::stringstream s;
    s << in.rdbuf();
    return s.str();
}

std::string with(const std::string &from, const std::string &to)
{
    std::string text = example();
    const auto at = text.find(from);
    REQUIRE(at != std::string::npos);
    return text.replace(at, from.size(), to);
}

bool refused(const std::string &text, const std::string &why)
{
    std::string all;
    for (const std::string &e : gn::parseListing(text).errors)
    {
        all += e + "\n";
    }
    INFO(all);
    CHECK(all.find(why) != std::string::npos);
    return !all.empty();
}

std::vector<std::string> words(const std::string &line)
{
    std::istringstream in(line);
    std::vector<std::string> out;
    for (std::string w; in >> w;)
    {
        out.push_back(w);
    }
    return out;
}

const std::string FLAGS = " --core-build c0 --match-build m0";

std::string metrics(const std::string &hash, const std::string &version = "7")
{
    return "# HELP match_engine_effective_impl x\nmatch_engine_effective_impl 0\n"
           "match_engine_effective_book_capacity 80\nmatch_engine_effective_max_matches_per_order 10\n"
           "match_engine_effective_max_orders_per_level 0\nmatch_engine_effective_config_hash " + hash + "\n"
           "match_engine_effective_config_version " + version + "\n"
           "match_add_market_accepted_total 1\nmatch_add_market_duplicates_total 2\nmatch_add_market_stale_total 3\n"
           "match_add_market_rejects_total 4\n";
}

}

TEST_CASE("the add-market input is read whole and strict")
{
    const gn::ListingResult r = gn::parseListing(example());
    REQUIRE(r.ok());
    const gn::MarketListing &l = r.listing;
    CHECK(l.genesisId == 7301000000000002);
    CHECK(l.expectedConfigVersion == 1);
    CHECK((l.market == gn::CoreMarket{ 3, "X2-USD", 3, 4, 1'000'000, 1'000'000, 1'000'000'000'000, 100'000 }));
    CHECK(l.risk.marketId == 3);
    CHECK(l.risk.maxOrdersPerMin == 30'000);
    CHECK(l.risk.marketBuySlippageBps == 100);
    CHECK(l.examplePrice == 100'000'000);
    CHECK(l.exampleQuantity == 100'000'000);
    REQUIRE(l.newAssets.size() == 2);
    CHECK((l.newAssets[1] == gn::CoreAsset{ 4, "USD", 8 }));

    CHECK(refused(with("\"lotSize\": 100000", "\"lotSize\": 100000, \"lot\": 1"), "market has an unknown key \"lot\""));
    CHECK(refused(with("  \"expectedConfigVersion\": 1,\n", ""), "expectedConfigVersion is required"));
    CHECK(refused(with("\"expectedConfigVersion\": 1", "\"expectedConfigVersion\": 0"), "expectedConfigVersion must be in"));
    CHECK(refused(with("\"expectedConfigVersion\": 1", "\"expectedConfigVersion\": 4294967295"), "expectedConfigVersion must be in"));
    CHECK(refused(with("\"price\": 100000000", "\"price\": 1.5"), "not valid JSON"));
    CHECK(refused(with("X2-USD", "SEVENTEEN-CHARS-X"), "market.symbol must be 1..16"));
    CHECK(refused(with("\"code\": \"X2\"", "\"code\": \"NINECHARS\""), "newAssets[0].code must be 1..8"));
    CHECK(refused(with("\"marketId\": 3", "\"marketId\": 3, \"marketId\": 4"), "marketId"));
}

TEST_CASE("the add-market command line names every value once")
{
    const auto prepare = gn::parseAddMarket(words("prepare f.json" + FLAGS));
    REQUIRE(prepare.error == "");
    CHECK(prepare.command.step == Step::PREPARE);
    CHECK(prepare.command.file == "f.json");
    for (const char *line : { "prepare", "prepare f.json", "prepare --market-id 3" })
    {
        CAPTURE(line);
        CHECK(gn::parseAddMarket(words(line)).error != "");
    }
    const auto core = gn::parseAddMarket(words("core f.json" + FLAGS));
    REQUIRE(core.error == "");
    CHECK(core.command.step == Step::CORE);
    CHECK(core.command.file == "f.json");
    CHECK(core.command.coreBuild == "c0");
    CHECK(core.command.matchBuild == "m0");
    const auto match = gn::parseAddMarket(words("match --market-id 3" + FLAGS));
    REQUIRE(match.error == "");
    CHECK(match.command.step == Step::MATCH);
    CHECK(match.command.marketId == 3);
    const auto open = gn::parseAddMarket(words("open --market-id 3" + FLAGS));
    REQUIRE(open.error == "");
    CHECK(open.command.step == Step::OPEN);
    CHECK(open.command.marketId == 3);
    CHECK(open.command.coreBuild == "c0");
    CHECK(gn::parseAddMarket(words("status --market-id 3")).error == "");

    for (const std::string &line : std::vector<std::string>{ "", "close", "open", "open --market-id 3", "open --market-id 0" + FLAGS, "open" + FLAGS,
             "open f.json --market-id 3" + FLAGS, "core", "core" + FLAGS, "core f.json",
             "core f.json --market-id 3" + FLAGS, "match" + FLAGS, "match f.json --market-id 3" + FLAGS,
             "match --market-id 3", "match --market-id 0" + FLAGS, "match --market-id 65" + FLAGS,
             "match --market-id 3x" + FLAGS, "match --market-id 3 --market-id 3" + FLAGS, "match --market-id 3" + FLAGS + " --row",
             "match --market-id 3 --core-build unknown --match-build m0", "match --market-id 3 --core-build c0",
             "match --market-id 3 --match-config-version 7" + FLAGS, "status", "status --market-id 3" + FLAGS })
    {
        CAPTURE(line);
        CHECK(gn::parseAddMarket(words(line)).error != "");
    }
}

TEST_CASE("a metric is one unlabelled integer sample")
{
    const std::string body = "# HELP a x\n# TYPE a counter\na 5\nab 6\nb{x=\"1\"} 7\nc 1.5\nd 1\nd 2\n";
    CHECK(gn::metricValue(body, "a") == 5);
    for (const char *name : { "b", "c", "d", "e" })
    {
        CAPTURE(name);
        CHECK_FALSE(gn::metricValue(body, name).has_value());
    }
}

TEST_CASE("the config hash of an ME member proves which rows it holds")
{
    const std::vector<dm::MarketDef> catalog = { { 1, "A-B", 10, 100, 1 }, { 2, "C-B", 10, 100, 2 }, { 3, "D-B", 5, 50, 1 } };
    for (std::size_t n = 1; n <= catalog.size(); ++n)
    {
        dm::EngineConfig config;
        config.impl = dm::EngineImpl::ARRAY;
        config.bookCapacity = 80;
        config.maxMatchesPerOrder = 10;
        config.markets.assign(catalog.begin(), catalog.begin() + static_cast<std::ptrdiff_t>(n));
        gn::MemberBuild member{ "ME", 0, "h:1", "m0", "", "", gn::engineConfigHash(config), metrics("1") };
        const gn::MatchMember m = gn::matchMember(member);
        REQUIRE(m.problem == "");
        CHECK(gn::recordedRows(m, catalog) == n);
        CHECK(m.stale == 3);
        CHECK(m.configVersion == 7u);
        auto other = catalog;
        other[0].tickSize = 5; // one value of one row
        CHECK_FALSE(gn::recordedRows(m, other).has_value());
    }
    gn::MemberBuild old{ "ME", 0, "h:1", "m0", "", "", "1", "match_engine_effective_impl 0\n" };
    CHECK(gn::matchMember(old).problem.find("/metrics has no") == 0);
}

TEST_CASE("a row must fit the room of every ME member")
{
    gn::MatchMember m;
    m.memberId = 1;
    m.costBytes = 7'640;
    const dm::MarketDef row{ 3, "D-B", 5, 50, 5 };
    m.roomBytes = 7'640;
    CHECK(gn::listingRoomRefusal({ m }, row) == "");
    m.roomBytes = 7'639;
    CHECK(gn::listingRoomRefusal({ m }, row) == "ME member 1 has room for 7639 bytes and market 3 needs 7640");
    CHECK(gn::listingRoomRefusal({}, row) != "");
    m.costBytes = -1;
    CHECK(gn::listingRoomRefusal({ m }, row).find("does not know whether market 3 fits") != std::string::npos);
}

TEST_CASE("the hash of a prepared market covers the genesis, the config version and the whole row")
{
    // the values of match's PreparedMarketHashTest; the second one is above an int64
    constexpr std::int64_t G = 1311768467463790321;
    const dm::MarketDef row{ 2, "ETH-USD", 100'000'000'000, 1'000'000'000'000, 10'000'000 };
    CHECK(gn::preparedHash(G, 1, row) == "8823853257290283644");
    CHECK(gn::preparedHash(G, 4, row) == "13619339414309543136");
    CHECK(gn::preparedHash(G + 1, 1, row) != "8823853257290283644");
    CHECK(gn::preparedHash(G, 1, { 2, "ETH-USD", 100'000'000'000, 1'000'000'000'000, 20'000'000 }) != "8823853257290283644");
    CHECK(gn::unsignedMetric("a 13619339414309543136\n", "a") == "13619339414309543136");
    CHECK(gn::unsignedMetric("a -1\n", "a") == "");
    CHECK(gn::unsignedMetric("a 1\na 1\n", "a") == "");
}

TEST_CASE("an ME member without a recorded configVersion has a problem")
{
    const auto problem = [](const std::string &body) {
        return gn::matchMember({ "ME", 0, "h:1", "m0", "", "", "1", body }).problem;
    };
    CHECK(problem(metrics("1", "4294967294")) == "");
    CHECK(problem(metrics("1", "0")) == "no genesis recorded (match_engine_effective_config_version 0)");
    for (const char *version : { "-1", "4294967295", "4294967303" }) // the last is 7 in 32 bits
    {
        CAPTURE(version);
        CHECK(problem(metrics("1", version)).find("is not a configVersion") != std::string::npos);
    }
    CHECK(problem(metrics("1", "7.0")) == "/metrics has no match_engine_effective_config_version");
    CHECK(problem(metrics("1") + "match_engine_effective_config_version 7\n") ==
        "/metrics has no match_engine_effective_config_version");
}

TEST_CASE("every way a step ends has its own exit code and name")
{
    using O = gn::Outcome;
    std::set<int> codes;
    std::set<std::string> names;
    for (const O o : { O::ACCEPTED, O::FAILED, O::REFUSED, O::DUPLICATE, O::STALE, O::REJECTED, O::NO_ANSWER })
    {
        codes.insert(gn::exitCode(o));
        names.insert(gn::outcomeName(o));
        CHECK(gn::exitCode(o) != 64);
        CHECK(gn::exitCode(o) != 70);
        CHECK(gn::exitCode(o) != 78);
    }
    CHECK(codes == std::set<int>{ 0, 1, 3, 10, 11, 12, 13 });
    CHECK(names.size() == 7);

    gn::AddMarketReport r;
    r.outcome = O::REJECTED;
    r.reason = "GATE_CLOSED";
    r.configVersion = 4;
    r.detail = "a \"quoted\"\nline";
    CHECK(gn::resultLine(Step::CORE, 3, r) ==
        "{\"schema\":\"ct-genesis-add-market/1\",\"step\":\"core\",\"marketId\":3,\"outcome\":\"REJECTED\","
        "\"reason\":\"GATE_CLOSED\",\"configVersion\":4,\"detail\":\"a \\\"quoted\\\"\\u000aline\"}");
}
