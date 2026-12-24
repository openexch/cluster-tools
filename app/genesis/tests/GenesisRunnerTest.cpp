// GenesisRunner over the in-process ME and core of FakeClusters.h: the phases in the cut's order, the request cap,
// the activation record, the refusals of a non-empty cluster and of a state that is not the exact prefix, a genesis
// killed after each phase and in the middle of the deposits, the gate OPEN retry bound. The rules a negative control
// switches off come from the seams (CT_TEST_DISABLE_<RULE>=1, negative-controls.txt), read the way ct-genesis reads
// them.
#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include "doctest/doctest.h"

#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <sstream>
#include <string>

#include "FakeClusters.h"
#include "genesis/GenesisPlan.h"
#include "genesis/MemberHealth.h"
#include "genesis/GenesisRunner.h"
#include "genesis/GenesisSeams.h"
#include "genesis/GenesisWire.h"

using cluster_tools::domain::MONEY_WIRE_LOWEST;

namespace gn = cluster_tools::app::genesis;
namespace fk = cluster_tools::app::genesis::fake;

namespace {

gn::GenesisPlan plan(const char *path = CT_GENESIS_EXAMPLE)
{
    std::ifstream in(path);
    std::stringstream s;
    s << in.rdbuf();
    gn::PlanResult r = gn::parsePlan(s.str());
    REQUIRE(r.ok());
    return r.plan;
}

// a member's capabilities as its /health body prints them
constexpr const char *CORE_HEALTH = "wire=14-14 behaviors=5 layouts=12";
constexpr const char *ME_HEALTH = "wire=14-14 behaviors=2 layouts=5";

struct Harness
{
    fk::Clusters clusters;
    fk::FakeLinks links{ clusters };
    fk::MemoryStore store;
    gn::GenesisPlan p = plan();
    std::ostringstream out;
    // what every member's node endpoint reports (three core and three ME members); a test rewrites it
    std::vector<gn::MemberBuild> builds = oneBuild("4f2c9a1");
    int buildReads = 0;
    int followerLagReads = 0;
    bool missingRiskToken = false;
    // the ME members report the hash of the EngineConfig their cluster recorded; false = the builds' own meConfigHash
    bool recordedMeHash = true;
    std::string meHash;

    static std::vector<gn::MemberBuild> oneBuild(const std::string &build)
    {
        std::vector<gn::MemberBuild> b;
        for (const char *cluster : { "core", "ME" })
        {
            for (std::int32_t id = 0; id < 3; ++id)
            {
                b.push_back({ cluster, id, "10.0.0." + std::to_string(id + 1) + ":9006", build, "",
                    std::string("core") == cluster ? CORE_HEALTH : ME_HEALTH });
            }
        }
        return b;
    }

    gn::RunnerOptions options(std::int64_t retries = 600)
    {
        gn::RunnerOptions o;
        o.timeouts.gateOpenRetries = retries;
        o.sourceSha = "test";
        o.clockMs = [] { return std::int64_t{ 1 }; };
        o.emptinessCheck = !gn::seams::disabled(gn::seams::Rule::EMPTINESS_CHECK);
        o.prefixCheck = !gn::seams::disabled(gn::seams::Rule::PREFIX_CHECK);
        o.limitsStep = !gn::seams::disabled(gn::seams::Rule::LIMITS_STEP);
        o.buildCheck = !gn::seams::disabled(gn::seams::Rule::BUILD_CHECK);
        o.servicesCheck = !gn::seams::disabled(gn::seams::Rule::SERVICES_CHECK);
        o.timeouts.servicesMs = 40;
        o.sleepMs = [](std::int64_t) {};
        o.services = [this] { return clusters.look(); };
        o.memberBuilds = [this] {
            buildReads++;
            // Read the rows actually accepted by the fake, independent of the current input plan.
            gn::GenesisPlan recorded;
            recorded.genesisId = clusters.genesisId;
            for (const auto &[id, risk] : clusters.risk)
            {
                recorded.riskConfigVersion = risk.version;
                recorded.risk.push_back(risk.row);
            }
            const std::string token = 0 == clusters.configVersion ? "none" : gn::catalogRiskDigest(recorded);
            auto members = builds;
            for (auto &member : members)
            {
                if ("core" != member.cluster)
                {
                    if (recordedMeHash) member.meConfigHash = 0 == clusters.meEpoch ? "0" : meHash;
                    continue;
                }
                if (member.memberId == 2 && missingRiskToken) continue;
                const bool lagging = member.memberId == 2 && followerLagReads > 0;
                if (lagging) --followerLagReads;
                member.health += " riskSha256=" + (lagging ? std::string(64, 'a') : token);
            }
            return members;
        };
        return o;
    }

    // One invocation of ct-genesis: a new runner (new sessions), as the binary is one process per verb.
    int run(gn::Phase phase, std::int64_t retries = 600)
    {
        const int before = clusters.engineConfigs;
        gn::GenesisRunner runner(p, links, store, options(retries), out);
        const std::string hash = gn::engineConfigHash(p.me);
        if (gn::Phase::ME_GENESIS == phase && 0 == before && 0 == clusters.meEpoch)
        {
            meHash = hash; // what the ME will record
        }
        return runner.runPhase(phase);
    }

    int status()
    {
        gn::GenesisRunner runner(p, links, store, options(), out);
        return runner.status();
    }

    int verify()
    {
        gn::GenesisRunner runner(p, links, store, options(), out);
        return runner.verify();
    }

    std::string statusText()
    {
        out.str("");
        REQUIRE(gn::EXIT_OK == status());
        return out.str();
    }

    void wipe()
    {
        clusters = fk::Clusters{};
        store.text.clear();
    }

    std::size_t sentOf(std::uint16_t templateId) const
    {
        return static_cast<std::size_t>(
            std::count(clusters.coreCommands.begin(), clusters.coreCommands.end(), templateId));
    }
};

constexpr gn::Phase ORDER[] = { gn::Phase::ME_GENESIS, gn::Phase::ARM_MONEY_JOURNAL, gn::Phase::CORE_GENESIS,
    gn::Phase::CONFIGURE_RISK, gn::Phase::FUND, gn::Phase::VERIFY_FUNDED, gn::Phase::ACTIVATE };

bool contains(const std::string &text, const std::string &needle)
{
    return std::string::npos != text.find(needle);
}

// One phase line of status: the name padded to 19, the status to 13.
std::string line(const std::string &phase, const std::string &status)
{
    return "  " + phase + std::string(19 - phase.size(), ' ') + status;
}

void fullGenesis(Harness &h)
{
    for (gn::Phase phase : ORDER)
    {
        CAPTURE(gn::phaseName(phase));
        const int rc = h.run(phase);
        REQUIRE_MESSAGE(gn::EXIT_OK == rc, h.out.str());
    }
}

}

TEST_CASE("full genesis sets the request cap")
{
    gn::seams::resetForTest();
    Harness h;
    for (gn::Phase phase : ORDER)
    {
        h.run(phase);
    }
    // the request cap first: it is the rule this case pins (the fixture never sends CoreLimitsSet)
    if (2048 != h.clusters.cap || 0 == h.sentOf(gn::wire::T_CORE_LIMITS_SET))
    {
        FAIL_CHECK("genesis left the request cap unset (cap " << h.clusters.cap << ", CoreLimitsSet sent "
                                                              << h.sentOf(gn::wire::T_CORE_LIMITS_SET) << " time(s))");
    }
    CHECK(1 == h.clusters.limitsVersion);
    CHECK_MESSAGE(gn::EXIT_OK == h.verify(), h.out.str());
}

TEST_CASE("without CoreLimitsSet every phase runs: only the limits say so")
{
    gn::seams::resetForTest();
    Harness h;
    for (gn::Phase phase : ORDER)
    {
        auto options = h.options();
        options.limitsStep = false;
        h.meHash = gn::engineConfigHash(h.p.me);
        h.recordedMeHash = true;
        gn::GenesisRunner runner(h.p, h.links, h.store, options, h.out);
        REQUIRE_MESSAGE(gn::EXIT_OK == runner.runPhase(phase), h.out.str());
    }
    CHECK(0 == h.sentOf(gn::wire::T_CORE_LIMITS_SET));
    CHECK(contains(h.statusText(), "limits version 0 requestPerUserCap 256 (plan 1, 2048)"));
    CHECK(gn::EXIT_FAILED == h.verify());
}

TEST_CASE("full genesis: every phase in the cut's order, the gate OPEN inside core_genesis, behaviour 5, the record")
{
    gn::seams::resetForTest();
    Harness h;
    h.out.str("");
    REQUIRE(gn::EXIT_OK == h.status());
    CHECK(contains(h.out.str(), "state: EMPTY (next: me_genesis)"));
    fullGenesis(h);

    // the ME first, one EngineConfig
    CHECK(1 == h.clusters.engineConfigs);
    CHECK(h.p.genesisId == h.clusters.meEpoch);
    // core order: SetMoneyJournal, the one CoreConfig (behaviour 5 ADOPTed), the OPEN tries, the risk rows,
    // CoreLimitsSet, deposits; activate sends nothing
    std::vector<std::uint16_t> commands;
    for (std::uint16_t t : h.clusters.coreCommands)
    {
        if (gn::wire::T_SET_MONEY_JOURNAL == t || gn::wire::T_CORE_CONFIG == t || gn::wire::T_ORDER_ENTRY_GATE == t ||
            gn::wire::T_RISK_CONFIG_SET == t || gn::wire::T_CORE_LIMITS_SET == t || gn::wire::T_DEPOSIT == t)
        {
            if (commands.empty() || commands.back() != t || gn::wire::T_CORE_CONFIG == t)
            {
                commands.push_back(t);
            }
        }
    }
    const std::vector<std::uint16_t> want = { 32, 70, 73, 71, 77, 1 };
    CHECK(want == commands);
    CHECK(4 == h.clusters.openTries); // refused ME_LANE_INACTIVE until the bridge bound the epoch, then OPEN
    CHECK(1 == h.sentOf(gn::wire::T_CORE_CONFIG));
    CHECK(1 == h.clusters.configVersion);
    CHECK(5 == h.clusters.behaviorVersion);
    CHECK(14 == h.clusters.maxWireVersion); // the genesis ADOPTs the money wire of this build
    CHECK(contains(h.out.str(), "CoreConfig 1 at behaviour 5 ADOPTED"));
    // one read per phase verb, and one more to read the risk table back after configure_risk, fund and activate
    CHECK(10 == h.buildReads);
    CHECK(0 == h.clusters.gate);
    CHECK(2048 == h.clusters.cap);
    CHECK(1 == h.store.writes);
    CHECK(contains(h.store.text, "\"genesisId\": 7301000000000001"));
    CHECK(contains(h.store.text, "\"requestPerUserCap\": 2048"));
    const std::string s = h.statusText();
    CHECK(contains(s, "state: COMPLETE"));
    CHECK(contains(s, "last complete phase: activate"));
    h.out.str("");
    CHECK(gn::EXIT_OK == h.verify());
    CHECK(contains(h.out.str(), "verify: genesis 7301000000000001 DONE"));
}

