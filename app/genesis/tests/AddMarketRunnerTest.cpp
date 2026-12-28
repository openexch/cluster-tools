// AddMarketRunner over the in-process core and ME of FakeClusters.h: every way each step ends, what was sent when it
// did, and that repeating a step is safe.
#include "doctest/doctest.h"

#include <algorithm>
#include <fstream>
#include <functional>
#include <sstream>
#include <string>
#include <vector>

#include "FakeClusters.h"
#include "cluster_tools/domain/CoreNames.h"
#include "genesis/AddMarketRunner.h"
#include "genesis/MemberHealth.h"
#include "golden/golden_frames.inc"

namespace gn = cluster_tools::app::genesis;
namespace fk = cluster_tools::app::genesis::fake;
namespace dm = cluster_tools::domain;
using Step = gn::AddMarketCommand::Step;
using gn::Outcome;

namespace {

std::string file(const char *path)
{
    std::ifstream in(path);
    std::stringstream s;
    s << in.rdbuf();
    return s.str();
}

// A core and an ME that trade the catalog of the genesis example, three members each. The ME's recorded configVersion
// (7) is not the core's (1).
struct Pair
{
    fk::Clusters c;
    fk::FakeLinks links{ c };
    gn::MarketListing listing;
    gn::AddMarketCommand command;
    std::function<void(std::vector<gn::MemberBuild> &)> edit; // what the ME members report, changed
    std::string coreBuild = "c0";
    std::ostringstream out;
    std::int64_t now = 0;
    std::int64_t room = 1'000'000'000'000;
    std::int64_t cost = 1'000;
    bool ready = true; // the prepare step has run before the core step

    Pair()
    {
        const gn::PlanResult plan = gn::parsePlan(file(CT_GENESIS_CATALOG));
        REQUIRE(plan.ok());
        const gn::ListingResult parsed = gn::parseListing(file(CT_ADD_MARKET_EXAMPLE));
        REQUIRE(parsed.ok());
        listing = parsed.listing;
        c.genesisId = plan.plan.genesisId;
        c.configVersion = 1;
        c.behaviorVersion = 5;
        c.markets = plan.plan.markets;
        c.assets = plan.plan.assets;
        c.meEpoch = plan.plan.genesisId;
        c.feedMeEpoch = c.meEpoch;
        c.journalSeq = 41;
        c.me = plan.plan.me;
        c.me.configVersion = 7;
        command.marketId = 3;
        command.coreBuild = "c0";
        command.matchBuild = "m0";
    }

    std::vector<gn::MemberBuild> meMembers()
    {
        std::vector<gn::MemberBuild> all;
        for (int id = 0; id < 3; ++id)
        {
            gn::MemberBuild m{ "ME", id, "h:1", "m0", "" };
            m.meConfigHash = gn::engineConfigHash(c.me);
            m.metrics = "match_engine_effective_impl " + std::to_string(static_cast<int>(c.me.impl)) +
                "\nmatch_engine_effective_book_capacity " + std::to_string(c.me.bookCapacity) +
                "\nmatch_engine_effective_max_matches_per_order " + std::to_string(c.me.maxMatchesPerOrder) +
                "\nmatch_engine_effective_max_orders_per_level " + std::to_string(c.me.maxOrdersPerLevel) +
                "\nmatch_engine_effective_config_version " + std::to_string(c.me.configVersion) +
                "\nmatch_add_market_accepted_total " + std::to_string(c.meAccepted) +
                "\nmatch_add_market_duplicates_total " + std::to_string(c.meDuplicates) +
                "\nmatch_add_market_stale_total " + std::to_string(c.meStale) +
                "\nmatch_add_market_rejects_total " + std::to_string(c.meRejected) +
                "\nmatch_listing_room_bytes " + std::to_string(room) +
                "\nmatch_listing_cost_bytes " + std::to_string(cost) +
                "\nmatch_listing_prepared_market " + std::to_string(c.prepared[static_cast<std::size_t>(id)].market) +
                "\nmatch_listing_prepared_hash " + c.prepared[static_cast<std::size_t>(id)].hash +
                "\nmatch_listing_prepare_attempts_total " +
                std::to_string(c.prepared[static_cast<std::size_t>(id)].attempts) + "\n";
            all.push_back(m);
        }
        if (edit)
        {
            edit(all);
        }
        return all;
    }

    std::function<void()> beforeMatchSend;

    void prepareAll()
    {
        const dm::MarketDef row = gn::matchRows({ listing.market }).front();
        for (auto &p : c.prepared)
        {
            p = { row.marketId, gn::preparedHash(c.genesisId, static_cast<std::uint32_t>(c.me.configVersion), row), 1 };
        }
    }

    gn::AddMarketReport step(Step s)
    {
        if (ready && Step::CORE == s && c.me.markets.size() < static_cast<std::size_t>(listing.market.marketId))
        {
            prepareAll();
        }
        gn::AddMarketOptions o;
        o.coreMembers = [this] {
            std::vector<gn::MemberBuild> all;
            for (int id = 0; id < 3; ++id)
            {
                all.push_back({ "core", id, "h:1", 2 == id ? coreBuild : "c0", "" });
            }
            return all;
        };
        o.meMembers = [this] { return meMembers(); };
        o.nowMs = [this] { return now += 20; };
        o.beforeMatchSend = [this] {
            if (beforeMatchSend)
            {
                beforeMatchSend();
            }
        };
        gn::AddMarketRunner runner(links, o, out);
        command.step = s;
        return Step::PREPARE == s ? runner.prepare(command, listing) :
            Step::CORE == s ? runner.core(command, listing) : Step::MATCH == s ? runner.match(command) :
            Step::OPEN == s ? runner.open(command) :
            runner.status(command);
    }

    std::size_t sent() const { return c.listingFrames.size(); }

    // market 3 is recorded by both engines and waits only for ADMIN, on an exchange that is open
    void readyToOpen()
    {
        c.gate = 0;
        c.gateReasons = 0;
        REQUIRE(step(Step::CORE).outcome == Outcome::ACCEPTED);
        REQUIRE(step(Step::MATCH).outcome == Outcome::ACCEPTED);
        REQUIRE(c.marketReasons.at(3) == 1u);
    }
};

bool contains(const std::string &text, const std::string &part)
{
    INFO(text);
    CHECK(text.find(part) != std::string::npos);
    return text.find(part) != std::string::npos;
}

}

