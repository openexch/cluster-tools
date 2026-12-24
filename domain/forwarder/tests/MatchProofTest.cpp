// MatchProofTest: when may a command go to the ME, and what may the core registration do meanwhile.
#include "doctest/doctest.h"

#include <algorithm>
#include <cstdlib>
#include <random>
#include <string>
#include <vector>

#include "cluster_tools/domain/forwarder/MatchProof.h"

using namespace cluster_tools::domain::forwarder;

namespace {

using Step = MatchProof::Step;
constexpr std::int64_t MS = 1'000'000LL;
constexpr std::int64_t SECOND = 1'000'000'000LL;
constexpr std::int64_t EPOCH = 77;

// One forwarder between a core and an ME that both answer an iteration after the question.
struct Rig
{
    MatchProof p;
    MatchLeader leader{ 1, 5, 0 };
    std::uint64_t coreSession = 1;
    std::int64_t coreTerm = 3;
    std::int64_t cursor = 100;
    std::int64_t head = 100;
    bool coreAnswers = true;
    bool matchAnswers = true;
    bool matchUp = true;
    bool coreUp = true;
    std::int64_t now = 0;
    std::vector<char> asked; // 'c' and 'h', in order
    int sent = 0;

    bool coreWaits = false;
    std::int64_t coreQuestion = 0;
    bool matchWaits = false;
    CheckName matchQuestion;

    void links()
    {
        p.onCore(coreUp, coreSession, coreTerm, now);
        matchUp ? p.onMatch(leader, now) : p.onMatchGone();
        p.tick(now);
    }

    void step(std::int64_t dt = MS)
    {
        now += dt;
        if (coreWaits && coreAnswers)
        {
            p.onCursor(coreQuestion, cursor, EPOCH, EPOCH);
        }
        if (matchWaits && matchAnswers)
        {
            p.onHead(matchQuestion, leader.term, head, now);
        }
        coreWaits = matchWaits = false;
        links();
        if (p.cursorDue())
        {
            coreQuestion = p.cursorQuestion();
            coreWaits = true;
            asked.push_back('c');
            p.onAsked(now);
        }
        if (p.headDue())
        {
            matchQuestion = p.headQuestion();
            matchWaits = true;
            asked.push_back('h');
            p.onAsked(now);
        }
        sent += p.maySend() ? 1 : 0;
    }

    void run(std::int64_t ns, std::int64_t dt = 10 * MS)
    {
        for (const std::int64_t end = now + ns; now < end;)
        {
            step(dt);
        }
    }

    void changeLeader()
    {
        leader.term++;
        leader.changes++;
    }
};

}

TEST_CASE("MatchProofTest.theCursorIsAskedFirstThenTheHeadThenItOpens")
{
    Rig r;
    r.step();
    CHECK(r.asked == std::vector<char>{ 'c' });
    CHECK_FALSE(r.p.maySend());
    r.step();
    CHECK(r.asked == std::vector<char>{ 'c', 'h' });
    CHECK_FALSE(r.p.maySend());
    r.step();
    CHECK(r.p.maySend()); // head == cursor
    CHECK_FALSE(r.p.older());
    r.run(60 * SECOND);
    CHECK(r.asked.size() == 2); // proved once per ME leader, no question in quiet operation
}

TEST_CASE("MatchProofTest.aFreshGenesisOpens")
{
    MatchProof p;
    p.onCore(true, 1, 1, 0);
    p.onMatch(MatchLeader{ 1, 0, 0 }, 0);
    p.onAsked(0);
    REQUIRE(p.onCursor(p.cursorQuestion(), 0, 0, EPOCH)); // the core's feed has not bound yet
    p.onAsked(MS);
    REQUIRE(p.onHead(p.headQuestion(), 0, 0, 2 * MS));
    CHECK(p.maySend());
}

TEST_CASE("MatchProofTest.anOlderMatchGetsNothingUntilNewerDisksAnswer")
{
    Rig r;
    r.head = 99; // one record short
    for (int episode = 0; episode < 2; episode++)
    {
        r.sent = 0;
        r.run(5 * 60 * SECOND);
        const int sent = r.sent;
        CHECK(sent == 0);
        CHECK(r.p.older());
        CHECK(r.p.cursor() == 100);
        CHECK(r.p.head() == 99);
        CHECK(r.p.takeOlderNews());
        CHECK_FALSE(r.p.takeOlderNews()); // one line, not one per question
        CHECK(r.p.olderAgeNs(r.now) > 299 * SECOND);
        // the newer disks are put back: the ME stops and comes back
        r.matchUp = false;
        r.run(3 * SECOND);
        CHECK(r.p.older()); // nothing says otherwise yet
        r.matchUp = true;
        r.changeLeader();
        r.head = 100;
        r.run(100 * MS);
        CHECK(r.p.maySend());
        CHECK_FALSE(r.p.older());
        CHECK(r.p.olderAgeNs(r.now) == 0);
        CHECK(r.p.takeOlderNews());
        r.head = 99;
        r.changeLeader();
    }
}