TEST_CASE("second genesis on a live cluster is refused")
{
    gn::seams::resetForTest();
    Harness h;
    fullGenesis(h);
    const int engineConfigs = h.clusters.engineConfigs;
    const std::size_t coreCommands = h.clusters.coreCommands.size();
    // the ME members' own report would refuse it too: they say "no configuration" here, so only the emptiness rule is left
    h.recordedMeHash = false;
    for (auto &member : h.builds)
    {
        member.meConfigHash = "0";
    }
    h.out.str("");
    const int rc = h.run(gn::Phase::ME_GENESIS);
    // the emptiness rule: nothing is sent to a cluster with history
    if (h.clusters.engineConfigs != engineConfigs || gn::EXIT_REFUSED != rc)
    {
        FAIL_CHECK("genesis ran on a cluster with history (exit " << rc << ", EngineConfig sent "
                                                                  << h.clusters.engineConfigs - engineConfigs << " more)");
    }
    CHECK(contains(h.out.str(), "cluster is not empty: genesis refused"));
    // the reads are queries; nothing was commanded
    for (std::size_t i = coreCommands; i < h.clusters.coreCommands.size(); ++i)
    {
        const std::uint16_t t = h.clusters.coreCommands[i];
        CHECK((7 == t || 56 == t || 8 == t || 9 == t || 53 == t));
    }
    // and on a cluster that holds only a balance (no genesis at all)
    h.wipe();
    h.clusters.balances[{ 9, 0 }] = 1;
    h.out.str("");
    CHECK(gn::EXIT_REFUSED == h.run(gn::Phase::ME_GENESIS));
    CHECK(contains(h.out.str(), "cluster is not empty: genesis refused"));
    CHECK(0 == h.clusters.engineConfigs);
}

TEST_CASE("genesis killed after phase k: status names k, the next verb continues, the rest refuse")
{
    gn::seams::resetForTest();
    for (std::size_t k = 0; k + 1 < std::size(ORDER); ++k)
    {
        CAPTURE(gn::phaseName(ORDER[k]));
        Harness h;
        for (std::size_t i = 0; i <= k; ++i)
        {
            REQUIRE_MESSAGE(gn::EXIT_OK == h.run(ORDER[i]), h.out.str());
        }
        const std::string s = h.statusText();
        // verify_funded is a check: after it, status names fund and offers verify_funded again (it is idempotent)
        const gn::Phase lastState = gn::Phase::VERIFY_FUNDED == ORDER[k] ? gn::Phase::FUND : ORDER[k];
        CHECK(contains(s, std::string("last complete phase: ") + gn::phaseName(lastState)));
        CHECK(contains(s, "started, not done"));
        h.out.str("");
        CHECK(gn::EXIT_FAILED == h.verify());
        // an earlier verb refuses
        if (k > 0)
        {
            h.out.str("");
            CHECK(gn::EXIT_REFUSED == h.run(ORDER[k - 1]));
            CHECK(contains(h.out.str(), gn::Phase::ME_GENESIS == ORDER[k - 1] ? "cluster is not empty: genesis refused" :
                                                                                 "genesis state is not a prefix of the plan: "));
        }
        // the next verb continues from the exact prefix to the end
        for (std::size_t i = k + 1; i < std::size(ORDER); ++i)
        {
            REQUIRE_MESSAGE(gn::EXIT_OK == h.run(ORDER[i]), h.out.str());
        }
        CHECK(gn::EXIT_OK == h.verify());
    }
}

TEST_CASE("a partial fund refuses the rerun")
{
    gn::seams::resetForTest();
    Harness h;
    for (std::size_t i = 0; i < 4; ++i)
    {
        REQUIRE(gn::EXIT_OK == h.run(ORDER[i]));
    }
    // killed after two of the six deposits (the admission reads are five queries)
    h.clusters.sendBudget = 5 + 2;
    CHECK(gn::EXIT_FAILED == h.run(gn::Phase::FUND));
    REQUIRE(2 == h.sentOf(gn::wire::T_DEPOSIT));
    h.clusters.sendBudget = -1;
    const std::string s = h.statusText();
    CHECK(contains(s, line("fund", "PARTIAL")));
    CHECK(contains(s, "state: NOT_A_PREFIX"));
    CHECK(contains(s, "last complete phase: none"));
    h.out.str("");
    const int rc = h.run(gn::Phase::FUND);
    const std::size_t deposits = h.sentOf(gn::wire::T_DEPOSIT);
    if (gn::EXIT_REFUSED != rc || 2 != deposits)
    {
        FAIL_CHECK("genesis continued from an unknown state (exit " << rc << ", " << deposits << " deposits sent)");
    }
    CHECK(contains(h.out.str(), "genesis state is not a prefix of the plan: fund is PARTIAL"));
    CHECK(contains(h.out.str(), "wipe both clusters and redo"));
    // every later verb refuses as well, and a new genesis on top is refused
    for (gn::Phase later : { gn::Phase::VERIFY_FUNDED, gn::Phase::ACTIVATE })
    {
        h.out.str("");
        CHECK(gn::EXIT_REFUSED == h.run(later));
    }
    h.out.str("");
    CHECK(gn::EXIT_REFUSED == h.run(gn::Phase::ME_GENESIS));
    CHECK(contains(h.out.str(), "cluster is not empty: genesis refused"));
    // wipe and redo: a full genesis holds
    h.wipe();
    fullGenesis(h);
    CHECK(gn::EXIT_OK == h.verify());
}

TEST_CASE("a partial core_genesis refuses every verb; killed inside the ME phase it is a prefix of nothing")
{
    gn::seams::resetForTest();
    Harness h;
    REQUIRE(gn::EXIT_OK == h.run(gn::Phase::ME_GENESIS));
    REQUIRE(gn::EXIT_OK == h.run(gn::Phase::ARM_MONEY_JOURNAL));
    const std::size_t before = h.clusters.sends;
    // the reads of the admission (5 queries) and the genesis CoreConfig: killed right after it
    h.clusters.sendBudget = 6;
    CHECK(gn::EXIT_FAILED == h.run(gn::Phase::CORE_GENESIS));
    CHECK(before + 6 == h.clusters.sends);
    REQUIRE(1 == h.clusters.configVersion);
    h.clusters.sendBudget = -1;
    const std::string s = h.statusText();
    CHECK(contains(s, line("core_genesis", "PARTIAL")));
    CHECK(contains(s, "CoreConfig 1 recorded, the global gate is SUSPENDED"));
    h.out.str("");
    CHECK(gn::EXIT_REFUSED == h.run(gn::Phase::CORE_GENESIS));
    CHECK(contains(h.out.str(), "genesis state is not a prefix of the plan: core_genesis is PARTIAL: CoreConfig 1 recorded"));
}

TEST_CASE("the gate OPEN is retried up to the setting and names the last refusal")
{
    gn::seams::resetForTest();
    Harness h;
    h.clusters.bindAfterOpenTries = 10;
    REQUIRE(gn::EXIT_OK == h.run(gn::Phase::ME_GENESIS));
    REQUIRE(gn::EXIT_OK == h.run(gn::Phase::ARM_MONEY_JOURNAL));
    h.out.str("");
    CHECK(gn::EXIT_FAILED == h.run(gn::Phase::CORE_GENESIS, 5));
    CHECK(5 == h.clusters.openTries);
    CHECK(contains(h.out.str(), "never accepted in 5 tries (GENESIS_GATE_OPEN_RETRIES): last REJECTED reason 41 "
                                "ME_LANE_INACTIVE"));
    // the state is the genesis CoreConfig with the gate SUSPENDED: not a prefix (the recovery is wipe and redo)
    CHECK(contains(h.statusText(), "the global gate is SUSPENDED"));
    h.wipe();
    h.clusters.bindAfterOpenTries = 10;
    REQUIRE(gn::EXIT_OK == h.run(gn::Phase::ME_GENESIS));
    REQUIRE(gn::EXIT_OK == h.run(gn::Phase::ARM_MONEY_JOURNAL));
    CHECK(gn::EXIT_OK == h.run(gn::Phase::CORE_GENESIS, 600));
    CHECK(11 == h.clusters.openTries);
}

TEST_CASE("without a bridge the core never binds the ME epoch and core_genesis fails at the bound")
{
    gn::seams::resetForTest();
    Harness h;
    h.clusters.bridgeRunning = false;
    REQUIRE(gn::EXIT_OK == h.run(gn::Phase::ME_GENESIS));
    REQUIRE(gn::EXIT_OK == h.run(gn::Phase::ARM_MONEY_JOURNAL));
    h.out.str("");
    CHECK(gn::EXIT_FAILED == h.run(gn::Phase::CORE_GENESIS, 20));
    CHECK(contains(h.out.str(), "is a bridge running and bound to the ME?"));
}

TEST_CASE("a foreign ME genesis is not a prefix; the ME genesis of another id refuses the core phases")
{
    gn::seams::resetForTest();
    Harness h;
    h.clusters.meEpoch = 12345;
    h.out.str("");
    CHECK(gn::EXIT_REFUSED == h.run(gn::Phase::ME_GENESIS));
    CHECK(contains(h.out.str(), "cluster is not empty: genesis refused"));
    h.out.str("");
    CHECK(gn::EXIT_REFUSED == h.run(gn::Phase::ARM_MONEY_JOURNAL));
    CHECK(contains(h.out.str(), "genesis state is not a prefix of the plan: me_genesis is FOREIGN"));
}

