// switch-behaviour over the in-process core and ME of FakeClusters.h: what is sent, when nothing is, and how it ends.
#include "doctest/doctest.h"

#include <fstream>
#include <functional>
#include <sstream>
#include <string>
#include <vector>

#include "FakeClusters.h"
#include "genesis/AddMarketRunner.h"
#include "genesis/MemberHealth.h"
#include "genesis/SwitchBehaviour.h"

namespace gn = cluster_tools::app::genesis;
namespace fk = cluster_tools::app::genesis::fake;
using gn::Outcome;

namespace {

struct Running
{
    fk::Clusters c;
    fk::FakeLinks links{ c };
    std::ostringstream out;
    std::int64_t now = 0;
    std::int64_t follows = 0b110; // the ME behaviours the core's build follows
    std::function<void(std::vector<gn::MemberBuild> &)> editCore, editMe;
    int oldMember = -1; // this member of the switched engine still runs the earlier build

    Running()
    {
        std::ifstream in(CT_GENESIS_CATALOG);
        std::stringstream text;
        text << in.rdbuf();
        const gn::PlanResult plan = gn::parsePlan(text.str());
        REQUIRE(plan.ok());
        c.genesisId = c.meEpoch = c.feedMeEpoch = plan.plan.genesisId;
        c.configVersion = 4;
        c.behaviorVersion = 5;
        c.maxWireVersion = 15;
        c.markets = plan.plan.markets;
        c.assets = plan.plan.assets;
        c.journalSeq = 41;
        c.me = plan.plan.me;
        c.me.configVersion = 7;
        c.coreKnows = 6;
        c.meKnows = 3;
    }

    static std::int64_t mask(std::int64_t from, std::int64_t to)
    {
        std::int64_t m = 0;
        for (; from <= to; ++from)
        {
            m |= 1LL << (from - 1);
        }
        return m;
    }

    std::vector<gn::MemberBuild> core()
    {
        std::vector<gn::MemberBuild> all;
        for (int id = 0; id < 3; ++id)
        {
            const bool old = id == oldMember;
            all.push_back({ "core", id, "h:1", old ? "c0" : "c1", "" });
            all.back().metrics = "core_behavior_version " + std::to_string(c.behaviorVersion) + "\ncore_max_wire_version " +
                std::to_string(c.maxWireVersion) + "\ncore_supported_behavior_versions " +
                std::to_string(mask(5, old ? 5 : c.coreKnows)) + "\ncore_supported_max_wire_version 16" +
                "\ncore_followed_match_behaviors " + std::to_string(follows) + "\n";
        }
        if (editCore) editCore(all);
        return all;
    }

    std::vector<gn::MemberBuild> me()
    {
        std::vector<gn::MemberBuild> all;
        for (int id = 0; id < 3; ++id)
        {
            const bool old = id == oldMember;
            all.push_back({ "ME", id, "h:1", old ? "m0" : "m1", "" });
            gn::MemberBuild &m = all.back();
            m.meConfigHash = gn::engineConfigHash(c.me);
            const auto line = [&](const char *name, std::int64_t v) { m.metrics += std::string(name) + " " + std::to_string(v) + "\n"; };
            line("match_engine_effective_impl", static_cast<int>(c.me.impl));
            line("match_engine_effective_book_capacity", c.me.bookCapacity);
            line("match_engine_effective_max_matches_per_order", c.me.maxMatchesPerOrder);
            line("match_engine_effective_max_orders_per_level", c.me.maxOrdersPerLevel);
            line("match_engine_effective_config_version", c.me.configVersion);
            line("match_add_market_accepted_total", 0);
            line("match_add_market_duplicates_total", 0);
            line("match_add_market_stale_total", 0);
            line("match_add_market_rejects_total", 0);
            line("match_engine_behavior_version", c.me.behaviorVersion);
            line("match_engine_max_wire_version", c.me.maxWireVersion);
            line("match_supported_behavior_versions", mask(2, old ? 2 : c.meKnows));
            line("match_supported_max_wire_version", 16);
            line("match_command_ledger_capacity", c.me.commandLedgerCapacity);
            line("match_engine_config_stale_total", c.meConfigStale);
            line("match_engine_config_rejects_total", c.meConfigRejected);
        }
        if (editMe) editMe(all);
        return all;
    }