TEST_CASE("MatchProofTest.anOlderMatchIsAskedAtAConstantPause")
{
    Rig r;
    r.head = 50;
    r.run(20 * SECOND);
    CHECK(r.asked.size() >= 2 * 18);
    CHECK(r.asked.size() <= 2 * 20);
    for (std::size_t i = 0; i < r.asked.size(); i++)
    {
        CHECK(r.asked[i] == (0 == i % 2 ? 'c' : 'h')); // the cursor again each time
    }
}

TEST_CASE("MatchProofTest.everyMatchSessionAndLeaderIsAskedAgain")
{
    // another session, another term, and the same term number twice after a lost log tail
    const MatchLeader changes[] = { { 2, 5, 0 }, { 1, 6, 1 }, { 1, 5, 1 } };
    for (const MatchLeader &to : changes)
    {
        Rig r;
        r.run(100 * MS);
        REQUIRE(r.p.maySend());
        r.leader = to;
        r.head = 90;
        r.links(); // before anything is offered in this iteration
        const bool openAfterTheChange = r.p.maySend();
        CHECK_FALSE(openAfterTheChange);
        r.run(100 * MS);
        CHECK(r.p.older());
    }
}

TEST_CASE("MatchProofTest.aCoreLeaderChangeKeepsTheProof")
{
    Rig r;
    r.run(100 * MS);
    r.coreTerm++;
    r.coreSession++;
    r.run(SECOND);
    CHECK(r.p.maySend());
    CHECK(r.asked.size() == 2);
}

// The core came back with newer disks: it has read more than the proof compared.
TEST_CASE("MatchProofTest.aCoreThatSaysOlderEndsTheProof")
{
    Rig r;
    SUBCASE("proved")
    {
        r.run(100 * MS);
        REQUIRE(r.p.maySend());
    }
    SUBCASE("between the answers: the cursor is one of before it")
    {
        r.step();
        r.step();
        REQUIRE(r.p.step() == Step::HEAD);
        r.matchWaits = false;
    }
    r.cursor = 120;
    r.head = 105;
    r.p.onCoreSaysOlder(r.now);
    const bool openAfterTheCoreSaidOlder = r.p.maySend();
    CHECK_FALSE(openAfterTheCoreSaidOlder);
    r.run(100 * MS);
    CHECK(r.p.older());
    CHECK(r.p.cursor() == 120);
    CHECK(r.p.head() == 105);
    const std::size_t asked = r.asked.size();
    for (int i = 0; i < 50; i++) // said again and again: the pause stays
    {
        r.p.onCoreSaysOlder(r.now);
        r.step(MS);
    }
    CHECK(r.asked.size() == asked);
    r.head = 120;
    r.run(2 * SECOND);
    CHECK(r.p.maySend());
}

TEST_CASE("MatchProofTest.aCoreThatSaysOlderWhileItsCursorIsAskedStartsNothing")
{
    Rig r;
    r.step();
    REQUIRE(r.p.step() == Step::CURSOR);
    r.p.onCoreSaysOlder(r.now);
    r.run(100 * MS);
    CHECK(r.p.maySend());
    CHECK(r.asked == std::vector<char>{ 'c', 'h' });
}

TEST_CASE("MatchProofTest.aChangeBetweenTheAnswersStartsAgainAtTheCursor")
{
    Rig r;
    r.step();
    r.step(); // the cursor 100 is answered, the head is asked
    REQUIRE(r.p.step() == Step::HEAD);
    r.cursor = 120; // the core reads on, then the ME loses all above 110
    r.head = 110;
    r.changeLeader();
    r.matchWaits = false; // that question was for the old leader
    r.run(100 * MS);
    const bool provedWithTheOldCursor = r.p.maySend();
    CHECK_FALSE(provedWithTheOldCursor);
    CHECK(r.p.cursor() == 120);
}