TEST_CASE("a second genesis after a wipe starts clean with a new genesis id")
{
    gn::seams::resetForTest();
    Harness h;
    fullGenesis(h);
    h.wipe();
    h.store.text = "{\"genesisId\": 7301000000000001}"; // the old record survives the wipe of the clusters
    h.p.genesisId = 7301000000000003;
    h.p.me.genesisId = h.p.genesisId;
    CHECK(contains(h.statusText(), "state: EMPTY"));
    fullGenesis(h);
    CHECK(7301000000000003 == h.clusters.meEpoch);
    CHECK(contains(h.store.text, "\"genesisId\": 7301000000000003"));
    CHECK(gn::EXIT_OK == h.verify());
}

TEST_CASE("the genesis CoreConfig is money v14: configVersion 1 at behaviour 5 with the wire ceiling 14")
{
    gn::seams::resetForTest();
    const gn::GenesisPlan p = plan();
    const gn::wire::Bytes b =
        gn::wire::coreConfig(0x7001, gn::CORE_GENESIS_CONFIG_VERSION, gn::CORE_BEHAVIOR, p, MONEY_WIRE_LOWEST);
    REQUIRE(b.size() >= fk::money::MessageHeader::encodedLength());
    char *buf = const_cast<char *>(reinterpret_cast<const char *>(b.data()));
    fk::money::MessageHeader h(buf, b.size());
    CHECK(70 == h.templateId());
    CHECK(2 == h.schemaId());
    CHECK(14 == h.version());
    CHECK(26 == h.blockLength()); // root: 24 + maxWireVersion uint16 at offset 24
    fk::money::CoreConfig m;
    m.wrapForDecode(buf, fk::money::MessageHeader::encodedLength(), h.blockLength(), h.version(), b.size());
    CHECK(0x7001 == m.correlationId());
    CHECK(1u == m.configVersion());
    CHECK(5u == m.behaviorVersion());
    CHECK(p.genesisId == m.genesisId());
    CHECK(14 == m.maxWireVersion());
    CHECK(24 == fk::money::CoreConfig::maxWireVersionEncodingOffset());
    // the raw bytes at the field's offset, little endian: no codec on either side can hide a moved field
    CHECK(14 == (b[fk::money::MessageHeader::encodedLength() + 24] | (b[fk::money::MessageHeader::encodedLength() + 25] << 8)));
    CHECK(p.markets.size() == m.markets().count());
}

TEST_CASE("a command to the core names the version its caller gives")
{
    const gn::GenesisPlan p = plan();
    const gn::wire::Bytes lowest = gn::wire::coreConfig(1, 1, 5, p, MONEY_WIRE_LOWEST);
    gn::wire::Bytes other = gn::wire::coreConfig(1, 1, 5, p, cluster_tools::domain::MoneyWire{ 0x0F10 });
    CHECK(0x10 == other[6]);
    CHECK(0x0F == other[7]);
    other[6] = lowest[6];
    other[7] = lowest[7];
    CHECK(lowest == other);
}

TEST_CASE("the fake core ADOPTs behaviour 5 only, and refuses a deposit before the genesis")
{
    gn::seams::resetForTest();
    const gn::GenesisPlan p = plan();
    for (const std::uint32_t behaviour : { 1u, 4u, 6u })
    {
        CAPTURE(behaviour);
        Harness h;
        fk::FakeLink link(h.clusters, fk::Principal::CORE_ADMIN);
        std::string error;
        REQUIRE(link.send(gn::wire::coreConfig(0x7002, 1, behaviour, p, MONEY_WIRE_LOWEST), 0, error));
        const gn::wire::CoreFrame ack = gn::wire::decodeCore(link.inbox().front().data(), link.inbox().front().size());
        CHECK(gn::wire::ADMIN_REJECTED == ack.result);
        CHECK(0 == h.clusters.configVersion);
    }
    Harness h;
    fk::FakeLink tool(h.clusters, fk::Principal::CORE_TOOL);
    std::string error;
    REQUIRE(tool.send(gn::wire::deposit(0x7003, p.funding.front(), MONEY_WIRE_LOWEST), 0, error));
    const gn::wire::CoreFrame reply = gn::wire::decodeCore(tool.inbox().front().data(), tool.inbox().front().size());
    CHECK(gn::wire::CoreFrame::Kind::ORDER_REJECT == reply.kind);
    CHECK(18 == reply.reason); // GATE_CLOSED
    CHECK(h.clusters.balances.empty());
}

TEST_CASE("a phase refuses members of more than one build before it sends anything")
{
    gn::seams::resetForTest();
    Harness h;
    h.builds[4].build = "9e81b07"; // ME member 1 runs another build
    const int rc = h.run(gn::Phase::ME_GENESIS);
    if (gn::EXIT_REFUSED != rc || 0 != h.clusters.engineConfigs)
    {
        FAIL_CHECK("genesis ran on members of more than one build (exit " << rc << ", EngineConfig sent "
                                                                         << h.clusters.engineConfigs << " time(s))");
    }
    CHECK(contains(h.out.str(), "the members do not run one build: genesis refused: ME members run different builds: "
                                "member 0 (10.0.0.1:9006) build 4f2c9a1; member 1 (10.0.0.2:9006) build 9e81b07"));
    CHECK(h.clusters.meCommands.empty());
    // a member that does not answer, or names no known build, refuses as well
    h.builds = Harness::oneBuild("4f2c9a1");
    h.builds[1].problem = "no /health reply: connect: timed out";
    h.out.str("");
    CHECK(gn::EXIT_REFUSED == h.run(gn::Phase::ME_GENESIS));
    CHECK(contains(h.out.str(), "core members do not all name a build: member 0 (10.0.0.1:9006) build 4f2c9a1; member 1 "
                                "(10.0.0.2:9006) no /health reply: connect: timed out"));
    h.builds = Harness::oneBuild("unknown");
    h.out.str("");
    CHECK(gn::EXIT_REFUSED == h.run(gn::Phase::ME_GENESIS));
    CHECK(contains(h.out.str(), "do not all name a build"));
    CHECK(0 == h.clusters.engineConfigs);
    // one build per cluster (the core and the ME are different jars) runs the whole genesis
    h.builds = Harness::oneBuild("4f2c9a1");
    for (std::size_t i = 3; i < 6; ++i)
    {
        h.builds[i].build = "77aa001";
    }
    fullGenesis(h);
    CHECK(gn::EXIT_OK == h.verify());
}

TEST_CASE("a mixed build between two phases refuses the next one; no build reader refuses")
{
    gn::seams::resetForTest();
    Harness h;
    REQUIRE(gn::EXIT_OK == h.run(gn::Phase::ME_GENESIS));
    REQUIRE(gn::EXIT_OK == h.run(gn::Phase::ARM_MONEY_JOURNAL));
    h.builds[0].build = "deadbee"; // a core member replaced by another build
    const std::size_t configs = h.sentOf(gn::wire::T_CORE_CONFIG);
    CHECK(gn::EXIT_REFUSED == h.run(gn::Phase::CORE_GENESIS));
    CHECK(configs == h.sentOf(gn::wire::T_CORE_CONFIG));
    CHECK(contains(h.out.str(), "core members run different builds"));
    gn::GenesisRunner runner(h.p, h.links, h.store, [&h] {
        gn::RunnerOptions o = h.options();
        o.memberBuilds = nullptr;
        return o;
    }(), h.out);
    h.out.str("");
    CHECK(gn::EXIT_REFUSED == runner.runPhase(gn::Phase::CORE_GENESIS));
    CHECK(contains(h.out.str(), "the members do not run one build: genesis refused: no member build reader"));
}

TEST_CASE("the fake core refuses a CoreConfig whose wire ceiling is outside [12, 65534] as INVALID")
{
    gn::seams::resetForTest();
    const gn::GenesisPlan p = plan();
    for (const std::uint16_t ceiling : { std::uint16_t{ 0 }, std::uint16_t{ 11 }, std::uint16_t{ 65535 } })
    {
        CAPTURE(ceiling);
        Harness h;
        gn::wire::Bytes b = gn::wire::coreConfig(0x7001, 1, 1, p, MONEY_WIRE_LOWEST);
        fk::money::CoreConfig m;
        m.wrapForEncode(reinterpret_cast<char *>(b.data()), fk::money::MessageHeader::encodedLength(), b.size());
        m.maxWireVersion(ceiling);
        fk::FakeLink link(h.clusters, fk::Principal::CORE_ADMIN);
        std::string error;
        REQUIRE(link.send(b, 0, error));
        REQUIRE(1 == link.inbox().size());
        const gn::wire::CoreFrame ack = gn::wire::decodeCore(link.inbox().front().data(), link.inbox().front().size());
        CHECK(gn::wire::CoreFrame::Kind::ADMIN_ACK == ack.kind);
        CHECK(gn::wire::ADMIN_REJECTED == ack.result);
        CHECK(15 == ack.reason); // INVALID
        CHECK(0 == h.clusters.configVersion);
        CHECK(0 == h.clusters.maxWireVersion);
    }
}

// ------------------------------------------------------------------ the gate held for the go-live

namespace {

// A genesis whose input holds the gate ("gate": "HELD_FOR_GO_LIVE"). The bridge binds the ME epoch on its own; the
// fake binds it at the first OPEN, which a held genesis never sends before open_gate.
struct HeldHarness : Harness
{
    HeldHarness()
    {
        p.gate = gn::GateMode::HELD_FOR_GO_LIVE;
        clusters.bindAfterOpenTries = 0;
    }

    int openGate()
    {
        gn::GenesisRunner runner(p, links, store, options(), out);
        return runner.openGate();
    }
};

void heldGenesis(HeldHarness &h, std::size_t phases = std::size(ORDER))
{
    for (std::size_t i = 0; i < phases; ++i)
    {
        CAPTURE(gn::phaseName(ORDER[i]));
        const int rc = h.run(ORDER[i]);
        REQUIRE_MESSAGE(gn::EXIT_OK == rc, h.out.str());
    }
}

}