    gn::AddMarketReport run(const std::vector<std::string> &args)
    {
        const gn::SwitchCommandResult parsed = gn::parseSwitch(args);
        REQUIRE(parsed.error.empty());
        gn::AddMarketOptions o;
        o.coreMembers = [this] { return core(); };
        o.meMembers = [this] { return me(); };
        o.nowMs = [this] { return now += 20; };
        gn::AddMarketRunner runner(links, o, out);
        return runner.switchBehaviour(parsed.command);
    }
    gn::AddMarketReport toCore() { return run({ "core", "--to", "6", "--build", "c1" }); }
    gn::AddMarketReport toMatch() { return run({ "match", "--to", "3", "--build", "m1" }); }
};

bool says(const gn::AddMarketReport &r, const std::string &part)
{
    INFO(r.detail);
    CHECK(r.detail.find(part) != std::string::npos);
    return r.detail.find(part) != std::string::npos;
}

}

TEST_CASE("switch-behaviour raises the core by one and keeps its tables; a repeat sends nothing")
{
    Running p;
    const auto markets = p.c.markets;
    const auto assets = p.c.assets;
    const auto r = p.toCore();
    INFO(r.detail);
    REQUIRE(r.outcome == Outcome::ACCEPTED);
    CHECK(r.configVersion == 5u);
    CHECK(p.c.behaviorVersion == 6);
    CHECK(p.c.maxWireVersion == 15);
    CHECK(p.c.markets == markets);
    CHECK(p.c.assets == assets);
    CHECK(p.c.me.behaviorVersion == 2);
    CHECK(p.toCore().outcome == Outcome::DUPLICATE);
    CHECK(p.c.switchFrames.size() == 1);
}

TEST_CASE("switch-behaviour raises the ME by one with exactly its recorded config")
{
    Running p;
    const std::string hash = gn::engineConfigHash(p.c.me);
    const auto r = p.toMatch();
    INFO(r.detail);
    REQUIRE(r.outcome == Outcome::ACCEPTED);
    CHECK(r.configVersion == 8u);
    CHECK(p.c.me.behaviorVersion == 3);
    CHECK(gn::engineConfigHash(p.c.me) == hash);
    CHECK(p.c.behaviorVersion == 5);
    CHECK(p.toMatch().outcome == Outcome::DUPLICATE);
    CHECK(p.c.switchFrames.size() == 1);
}

TEST_CASE("switch-behaviour takes the wire ceiling up only when it is told to, by one")
{
    Running p;
    CHECK(p.run({ "core", "--to", "6", "--build", "c1", "--max-wire", "17" }).outcome == Outcome::REFUSED);
    CHECK(p.run({ "core", "--to", "6", "--build", "c1", "--max-wire", "14" }).outcome == Outcome::REFUSED);
    CHECK(p.c.switchFrames.empty());
    CHECK(p.run({ "core", "--to", "6", "--build", "c1", "--max-wire", "16" }).outcome == Outcome::ACCEPTED);
    CHECK(p.c.maxWireVersion == 16);
    CHECK(p.run({ "match", "--to", "3", "--build", "m1", "--max-wire", "16" }).outcome == Outcome::ACCEPTED);
    CHECK(p.c.me.maxWireVersion == 16);
}

TEST_CASE("switch-behaviour sends nothing while one member runs the earlier build")
{
    for (const bool match : { false, true })
    {
        Running p;
        p.oldMember = 2;
        const auto r = match ? p.toMatch() : p.toCore();
        CHECK(r.outcome == Outcome::REFUSED);
        CHECK_MESSAGE(p.c.switchFrames.empty(), "switch-behaviour sent with a member of the earlier build");
        says(r, "member 2 runs build");
        // the same build name, and no such behaviour in it
        p.oldMember = -1;
        const auto bare = [](std::vector<gn::MemberBuild> &all) {
            std::string &m = all[1].metrics;
            const std::string name = "supported_behavior_versions ";
            const auto at = m.find(name) + name.size();
            m.replace(at, m.find('\n', at) - at, "16");
        };
        (match ? p.editMe : p.editCore) = bare;
        says(match ? p.toMatch() : p.toCore(), "member 1 runs a build without behaviour");
        CHECK(p.c.switchFrames.empty());
    }
}