TEST_CASE("MatchProofTest.aCoreLeaderChangeBetweenTheAnswers")
{
    Rig r;
    SUBCASE("before the cursor: asked again at the new leader")
    {
        r.step();
        REQUIRE(r.p.step() == Step::CURSOR);
        r.coreWaits = false;
        r.coreTerm++;
        r.step();
        CHECK(r.asked == std::vector<char>{ 'c', 'c' });
        r.run(100 * MS);
        CHECK(r.p.maySend());
    }
    SUBCASE("after the cursor: it was a committed one and stays true")
    {
        r.step();
        r.step();
        r.coreTerm++;
        r.step();
        CHECK(r.p.maySend());
        CHECK(r.asked.size() == 2);
    }
    SUBCASE("no core session: nothing is asked and nothing opens")
    {
        r.coreUp = false;
        r.run(10 * SECOND);
        CHECK(r.asked.empty());
        CHECK_FALSE(r.p.maySend());
        r.coreUp = true;
        r.run(100 * MS);
        CHECK(r.p.maySend());
    }
}

TEST_CASE("MatchProofTest.aLateAnswerOfAnOlderQuestionNeverCounts")
{
    Rig r;
    r.matchAnswers = false;
    r.step();
    r.step();
    const CheckName old = r.p.headQuestion();
    const std::int64_t oldCursorQuestion = r.coreQuestion;
    r.run(3 * SECOND); // unanswered: another round
    REQUIRE(r.p.unanswered() == 1);
    REQUIRE(r.p.step() == Step::HEAD);
    REQUIRE(r.p.headQuestion() != old);
    const bool lateHeadTaken = r.p.onHead(old, r.leader.term, 100, r.now);
    CHECK_FALSE(lateHeadTaken);
    CHECK_FALSE(r.p.onCursor(oldCursorQuestion, 1, EPOCH, EPOCH));
    CHECK_FALSE(r.p.maySend());
    CHECK_FALSE(r.p.onHead(r.p.headQuestion(), r.leader.term - 1, 100, r.now)); // sent in an ended term
    CHECK(r.p.onHead(r.p.headQuestion(), r.leader.term, 100, r.now));
    CHECK(r.p.maySend());
    CHECK_FALSE(r.p.onHead(r.p.headQuestion(), r.leader.term, 1, r.now)); // the same answer twice
}

TEST_CASE("MatchProofTest.noAnswerIsNoProof")
{
    for (const bool core : { true, false })
    {
        Rig r;
        (core ? r.coreAnswers : r.matchAnswers) = false;
        r.run(60 * SECOND);
        CHECK(r.sent == 0);
        CHECK_FALSE(r.p.older()); // unknown is not older
        CHECK(r.p.unanswered() > 20);
        r.p.onStartChecks(false, r.coreTerm);
        for (int i = 0; i < 500; i++) // at any moment, also right after one of the two answers
        {
            r.step(10 * MS);
            CHECK(r.p.mayLeaveCore(r.now));
        }
        r.coreAnswers = r.matchAnswers = true;
        r.run(3 * SECOND);
        CHECK(r.p.maySend());
    }
}

TEST_CASE("MatchProofTest.aStartCheckAnswerIsNotOursAndOursIsNotTheStartChecks")
{
    Rig r;
    r.step();
    r.step();
    StartCheck s;
    const CheckName check{ r.leader.term, r.p.headQuestion().timeUs }; // the same time by accident
    s.onOpen(check, r.now);
    s.onAsked(r.now);
    CHECK_FALSE(r.p.onHead(check, r.leader.term, 1000, r.now));
    CHECK_FALSE(s.onAnswer(r.p.headQuestion(), 1000));
    CHECK_FALSE(r.p.maySend());
    CHECK(s.onAnswer(check, 90));
    CHECK(r.p.onHead(r.p.headQuestion(), r.leader.term, 100, r.now));
}

TEST_CASE("MatchProofTest.anAnswerThatCannotBeComparedIsNoAnswer")
{
    struct Row { std::int64_t cursor; std::int64_t coreEpoch; };
    for (const Row &row : { Row{ -1, EPOCH }, Row{ 5, 0 }, Row{ 5, EPOCH + 1 }, Row{ 0, EPOCH + 1 } })
    {
        Rig r;
        r.step();
        CHECK_FALSE(r.p.onCursor(r.p.cursorQuestion(), row.cursor, row.coreEpoch, EPOCH));
        CHECK(r.p.step() == Step::CURSOR);
    }
    Rig r;
    r.step();
    r.step();
    CHECK_FALSE(r.p.onHead(r.p.headQuestion(), r.leader.term, -1, r.now));
    CHECK_FALSE(r.p.maySend());
}

