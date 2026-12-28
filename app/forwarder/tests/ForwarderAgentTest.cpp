// ForwarderAgent<ClusterClient<FakeTransport>, ClusterClient<FakeTransport>> with a
// manual clock. Every frame the agent sees is a real money-schema v15 / order-schema v15 encoding; every frame
// it offers is decoded back.
#include "doctest/doctest.h"

#include <algorithm>
#include <cstring>
#include <utility>
#include <vector>

#include "AgentRig.h"
#include "MetricsRender.h"

#include "cluster_tools/adapters/sbe/ForwarderCodec.h"
#include "cluster_tools/domain/forwarder/DispatchRules.h"

#include "golden/golden_frames.inc"

using cluster_tools::domain::MONEY_WIRE_LOWEST;
using cluster_tools::domain::ORDER_WIRE_LOWEST;

using namespace cluster_tools::app::forwarder;
using namespace cluster_tools::app::forwarder::test;
namespace fd = cluster_tools::domain::forwarder;
namespace codec = cluster_tools::sbe_adapter::forwarder_codec;
namespace client = cluster_tools::client;

namespace {

std::int64_t commandIdHighOf(const Bytes &payload)
{
    std::int64_t v;
    std::memcpy(&v, payload.data() + 8, 8);
    return v;
}

struct ReleaseFrame
{
    std::int64_t releaseSeq = 0;
    std::uint16_t count = 0;
    std::vector<fd::ReleaseEntry> entries;
};

ReleaseFrame decodeRelease(const Bytes &payload)
{
    ReleaseFrame f;
    std::memcpy(&f.releaseSeq, payload.data() + 8, 8);
    std::memcpy(&f.count, payload.data() + 18, 2);
    for (std::uint16_t i = 0; i < f.count; i++)
    {
        fd::ReleaseEntry e;
        const std::uint8_t *p = payload.data() + 20 + 17 * i;
        std::memcpy(&e.commandIdHigh, p, 8);
        std::memcpy(&e.idLowFloor, p + 8, 8);
        e.scope = p[16];
        f.entries.push_back(e);
    }
    return f;
}

Bytes encoded(const fd::DurableCommand &c)
{
    Bytes out(codec::DURABLE_COMMAND_FRAME_LENGTH);
    REQUIRE(codec::encodeDurableCommand(out.data(), out.size(), c, ORDER_WIRE_LOWEST) == out.size());
    return out;
}

std::vector<Offered> ofTemplate(const std::vector<Offered> &offers, std::uint16_t templateId)
{
    std::vector<Offered> out;
    std::copy_if(offers.begin(), offers.end(), std::back_inserter(out),
        [templateId](const Offered &o) { return o.templateId == templateId; });
    return out;
}

struct FakePublicationRef
{
    client::test::FakePublication *p;
};

FakePublicationRef mePublication(Rig &r, const std::string &endpoint = "10.0.1.1:9102")
{
    const client::PublicationId id = r.meT.publicationTo(endpoint);
    REQUIRE(id != client::NO_PUBLICATION);
    return FakePublicationRef{ &r.meT.publications[static_cast<std::size_t>(id)] };
}
FakePublicationRef corePublication(Rig &r, const std::string &endpoint = "10.0.0.1:9002")
{
    const client::PublicationId id = r.coreT.publicationTo(endpoint);
    REQUIRE(id != client::NO_PUBLICATION);
    return FakePublicationRef{ &r.coreT.publications[static_cast<std::size_t>(id)] };
}
}

TEST_CASE("ForwarderAgentTest.noRegistrationBeforeMeEpoch")
{
    Rig r;
    r.cycles(50);
    REQUIRE(r.core.isConnected());
    REQUIRE(r.me.isConnected());
    for (int i = 0; i < 3; i++)
    {
        r.me_(heartbeat(0)); // the ME is not FRESH yet
        r.runFor(SECOND);
    }
    CHECK(r.coreOffers(80).empty());
    CHECK(r.agent.meLink() == MeLink::UNVERIFIED);
    r.me_(heartbeat(EPOCH));
    r.cycles(5);
    const auto registers = r.coreOffers(80);
    REQUIRE(registers.size() == 1);
    CHECK(decode80(registers[0].payload).sourceEpoch == EPOCH);
    CHECK(registers[0].payload == JAVA_REGISTER_SESSION_EPOCH); // byte-equal to the core's own encoder
    CHECK(r.coreOffers(65).empty());                            // nothing before the AdminAck
    r.core_(adminAck(decode80(registers[0].payload).correlationId, money::AdminResult::ACCEPTED));
    r.core_(admission(0, 0, 0));
    r.cycles(5);
    const auto requests = r.coreOffers(65);
    REQUIRE(requests.size() == 1);
    const Request65 probe = decode65(requests[0].payload);
    CHECK(probe.max == 0); // the head probe first
    r.core_(pendingEnd(probe.correlationId, 0, 0));
    r.cycles(3);
    const Request65 page = r.last65();
    CHECK(page.from == 0);
    CHECK(page.max == 4096);
    CHECK(page.correlationId != probe.correlationId);
}

TEST_CASE("ForwarderAgentTest.keepaliveBothClustersEverySecond")
{
    Rig r;
    r.bringUp();
    const std::uint64_t core0 = r.core.counters().keepAlivesSent;
    const std::uint64_t me0 = r.me.counters().keepAlivesSent;
    const std::uint64_t opened0 = r.core.counters().sessionsOpened + r.me.counters().sessionsOpened;
    // scripted back-pressure on both ingress publications: retried 10 ms later, none missed
    corePublication(r).p->scriptedResults = { -2, -2, -2 };
    mePublication(r).p->scriptedResults = { -2, -2 };
    r.runFor(30 * SECOND);
    const std::uint64_t coreSent = r.core.counters().keepAlivesSent - core0;
    const std::uint64_t meSent = r.me.counters().keepAlivesSent - me0;
    MESSAGE("keepalives in 30 s: core " << coreSent << ", ME " << meSent);
    CHECK(coreSent >= 29);
    CHECK(coreSent <= 31);
    CHECK(meSent >= 29);
    CHECK(meSent <= 31);
    CHECK(r.core.counters().keepAliveFailures >= 3);
    CHECK(r.core.counters().sessionsOpened + r.me.counters().sessionsOpened == opened0); // no reconnect
}

