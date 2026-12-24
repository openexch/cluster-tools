// MatchOlderTest: the whole agent against an ME that came back older than what the core has read.
#include "AgentRig.h"

#include <algorithm>
#include <cstring>

using namespace cluster_tools;
using namespace cluster_tools::app::forwarder;
using namespace cluster_tools::app::forwarder::test;
namespace cc = io::aeron::cluster::codecs;

namespace {

constexpr Check CHECK_A{ 3, 1'700'000'000'000'000LL };
constexpr Check CHECK_B{ 5, 1'700'000'009'000'000LL };

std::size_t countOf(const std::vector<Offered> &offers, std::uint16_t templateId)
{
    return static_cast<std::size_t>(
        std::count_if(offers.begin(), offers.end(), [templateId](const Offered &o) { return o.templateId == templateId; }));
}

// Commands and releases offered to the ME.
std::size_t sent(const Rig &r) { return countOf(r.meOffers(), 9) + countOf(r.meOffers(), 10); }
std::size_t closes(const Rig &r) { return countFrames(r.coreT, cc::SessionCloseRequest::sbeTemplateId()); }

std::size_t proofHeadQuestions(const Rig &r)
{
    const auto offers = appOffers(r.meT);
    return static_cast<std::size_t>(std::count_if(offers.begin(), offers.end(), isProofQuestion));
}

void matchLoses(Rig &r)
{
    r.meT.closedImages[ME_IMAGE] = true;
    r.cycle();
    REQUIRE_FALSE(r.me.isConnected());
}

// The session goes on under a new ME leader.
void matchElects(Rig &r, std::int64_t term)
{
    r.meT.closedImages.clear();
    r.meTerm = term;
    r.meT.pushNewLeader(r.meSession, term, 0, ME_ENDPOINTS, ME_IMAGE);
}

void bringUp(Rig &r)
{
    r.coreCursor = 100;
    r.matchHead = 100;
    r.bringUp();
    r.core_(startCheckState({}, 0)); // the core sends it with every registration
    r.cycles(2);
    REQUIRE(r.agent.matchProof().maySend());
}

// Answers a registration the way the core does, with its open checks; false when none is waiting.
bool answerRegistration(Rig &r, const std::vector<Check> &checks, std::size_t &answeredRegistrations)
{
    const auto registers = r.coreOffers(80);
    if (registers.size() <= answeredRegistrations)
    {
        return false;
    }
    answeredRegistrations = registers.size();
    r.core_(adminAck(decode80(registers.back().payload).correlationId, money::AdminResult::ACCEPTED));
    r.core_(admission(0, 0, 0));
    r.core_(startCheckState(checks, checks.empty() ? 0 : 1, checks.empty() ? 0 : 1));
    return true;
}

std::vector<std::string> matchLines(Rig &r)
{
    std::vector<std::string> out;
    r.log.drain([&](const LogRecord &line) {
        if (nullptr != std::strstr(line.text, "older than Core:"))
        {
            out.push_back(line.text);
        }
    });
    return out;
}

}

TEST_CASE("MatchOlderTest.anOrdinaryLeaderChangeHoldsTheCommandsForTwoAnswers")
{
    Rig r;
    bringUp(r);
    for (int change = 1; change <= 3; change++)
    {
        const std::size_t before = sent(r);
        const std::size_t cursors = r.coreOffers(7).size();
        const std::size_t heads = proofHeadQuestions(r);
        r.answerCursor = false;
        matchLoses(r);
        r.runFor(2700 * MS);
        r.coreCursor += 10;
        r.matchHead += 10;
        matchElects(r, r.meTerm + 1);
        r.cycles(5);
        // the pending ones come again (T2), and wait
        const Request65 page = r.last65();
        r.answered65.insert(page.correlationId);
        r.core_(dispatchFrame(create(change, 100 + change)));
        r.core_(pendingEnd(page.correlationId, 1, change));
        r.cycles(5);
        CHECK(r.agent.ring().depth() == 1);
        CHECK(sent(r) == before);
        CHECK(proofHeadQuestions(r) == heads); // the core's cursor first
        REQUIRE(r.coreOffers(7).size() == cursors + 1);
        std::int64_t question = 0;
        std::memcpy(&question, r.coreOffers(7).back().payload.data() + 8, 8);
        r.answerCursor = true;
        r.core_(feedPosition(question, r.coreCursor, EPOCH));
        r.cycles(3);
        CHECK(r.agent.matchProof().maySend());
        CHECK(sent(r) == before + 1);
        CHECK(proofHeadQuestions(r) == heads + 1);
        r.runFor(8 * SECOND);
        r.answerProbes(change);
        CHECK(closes(r) == 0);
        CHECK(r.agent.coreLink() == CoreLink::REGISTERED);
        CHECK(r.coreOffers(7).size() == cursors + 1);
    }
    CHECK(r.coreOffers(80).size() == 1);
}

TEST_CASE("MatchOlderTest.anOlderMatchGetsNothingAndTheCoreSessionEnds")
{
    for (const std::int64_t missing : { 1, 60 })
    {
        CAPTURE(missing);
        Rig r;
        bringUp(r);
        r.core_(batchFrame({ create(1, 101), create(2, 102) }));
        r.cycles(5);
        REQUIRE(sent(r) == 2);
        std::size_t registrations = r.coreOffers(80).size();
        const std::size_t ticks = r.coreOffers(60).size();
        matchLines(r);
        matchLoses(r);
        r.runFor(2 * SECOND);
        r.matchHead = 100 - missing;
        matchElects(r, r.meTerm + 1);
        r.cycles(5);
        // the core sends what is pending: a head that climbed by these would open by itself
        const Request65 page = r.last65();
        r.core_(batchFrame({ create(1, 101), create(2, 102), releaseOf(3, 101) }));
        r.core_(pendingEnd(page.correlationId, 3, 3));
        r.me_(bookSnapshot(1, 50, { Level{ 100, 5, 1 } }, { Level{ 101, 5, 1 } }));
        r.runFor(3900 * MS);
        CHECK(closes(r) == 0);
        const auto snapshotOf = [](Rig &rig) {
            ForwarderSnapshot s;
            rig.agent.fillSnapshot(s);
            return s;
        };
        CHECK(snapshotOf(r).matchOlder);
        CHECK(snapshotOf(r).matchOlderCoreCursor == 100);
        CHECK(snapshotOf(r).matchOlderMatchHead == 100 - missing);
        CHECK((snapshotOf(r).notReady & not_ready::MATCH_UNPROVED) != 0);
        r.runFor(200 * MS);
        const std::size_t closesAfterSixSeconds = closes(r); // one clock from the last live leader
        CHECK(closesAfterSixSeconds == 1);
        for (int minute = 0; minute < 5; minute++)
        {
            r.runFor(60 * SECOND, 10 * MS);
        }
        const std::size_t sentToTheOlderMatch = sent(r) - 2;
        CHECK(sentToTheOlderMatch == 0);
        const std::size_t ticksWhileOlder = r.coreOffers(60).size() - ticks;
        CHECK(ticksWhileOlder == 0);
        const std::size_t registrationsWhileOlder = r.coreOffers(80).size() - registrations;
        CHECK(registrationsWhileOlder == 0);
        CHECK(closes(r) == 1);
        CHECK_FALSE(r.agent.stopped());
        CHECK(matchLines(r).size() == 2); // the two lines once, not every second
        if (registrationsWhileOlder > 0 || sentToTheOlderMatch > 0)
        {
            continue;
        }

        // the newer disks are put back: trading goes on by itself
        matchLoses(r);
        r.runFor(3 * SECOND);
        r.matchHead = 100;
        matchElects(r, r.meTerm + 1);
        r.cycles(50); // without an ME there was no core session at all
        CHECK(r.agent.matchProof().maySend());
        REQUIRE(r.coreOffers(80).size() == registrations + 1);
        CHECK(sent(r) == 2); // the ring of before the end is gone: only what the core still has pending
        r.acceptRegistration();
        r.goLive(3, { create(2, 102), releaseOf(3, 101) });
        r.cycles(5);
        CHECK(sent(r) == 4);
        CHECK(r.agent.ring().empty());
        CHECK_FALSE(snapshotOf(r).matchOlder);
        CHECK((snapshotOf(r).notReady & not_ready::MATCH_UNPROVED) == 0);
        CHECK(matchLines(r).size() == 1);
        CHECK(closes(r) == 2); // the registration, and the session that read the cursor when the ME went away
    }
}

// The core session alone is lost for less than the 6 s: the ring is kept. Meanwhile the ME comes back older, and it does
// not know these commands as duplicates.
TEST_CASE("MatchOlderTest.theRingKeptOverALostCoreSessionIsHeldBack")
{
    for (const std::int64_t termStep : { 1, 0 }) // 0: a lost log tail makes the term number come twice
    {
        CAPTURE(termStep);
        Rig r;
        bringUp(r);
        r.core_(batchFrame({ create(1, 101) }));
        r.cycles(5);
        REQUIRE(sent(r) == 1);
        matchLoses(r);
        r.core_(batchFrame({ create(2, 102), releaseOf(3, 101) })); // no ME leader: they stay in the ring
        r.runFor(500 * MS);
        REQUIRE(r.agent.ring().depth() == 2);
        r.autoAnswerCore = false;
        r.coreT.pushSessionEvent(0, r.coreSession, r.coreTerm, 0, cc::EventCode::CLOSED, "closed", CORE_IMAGE);
        r.runFor(500 * MS);
        REQUIRE_FALSE(r.core.isConnected());
        REQUIRE(r.agent.ring().depth() == 2); // kept

        r.matchHead = 90;
        matchElects(r, r.meTerm + termStep);
        r.runFor(2 * SECOND);
        REQUIRE(r.me.isConnected());
        const std::size_t sentWithoutTheCore = sent(r) - 1;
        CHECK(sentWithoutTheCore == 0);

        // the core is back within the 6 s and names them as pending again
        r.autoAnswerCore = true;
        r.answered.erase(r.coreT.lastConnectCorrelation());
        std::size_t registrations = r.coreOffers(80).size();
        for (int i = 0; i < 2000 && !answerRegistration(r, {}, registrations); i++)
        {
            r.cycle();
        }
        r.cycles(5);
        REQUIRE(r.agent.coreLink() == CoreLink::REGISTERED);
        r.goLive(3, { create(1, 101), create(2, 102), releaseOf(3, 101) });
        r.cycles(5);
        CHECK(r.agent.ring().depth() == 3);
        CHECK(r.agent.matchProof().older());
        CHECK(sent(r) == 1);

        // the right disks, with a new session at the ME: every one goes once
        matchLoses(r);
        r.runFor(500 * MS);
        r.matchHead = 100;
        matchElects(r, r.meTerm + 1);
        r.cycles(5);
        r.core_(batchFrame({ create(2, 102), releaseOf(3, 101) }));
        r.core_(pendingEnd(r.last65().correlationId, 2, 3));
        r.cycles(5);
        CHECK(sent(r) == 3);
    }
}

TEST_CASE("MatchOlderTest.aTermNumberThatComesTwiceIsANewLeader")
{
    Rig r;
    bringUp(r);
    const std::uint64_t resyncs = r.agent.resync().counters().resyncs[2];
    const std::uint64_t proofs = r.agent.matchProof().proofs();
    matchLoses(r);
    r.runFor(SECOND);
    matchElects(r, r.meTerm); // what was sent to the lost tail is asked for again
    r.cycles(5);
    CHECK(r.agent.resync().counters().resyncs[2] == resyncs + 1);
    CHECK(r.agent.matchProof().proofs() == proofs + 1);
}

// The election can be over before the client has seen the session lose its leader: only the leader event tells it.
TEST_CASE("MatchOlderTest.aLeaderEventAloneEndsTheProof")
{
    for (const std::int64_t termStep : { 1, 0 })
    {
        CAPTURE(termStep);
        Rig r;
        bringUp(r);
        r.matchHead = 90;
        r.meTerm += termStep;
        r.meT.pushNewLeader(r.meSession, r.meTerm, 0, ME_ENDPOINTS, ME_IMAGE);
        r.cycles(2);
        const Request65 page = r.last65();
        r.core_(dispatchFrame(create(1, 101)));
        r.core_(pendingEnd(page.correlationId, 1, 1));
        r.runFor(3 * SECOND);
        const std::size_t sentAfterTheLeaderEvent = sent(r);
        CHECK(sentAfterTheLeaderEvent == 0);
        CHECK(r.agent.ring().depth() == 1);
        CHECK(r.agent.matchProof().older());
    }
}

TEST_CASE("MatchOlderTest.anOpenStartCheckKeepsTheForwarderReporting")
{
    Rig r;
    bringUp(r);
    matchLoses(r);
    r.core_(startCheckState({ CHECK_A }));
    r.runFor(SECOND);
    r.matchHead = 90;
    matchElects(r, r.meTerm + 1);
    r.core_(batchFrame({ create(1, 101) }));
    const std::size_t reportsBefore = r.coreOffers(83).size();
    for (int second = 0; second < 300; second++) // for minutes: the ME answers, the core hears it
    {
        r.me_(journalHead(CHECK_A, 90));
        r.runFor(SECOND, 10 * MS);
    }
    const std::size_t closesWithAnOpenCheck = closes(r);
    CHECK(closesWithAnOpenCheck == 0);
    CHECK(r.coreOffers(83).size() >= reportsBefore + 290);
    CHECK(sent(r) == 0);
    r.core_(startCheckState({}, 0)); // passed or taken over: nothing holds the registration any more
    r.cycles(5);
    CHECK(closes(r) == 1);
    r.runFor(20 * SECOND, 10 * MS);
    CHECK(sent(r) == 0);
    CHECK(closes(r) == 1);
}

TEST_CASE("MatchOlderTest.aForwarderThatLeftLooksAtEveryNewCoreTerm")
{
    Rig r;
    bringUp(r);
    std::size_t registrations = r.coreOffers(80).size();
    matchLoses(r);
    r.runFor(SECOND);
    r.matchHead = 90;
    matchElects(r, r.meTerm + 1);
    r.runFor(20 * SECOND, 10 * MS);
    REQUIRE(closes(r) == 1);
    REQUIRE(r.core.isConnected()); // unregistered, to read the cursor
    REQUIRE(r.coreOffers(80).size() == registrations);

    // the core restarts without a check
    r.coreT.pushNewLeader(r.coreSession, 4, 0, CORE_ENDPOINTS, CORE_IMAGE);
    r.coreTerm = 4;
    r.cycles(5);
    CHECK(answerRegistration(r, {}, registrations));
    r.cycles(20);
    CHECK(closes(r) == 2);
    r.runFor(20 * SECOND, 10 * MS);
    CHECK(r.coreOffers(80).size() == registrations);

    // and once more, with one: it stays and reports
    r.coreT.pushNewLeader(r.coreSession, 5, 0, CORE_ENDPOINTS, CORE_IMAGE);
    r.coreTerm = 5;
    r.cycles(5);
    CHECK(answerRegistration(r, { CHECK_B }, registrations));
    r.cycles(5);
    for (int second = 0; second < 30; second++)
    {
        r.me_(journalHead(CHECK_B, 90));
        r.runFor(SECOND, 10 * MS);
    }
    CHECK(r.agent.coreLink() == CoreLink::REGISTERED);
    CHECK(closes(r) == 2);
    CHECK(r.coreOffers(83).size() >= 25);
    CHECK(sent(r) == 0);
    CHECK_FALSE(r.agent.stopped());
}

TEST_CASE("MatchOlderTest.aStartCheckAnswerIsNoProof")
{
    Rig r;
    bringUp(r);
    matchLoses(r);
    r.core_(startCheckState({ CHECK_A }));
    r.runFor(SECOND);
    r.answerHead = false;
    r.matchHead = 90;
    matchElects(r, r.meTerm + 1);
    r.cycles(5);
    REQUIRE(proofHeadQuestions(r) == 2);
    const auto dropped = r.agent.counters().startCheckAnswersDropped;
    const Request65 page = r.last65();
    r.core_(dispatchFrame(create(1, 101)));
    r.core_(pendingEnd(page.correlationId, 1, 1));
    r.me_(journalHead(CHECK_A, 1000)); // the head for the check of an older question
    r.cycles(5);
    const std::size_t sentOnTheStartChecksAnswer = sent(r);
    CHECK(sentOnTheStartChecksAnswer == 0);
    CHECK_FALSE(r.agent.matchProof().maySend());
    CHECK(r.coreOffers(83).size() == 1);
    // and the proof's answer is not one of the check
    r.me_(journalHead(r.agent.matchProof().headQuestion(), 90));
    r.cycles(5);
    CHECK(r.agent.matchProof().older());
    CHECK(r.coreOffers(83).size() == 1);
    CHECK(r.agent.counters().startCheckAnswersDropped == dropped);
}

TEST_CASE("MatchOlderTest.withoutAnAnswerNothingIsSentAndTheCoreSessionEnds")
{
    for (const bool core : { true, false })
    {
        CAPTURE(core);
        Rig r;
        bringUp(r);
        matchLoses(r);
        (core ? r.answerCursor : r.answerHead) = false;
        matchElects(r, r.meTerm + 1);
        r.cycles(5);
        r.core_(dispatchFrame(create(1, 101)));
        r.runFor(9 * SECOND);
        CHECK(sent(r) == 0);
        CHECK(closes(r) == 1);
        CHECK_FALSE(r.agent.matchProof().older());
        CHECK(matchLines(r).empty());
        r.answerCursor = r.answerHead = true;
        r.runFor(4 * SECOND);
        CHECK(r.agent.matchProof().maySend());
        CHECK(r.agent.coreLink() == CoreLink::UNREGISTERED); // registered again, not answered here
        CHECK(r.coreOffers(80).size() == 2);
    }
}

TEST_CASE("MatchOlderTest.aFeedPositionReportOffItsExactShapeHalts")
{
    Rig r;
    bringUp(r);
    Bytes frame = feedPosition(1, 100, EPOCH);
    frame.push_back(0);
    r.core_(frame);
    r.cycles(3);
    CHECK(r.agent.stopReason().exitCode == EXIT_CONFIG);
    CHECK(std::string(r.agent.stopReason().code) == "F11_UNKNOWN_FRAME");
}

// An ME leader event finds a ring the publication would not take a moment before, and no core session that would clear it.
TEST_CASE("MatchOlderTest.aLeaderEventStopsTheRingInItsOwnIteration")
{
    for (const bool leaderEvent : { false, true })
    {
        CAPTURE(leaderEvent);
        Rig r;
        bringUp(r);
        auto &publication = r.meT.publications.at(
            static_cast<std::size_t>(r.meT.publicationTo("10.0.1.1:9102")));
        publication.scriptedResults.assign(100'000, client::OFFER_BACK_PRESSURED);
        r.core_(batchFrame({ create(1, 101) }));
        r.cycles(5);
        REQUIRE(r.agent.ring().depth() == 1);
        r.autoAnswerCore = false;
        r.coreT.pushSessionEvent(0, r.coreSession, r.coreTerm, 0, cc::EventCode::CLOSED, "closed", CORE_IMAGE);
        r.cycles(20);
        REQUIRE_FALSE(r.core.isConnected());
        REQUIRE(r.agent.ring().depth() == 1);
        REQUIRE(r.agent.matchProof().maySend());
        REQUIRE(sent(r) == 0);

        r.meT.publications.at(static_cast<std::size_t>(r.meT.publicationTo("10.0.1.1:9102"))).scriptedResults.clear();
        if (leaderEvent)
        {
            r.matchHead = 90;
            r.meTerm++;
            r.meT.pushNewLeader(r.meSession, r.meTerm, 0, ME_ENDPOINTS, ME_IMAGE);
        }
        r.cycle();
        const std::size_t sentInThatIteration = sent(r);
        CHECK(sentInThatIteration == (leaderEvent ? 0 : 1));
        r.runFor(2 * SECOND);
        CHECK(sent(r) == (leaderEvent ? 0 : 1));
        CHECK(r.me.isConnected());
    }
}

namespace {

// Left because the ME is older, then newer disks answer: the question of the proof is open, its answer not yet given.
void leftAndAskedAgain(Rig &r)
{
    bringUp(r);
    matchLoses(r);
    r.runFor(SECOND);
    r.matchHead = 90;
    matchElects(r, r.meTerm + 1);
    r.runFor(20 * SECOND, 10 * MS);
    REQUIRE(closes(r) == 1);
    REQUIRE(r.agent.matchProof().older());
    matchLoses(r);
    r.runFor(SECOND);
    r.answerHead = false;
    r.matchHead = 100;
    matchElects(r, r.meTerm + 1);
    for (int i = 0; i < 200 && r.agent.matchProof().step() != domain::forwarder::MatchProof::Step::HEAD; i++)
    {
        r.cycle();
    }
    r.cycles(2);
    REQUIRE(r.agent.matchProof().step() == domain::forwarder::MatchProof::Step::HEAD);
}

}

// The good answer and the end of the ME it is about can come in one poll: a forwarder that may not send stays away.
TEST_CASE("MatchOlderTest.aProofThatEndsInItsOwnPollBringsNoRegistrationBack")
{
    for (const bool newLeader : { true, false }) // an older ME leader, or none
    {
        CAPTURE(newLeader);
        Rig r;
        leftAndAskedAgain(r);
        std::size_t registrations = r.coreOffers(80).size();
        r.me_(journalHead(r.agent.matchProof().headQuestion(), 100));
        if (newLeader)
        {
            r.meTerm++;
            r.matchHead = 90;
            r.meT.pushNewLeader(r.meSession, r.meTerm, 0, ME_ENDPOINTS, ME_IMAGE);
            r.answerHead = true;
        }
        else
        {
            r.autoAnswerMe = false;
            r.meT.closedImages[ME_IMAGE] = true;
        }
        for (int second = 0; second < 120; second++)
        {
            answerRegistration(r, {}, registrations);
            r.runFor(SECOND, 10 * MS);
        }
        const bool registeredWithoutAProof = r.agent.coreLink() == CoreLink::REGISTERED;
        CHECK_FALSE(registeredWithoutAProof);
        CHECK_FALSE(r.agent.matchProof().maySend());
        CHECK(sent(r) == 0);
        CHECK_FALSE(r.agent.stopped());
    }
}

// The core comes back with newer disks than the ME has: it has read more than the proof compared, its start check says so.
TEST_CASE("MatchOlderTest.aCoreThatSaysOlderEndsTheProof")
{
    Rig r;
    bringUp(r);
    const std::size_t cursors = r.coreOffers(7).size();
    std::size_t registrations = r.coreOffers(80).size();
    // an ordinary change: a check that is only open asks nothing and holds nothing
    r.coreTerm = 4;
    r.coreT.pushNewLeader(r.coreSession, 4, 0, CORE_ENDPOINTS, CORE_IMAGE);
    r.cycles(5);
    REQUIRE(answerRegistration(r, {}, registrations));
    r.core_(startCheckState({ CHECK_A }));
    r.cycles(5);
    r.core_(startCheckState({}, 0));
    r.goLive(1, { create(1, 101) });
    r.cycles(5);
    CHECK(sent(r) == 1);
    CHECK(r.coreOffers(7).size() == cursors);
    CHECK(r.agent.matchProof().proofs() == 1);

    r.coreCursor = 120;
    r.matchHead = 105;
    r.coreTerm = 5;
    r.coreT.pushNewLeader(r.coreSession, 5, 0, CORE_ENDPOINTS, CORE_IMAGE);
    r.cycles(5);
    REQUIRE(answerRegistration(r, { CHECK_B }, registrations));
    r.cycles(5);
    r.goLive(2, { create(1, 101), create(2, 102) });
    r.runFor(3 * SECOND);
    const std::size_t sentAfterTheCoreSaidOlder = sent(r) - 1;
    CHECK(sentAfterTheCoreSaidOlder == 0);
    CHECK(r.agent.matchProof().older());
    CHECK(r.agent.matchProof().cursor() == 120);
    CHECK(r.agent.matchProof().head() == 105);
    CHECK(r.agent.coreLink() == CoreLink::REGISTERED); // it goes on reporting

    r.matchHead = 120; // the ME's newer disks
    matchLoses(r);
    matchElects(r, r.meTerm + 1);
    r.core_(startCheckState({}, 0));
    r.cycles(20);
    CHECK(r.agent.matchProof().maySend());
}