TEST_CASE("both commands are the engines' own bytes")
{
    gn::MarketListing l;
    l.genesisId = 0x1112131415161718LL;
    l.expectedConfigVersion = 0x21222324u;
    l.market = { 6, "SOL-EUR", 6, 7, 1'000'001, 2'000'002, 3'000'003, 4'000'004 };
    l.risk = { 6, 5'000'005, 6'000'006, 7'000'007, 8'000'008, 901, 902, 903, 904, 9'000'009, 905 };
    l.examplePrice = 10'000'010;
    l.exampleQuantity = 11'000'011;
    l.newAssets = { { 6, "SOL", 8 }, { 7, "EUR", 8 } };
    CHECK(gn::wire::addMarket(0x0102030405060708LL, l, dm::MONEY_WIRE_LOWEST) == JAVA_CORE_ADD_MARKET);
    CHECK(gn::wire::meAddMarket(l.genesisId, l.expectedConfigVersion, gn::matchRows({ l.market }).front(),
              dm::ORDER_WIRE_LOWEST) == JAVA_ME_ADD_MARKET);
}

TEST_CASE("a market is added in two steps and the ME gets exactly the core's row")
{
    Pair p;
    p.c.replyDelayMax = 5; // every answer arrives some polls later
    const auto core = p.step(Step::CORE);
    REQUIRE(core.outcome == Outcome::ACCEPTED);
    CHECK(core.configVersion == 2u);
    REQUIRE(p.c.markets.size() == 3);
    CHECK(p.c.markets.back() == p.listing.market);
    CHECK(p.c.assets.size() == 5);
    CHECK(p.c.me.markets.size() == 2);

    auto status = p.step(Step::STATUS);
    CHECK(status.outcome == Outcome::ACCEPTED);
    CHECK(contains(status.status, "\"gateReasons\":[\"ADMIN\",\"BOOK_PENDING\"]"));
    CHECK(contains(status.status, "{\"memberId\":2,\"listingRoomBytes\":1000000000000,\"listingCostBytes\":1000,\"preparedMarket\":3,\"preparedHash\":\"13307216058064805455\",\"market\":\"MISSING\"}"));

    p.listing = {}; // the match step reads nothing of the input
    const auto match = p.step(Step::MATCH);
    REQUIRE(match.outcome == Outcome::ACCEPTED);
    REQUIRE(p.c.me.markets.size() == 3);
    const dm::MarketDef &row = p.c.me.markets.back();
    CHECK(row.marketId == 3);
    CHECK(row.symbol == "X2-USD");
    CHECK(row.minPrice == 1'000'000);
    CHECK(row.maxPrice == 1'000'000'000'000);
    CHECK(row.tickSize == 1'000'000);
    CHECK(p.c.me.configVersion == 8);

    status = p.step(Step::STATUS);
    CHECK(contains(status.status, "\"gateReasons\":[\"ADMIN\"]"));
    CHECK(contains(status.status, "{\"memberId\":0,\"listingRoomBytes\":1000000000000,\"listingCostBytes\":1000,\"preparedMarket\":0,\"preparedHash\":\"0\",\"market\":\"HELD\"}"));
    CHECK(p.sent() == 2);
}

TEST_CASE("a repeated step changes nothing and says DUPLICATE")
{
    Pair p;
    REQUIRE(p.step(Step::CORE).outcome == Outcome::ACCEPTED);
    CHECK(p.step(Step::CORE).outcome == Outcome::DUPLICATE);
    REQUIRE(p.step(Step::MATCH).outcome == Outcome::ACCEPTED);
    CHECK(p.step(Step::CORE).outcome == Outcome::DUPLICATE); // also when the ME has the row
    CHECK(p.c.configVersion == 2);
    const std::size_t before = p.sent();
    // one member that has it is proof, two that are behind are not a reason to send
    p.edit = [&](std::vector<gn::MemberBuild> &all) {
        dm::EngineConfig old = p.c.me;
        old.markets.pop_back();
        all[0].meConfigHash = all[1].meConfigHash = gn::engineConfigHash(old);
    };
    CHECK(p.step(Step::MATCH).outcome == Outcome::DUPLICATE);
    CHECK(p.sent() == before);
}

TEST_CASE("the engines' refusals are told apart and change nothing")
{
    Pair p;
    p.listing.expectedConfigVersion = 9;
    auto r = p.step(Step::CORE);
    CHECK(r.outcome == Outcome::STALE);
    CHECK(r.configVersion == 1u);
    p.listing.expectedConfigVersion = 1;
    p.c.refuseListing = static_cast<std::uint8_t>(fk::money::CoreRejectReason::GATE_CLOSED);
    r = p.step(Step::CORE);
    CHECK(r.outcome == Outcome::REJECTED);
    CHECK(r.reason == "GATE_CLOSED");
    CHECK(p.c.markets.size() == 2);

    p.c.refuseListing = 0;
    REQUIRE(p.step(Step::CORE).outcome == Outcome::ACCEPTED);
    int reads = 0;
    p.edit = [&](std::vector<gn::MemberBuild> &) {
        if (2 == ++reads) // another command is recorded right after the last read
        {
            p.c.me.configVersion = 8;
        }
    };
    CHECK(p.step(Step::MATCH).outcome == Outcome::STALE);
    p.edit = {};
    p.c.refuseListingAtMe = true;
    CHECK(p.step(Step::MATCH).outcome == Outcome::REJECTED);
    CHECK(p.c.me.markets.size() == 2);
    p.c.refuseListingAtMe = false;
    CHECK(p.step(Step::MATCH).outcome == Outcome::ACCEPTED);
}