TEST_CASE("held genesis: core_genesis sends no OPEN, the gate stays SUSPENDED/GENESIS, status, verify and the record say so")
{
    gn::seams::resetForTest();
    HeldHarness h;
    heldGenesis(h);
    CHECK(0 == h.sentOf(gn::wire::T_ORDER_ENTRY_GATE));
    CHECK(0 == h.clusters.openTries);
    CHECK(1 == h.clusters.gate);
    CHECK(0x20u == h.clusters.gateReasons);
    CHECK(contains(h.out.str(), "ct-genesis: global gate held SUSPENDED/GENESIS for the go-live"));
    CHECK(contains(h.store.text, "\"gate\": \"HELD_FOR_GO_LIVE\""));
    CHECK(contains(h.store.text, "\"gate\": \"SUSPENDED\""));
    const std::string s = h.statusText();
    CHECK(contains(s, "state: COMPLETE"));
    CHECK(contains(s, ", gate SUSPENDED reasons 0x20\n"));
    CHECK(contains(s, "mode: HELD_FOR_GO_LIVE\n"));
    h.out.str("");
    CHECK(gn::EXIT_OK == h.verify());
    CHECK(contains(h.out.str(), "gate HELD (SUSPENDED/GENESIS), activation record written"));

    // the same genesis with "gate": "OPEN_AT_GENESIS" opens it inside core_genesis, as before
    Harness open;
    fullGenesis(open);
    CHECK(0 == open.clusters.gate);
    const std::string o = open.statusText();
    CHECK(contains(o, ", gate OPEN reasons 0x0\n"));
    CHECK(contains(o, "mode: OPEN_AT_GENESIS\n"));
    CHECK(contains(open.store.text, "\"gate\": \"OPEN_AT_GENESIS\""));
}

TEST_CASE("held genesis: verify passes held and after the OPEN, and fails on any other gate")
{
    gn::seams::resetForTest();
    HeldHarness h;
    heldGenesis(h);
    h.clusters.gateReasons = 0x24; // a bridge halt beside GENESIS
    h.out.str("");
    CHECK(gn::EXIT_FAILED == h.verify());
    CHECK(contains(h.out.str(),
        "NOT DONE: the global gate is SUSPENDED (reasons 0x24: BRIDGE_HALT, GENESIS), a held genesis expects SUSPENDED/GENESIS (0x20) or OPEN"));
    h.clusters.gate = 0;
    h.clusters.gateReasons = 0;
    h.out.str("");
    CHECK(gn::EXIT_OK == h.verify());
    CHECK(contains(h.out.str(), "gate OPEN, activation record written"));
}

TEST_CASE("open_gate: one OPEN on a held gate, answered polls later; before and after are printed")
{
    gn::seams::resetForTest();
    HeldHarness h;
    heldGenesis(h);
    h.clusters.replyDelayMax = 4; // every reply 1..4 polls after its command
    h.out.str("");
    CHECK(gn::EXIT_OK == h.openGate());
    CHECK(1 == h.sentOf(gn::wire::T_ORDER_ENTRY_GATE));
    CHECK(0 == h.clusters.gate);
    CHECK(contains(h.out.str(), "open_gate: before SUSPENDED (reasons 0x20), after OPEN (reasons 0x0)\n"));
    CHECK(contains(h.out.str(), "open_gate: global gate OPEN (ACCEPTED)\n"));
}

TEST_CASE("open_gate: an OPEN whose answer never came is not sent again; the rerun reads OPEN and sends nothing")
{
    gn::seams::resetForTest();
    HeldHarness h;
    heldGenesis(h);
    h.clusters.gateAckLost = true; // the OPEN applies, its AdminAck is lost
    h.out.str("");
    CHECK(gn::EXIT_FAILED == h.openGate());
    CHECK(1 == h.sentOf(gn::wire::T_ORDER_ENTRY_GATE));
    CHECK(contains(h.out.str(), "open_gate: the OPEN was sent and not answered: "));
    CHECK(contains(h.out.str(), "; run open_gate again: it reads the gate first"));
    h.clusters.gateAckLost = false;
    h.out.str("");
    CHECK(gn::EXIT_OK == h.openGate());
    CHECK(1 == h.sentOf(gn::wire::T_ORDER_ENTRY_GATE));
    CHECK(contains(h.out.str(), "open_gate: the global gate is already OPEN (nothing sent)\n"));
    CHECK(contains(h.out.str(), "open_gate: global gate OPEN (already OPEN)\n"));
}

TEST_CASE("open_gate: an OPEN gate sends nothing")
{
    gn::seams::resetForTest();
    HeldHarness h;
    heldGenesis(h);
    h.clusters.gate = 0;
    h.clusters.gateReasons = 0;
    h.out.str("");
    CHECK(gn::EXIT_OK == h.openGate());
    CHECK(0 == h.sentOf(gn::wire::T_ORDER_ENTRY_GATE));
    CHECK(contains(h.out.str(), "open_gate: before OPEN (reasons 0x0), after OPEN (reasons 0x0)\n"));
    CHECK(contains(h.out.str(), "open_gate: global gate OPEN (already OPEN)\n"));
}

TEST_CASE("open_gate: a reason beside GENESIS is refused and nothing is sent")
{
    gn::seams::resetForTest();
    HeldHarness h;
    heldGenesis(h);
    h.clusters.gateReasons = 0x30; // ME_CAPACITY beside GENESIS
    h.out.str("");
    CHECK(gn::EXIT_REFUSED == h.openGate());
    CHECK(0 == h.sentOf(gn::wire::T_ORDER_ENTRY_GATE));
    CHECK(1 == h.clusters.gate);
    CHECK(contains(h.out.str(), "open_gate: the global gate is SUSPENDED (reasons 0x30: ME_CAPACITY, GENESIS); go-live "
                                "opens only a gate held for it (0x20: GENESIS)\n"));
}

TEST_CASE("open_gate: a DUPLICATE counts only when the gate reads OPEN after it")
{
    gn::seams::resetForTest();
    {
        HeldHarness h;
        heldGenesis(h);
        // another OPEN committed between the read and this one
        h.clusters.beforeGate = [](fk::Clusters &c) {
            c.gate = 0;
            c.gateReasons = 0;
        };
        h.out.str("");
        CHECK(gn::EXIT_OK == h.openGate());
        CHECK(1 == h.sentOf(gn::wire::T_ORDER_ENTRY_GATE));
        CHECK(contains(h.out.str(), "open_gate: global gate OPEN (DUPLICATE)\n"));
    }
    {
        HeldHarness h;
        heldGenesis(h);
        h.clusters.gateAckWithoutEffect = true;
        h.out.str("");
        CHECK(gn::EXIT_FAILED == h.openGate());
        CHECK(contains(h.out.str(), "open_gate: the OPEN was DUPLICATE but the gate reads SUSPENDED (reasons 0x20)\n"));
    }
}

TEST_CASE("open_gate: an OPEN refused by the start check is named and is never read as OPEN")
{
    gn::seams::resetForTest();
    using Reason = fk::money::CoreRejectReason;
    const std::pair<std::uint8_t, const char *> cases[] = { { Reason::START_CHECK, "START_CHECK" },
        { Reason::CORE_BEHIND, "CORE_BEHIND" }, { Reason::MATCH_BEHIND, "MATCH_BEHIND" },
        { Reason::NO_MATCHING, "NO_MATCHING" },
        { Reason::HALT_HOLDER_PENDING, "HALT_HOLDER_PENDING" }, { 200, "unknown 200" } };
    for (const auto &[reason, name] : cases)
    {
        CAPTURE(name);
        HeldHarness h;
        heldGenesis(h);
        h.clusters.refuseOpen = reason;
        h.out.str("");
        CHECK(gn::EXIT_FAILED == h.openGate());
        CHECK(1 == h.clusters.gate);
        CHECK(contains(h.out.str(), "open_gate: the OPEN was refused: REJECTED reason " + std::to_string(reason) + " " + name + "\n"));
        CHECK_FALSE(contains(h.out.str(), "global gate OPEN"));
    }
}

TEST_CASE("open_gate: an OPEN refused because the bridge has not bound the ME epoch is repeated until it has")
{
    gn::seams::resetForTest();
    HeldHarness h;
    heldGenesis(h);
    h.clusters.bindAfterOpenTries = 2; // two answers with reason 41, then the bind
    h.out.str("");
    CHECK_MESSAGE(gn::EXIT_OK == h.openGate(), h.out.str());
    CHECK(3 == h.sentOf(gn::wire::T_ORDER_ENTRY_GATE));
    CHECK(0 == h.clusters.gate);
    const std::string said = h.out.str();
    const std::string waits = "ct-genesis: open_gate: waiting for the bridge to bind the Match epoch in the core";
    CHECK(contains(said, waits + " (up to 600 tries, 100 ms apart)\n"));
    CHECK(said.find(waits) == said.rfind(waits)); // said once
    CHECK(contains(said, "ct-genesis: open_gate: the bridge has bound the Match epoch: accepted at try 3, "));
    CHECK(contains(said, "open_gate: before SUSPENDED (reasons 0x20), after OPEN (reasons 0x0)\n"));
    CHECK(contains(said, "open_gate: global gate OPEN (ACCEPTED)\n"));
}

TEST_CASE("open_gate: a bridge that never binds the ME epoch ends the tries with exit 1 and the way out")
{
    gn::seams::resetForTest();
    HeldHarness h;
    heldGenesis(h);
    h.clusters.bindAfterOpenTries = 1000;
    h.out.str("");
    gn::GenesisRunner runner(h.p, h.links, h.store, h.options(5), h.out);
    CHECK(gn::EXIT_FAILED == runner.openGate());
    CHECK(5 == h.sentOf(gn::wire::T_ORDER_ENTRY_GATE));
    CHECK(1 == h.clusters.gate);
    CHECK_MESSAGE(contains(h.out.str(), "open_gate: before SUSPENDED (reasons 0x20), after not read\n"
                                        "open_gate: the OPEN was refused: REJECTED reason 41 ME_LANE_INACTIVE\n"
                                        "recovery: the bridge has not bound the Match epoch in the core after 5 tries (GENESIS_GATE_OPEN_RETRIES); run open_gate again\n"),
        h.out.str());

    // the same verb again, once the bridge has bound it
    h.clusters.bindAfterOpenTries = 0;
    h.out.str("");
    CHECK_MESSAGE(gn::EXIT_OK == h.openGate(), h.out.str());
    CHECK(6 == h.sentOf(gn::wire::T_ORDER_ENTRY_GATE));
}