TEST_CASE("switch-behaviour sends nothing when a member is not read, differs, or the step is not the next one")
{
    Running p;
    p.editCore = [](std::vector<gn::MemberBuild> &all) { all[0].problem = "no /health reply"; };
    says(p.toCore(), "core member 0: no /health reply");
    p.editCore = [](std::vector<gn::MemberBuild> &all) {
        all[1].metrics.replace(0, std::string("core_behavior_version 5").size(), "core_behavior_version 6");
    };
    says(p.toCore(), "have recorded different versions");
    p.editCore = nullptr;
    p.c.coreKnows = 8;
    says(p.run({ "core", "--to", "7", "--build", "c1" }), "a switch goes up by one, to 6");
    p.c.behaviorVersion = 0;
    says(p.toCore(), "no genesis is recorded");
    CHECK(p.c.switchFrames.empty());
}

TEST_CASE("switch-behaviour match waits for a core that follows the new behaviour")
{
    Running p;
    p.follows = 0b10;
    const auto r = p.toMatch();
    CHECK(r.outcome == Outcome::REFUSED);
    CHECK_MESSAGE(p.c.switchFrames.empty(), "the ME was switched under a core that does not follow");
    says(r, "update the core first");
    p.editCore = [](std::vector<gn::MemberBuild> &all) { all[2].metrics.clear(); };
    p.follows = 0b110;
    says(p.toMatch(), "core member 2 does not say which ME behaviours it follows");
    CHECK(p.c.switchFrames.empty());
}

TEST_CASE("switch-behaviour names a refusal of the engine, and a command that got lost can be repeated")
{
    Running p;
    p.editCore = [](std::vector<gn::MemberBuild> &all) {
        for (auto &m : all) m.metrics.replace(m.metrics.find("supported_behavior_versions ") + 28, 2, "63");
    };
    p.c.coreKnows = 5;
    CHECK(p.toCore().outcome == Outcome::REJECTED);
    p.editMe = [](std::vector<gn::MemberBuild> &all) {
        for (auto &m : all) m.metrics.replace(m.metrics.find("supported_behavior_versions ") + 28, 1, "6");
    };
    p.c.meKnows = 2;
    CHECK(p.toMatch().outcome == Outcome::REJECTED);
    CHECK(p.c.me.behaviorVersion == 2);

    for (const bool match : { false, true })
    {
        Running q;
        q.c.switchLost = true;
        CHECK((match ? q.toMatch() : q.toCore()).outcome == Outcome::NO_ANSWER);
        q.c.switchLost = false;
        CHECK((match ? q.toMatch() : q.toCore()).outcome == Outcome::ACCEPTED);
    }
}

TEST_CASE("switch-behaviour is not accepted before every member shows it")
{
    Running p;
    p.editCore = [&p](std::vector<gn::MemberBuild> &all) {
        if (6 == p.c.behaviorVersion)
        {
            all[2].metrics.replace(0, std::string("core_behavior_version 6").size(), "core_behavior_version 5");
        }
    };
    const auto r = p.toCore();
    CHECK(r.outcome == Outcome::NO_ANSWER);
    says(r, "member 2: behaviour 5");
}

TEST_CASE("switch-behaviour writes nothing to an ME that is older than the core")
{
    Running p;
    p.c.journalHead = 40;
    const auto r = p.toMatch();
    CHECK(r.outcome == Outcome::REFUSED);
    says(r, "the ME is older than the core");
    CHECK(p.c.switchFrames.empty());
}

TEST_CASE("switch-behaviour: the arguments and the result line")
{
    for (const std::vector<std::string> &bad : std::vector<std::vector<std::string>>{ {}, { "both" }, { "core" },
             { "core", "--to", "6" }, { "core", "--build", "b" }, { "core", "--to", "1", "--build", "b" },
             { "core", "--to", "6x", "--build", "b" }, { "core", "--to", "64", "--build", "b" },
             { "core", "--to", "6", "--to", "6", "--build", "b" }, { "core", "--to", "6", "--build", "unknown" },
             { "core", "--to", "6", "--build", "b", "--max-wire", "65535" }, { "core", "--to", "6", "--build", "b", "--force", "1" } })
    {
        CHECK_FALSE(gn::parseSwitch(bad).error.empty());
    }
    gn::AddMarketReport r;
    r.outcome = Outcome::ACCEPTED;
    r.configVersion = 5;
    CHECK(gn::switchLine(gn::parseSwitch({ "core", "--to", "6", "--build", "b" }).command, r) ==
        "{\"schema\":\"ct-genesis-switch-behaviour/1\",\"engine\":\"core\",\"behaviour\":6,\"outcome\":\"ACCEPTED\",\"configVersion\":5}");
}