TEST_CASE("a command without an answer is never a failure that changed nothing")
{
    SUBCASE("the core applied it and the answer was lost")
    {
        Pair p;
        p.c.listingAckLost = true;
        CHECK(p.step(Step::CORE).outcome == Outcome::NO_ANSWER);
        CHECK(p.c.markets.size() == 3);
        p.c.listingAckLost = false;
        CHECK(p.step(Step::CORE).outcome == Outcome::DUPLICATE);
    }
    SUBCASE("the command died with the core's leader")
    {
        Pair p;
        p.c.listingLost = true;
        CHECK(p.step(Step::CORE).outcome == Outcome::NO_ANSWER);
        p.c.listingLost = false;
        CHECK(p.step(Step::CORE).outcome == Outcome::ACCEPTED);
    }
    SUBCASE("the command died with the ME's leader")
    {
        Pair p;
        REQUIRE(p.step(Step::CORE).outcome == Outcome::ACCEPTED);
        p.c.listingLost = true;
        CHECK(p.step(Step::MATCH).outcome == Outcome::NO_ANSWER);
        p.c.listingLost = false;
        CHECK(p.step(Step::MATCH).outcome == Outcome::ACCEPTED);
    }
    SUBCASE("the ME applied it and no member can be read")
    {
        Pair p;
        REQUIRE(p.step(Step::CORE).outcome == Outcome::ACCEPTED);
        p.edit = [&](std::vector<gn::MemberBuild> &all) {
            for (gn::MemberBuild &m : all)
            {
                m.problem = p.c.me.markets.size() > 2 ? "no /health reply" : "";
            }
        };
        CHECK(p.step(Step::MATCH).outcome == Outcome::NO_ANSWER);
        CHECK(p.c.me.markets.size() == 3);
        p.edit = {};
        CHECK(p.step(Step::MATCH).outcome == Outcome::DUPLICATE);
    }
    SUBCASE("never offered: nothing was sent")
    {
        Pair p;
        p.c.sendBudget = 1; // the report, then nothing
        CHECK(p.step(Step::CORE).outcome == Outcome::FAILED);
        CHECK(p.sent() == 0);
    }
}

TEST_CASE("one ME member that counts a refusal is not the ME's answer")
{
    Pair p;
    REQUIRE(p.step(Step::CORE).outcome == Outcome::ACCEPTED);
    p.c.listingLost = true;
    int reads = 0;
    p.edit = [&](std::vector<gn::MemberBuild> &all) {
        if (++reads > 2) // a member that replays its log after the command
        {
            auto &m = all[1].metrics;
            const std::string from = "match_add_market_stale_total 0";
            m.replace(m.find(from), from.size(), "match_add_market_stale_total 1");
        }
    };
    CHECK(p.step(Step::MATCH).outcome == Outcome::NO_ANSWER);
    CHECK(reads > 3);
}

TEST_CASE("a row the match engine would refuse never reaches the core")
{
    Pair p;
    const std::int64_t tick = p.listing.market.tickSize;
    p.listing.market.tickSize = 1; // 10^12 - 10^6 + 1 price levels: more than the ME's book can have
    const auto r = p.step(Step::CORE);
    if (p.sent() != 0)
    {
        FAIL("the core was sent a row the ME refuses");
    }
    CHECK(r.outcome == Outcome::REFUSED);
    CHECK(contains(r.detail, "price levels does not fit an int"));
    p.listing.market.tickSize = tick;
    CHECK(p.step(Step::CORE).outcome == Outcome::ACCEPTED);
}

TEST_CASE("add-market sends nothing unless the market fits the heap of every ME member")
{
    const auto gauge = [](gn::MemberBuild &m, const std::string &name, const std::string &value) {
        const auto at = m.metrics.find(name + " ");
        REQUIRE(std::string::npos != at);
        const auto end = m.metrics.find('\n', at) + 1;
        m.metrics.replace(at, end - at, value.empty() ? "" : name + " " + value + "\n");
    };
    const std::string room = "match_listing_room_bytes";
    const std::string cost = "match_listing_cost_bytes";
    for (const Step s : { Step::PREPARE, Step::MATCH })
    {
        CAPTURE(static_cast<int>(s));
        Pair p;
        if (Step::MATCH == s)
        {
            REQUIRE(p.step(Step::CORE).outcome == Outcome::ACCEPTED);
            p.c.prepared = {}; // every member restarted
        }
        const auto refused = [&](const char *why) {
            const std::size_t before = p.sent() + p.c.prepareFrames.size();
            const auto r = p.step(s);
            if (p.sent() + p.c.prepareFrames.size() != before)
            {
                FAIL("add-market sent a market that does not fit an ME member");
            }
            CHECK(r.outcome == Outcome::REFUSED);
            CHECK(contains(r.detail, why));
        };
        p.edit = [&](std::vector<gn::MemberBuild> &all) { gauge(all[2], room, "999"); };
        refused("ME member 2 has room for 999 bytes and market 3 needs 1000");
        for (const std::string &name : { room, cost })
        {
            p.edit = [&](std::vector<gn::MemberBuild> &all) { gauge(all[1], name, ""); };
            refused(("ME member 1: /metrics has no " + name).c_str());
            p.edit = [&](std::vector<gn::MemberBuild> &all) { gauge(all[1], name, "-1"); };
            refused("ME member 1 does not know whether market 3 fits its heap");
        }
        p.edit = [&](std::vector<gn::MemberBuild> &all) { all[0].problem = "no /health reply: refused"; };
        refused("ME member 0: no /health reply");
        // the read right before the command decides, not the first one
        int reads = 0;
        p.edit = [&](std::vector<gn::MemberBuild> &all) { if (++reads > 1) gauge(all[0], room, "0"); };
        refused("ME member 0 has room for 0 bytes");
        CHECK(2 == reads);
        p.edit = {};
        p.room = p.cost;
        CHECK(p.step(s).outcome == Outcome::ACCEPTED);
        if (Step::PREPARE == s)
        {
            p.room = 0; // every member has the row prepared: the room is not asked any more
            CHECK(p.step(s).outcome == Outcome::DUPLICATE);
            CHECK(p.step(Step::CORE).outcome == Outcome::ACCEPTED);
            CHECK(p.step(Step::MATCH).outcome == Outcome::ACCEPTED);
        }
    }
}

TEST_CASE("only a member that has not prepared the row needs room for it")
{
    for (const Step s : { Step::PREPARE, Step::MATCH })
    {
        CAPTURE(static_cast<int>(s));
        Pair p;
        if (Step::MATCH == s)
        {
            REQUIRE(p.step(Step::CORE).outcome == Outcome::ACCEPTED);
        }
        else
        {
            p.prepareAll();
        }
        p.c.prepared[2] = {}; // it restarted
        const auto roomOf = [&](std::size_t member) {
            p.edit = [member](std::vector<gn::MemberBuild> &all) {
                const std::string name = "match_listing_room_bytes ";
                auto &t = all[member].metrics;
                const auto at = t.find(name) + name.size();
                t.replace(at, t.find('\n', at) - at, "10");
            };
        };
        roomOf(2);
        const std::size_t before = p.sent() + p.c.prepareFrames.size();
        auto r = p.step(s);
        if (p.sent() + p.c.prepareFrames.size() != before)
        {
            FAIL("add-market sent to a member without the row and without room");
        }
        CHECK(r.outcome == Outcome::REFUSED);
        CHECK(contains(r.detail, "ME member 2 has room for 10 bytes and market 3 needs 1000"));
        // a member that holds the parts can show little room until its next collection
        roomOf(0);
        r = p.step(s);
        INFO(r.detail);
        CHECK(r.outcome == Outcome::ACCEPTED);
        CHECK(p.c.prepared[0].attempts == 1);
    }
}