TEST_CASE("open_gate: the gate is read again before each try for the bridge's bind")
{
    // another reason came between two tries: nothing more is sent
    gn::seams::resetForTest();
    HeldHarness h;
    heldGenesis(h);
    h.clusters.bindAfterOpenTries = 2;
    h.clusters.onOpen = [](fk::Clusters &c) { c.gateReasons |= 1u << 0; };
    h.out.str("");
    CHECK(gn::EXIT_REFUSED == h.openGate());
    CHECK(1 == h.sentOf(gn::wire::T_ORDER_ENTRY_GATE));
    CHECK(0x21u == h.clusters.gateReasons);
    CHECK_MESSAGE(contains(h.out.str(), "REJECTED reason 41 ME_LANE_INACTIVE, and is not sent again: the global gate is SUSPENDED (reasons "
                                        "0x21: ADMIN, GENESIS)"), h.out.str());

    // the forwarder left between two tries: that is waited for, and the OPEN goes on with a new session
    HeldHarness r;
    heldGenesis(r);
    r.clusters.bindAfterOpenTries = 1;
    r.clusters.onOpen = [](fk::Clusters &c) { c.forwarderAfter = c.serviceLooks + 3; };
    r.out.str("");
    CHECK_MESSAGE(gn::EXIT_OK == r.openGate(), r.out.str());
    CHECK(3 == r.sentOf(gn::wire::T_ORDER_ENTRY_GATE)); // 41, 50, accepted
    CHECK(0 == r.clusters.gate);
}

TEST_CASE("status names who halted a market")
{
    gn::seams::resetForTest();
    Harness h;
    fullGenesis(h);
    CHECK(contains(h.statusText(), "\nhalted markets: none\n"));
    h.clusters.haltedBy = { { 1, fk::money::HaltedBy::OPERATOR }, { 2, fk::money::HaltedBy::AUTOMATIC }, { 4, 200 } };
    CHECK(contains(h.statusText(), "\nhalted markets: 1 OPERATOR, 2 AUTOMATIC, 4 unknown 200\n"));
}

TEST_CASE("a feed halted CORE_BEHIND stops a genesis and is named")
{
    gn::seams::resetForTest();
    Harness h;
    REQUIRE(gn::EXIT_OK == h.run(gn::Phase::ME_GENESIS));
    h.clusters.haltReason = 6;
    h.out.str("");
    CHECK(gn::EXIT_REFUSED == h.run(gn::Phase::ARM_MONEY_JOURNAL));
    CHECK(contains(h.out.str(), "the core feed is halted (reason 6 CORE_BEHIND)"));
    CHECK(0 == h.sentOf(gn::wire::T_SET_MONEY_JOURNAL));
}

TEST_CASE("a frame of another money schema version is malformed, never decoded")
{
    std::vector<std::uint8_t> ack = fk::adminAck(5, 70, 0, 0, 1);
    REQUIRE(gn::wire::CoreFrame::Kind::ADMIN_ACK == gn::wire::decodeCore(ack.data(), ack.size()).kind);
    for (const std::uint8_t version : { 12, 13, 15 })
    {
        ack[6] = version;
        const auto f = gn::wire::decodeCore(ack.data(), ack.size());
        CHECK(gn::wire::CoreFrame::Kind::MALFORMED == f.kind);
        CHECK(contains(f.problem, "money schema version " + std::to_string(version)));
    }
}

TEST_CASE("open_gate: refused on a genesis that opens its own gate, and on one not complete")
{
    gn::seams::resetForTest();
    {
        Harness h;
        fullGenesis(h);
        const std::size_t sent = h.sentOf(gn::wire::T_ORDER_ENTRY_GATE);
        h.out.str("");
        gn::GenesisRunner runner(h.p, h.links, h.store, h.options(), h.out);
        CHECK(gn::EXIT_REFUSED == runner.openGate());
        CHECK(sent == h.sentOf(gn::wire::T_ORDER_ENTRY_GATE));
        CHECK(contains(h.out.str(), "open_gate: this genesis opens its gate itself (OPEN_AT_GENESIS)\n"));
    }
    {
        HeldHarness h;
        heldGenesis(h, std::size(ORDER) - 1); // every phase but activate: no activation record
        h.out.str("");
        CHECK(gn::EXIT_REFUSED == h.openGate());
        CHECK(0 == h.sentOf(gn::wire::T_ORDER_ENTRY_GATE));
        CHECK(contains(h.out.str(), "open_gate: the genesis 7301000000000001 is not complete: the state is PREFIX"));
    }
}

TEST_CASE("a held core_genesis judged again with an OPEN_AT_GENESIS input is not a prefix: no OPEN is sent")
{
    // From the clusters alone a held core_genesis and an open one killed between its CoreConfig and its OPEN look the
    // same (CoreConfig 1, gate SUSPENDED/GENESIS). Both are PARTIAL under an OPEN_AT_GENESIS input, so no verb
    // continues from there: the recovery is wipe and redo, and a recomposed input can never open the held gate.
    gn::seams::resetForTest();
    HeldHarness h;
    heldGenesis(h, 3); // me_genesis, arm_money_journal, core_genesis held
    REQUIRE(1 == h.clusters.gate);
    h.p.gate = gn::GateMode::OPEN_AT_GENESIS;
    const std::string s = h.statusText();
    CHECK(contains(s, line("core_genesis", "PARTIAL")));
    CHECK(contains(s, "CoreConfig 1 recorded, the global gate is SUSPENDED (reasons 0x20)"));
    for (gn::Phase phase : { gn::Phase::CORE_GENESIS, gn::Phase::CONFIGURE_RISK, gn::Phase::FUND, gn::Phase::ACTIVATE })
    {
        CAPTURE(gn::phaseName(phase));
        h.out.str("");
        CHECK(gn::EXIT_REFUSED == h.run(phase));
        CHECK(contains(h.out.str(), "genesis state is not a prefix of the plan: core_genesis is PARTIAL"));
    }
    CHECK(0 == h.sentOf(gn::wire::T_ORDER_ENTRY_GATE));
    CHECK(1 == h.clusters.gate);
}

TEST_CASE("a complete held genesis judged with an OPEN_AT_GENESIS input: the activation record's mode refuses it")
{
    gn::seams::resetForTest();
    HeldHarness h;
    heldGenesis(h);
    h.p.gate = gn::GateMode::OPEN_AT_GENESIS;
    const std::string s = h.statusText();
    CHECK(contains(s, "activation record: present, genesis 7301000000000001, gate mode HELD_FOR_GO_LIVE\n"));
    h.out.str("");
    CHECK(gn::EXIT_FAILED == h.verify());
    CHECK(contains(h.out.str(), "NOT DONE: the activation record of genesis 7301000000000001 names gate mode "
                                "HELD_FOR_GO_LIVE, the input names OPEN_AT_GENESIS"));
    h.out.str("");
    CHECK(gn::EXIT_REFUSED == h.run(gn::Phase::CORE_GENESIS));
    CHECK(0 == h.sentOf(gn::wire::T_ORDER_ENTRY_GATE));
    // and the other way: a held input on an open genesis's record is refused by open_gate before anything else
    Harness open;
    fullGenesis(open);
    const std::size_t sent = open.sentOf(gn::wire::T_ORDER_ENTRY_GATE);
    open.p.gate = gn::GateMode::HELD_FOR_GO_LIVE;
    open.out.str("");
    gn::GenesisRunner runner(open.p, open.links, open.store, open.options(), open.out);
    CHECK(gn::EXIT_REFUSED == runner.openGate());
    CHECK(sent == open.sentOf(gn::wire::T_ORDER_ENTRY_GATE));
    CHECK(contains(open.out.str(), "open_gate: the activation record of genesis 7301000000000001 names gate mode "
                                   "OPEN_AT_GENESIS, the input names HELD_FOR_GO_LIVE"));
}

TEST_CASE("open_gate: SUSPENDED with no reason, with ADMIN beside GENESIS, or APPLY_FAULT beside it, is refused")
{
    gn::seams::resetForTest();
    const std::pair<std::uint32_t, const char *> cases[] = { { 0x0u, "0x0: none" }, { 0x21u, "0x21: ADMIN, GENESIS" },
        { 0x60u, "0x60: GENESIS, APPLY_FAULT" }, { 0x220u, "0x220: GENESIS, START_CHECK" },
        { 0x420u, "0x420: GENESIS, CORE_BEHIND" }, { 0x820u, "0x820: GENESIS, MATCH_BEHIND" },
        { 0x1020u, "0x1020: GENESIS, unknown 12" }, { 0x2020u, "0x2020: GENESIS, NO_MATCHING" } };
    for (const auto &[reasons, named] : cases)
    {
        CAPTURE(reasons);
        HeldHarness h;
        heldGenesis(h);
        h.clusters.gateReasons = reasons;
        h.out.str("");
        CHECK(gn::EXIT_REFUSED == h.openGate());
        CHECK(0 == h.sentOf(gn::wire::T_ORDER_ENTRY_GATE));
        CHECK(contains(h.out.str(), std::string("open_gate: the global gate is SUSPENDED (reasons ") + named + ")"));
    }
}

TEST_CASE("open_gate: an OrderReject answering the OPEN is a refusal, not a missing answer")
{
    gn::seams::resetForTest();
    HeldHarness h;
    heldGenesis(h);
    h.clusters.gateOrderReject = true;
    h.out.str("");
    CHECK(gn::EXIT_FAILED == h.openGate());
    CHECK(1 == h.sentOf(gn::wire::T_ORDER_ENTRY_GATE));
    CHECK(contains(h.out.str(), "open_gate: the OPEN was refused: OrderReject reason 20 UNAUTHORIZED_CLASS\n"));
    CHECK_FALSE(contains(h.out.str(), "not answered"));
}