TEST_CASE("MatchProofTest.anOpenStartCheckKeepsTheRegistration")
{
    Rig r;
    r.head = 90;
    r.links();
    r.p.onStartChecks(true, r.coreTerm);
    r.run(10 * 60 * SECOND);
    const bool leftWithAnOpenCheck = r.p.mayLeaveCore(r.now);
    CHECK_FALSE(leftWithAnOpenCheck);
    CHECK(r.p.mayRegister());
    r.p.onStartChecks(false, r.coreTerm); // it closed: nothing holds the registration of a forwarder that may not send
    CHECK(r.p.mayLeaveCore(r.now));
    r.p.onLeftCore();
    CHECK_FALSE(r.p.mayRegister());
}

TEST_CASE("MatchProofTest.theCoreSessionEndsOnlyWithoutAHopefulQuestion")
{
    Rig r;
    r.links();
    r.p.onStartChecks(false, r.coreTerm);
    CHECK_FALSE(r.p.mayLeaveCore(r.now)); // a repaired ME after a long absence: the proof may be a moment away
    r.step();
    r.step();
    CHECK_FALSE(r.p.mayLeaveCore(r.now));
    r.step();
    CHECK(r.p.maySend());
    CHECK_FALSE(r.p.mayLeaveCore(r.now + 100 * SECOND)); // proved
    r.matchUp = false;
    r.step();
    CHECK(r.p.mayLeaveCore(r.now)); // no ME at all: the agent's clock decides alone
}

TEST_CASE("MatchProofTest.aForwarderThatLeftRegistersOnlyWithAProofOrToSeeANewCoreTerm")
{
    Rig r;
    r.head = 90;
    r.links();
    r.p.onStartChecks(false, r.coreTerm);
    r.run(7 * SECOND);
    for (int core = 0; core < 2; core++)
    {
        REQUIRE(r.p.mayLeaveCore(r.now));
        r.p.onLeftCore();
        r.coreSession++; // our own close and a new, unregistered session
        r.run(60 * SECOND);
        CHECK(r.p.needsCoreSession()); // to read the cursor again
        CHECK_FALSE(r.p.mayRegister());
        CHECK(r.sent == 0);
        r.coreTerm++; // the core elected or restarted: there may be a check
        r.step();
        CHECK(r.p.mayRegister());
        r.p.onStartChecks(false, r.coreTerm); // there is none
        CHECK_FALSE(r.p.mayRegister());
        r.run(1500 * MS);
    }
    r.coreTerm++;
    r.step();
    r.p.onStartChecks(true, r.coreTerm);
    r.run(60 * SECOND);
    CHECK(r.p.mayRegister());
    CHECK_FALSE(r.p.mayLeaveCore(r.now));
    r.p.onStartChecks(false, r.coreTerm);
    r.p.onLeftCore();
    r.matchUp = false;
    r.step();
    CHECK_FALSE(r.p.needsCoreSession());
    r.matchUp = true;
    r.head = 100;
    r.changeLeader();
    r.step();
    CHECK(r.p.needsCoreSession());
    CHECK_FALSE(r.p.mayRegister());
    r.run(100 * MS);
    CHECK(r.p.maySend());
    CHECK(r.p.mayRegister());
    CHECK(r.p.left()); // until the agent has seen the ME usable, after the links of the iteration
    r.changeLeader();
    r.links();
    CHECK_FALSE(r.p.mayRegister());
    r.run(100 * MS);
    r.p.onUsableAgain();
    r.changeLeader();
    r.links();
    CHECK(r.p.mayRegister()); // an ordinary change after it
}