TEST_CASE("a repeat for a row the core has adds nothing and needs no room; status shows both gauges")
{
    Pair p;
    REQUIRE(p.step(Step::CORE).outcome == Outcome::ACCEPTED);
    REQUIRE(p.step(Step::MATCH).outcome == Outcome::ACCEPTED);
    p.room = 5;
    p.cost = 7;
    CHECK(p.step(Step::CORE).outcome == Outcome::DUPLICATE);
    CHECK(p.step(Step::MATCH).outcome == Outcome::DUPLICATE);
    p.edit = [](std::vector<gn::MemberBuild> &all) {
        const std::string line = "match_listing_cost_bytes 7\n";
        all[2].metrics.erase(all[2].metrics.find(line), line.size());
    };
    const auto r = p.step(Step::STATUS);
    CHECK(contains(r.status, "{\"memberId\":0,\"listingRoomBytes\":5,\"listingCostBytes\":7,\"preparedMarket\":0,\"preparedHash\":\"0\",\"market\":\"HELD\"}"));
    CHECK(contains(r.status, "{\"memberId\":2,\"listingRoomBytes\":5,\"listingCostBytes\":null,"));
}

TEST_CASE("add-market sends nothing to members of another build")
{
    const auto check = [](Pair &p, const char *why) {
        const auto r = p.step(Step::CORE);
        if (p.sent() != 0)
        {
            FAIL("add-market sent to another build");
        }
        CHECK(r.outcome == Outcome::REFUSED);
        CHECK(contains(r.detail, why));
        CHECK(p.step(Step::MATCH).outcome == Outcome::REFUSED);
    };
    Pair core;
    core.coreBuild = "c9";
    check(core, "core member 2: runs build c9, not c0");
    Pair me;
    me.command.matchBuild = "m9";
    check(me, "ME member 0: runs build m0, not m9");
    Pair old; // the expected build, without the command
    old.edit = [](std::vector<gn::MemberBuild> &all) {
        auto &m = all[1].metrics;
        m.erase(m.find("match_add_market_accepted_total"), std::string("match_add_market_accepted_total 0\n").size());
    };
    check(old, "ME member 1: runs a build without the command");
    Pair down;
    down.edit = [](std::vector<gn::MemberBuild> &all) { all[2].problem = "no /health reply: connect: timed out"; };
    check(down, "ME member 2: no /health reply");
}

TEST_CASE("add-market sends nothing while the ME members report different configs")
{
    const std::string version = "match_engine_effective_config_version ";
    const auto report = [&](gn::MemberBuild &m, const std::string &value) {
        const std::string from = version + "7\n";
        m.metrics.replace(m.metrics.find(from), from.size(), value.empty() ? "" : version + value + "\n");
    };
    const auto check = [](Pair &p, Step s, const char *why) {
        const std::size_t before = p.sent() + p.c.prepareFrames.size();
        const auto r = p.step(s);
        if (p.sent() + p.c.prepareFrames.size() != before)
        {
            FAIL("add-market sent over different ME configs");
        }
        CHECK(r.outcome == Outcome::REFUSED);
        CHECK(contains(r.detail, why));
    };
    for (const Step s : { Step::PREPARE, Step::CORE, Step::MATCH })
    {
        CAPTURE(static_cast<int>(s));
        Pair p;
        if (Step::MATCH == s)
        {
            REQUIRE(p.step(Step::CORE).outcome == Outcome::ACCEPTED);
        }
        p.edit = [&](std::vector<gn::MemberBuild> &all) { report(all[2], "8"); };
        check(p, s, "ME member 0 reports configVersion 7");
        p.edit = [&](std::vector<gn::MemberBuild> &all) { all[1].meConfigHash = "5"; };
        check(p, s, "ME member 1 reports configVersion 7 (config hash 5)");
        p.edit = [&](std::vector<gn::MemberBuild> &all) { report(all[1], ""); };
        check(p, s, "ME member 1: /metrics has no match_engine_effective_config_version");
        p.edit = [&](std::vector<gn::MemberBuild> &all) { report(all[1], "0"); };
        check(p, s, "ME member 1: no genesis recorded");
        // the first read is good, the one right before the command is not
        int reads = 0;
        p.edit = [&](std::vector<gn::MemberBuild> &all) {
            if (++reads > 1)
            {
                for (gn::MemberBuild &m : all)
                {
                    report(m, "8");
                }
            }
        };
        check(p, s, "changed while this step ran (configVersion 7, now 8)");
        reads = 0;
        p.edit = [&](std::vector<gn::MemberBuild> &all) { all[0].build = ++reads > 1 ? "m1" : "m0"; };
        check(p, s, "ME member 0: runs build m1, not m0");
        p.edit = {};
        CHECK(p.step(s).outcome == Outcome::ACCEPTED);
    }
}