TEST_CASE("the activation record file: its gate mode is read; another value makes the record unreadable")
{
    char dir[] = "/tmp/ct-genesis-record-XXXXXX";
    REQUIRE(nullptr != ::mkdtemp(dir));
    const std::string path = std::string(dir) + "/activation.json";
    gn::FileActivationStore store(path);
    std::string error;
    REQUIRE(store.write("{\"genesisId\": 7, \"gate\": \"HELD_FOR_GO_LIVE\", \"core\": {\"gate\": \"SUSPENDED\"}}", error));
    gn::ActivationSeen seen = store.read();
    CHECK(seen.present);
    CHECK("HELD_FOR_GO_LIVE" == seen.gateMode);
    REQUIRE(store.write("{\"genesisId\": 7}", error));
    CHECK(store.read().gateMode.empty()); // a record of the tool before the key: read as OPEN_AT_GENESIS
    REQUIRE(store.write("{\"genesisId\": 7, \"gate\": \"OPEN\"}", error));
    seen = store.read();
    CHECK_FALSE(seen.present);
    CHECK(contains(seen.problem, "gate is not \"HELD_FOR_GO_LIVE\" or \"OPEN_AT_GENESIS\""));
    std::remove(path.c_str());
    ::rmdir(dir);
}

TEST_CASE("the activation record file: a link or a leftover at the temporary path is replaced, never written through")
{
    char dir[] = "/tmp/ct-genesis-record-XXXXXX";
    REQUIRE(nullptr != ::mkdtemp(dir));
    const std::string path = std::string(dir) + "/activation.json";
    const std::string other = std::string(dir) + "/other";
    { std::ofstream(other) << "keep"; }
    REQUIRE(0 == ::symlink(other.c_str(), (path + ".tmp").c_str()));
    gn::FileActivationStore store(path);
    std::string error;
    REQUIRE(store.write("{\"genesisId\": 7}", error));
    std::string kept;
    std::getline(std::ifstream(other), kept);
    CHECK("keep" == kept);
    CHECK(7 == store.read().genesisId);
    struct stat info{};
    REQUIRE(0 == ::lstat(path.c_str(), &info));
    CHECK(S_ISREG(info.st_mode));
    { std::ofstream(path + ".tmp") << "a run that stopped half way"; }
    REQUIRE(store.write("{\"genesisId\": 8}", error));
    CHECK(8 == store.read().genesisId);
    std::remove(path.c_str());
    std::remove(other.c_str());
    ::rmdir(dir);
}

namespace {

struct CatalogHarness : HeldHarness
{
    CatalogHarness()
    {
        p = plan(CT_GENESIS_CATALOG);
        recordedMeHash = false; // these tests state each ME member's hash themselves
        for (auto &member : builds)
        {
            if ("ME" == member.cluster) member.meConfigHash = "0";
        }
    }

    void fresh()
    {
        REQUIRE_MESSAGE(gn::EXIT_OK == run(gn::Phase::ME_GENESIS), out.str());
        for (auto &member : builds)
        {
            if ("ME" == member.cluster) member.meConfigHash = gn::engineConfigHash(p.me);
        }
    }

    void through(gn::Phase phase)
    {
        fresh();
        for (auto next : ORDER)
        {
            if (next == gn::Phase::ME_GENESIS) continue;
            CAPTURE(gn::phaseName(next));
            REQUIRE_MESSAGE(gn::EXIT_OK == run(next), out.str());
            if (next == phase) break;
        }
    }
};

}

TEST_CASE("catalog: every core and ME member must support the plan before EngineConfig")
{
    gn::seams::resetForTest();
    for (const std::string capabilities : { "", "wire=14-14 behaviors=4 layouts=12",
        "wire=14-14 behaviors=4,15 layouts=12", "wire=13-13 behaviors=5 layouts=12",
        "wire=14-14 behaviors=5 layouts=11", "wire=14-14 behaviors=5 layouts=12 wire=13-13",
        "wire=14-14 behaviors=4,5x layouts=12" })
    {
        CAPTURE(capabilities);
        CatalogHarness h;
        h.builds[2].health = capabilities;
        CHECK(gn::EXIT_REFUSED == h.run(gn::Phase::ME_GENESIS));
        CHECK(0 == h.clusters.engineConfigs);
        CHECK(0 == h.sentOf(gn::wire::T_SET_MONEY_JOURNAL));
    }
    CatalogHarness h;
    h.missingRiskToken = true;
    CHECK(gn::EXIT_REFUSED == h.run(gn::Phase::ME_GENESIS));
    CHECK(contains(h.out.str(), "must report riskSha256"));
    h.missingRiskToken = false;
    h.builds.back().health = "wire=14-14 behaviors=1";
    CHECK(gn::EXIT_REFUSED == h.run(gn::Phase::ME_GENESIS));
    h.builds.resize(3);
    CHECK(gn::EXIT_REFUSED == h.run(gn::Phase::ME_GENESIS));
    CHECK(0 == h.clusters.engineConfigs);
}

TEST_CASE("catalog: a changed plan under the same epoch cannot arm the journal or adopt the catalog")
{
    gn::seams::resetForTest();
    CatalogHarness h;
    h.fresh();
    h.p.me.markets.front().maxPrice += h.p.me.markets.front().tickSize;
    h.p.markets.front().maxPrice = h.p.me.markets.front().maxPrice;
    CHECK(gn::EXIT_REFUSED == h.run(gn::Phase::ARM_MONEY_JOURNAL));
    CHECK(0 == h.sentOf(gn::wire::T_SET_MONEY_JOURNAL));

    CatalogHarness later;
    later.through(gn::Phase::ARM_MONEY_JOURNAL);
    later.builds[3].meConfigHash.clear();
    CHECK(gn::EXIT_REFUSED == later.run(gn::Phase::CORE_GENESIS));
    CHECK(0 == later.sentOf(gn::wire::T_CORE_CONFIG));
}

TEST_CASE("catalog: explicit empty funding is a check after risk and limits and never sends deposits")
{
    gn::seams::resetForTest();
    CatalogHarness h;
    h.through(gn::Phase::CORE_GENESIS);
    CHECK(5u == h.clusters.behaviorVersion);
    CHECK(14 == h.clusters.maxWireVersion);
    CHECK(h.p.markets == h.clusters.markets);
    CHECK(h.p.assets == h.clusters.assets);
    CHECK(gn::EXIT_REFUSED == h.run(gn::Phase::FUND));
    CHECK(gn::EXIT_REFUSED == h.run(gn::Phase::ACTIVATE));
    REQUIRE(gn::EXIT_OK == h.run(gn::Phase::CONFIGURE_RISK));
    CHECK(2 == h.sentOf(gn::wire::T_RISK_CONFIG_SET));
    CHECK(1 == h.sentOf(gn::wire::T_CORE_LIMITS_SET));
    REQUIRE(gn::EXIT_OK == h.run(gn::Phase::FUND));
    CHECK(0 == h.sentOf(gn::wire::T_DEPOSIT));
    CHECK(gn::EXIT_OK == h.run(gn::Phase::VERIFY_FUNDED));
    CHECK(gn::EXIT_OK == h.run(gn::Phase::ACTIVATE));
    CHECK(gn::EXIT_OK == h.verify());
    CHECK(contains(h.store.text, "\"behaviorVersion\": 5"));
    CHECK(contains(h.store.text, "\"deposits\": 0"));
    CHECK(0 == h.clusters.openTries);
    CHECK(gn::EXIT_OK == h.openGate());
    CHECK(1 == h.clusters.openTries);
}

TEST_CASE("catalog: empty funding never accepts an unplanned balance or a missing risk row")
{
    gn::seams::resetForTest();
    CatalogHarness h;
    h.through(gn::Phase::CONFIGURE_RISK);
    SUBCASE("foreign balance") { h.clusters.balances[{ 9, 1 }] = 1; }
    SUBCASE("missing risk") { h.clusters.risk.erase(1); }
    CHECK(gn::EXIT_REFUSED == h.run(gn::Phase::FUND));
    CHECK(gn::EXIT_REFUSED == h.run(gn::Phase::VERIFY_FUNDED));
    CHECK(gn::EXIT_REFUSED == h.run(gn::Phase::ACTIVATE));
    CHECK(0 == h.store.writes);
    CHECK(0 == h.clusters.openTries);
}

TEST_CASE("catalog: a held plan cannot adopt an early OPEN as an activation")
{
    gn::seams::resetForTest();
    CatalogHarness h;
    h.through(gn::Phase::CONFIGURE_RISK);
    h.clusters.gate = 0;
    h.clusters.gateReasons = 0;
    CHECK(gn::EXIT_OK == h.status());
    CHECK(contains(h.out.str(), "state: NOT_A_PREFIX"));
    CHECK(gn::EXIT_REFUSED == h.run(gn::Phase::VERIFY_FUNDED));
    CHECK(gn::EXIT_REFUSED == h.run(gn::Phase::ACTIVATE));
    CHECK(0 == h.store.writes);
}

TEST_CASE("catalog: verify and open_gate refuse drift after activation")
{
    gn::seams::resetForTest();
    CatalogHarness h;
    h.through(gn::Phase::ACTIVATE);
    SUBCASE("core changed a risk row while held") { ++h.clusters.risk[1].row.maxQuantity; }
    SUBCASE("core changed the request cap while held") { ++h.clusters.cap; }
    SUBCASE("core changed the lot") { ++h.clusters.markets[1].lotSize; }
    SUBCASE("core changed the quote") { h.clusters.markets[1].quoteAssetId = 0; }
    SUBCASE("core changed asset codes") { h.clusters.assets[1].code = "BAD"; }
    SUBCASE("core changed asset scale") { h.clusters.assets[0].scale = 6; }
    SUBCASE("core changed the wire ceiling") { h.clusters.maxWireVersion++; }
    SUBCASE("core member does not support behaviour 5") { h.builds[1].health = "wire=14-14 behaviors=4 layouts=12"; }
    SUBCASE("ME member reports a different configuration") { h.builds[4].meConfigHash = "1"; }
    CHECK(gn::EXIT_FAILED == h.verify());
    CHECK(gn::EXIT_REFUSED == h.openGate());
    CHECK(0 == h.clusters.openTries);
}