TEST_CASE("ForwarderAgentTest.coreNewLeaderReRegistersAndResyncsFromZero")
{
    Rig r;
    r.bringUp();
    mePublication(r).p->scriptedResults.assign(100'000, -2); // the ME holds everything back
    r.core_(batchFrame({ create(1, 101), create(2, 102), create(3, 103) }));
    r.cycles(5);
    REQUIRE(r.agent.ring().depth() == 3);
    r.coreT.pushNewLeader(r.coreSession, 4, 1, CORE_ENDPOINTS, 901);
    r.coreTerm = 4;
    r.cycles(10);
    CHECK(r.agent.coreLink() == CoreLink::UNREGISTERED);
    const auto registers = r.coreOffers(80);
    REQUIRE(registers.size() == 2);
    CHECK(registers[1].term == 4); // the new term is stamped
    r.core_(adminAck(decode80(registers[1].payload).correlationId, money::AdminResult::DUPLICATE));
    r.core_(admission(0, 0, 0));
    r.cycles(5);
    CHECK(r.agent.coreLink() == CoreLink::REGISTERED);
    CHECK(r.agent.ring().depth() == 0); // RESYNC(0) cleared the ring
    CHECK(r.agent.resync().counters().ringClearedEntries == 3);
    CHECK(r.agent.resync().counters().resyncs[1] == 2); // T1 again
    const Request65 probe = r.last65();
    CHECK(probe.max == 0);
    r.core_(pendingEnd(probe.correlationId, 0, 3));
    r.cycles(3);
    const Request65 page = r.last65();
    CHECK(page.from == 0);
    CHECK(page.max == 4096);
}

TEST_CASE("ForwarderAgentTest.staleTermFrameAfterNewLeaderIsDropped")
{
    Rig r;
    r.bringUp();
    r.coreT.pushNewLeader(r.coreSession, 4, 1, CORE_ENDPOINTS, 901);
    r.coreTerm = 4;
    r.cycles(10);
    const auto registers = r.coreOffers(80);
    REQUIRE(registers.size() == 2);
    r.core_(adminAck(decode80(registers[1].payload).correlationId, money::AdminResult::DUPLICATE));
    r.core_(admission(0, 0, 0));
    r.cycles(5);
    const Request65 probe = r.last65();
    r.core_(pendingEnd(probe.correlationId, 0, 3));
    r.cycles(3);
    const Request65 page = r.last65();
    // the new leader's reply [1, 3] with a deposed leader's (term 3) live entry 2 between its entries
    r.core_(dispatchFrame(create(1, 101)), 4);
    r.core_(dispatchFrame(create(2, 102)), 3);
    r.core_(dispatchFrame(create(3, 103)), 4);
    r.core_(pendingEnd(page.correlationId, 2, 3), 4);
    r.cycles(5);
    CHECK(r.agent.counters().coreStaleTerm == 1);
    const auto commands = ofTemplate(r.meOffers(), 9);
    std::vector<std::int64_t> ids;
    for (const Offered &o : commands)
    {
        ids.push_back(commandIdHighOf(o.payload));
    }
    CHECK(ids == std::vector<std::int64_t>{ 101, 103 }); // without rule S the block is [2, 3]: 101 never sent
    CHECK(r.agent.resync().mode() == fd::Mode::LIVE);
}

TEST_CASE("ForwarderAgentTest.meNewLeaderResyncsFromZero")
{
    Rig r;
    r.bringUp();
    r.core_(batchFrame({ create(1, 101), create(2, 102) }));
    r.cycles(5);
    REQUIRE(ofTemplate(r.meOffers(), 9).size() == 2);
    CHECK(r.agent.resync().counters().resyncs[2] == 0);
    r.meT.pushNewLeader(r.meSession, 8, 1, ME_ENDPOINTS, 951);
    r.meTerm = 8;
    r.cycles(5);
    CHECK(r.agent.resync().counters().resyncs[2] == 1); // T2
    CHECK(r.agent.resync().mode() == fd::Mode::RESYNCING);
    const Request65 page = r.last65();
    CHECK(page.from == 0);
    // both commands may have been truncated by the ME election: the reply re-sends them, to the new leader
    r.core_(batchFrame({ create(1, 101), create(2, 102) }));
    r.core_(pendingEnd(page.correlationId, 2, 2));
    r.cycles(5);
    const auto onNewLeader = mePublication(r, "10.0.1.2:9102");
    std::vector<std::int64_t> ids;
    for (const Bytes &frame : onNewLeader.p->offered)
    {
        std::uint16_t smh;
        std::memcpy(&smh, frame.data() + 2, 2);
        if (smh == cc::SessionMessageHeader::sbeTemplateId() && 9 == frame[32 + 2])
        {
            ids.push_back(commandIdHighOf(Bytes(frame.begin() + 32, frame.end())));
        }
    }
    CHECK(ids == std::vector<std::int64_t>{ 101, 102 });
}

TEST_CASE("ForwarderAgentTest.lost108IsReissued")
{
    Rig r;
    r.bringUp();
    r.agent.requestResync(); // T4
    r.cycles(2);
    const Request65 first = r.last65();
    r.runFor(5 * SECOND + 10 * MS); // no core frame at all
    const Request65 again = r.last65();
    CHECK(again.correlationId != first.correlationId);
    CHECK(again.from == first.from);
    CHECK(r.agent.resync().counters().timeouts == 1);
    r.core_(pendingEnd(first.correlationId, 0, 0)); // the late old 108
    r.cycles(3);
    CHECK(r.agent.resync().mode() == fd::Mode::RESYNCING);
    CHECK(r.agent.resync().counters().staleEnds == 1);
    r.core_(pendingEnd(again.correlationId, 0, 0));
    r.cycles(3);
    CHECK(r.agent.resync().mode() == fd::Mode::LIVE);

    // a 108 delayed 8 s while other core frames keep arriving (egress back-pressure) is not re-issued
    r.agent.requestResync();
    r.cycles(2);
    const Request65 slow = r.last65();
    for (int i = 0; i < 8; i++)
    {
        r.core_(admission(5, 1, 1)); // a per-market state: a core frame, not a trigger
        r.runFor(SECOND);
    }
    CHECK(r.last65().correlationId == slow.correlationId);
    CHECK(r.agent.resync().counters().timeouts == 1);
    r.core_(pendingEnd(slow.correlationId, 0, 0));
    r.cycles(3);
    CHECK(r.agent.resync().mode() == fd::Mode::LIVE);
}

TEST_CASE("ForwarderAgentTest.meBackPressureNeverRetriesInPlace")
{
    Rig r;
    r.bringUp();
    auto pub = mePublication(r);
    pub.p->scriptedResults.assign(1000, -2);
    r.core_(batchFrame({ create(1, 101), create(2, 102), create(3, 103) }));
    r.cycles(2);
    for (int i = 0; i < 20; i++)
    {
        const int offers0 = r.meT.offerCalls;
        const int polls0 = r.coreT.pollCalls;
        r.cycle();
        const int attempts = r.meT.offerCalls - offers0;
        CHECK(attempts <= 2); // one drain attempt (+ at most one keepalive retry)
        CHECK(r.coreT.pollCalls - polls0 == 1); // core egress keeps being polled every cycle
    }
    CHECK(r.agent.ring().depth() == 3); // nothing popped
    CHECK(r.agent.counters().meBackPressure >= 20);
    pub.p->scriptedResults.clear();
    r.cycles(3);
    CHECK(r.agent.ring().depth() == 0);
    CHECK(ofTemplate(r.meOffers(), 9).size() == 3);
}

TEST_CASE("ForwarderAgentTest.invalidDispatchReachesTheMe")
{
    Rig r;
    r.bringUp();
    Dispatch valid = create(1, 101);
    Dispatch amend; // class I: B5 (expectedOldRemaining 0 on an AMEND)
    amend.dispatchSeq = 2;
    amend.commandIdHigh = 102;
    amend.commandIdLow = (3 << 2) | 2;
    amend.kind = 2;
    amend.userId = 7;
    amend.omsOrderId = 102;
    amend.oldOrderId = 555;
    amend.marketId = 3;
    amend.price = 10;
    amend.quantity = 2;
    Dispatch carrier; // class C: the GoldenMoney E2E CREATE with userId 0 (R2)
    carrier.dispatchSeq = 3;
    carrier.commandIdHigh = 1001;
    carrier.commandIdLow = (3 << 2) | 0;
    carrier.kind = 0;
    carrier.userId = 0;
    carrier.omsOrderId = 1001;
    carrier.marketId = 7;
    carrier.side = 1;
    carrier.price = 700'000'001;
    carrier.quantity = 800'000'001;
    carrier.budget = 900'000'001;
    carrier.timeInForce = 1;
    carrier.executeBeforeUs = 1'700'000'010'000'001;
    Dispatch cancel = create(4, 104);
    cancel.kind = 1;
    cancel.commandIdLow = (1 << 2) | 1;
    cancel.oldOrderId = 9;
    r.core_(batchFrame({ valid, amend, carrier, cancel }));
    r.cycles(5);
    const auto commands = ofTemplate(r.meOffers(), 9);
    REQUIRE(commands.size() == 4); // every entry, in seq order
    CHECK(commandIdHighOf(commands[0].payload) == 101);
    CHECK(commands[1].payload == encoded(fd::verbatimCommand(amend))); // class I verbatim
    CHECK(commands[2].payload == JAVA_DURABLE_ORDER_COMMAND_V12_CARRIER); // class C as the carrier
    CHECK(commandIdHighOf(commands[3].payload) == 104);
    CHECK(r.agent.counters().invalid.byClass(fd::DispatchClass::ME_INVALID) == 1);
    CHECK(r.agent.counters().invalid.byClass(fd::DispatchClass::CARRIER) == 1);
    CHECK(r.agent.counters().invalid.counts[2][static_cast<unsigned>(fd::RuleId::B5)][static_cast<unsigned>(fd::DispatchClass::ME_INVALID)] == 1);
    CHECK(r.agent.counters().invalid.counts[0][static_cast<unsigned>(fd::RuleId::R2)][static_cast<unsigned>(fd::DispatchClass::CARRIER)] == 1);
}

TEST_CASE("ForwarderAgentTest.releaseIdValidationPerKind")
{
    Rig r;
    r.bringUp();
    std::vector<Dispatch> entries;
    entries.push_back(releaseOf(1, 201));
    Dispatch scope2 = releaseOf(2, 202);
    scope2.releaseScope = 2;
    entries.push_back(scope2);
    Dispatch price = releaseOf(3, 203);
    price.price = 5;
    entries.push_back(price);
    Dispatch user = releaseOf(4, 204);
    user.userId = 9;
    entries.push_back(user);
    Dispatch oms = releaseOf(5, 205, 1);
    oms.omsOrderId = 7;
    entries.push_back(oms);
    entries.push_back(releaseOf(6, 206));
    r.core_(batchFrame(entries));
    r.cycles(5);
    const auto frames = ofTemplate(r.meOffers(), 10);
    REQUIRE(frames.size() == 3);
    const ReleaseFrame f1 = decodeRelease(frames[0].payload);
    const ReleaseFrame f2 = decodeRelease(frames[1].payload);
    const ReleaseFrame f3 = decodeRelease(frames[2].payload);
    CHECK(f1.count == 1);
    CHECK(f1.releaseSeq == 1);
    CHECK(f2.count == 1); // RX alone: the ME decode-drops only this frame
    CHECK(f2.releaseSeq == 2);
    CHECK(f2.entries[0].scope == 2);
    CHECK(f3.count == 4); // RA entries travel as normal releases, payload absent from the wire
    CHECK(f3.releaseSeq == 3);
    CHECK(f3.entries[0] == fd::ReleaseEntry{ 203, (2 << 2) | 1, 0 });
    CHECK(f3.entries[2] == fd::ReleaseEntry{ 205, (2 << 2) | 3, 1 });
    CHECK(frames[2].payload.size() == codec::releaseFrameLength(4));
    CHECK(r.agent.counters().invalid.byClass(fd::DispatchClass::RELEASE_REFUSED) == 1);
    CHECK(r.agent.counters().invalid.byClass(fd::DispatchClass::RELEASE_ANOMALY) == 3);
}

TEST_CASE("ForwarderAgentTest.headProbeAtRegistrationAndEveryTenSecondsInLive")
{
    Rig r;
    r.bringUp(5); // goLive checked the C3-entry probe (maxEntries 0)
    const std::size_t before = r.coreOffers(65).size();
    r.runFor(9 * SECOND);
    CHECK(r.coreOffers(65).size() == before);
    r.runFor(SECOND + 10 * MS);
    REQUIRE(r.coreOffers(65).size() == before + 1);
    const Request65 probe = r.last65();
    CHECK(probe.max == 0);
    CHECK(probe.from == 5);
    r.core_(pendingEnd(probe.correlationId, 0, 5));
    r.cycles(3);
    CHECK(r.agent.resync().counters().headProbeCovered == 1);
    CHECK(r.agent.ready() == false); // no ME frame for 10 s: me_egress_stale
    r.me_(heartbeat(EPOCH));
    r.cycles(2);
    CHECK(r.agent.ready());
    r.runFor(10 * SECOND + 10 * MS);
    REQUIRE(r.coreOffers(65).size() == before + 2);
}

TEST_CASE("ForwarderAgentTest.headBehindCursorResyncs")
{
    Rig r;
    r.bringUp(5);
    r.runFor(10 * SECOND + 10 * MS);
    const Request65 probe = r.last65();
    REQUIRE(probe.max == 0);
    r.core_(pendingEnd(probe.correlationId, 0, 7)); // two broadcasts this session never saw
    r.cycles(3);
    CHECK(r.agent.resync().counters().headProbeBehind == 1);
    CHECK(r.agent.resync().counters().resyncs[7] == 1);
    const Request65 page = r.last65();
    CHECK(page.max == 4096);
    CHECK(page.from == 5);
}

TEST_CASE("ForwarderAgentTest.preS8CoreProbeExits78")
{
    Rig r;
    r.connectBoth();
    r.acceptRegistration();
    const Request65 probe = r.last65();
    r.core_(batchFrame({ create(1, 101), create(2, 102), create(3, 103) }));
    r.core_(pendingEnd(probe.correlationId, 3, 3)); // a core without the head probe answers maxEntries 0 with a page
    r.cycles(3);
    CHECK(r.agent.stopped());
    CHECK(r.agent.stopReason().exitCode == 78);
    CHECK(std::string(r.agent.stopReason().code) == "F15_PRE_S8_CORE");
}

TEST_CASE("ForwarderAgentTest.admissionChangeResyncsAndOriginNeverResyncs")
{
    Rig r;
    r.connectBoth();
    r.acceptRegistration(1, (1u << 0) | (1u << 4)); // ORIGIN: SUSPENDED, ADMIN + ME_CAPACITY
    r.goLive();
    CHECK(r.agent.resync().counters().resyncs[3] == 0); // the ORIGIN only reset the baseline
    r.core_(admission(3, 1, 1u << 4)); // a per-market state: not a trigger
    r.core_(admission(3, 1, (1u << 0) | (1u << 12))); // an added market waits for its book (BOOK_PENDING): the same
    r.cycles(3);
    CHECK(r.agent.resync().counters().resyncs[3] == 0);
    r.core_(admission(0, 1, 1u << 0)); // BROADCAST: ME_CAPACITY (bit 4) cleared
    r.cycles(3);
    CHECK(r.agent.resync().counters().resyncs[3] == 1);
    CHECK(r.agent.resync().mode() == fd::Mode::RESYNCING);
    CHECK(r.last65().from == 0);
    r.core_(admission(0, 1, 1u << 0)); // equal: nothing
    r.cycles(3);
    CHECK(r.agent.resync().counters().resyncs[3] == 1);
    // a start check opens, then turns into CORE_BEHIND: a changed gate each time, never read as OPEN
    r.core_(admission(0, 1, (1u << 0) | (1u << 9)));
    r.cycles(3);
    CHECK(r.agent.resync().counters().resyncs[3] == 2);
    r.core_(admission(0, 1, (1u << 0) | (1u << 10) | (1u << 11)));
    r.cycles(3);
    CHECK(r.agent.resync().counters().resyncs[3] == 3);
    CHECK_FALSE(r.agent.stopReason().set());
}

TEST_CASE("ForwarderAgentTest.aPausedCoreStillHandsItsAcceptedCommandsToTheMe")
{
    // the frames of a paused core, from its own Java encoder: the gate change asks from 0, the answer goes to the ME
    Rig r;
    r.bringUp();
    r.core_(JAVA_EXCHANGE_HOLD_STATE_HELD);
    r.core_(JAVA_ADMISSION_STATE_EXCHANGE_HELD);
    r.cycles(3);
    CHECK_FALSE(r.agent.stopped());
    CHECK(r.agent.resync().counters().resyncs[3] == 1);
    const Request65 page = r.last65();
    CHECK(page.from == 0);
    r.core_(batchFrame({ create(1, 101), create(2, 102) }));
    r.core_(pendingEnd(page.correlationId, 2, 2));
    r.cycles(5);
    CHECK(r.agent.resync().mode() == fd::Mode::LIVE);
    CHECK(ofTemplate(r.meOffers(), 9).size() == 2);
    // closed for good: nothing is pending any more, the process stays ready and sends nothing
    r.core_(JAVA_EXCHANGE_HOLD_STATE_SEALED);
    r.core_(JAVA_ADMISSION_STATE_EXCHANGE_SEALED);
    r.cycles(3);
    CHECK(r.agent.resync().counters().resyncs[3] == 2);
    r.core_(pendingEnd(r.last65().correlationId, 0, 2));
    r.cycles(5);
    CHECK_FALSE(r.agent.stopped());
    CHECK(r.agent.resync().mode() == fd::Mode::LIVE);
    CHECK(ofTemplate(r.meOffers(), 9).size() == 2);
}

TEST_CASE("ForwarderAgentTest.cancelsOnlyAndALaterGateReasonAreChangesOfTheGate")
{
    Rig r;
    r.bringUp();
    r.core_(JAVA_ADMISSION_STATE_CANCELS_ONLY);
    r.cycles(3);
    CHECK(r.agent.resync().counters().resyncs[3] == 1);
    // the core kept the create back; it hands it out once the gate opens
    r.core_(pendingEnd(r.last65().correlationId, 0, 1));
    r.cycles(3);
    r.core_(admission(0, 0, 0));
    r.cycles(3);
    CHECK(r.agent.resync().counters().resyncs[3] == 2);
    const Request65 page = r.last65();
    CHECK(page.from == 0);
    r.core_(batchFrame({ create(1, 101) }));
    r.core_(pendingEnd(page.correlationId, 1, 1));
    r.cycles(5);
    CHECK(ofTemplate(r.meOffers(), 9).size() == 1);
    CHECK(r.agent.resync().mode() == fd::Mode::LIVE);
    r.core_(admission(0, 1, 1u << 30)); // a reason of a later core
    r.cycles(3);
    CHECK(r.agent.resync().counters().resyncs[3] == 3);
    CHECK_FALSE(r.agent.stopped());
}

TEST_CASE("ForwarderAgentTest.aRefusedPendingQuestionIsNamedAndAskedAgain")
{
    for (const auto &[reason, text] : { std::pair<std::uint8_t, const char *>{ 52, "(reason 52 EXCHANGE_HELD)" },
             std::pair<std::uint8_t, const char *>{ 200, "(reason 200 unknown 200)" } })
    {
        CAPTURE(text);
        Rig r;
        r.connectBoth();
        r.acceptRegistration();
        const Request65 probe = r.last65();
        Bytes refusal = orderReject(probe.correlationId, 65, money::CoreRejectReason::INVALID);
        refusal[8 + money::OrderReject::reasonEncodingOffset()] = reason;
        r.core_(refusal);
        r.cycles(3);
        CHECK_FALSE(r.agent.stopped());
        int named = 0;
        r.log.drain([&](const LogRecord &line) { named += nullptr != std::strstr(line.text, text) ? 1 : 0; });
        CHECK(named == 1);
        r.runFor(5 * SECOND + 10 * MS);
        CHECK(r.last65().correlationId != probe.correlationId);
        CHECK(r.meOffers().empty());
    }
}

TEST_CASE("ForwarderAgentTest.releaseRunGroupedAt48")
{
    Rig r;
    r.bringUp();
    std::vector<Dispatch> entries;
    for (std::int64_t s = 1; s <= 64; s++)
    {
        entries.push_back(releaseOf(s, 300 + s, static_cast<std::uint8_t>(s % 2)));
    }
    r.core_(batchFrame(entries));
    r.cycles(5);
    const auto frames = ofTemplate(r.meOffers(), 10);
    REQUIRE(frames.size() == 2);
    const ReleaseFrame a = decodeRelease(frames[0].payload);
    const ReleaseFrame b = decodeRelease(frames[1].payload);
    CHECK(a.count == 48);
    CHECK(a.releaseSeq == 1);
    CHECK(b.count == 16);
    CHECK(b.releaseSeq == 49);
    CHECK(frames[0].payload.size() == 836);
    CHECK(r.agent.counters().releaseEntriesSent == 64);
    CHECK(r.agent.counters().sentTemplate10 == 2);
}

TEST_CASE("ForwarderAgentTest.sessionLimitErrorRetries")
{
    Rig r;
    r.autoAnswerCore = false;
    r.cycles(30);
    std::int64_t corr = r.coreT.lastConnectCorrelation();
    REQUIRE(corr > 0);
    r.coreT.pushSessionEvent(corr, 0, 0, 0, cc::EventCode::ERROR, "concurrent session limit", CORE_IMAGE);
    r.cycles(5);
    CHECK_FALSE(r.agent.stopped());
    CHECK(r.agent.counters().connectClusterErrors[0] == 1);
    CHECK(r.agent.coreLink() == CoreLink::DOWN);
    r.runFor(900 * MS);
    CHECK(r.coreT.lastConnectCorrelation() == corr); // the backoff (1 s) holds
    r.runFor(200 * MS);
    const std::int64_t retry = r.coreT.lastConnectCorrelation();
    CHECK(retry != corr);
    r.autoAnswerCore = true;
    r.cycles(10);
    CHECK(r.core.isConnected());

    Rig v;
    v.autoAnswerCore = false;
    v.cycles(30);
    corr = v.coreT.lastConnectCorrelation();
    v.coreT.pushSessionEvent(corr, 0, 0, 0, cc::EventCode::ERROR, "invalid client version 0.2.0 local=1.0.0", CORE_IMAGE);
    v.cycles(5);
    CHECK(v.agent.stopped());
    CHECK(v.agent.stopReason().exitCode == 78);
    CHECK(std::string(v.agent.stopReason().code) == "F6_VERSION");
}

TEST_CASE("ForwarderAgentTest.exitSeams")
{
    SUBCASE("AdminAck REJECTED observed: 78")
    {
        Rig r;
        r.connectBoth();
        r.cycles(5);
        const auto registers = r.coreOffers(80);
        REQUIRE(!registers.empty());
        r.core_(adminAck(decode80(registers.back().payload).correlationId, money::AdminResult::REJECTED, 15));
        r.cycles(3);
        CHECK(r.agent.stopReason().exitCode == 78);
        CHECK(std::string(r.agent.stopReason().code) == "F7_REJECTED");
    }
    SUBCASE("REJECTED inferred (3 cluster closes while pending): 75")
    {
        Rig r;
        r.connectBoth();
        for (int i = 0; i < 3 && !r.agent.stopped(); i++)
        {
            r.cycles(5);
            REQUIRE(r.core.isConnected());
            REQUIRE(r.agent.registrar() != nullptr);
            REQUIRE(r.agent.registrar()->state() == client::RegistrationState::PENDING);
            r.coreT.pushSessionEvent(0, r.coreSession, r.coreTerm, 0, cc::EventCode::CLOSED, "closed", CORE_IMAGE);
            r.runFor(9 * SECOND); // backoff 1, 2, 4 s, then the next session
        }
        CHECK(r.agent.stopped());
        CHECK(r.agent.stopReason().exitCode == 75);
        CHECK(std::string(r.agent.stopReason().code) == "F7B_INFERRED");
    }
    SUBCASE("ME epoch change in M3: 78")
    {
        Rig r;
        r.bringUp();
        r.me_(heartbeat(EPOCH + 1));
        r.cycles(3);
        CHECK(r.agent.stopReason().exitCode == 78);
        CHECK(std::string(r.agent.stopReason().code) == "F8_EPOCH");
    }
    SUBCASE("ME epoch 0 in M3: 78")
    {
        Rig r;
        r.bringUp();
        r.me_(heartbeat(0));
        r.cycles(3);
        CHECK(r.agent.stopReason().exitCode == 78);
        CHECK(std::string(r.agent.stopReason().code) == "F8_EPOCH_ZERO");
    }
    SUBCASE("money version 6 frame: 78")
    {
        Rig r;
        r.bringUp();
        r.core_(dispatchFrame(create(1, 101), 6));
        r.cycles(3);
        CHECK(r.agent.stopReason().exitCode == 78);
        CHECK(std::string(r.agent.stopReason().code) == "F9_MONEY_VERSION");
        CHECK(r.meOffers().empty());
    }
    SUBCASE("a frame of the previous money version (MONEY_VERSION - 1): 78")
    {
        Rig r;
        r.bringUp();
        r.core_(dispatchFrame(create(1, 101), static_cast<std::uint16_t>(codec::MONEY_VERSION - 1)));
        r.cycles(3);
        CHECK(r.agent.stopReason().exitCode == 78);
        CHECK(std::string(r.agent.stopReason().code) == "F9_MONEY_VERSION");
        CHECK(r.meOffers().empty());
    }
    SUBCASE("a frame of the next money version (MONEY_VERSION + 1): 78")
    {
        Rig r;
        r.bringUp();
        r.core_(dispatchFrame(create(1, 101), static_cast<std::uint16_t>(codec::MONEY_VERSION + 1)));
        r.cycles(3);
        CHECK(r.agent.stopReason().exitCode == 78);
        CHECK(std::string(r.agent.stopReason().code) == "F9_MONEY_VERSION");
        CHECK(r.meOffers().empty());
    }
    SUBCASE("ME frame of the previous order version (MATCH_VERSION - 1): 78")
    {
        Rig r;
        r.bringUp();
        r.me_(heartbeat(EPOCH, static_cast<std::uint16_t>(codec::MATCH_VERSION - 1)));
        r.cycles(3);
        CHECK(r.agent.stopReason().exitCode == 78);
        CHECK(std::string(r.agent.stopReason().code) == "F9_ME_VERSION");
    }
    SUBCASE("ME frame of the next order version (MATCH_VERSION + 1): 78")
    {
        Rig r;
        r.bringUp();
        r.me_(heartbeat(EPOCH, static_cast<std::uint16_t>(codec::MATCH_VERSION + 1)));
        r.cycles(3);
        CHECK(r.agent.stopReason().exitCode == 78);
        CHECK(std::string(r.agent.stopReason().code) == "F9_ME_VERSION");
    }
    SUBCASE("OrderReject INVALID for 65: 70")
    {
        Rig r;
        r.bringUp();
        r.core_(orderReject(r.last65().correlationId, 65, money::CoreRejectReason::INVALID));
        r.cycles(3);
        CHECK(r.agent.stopReason().exitCode == 70);
        CHECK(std::string(r.agent.stopReason().code) == "F4_INVALID_65");
    }
    SUBCASE("OrderReject UNREGISTERED_SESSION for 65: re-registration, no stop")
    {
        Rig r;
        r.bringUp();
        r.core_(orderReject(r.last65().correlationId, 65, money::CoreRejectReason::UNREGISTERED_SESSION));
        r.cycles(5);
        CHECK_FALSE(r.agent.stopped());
        CHECK(r.agent.coreLink() == CoreLink::UNREGISTERED);
        CHECK(r.agent.counters().registrationLost == 1);
        const auto registers = r.coreOffers(80);
        REQUIRE(registers.size() == 2);
        CHECK(decode80(registers[1].payload).correlationId != decode80(registers[0].payload).correlationId);
        r.core_(adminAck(decode80(registers[1].payload).correlationId, money::AdminResult::DUPLICATE));
        r.core_(admission(0, 0, 0));
        r.cycles(5);
        CHECK(r.agent.coreLink() == CoreLink::REGISTERED);
        CHECK(r.agent.resync().counters().resyncs[1] == 2);
    }
}

TEST_CASE("ForwarderAgentTest.meEpochWaitReconnects")
{
    Rig r;
    r.cycles(50);
    REQUIRE(r.me.isConnected());
    const std::uint64_t opened = r.me.counters().sessionsOpened;
    r.runFor(5 * SECOND + 10 * MS); // no heartbeat: a busy ME without the epoch hello
    r.cycles(20);
    CHECK(r.agent.counters().meEpochReconnects == 1);
    CHECK(r.me.counters().sessionsOpened == opened + 1);
    CHECK(r.agent.meLink() == MeLink::UNVERIFIED);
    CHECK(r.coreOffers(80).empty());
}

TEST_CASE("ForwarderAgentTest.sigtermClosesBothSessionsPolitely")
{
    Rig r;
    r.bringUp();
    r.agent.requestStop();
    r.cycle();
    CHECK(r.agent.stopped());
    CHECK(r.agent.stopReason().exitCode == 0);
    CHECK(countFrames(r.coreT, cc::SessionCloseRequest::sbeTemplateId()) == 1);
    CHECK(countFrames(r.meT, cc::SessionCloseRequest::sbeTemplateId()) == 1);
    r.cycles(5); // nothing after the stop
    CHECK(countFrames(r.coreT, cc::SessionCloseRequest::sbeTemplateId()) == 1);
}

TEST_CASE("ForwarderAgentTest.helloInTheSameBatchAsTheOkBinds")
{
    // (the reviewer's probe, inverted): the hello is already in the image behind the ME SessionEvent
    // OK, so the poll of the iteration that applies the OK delivers it. The session starts before that poll: it binds,
    // no epoch-wait reconnect, RegisterSession goes out.
    Rig r;
    r.autoAnswerMe = false;
    r.cycles(50);
    REQUIRE(r.core.isConnected());
    const std::int64_t m = r.meT.lastConnectCorrelation();
    REQUIRE(m > 0);
    r.meT.pushSessionEvent(m, ++r.meSession, r.meTerm, 0, cc::EventCode::OK, "", ME_IMAGE);
    r.me_(heartbeat(EPOCH));
    r.cycle();
    CHECK(r.agent.meLink() == MeLink::BOUND);
    CHECK(r.agent.epochBinder().bound());
    r.runFor(6 * SECOND);
    CHECK(r.agent.counters().meEpochReconnects == 0);
    CHECK_FALSE(r.coreOffers(80).empty());
}

TEST_CASE("ForwarderAgentTest.dispatchSeqBelowOneRefusesTheWholeFrame")
{
    // A 105 with one entry of dispatchSeq 0 between valid ones is a malformed frame: nothing of it is
    // sent (no partial send, no carrier), it is counted, and T6 re-asks the core; a 104 with seq -1 likewise.
    Rig r;
    r.bringUp();
    r.core_(batchFrame({ create(1, 101), create(0, 102), create(2, 103) }));
    r.cycles(5);
    CHECK(ofTemplate(r.meOffers(), 9).empty());
    CHECK(r.agent.counters().dispatchSeqBelowOne == 1);
    CHECK(r.agent.resync().counters().resyncs[6] == 1);
    CHECK(r.agent.resync().mode() == fd::Mode::RESYNCING);
    const Request65 page = r.last65();
    CHECK(page.from == 0);
    r.core_(batchFrame({ create(1, 101), create(2, 103) }));
    r.core_(pendingEnd(page.correlationId, 2, 2));
    r.cycles(5);
    CHECK(ofTemplate(r.meOffers(), 9).size() == 2);
    r.core_(dispatchFrame(create(-1, 104)));
    r.cycles(3);
    CHECK(r.agent.counters().dispatchSeqBelowOne == 2);
    CHECK(ofTemplate(r.meOffers(), 9).size() == 2);
}

TEST_CASE("ForwarderAgentTest.readyIsZeroWhileTheRingHeadWaits30s")
{
    // The ME refuses every offer while its egress keeps flowing: ready drops once the head waited 30 s.
    Rig r;
    r.bringUp();
    mePublication(r).p->scriptedResults.assign(1'000'000, -2);
    r.core_(batchFrame({ create(1, 101) }));
    r.cycles(3);
    REQUIRE(r.agent.ring().depth() == 1);
    for (int s = 0; s < 29; s++)
    {
        r.me_(heartbeat(EPOCH));
        r.me_(lastTrade(1, 1, 1000)); // the market data stream is alive too: no reconnect
        r.runFor(SECOND);
    }
    CHECK(0 == (r.agent.notReadyMask() & not_ready::RING_HEAD_STALE));
    for (int s = 0; s < 2; s++)
    {
        r.me_(heartbeat(EPOCH));
        r.me_(lastTrade(1, 1, 1000)); // the market data stream is alive too: no reconnect
        r.runFor(SECOND);
    }
    CHECK(0 != (r.agent.notReadyMask() & not_ready::RING_HEAD_STALE));
    CHECK_FALSE(r.agent.ready());
    mePublication(r).p->scriptedResults.clear();
    r.cycles(3);
    CHECK(r.agent.ring().depth() == 0);
    CHECK(0 == (r.agent.notReadyMask() & not_ready::RING_HEAD_STALE));
}

TEST_CASE("ForwarderAgentTest.readyIsZeroWhileTheCoreClientHasNoLeader")
{
    Rig r;
    r.bringUp();
    r.me_(heartbeat(EPOCH));
    r.cycles(2);
    REQUIRE(r.agent.ready());
    r.coreT.closedImages[CORE_IMAGE] = true; // the core leader's egress image is gone: AWAIT_NEW_LEADER
    r.cycles(2);
    CHECK(r.core.state() == client::ClientState::AWAIT_NEW_LEADER);
    CHECK(r.agent.coreLink() == CoreLink::REGISTERED);
    CHECK(0 != (r.agent.notReadyMask() & not_ready::CORE_NO_LEADER));
    CHECK_FALSE(r.agent.ready());
}

// ======================================================================================================================
// The MarketTick producer in the agent (duty steps 4 and 5a, the gate, the ladder resets, E7,
// the 60 reject, known-ignored templates, tick readiness). Timing rule C1: every ME frame is polled at the earliest in
// the iteration after it was produced; every core answer is pushed after the offer it answers was observed.

namespace {

struct Tick
{
    std::int32_t market = 0;
    std::int64_t version = 0;
    std::int64_t bid = 0;
    std::int64_t ask = 0;
    std::int64_t tradePrice = 0;
    std::int64_t tradeId = 0;
    std::int64_t epoch = 0;
    std::int64_t term = 0;
};

Tick decode60(const Offered &o)
{
    Tick t;
    const std::uint8_t *p = o.payload.data();
    std::memcpy(&t.market, p + 8, 4);
    std::memcpy(&t.version, p + 12, 8);
    std::memcpy(&t.bid, p + 20, 8);
    std::memcpy(&t.ask, p + 28, 8);
    std::memcpy(&t.tradePrice, p + 36, 8);
    std::memcpy(&t.tradeId, p + 44, 8);
    std::memcpy(&t.epoch, p + 52, 8);
    t.term = o.term;
    return t;
}

std::vector<Tick> ticksOf(const Rig &r)
{
    std::vector<Tick> out;
    for (const Offered &o : r.coreOffers(60))
    {
        out.push_back(decode60(o));
    }
    return out;
}

ForwarderSnapshot snapOf(const Rig &r)
{
    ForwarderSnapshot s;
    r.agent.fillSnapshot(s);
    return s;
}

std::uint64_t unknownOf(const Rig &r, unsigned cluster)
{
    std::uint64_t n = 0;
    for (std::uint64_t v : r.agent.counters().unknownTemplate[cluster])
    {
        n += v;
    }
    return n;
}

// a one-level book: bid `bid`, ask 2000 (both qty 10)
Bytes oneLevel(std::int32_t market, std::int64_t version, std::int64_t bid)
{
    return bookSnapshot(market, version, { Level{ bid, 10, 1 } }, { Level{ 2000, 10, 1 } });
}

const fd::TickSlotCounters &tickCounters(const Rig &r, int market)
{
    return r.agent.emitter().counters(market);
}

}

TEST_CASE("ForwarderAgentTest.ticksAreOfferedOnTheCoreSessionWithTheBoundEpoch")
{
    // the GoldenMoney JAVA_MARKET_TICK_V7 fields: market 3, the bound epoch 0x2122..28, the book and the trade mark
    const std::int64_t epoch = 0x2122232425262728LL;
    Rig r;
    r.connectBoth(epoch);
    r.acceptRegistration();
    r.goLive();
    r.me_(lastTrade(3, 0x1112131415161718LL, 1'499'500'003LL));
    r.me_(bookSnapshot(3, 0x0102030405060708LL, { Level{ 1'499'000'001LL, 5, 1 } }, { Level{ 1'500'000'002LL, 5, 1 } }));
    r.cycles(3);
    const auto offers = r.coreOffers(60);
    REQUIRE(offers.size() == 1);
    CHECK(offers[0].payload == JAVA_MARKET_TICK_V7); // byte-equal to the core's own encoder
    CHECK(offers[0].term == r.coreTerm);               // on the core FORWARDER session, this term
    CHECK(decode60(offers[0]).epoch == r.agent.epochBinder().epoch());
    CHECK(r.meOffers().empty());                       // ticks never touch the ME publication
}

TEST_CASE("ForwarderAgentTest.noTickBeforeTheMeEpochIsBound")
{
    Rig r;
    r.cycles(50);
    REQUIRE(r.core.isConnected());
    REQUIRE(r.me.isConnected());
    REQUIRE(r.agent.meLink() == MeLink::UNVERIFIED);
    r.me_(oneLevel(1, 100, 1000)); // on the stream already, the epoch is not bound
    r.runFor(2 * SECOND);
    const std::size_t tickOffers = r.coreOffers(60).size();
    CHECK( tickOffers == 0 );
    CHECK(r.agent.stitcher().ladder(1).state() == fd::LadderState::EMPTY); // nothing fills a ladder before the bind
    // bound, registered: the snapshot that waited goes when the gate opens, with the bound epoch
    r.me_(heartbeat(EPOCH));
    r.cycles(5);
    r.acceptRegistration();
    const auto ticks = ticksOf(r);
    REQUIRE(ticks.size() == 1);
    CHECK(ticks[0].epoch == EPOCH);
    CHECK(ticks[0].version == 100);
    CHECK(ticks[0].bid == 1000);
}

TEST_CASE("ForwarderAgentTest.noTickWhileUnregisteredOrWithoutCoreLeader")
{
    Rig r;
    r.connectBoth();
    r.me_(oneLevel(1, 100, 1000));
    r.cycles(5);
    CHECK(r.coreOffers(60).empty()); // bound but not registered
    CHECK(tickCounters(r, 1).suppressedFor(fd::TickSuppressed::UNREGISTERED) == 1);
    r.acceptRegistration();
    REQUIRE(r.coreOffers(60).size() == 1);
    r.goLive();
    r.runFor(200 * MS);
    r.coreT.closedImages[CORE_IMAGE] = true; // AWAIT_NEW_LEADER while REGISTERED
    r.cycles(2);
    REQUIRE(r.core.state() == client::ClientState::AWAIT_NEW_LEADER);
    r.me_(moveBestBid(1, 100, 101, 1000, 1001));
    r.runFor(500 * MS);
    CHECK(r.coreOffers(60).size() == 1);
    CHECK(tickCounters(r, 1).suppressedFor(fd::TickSuppressed::UNREGISTERED) == 2); // a second episode
}

TEST_CASE("ForwarderAgentTest.aBurstInOnePollIsDecidedAfterThePoll")
{
    Rig r;
    r.bringUp();
    r.me_(oneLevel(1, 100, 1000));
    r.cycles(2);
    REQUIRE(r.coreOffers(60).size() == 1);
    r.runFor(200 * MS); // the T_cap window is over: the next change is a leading edge
    // one ME flush burst: 12 deltas, each moving the best bid, all in one poll
    for (int i = 0; i < 12; i++)
    {
        r.me_(moveBestBid(1, 100 + i, 101 + i, 1000 + i, 1001 + i));
    }
    r.cycle();
    const auto ticks = ticksOf(r);
    REQUIRE(ticks.size() == 2);
    const Tick firstTick = ticks[1];
    const std::int64_t burstNewestBid = 1012;
    CHECK( firstTick.bid == burstNewestBid );
    CHECK(firstTick.version == 112);
    CHECK(tickCounters(r, 1).offeredOn(fd::TickEdge::LEADING) == 2);
    r.runFor(300 * MS);
    CHECK(r.coreOffers(60).size() == 2); // the newest state already went: no trailing copy
}

TEST_CASE("ForwarderAgentTest.tickOfferBackPressureRetriesTheNewestState")
{
    Rig r;
    r.bringUp();
    r.me_(oneLevel(1, 100, 1000));
    r.cycles(2);
    REQUIRE(r.coreOffers(60).size() == 1);
    r.runFor(200 * MS);
    r.me_(moveBestBid(1, 100, 101, 1000, 1001));
    corePublication(r).p->scriptedResults = { -2 }; // the tick offer is back-pressured
    r.cycle();
    CHECK(r.coreOffers(60).size() == 1);
    CHECK(tickCounters(r, 1).offerFailures == 1);
    CHECK(r.agent.emitter().lastOffered(1).version == 100); // C3: nothing moved on a failed offer
    r.me_(moveBestBid(1, 101, 102, 1001, 1002));
    r.cycle(); // E6: retried at the next iteration (not after T_cap) with the newest state
    const auto ticks = ticksOf(r);
    REQUIRE(ticks.size() == 2);
    CHECK(ticks[1].bid == 1002);
    CHECK(ticks[1].version == 102);
    CHECK(tickCounters(r, 1).offeredOn(fd::TickEdge::RETRY) == 1);
}

TEST_CASE("ForwarderAgentTest.coreReRegistrationReOffersEveryOkMarket")
{
    Rig r;
    r.bringUp();
    r.me_(oneLevel(1, 100, 1000));
    r.me_(oneLevel(2, 200, 1500));
    r.cycles(2);
    REQUIRE(r.coreOffers(60).size() == 2);
    for (std::int64_t term = 4; term <= 5; term++) // two core leader changes in one run (C4)
    {
        r.coreT.pushNewLeader(r.coreSession, term, 1, CORE_ENDPOINTS, 901);
        r.coreTerm = term;
        r.cycles(10);
        CHECK(r.agent.coreLink() == CoreLink::UNREGISTERED);
        const auto registers = r.coreOffers(80);
        r.core_(adminAck(decode80(registers.back().payload).correlationId, money::AdminResult::DUPLICATE));
        r.core_(admission(0, 0, 0));
        r.cycles(5);
        REQUIRE(r.agent.coreLink() == CoreLink::REGISTERED);
        const auto ticks = ticksOf(r);
        REQUIRE(ticks.size() == static_cast<std::size_t>(2 + 2 * (term - 3)));
        // E7: the same state again, on the new term, equal and at the same version
        CHECK(ticks[ticks.size() - 2].market == 1);
        CHECK(ticks[ticks.size() - 2].version == 100);
        CHECK(ticks[ticks.size() - 2].term == term);
        CHECK(ticks[ticks.size() - 1].market == 2);
        CHECK(ticks[ticks.size() - 1].version == 200);
    }
    CHECK(tickCounters(r, 1).offeredOn(fd::TickEdge::REOFFER) == 2);
    CHECK(tickCounters(r, 2).offeredOn(fd::TickEdge::REOFFER) == 2);
}

TEST_CASE("ForwarderAgentTest.meSessionEndEmptiesLaddersAndKeepsTheLastTrade")
{
    Rig r;
    r.bringUp();
    r.me_(lastTrade(1, 77, 1000));
    r.me_(oneLevel(1, 100, 1000));
    r.cycles(2);
    REQUIRE(r.coreOffers(60).size() == 1);
    REQUIRE(r.agent.stitcher().mark(1).tradeId() == 77);
    r.meT.pushSessionEvent(0, r.meSession, r.meTerm, 0, cc::EventCode::CLOSED, "closed", ME_IMAGE);
    r.cycles(3);
    CHECK(r.agent.meLink() == MeLink::DOWN);
    CHECK(r.agent.stitcher().ladder(1).state() == fd::LadderState::EMPTY); // 4.1 rule 6
    CHECK(r.agent.stitcher().mark(1).tradeId() == 77);                      // true for the whole epoch
    CHECK(snapOf(r).books[0].version == 0);
    // the reconnect (1 s backoff), the new session's epoch, the open snapshot
    r.runFor(1500 * MS);
    REQUIRE(r.me.isConnected());
    r.me_(heartbeat(EPOCH));
    r.cycles(5);
    REQUIRE(r.agent.meLink() == MeLink::BOUND);
    r.me_(oneLevel(1, 100, 1000)); // the same state again: not a change (the slot survives the session end, 6.0)
    r.cycles(2);
    CHECK(r.agent.stitcher().ladder(1).state() == fd::LadderState::OK);
    CHECK(r.coreOffers(60).size() == 1);
    r.runFor(200 * MS);
    r.me_(oneLevel(1, 130, 1003)); // above the offered version: offered
    r.cycles(2);
    const auto ticks = ticksOf(r);
    REQUIRE(ticks.size() == 2);
    CHECK(ticks[1].version == 130);
    CHECK(ticks[1].tradeId == 77); // the new session's member sent no last trade (it restarted): the known one stays
    CHECK(ticks[1].tradePrice == 1000);
}

TEST_CASE("ForwarderAgentTest.theLastTradeSurvivesTheResetInEveryOrder")
{
    // The ME sends LastTrade before the book. A new term, session or subscription empties the ladders, and the trade can
    // be the frame that causes it, or come before it.
    enum class Cause { TERM, SESSION, SUBSCRIPTION };
    enum class Order { TRADE_THEN_BOOK, TRADE_AND_BOOK, BOOK_AND_TRADE, TRADE_THEN_RESET_THEN_BOOK, BOOK_THEN_TRADE };
    for (const Cause cause : { Cause::TERM, Cause::SESSION, Cause::SUBSCRIPTION })
    {
        for (const Order order : { Order::TRADE_THEN_BOOK, Order::TRADE_AND_BOOK, Order::BOOK_AND_TRADE,
                 Order::TRADE_THEN_RESET_THEN_BOOK, Order::BOOK_THEN_TRADE })
        {
            CAPTURE(static_cast<int>(cause));
            CAPTURE(static_cast<int>(order));
            Rig r;
            r.bringUp();
            r.me_(lastTrade(1, 77, 1000));
            r.me_(oneLevel(1, 100, 1000));
            r.cycles(2);
            r.runFor(200 * MS);
            REQUIRE(ticksOf(r).size() == 1);
            REQUIRE(ticksOf(r)[0].tradeId == 77);
            if (Order::TRADE_THEN_RESET_THEN_BOOK == order)
            {
                r.me_(lastTrade(1, 78, 1010));
                r.cycles(2);
            }
            const std::uint64_t resets = r.agent.marketData().counters().termsStarted;
            if (Cause::TERM == cause)
            {
                r.meTerm = 8; // no word of it on the session yet: the first frame brings it
            }
            else if (Cause::SESSION == cause)
            {
                r.meT.pushSessionEvent(0, r.meSession, r.meTerm, 0, cc::EventCode::CLOSED, "closed", ME_IMAGE);
                r.runFor(1500 * MS);
                REQUIRE(r.me.isConnected());
                r.me_(heartbeat(EPOCH)); // the frames below are there before it is read
            }
            else
            {
                r.runLive(31 * SECOND);
                REQUIRE(r.meT.marketDataAdds == 2);
            }
            const std::size_t before = ticksOf(r).size();
            const Bytes trade = lastTrade(1, 78, 1010);
            const Bytes book = oneLevel(1, 130, 1003);
            const bool bookFirst = Order::BOOK_AND_TRADE == order || Order::BOOK_THEN_TRADE == order;
            if (Order::TRADE_THEN_RESET_THEN_BOOK != order)
            {
                r.me_(bookFirst ? book : trade);
                if (Order::TRADE_THEN_BOOK == order || Order::BOOK_THEN_TRADE == order)
                {
                    r.cycles(5); // two polls
                }
            }
            r.me_(bookFirst ? trade : book);
            r.cycles(5);
            CHECK(r.agent.marketData().counters().termsStarted == resets + 1);
            CHECK(r.agent.stitcher().mark(1).tradeId() == 78);
            CHECK(r.agent.stitcher().ladder(1).version() == 130);
            auto ticks = ticksOf(r);
            REQUIRE(ticks.size() == before + 1); // one new version, one tick
            CHECK(ticks.back().version == 130);
            if (Order::BOOK_THEN_TRADE != order)
            {
                CHECK( ticks.back().tradeId == 78 );
                CHECK(ticks.back().tradePrice == 1010);
                continue;
            }
            // what an ME that sends the book first gets: the version is out with the trade before, the new one is kept
            // for the next version and makes no tick of its own
            CHECK(ticks.back().tradeId == 77);
            r.runFor(200 * MS);
            CHECK(ticksOf(r).size() == before + 1);
            r.me_(oneLevel(1, 131, 1004));
            r.cycles(3);
            ticks = ticksOf(r);
            REQUIRE(ticks.size() == before + 2);
            CHECK(ticks.back().tradeId == 78);
        }
    }
}

TEST_CASE("ForwarderAgentTest.theBacklogOfTheStreamBeforeMovesNeitherBookNorTicks")
{
    // a reader that came back on its address: the new stream's snapshot, then the old stream's frames, same term and epoch
    Rig r;
    r.bringUp();
    r.me_(lastTrade(1, 77, 1000));
    r.me_(oneLevel(1, 200, 1000));
    r.cycles(2);
    REQUIRE(r.coreOffers(60).size() == 1);
    r.runFor(200 * MS);
    for (int i = 0; i < 20; i++)
    {
        r.me_(lastTrade(1, 50 + i, 900));
        r.me_(oneLevel(1, 100 + 3 * i, 900));
        r.me_(moveBestBid(1, 100 + 3 * i, 101 + 3 * i, 900, 901));
    }
    r.cycles(3);
    r.runFor(200 * MS);
    const fd::BookLadder &l = r.agent.stitcher().ladder(1);
    CHECK( l.version() == 200 );
    CHECK(l.state() == fd::LadderState::OK);
    CHECK(l.bestBid() == 1000);
    CHECK(l.counters().old == 40);
    CHECK(l.counters().breaksTotal() == 0);
    CHECK(r.coreOffers(60).size() == 1); // not one tick from the backlog
    CHECK(r.agent.stitcher().mark(1).tradeId() == 77);
    CHECK(renderPrometheus(snapOf(r)).find("forwarder_book_old_frames_total{market=\"1\"} 40\n") != std::string::npos);
    CHECK(renderPrometheus(snapOf(r)).find("forwarder_trade_old_total{market=\"1\"} 20\n") != std::string::npos);
    // the new stream goes on where it was
    r.me_(moveBestBid(1, 200, 201, 1000, 1001));
    r.cycles(2);
    REQUIRE(ticksOf(r).size() == 2);
    CHECK(ticksOf(r).back().version == 201);
}

TEST_CASE("ForwarderAgentTest.aMemberRestoredBehindTheOldLeaderIsTakenAtItsLowerVersion")
{
    // through a new term on the running session, and through a new session of the same term: both empty the ladder first
    for (const bool newTerm : { true, false })
    {
        CAPTURE(newTerm);
        Rig r;
        r.bringUp();
        r.me_(oneLevel(1, 200, 1000));
        r.cycles(2);
        REQUIRE(r.coreOffers(60).size() == 1);
        if (newTerm)
        {
            r.meT.pushNewLeader(r.meSession, 8, 1, ME_ENDPOINTS, 951);
            r.meTerm = 8;
            r.cycles(2);
        }
        else
        {
            r.meT.pushSessionEvent(0, r.meSession, r.meTerm, 0, cc::EventCode::CLOSED, "closed", ME_IMAGE);
            r.cycles(3);
            r.runFor(1500 * MS);
            REQUIRE(r.me.isConnected());
            r.me_(heartbeat(EPOCH));
            r.cycles(5);
        }
        r.me_(oneLevel(1, 150, 1000));
        r.cycles(2);
        const std::int64_t version = r.agent.stitcher().ladder(1).version();
        CHECK( version == 150 );
        CHECK(r.agent.stitcher().ladder(1).state() == fd::LadderState::OK);
        CHECK(r.agent.stitcher().ladder(1).counters().old == 0);
        r.runFor(200 * MS);
        r.me_(moveBestBid(1, 150, 201, 1000, 1001)); // ticks again once it is past the version the core has
        r.cycles(2);
        CHECK(ticksOf(r).back().version == 201);
    }
}

namespace {
// a new core leader: registered again, every slot re-offered (E7)
void coreReconnects(Rig &r, std::int64_t term)
{
    r.coreT.pushNewLeader(r.coreSession, term, 1, CORE_ENDPOINTS, 901);
    r.coreTerm = term;
    r.cycles(10);
    REQUIRE(r.agent.coreLink() == CoreLink::UNREGISTERED);
    r.core_(adminAck(decode80(r.coreOffers(80).back().payload).correlationId, money::AdminResult::DUPLICATE));
    r.core_(admission(0, 0, 0));
    r.cycles(5);
    REQUIRE(r.agent.coreLink() == CoreLink::REGISTERED);
}

std::vector<Tick> ticksOfMarket(Rig &r, int market)
{
    std::vector<Tick> out;
    for (const Tick &t : ticksOf(r))
    {
        if (market == t.market)
        {
            out.push_back(t);
        }
    }
    return out;
}
}

TEST_CASE("ForwarderAgentTest.aSilentMarketGivesNoTickWhenTheCoreComesBack")
{
    // market 2's publisher is dead, the stream and market 1 are alive
    Rig r;
    r.bringUp();
    r.me_(oneLevel(1, 100, 1000));
    r.me_(oneLevel(2, 200, 1500));
    r.cycles(2);
    REQUIRE(r.coreOffers(60).size() == 2);
    int second = 0;
    std::int64_t version = 100;
    const auto market1 = [&] {
        if (0 == ++second % 10)
        {
            version += 10;
            r.me_(oneLevel(1, version, 1000 + version));
        }
    };
    r.runLive(31 * SECOND, market1);
    REQUIRE(ticksOfMarket(r, 1).size() == 4);
    coreReconnects(r, 4);
    r.runLive(2 * SECOND, market1);
    const std::size_t ofTheSilentMarket = ticksOfMarket(r, 2).size();
    CHECK( ofTheSilentMarket == 1 );
    CHECK(ticksOfMarket(r, 1).size() == 5); // the re-offer of the living one
    CHECK(tickCounters(r, 2).suppressedFor(fd::TickSuppressed::SNAPSHOT_OVERDUE) == 1);
    CHECK(tickCounters(r, 1).suppressedFor(fd::TickSuppressed::SNAPSHOT_OVERDUE) == 0);
    const ForwarderSnapshot snap = snapOf(r);
    CHECK_FALSE(snap.ticksReady);
    CHECK(snap.ticksNotReadyMarket == 2);
    CHECK(snap.ticksNotReadyCondition == ticks_not_ready::SNAPSHOT_AGE_30S);
    CHECK(snap.ready); // orders go on
    // its snapshot returns: exactly one tick
    r.me_(oneLevel(2, 210, 1510));
    r.runLive(2 * SECOND, market1);
    REQUIRE(ticksOfMarket(r, 2).size() == 2);
    CHECK(ticksOfMarket(r, 2).back().version == 210);
    CHECK(snapOf(r).ticksReady);
}

TEST_CASE("ForwarderAgentTest.aMarketWithoutABookSinceTheLeaderChangeIsNamed")
{
    // through a new term and through a new session: market 2's publisher never starts, the other ones do
    for (const bool newTerm : { true, false })
    {
        CAPTURE(newTerm);
        Rig r;
        r.bringUp();
        int second = 0;
        std::vector<int> alive = { 1, 2 };
        std::int64_t version = 100;
        const auto books = [&] {
            version++;
            for (const int m : alive)
            {
                r.me_(oneLevel(m, version, 1000));
            }
        };
        const auto periodic = [&] {
            if (0 == ++second % 10)
            {
                books();
            }
        };
        books();
        r.runLive(40 * SECOND, periodic); // longer than the limit: the wait must not count from here
        REQUIRE(snapOf(r).ticksReady);
        alive = { 1 };
        if (newTerm)
        {
            r.meT.pushNewLeader(r.meSession, 8, 1, ME_ENDPOINTS, 951);
            r.meTerm = 8;
            r.cycles(2);
        }
        else
        {
            r.meT.pushSessionEvent(0, r.meSession, r.meTerm, 0, cc::EventCode::CLOSED, "closed", ME_IMAGE);
            r.cycles(3);
            r.runFor(1500 * MS);
            REQUIRE(r.me.isConnected());
            r.me_(heartbeat(EPOCH));
            r.cycles(5);
        }
        books();
        r.runLive(29 * SECOND, periodic);
        CHECK(snapOf(r).ticksReady);
        CHECK_FALSE(r.agent.stitcher().ladder(2).hasSnapshot());
        // market 3 is listed in this moment: its first frame is a trade, its book comes a second later
        r.me_(lastTrade(3, 1, 1000));
        r.runLive(2 * SECOND, periodic);
        const ForwarderSnapshot snap = snapOf(r);
        const bool ready = snap.ticksReady;
        CHECK( ready == false );
        CHECK(snap.ticksNotReadyMarket == 2);
        CHECK(snap.ticksNotReadyCondition == ticks_not_ready::SNAPSHOT_MISSING_30S);
        CHECK(snap.ready); // orders go on
        CHECK(renderHealthJson(snap, false).find("\"condition\":\"no_snapshot_since_leader_change_30s\"") != std::string::npos);
        alive = { 1, 2 };
        books();
        r.cycles(2);
        CHECK(snapOf(r).ticksReady); // market 3 waits, but only since it is known
        alive = { 1, 2, 3 };
        books();
        r.runLive(40 * SECOND, periodic);
        CHECK(snapOf(r).ticksReady);
    }
}

TEST_CASE("ForwarderAgentTest.aQuietMarketWithItsPeriodicSnapshotIsNeverHeld")
{
    Rig r;
    r.bringUp();
    r.me_(oneLevel(1, 100, 1000));
    r.me_(bookSnapshot(2, 0, {}, {})); // listed, never had an order
    r.cycles(2);
    REQUIRE(r.coreOffers(60).size() == 1);
    int second = 0;
    const auto periodic = [&] {
        if (0 == ++second % 10)
        {
            r.me_(oneLevel(1, 100, 1000));
            r.me_(bookSnapshot(2, 0, {}, {}));
        }
        if (second > 30)
        {
            CHECK(snapOf(r).ticksReady);
        }
    };
    r.runLive(65 * SECOND, periodic);
    CHECK(r.coreOffers(60).size() == 1); // nothing changed, and an empty book of version 0 is no price
    coreReconnects(r, 4);
    CHECK(ticksOfMarket(r, 1).size() == 2); // the gate of the quiet market is open
    CHECK(ticksOfMarket(r, 2).empty());
    CHECK(tickCounters(r, 1).suppressedFor(fd::TickSuppressed::SNAPSHOT_OVERDUE) == 0);
    CHECK(tickCounters(r, 2).suppressedFor(fd::TickSuppressed::SNAPSHOT_OVERDUE) == 0);
    const bool seen = r.agent.stitcher().ladder(2).hasSnapshot();
    CHECK( seen );
    // the first order arrives as a full book
    r.me_(oneLevel(2, 50, 1500));
    r.runLive(2 * SECOND, periodic);
    REQUIRE(ticksOfMarket(r, 2).size() == 1);
    CHECK(ticksOfMarket(r, 2)[0].version == 50);
}

TEST_CASE("ForwarderAgentTest.aNewMeTermEmptiesTheLaddersUntilItsSnapshot")
{
    // the stream names the new term first, or the session does
    for (const bool streamFirst : { true, false })
    {
        CAPTURE(streamFirst);
        Rig r;
        r.bringUp();
        r.me_(lastTrade(1, 77, 1000));
        r.me_(oneLevel(1, 100, 1000));
        r.cycles(2);
        REQUIRE(r.coreOffers(60).size() == 1);
        r.runFor(200 * MS);
        if (!streamFirst)
        {
            r.meT.pushNewLeader(r.meSession, 8, 1, ME_ENDPOINTS, 951);
        }
        r.meTerm = 8;
        r.me_(moveBestBid(1, 100, 130, 1000, 1004)); // would fit the old leader's ladder
        r.cycles(2);
        CHECK(r.agent.stitcher().ladder(1).state() == fd::LadderState::EMPTY);
        CHECK(r.agent.stitcher().ladder(1).counters().ignored == 1);
        CHECK(r.coreOffers(60).size() == 1);
        r.me_(oneLevel(1, 140, 1005));
        r.cycle();
        r.cycles(4); // the new ME leader is proved
        CHECK(r.agent.stitcher().ladder(1).state() == fd::LadderState::OK);
        const auto ticks = ticksOf(r);
        REQUIRE(ticks.size() == 2); // the first one after the snapshot and the proof of the new leader
        CHECK(ticks.back().version == 140);
        CHECK(ticks.back().bid == 1005);
        CHECK(ticks.back().tradeId == 77);
        CHECK(ticks.back().term == r.coreTerm);
    }
}

TEST_CASE("ForwarderAgentTest.snapshotNineSecondsLateRepairs")
{
    Rig r;
    r.bringUp();
    r.me_(oneLevel(1, 100, 1000));
    r.cycles(2);
    REQUIRE(r.coreOffers(60).size() == 1);
    r.me_(moveBestBid(1, 90, 120, 1000, 1001)); // a lossy drop at the ME: from_mismatch
    r.cycles(2);
    REQUIRE(r.agent.stitcher().ladder(1).state() == fd::LadderState::BROKEN);
    int notReady = 0;
    r.runLive(9 * SECOND, [&] { notReady += snapOf(r).ticksReady ? 0 : 1; });
    CHECK(notReady == 0); // 9 s BROKEN is below the 30 s BOOK_STALE threshold
    CHECK(r.agent.ready());
    CHECK(snapOf(r).books[0].brokenAgeMs >= 9000);
    const std::size_t before = r.coreOffers(60).size();
    r.me_(oneLevel(1, 900, 1009)); // the periodic resnapshot (C2)
    r.cycle();
    CHECK(r.agent.stitcher().ladder(1).state() == fd::LadderState::OK);
    CHECK(r.agent.stitcher().ladder(1).counters().recoveries == 1);
    REQUIRE(r.coreOffers(60).size() == before + 1);
    CHECK(ticksOf(r).back().bid == 1009);
}

namespace {

void requireUnknownFrameHalt(const Rig &r, const char *needle)
{
    REQUIRE(r.agent.stopReason().set());
    CHECK(r.agent.stopReason().exitCode == 78);
    CHECK(std::string(r.agent.stopReason().code) == "F11_UNKNOWN_FRAME");
    const std::string detail = r.agent.stopReason().detail;
    CAPTURE(detail);
    CHECK(detail.find(needle) != std::string::npos);
    CHECK(detail.find("of session ") != std::string::npos);
    CHECK(detail.find("(term ") != std::string::npos);
    CHECK(detail.find("cluster time ") != std::string::npos);
}

}

TEST_CASE("ForwarderAgentTest.anUnknownMeTemplateHaltsNamingTheFrame")
{
    // 27 was the ME's once: an id that is gone is as unknown as one that never was
    for (const std::uint16_t templateId : { 27, 99 })
    {
        Rig r;
        r.bringUp();
        r.me_(heartbeat(EPOCH));
        r.me_(meOther(templateId));
        r.cycles(3);
        requireUnknownFrameHalt(r, 27 == templateId ? "template 27" : "template 99");
        const std::string detail = r.agent.stopReason().detail;
        CHECK(detail.find("ME egress frame #") != std::string::npos);
        CHECK(detail.find("does not read") != std::string::npos);
        CHECK(r.agent.counters().unknownTemplate[fd::CLUSTER_ME][templateId] == 1);
    }
}

TEST_CASE("ForwarderAgentTest.anotherSchemaOnEitherEgressHalts")
{
    {
        Rig r;
        r.bringUp();
        r.me_(header(16, 22, 7, me::MessageHeader::sbeSchemaVersion()));
        r.cycles(3);
        requireUnknownFrameHalt(r, "schema 7");
    }
    {
        Rig r;
        r.bringUp();
        Bytes foreign = header(8, 104, 9, money::MessageHeader::sbeSchemaVersion());
        foreign.resize(16, 0);
        r.core_(foreign);
        r.cycles(3);
        requireUnknownFrameHalt(r, "not the money schema");
    }
    {
        Rig r;
        r.bringUp();
        r.core_(Bytes{ 1, 2, 3 });
        r.cycles(3);
        requireUnknownFrameHalt(r, "shorter than a message header");
    }
}

TEST_CASE("ForwarderAgentTest.aShortMeFrameHalts")
{
    Rig r;
    r.bringUp();
    r.me_(Bytes{ 1, 2, 3 });
    r.cycles(3);
    requireUnknownFrameHalt(r, "shorter than a message header");
    CHECK(std::string(r.agent.stopReason().detail).find("ME egress frame #") != std::string::npos);
}

TEST_CASE("ForwarderAgentTest.aHeartbeatOffItsShapeHalts")
{
    // one trailing byte, and a root block one byte larger: the epoch is never read from either
    Bytes trailing = heartbeat(EPOCH);
    trailing.push_back(0);
    Bytes wider = heartbeat(EPOCH);
    std::uint16_t block = 0;
    std::memcpy(&block, wider.data(), 2);
    wider.insert(wider.begin() + 8 + block, 0);
    block++;
    std::memcpy(wider.data(), &block, 2);
    for (const Bytes &bad : { trailing, wider })
    {
        Rig r;
        r.bringUp();
        r.me_(bad);
        r.cycles(3);
        requireUnknownFrameHalt(r, "a ClusterHeartbeat whose shape is not the schema's");
    }
}

TEST_CASE("ForwarderAgentTest.anOffShapeAckOfOurOwnRegistrationHalts")
{
    // the AdminAck answering our own RegisterSession, with one trailing byte: halted before the registrar reads it
    Rig r;
    r.connectBoth();
    r.cycles(5);
    const auto registers = r.coreOffers(80);
    REQUIRE(!registers.empty());
    const std::int64_t corr = decode80(registers.back().payload).correlationId;
    Bytes ack = adminAck(corr, money::AdminResult::ACCEPTED);
    ack.push_back(0);
    r.core_(ack);
    r.cycles(3);
    requireUnknownFrameHalt(r, "an AdminAck whose shape is not the schema's");
    CHECK(r.agent.coreLink() != CoreLink::REGISTERED);
}

TEST_CASE("ForwarderAgentTest.coreTemplatesAreKnownIgnoredOrHalt")
{
    // an exact 112 ConfigApplied is a control frame, an exact 12 BalanceUpdate a pre-mask broadcast: both taken
    Rig r;
    r.bringUp();
    Bytes config = header(money::ConfigApplied::sbeBlockLength(), 112, 2, money::MessageHeader::sbeSchemaVersion());
    config.resize(8 + money::ConfigApplied::sbeBlockLength(), 0);
    Bytes balance = header(money::BalanceUpdate::sbeBlockLength(), 12, 2, money::MessageHeader::sbeSchemaVersion());
    balance.resize(8 + money::BalanceUpdate::sbeBlockLength(), 0);
    const std::uint64_t control = r.agent.counters().coreControlFrames;
    const std::uint64_t ignored = r.agent.counters().coreKnownIgnored;
    r.core_(config);
    r.core_(balance);
    r.cycles(3);
    CHECK_FALSE(r.agent.stopReason().set());
    CHECK(r.agent.counters().coreControlFrames == control + 1);
    CHECK(r.agent.counters().coreKnownIgnored == ignored + 1);
    // a price receiver's reply: counted, nothing else
    const fd::Mode mode = r.agent.resync().mode();
    const std::uint64_t resyncs = r.agent.resync().counters().resyncs[3];
    Bytes priceAck = header(money::ReferencePriceAck::sbeBlockLength(), 119, 2, money::MessageHeader::sbeSchemaVersion());
    priceAck.resize(8 + money::ReferencePriceAck::sbeBlockLength(), 0);
    const std::uint64_t taken = r.agent.counters().coreKnownIgnored + r.agent.counters().coreControlFrames;
    r.core_(priceAck);
    r.cycles(3);
    CHECK_FALSE(r.agent.stopReason().set());
    CHECK(r.agent.counters().coreKnownIgnored + r.agent.counters().coreControlFrames == taken + 1);
    CHECK(r.agent.resync().mode() == mode);
    CHECK(r.agent.resync().counters().resyncs[3] == resyncs);
    // the same 12 with one trailing byte halts; a template nobody lists halts
    {
        Rig t;
        t.bringUp();
        Bytes trailing = balance;
        trailing.push_back(0);
        t.core_(trailing);
        t.cycles(3);
        requireUnknownFrameHalt(t, "shape is not the schema's");
    }
    {
        Rig u;
        u.bringUp();
        Bytes unknown = header(8, 99, 2, money::MessageHeader::sbeSchemaVersion());
        unknown.resize(16, 0);
        u.core_(unknown);
        u.cycles(3);
        requireUnknownFrameHalt(u, "template 99");
        CHECK(std::string(u.agent.stopReason().detail).find("core egress frame #") != std::string::npos);
    }
}

TEST_CASE("ForwarderAgentTest.bookStaleClearsTicksReadyNotDispatchReady")
{
    Rig r;
    std::int64_t tradeId = 0;
    const auto streamAlive = [&] { r.me_(lastTrade(1, ++tradeId, 1000)); }; // the stream works, the book on it does not
    r.bringUp();
    r.me_(oneLevel(1, 100, 1000));
    r.cycles(2);
    REQUIRE(r.coreOffers(60).size() == 1);
    REQUIRE(r.agent.ready());
    REQUIRE(snapOf(r).ticksReady);
    r.runFor(200 * MS);

    // condition 2: a change the emitter may send and cannot (the core publication refuses it) for >= 5 s
    corePublication(r).p->scriptedResults.assign(1'000'000, -2);
    r.me_(moveBestBid(1, 100, 101, 1000, 1001));
    r.cycle();
    REQUIRE(r.coreOffers(60).size() == 1);
    r.runLive(4500 * MS, streamAlive);
    CHECK(snapOf(r).ticksReady);
    r.runLive(1000 * MS, streamAlive);
    {
        const ForwarderSnapshot snap = snapOf(r);
        CHECK( snap.ticksReady == 0 );
        CHECK(snap.ticksNotReadyMarket == 1);
        CHECK(snap.ticksNotReadyCondition == ticks_not_ready::PENDING_5S);
        CHECK(snap.notReady == 0); // the dispatch /ready mask is untouched
        CHECK(snap.ready);
    }
    corePublication(r).p->scriptedResults.clear();
    r.runLive(100 * MS, streamAlive);
    CHECK(snapOf(r).ticksReady);

    // condition 3: an OK ladder with no snapshot for >= 30 s while the ME is BOUND (the rhythm is dead)
    r.me_(oneLevel(1, 300, 1003));
    r.cycle();
    r.runLive(29 * SECOND, streamAlive);
    CHECK(snapOf(r).ticksReady);
    r.runLive(1500 * MS, streamAlive);
    {
        const ForwarderSnapshot snap = snapOf(r);
        CHECK( snap.ticksReady == 0 );
        CHECK(snap.ticksNotReadyCondition == ticks_not_ready::SNAPSHOT_AGE_30S);
        CHECK(snap.notReady == 0);
        CHECK(r.agent.ready());
    }
    r.me_(oneLevel(1, 300, 1003));
    r.cycle();
    CHECK(snapOf(r).ticksReady);

    // condition 1, twice: BROKEN for >= 30 s; the negative case (BROKEN 9 s) stays ticks-ready
    for (int round = 0; round < 2; round++)
    {
        CAPTURE(round);
        const std::int64_t v = 1000 + 1000 * round;
        r.me_(moveBestBid(1, v - 50, v, 1003, 1004)); // foreign from: BROKEN
        r.cycle();
        REQUIRE(r.agent.stitcher().ladder(1).state() == fd::LadderState::BROKEN);
        r.runLive(9 * SECOND, streamAlive);
        CHECK(snapOf(r).ticksReady);
        r.runLive(21500 * MS, streamAlive);
        {
            const ForwarderSnapshot snap = snapOf(r);
            CHECK( snap.ticksReady == 0 );
            CHECK(snap.ticksNotReadyCondition == ticks_not_ready::BROKEN_30S);
            CHECK(snap.notReady == 0);
            const std::string health = renderHealthJson(snap, false);
            CHECK(health.find("\"ticksReady\":{\"ready\":false,\"market\":1,\"condition\":\"book_stale_broken_30s\"}") !=
                std::string::npos);
            CHECK(renderReady(snap) == "ready\n");
        }
        r.me_(oneLevel(1, v + 100, 1003));
        r.cycle();
        CHECK(snapOf(r).ticksReady);
    }
}

TEST_CASE("ForwarderAgentTest.aQuietMarketStaysReady")
{
    Rig r;
    r.bringUp();
    r.me_(oneLevel(1, 100, 1000));
    r.cycles(2);
    int seconds = 0;
    int notReady = 0;
    r.runLive(60 * SECOND, [&] {
        if (0 == (++seconds % 10))
        {
            r.me_(oneLevel(1, 100, 1000)); // the periodic resnapshot of a quiet book
        }
        notReady += snapOf(r).ticksReady ? 0 : 1;
    });
    CHECK(notReady == 0);
    CHECK(r.coreOffers(60).size() == 1); // a quiet market offers nothing more
    CHECK(snapOf(r).books[0].pendingAgeMs == 0);
}

TEST_CASE("ForwarderAgentTest.unversionedMarketsStayEmptyAndTicksReady")
{
    Rig r;
    r.bringUp();
    r.me_(oneLevel(1, 100, 1000));
    for (int m = 2; m <= 3; m++)
    {
        r.me_(bookSnapshot(m, 0, {}, {})); // rule U: no versioned state at the ME (4 and 5 are not listed)
    }
    r.cycles(2);
    int seconds = 0;
    r.runLive(60 * SECOND, [&] {
        if (0 == (++seconds % 10))
        {
            r.me_(oneLevel(1, 100, 1000));
            for (int m = 2; m <= 3; m++)
            {
                r.me_(bookSnapshot(m, 0, {}, {}));
            }
        }
    });
    r.cycles(2); // the second-60 frames
    for (int m = 2; m <= 5; m++)
    {
        CAPTURE(m);
        CHECK(r.agent.stitcher().ladder(m).state() == fd::LadderState::EMPTY);
    }
    CHECK(r.agent.stitcher().ladder(2).counters().unversioned == 7);
    const ForwarderSnapshot snap = snapOf(r);
    CHECK( snap.ticksReady == 1 );
    CHECK(r.coreOffers(60).size() == 1); // only market 1 ever ticked
}

TEST_CASE("ForwarderAgentTest.oldTermBookFrameAfterMeNewLeaderIsDropped")
{
    Rig r;
    r.bringUp();
    r.me_(oneLevel(1, 1000, 1000));
    r.cycles(2);
    r.meT.pushNewLeader(r.meSession, 8, 1, ME_ENDPOINTS, 951);
    r.meTerm = 8;
    r.cycles(2);
    const std::int64_t newTermVersion = 2000;
    r.me_(oneLevel(1, newTermVersion, 1001), 8);
    r.cycle();
    REQUIRE(r.agent.stitcher().ladder(1).version() == newTermVersion);
    // the SIGSTOPped old leader's late egress: a term-7 snapshot in the next poll, with a version the
    // ladder itself would take
    r.me_(oneLevel(1, newTermVersion + 10, 999), 7);
    r.cycle();
    const auto ladderVersion = [&](int market) { return r.agent.stitcher().ladder(market).version(); };
    CHECK( ladderVersion(1) == newTermVersion );
    CHECK(r.agent.marketData().counters().staleTermDropped == 1);
    CHECK(renderPrometheus(snapOf(r)).find("forwarder_market_data_stale_term_total 1\n") != std::string::npos);
    CHECK(r.agent.stitcher().ladder(1).counters().old == 0); // the term decides, before the ladder sees it
}

TEST_CASE("ForwarderAgentTest.aLateBurstOfTheOldLeaderTouchesNothing")
{
    // The old leader's stream drains after the leader change: 120 frames mixed with the new leader's, with versions and
    // trade ids above the new ones, so nothing but the term can tell them apart.
    Rig r;
    r.bringUp();
    r.me_(lastTrade(1, 10, 1000));
    r.me_(oneLevel(1, 1000, 1000));
    r.cycles(2);
    REQUIRE(ticksOf(r).size() == 1);
    r.meT.pushNewLeader(r.meSession, 8, 1, ME_ENDPOINTS, 951);
    r.meTerm = 8;
    r.cycles(2);
    // the first ones arrive before the new leader's book
    r.me_(oneLevel(1, 5000, 700), 7);
    r.cycles(2);
    CHECK(r.agent.stitcher().ladder(1).state() == fd::LadderState::EMPTY);
    r.me_(oneLevel(1, 2000, 1001), 8);
    r.runFor(200 * MS);
    std::int64_t version = 2000;
    for (int i = 0; i < 40; i++)
    {
        r.me_(oneLevel(1, 5001 + i, 700), 7);
        r.me_(moveBestBid(1, version, 5100 + i, 1001, 701), 7);
        r.me_(lastTrade(1, 900 + i, 700), 7);
        if (0 == i % 10)
        {
            r.me_(moveBestBid(1, version, version + 1, 1001 + i / 10, 1002 + i / 10), 8);
            version++;
        }
        r.cycle();
    }
    r.runFor(200 * MS);
    const std::uint64_t dropped = r.agent.marketData().counters().staleTermDropped;
    CHECK( dropped == 121 );
    const fd::BookLadder &l = r.agent.stitcher().ladder(1);
    CHECK(l.state() == fd::LadderState::OK);
    CHECK(l.version() == 2004);
    CHECK(l.bestBid() == 1005);
    CHECK(l.counters().breaksTotal() == 0);
    CHECK(l.counters().old == 0);
    CHECK(r.agent.stitcher().mark(1).tradeId() == 10);
    for (const Tick &t : ticksOf(r))
    {
        CHECK(t.bid >= 1000); // no price of the old leader reached the core
        CHECK(t.tradeId == 10);
    }
    CHECK(ticksOf(r).back().version == 2004);
    CHECK_FALSE(r.agent.stopReason().set());
}

TEST_CASE("ForwarderAgentTest.coreRejectOfATickReRegisters")
{
    Rig r;
    r.bringUp();
    r.me_(oneLevel(1, 100, 1000));
    r.cycles(2);
    REQUIRE(r.coreOffers(60).size() == 1);
    const std::uint64_t unknownCore = unknownOf(r, fd::CLUSTER_CORE);
    r.core_(orderReject(0, 60, money::CoreRejectReason::UNREGISTERED_SESSION));
    r.cycles(5);
    const std::size_t registerOffers = r.coreOffers(80).size();
    CHECK( registerOffers == 2 );
    CHECK(r.agent.coreLink() == CoreLink::UNREGISTERED); // the gate is closed
    CHECK(unknownOf(r, fd::CLUSTER_CORE) == unknownCore);
    CHECK(r.agent.counters().tickRejected[0] == 1);
    r.core_(adminAck(decode80(r.coreOffers(80).back().payload).correlationId, money::AdminResult::ACCEPTED));
    r.core_(admission(0, 0, 0));
    r.cycles(5);
    REQUIRE(r.agent.coreLink() == CoreLink::REGISTERED);
    CHECK(tickCounters(r, 1).offeredOn(fd::TickEdge::REOFFER) == 1); // E7 after the re-registration
    // UNAUTHORIZED_CLASS re-registers too; any other reason is a counted defect, never an unknown template (C8)
    r.core_(orderReject(0, 60, money::CoreRejectReason::INVALID));
    r.cycles(3);
    CHECK(r.agent.counters().tickRejected[2] == 1);
    CHECK(r.agent.coreLink() == CoreLink::REGISTERED);
    CHECK(unknownOf(r, fd::CLUSTER_CORE) == unknownCore);
}

TEST_CASE("ForwarderAgentTest.resyncRequestPrecedesTicksOnTheCorePublication")
{
    // The core publication accepts exactly one offer per iteration; at the registration the T1 head probe (65)
    // and five held ticks are due in the same iteration: the 65 goes first, the ticks one per iteration after it.
    Rig r;
    r.connectBoth();
    for (int m = 1; m <= 5; m++)
    {
        r.me_(oneLevel(m, 100 * m, 1000 + m));
    }
    r.cycles(3);
    REQUIRE(r.coreOffers(60).empty());
    const std::int64_t corr = decode80(r.coreOffers(80).back().payload).correlationId;
    r.core_(adminAck(corr, money::AdminResult::ACCEPTED));
    r.core_(admission(0, 0, 0));
    bool checked = false;
    for (int i = 0; i < 20; i++)
    {
        corePublication(r).p->scriptedResults.assign(64, -2);
        corePublication(r).p->scriptedResults.front() = 1; // one accepted offer per iteration
        r.cycle();
        if (!checked && r.agent.coreLink() == CoreLink::REGISTERED)
        {
            checked = true;
            CHECK( r.coreOffers(65).size() == 1 );
            CHECK(r.coreOffers(60).empty());
        }
    }
    corePublication(r).p->scriptedResults.clear();
    REQUIRE(checked);
    const auto ticks = ticksOf(r);
    REQUIRE(ticks.size() == 5);
    for (int m = 1; m <= 5; m++)
    {
        CHECK(ticks[static_cast<std::size_t>(m - 1)].market == m); // market order, one per iteration (E6 retries)
    }
}

TEST_CASE("ForwarderAgentTest.tickStepWorkIsBounded")
{
    Rig r;
    r.bringUp();
    std::int64_t version[6] = {};
    std::int64_t bid[6] = {};
    for (int m = 1; m <= 5; m++)
    {
        version[m] = 100;
        bid[m] = 1000;
        r.me_(oneLevel(m, version[m], bid[m]));
    }
    r.cycles(2);
    auto applied = [&] {
        std::uint64_t n = 0;
        for (int m = 1; m <= 5; m++)
        {
            n += r.agent.stitcher().ladder(m).counters().snapshots + r.agent.stitcher().ladder(m).counters().deltas;
        }
        return n;
    };
    for (int iteration = 0; iteration < 50; iteration++)
    {
        const std::uint64_t appliedBefore = applied();
        const std::size_t ticksBefore = r.coreOffers(60).size();
        int frames = 0;
        for (int k = 0; k < 4; k++)
        {
            for (int m = 1; m <= 5; m++)
            {
                r.me_(moveBestBid(m, version[m], version[m] + 1, bid[m], bid[m] + 1));
                version[m]++;
                bid[m]++;
                frames++;
            }
        }
        r.cycle(40 * MS); // each iteration starts a new T_cap window for some markets
        CHECK(r.coreOffers(60).size() - ticksBefore <= 5);
        CHECK(applied() - appliedBefore == static_cast<std::uint64_t>(frames));
    }
    for (int m = 1; m <= 5; m++)
    {
        CHECK(r.agent.stitcher().ladder(m).state() == fd::LadderState::OK);
    }
}

TEST_CASE("ForwarderAgentTest.anyMarketIdTicksAndShowsFromItsFirstFrame")
{
    for (const int market : { 1, 6, 64 })
    {
        CAPTURE(market);
        Rig r;
        r.bringUp();
        CHECK(0 == snapOf(r).highestMarket);
        r.me_(lastTrade(market, 77, 1000));
        r.me_(oneLevel(market, 111, 1000));
        r.me_(oneLevel(65, 112, 1001));
        r.cycles(2);
        const auto ticks = ticksOf(r);
        REQUIRE(1 == ticks.size());
        CHECK(market == ticks.front().market);
        CHECK(77 == ticks.front().tradeId);
        const auto snap = snapOf(r);
        CHECK(market == snap.highestMarket);
        CHECK(1 == snap.bookForeignMarket);
        CHECK(111 == snap.books[market - 1].version);
        const std::string metrics = renderPrometheus(snap);
        const std::string health = renderHealthJson(snap, false);
        CHECK(metrics.find("forwarder_book_version{market=\"" + std::to_string(market) + "\"} 111") != std::string::npos);
        CHECK(metrics.find("market=\"" + std::to_string(market + 1) + "\"") == std::string::npos);
        CHECK(health.find("\"market\":" + std::to_string(market) + ",") != std::string::npos);
        CHECK(health.find("\"market\":" + std::to_string(market + 1) + ",") == std::string::npos);
    }
}

// ---------------------------------------------------------------- the ME market data stream

namespace {

// A second and later ME session: the old one is gone, the next one opens in `term`.
void nextMeSession(Rig &r, std::int64_t term)
{
    r.meT.pushSessionEvent(0, r.meSession, r.meTerm, 0, cc::EventCode::CLOSED, "closed", ME_IMAGE);
    r.meTerm = term;
    r.cycles(3);
    r.runFor(1500 * MS);
    REQUIRE(r.me.isConnected());
}

}

TEST_CASE("ForwarderAgentTest.aSessionOfACutOffLeaderGivesNoTick")
{
    // The forwarder ran in term 8. Its next session is opened by the leader of term 7, cut off from its majority and
    // still sending its own book to the same address.
    Rig r;
    r.meTerm = 8;
    r.bringUp();
    r.me_(oneLevel(1, 100, 1000));
    r.cycles(2);
    REQUIRE(r.coreOffers(60).size() == 1);
    nextMeSession(r, 7);
    r.me_(heartbeat(EPOCH)); // the worst case: a heartbeat of it arrives too
    r.me_(oneLevel(1, 900, 1500));
    r.cycles(20);
    CHECK( ticksOf(r).size() == 1 );
    CHECK_FALSE(r.agent.marketData().live());
    CHECK(r.agent.stitcher().ladder(1).state() == fd::LadderState::EMPTY);
    CHECK_FALSE( r.agent.meCommandSessionUsable() ); // that leader applies no command either
    // it looks for another leader by itself
    const std::int64_t old = r.meSession;
    r.meTerm = 9;
    r.runFor(3 * SECOND);
    REQUIRE(r.meSession > old);
    r.me_(heartbeat(EPOCH));
    r.me_(oneLevel(1, 1000, 1007));
    r.cycles(3);
    REQUIRE(ticksOf(r).size() == 2);
    CHECK(r.agent.meCommandSessionUsable());
    CHECK(ticksOf(r).back().version == 1000);
    CHECK_FALSE(r.agent.stopped());
}

TEST_CASE("ForwarderAgentTest.aFreshForwarderOnACutOffLeaderGivesNoTick")
{
    // A leader without its majority commits no session, so its service sends no heartbeat: the epoch is never bound.
    Rig r;
    r.cycles(50);
    REQUIRE(r.agent.meLink() == MeLink::UNVERIFIED);
    for (int i = 0; i < 100; i++)
    {
        r.me_(oneLevel(1, 100 + i, 1000 + i));
        r.runFor(100 * MS);
        REQUIRE_FALSE(r.agent.stopped());
    }
    CHECK(r.coreOffers(60).empty());
    CHECK(r.agent.marketData().counters().frames == 0);
    CHECK(r.agent.counters().meEpochReconnects >= 1); // it leaves such a leader after the epoch wait
}

TEST_CASE("ForwarderAgentTest.marketDataOfAnotherEpochIsCountedAndNeverUsed")
{
    Rig r;
    r.bringUp();
    r.me_(oneLevel(1, 100, 1000));
    r.cycles(2);
    REQUIRE(r.coreOffers(60).size() == 1);
    r.runFor(200 * MS);
    for (int i = 0; i < 5; i++)
    {
        r.me_(oneLevel(1, 5000 + i, 1900), 900, EPOCH - 1); // a leftover cluster, a term far above ours
        r.me_(lastTrade(1, 1'000'000, 1900), 900, EPOCH - 1);
    }
    r.runFor(200 * MS);
    CHECK_FALSE(r.agent.stopped()); // never exit 78: it would stop the forwarder on every start
    CHECK(r.coreOffers(60).size() == 1);
    CHECK(r.agent.stitcher().ladder(1).version() == 100);
    CHECK(r.agent.stitcher().mark(1).tradeId() == 0);
    CHECK(snapOf(r).marketData.foreignEpoch == 10);
    CHECK(renderPrometheus(snapOf(r)).find("forwarder_market_data_foreign_epoch_total 10\n") != std::string::npos);
    r.me_(moveBestBid(1, 100, 101, 1000, 1001)); // our own leader goes on, at its lower term
    r.cycles(2);
    CHECK(ticksOf(r).back().version == 101);
    // the heartbeat of the session keeps its verdict
    r.me_(heartbeat(EPOCH - 1));
    r.cycles(2);
    CHECK(r.agent.stopReason().exitCode == 78);
    CHECK(std::string(r.agent.stopReason().code) == "F8_EPOCH");
}

TEST_CASE("ForwarderAgentTest.marketDataFramesThisBinaryCannotReadStopTheTicksAndNothingElse")
{
    const auto closed = [](const Bytes &payload, const char *needle) {
        CAPTURE(needle);
        Rig r;
        r.bringUp();
        r.me_(oneLevel(1, 100, 1000));
        r.runLive(300 * MS);
        REQUIRE(ticksOf(r).size() == 1);
        const std::int64_t session = r.meSession;
        r.log.drain([](const LogRecord &) {});
        r.meT.marketData.push_back({ payload, ME_IMAGE });
        r.cycles(3);
        CHECK_FALSE( r.agent.stopReason().set() );
        bool logged = false;
        r.log.drain([&](const LogRecord &line) {
            logged = logged || (LogLevel::ERROR == line.level && nullptr != std::strstr(line.text, needle));
        });
        CHECK(logged);
        const ForwarderSnapshot snap = snapOf(r);
        CHECK_FALSE(snap.ticksReady);
        CHECK(snap.ticksNotReadyCondition == ticks_not_ready::MARKET_DATA_UNREADABLE);
        const std::string text = renderPrometheus(snap);
        CHECK(text.find("forwarder_market_data_unreadable 1\n") != std::string::npos);
        CHECK(text.find("forwarder_market_data_unreadable_frames_total 1\n") != std::string::npos);
        // no tick, whatever the readable frames say; the orders go on, on the same session
        r.me_(oneLevel(1, 200, 1001));
        r.runLive(SECOND);
        CHECK( ticksOf(r).size() == 1 );
        CHECK(r.agent.meCommandSessionUsable());
        CHECK(0 == r.agent.notReadyMask());
        r.core_(dispatchFrame(create(1, 101)));
        r.cycles(3);
        CHECK(ofTemplate(r.meOffers(), 9).size() == 1);
        CHECK(r.meSession == session);
        // 30 s without such a frame: every market needs its book first, then the ticks are back
        r.runLive(29 * SECOND, [] {}, 1);
        CHECK(ticksOf(r).size() == 1);
        r.runLive(SECOND, [] {}, 1);
        CHECK(ticksOf(r).size() == 1);
        r.me_(oneLevel(1, 300, 1002));
        r.runLive(300 * MS, [] {}, 1);
        CHECK(ticksOf(r).size() == 2);
        CHECK(ticksOf(r).back().version == 300);
        CHECK(snapOf(r).ticksReady);
        CHECK_FALSE(r.agent.stopped());
    };
    const auto stamped = [](Bytes b, std::uint16_t templateId, std::uint16_t schema, std::uint16_t version) {
        const std::int64_t term = 7;
        const std::int64_t epoch = EPOCH;
        std::memcpy(b.data() + 2, &templateId, 2);
        std::memcpy(b.data() + 4, &schema, 2);
        std::memcpy(b.data() + 6, &version, 2);
        std::memcpy(b.data() + 8, &term, 8);
        std::memcpy(b.data() + 16, &epoch, 8);
        return b;
    };
    closed(stamped(oneLevel(1, 100, 1000), 22, 1, 14), "version 14");
    closed(stamped(oneLevel(1, 100, 1000), 22, 1, 16), "version 16");
    closed(stamped(oneLevel(1, 100, 1000), 22, 7, 15), "schema 7");
    closed(stamped(oneLevel(1, 100, 1000), 31, 1, 15), "template 31");
    closed(Bytes{ 1, 2, 3 }, "shorter than a message header");
}

TEST_CASE("ForwarderAgentTest.marketDataOnTheSessionHalts")
{
    // one wire: 22, 25 and 30 have left the session, and a sender that still uses it is not the ME this binary knows
    for (const Bytes &frame : { oneLevel(1, 100, 1000), moveBestBid(1, 100, 101, 1000, 1001), lastTrade(1, 5, 1000) })
    {
        Rig r;
        r.bringUp();
        r.meT.pushAppMessage(r.meSession, frame, ME_IMAGE, r.meTerm);
        r.cycles(3);
        requireUnknownFrameHalt(r, "a template this binary does not read");
    }
}

TEST_CASE("ForwarderAgentTest.aSilentStreamIsSubscribedAgainAndTheCommandSessionStays")
{
    Rig r;
    r.bringUp();
    r.me_(oneLevel(1, 100, 1000));
    r.cycles(2);
    const std::int64_t first = r.meSession;
    r.runLive(29 * SECOND);
    CHECK(snapOf(r).ticksReady);
    CHECK(r.meT.marketDataAdds == 1);
    r.runLive(1500 * MS);
    CHECK( r.meSession == first );
    CHECK(r.meT.marketDataAdds == 2);
    const ForwarderSnapshot snap = snapOf(r);
    CHECK_FALSE(snap.ticksReady);
    CHECK(snap.ticksNotReadyCondition == ticks_not_ready::MARKET_DATA_SILENT_30S);
    // every 30 s, and the whole time an order goes to the ME at once
    int unusable = 0;
    std::int64_t seq = 0;
    r.runLive(120 * SECOND, [&] {
        unusable += r.agent.meCommandSessionUsable() ? 0 : 1;
        CHECK_FALSE(snapOf(r).ticksReady);
        CHECK(0 == r.agent.notReadyMask());
        if (0 == seq)
        {
            seq++;
            r.core_(dispatchFrame(create(seq, 101)));
        }
    }, 1);
    CHECK(unusable == 0);
    CHECK(r.agent.lastSentSeq() == 1);
    CHECK(r.meSession == first);
    CHECK(r.agent.marketData().counters().renewals == 5);
    CHECK(r.agent.marketData().counters().reconnects == 0);
    CHECK(renderPrometheus(snapOf(r)).find("forwarder_market_data_renewals_total 5\n") != std::string::npos);
    r.me_(oneLevel(1, 200, 1002));
    r.cycles(3);
    CHECK(snapOf(r).ticksReady);
    CHECK(ticksOf(r).back().version == 200);
    CHECK_FALSE(r.agent.stopped());
}

TEST_CASE("ForwarderAgentTest.withoutAMarketDataSubscriptionTheOrdersGoOn")
{
    Rig r;
    r.meT.refuseMarketData = true;
    r.bringUp();
    const std::int64_t session = r.meSession;
    CHECK(r.agent.meCommandSessionUsable());
    CHECK(0 == r.agent.notReadyMask());
    r.core_(dispatchFrame(create(1, 101)));
    r.cycles(3);
    CHECK(ofTemplate(r.meOffers(), 9).size() == 1);
    r.runLive(31 * SECOND, [] {}, 1);
    const ForwarderSnapshot snap = snapOf(r);
    CHECK_FALSE(snap.ticksReady);
    CHECK(snap.marketData.subscriptionFailures >= 6);
    CHECK_FALSE(snap.marketData.live);
    int logged = 0;
    r.log.drain([&](const LogRecord &line) {
        logged += LogLevel::ERROR == line.level && nullptr != std::strstr(line.text, "market data subscription refused") ? 1 : 0;
    });
    CHECK(logged > 0);
    r.meT.refuseMarketData = false;
    r.runLive(6 * SECOND, [] {}, 1);
    r.me_(oneLevel(1, 100, 1000));
    r.runLive(300 * MS, [] {}, 1);
    CHECK(snapOf(r).ticksReady);
    CHECK(ticksOf(r).back().version == 100);
    CHECK(r.meSession == session);
}

TEST_CASE("ForwarderAgentTest.aCommandSessionWithoutALeaderIsNotUsable")
{
    Rig r;
    CHECK_FALSE(r.agent.meCommandSessionUsable());
    r.bringUp();
    CHECK(r.agent.meCommandSessionUsable());
    // the leader is gone: the session waits for the next one, and the link stays BOUND
    r.meT.closedImages[ME_IMAGE] = true;
    r.cycles(3);
    REQUIRE(r.me.hasSession());
    REQUIRE(r.agent.meLink() == MeLink::BOUND);
    CHECK_FALSE( r.agent.meCommandSessionUsable() );
    r.meT.closedImages.clear();
    r.meT.pushNewLeader(r.meSession, 8, 1, ME_ENDPOINTS, 951);
    r.meTerm = 8;
    r.cycles(5);
    CHECK(r.agent.meCommandSessionUsable());
}

TEST_CASE("ForwarderAgentTest.anExchangeWithoutMarketsNeverSubscribesAgain")
{
    Rig r;
    r.bringUp();
    r.runLive(400 * SECOND);
    CHECK( r.agent.marketData().counters().renewals == 0 );
    CHECK(r.meT.subscriptionAdds == 1);
    CHECK(r.meT.marketDataAdds == 1);
    CHECK(snapOf(r).ticksNotReadyCondition == ticks_not_ready::NO_MARKET_NAMED);
    // what does show there: no publication of the leader at all
    r.meT.marketDataConnected = false;
    r.runLive(29 * SECOND);
    CHECK(snapOf(r).ticksNotReadyCondition == ticks_not_ready::NO_MARKET_NAMED);
    r.runLive(1500 * MS);
    CHECK(snapOf(r).ticksNotReadyCondition == ticks_not_ready::MARKET_DATA_DOWN_30S);
    CHECK(r.agent.marketData().counters().renewals == 0);
    r.meT.marketDataConnected = true;
    r.runLive(10 * MS);
    CHECK(snapOf(r).ticksNotReadyCondition == ticks_not_ready::NO_MARKET_NAMED);
}

TEST_CASE("ForwarderAgentTest.aStreamThatWasMuteFromTheStartIsUnknownAndNeverReady")
{
    // subscribed, connected, no frame: an exchange without markets, or a stream that brings nothing
    Rig r;
    int ready = 0;
    const auto look = [&] { ready += snapOf(r).ticksReady ? 1 : 0; };
    look();
    r.bringUp();
    look();
    r.runLive(120 * SECOND, look);
    CHECK( ready == 0 );
    const ForwarderSnapshot snap = snapOf(r);
    CHECK(snap.marketData.live);
    CHECK(snap.ticksNotReadyCondition == ticks_not_ready::NO_MARKET_NAMED);
    CHECK(renderPrometheus(snap).find("forwarder_ticks_unknown 1\n") != std::string::npos);
    CHECK(renderHealthJson(snap, false).find("\"ticksReady\":{\"ready\":false,\"market\":0,\"condition\":\"unknown_no_market_named\"}") !=
        std::string::npos);
    CHECK(0 == r.agent.notReadyMask()); // orders go out all the same
    r.me_(oneLevel(1, 100, 1000));
    r.cycles(3);
    CHECK(snapOf(r).ticksReady);
    CHECK(renderPrometheus(snapOf(r)).find("forwarder_ticks_unknown 0\n") != std::string::npos);
}

TEST_CASE("ForwarderAgentTest.aMarketTheCoreTradesMakesSilenceAReasonToSubscribeAgain")
{
    // the forwarder never saw a frame, but the core dispatches orders of market 3: there is a book somewhere
    Rig r;
    r.bringUp();
    r.core_(dispatchFrame(create(1, 101)));
    r.cycles(3);
    REQUIRE(r.agent.lastSentSeq() == 1);
    r.runLive(31 * SECOND, [] {}, 1);
    CHECK(r.agent.marketData().counters().renewals == 1);
    CHECK(snapOf(r).ticksNotReadyCondition == ticks_not_ready::MARKET_DATA_SILENT_30S);
}

TEST_CASE("ForwarderAgentTest.aFloodOfMarketDataHoldsUpNoOrder")
{
    // 10,000 market data frames and one order arrive together. The order is at the ME before the iteration reads any
    // of them, and the iteration reads 64: the next order waits for no more than that.
    Rig r;
    r.bringUp();
    r.me_(oneLevel(1, 100, 1000));
    r.cycles(2);
    for (int i = 0; i < 10'000; i++)
    {
        r.me_(moveBestBid(1, 100 + i, 101 + i, 1000, 1000 + 1));
    }
    r.core_(dispatchFrame(create(1, 101)));
    r.meT.marketDataLeftAtOffer = -1;
    r.cycle();
    REQUIRE(ofTemplate(r.meOffers(), 9).size() == 1);
    CHECK( r.meT.marketDataLeftAtOffer == 10'000 );
    CHECK(r.meT.marketData.size() == 10'000 - Agent::MARKET_DATA_POLL_LIMIT);
    CHECK(r.meT.maxMarketDataPerPoll == Agent::MARKET_DATA_POLL_LIMIT);
}

// ---------------------------------------------------------------- the core's start check

namespace {

constexpr Check CHECK_A{ 3, 1'700'000'000'000'000LL };
constexpr Check CHECK_B{ 4, 1'700'000'009'000'000LL };

std::vector<Check> asksOf(const Rig &r)
{
    std::vector<Check> out;
    for (const Offered &o : ofTemplate(r.meOffers(), 11))
    {
        out.push_back(decode11(o.payload));
    }
    return out;
}

std::vector<Report83> reportsOf(const Rig &r)
{
    std::vector<Report83> out;
    for (const Offered &o : r.coreOffers(83))
    {
        out.push_back(decode83(o.payload));
    }
    return out;
}

// Every line above INFO, and every line that speaks of a start check.
std::vector<std::string> startCheckLines(Rig &r)
{
    std::vector<std::string> out;
    r.log.drain([&](const LogRecord &line) {
        if (LogLevel::INFO != line.level || nullptr != std::strstr(line.text, "start check"))
        {
            out.push_back(line.text);
        }
    });
    return out;
}

void meReconnects(Rig &r)
{
    r.meT.pushSessionEvent(0, r.meSession, r.meTerm, 0, cc::EventCode::CLOSED, "closed", ME_IMAGE);
    r.cycles(3);
    REQUIRE(r.agent.meLink() == MeLink::DOWN);
    r.runFor(1500 * MS);
    REQUIRE(r.me.isConnected());
}

}

TEST_CASE("ForwarderAgentTest.startCheckIsAskedAndReportedEverySecondUntilItEnds")
{
    Rig r;
    r.bringUp();
    startCheckLines(r);
    r.runLive(2 * SECOND);
    CHECK(asksOf(r).empty()); // no 120 with a check: nothing is asked
    r.core_(startCheckState({ CHECK_A }));
    r.cycles(2);
    REQUIRE(asksOf(r).size() == 1);
    CHECK(asksOf(r)[0] == CHECK_A);
    CHECK(reportsOf(r).empty()); // no head is known before the ME answers
    CHECK(snapOf(r).startCheckOpen);
    r.me_(journalHead(CHECK_A, 40));
    r.cycles(2);
    REQUIRE(reportsOf(r).size() == 1);
    CHECK(reportsOf(r)[0].entries == 1);
    CHECK(reportsOf(r)[0].check == CHECK_A);
    CHECK(reportsOf(r)[0].value == 40);
    // the next question a second later; its answer, not the old head, is what the next report carries
    r.runLive(1100 * MS);
    REQUIRE(asksOf(r).size() == 2);
    CHECK(reportsOf(r).size() == 1);
    r.me_(journalHead(CHECK_A, 45));
    r.cycles(2);
    REQUIRE(reportsOf(r).size() == 2);
    CHECK(reportsOf(r)[1].value == 45);
    CHECK(reportsOf(r)[1].correlationId != reportsOf(r)[0].correlationId);
    // the end: no question, no report, a late answer dropped
    r.core_(startCheckState({}, 0));
    r.cycles(2);
    r.me_(journalHead(CHECK_A, 46));
    r.runLive(3 * SECOND);
    CHECK(asksOf(r).size() == 2);
    CHECK(reportsOf(r).size() == 2);
    CHECK(r.agent.counters().startCheckAnswersDropped == 1);
    CHECK_FALSE(snapOf(r).startCheckOpen);
    CHECK(startCheckLines(r).empty()); // under 5 s: not a line
    CHECK(r.agent.ready());
}

TEST_CASE("ForwarderAgentTest.startCheckOverFiveSecondsIsLoggedOnce")
{
    Rig r;
    r.bringUp();
    startCheckLines(r);
    r.core_(startCheckState({ CHECK_A }));
    r.runLive(4900 * MS);
    CHECK(startCheckLines(r).empty());
    r.runLive(10 * SECOND);
    const auto lines = startCheckLines(r);
    REQUIRE(lines.size() == 1);
    CHECK(lines[0].find("start check of core term 3") != std::string::npos);
    CHECK(lines[0].find("has not answered") != std::string::npos);
    CHECK(reportsOf(r).empty()); // an ME that does not answer is never answered for
    CHECK(asksOf(r).size() >= 14);
}

// After a stop of the whole core the operator's part stays open for as long as it takes. The ME can lose entries in that
// time too, so its head goes on being asked and reported, whatever parts the core names.
TEST_CASE("ForwarderAgentTest.startCheckGoesOnWhileOnlyTheOperatorOrAnUnknownPartIsOpen")
{
    for (const std::uint8_t open : { 4, 8, 0x80 })
    {
        CAPTURE(static_cast<int>(open));
        Rig r;
        r.bringUp();
        startCheckLines(r);
        r.core_(startCheckState({ CHECK_A }, 7));
        r.cycles(2);
        r.me_(journalHead(CHECK_A, 40));
        r.cycles(2);
        REQUIRE(reportsOf(r).size() == 1);
        r.core_(startCheckState({ CHECK_A }, open));
        for (std::size_t n = 2; n <= 9; ++n)
        {
            r.runLive(1100 * MS);
            REQUIRE(asksOf(r).size() == n);
            r.me_(journalHead(CHECK_A, 40));
            r.cycles(2);
            REQUIRE(reportsOf(r).size() == n);
        }
        CHECK(snapOf(r).startCheckOpen);
        CHECK(r.agent.ready());
        CHECK(r.agent.coreLink() == CoreLink::REGISTERED);
        const auto lines = startCheckLines(r);
        REQUIRE(lines.size() == 1);
        CHECK((lines[0].find("answered head 40; waiting for operator") != std::string::npos) == (4 == open));
        // his pass closes the check
        r.core_(startCheckState({}, 0));
        r.runLive(3 * SECOND);
        CHECK(asksOf(r).size() == 9);
        CHECK_FALSE(snapOf(r).startCheckOpen);
    }
}

TEST_CASE("ForwarderAgentTest.startCheckAsksTheNewMeLeaderAndDropsTheOldOnesAnswer")
{
    Rig r;
    r.bringUp();
    r.core_(startCheckState({ CHECK_A }));
    r.cycles(2);
    REQUIRE(asksOf(r).size() == 1);
    r.meT.pushNewLeader(r.meSession, 8, 1, ME_ENDPOINTS, 951);
    r.meTerm = 8;
    r.cycles(5);
    CHECK(asksOf(r).size() == 2); // at once, not a second after the first
    r.meT.pushAppMessage(r.meSession, journalHead(CHECK_A, 40), ME_IMAGE, 7); // the old leader's late answer
    r.cycles(2);
    const std::size_t reportsAfterTheOldAnswer = reportsOf(r).size();
    CHECK( reportsAfterTheOldAnswer == 0 );
    r.meT.pushAppMessage(r.meSession, journalHead(CHECK_A, 38), 951, 8);
    r.cycles(2);
    REQUIRE(reportsOf(r).size() == 1);
    CHECK(reportsOf(r)[0].value == 38);
}

TEST_CASE("ForwarderAgentTest.startCheckSurvivesAnMeReconnectAndWaitsForTheEpoch")
{
    Rig r;
    r.bringUp();
    r.core_(startCheckState({ CHECK_A }));
    r.cycles(2);
    REQUIRE(asksOf(r).size() == 1);
    meReconnects(r);
    r.cycles(20);
    CHECK(asksOf(r).size() == 1);                  // connected, but the epoch is not verified: not asked
    r.me_(journalHead(CHECK_A, 99));               // and nothing such a session says is taken
    r.cycles(2);
    CHECK(reportsOf(r).empty());
    r.me_(heartbeat(EPOCH));
    r.cycles(3);
    REQUIRE(r.agent.meLink() == MeLink::BOUND);
    REQUIRE(asksOf(r).size() == 2);
    r.me_(journalHead(CHECK_A, 41));
    r.cycles(2);
    REQUIRE(reportsOf(r).size() == 1);
    CHECK(reportsOf(r)[0].value == 41);
}

TEST_CASE("ForwarderAgentTest.startCheckAfterACoreReconnectWaitsForItsOwnState")
{
    Rig r;
    r.bringUp();
    r.core_(startCheckState({ CHECK_A }));
    r.cycles(2);
    REQUIRE(asksOf(r).size() == 1);
    r.coreT.pushSessionEvent(0, r.coreSession, r.coreTerm, 0, cc::EventCode::CLOSED, "closed", CORE_IMAGE);
    r.cycles(3);
    r.me_(journalHead(CHECK_A, 40)); // the answer comes while the core session is gone
    r.runFor(2500 * MS);
    REQUIRE(r.core.isConnected());
    CHECK(asksOf(r).size() == 1);
    r.acceptRegistration();
    r.cycles(5);
    CHECK(reportsOf(r).empty()); // the head of before the reconnect is not sent
    r.core_(startCheckState({ CHECK_A })); // the reply to the registration names the check again
    r.cycles(2);
    REQUIRE(asksOf(r).size() == 2);
    r.me_(journalHead(CHECK_A, 42));
    r.cycles(2);
    REQUIRE(reportsOf(r).size() == 1);
    CHECK(reportsOf(r)[0].value == 42);
}

TEST_CASE("ForwarderAgentTest.startCheckOfAnEndedCoreTermIsNotAskedAgain")
{
    Rig r;
    r.bringUp();
    r.core_(startCheckState({ CHECK_A }));
    r.cycles(2);
    const std::size_t before = asksOf(r).size();
    REQUIRE(before == 1);
    r.coreT.pushNewLeader(r.coreSession, 4, 1, CORE_ENDPOINTS, 901);
    r.coreTerm = 4;
    r.runFor(1500 * MS);
    const std::size_t asksAfterTheTermEnded = asksOf(r).size() - before;
    CHECK( asksAfterTheTermEnded == 0 );
    // the new leader's state in the same poll as its first frames is not lost with the old term's
    r.coreT.pushAppMessage(r.coreSession, startCheckState({ CHECK_A, CHECK_B }), 901, 4);
    r.cycles(2);
    REQUIRE(asksOf(r).size() == before + 1);
    CHECK(asksOf(r).back() == CHECK_B);
}

TEST_CASE("ForwarderAgentTest.startCheckStateBehindTheNewLeaderEventIsKept")
{
    Rig r;
    r.bringUp();
    r.coreT.pushNewLeader(r.coreSession, 4, 1, CORE_ENDPOINTS, 901);
    r.coreTerm = 4;
    r.coreT.pushAppMessage(r.coreSession, startCheckState({ CHECK_B }), 901, 4); // one batch with the event
    r.cycles(5);
    REQUIRE(asksOf(r).size() == 1);
    CHECK(asksOf(r)[0] == CHECK_B);
    r.me_(journalHead(CHECK_B, 50));
    r.cycles(3);
    CHECK(reportsOf(r).empty()); // not registered with the new leader yet: the answer waits
    r.coreT.pushAppMessage(r.coreSession,
        adminAck(decode80(r.coreOffers(80).back().payload).correlationId, money::AdminResult::ACCEPTED), 901, 4);
    r.cycles(5);
    REQUIRE(r.agent.coreLink() == CoreLink::REGISTERED);
    REQUIRE(reportsOf(r).size() == 1);
    CHECK(reportsOf(r)[0].check == CHECK_B);
    CHECK(reportsOf(r)[0].value == 50);
}

TEST_CASE("ForwarderAgentTest.aNewerStartCheckReplacesTheOneBeingAnswered")
{
    Rig r;
    r.bringUp();
    r.core_(startCheckState({ CHECK_A }));
    r.cycles(2);
    REQUIRE(asksOf(r).size() == 1);
    r.core_(startCheckState({ CHECK_A, CHECK_B })); // two checks open: only the newest is asked for
    r.me_(journalHead(CHECK_A, 40));                // the older one's answer is under way
    r.cycles(3);
    REQUIRE(asksOf(r).size() == 2);
    CHECK(asksOf(r)[1] == CHECK_B);
    CHECK(std::none_of(reportsOf(r).begin(), reportsOf(r).end(), [](const Report83 &x) { return x.check == CHECK_B; }));
    const std::size_t before = reportsOf(r).size();
    r.me_(journalHead(CHECK_B, 41));
    r.cycles(2);
    const auto reports = reportsOf(r);
    REQUIRE(reports.size() == before + 1);
    CHECK(reports.back().entries == 1);
    CHECK(reports.back().check == CHECK_B);
    CHECK(reports.back().value == 41);
}

TEST_CASE("ForwarderAgentTest.aStartCheckOfTheSameTermAndAnotherTimeIsAnotherCheck")
{
    Rig r;
    r.bringUp();
    const Check again{ CHECK_A.term, CHECK_A.timeUs + 5 };
    r.core_(startCheckState({ CHECK_A }));
    r.cycles(2);
    r.core_(startCheckState({ again }));
    r.cycles(2);
    REQUIRE(asksOf(r).size() == 2);
    CHECK(asksOf(r)[1] == again);
    r.me_(journalHead(CHECK_A, 40));
    r.cycles(2);
    CHECK(reportsOf(r).empty());
    r.me_(journalHead(again, 41));
    r.cycles(2);
    REQUIRE(reportsOf(r).size() == 1);
    CHECK(reportsOf(r)[0].check == again);
}

TEST_CASE("ForwarderAgentTest.startCheckGoesOnWhileTheFeedIsHaltedWithCoreBehind")
{
    // whatever proved it, UNKNOWN_MARKET (4) included
    for (const auto cause : { money::CoreBehindCause::MONEY_AHEAD, money::CoreBehindCause::UNKNOWN_MARKET })
    {
        CAPTURE(static_cast<int>(cause));
        Rig r;
        r.bringUp();
        // CORE_BEHIND without a check: there is nothing to answer
        r.core_(admission(0, 1, 1u << 10));
        r.core_(startCheckState({}, 0, 0, cause));
        r.runLive(2 * SECOND);
        CHECK(asksOf(r).empty());
        // a check opened in that state is answered like any other, and ends only by the core's word
        r.core_(startCheckState({ CHECK_A }, 1, 1, cause));
        r.cycles(2);
        REQUIRE(asksOf(r).size() == 1);
        r.me_(journalHead(CHECK_A, 40));
        r.cycles(2);
        CHECK(reportsOf(r).size() == 1);
        r.runLive(1100 * MS);
        CHECK(asksOf(r).size() == 2);
        CHECK_FALSE(r.agent.stopReason().set());
    }
}

TEST_CASE("ForwarderAgentTest.startCheckRetriesARefusedOfferOnBothSides")
{
    Rig r;
    r.bringUp();
    mePublication(r, "10.0.1.1:9102").p->scriptedResults.push_back(client::OFFER_BACK_PRESSURED);
    r.core_(startCheckState({ CHECK_A }));
    r.cycles(3);
    REQUIRE(asksOf(r).size() == 1);
    for (auto &p : r.coreT.publications)
    {
        p.scriptedResults.push_back(client::OFFER_BACK_PRESSURED);
    }
    r.me_(journalHead(CHECK_A, 40));
    r.cycles(3);
    REQUIRE(reportsOf(r).size() == 1);
    CHECK(reportsOf(r)[0].value == 40);
    CHECK(r.agent.counters().startCheckAsked == 1);
    CHECK(r.agent.counters().startCheckReported == 1);
}

TEST_CASE("ForwarderAgentTest.startCheckFramesOffTheirExactShapeHalt")
{
    for (const bool core : { true, false })
    {
        CAPTURE(core);
        Rig r;
        r.bringUp();
        Bytes frame = core ? startCheckState({ CHECK_A }) : journalHead(CHECK_A, 1);
        frame.push_back(0);
        core ? r.core_(frame) : r.me_(frame);
        r.cycles(3);
        CHECK(r.agent.stopped());
        CHECK(r.agent.stopReason().exitCode == EXIT_CONFIG);
        CHECK(std::string(r.agent.stopReason().code) == "F11_UNKNOWN_FRAME");
    }
}

TEST_CASE("ForwarderAgentTest.eachLinkStampsTheVersionItsEngineWrites")
{
    const auto version = [](const Offered &o) { return static_cast<int>(o.payload[6] | (o.payload[7] << 8)); };
    const auto next = [](Bytes frame) {
        frame[6]++;
        return frame;
    };
    const int lowest = MONEY_WIRE_LOWEST.value;
    const int lowestOrder = ORDER_WIRE_LOWEST.value;
    AgentSettings settings = agentSettings();
    settings.newestMoneyWire = cluster_tools::domain::MoneyWire{ static_cast<std::uint16_t>(lowest + 1) };
    settings.newestOrderWire = cluster_tools::domain::OrderWire{ static_cast<std::uint16_t>(lowestOrder + 1) };
    Rig r(settings);
    r.bringUp();
    CHECK(version(r.coreOffers(80).back()) == lowest);

    // the core writes the next version, the ME does not
    r.core_(next(startCheckState({ CHECK_A })));
    r.cycles(2);
    REQUIRE(ofTemplate(r.meOffers(), 11).size() == 1);
    CHECK(version(ofTemplate(r.meOffers(), 11).back()) == lowestOrder);
    r.me_(journalHead(CHECK_A, 40));
    r.cycles(2);
    REQUIRE(r.coreOffers(83).size() == 1);
    CHECK(version(r.coreOffers(83).back()) == lowest + 1);

    // the ME follows; the core falls back to the version of its last frame
    r.me_(next(heartbeat(EPOCH)));
    r.core_(startCheckState({ CHECK_A }));
    r.runLive(1100 * MS);
    r.me_(next(heartbeat(EPOCH)));
    r.core_(batchFrame({ create(1, 1001) }));
    r.cycles(3);
    REQUIRE(ofTemplate(r.meOffers(), 9).size() == 1);
    CHECK(version(ofTemplate(r.meOffers(), 9).back()) == lowestOrder + 1);

    // a new core session registers with the lowest version, whatever the last one spoke
    r.core_(next(startCheckState({ CHECK_A })));
    r.cycles(2);
    const std::size_t registrations = r.coreOffers(80).size();
    r.coreT.pushSessionEvent(0, r.coreSession, r.coreTerm, 0, cc::EventCode::CLOSED, "closed", CORE_IMAGE);
    r.runFor(2500 * MS);
    REQUIRE(r.coreOffers(80).size() > registrations);
    CHECK(version(r.coreOffers(80).back()) == lowest);
    CHECK_FALSE(r.agent.stopReason().set());
}

// ---- no session for the commands at the ME: the core session ends after 6 s

namespace {

std::size_t coreCloses(const Rig &r) { return countFrames(r.coreT, cc::SessionCloseRequest::sbeTemplateId()); }

// Every ME member stops: the session's image closes, no member answers a connect.
void matchGoes(Rig &r)
{
    r.meT.deadEndpoints = { "10.0.1.1", "10.0.1.2", "10.0.1.3" };
    for (auto &p : r.meT.publications)
    {
        p.connected = false;
    }
    r.meT.closedImages[ME_IMAGE] = true;
    r.cycle();
    REQUIRE_FALSE(r.me.isConnected());
}

// The ME serves again: runs until the forwarder's session on it is open. Its epoch is not known yet.
void matchAnswers(Rig &r)
{
    r.meT.deadEndpoints.clear();
    r.meT.closedImages.clear();
    for (auto &p : r.meT.publications)
    {
        p.connected = true;
    }
    for (int i = 0; i < 20'000 && !r.me.isConnected(); i++)
    {
        r.cycle();
    }
    REQUIRE(r.me.isConnected());
}

void matchReturns(Rig &r)
{
    matchAnswers(r);
    r.me_(heartbeat(EPOCH));
    r.cycles(2);
    REQUIRE(r.agent.meLink() == MeLink::BOUND);
}

std::vector<std::int64_t> commandIds(const Rig &r)
{
    std::vector<std::int64_t> ids;
    for (const Offered &o : ofTemplate(r.meOffers(), 9))
    {
        ids.push_back(commandIdHighOf(o.payload));
    }
    return ids;
}

}

TEST_CASE("ForwarderAgentTest.noMatchSessionForSixSecondsEndsTheCoreSession")
{
    Rig r;
    r.bringUp();
    matchGoes(r);
    r.runFor(5900 * MS); // the client gives the session up after 5 s: the clock goes on
    CHECK(r.agent.coreLink() == CoreLink::REGISTERED);
    CHECK(coreCloses(r) == 0);
    r.runFor(150 * MS);
    const std::size_t closesAfterSixSeconds = coreCloses(r);
    CHECK(closesAfterSixSeconds == 1);
    CHECK(r.agent.coreLink() == CoreLink::DOWN);
    CHECK_FALSE(r.core.isConnected());
    const std::uint64_t cycles = r.core.counters().connectCycles;
    const std::size_t registers = r.coreOffers(80).size();
    r.runFor(20 * SECOND);
    CHECK_FALSE(r.agent.stopped());
    CHECK(r.core.counters().connectCycles == cycles); // no core session without a match session
    CHECK(coreCloses(r) == 1);
    CHECK((r.agent.notReadyMask() & not_ready::CORE_NOT_REGISTERED) != 0);

    matchReturns(r);
    r.cycles(50);
    REQUIRE(r.core.isConnected());
    REQUIRE(r.coreOffers(80).size() == registers + 1);
    CHECK(decode80(r.coreOffers(80).back().payload).sourceEpoch == EPOCH);
    r.acceptRegistration();
    r.goLive();
    CHECK_FALSE(r.agent.stopReason().set());
}

TEST_CASE("ForwarderAgentTest.aMatchSessionWithoutItsEpochDoesNotBringTheCoreSessionBack")
{
    Rig r;
    r.bringUp();
    matchGoes(r);
    r.runFor(6100 * MS);
    REQUIRE(r.agent.coreLink() == CoreLink::DOWN);
    const std::uint64_t cycles = r.core.counters().connectCycles;
    matchAnswers(r);
    r.cycles(500);
    CHECK(r.agent.meLink() == MeLink::UNVERIFIED);
    CHECK(r.core.counters().connectCycles == cycles);
    r.me_(heartbeat(EPOCH));
    r.cycles(50);
    CHECK(r.core.isConnected());
}

TEST_CASE("ForwarderAgentTest.aQuietMatchSessionKeepsTheCoreSession")
{
    Rig r;
    r.bringUp();
    const std::int64_t end = r.coreT.now + 60 * SECOND;
    while (r.coreT.now < end) // not one frame from the ME: the session's own state decides, never what arrives on it
    {
        r.runFor(100 * MS);
        r.answerProbes();
    }
    CHECK(r.me.isConnected());
    CHECK(coreCloses(r) == 0);
    CHECK(r.agent.coreLink() == CoreLink::REGISTERED);
    CHECK(r.core.counters().sessionsOpened == 1);
    CHECK(r.coreOffers(80).size() == 1);
}

TEST_CASE("ForwarderAgentTest.aMatchLeaderChangeKeepsTheCoreSession")
{
    Rig r;
    r.bringUp();
    std::int32_t image = ME_IMAGE;
    int change = 0;
    // a rolling update: one leader change after another, at the slow end of the usual (2.7 s) and well above it
    for (const std::int64_t duration : { 2700 * MS, 4500 * MS, 2700 * MS })
    {
        CAPTURE(duration);
        change++;
        r.meT.closedImages[image] = true;
        r.meT.deadEndpoints = { "10.0.1.1", "10.0.1.2", "10.0.1.3" }; // no leader: a connect gets no answer either
        r.runFor(duration);
        REQUIRE_FALSE(r.me.isConnected());
        r.meT.deadEndpoints.clear();
        image++;
        r.meT.pushNewLeader(r.meSession, ++r.meTerm, change % 3, ME_ENDPOINTS, image);
        r.cycles(5);
        CHECK(r.me.isConnected());
        CHECK(r.me.counters().sessionsOpened == 1); // the same session, no reconnect
        CHECK(coreCloses(r) == 0);
        CHECK(r.agent.coreLink() == CoreLink::REGISTERED);
        CHECK(r.agent.resync().counters().resyncs[2] == static_cast<std::uint64_t>(change)); // T2
        r.runFor(SECOND);
        CHECK(coreCloses(r) == 0);
    }
    CHECK(r.core.counters().sessionsOpened == 1);
}

TEST_CASE("ForwarderAgentTest.aMatchSessionClosedByTheMeStartsTheSameClock")
{
    Rig r;
    r.bringUp();
    SUBCASE("the ME stays away")
    {
        r.autoAnswerMe = false;
        r.meT.pushSessionEvent(0, r.meSession, r.meTerm, 0, cc::EventCode::CLOSED, "closed", ME_IMAGE);
        r.runFor(5900 * MS);
        CHECK(coreCloses(r) == 0);
        CHECK(r.agent.coreLink() == CoreLink::REGISTERED);
        r.runFor(150 * MS);
        CHECK(coreCloses(r) == 1);
        CHECK(r.agent.coreLink() == CoreLink::DOWN);
    }
    SUBCASE("the ME serves on: a new session in time")
    {
        r.meT.pushSessionEvent(0, r.meSession, r.meTerm, 0, cc::EventCode::CLOSED, "closed", ME_IMAGE);
        r.cycles(2);
        REQUIRE_FALSE(r.me.isConnected());
        matchReturns(r);
        r.runFor(7 * SECOND);
        CHECK(coreCloses(r) == 0);
        CHECK(r.agent.coreLink() == CoreLink::REGISTERED);
    }
}

TEST_CASE("ForwarderAgentTest.aFlappingMatchSessionEndsAndReturnsTheCoreSessionEachTime")
{
    Rig r;
    r.bringUp();
    for (int i = 1; i <= 6; i++)
    {
        const std::size_t closes = coreCloses(r);
        for (int shortAbsence = 0; shortAbsence < 3; shortAbsence++) // 13.5 s in all: every absence starts at 0
        {
            r.meT.closedImages[ME_IMAGE] = true;
            r.runFor(4500 * MS);
            REQUIRE_FALSE(r.me.isConnected());
            r.meT.closedImages.clear();
            r.meT.pushNewLeader(r.meSession, ++r.meTerm, 0, ME_ENDPOINTS, ME_IMAGE);
            r.cycles(5);
            REQUIRE(r.me.isConnected());
        }
        CHECK(coreCloses(r) == closes);
        matchGoes(r);
        r.runFor(6500 * MS);
        CHECK(coreCloses(r) == closes + 1);
        CHECK(r.agent.coreLink() == CoreLink::DOWN);
        matchReturns(r);
        r.cycles(50);
        r.acceptRegistration();
        r.goLive();
        REQUIRE_FALSE(r.agent.stopped());
        CHECK(r.core.counters().sessionsOpened == r.core.counters().sessionsClosed + 1);
    }
    CHECK(r.agent.registrar()->counters().closesWhilePending == 0);
}

TEST_CASE("ForwarderAgentTest.pendingDispatchesAfterTheReturnComeFromTheCoreOnly")
{
    Rig r;
    r.bringUp();
    r.core_(batchFrame({ create(1, 101), create(2, 102) }));
    r.cycles(5);
    REQUIRE(commandIds(r) == std::vector<std::int64_t>{ 101, 102 }); // under way when the match session ends
    matchGoes(r);
    r.core_(batchFrame({ create(3, 103), create(4, 104) }));
    r.runFor(SECOND);
    REQUIRE(r.agent.ring().depth() == 2); // never offered
    r.runFor(5200 * MS);
    CHECK(r.agent.ring().depth() == 0);
    // the other forwarder settles 101 and 103 while this one is away: only the core knows
    r.runFor(5 * SECOND);
    matchReturns(r);
    r.cycles(20);
    const std::vector<std::int64_t> beforeTheCoreAnswered = commandIds(r);
    CHECK(beforeTheCoreAnswered == std::vector<std::int64_t>{ 101, 102 });
    r.acceptRegistration();
    r.goLive(4, { create(2, 102), create(4, 104) });
    r.cycles(5);
    CHECK(commandIds(r) == std::vector<std::int64_t>{ 101, 102, 102, 104 });
    r.core_(dispatchFrame(create(5, 105)));
    r.cycles(5);
    CHECK(commandIds(r).back() == 105);
}

TEST_CASE("ForwarderAgentTest.startCheckIsAnsweredAfterAnAbsenceOfMatch")
{
    Rig r;
    r.bringUp();
    r.core_(startCheckState({ CHECK_A })); // opens while match is there, unanswered
    r.cycles(2);
    REQUIRE(asksOf(r).size() == 1);
    matchGoes(r);
    r.runFor(6200 * MS);
    CHECK_FALSE(r.agent.startCheck().open());
    matchReturns(r);
    r.cycles(50);
    r.acceptRegistration(1, 1u << 9); // the core still waits for the check
    CHECK(asksOf(r).size() == 1);
    r.core_(startCheckState({ CHECK_A, CHECK_B })); // the reply to the registration: another check came meanwhile
    r.cycles(2);
    REQUIRE(asksOf(r).size() == 2);
    r.me_(journalHead(CHECK_B, 40));
    r.cycles(2);
    REQUIRE(reportsOf(r).size() == 1);
    CHECK(reportsOf(r)[0].check == CHECK_B);
    CHECK(reportsOf(r)[0].value == 40);
}

TEST_CASE("ForwarderAgentTest.theEndOfTheCoreSessionIsRetriedUntilTheCoreTakesIt")
{
    Rig r;
    r.bringUp();
    matchGoes(r);
    r.runFor(5950 * MS);
    REQUIRE(coreCloses(r) == 0);
    corePublication(r).p->scriptedResults.assign(100, client::OFFER_BACK_PRESSURED);
    r.runFor(80 * MS);
    CHECK(r.core.isConnected()); // refused: the session is kept and the request offered again
    r.runFor(200 * MS);
    CHECK(coreCloses(r) == 1);
    CHECK(r.agent.coreLink() == CoreLink::DOWN);
}

TEST_CASE("ForwarderAgentTest.theCoreSessionEndsAtTheNewCoreLeader")
{
    Rig r;
    r.bringUp();
    matchGoes(r);
    r.runFor(5900 * MS);
    r.coreT.closedImages[CORE_IMAGE] = true; // the core elects a leader while the 6 s run out
    r.runFor(500 * MS);
    CHECK(coreCloses(r) == 0);
    r.coreT.pushNewLeader(r.coreSession, 4, 1, CORE_ENDPOINTS, CORE_IMAGE + 1);
    r.coreTerm = 4;
    r.cycles(10);
    CHECK(coreCloses(r) == 1);
    CHECK(r.agent.coreLink() == CoreLink::DOWN);
    CHECK(r.core.leadershipTermId() == 4);
}

TEST_CASE("ForwarderAgentTest.aCoreSessionLostWithoutMatchIsNotReplaced")
{
    Rig r;
    r.bringUp();
    matchGoes(r);
    r.core_(batchFrame({ create(1, 101) }));
    r.runFor(500 * MS);
    REQUIRE(r.agent.ring().depth() == 1);
    r.autoAnswerCore = false;
    r.coreT.pushSessionEvent(0, r.coreSession, r.coreTerm, 0, cc::EventCode::CLOSED, "closed", CORE_IMAGE);
    r.runFor(5700 * MS);
    CHECK(r.agent.coreLink() == CoreLink::DOWN);
    CHECK(r.agent.ring().depth() == 0);
    const std::uint64_t cycles = r.core.counters().connectCycles;
    r.runFor(10 * SECOND);
    CHECK(r.core.counters().connectCycles == cycles);
    r.autoAnswerCore = true;
    matchReturns(r);
    r.cycles(50);
    r.acceptRegistration();
    r.goLive(1, { create(1, 101) });
    r.cycles(5);
    CHECK(commandIds(r) == std::vector<std::int64_t>{ 101 });
}

TEST_CASE("ForwarderAgentTest.aMarketAddedWhileRunningTicksOnTheSameSessions")
{
    Rig r;
    r.bringUp();
    r.me_(oneLevel(5, 100, 1000));
    r.cycles(2);
    REQUIRE(1 == ticksOf(r).size());
    const auto before = snapOf(r);
    r.me_(oneLevel(6, 111, 1001));
    r.cycles(2);
    const auto ticks = ticksOf(r);
    REQUIRE(2 == ticks.size());
    CHECK(6 == ticks.back().market);
    const auto after = snapOf(r);
    CHECK(6 == after.highestMarket);
    CHECK(0 == after.bookForeignMarket);
    CHECK(100 == after.books[4].version);
    CHECK(before.core.sessionsOpened == after.core.sessionsOpened);
    CHECK(before.me.sessionsOpened == after.me.sessionsOpened);
    CHECK(before.registrationAccepted == after.registrationAccepted);
    CHECK(after.ready == before.ready);
}

// ---- executeBeforeUs: what the core wrote is what the ME gets, on every path

namespace {

Dispatch limited(std::int64_t seq, std::int64_t orderId, std::int64_t executeBeforeUs)
{
    Dispatch d = create(seq, orderId);
    d.timeInForce = 1; // IOC
    d.executeBeforeUs = executeBeforeUs;
    return d;
}

using Limits = std::vector<std::pair<std::int64_t, std::int64_t>>;

// {commandIdHigh, executeBeforeUs} of every command the ME was offered, read from the bytes: the last 8 of the block
Limits limitsOffered(const Rig &r)
{
    Limits out;
    for (const Offered &o : ofTemplate(r.meOffers(), 9))
    {
        REQUIRE(o.payload.size() == codec::DURABLE_COMMAND_FRAME_LENGTH);
        std::int64_t value = 0;
        std::memcpy(&value, o.payload.data() + o.payload.size() - 8, 8);
        out.emplace_back(commandIdHighOf(o.payload), value);
    }
    return out;
}

constexpr std::int64_t LIMIT_A = 1'700'000'010'000'001;
constexpr std::int64_t LIMIT_B = 1'700'000'010'000'777;

}

TEST_CASE("ForwarderAgentTest.executeBeforeUsIsCopiedFromASingleDispatchAndABatch")
{
    Rig r;
    r.bringUp();
    r.core_(dispatchFrame(limited(1, 101, LIMIT_A)));
    r.core_(dispatchFrame(limited(2, 102, 0)));
    r.cycles(3);
    CHECK(limitsOffered(r) == Limits{ { 101, LIMIT_A }, { 102, 0 } });
    // a value the core never writes is the ME's to refuse, not the forwarder's to repair
    r.core_(batchFrame({ limited(3, 103, LIMIT_B), limited(4, 104, 0), limited(5, 105, -7), limited(6, 106, LIMIT_A) }));
    r.cycles(5);
    CHECK(limitsOffered(r) == Limits{ { 101, LIMIT_A }, { 102, 0 }, { 103, LIMIT_B }, { 104, 0 }, { 105, -7 }, { 106, LIMIT_A } });
}

TEST_CASE("ForwarderAgentTest.everyEntryOfABatchKeepsItsOwnExecuteBeforeUs")
{
    Rig r;
    r.bringUp();
    std::vector<Dispatch> entries;
    Limits want;
    for (std::int64_t i = 0; i < 64; i++) // a full batch, no two entries alike
    {
        entries.push_back(limited(1 + i, 101 + i, LIMIT_A + 1'000 * i));
        want.emplace_back(101 + i, LIMIT_A + 1'000 * i);
    }
    r.core_(batchFrame(entries));
    r.cycles(5);
    CHECK(limitsOffered(r) == want);
}

TEST_CASE("ForwarderAgentTest.aDispatchWithoutTheFieldIsRefusedNotSentWithoutALimit")
{
    // A core whose 104 and 105 end at expectedOldRemaining (block 89): 0 would mean "no limit" to the ME, so nothing
    // of such a frame is sent; it is counted and the core is asked again.
    Rig r;
    r.bringUp();
    const std::uint16_t oldBlock = 89;
    Bytes single = dispatchFrame(limited(1, 101, LIMIT_A));
    single.resize(8 + oldBlock);
    std::memcpy(single.data(), &oldBlock, 2);
    r.core_(single);
    r.cycles(3);
    CHECK(ofTemplate(r.meOffers(), 9).empty());
    CHECK(r.agent.counters().coreMalformed == 1);
    CHECK(r.agent.resync().counters().resyncs[6] == 1);

    Bytes batch = batchFrame({ limited(2, 102, LIMIT_A), limited(3, 103, LIMIT_B) });
    Bytes old(batch.begin(), batch.begin() + 12);
    std::memcpy(old.data() + 8, &oldBlock, 2);
    for (std::size_t i = 0; i < 2; i++)
    {
        const auto entry = batch.begin() + static_cast<std::ptrdiff_t>(12 + i * 97);
        old.insert(old.end(), entry, entry + oldBlock);
    }
    r.core_(old);
    r.cycles(3);
    CHECK(ofTemplate(r.meOffers(), 9).empty());
    CHECK(r.agent.counters().coreMalformed == 2);
    CHECK(r.agent.resync().counters().resyncs[6] == 2);
}

TEST_CASE("ForwarderAgentTest.executeBeforeUsIsCopiedFromThePendingPageAfterRegistration")
{
    Rig r;
    r.connectBoth();
    r.acceptRegistration();
    // long past by the forwarder's clock or not: it does not look
    r.goLive(3, { limited(1, 101, 1), limited(2, 102, 0), limited(3, 103, LIMIT_B) });
    r.cycles(5);
    CHECK(limitsOffered(r) == Limits{ { 101, 1 }, { 102, 0 }, { 103, LIMIT_B } });
}

TEST_CASE("ForwarderAgentTest.aRepeatedDispatchCarriesTheSameExecuteBeforeUs")
{
    const std::vector<Dispatch> pending = { limited(1, 101, LIMIT_A), limited(2, 102, 0) };
    const Limits once{ { 101, LIMIT_A }, { 102, 0 } };
    const Limits twice{ { 101, LIMIT_A }, { 102, 0 }, { 101, LIMIT_A }, { 102, 0 } };
    Rig r;
    r.bringUp();
    r.core_(batchFrame(pending));
    r.cycles(5);
    REQUIRE(limitsOffered(r) == once);
    SUBCASE("a resync on the same sessions")
    {
        r.agent.requestResync();
        r.cycles(2);
        const Request65 page = r.last65();
        REQUIRE(page.from == 0);
        r.core_(batchFrame(pending));
        r.core_(pendingEnd(page.correlationId, 2, 2));
        r.cycles(5);
    }
    SUBCASE("a new ME leader: the page from 0")
    {
        r.meT.pushNewLeader(r.meSession, 8, 1, ME_ENDPOINTS, 951);
        r.meTerm = 8;
        r.cycles(5);
        const Request65 page = r.last65();
        REQUIRE(page.from == 0);
        r.core_(batchFrame(pending));
        r.core_(pendingEnd(page.correlationId, 2, 2));
        r.cycles(5);
    }
    SUBCASE("an absence of the ME: the page after the new registration")
    {
        matchGoes(r);
        r.runFor(7 * SECOND);
        matchReturns(r);
        r.cycles(20);
        r.acceptRegistration();
        r.goLive(2, pending);
        r.cycles(5);
    }
    CHECK(limitsOffered(r) == twice);
    const auto frames = ofTemplate(r.meOffers(), 9);
    REQUIRE(frames.size() == 4);
    CHECK(frames[2].payload == frames[0].payload);
    CHECK(frames[3].payload == frames[1].payload);
}

TEST_CASE("ForwarderAgentTest.executeBeforeUsSurvivesBackPressure")
{
    Rig r;
    r.bringUp();
    auto pub = mePublication(r);
    pub.p->scriptedResults.assign(1000, client::OFFER_BACK_PRESSURED);
    r.core_(batchFrame({ limited(1, 101, LIMIT_A), limited(2, 102, 0) }));
    r.runFor(100 * MS);
    REQUIRE(r.agent.ring().depth() == 2);
    pub.p->scriptedResults.clear();
    r.cycles(3);
    CHECK(limitsOffered(r) == Limits{ { 101, LIMIT_A }, { 102, 0 } });
}