// Two forwarders, an ME that loses its tail and gets it back, a core that reads the ME's records: random orders of the
// events, answers up to 40 iterations late, an old term number that comes twice.
// S1: whoever sends to the ME, its journal holds everything the core has read.
TEST_CASE("MatchProofTest.randomOrdersOfEventsNeverSendToAnOlderMatch")
{
    struct Answer
    {
        int due;
        bool head;
        std::int64_t question;
        std::int64_t term;
        std::int64_t value;
    };
    struct Forwarder
    {
        MatchProof p;
        MatchLeader sees{};
        bool up = false;
        int noticesAt = 0;
        std::vector<Answer> answers;
    };
    const char *env = std::getenv("CT_FORWARDER_PROPERTY_SEEDS");
    const int seeds = nullptr == env ? 300 : std::atoi(env);
    long sends = 0;
    long older = 0;
    long repairs = 0;
    long lossesUnderTheCursor = 0;
    for (int seed = 1; seed <= seeds; seed++)
    {
        std::mt19937 rng(static_cast<unsigned>(seed));
        auto pick = [&](int n) { return static_cast<int>(rng() % static_cast<unsigned>(n)); };
        std::vector<int> journal; // the ME's records; two with another id are another record
        std::vector<int> best;    // the disks with the newest records, while they are away
        std::vector<int> read;    // what the core has read
        int id = 0;
        MatchLeader leader{ 1, 1, 0 };
        Forwarder f[2];
        std::int64_t now = 0;
        bool wasOlder = false;
        int unrest = 0; // one change is often followed by another, while the answers of before it are under way
        for (int i = 0; i < 3000; i++)
        {
            now += 20 * MS;
            if (0 == pick(i < unrest ? 40 : 400)) // another ME leader: nothing lost, the tail lost, or the newest disks put back
            {
                const int what = pick(3);
                unrest = i + 100;
                if (1 == what)
                {
                    if (best.empty())
                    {
                        best = journal;
                    }
                    const int size = static_cast<int>(journal.size());
                    const int most = 0 == pick(2) ? size : std::min(size, 10); // everything, or the last few records
                    journal.resize(static_cast<std::size_t>(size - pick(most + 1)));
                    lossesUnderTheCursor += journal.size() < read.size() ? 1 : 0;
                }
                else if (2 == what && !best.empty())
                {
                    journal = best;
                    repairs += wasOlder ? 1 : 0;
                }
                leader.term += 1 == what && 0 == pick(2) ? 0 : 1;
                leader.changes++;
                leader.session += 0 == pick(3) ? 1 : 0;
                for (Forwarder &x : f)
                {
                    x.noticesAt = i + pick(60);
                }
            }
            const bool isOlder = journal.size() < read.size();
            older += isOlder && !wasOlder ? 1 : 0;
            wasOlder = isOlder;
            if (read.size() < journal.size() && 0 == pick(2)) // the bridge: only the live journal
            {
                read.push_back(journal[read.size()]);
            }
            for (Forwarder &x : f)
            {
                for (std::size_t a = 0; a < x.answers.size();)
                {
                    const Answer &w = x.answers[a];
                    if (w.due > i)
                    {
                        a++;
                        continue;
                    }
                    w.head ? x.p.onHead(CheckName{ MatchProof::HEAD_QUESTION_TERM, w.question }, w.term, w.value, now) :
                        x.p.onCursor(w.question, w.value, EPOCH, EPOCH);
                    x.answers.erase(x.answers.begin() + static_cast<std::ptrdiff_t>(a));
                }
                if (i >= x.noticesAt)
                {
                    x.sees = leader;
                }
                x.p.onCore(true, 1, 1 + i / 1000, now);
                x.p.onMatch(x.sees, now);
                x.p.tick(now);
                const int late = 0 == pick(8) ? 1 + pick(150) : 1 + pick(3);
                if (x.p.cursorDue())
                {
                    x.answers.push_back({ i + late, false, x.p.cursorQuestion(), 0, static_cast<std::int64_t>(read.size()) });
                    x.p.onAsked(now);
                }
                if (x.p.headDue())
                {
                    if (x.sees == leader) // a leader takes no frame of another term
                    {
                        x.answers.push_back({ i + late, true, x.p.headQuestion().timeUs, leader.term,
                            static_cast<std::int64_t>(journal.size()) });
                    }
                    x.p.onAsked(now);
                }
                if (x.p.maySend() && x.sees == leader && 0 == pick(3))
                {
                    const bool holdsAllTheCoreRead = journal.size() >= read.size() &&
                        std::equal(read.begin(), read.end(), journal.begin());
                    if (!holdsAllTheCoreRead)
                    {
                        FAIL("S1: sent to an ME older than the core, seed ", seed, " iteration ", i);
                    }
                    journal.push_back(++id);
                    best.clear(); // a new record: the disks that were away are no longer a continuation
                    sends++;
                }
            }
        }
    }
    CHECK(sends > 100L * seeds);
    CHECK(older > seeds / 2);
    CHECK(repairs > seeds / 20);
    CHECK(lossesUnderTheCursor > seeds / 2);
}