TEST_CASE("catalog: changing any field missing from the config report blocks activation and first OPEN")
{
    gn::seams::resetForTest();
    CatalogHarness h;
    h.through(gn::Phase::CONFIGURE_RISK);
    const auto configured = h.p.risk.back();
    auto &r = h.p.risk.back();
    SUBCASE("price collar") { --r.priceCollarBps; }
    SUBCASE("orders per second") { --r.maxOrdersPerSec; }
    SUBCASE("orders per minute") { --r.maxOrdersPerMin; }
    SUBCASE("open orders") { r.maxOpenOrders = 1; }
    SUBCASE("position") { --r.maxPositionPerMarket; }
    SUBCASE("market-buy slippage") { --r.marketBuySlippageBps; }
    CHECK(gn::EXIT_REFUSED == h.run(gn::Phase::FUND));
    CHECK(gn::EXIT_REFUSED == h.run(gn::Phase::VERIFY_FUNDED));
    CHECK(gn::EXIT_REFUSED == h.run(gn::Phase::ACTIVATE));
    CHECK(contains(h.statusText(), "full replicated risk table differs"));
    CHECK(0 == h.store.writes);
    const auto drifted = r;
    r = configured;
    // Activate the original plan, then simulate same-version drift on the core.
    REQUIRE(gn::EXIT_OK == h.run(gn::Phase::ACTIVATE));
    h.clusters.risk[2].row = drifted;
    CHECK(gn::EXIT_FAILED == h.verify());
    CHECK(gn::EXIT_REFUSED == h.openGate());
    CHECK(0 == h.clusters.openTries);
}

TEST_CASE("catalog: configure_risk fails readback on a hidden mismatch and prevents a funded deposit")
{
    gn::seams::resetForTest();
    CatalogHarness h;
    h.p.funding.push_back({ 4, 2, 5000, 17, 18 });
    h.through(gn::Phase::CORE_GENESIS);
    auto options = h.options();
    options.memberBuilds = [&, read = options.memberBuilds] {
        if (h.clusters.limitsVersion != 0) h.clusters.risk[1].row.maxOpenOrders = 1;
        return read();
    };
    gn::GenesisRunner runner(h.p, h.links, h.store, options, h.out);
    CHECK(gn::EXIT_FAILED == runner.runPhase(gn::Phase::CONFIGURE_RISK));
    CHECK(contains(h.out.str(), "full replicated risk table differs"));
    CHECK(gn::EXIT_REFUSED == h.run(gn::Phase::FUND));
    CHECK(0 == h.sentOf(gn::wire::T_DEPOSIT));
}

TEST_CASE("catalog: the members must converge before a held genesis can open")
{
    gn::seams::resetForTest();
    CatalogHarness h;
    h.through(gn::Phase::ACTIVATE);
    SUBCASE("a follower catches up")
    {
        h.followerLagReads = 1;
        CHECK(gn::EXIT_OK == h.openGate());
        CHECK(1 == h.clusters.openTries);
    }
    SUBCASE("a follower never supplies proof")
    {
        h.missingRiskToken = true;
        auto options = h.options();
        options.timeouts.replyMs = 1;
        gn::GenesisRunner runner(h.p, h.links, h.store, options, h.out);
        CHECK(gn::EXIT_FAILED == runner.openGate());
        CHECK(contains(h.out.str(), "did not all report one riskSha256"));
        CHECK(0 == h.clusters.openTries);
    }
}

TEST_CASE("catalog: a live market may have newer risk settings")
{
    gn::seams::resetForTest();
    CatalogHarness h;
    h.through(gn::Phase::ACTIVATE);
    REQUIRE(gn::EXIT_OK == h.openGate());
    ++h.clusters.risk[1].version;
    ++h.clusters.risk[1].row.maxOpenOrders;
    CHECK(gn::EXIT_OK == h.verify());
    CHECK(gn::EXIT_OK == h.openGate());
    CHECK(1 == h.clusters.openTries);
}

TEST_CASE("catalog: OPEN_AT_GENESIS reads the catalog back before sending the first OPEN")
{
    gn::seams::resetForTest();
    CatalogHarness h;
    h.p.gate = gn::GateMode::OPEN_AT_GENESIS;
    h.p.funding.push_back({ 4, 2, 5000, 17, 18 });
    SUBCASE("changed lot")
    {
        h.through(gn::Phase::ARM_MONEY_JOURNAL);
        h.clusters.mismatchLot = true;
        CHECK(gn::EXIT_FAILED == h.run(gn::Phase::CORE_GENESIS));
        CHECK(0 == h.clusters.openTries);
    }
    SUBCASE("matching catalog with explicit deposits")
    {
        h.through(gn::Phase::ACTIVATE);
        CHECK(1 == h.sentOf(gn::wire::T_DEPOSIT));
        CHECK(1 == h.clusters.openTries);
        CHECK(gn::EXIT_OK == h.verify());
    }
}

// ---- the forwarder and the bridge the core needs before it opens (NO_MATCHING)

namespace {

void upTo(Harness &h, std::size_t phases)
{
    for (std::size_t i = 0; i < phases; ++i)
    {
        REQUIRE_MESSAGE(gn::EXIT_OK == h.run(ORDER[i]), h.out.str());
    }
}

constexpr std::uint32_t NO_MATCHING = 1u << 13;

}

TEST_CASE("services: a genesis is not called open while the core has no forwarder")
{
    gn::seams::resetForTest();
    Harness h;
    h.clusters.forwarderAfter = -1;
    h.clusters.graceLooks = 1'000'000; // inside the core's first 5 s the OPEN is accepted without it
    upTo(h, 2);
    h.out.str("");
    const int rc = h.run(gn::Phase::CORE_GENESIS);
    if (gn::EXIT_OK == rc)
    {
        FAIL_CHECK("genesis called the gate open without a forwarder");
    }
}

TEST_CASE("services: core_genesis names what is missing, sends nothing and can be run again")
{
    struct Row
    {
        int forwarder;
        int bridge;
        const char *missing;
    };
    for (const auto mode : { gn::GateMode::OPEN_AT_GENESIS, gn::GateMode::HELD_FOR_GO_LIVE })
    {
        for (const Row &row : { Row{ -1, 0, "FORWARDER" }, Row{ 0, -1, "BRIDGE" }, Row{ -1, -1, "FORWARDER and BRIDGE" } })
        {
            CAPTURE(row.missing);
            gn::seams::resetForTest();
            Harness h;
            h.p.gate = mode;
            upTo(h, 2);
            h.clusters.forwarderAfter = row.forwarder;
            h.clusters.bridgeAfter = row.bridge;
            h.out.str("");
            CHECK(gn::EXIT_REFUSED == h.run(gn::Phase::CORE_GENESIS));
            CHECK(contains(h.out.str(), std::string("ct-genesis: core_genesis: waiting for ") + row.missing +
                " to register with the core (up to 40 ms)\n"));
            CHECK(contains(h.out.str(), std::string("ct-genesis: core_genesis refused: no ") + row.missing +
                " registered with the core within 40 ms (GENESIS_SERVICES_TIMEOUT_MS)\n"
                "recovery: nothing was sent; start what is missing and run core_genesis again\n"));
            CHECK(0 == h.sentOf(gn::wire::T_CORE_CONFIG));
            CHECK(contains(h.statusText(), "state: PREFIX, started, not done (next: core_genesis)"));
            h.clusters.forwarderAfter = h.clusters.bridgeAfter = 0;
            CHECK_MESSAGE(gn::EXIT_OK == h.run(gn::Phase::CORE_GENESIS), h.out.str());
        }
    }
}

TEST_CASE("services: both late, one after the other: core_genesis waits, says each step once and sends one CoreConfig")
{
    gn::seams::resetForTest();
    Harness h;
    h.clusters.bindAfterOpenTries = 0;
    upTo(h, 2);
    h.clusters.bridgeAfter = h.clusters.serviceLooks + 3;
    h.clusters.forwarderAfter = h.clusters.serviceLooks + 6;
    h.out.str("");
    REQUIRE_MESSAGE(gn::EXIT_OK == h.run(gn::Phase::CORE_GENESIS), h.out.str());
    const std::string text = h.out.str();
    const auto count = [&](const std::string &what) {
        int n = 0;
        for (std::size_t at = 0; std::string::npos != (at = text.find(what, at)); at += what.size()) n++;
        return n;
    };
    CHECK(1 == count("waiting for FORWARDER and BRIDGE to register"));
    CHECK(1 == count("waiting for FORWARDER to register"));
    CHECK(h.clusters.linksClosed >= 2); // no session is held while it waits: it could keep the missing ones out
    CHECK(1 == h.sentOf(gn::wire::T_CORE_CONFIG));
    CHECK(1 == h.clusters.openTries);
    CHECK(0 == h.clusters.gate);
}

TEST_CASE("services: an OPEN refused with reason 50 is sent once more, after the core lifted NO_MATCHING")
{
    gn::seams::resetForTest();
    Harness h;
    h.clusters.bindAfterOpenTries = 0;
    upTo(h, 2);
    h.clusters.afterConfig = [](fk::Clusters &c) { c.forwarderAfter = c.serviceLooks + 4; }; // it goes and comes back
    h.out.str("");
    REQUIRE_MESSAGE(gn::EXIT_OK == h.run(gn::Phase::CORE_GENESIS), h.out.str());
    CHECK(2 == h.sentOf(gn::wire::T_ORDER_ENTRY_GATE));
    CHECK(contains(h.out.str(), "waiting for FORWARDER to register with the core"));
    CHECK(0 == h.clusters.gate);

    Harness never;
    never.clusters.bindAfterOpenTries = 0;
    upTo(never, 2);
    never.clusters.afterConfig = [](fk::Clusters &c) { c.forwarderAfter = -1; };
    never.out.str("");
    CHECK(gn::EXIT_FAILED == never.run(gn::Phase::CORE_GENESIS));
    CHECK(1 == never.sentOf(gn::wire::T_ORDER_ENTRY_GATE)); // not once per retry
    CHECK(contains(never.out.str(), "ct-genesis: core_genesis FAILED: the ADMIN OPEN of the global gate was REJECTED reason 50 "
                                    "NO_MATCHING: no FORWARDER registered with the core within 40 ms"));
}