TEST_CASE("the tool refuses what it can see is wrong before it sends")
{
    const auto refused = [](Pair &p, Step s, const char *why) {
        const std::size_t before = p.sent();
        const auto r = p.step(s);
        CHECK(r.outcome == Outcome::REFUSED);
        CHECK(contains(r.detail, why));
        CHECK(p.sent() == before);
    };
    Pair genesis;
    genesis.listing.genesisId++;
    refused(genesis, Step::CORE, "the core's genesis is");
    Pair empty;
    empty.c.configVersion = 0;
    refused(empty, Step::CORE, "no CoreConfig");
    Pair order;
    refused(order, Step::MATCH, "the core comes first");
    Pair other;
    REQUIRE(other.step(Step::CORE).outcome == Outcome::ACCEPTED);
    other.listing.market.lotSize++;
    refused(other, Step::CORE, "with other values");
    other.listing.market.lotSize--;
    other.listing.newAssets[1].code = "USX";
    refused(other, Step::CORE, "with other values");

    // the ME has not got market 3 yet: market 4 waits, at both engines
    Pair next;
    REQUIRE(next.step(Step::CORE).outcome == Outcome::ACCEPTED);
    next.listing.market = { 4, "X2-EUR", 3, 0, 1, 1, 1'000, 1 };
    next.listing.newAssets.clear();
    next.listing.expectedConfigVersion = 2;
    refused(next, Step::CORE, "holds 2 of 3 markets: market 3 comes first");
    next.c.markets.push_back(next.listing.market);
    next.command.marketId = 4;
    refused(next, Step::MATCH, "holds 2 of 3 markets: market 3 comes first");

    // an ME with other rows, and one of another genesis
    Pair foreign;
    REQUIRE(foreign.step(Step::CORE).outcome == Outcome::ACCEPTED);
    foreign.c.me.markets[0].tickSize *= 10;
    refused(foreign, Step::MATCH, "has recorded other markets");
    Pair epoch;
    REQUIRE(epoch.step(Step::CORE).outcome == Outcome::ACCEPTED);
    epoch.c.meEpoch++;
    refused(epoch, Step::MATCH, "the ME's genesis is");
    // the core has the ME's record of the market, and no member of the ME shows it
    Pair lost;
    REQUIRE(lost.step(Step::CORE).outcome == Outcome::ACCEPTED);
    lost.c.marketReasons[3] = 1u;
    refused(lost, Step::MATCH, "does not wait for the book");
}

TEST_CASE("add-market open names the one market and never the whole exchange")
{
    Pair p;
    p.readyToOpen();
    p.c.gateReasons = 1u; // the operator holds the whole exchange: that stays
    p.c.gate = 1;
    p.c.marketReasons[1] = 1u; // and another market
    p.c.replyDelayMax = 5;
    const auto r = p.step(Step::OPEN);
    for (const std::int32_t id : p.c.openedMarkets)
    {
        if (0 == id)
        {
            FAIL("add-market open named market 0");
        }
    }
    CHECK(r.outcome == Outcome::ACCEPTED);
    CHECK_FALSE(r.configVersion.has_value());
    CHECK(contains(r.detail, "another gate reason: ADMIN"));
    CHECK(p.c.openedMarkets == std::vector<std::int32_t>{ 3 });
    CHECK(p.c.marketReasons.at(3) == 0u);
    CHECK(p.c.marketReasons.at(1) == 1u);
    CHECK(p.c.gateReasons == 1u);
    // again: nothing is sent, and what still holds the orders is named
    const auto again = p.step(Step::OPEN);
    CHECK(again.outcome == Outcome::DUPLICATE);
    CHECK(contains(again.detail, "nothing was sent"));
    CHECK(contains(again.detail, "another gate reason: ADMIN"));
    CHECK(p.c.openedMarkets.size() == 1);
    p.command.marketId = 0; // the command line refuses it already
    CHECK(p.step(Step::OPEN).outcome == Outcome::REFUSED);
    CHECK(p.c.openedMarkets.size() == 1);
}

TEST_CASE("add-market open leaves a halted market halted")
{
    Pair p;
    p.readyToOpen();
    p.c.haltedBy[3] = 1;
    p.c.coreCommands.clear();
    const auto r = p.step(Step::OPEN);
    CHECK(r.outcome == Outcome::ACCEPTED);
    CHECK(contains(r.detail, "market 3 is still halted (OPERATOR)"));
    CHECK(p.c.haltedBy.at(3) == 1);
    // the config, the OPEN, the config: no other command
    CHECK(p.c.coreCommands == std::vector<std::uint16_t>{ fk::money::RequestCoreConfig::sbeTemplateId(),
                                  gn::wire::T_ORDER_ENTRY_GATE, fk::money::RequestCoreConfig::sbeTemplateId() });
    auto again = p.step(Step::OPEN);
    CHECK(again.outcome == Outcome::DUPLICATE);
    CHECK(contains(again.detail, "market 3 is still halted (OPERATOR)"));
    CHECK(again.detail.find("is open") == std::string::npos);
    p.c.gateReasons = 1u; // both are named
    again = p.step(Step::OPEN);
    CHECK(contains(again.detail, "market 3 is still halted (OPERATOR)"));
    CHECK(contains(again.detail, "another gate reason: ADMIN"));
    p.c.gateReasons = 0;
    p.c.haltedBy.clear();
    CHECK(p.step(Step::OPEN).detail == "market 3 is open: nothing was sent");
}

TEST_CASE("add-market open sends nothing unless ADMIN is the only reason and every ME member holds the market")
{
    const auto refused = [](Pair &p, const std::string &why) {
        const auto r = p.step(Step::OPEN);
        CHECK(r.outcome == Outcome::REFUSED);
        CHECK(contains(r.detail, why));
        CHECK(p.c.openedMarkets.empty());
    };
    Pair none;
    refused(none, "the core has not recorded market 3");
    Pair pending;
    pending.c.gate = 0;
    pending.c.gateReasons = 0;
    REQUIRE(pending.step(Step::CORE).outcome == Outcome::ACCEPTED);
    refused(pending, "market 3 is closed for BOOK_PENDING");
    for (std::uint32_t bit = 1; bit < 32; ++bit)
    {
        CAPTURE(bit);
        const std::string name = dm::core_names::gateReason(bit);
        Pair p;
        p.readyToOpen();
        p.c.reasonsStay = true;
        p.c.marketReasons[3] = 1u | 1u << bit;
        refused(p, "the gate of market 3 is closed for " + name);
        p.c.marketReasons[3] = 1u << bit; // without ADMIN it is not open either
        refused(p, "the gate of market 3 is closed for " + name);
        p.c.marketReasons[3] = 1u;
        p.c.gateReasons = 1u << bit; // START_CHECK, CORE_BEHIND and MATCH_BEHIND exist only here
        refused(p, "the gate of the whole exchange is closed for " + name);
    }
    Pair behind;
    behind.readyToOpen();
    behind.edit = [&](std::vector<gn::MemberBuild> &all) {
        dm::EngineConfig old = behind.c.me;
        old.markets.pop_back();
        all[2].meConfigHash = gn::engineConfigHash(old);
    };
    refused(behind, "ME member 2 does not hold market 3");
    behind.edit = [](std::vector<gn::MemberBuild> &all) { all[1].problem = "no /health reply"; };
    refused(behind, "ME member 1: no /health reply");
    behind.edit = {};
    behind.coreBuild = "c9";
    refused(behind, "core member 2: runs build c9, not c0");
}

TEST_CASE("add-market open is ACCEPTED only by what the core reports afterwards")
{
    SUBCASE("the answer was lost")
    {
        Pair p;
        p.readyToOpen();
        p.c.gateAckLost = true;
        CHECK(p.step(Step::OPEN).outcome == Outcome::NO_ANSWER);
        CHECK(p.c.marketReasons.at(3) == 0u);
        CHECK(p.step(Step::OPEN).outcome == Outcome::DUPLICATE);
        CHECK(p.c.openedMarkets.size() == 1);
    }
    SUBCASE("an answer without the effect")
    {
        Pair p;
        p.readyToOpen();
        p.c.gateAckWithoutEffect = true;
        const auto r = p.step(Step::OPEN);
        CHECK(r.outcome == Outcome::NO_ANSWER);
        CHECK(contains(r.detail, "reports market 3 closed for ADMIN"));
    }
    SUBCASE("the state cannot be read back")
    {
        Pair p;
        p.readyToOpen();
        p.c.sendBudget = 2; // the report and the OPEN
        CHECK(p.step(Step::OPEN).outcome == Outcome::NO_ANSWER);
        CHECK(p.c.marketReasons.at(3) == 0u);
    }
    SUBCASE("never offered: nothing was sent")
    {
        Pair p;
        p.readyToOpen();
        p.c.sendBudget = 1;
        CHECK(p.step(Step::OPEN).outcome == Outcome::FAILED);
        CHECK(p.c.openedMarkets.empty());
    }
    SUBCASE("another OPEN came first")
    {
        Pair p;
        p.readyToOpen();
        p.c.beforeGate = [](fk::Clusters &c) { c.marketReasons[3] = 0; };
        CHECK(p.step(Step::OPEN).outcome == Outcome::DUPLICATE);
        CHECK(p.c.openedMarkets.size() == 1);
    }
    SUBCASE("the core refuses")
    {
        Pair p;
        p.readyToOpen();
        p.c.beforeGate = [](fk::Clusters &c) { c.gateReasons = 1u << 10; };
        auto r = p.step(Step::OPEN);
        CHECK(r.outcome == Outcome::REJECTED);
        CHECK(r.reason == "CORE_BEHIND");
        p.c.gateReasons = 0;
        p.c.beforeGate = [](fk::Clusters &c) { c.marketReasons[3] |= gn::GATE_REASON_BOOK_PENDING_BIT; };
        r = p.step(Step::OPEN);
        CHECK(r.outcome == Outcome::REJECTED);
        CHECK(r.reason == "BOOK_NOT_READY");
        p.c.beforeGate = {};
        p.c.marketReasons[3] = 1u;
        p.c.gateOrderReject = true;
        r = p.step(Step::OPEN);
        CHECK(r.outcome == Outcome::REJECTED);
        CHECK(r.reason == "UNAUTHORIZED_CLASS");
        CHECK(p.c.marketReasons.at(3) == 1u);
    }
}

TEST_CASE("the last line of a step is its result and its exit code agrees")
{
    Pair p;
    gn::AddMarketOptions o;
    o.coreMembers = [] { return std::vector<gn::MemberBuild>{ { "core", 0, "h:1", "c0", "" } }; };
    o.meMembers = [&p] { return p.meMembers(); };
    p.command.step = Step::PREPARE;
    CHECK(gn::AddMarketRunner(p.links, o, p.out).run(p.command, p.listing) == 0);
    CHECK(p.out.str() == "add-market: sending PrepareMarket to the ME\n"
                         "{\"schema\":\"ct-genesis-add-market/1\",\"step\":\"prepare\",\"marketId\":3,\"outcome\":\"ACCEPTED\","
                         "\"detail\":\"every ME member has prepared market 3\"}\n");
    p.out.str("");
    p.command.step = Step::CORE;
    CHECK(gn::AddMarketRunner(p.links, o, p.out).run(p.command, p.listing) == 0);
    CHECK(p.out.str() == "add-market: sending AddMarket to the core\n"
                         "{\"schema\":\"ct-genesis-add-market/1\",\"step\":\"core\",\"marketId\":3,\"outcome\":\"ACCEPTED\",\"configVersion\":2}\n");
    p.out.str("");
    CHECK(gn::AddMarketRunner(p.links, o, p.out).run(p.command, p.listing) == 10);
    p.command.step = Step::MATCH;
    CHECK(gn::AddMarketRunner(p.links, o, p.out).run(p.command, {}) == 0);
    p.c.gateReasons = 0;
    p.command.step = Step::OPEN;
    p.out.str("");
    CHECK(gn::AddMarketRunner(p.links, o, p.out).run(p.command, {}) == 0);
    CHECK(p.out.str() == "add-market: sending OrderEntryGate OPEN to the core\n"
                         "{\"schema\":\"ct-genesis-add-market/1\",\"step\":\"open\",\"marketId\":3,\"outcome\":\"ACCEPTED\"}\n");
    p.command.step = Step::STATUS;
    p.edit = [](std::vector<gn::MemberBuild> &all) { all[1].problem = "down"; };
    p.out.str("");
    CHECK(gn::AddMarketRunner(p.links, o, p.out).run(p.command, {}) == 1);
    CHECK(contains(p.out.str(), "{\"memberId\":1,\"listingRoomBytes\":null,\"listingCostBytes\":null,\"preparedMarket\":null,\"preparedHash\":null,\"market\":\"UNKNOWN\",\"problem\":\"down\"}"));
}

TEST_CASE("add-market prepare: every ME member builds the row ahead and nothing is recorded")
{
    Pair p;
    p.ready = false;
    p.listing.expectedConfigVersion = 99; // the core's, which this step does not use: the frame names the ME's 7
    REQUIRE(p.step(Step::PREPARE).outcome == Outcome::ACCEPTED);
    REQUIRE(p.c.prepareFrames.size() == 1);
    const dm::MarketDef row = gn::matchRows({ p.listing.market }).front();
    CHECK(p.c.prepareFrames[0] == gn::wire::mePrepareMarket(p.c.genesisId, 7, row, dm::OrderWire{ 15 }));
    CHECK(p.sent() == 0);
    CHECK(p.c.markets.size() == 2);
    CHECK(p.c.me.markets.size() == 2);
    p.listing.expectedConfigVersion = 1;

    CHECK(p.step(Step::PREPARE).outcome == Outcome::DUPLICATE);
    CHECK(p.c.prepareFrames.size() == 1);
    REQUIRE(p.step(Step::CORE).outcome == Outcome::ACCEPTED);
    CHECK(p.step(Step::PREPARE).outcome == Outcome::DUPLICATE); // the core has it, the ME not yet
    p.c.prepared = {};
    CHECK(p.step(Step::PREPARE).outcome == Outcome::ACCEPTED); // a listing that is continued
    CHECK(p.c.prepareFrames.size() == 2);
    REQUIRE(p.step(Step::MATCH).outcome == Outcome::ACCEPTED);
    const auto done = p.step(Step::PREPARE);
    CHECK(done.outcome == Outcome::DUPLICATE);
    CHECK(contains(done.detail, "the ME has recorded this market"));
    CHECK(p.c.prepareFrames.size() == 2); // the match step found every member ready
}

TEST_CASE("add-market prepare refuses what the core and the ME do not agree on")
{
    const auto check = [](Pair &p, const char *why) {
        const auto r = p.step(Step::PREPARE);
        CHECK(r.outcome == Outcome::REFUSED);
        CHECK(contains(r.detail, why));
        CHECK(p.c.prepareFrames.empty());
    };
    Pair gap;
    gap.listing.market.marketId = gap.listing.risk.marketId = 4;
    check(gap, "marketId=4 is not the next one");
    Pair ahead; // the ME holds market 3 and the core does not
    ahead.c.me.markets.push_back(gn::matchRows({ ahead.listing.market }).front());
    ahead.c.me.configVersion++;
    check(ahead, "ME member 0 has recorded other markets than the core's first 2");
    Pair other; // the core has market 3 with another tick
    auto row = other.listing.market;
    row.tickSize *= 2;
    other.c.markets.push_back(row);
    check(other, "the core has recorded market 3 (X2-USD) with other values");
    Pair foreign;
    foreign.c.meEpoch = 5;
    check(foreign, "the ME's genesis is 5");
}

TEST_CASE("add-market core sends nothing unless every ME member has prepared exactly this row")
{
    const auto check = [](Pair &p, const char *why) {
        const auto r = p.step(Step::CORE);
        if (p.sent() != 0)
        {
            FAIL("the core was sent a market that is not prepared");
        }
        CHECK(r.outcome == Outcome::REFUSED);
        CHECK(contains(r.detail, why));
        CHECK(p.c.markets.size() == 2);
    };
    Pair p;
    p.ready = false;
    check(p, "ME member 0 has not prepared market 3 with these values (match_listing_prepared_market 0)");
    p.prepareAll();
    p.c.prepared[2] = { -1, "0", 1 };
    check(p, "ME member 2 has not prepared market 3 with these values (match_listing_prepared_market -1)");
    p.prepareAll();
    const auto tick = p.listing.market.tickSize;
    p.listing.market.tickSize = tick * 2; // the same market id, another row
    check(p, "ME member 0 has not prepared market 3");
    p.listing.market.tickSize = tick;
    p.edit = [](std::vector<gn::MemberBuild> &all) {
        auto &m = all[1].metrics;
        const std::string name = "match_listing_prepared_market";
        m.replace(m.find(name), name.size(), "match_listing_other");
    };
    check(p, "ME member 1 has not prepared market 3 with these values (match_listing_prepared_market missing)");
    // the read right before the command decides, not the first one
    int reads = 0;
    p.edit = [&](std::vector<gn::MemberBuild> &all) {
        if (++reads > 1)
        {
            auto &m = all[1].metrics;
            const auto at = m.find("match_listing_prepared_hash ");
            m.replace(at, m.find('\n', at) - at, "match_listing_prepared_hash 5");
        }
    };
    check(p, "ME member 1 has not prepared market 3");
    CHECK(2 == reads);
    p.edit = {};
    CHECK(p.step(Step::CORE).outcome == Outcome::ACCEPTED);
}

TEST_CASE("a member that cannot prepare is named, and an older failure is not taken for a new one")
{
    Pair p;
    p.ready = false;
    p.c.cannotPrepare = 1;
    auto r = p.step(Step::PREPARE);
    CHECK(r.outcome == Outcome::REJECTED);
    CHECK(contains(r.detail, "ME member 1 could not prepare market 3"));
    CHECK(p.c.markets.size() == 2);

    // the old failure is still shown and the command is lost: no answer
    p.c.prepareLost = true;
    r = p.step(Step::PREPARE);
    CHECK(r.outcome == Outcome::NO_ANSWER);
    CHECK(contains(r.detail, "ME member 1: match_listing_prepared_market -1"));
    p.c.prepareLost = false;

    // a member that restarted counts from 0 again: fewer attempts than before are a new failure too
    p.c.prepared[1] = { -1, "0", 4 };
    int reads = 0;
    p.edit = [&](std::vector<gn::MemberBuild> &all) {
        if (++reads > 2)
        {
            auto &m = all[1].metrics;
            const auto at = m.find("match_listing_prepare_attempts_total ");
            m.replace(at, m.find('\n', at) - at, "match_listing_prepare_attempts_total 1");
        }
    };
    CHECK(p.step(Step::PREPARE).outcome == Outcome::REJECTED);
    CHECK(3 == reads);
    p.edit = {};

    p.c.cannotPrepare = -1; // the same row is tried again
    CHECK(p.step(Step::PREPARE).outcome == Outcome::ACCEPTED);
}

TEST_CASE("add-market prepare waits for the slowest member")
{
    Pair p;
    p.ready = false;
    int reads = 0;
    int until = 6;
    p.edit = [&](std::vector<gn::MemberBuild> &all) {
        if (++reads > 2 && reads < until)
        {
            auto &m = all[2].metrics;
            const auto at = m.find("match_listing_prepared_market ");
            m.replace(at, m.find('\n', at) - at, "match_listing_prepared_market 0");
        }
    };
    CHECK(p.step(Step::PREPARE).outcome == Outcome::ACCEPTED);
    CHECK(6 == reads);
    p.c.prepared = {};
    reads = 0;
    until = 1'000'000;
    const auto r = p.step(Step::PREPARE);
    CHECK(r.outcome == Outcome::NO_ANSWER);
    CHECK(contains(r.detail, "ME member 2: match_listing_prepared_market 0"));
}

TEST_CASE("add-market match prepares again for a member that restarted, and sends only when all are ready")
{
    Pair p;
    REQUIRE(p.step(Step::CORE).outcome == Outcome::ACCEPTED);
    const std::size_t before = p.sent();
    p.c.prepared[2] = {};
    p.c.cannotPrepare = 2;
    auto r = p.step(Step::MATCH);
    CHECK(r.outcome == Outcome::REFUSED);
    CHECK(contains(r.detail, "AddMarket was not sent, the market is not prepared: ME member 2 could not prepare market 3"));
    CHECK(p.sent() == before);
    CHECK(p.c.me.markets.size() == 2);

    p.c.prepareLost = true;
    CHECK(p.step(Step::MATCH).outcome == Outcome::REFUSED);
    CHECK(p.sent() == before);
    p.c.prepareLost = false;

    p.c.cannotPrepare = -1; // later, with the heap it needs
    CHECK(p.step(Step::MATCH).outcome == Outcome::ACCEPTED);
    CHECK(p.sent() == before + 1);
    CHECK(p.c.prepared[0].attempts == 1); // a member that had it builds nothing again
}

TEST_CASE("add-market writes nothing to an ME that is older than the core")
{
    Pair p;
    REQUIRE(p.step(Step::CORE).outcome == Outcome::ACCEPTED);
    p.c.journalHead = 40; // one record lost: the one of AddMarket would lift the head to the cursor
    auto r = p.step(Step::MATCH);
    CHECK_MESSAGE(p.c.listingFrames.size() == 1, "add-market wrote to an ME that is older than the core");
    CHECK(r.outcome == Outcome::REFUSED);
    CHECK(contains(r.detail, "AddMarket was not sent: the ME is older than the core: its journal ends at record 40, "
        "the core has read up to record 41"));
    CHECK(p.c.me.markets.size() == 2);

    p.c.prepared = {};
    r = p.step(Step::PREPARE);
    CHECK(r.outcome == Outcome::REFUSED);
    CHECK(contains(r.detail, "PrepareMarket was not sent: the ME is older than the core"));
    CHECK(p.c.prepareFrames.empty());

    p.c.journalHead = 41; // equal: the ME has all of it
    CHECK(p.step(Step::MATCH).outcome == Outcome::ACCEPTED);
}

TEST_CASE("add-market asks the ME again after a leader change and writes only to the leader that answered")
{
    Pair p;
    REQUIRE(p.step(Step::CORE).outcome == Outcome::ACCEPTED);
    p.c.journalHead = 41;
    SUBCASE("the next leader is as complete: asked again, then sent once")
    {
        p.beforeMatchSend = [&p] {
            if (0 == p.c.meLeader.changes)
            {
                p.c.meLeader = { true, 1, 2, 1 };
            }
        };
        CHECK(p.step(Step::MATCH).outcome == Outcome::ACCEPTED);
        CHECK(p.c.headQuestions == 2);
        CHECK(p.c.me.markets.size() == 3);
    }
    SUBCASE("the next leader has lost a record: not sent")
    {
        p.beforeMatchSend = [&p] {
            p.c.meLeader = { true, 1, 2, 1 };
            p.c.journalHead = 40;
        };
        const auto r = p.step(Step::MATCH);
        CHECK_MESSAGE(p.c.me.markets.size() == 2, "add-market wrote to a leader that did not prove itself");
        CHECK(r.outcome == Outcome::REFUSED);
        CHECK(contains(r.detail, "older than the core"));
    }
    SUBCASE("the leader changes before its answer is read: the answer counts for nobody")
    {
        p.c.beforeHead = [](gn::fake::Clusters &c) {
            if (1 == c.headQuestions)
            {
                c.meLeader = { true, 1, 2, 1 };
            }
            else
            {
                c.journalHead = 40;
            }
        };
        CHECK(p.step(Step::MATCH).outcome == Outcome::REFUSED);
        CHECK(p.c.headQuestions == 2);
        CHECK(p.c.me.markets.size() == 2);
    }
}

TEST_CASE("without an answer to both questions add-market writes nothing to the ME")
{
    Pair p;
    REQUIRE(p.step(Step::CORE).outcome == Outcome::ACCEPTED);
    SUBCASE("the ME does not answer")
    {
        p.c.headAnswered = false;
        const auto r = p.step(Step::MATCH);
        CHECK(r.outcome == Outcome::REFUSED);
        CHECK(contains(r.detail, "the ME did not answer RequestJournalHead"));
    }
    SUBCASE("the core's cursor counts in another ME epoch")
    {
        p.c.feedMeEpoch = 999;
        const auto r = p.step(Step::MATCH);
        CHECK(r.outcome == Outcome::REFUSED);
        CHECK(contains(r.detail, "the core did not answer QueryFeedPosition, or for another ME"));
        CHECK(p.c.headQuestions == 0);
    }
    CHECK_MESSAGE(p.c.me.markets.size() == 2, "add-market wrote to the ME without a proof");
}

TEST_CASE("PrepareMarket is the ME's own frame")
{
    // match java-prepare-market.bin, sha256 94aaeb956d25509f67e9371473cd66fadda286bdde8061874eb956f946c7971c
    const std::vector<std::uint8_t> java = {
        0x38, 0x00, 0x0d, 0x00, 0x01, 0x00, 0x0f, 0x00, 0xf1, 0xde, 0xbc, 0x9a, 0x78, 0x56, 0x34, 0x12,
        0x01, 0x00, 0x00, 0x00, 0x02, 0x00, 0x00, 0x00, 0x45, 0x54, 0x48, 0x2d, 0x55, 0x53, 0x44, 0x00,
        0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0xe8, 0x76, 0x48, 0x17, 0x00, 0x00, 0x00,
        0x00, 0x10, 0xa5, 0xd4, 0xe8, 0x00, 0x00, 0x00, 0x80, 0x96, 0x98, 0x00, 0x00, 0x00, 0x00, 0x00,
    };
    CHECK(gn::wire::mePrepareMarket(1311768467463790321, 1,
        { 2, "ETH-USD", 100'000'000'000, 1'000'000'000'000, 10'000'000 }, dm::OrderWire{ 15 }) == java);
}