TEST_CASE("services: an OPEN accepted inside the first 5 s is no finished genesis before both are there")
{
    gn::seams::resetForTest();
    Harness h;
    h.clusters.bindAfterOpenTries = 0;
    upTo(h, 2);
    h.clusters.afterConfig = [](fk::Clusters &c) {
        c.forwarderAfter = c.serviceLooks + 5;
        c.graceLooks = c.serviceLooks + 2; // the OPEN is accepted, the core closes, then opens again by itself
    };
    h.out.str("");
    REQUIRE_MESSAGE(gn::EXIT_OK == h.run(gn::Phase::CORE_GENESIS), h.out.str());
    CHECK(1 == h.sentOf(gn::wire::T_ORDER_ENTRY_GATE));
    CHECK(0 == h.clusters.gate);

    // it never comes: failed, and the state goes on once it is there, without a second OPEN and without a wipe
    Harness late;
    late.clusters.bindAfterOpenTries = 0;
    upTo(late, 2);
    late.clusters.afterConfig = [](fk::Clusters &c) {
        c.forwarderAfter = -1;
        c.graceLooks = c.serviceLooks + 2;
    };
    late.out.str("");
    CHECK(gn::EXIT_FAILED == late.run(gn::Phase::CORE_GENESIS));
    CHECK(contains(late.out.str(), "core_genesis FAILED: the global gate was opened, but no FORWARDER registered"));
    REQUIRE(NO_MATCHING == late.clusters.gateReasons);
    CHECK(contains(late.statusText(), "state: PREFIX, started, not done (next: configure_risk)"));
    CHECK(contains(late.statusText(), "gate reasons: NO_MATCHING\n"));
    late.clusters.forwarderAfter = 0;
    for (std::size_t i = 3; i < std::size(ORDER); ++i)
    {
        REQUIRE_MESSAGE(gn::EXIT_OK == late.run(ORDER[i]), late.out.str());
    }
    CHECK(gn::EXIT_OK == late.verify());
    CHECK(1 == late.sentOf(gn::wire::T_ORDER_ENTRY_GATE));
}

TEST_CASE("services: activate writes no record and verify passes nothing while one is missing, also inside the 5 s")
{
    for (const bool held : { false, true })
    {
        for (const bool window : { false, true })
        {
            CAPTURE(held);
            CAPTURE(window);
            gn::seams::resetForTest();
            Harness h;
            h.p.gate = held ? gn::GateMode::HELD_FOR_GO_LIVE : gn::GateMode::OPEN_AT_GENESIS;
            upTo(h, 6);
            h.clusters.bridgeAfter = -1;
            h.clusters.graceLooks = window ? 1'000'000 : 0;
            h.out.str("");
            CHECK(gn::EXIT_REFUSED == h.run(gn::Phase::ACTIVATE));
            CHECK(contains(h.out.str(), "ct-genesis: activate refused: no BRIDGE registered with the core within 40 ms"));
            CHECK(h.store.text.empty());
            h.clusters.bridgeAfter = h.clusters.serviceLooks + 3;
            CHECK_MESSAGE(gn::EXIT_OK == h.run(gn::Phase::ACTIVATE), h.out.str());
            CHECK_MESSAGE(gn::EXIT_OK == h.verify(), h.out.str());
            h.clusters.bridgeAfter = -1;
            h.out.str("");
            CHECK(gn::EXIT_FAILED == h.verify());
            CHECK(contains(h.out.str(), "NOT DONE: no BRIDGE registered with the core\n"));
            CHECK(contains(h.out.str(), "state: COMPLETE"));
        }
    }
}

TEST_CASE("services: a held genesis with NO_MATCHING beside GENESIS stays a prefix and goes on")
{
    // both services were stopped between two phases (a resume does that), or an earlier order started them last
    gn::seams::resetForTest();
    HeldHarness h;
    upTo(h, 3);
    h.clusters.forwarderAfter = h.clusters.bridgeAfter = -1;
    h.clusters.matching();
    REQUIRE((0x20u | NO_MATCHING) == h.clusters.gateReasons);
    CHECK(contains(h.statusText(), "state: PREFIX, started, not done (next: configure_risk)"));
    CHECK(contains(h.statusText(), "gate reasons: GENESIS, NO_MATCHING\n"));
    REQUIRE_MESSAGE(gn::EXIT_OK == h.run(gn::Phase::CONFIGURE_RISK), h.out.str());
    REQUIRE_MESSAGE(gn::EXIT_OK == h.run(gn::Phase::FUND), h.out.str());
    REQUIRE_MESSAGE(gn::EXIT_OK == h.run(gn::Phase::VERIFY_FUNDED), h.out.str());
    CHECK(gn::EXIT_REFUSED == h.run(gn::Phase::ACTIVATE));
    h.clusters.forwarderAfter = h.clusters.bridgeAfter = 0;
    REQUIRE_MESSAGE(gn::EXIT_OK == h.run(gn::Phase::ACTIVATE), h.out.str());
    CHECK(0x20u == h.clusters.gateReasons);
    CHECK(gn::EXIT_OK == h.verify());
    CHECK(0 == h.sentOf(gn::wire::T_ORDER_ENTRY_GATE));

    // another reason beside the two is still no held gate, and an OPEN_AT_GENESIS input still cannot open a held one
    h.store.text.clear();
    h.clusters.gateReasons = 0x20u | NO_MATCHING | 0x4u;
    h.clusters.forwarderAfter = -1;
    CHECK(contains(h.statusText(), "state: NOT_A_PREFIX"));
    h.clusters.gateReasons = 0x20u | NO_MATCHING;
    h.p.gate = gn::GateMode::OPEN_AT_GENESIS;
    CHECK(contains(h.statusText(), line("core_genesis", "PARTIAL")));
}

TEST_CASE("services: open_gate waits for both before it sends the OPEN, and once more after a refusal with 50")
{
    gn::seams::resetForTest();
    HeldHarness h;
    heldGenesis(h);
    h.clusters.forwarderAfter = -1;
    h.clusters.matching();
    h.out.str("");
    CHECK(gn::EXIT_REFUSED == h.openGate());
    CHECK(contains(h.out.str(), "ct-genesis: open_gate refused: no FORWARDER registered with the core within 40 ms "
                                "(GENESIS_SERVICES_TIMEOUT_MS)\n"));
    CHECK(0 == h.sentOf(gn::wire::T_ORDER_ENTRY_GATE));

    h.clusters.forwarderAfter = h.clusters.serviceLooks + 3;
    h.out.str("");
    CHECK_MESSAGE(gn::EXIT_OK == h.openGate(), h.out.str());
    CHECK(1 == h.sentOf(gn::wire::T_ORDER_ENTRY_GATE));
    CHECK(contains(h.out.str(), "open_gate: before SUSPENDED (reasons 0x2020), after OPEN (reasons 0x0)\n"));

    // opened, then one was lost: the core opens again by itself, no second OPEN
    h.clusters.forwarderAfter = h.clusters.serviceLooks + 4;
    h.clusters.matching();
    REQUIRE(NO_MATCHING == h.clusters.gateReasons);
    h.out.str("");
    CHECK_MESSAGE(gn::EXIT_OK == h.openGate(), h.out.str());
    CHECK(1 == h.sentOf(gn::wire::T_ORDER_ENTRY_GATE));
    CHECK(contains(h.out.str(), "open_gate: before SUSPENDED (reasons 0x2000), after OPEN (reasons 0x0)\n"));

    // refused with 50 although both were there a moment before
    for (const bool back : { true, false })
    {
        CAPTURE(back);
        gn::seams::resetForTest();
        HeldHarness r;
        heldGenesis(r);
        r.clusters.onOpen = [back](fk::Clusters &c) { c.forwarderAfter = back ? c.serviceLooks + 3 : -1; };
        r.out.str("");
        CHECK((back ? gn::EXIT_OK : gn::EXIT_FAILED) == r.openGate());
        CHECK((back ? 2u : 1u) == r.sentOf(gn::wire::T_ORDER_ENTRY_GATE));
        CHECK(back == contains(r.out.str(), "open_gate: global gate OPEN (ACCEPTED)\n"));
        CHECK(back != contains(r.out.str(), "open_gate: the OPEN was refused: REJECTED reason 50 NO_MATCHING: no FORWARDER registered "));
    }
}

TEST_CASE("services: an OPEN refused with 50, then for another reason, goes on with a new session")
{
    gn::seams::resetForTest();
    Harness h;
    h.clusters.bindAfterOpenTries = 0;
    upTo(h, 2);
    h.clusters.afterConfig = [](fk::Clusters &c) {
        c.forwarderAfter = c.serviceLooks + 4; // the wait closes every session of the tool
        c.refuseOpen = 44;
    };
    h.out.str("");
    CHECK(gn::EXIT_FAILED == h.run(gn::Phase::CORE_GENESIS));
    CHECK(h.clusters.linksClosed > 0);
    CHECK(h.clusters.openTries > 2);
    CHECK(contains(h.out.str(), "was never accepted in " + std::to_string(h.clusters.openTries) + " tries"));
    CHECK(contains(h.out.str(), "last REJECTED reason 44"));
}

TEST_CASE("services: a gate closed for another reason during the wait is not opened over")
{
    constexpr std::uint32_t ADMIN = 1u << 0;
    gn::seams::resetForTest();
    HeldHarness r;
    heldGenesis(r);
    r.clusters.onOpen = [](fk::Clusters &c) {
        c.forwarderAfter = c.serviceLooks + 3;
        c.gateReasons |= ADMIN;
    };
    r.out.str("");
    CHECK(gn::EXIT_REFUSED == r.openGate());
    CHECK(1 == r.sentOf(gn::wire::T_ORDER_ENTRY_GATE));
    CHECK(1 == r.clusters.gate);
    CHECK(0x21u == r.clusters.gateReasons);
    CHECK_MESSAGE(contains(r.out.str(), "and is not sent again: the global gate is SUSPENDED (reasons 0x21: ADMIN, GENESIS)"), r.out.str());

    // core_genesis: during the wait for the services, and between two tries for the bridge's bind
    for (const bool services : { true, false })
    {
        CAPTURE(services);
        Harness h;
        h.clusters.bindAfterOpenTries = services ? 0 : 3;
        upTo(h, 2);
        h.clusters.onOpen = [services](fk::Clusters &c) {
            c.forwarderAfter = services ? c.serviceLooks + 3 : c.forwarderAfter;
            c.gateReasons |= ADMIN;
        };
        h.out.str("");
        CHECK(gn::EXIT_FAILED == h.run(gn::Phase::CORE_GENESIS));
        CHECK(1 == h.sentOf(gn::wire::T_ORDER_ENTRY_GATE));
        CHECK(1 == h.clusters.gate);
        CHECK_MESSAGE(contains(h.out.str(), "and is not sent again: the global gate is SUSPENDED (reasons 0x21: ADMIN, GENESIS)"), h.out.str());
    }
}
