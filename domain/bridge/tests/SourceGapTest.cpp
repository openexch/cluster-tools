// SourceGapTest: how long the bridge follows no source at all while a healthy one is there. A quiet market with one
// member's archive down: the healthy sources stay attached, and a trade after the quiet stretch arrives at once.
// And the scout that makes it so: what moves the bridge to another source, and what does not.
#include "doctest/doctest.h"

#include "BridgeTestSupport.h"

using namespace ct_bridge_test;

namespace {

struct Gap
{
    std::chrono::milliseconds observed{ 0 };
    std::chrono::milliseconds unfollowed{ 0 }; // no replay running on any source
    std::chrono::milliseconds longest{ 0 };
};

bool anyFollowed(Rig &rig)
{
    for (const auto &a : rig.sources.archives)
    {
        if (a->replayRunning())
        {
            return true;
        }
    }
    return false;
}

std::uint64_t opens(Rig &rig)
{
    return BridgeMetrics::get(rig.metrics.scoutOpens);
}

Gap watch(Rig &rig, std::chrono::milliseconds d)
{
    Gap g;
    std::chrono::milliseconds run{ 0 };
    const TimePoint end = rig.now + d;
    while (rig.now < end)
    {
        rig.step(10ms);
        g.observed += 10ms;
        run = anyFollowed(rig) ? 0ms : run + 10ms;
        g.unfollowed += run > 0ms ? 10ms : 0ms;
        g.longest = std::max(g.longest, run);
    }
    return g;
}

// Three members with the same journal 1..10; the archive of `dead` answers nothing (a connect fails after 5 s)
void threeSources(Rig &rig, std::size_t dead)
{
    for (std::size_t i = 0; i < 3; ++i)
    {
        appendJournal(rig.archive(i), rig.archive(i).record(), 1, 10);
    }
    rig.archive(dead).reachable = false;
    rig.archive(dead).unreachableSteps = 500; // 500 duty steps of 10 ms = the 5 s message timeout
}

}

TEST_CASE("SourceGapTest.quietMarketWithADeadArchiveKeepsAFollowedSource")
{
    for (std::size_t dead : { std::size_t(1), std::size_t(2) })
    {
        CAPTURE(dead);
        Rig rig(3);
        threeSources(rig, dead);
        rig.up();
        REQUIRE(rig.runUntil([&] { return rig.core.cursor == 10; }));
        const Gap g = watch(rig, 600'000ms); // 10 quiet minutes
        MESSAGE("dead archive " << dead << ": no followed source for " << g.unfollowed.count() << " ms of "
            << g.observed.count() << " ms, longest " << g.longest.count() << " ms, switches " << rig.sources.switches
            << ", scout opens " << opens(rig));
        CHECK(g.unfollowed == 0ms);
        CHECK(rig.core.feedHalts.empty());
    }
}

TEST_CASE("SourceGapTest.aTradeAfterAQuietStretchArrivesAtOnce")
{
    // the trade is made at the worst moment: when the bridge has just begun to follow nothing (or after 2 minutes)
    Rig rig(3);
    threeSources(rig, 1);
    rig.up();
    REQUIRE(rig.runUntil([&] { return rig.core.cursor == 10; }));
    rig.runFor(20'000ms);
    (void)rig.runUntil([&] { return !anyFollowed(rig); }, 100'000ms);
    rig.runFor(50ms);
    for (std::size_t i : { std::size_t(0), std::size_t(2) })
    {
        appendJournal(rig.archive(i), rig.archive(i).recordings.front(), 11, 11);
    }
    const TimePoint made = rig.now;
    REQUIRE(rig.runUntil([&] { return rig.core.cursor == 11; }, 60'000ms));
    const auto took = std::chrono::duration_cast<std::chrono::milliseconds>(rig.now - made);
    MESSAGE("the trade reached the core after " << took.count() << " ms");
    CHECK(took <= 50ms);
}

namespace {

// 11 on every source except those in `without`
void more(Rig &rig, std::int64_t from, std::int64_t to, std::set<std::size_t> without = {})
{
    for (std::size_t i = 0; i < rig.sources.archives.size(); ++i)
    {
        if (!without.count(i))
        {
            appendJournal(rig.archive(i), rig.archive(i).recordings.front(), from, to);
        }
    }
}

void upWithTen(Rig &rig)
{
    for (std::size_t i = 0; i < rig.sources.archives.size(); ++i)
    {
        appendJournal(rig.archive(i), rig.archive(i).record(), 1, 10);
    }
    rig.up();
    REQUIRE(rig.runUntil([&] { return rig.core.cursor == 10; }));
}

std::vector<std::int64_t> oneTo(std::int64_t n)
{
    std::vector<std::int64_t> v;
    for (std::int64_t s = 1; s <= n; ++s)
    {
        v.push_back(s);
    }
    return v;
}

}

TEST_CASE("ScoutTest.aLaggingSourceIsLeftOnlyForTheRecordItself")
{
    Rig rig(3);
    upWithTen(rig);
    rig.runFor(5'000ms); // the scout is open
    more(rig, 11, 20, { 0 }); // the followed member stands still, the others go on
    const TimePoint made = rig.now;
    Gap g;
    const TimePoint end = rig.now + 60'000ms;
    while (rig.core.cursor < 20 && rig.now < end)
    {
        const Gap one = watch(rig, 10ms);
        g.unfollowed += one.unfollowed;
    }
    const auto took = std::chrono::duration_cast<std::chrono::milliseconds>(rig.now - made);
    MESSAGE("a lagging source was left after " << took.count() << " ms");
    const bool noticed = rig.core.cursor == 20 && took <= 2'000ms;
    CHECK(noticed);
    CHECK(g.unfollowed == 0ms);
    CHECK(rig.sources.switches == 1);
    CHECK(rig.core.offeredSeqs() == oneTo(20));
    rig.runFor(2'000ms);
    CHECK_FALSE(rig.archive(0).replayRunning()); // the old source is released after the hand-over
}

TEST_CASE("ScoutTest.aHandOverTheCoreDoesNotTakeLeavesTheBridgeOnTheOldSource")
{
    Rig rig(2);
    upWithTen(rig);
    rig.runFor(5'000ms);
    rig.core.outcomeFor = [](const FakeFrame &f) { return f.records.empty() ? OfferOutcome::OK : OfferOutcome::RETRY; };
    more(rig, 11, 11, { 0 });
    // a non-trade is offered at once, a trade may wait in the staging: a terminal shows the refused offer
    rig.archive(1).append(rig.archive(1).recordings.front(), makeFrame(TEMPLATE_TERMINAL, 12, EPOCH, 64 * 12));
    rig.runFor(10'000ms);
    const std::size_t followed = rig.domain->current();
    CHECK(rig.core.cursor == 10);
    rig.core.outcomeFor = nullptr;
    more(rig, 11, 11, { 1 });
    rig.archive(0).append(rig.archive(0).recordings.front(), makeFrame(TEMPLATE_TERMINAL, 12, EPOCH, 64 * 12));
    REQUIRE(rig.runUntil([&] { return rig.core.cursor == 12; }, 30'000ms));
    CHECK(rig.core.offeredSeqs() == oneTo(12));
    CHECK(followed <= 1);
    CHECK(rig.core.feedHalts.empty());
}

TEST_CASE("ScoutTest.aRefusedOfferOfANonTradeMovesNothing")
{
    Rig rig(2);
    upWithTen(rig);
    rig.runFor(5'000ms);
    rig.core.outcomeFor = [](const FakeFrame &f) {
        return f.records.empty() || f.records.front().seq != 11 ? OfferOutcome::OK : OfferOutcome::RETRY;
    };
    const Bytes terminal = makeFrame(TEMPLATE_TERMINAL, 11, EPOCH, 64 * 11);
    rig.archive(1).append(rig.archive(1).recordings.front(), terminal); // offered at once, never staged
    rig.runFor(10'000ms);
    const bool stillThere = rig.domain->current() == 0 && rig.sources.switches == 0 && rig.archive(0).replayRunning();
    CHECK(stillThere);
    CHECK(rig.domain->view().last == 10);
    rig.core.outcomeFor = nullptr;
    REQUIRE(rig.runUntil([&] { return rig.core.cursor == 11; }, 5'000ms)); // and it is taken as soon as the core takes it
    CHECK(rig.domain->current() == 1);
    CHECK(rig.core.offeredSeqs() == oneTo(11));
}

TEST_CASE("ScoutTest.theOldSourceDeliversDuringTheGraceOrInTheSameStep")
{
    // the followed source gets the record 0 to 1800 ms after the scouted one, every duty step of the grace included
    int stayed = 0, moved = 0;
    for (int late = 0; late <= 1'800; late += 10)
    {
        CAPTURE(late);
        Rig rig(2);
        upWithTen(rig);
        rig.runFor(5'000ms);
        more(rig, 11, 12, { 0 });
        rig.runFor(std::chrono::milliseconds(late));
        more(rig, 11, 12, { 1 });
        rig.runFor(200ms);
        more(rig, 13, 14);
        REQUIRE(rig.runUntil([&] { return rig.core.cursor == 14; }, 10'000ms));
        CHECK(rig.core.offeredSeqs() == oneTo(14));
        CHECK(rig.sources.switches <= 1);
        CHECK(rig.core.feedHalts.empty());
        CHECK(anyFollowed(rig));
        const bool early = late > 1'000 || rig.sources.switches == 0; // the grace of this identity is 1.5 s
        CHECK(early);
        (rig.sources.switches == 0 ? stayed : moved)++;
    }
    MESSAGE("stayed " << stayed << " times, moved " << moved << " times");
    CHECK(stayed > 100);
    CHECK(moved > 10);
}

TEST_CASE("ScoutTest.aRecordOfAnotherEpochIsNotTheMissingOne")
{
    Rig rig(2);
    upWithTen(rig);
    rig.runFor(5'000ms);
    const RecordingKey seen = rig.archive(1).recordings.front().rec.key;
    const std::optional<Proof> before = rig.memo->proof(1, seen);
    rig.archive(1).append(rig.archive(1).recordings.front(), makeFrame(TEMPLATE_TRADE, 11, EPOCH + 1, 64 * 11));
    rig.runFor(10'000ms);
    const bool own = rig.core.offeredSeqs() == oneTo(10) && rig.domain->current() == 0;
    CHECK(own);
    CHECK(rig.memo->proof(1, seen) == before); // the resume point did not move
    more(rig, 11, 12, { 1 });
    REQUIRE(rig.runUntil([&] { return rig.core.cursor == 12; }, 5'000ms));
    CHECK(rig.core.offeredSeqs() == oneTo(12));
    CHECK(rig.domain->current() == 0);
}

TEST_CASE("ScoutTest.theCoreAheadMakesTheVisitsShort")
{
    // sources 0, 1 and 2 stand still, 3 has the record, and another lane gave it to the core
    Rig rig(4);
    upWithTen(rig);
    rig.runFor(5'000ms);
    more(rig, 11, 12, { 0, 1, 2 });
    rig.core.cursor = 12;
    REQUIRE(rig.runUntil([&] { return rig.domain->view().cursor == 12; }, 15'000ms)); // the report says so
    const TimePoint known = rig.now;
    // what the core has is not needed any more, and the bridge starts anew at its cursor
    (void)rig.runUntil([&] { return rig.domain->view().last == 12; }, 120'000ms);
    const auto took = std::chrono::duration_cast<std::chrono::milliseconds>(rig.now - known);
    MESSAGE("the third other source was reached " << took.count() << " ms after the report");
    CHECK(took <= 8'000ms);
    CHECK(rig.core.feedHalts.empty());
}

TEST_CASE("ScoutTest.openingsAreRare")
{
    auto trade = [](Rig &rig, std::chrono::milliseconds every, std::chrono::milliseconds total) {
        std::int64_t seq = rig.core.cursor;
        for (TimePoint end = rig.now + total; rig.now < end;)
        {
            ++seq;
            more(rig, seq, seq);
            rig.runFor(every);
        }
    };
    SUBCASE("an order every 1.5 s, one other source: one replay for ten minutes")
    {
        Rig rig(2);
        upWithTen(rig);
        trade(rig, 1'500ms, 600'000ms);
        const bool one = opens(rig) == 1;
        CHECK(one);
        CHECK(rig.sources.switches == 0);
    }
    SUBCASE("two other sources: one replay per 30 s")
    {
        Rig rig(3);
        upWithTen(rig);
        trade(rig, 1'500ms, 600'000ms);
        const bool few = opens(rig) <= 21;
        CHECK(few);
        CHECK(rig.sources.switches == 0);
    }
    SUBCASE("a busy market opens none, and closes the one a pause opened")
    {
        Rig rig(3);
        upWithTen(rig);
        trade(rig, 100ms, 60'000ms);
        CHECK(opens(rig) == 0);
        rig.runFor(2'000ms); // a pause
        CHECK(opens(rig) == 1);
        trade(rig, 100ms, 40'000ms);
        CHECK(rig.domain->scouting() == NO_SOURCE);
        CHECK(opens(rig) <= 2);
        CHECK_FALSE((rig.archive(1).replayRunning() || rig.archive(2).replayRunning()));
    }
}

TEST_CASE("ScoutTest.holesElsewhereNeverHaltABridgeWhoseSourceDelivers")
{
    // 1 and 2 lost 11..999; the followed source has them all, one every 5 s
    Rig rig(3);
    upWithTen(rig);
    rig.runFor(5'000ms);
    for (std::size_t i : { std::size_t(1), std::size_t(2) })
    {
        rig.archive(i).stop(rig.archive(i).recordings.front());
        appendJournal(rig.archive(i), rig.archive(i).record(), 1000, 1005);
    }
    std::int64_t seq = 10;
    for (int i = 0; i < 60; ++i) // 5 minutes
    {
        ++seq;
        more(rig, seq, seq, { 1, 2 });
        rig.runFor(5'000ms);
    }
    const bool goesOn = rig.core.cursor == 70 && rig.core.feedHalts.empty() && rig.domain->view().halt == BridgeHalt::NONE;
    CHECK(goesOn);
    CHECK(rig.sources.switches == 0);
    const bool rarely = opens(rig) <= 10; // 60 records; looks 30 s, 60 s, 120 s apart, two sources each
    CHECK(rarely);
    CHECK(BridgeMetrics::value(rig.metrics.sourceUnusable[0]) == 0); // the alarm (bridge_source_unusable)
    CHECK(BridgeMetrics::value(rig.metrics.sourceUnusable[1]) == 1);
    CHECK(BridgeMetrics::value(rig.metrics.sourceUnusable[2]) == 1);
    // now the followed source has the hole too
    rig.archive(0).stop(rig.archive(0).recordings.front());
    appendJournal(rig.archive(0), rig.archive(0).record(), 1000, 1005);
    const bool halts = rig.runUntil([&] { return rig.domain->view().state == State::HALTED; }, 120'000ms);
    REQUIRE(halts);
    REQUIRE(!rig.core.feedHalts.empty());
    CHECK(rig.core.feedHalts.front().reason == HaltReason::GAP);
    CHECK(rig.core.feedHalts.front().expected == 71);
    CHECK(rig.core.offeredSeqs() == oneTo(70));
}

TEST_CASE("ScoutTest.aRealLossWithALaggingSourceStillHalts")
{
    // 1 and 2 have 13 but not 11, the followed source stands still at 10: the scout's findings are their verdicts
    Rig rig(3);
    upWithTen(rig);
    rig.runFor(5'000ms);
    for (std::size_t i : { std::size_t(1), std::size_t(2) })
    {
        rig.archive(i).stop(rig.archive(i).recordings.front());
        appendJournal(rig.archive(i), rig.archive(i).record(), 13, 15);
    }
    const TimePoint lost = rig.now;
    Gap g;
    while (rig.domain->view().state != State::HALTED && rig.now - lost < 200'000ms)
    {
        g.unfollowed += watch(rig, 10ms).unfollowed;
    }
    const auto took = std::chrono::duration_cast<std::chrono::milliseconds>(rig.now - lost);
    MESSAGE("halted after " << took.count() << " ms");
    const bool halted = rig.domain->view().halt == BridgeHalt::GAP;
    CHECK(halted);
    CHECK(took >= 60'000ms); // the lagging source had its grace
    CHECK(g.unfollowed == 0ms);
}

TEST_CASE("ScoutTest.aDeadFollowedSourceHandsOverToTheScout")
{
    Rig rig(3);
    threeSources(rig, 1); // the next in order is dead: 5 s if it were tried
    rig.up();
    REQUIRE(rig.runUntil([&] { return rig.domain->scouting() == 2 && rig.archive(2).replayRunning(); }, 60'000ms));
    rig.archive(0).reachable = false;
    rig.archive(0).dropImageNow = true;
    more(rig, 11, 11, { 0, 1 });
    const TimePoint made = rig.now;
    REQUIRE(rig.runUntil([&] { return rig.core.cursor == 11; }, 60'000ms));
    const auto took = std::chrono::duration_cast<std::chrono::milliseconds>(rig.now - made);
    MESSAGE("the first record after the death took " << took.count() << " ms");
    CHECK(took <= 2'000ms);
    CHECK(rig.core.offeredSeqs() == oneTo(11));
}

TEST_CASE("ScoutTest.aRepairedMemberIsFoundAlthoughItWasUnusable")
{
    // Member 1 has a record nobody can read below the needed one, so it says nothing about the needed one: no halt, and no
    // re-scan of a halt. The followed member has gone quiet.
    Rig rig(2);
    appendJournal(rig.archive(0), rig.archive(0).record(), 1, 10);
    SimRecording &broken = rig.archive(1).record();
    appendJournal(rig.archive(1), broken, 1, 7);
    Bytes unreadable = ct_archive_test::makeFrame(TEMPLATE_OUTCOME, 8, EPOCH, 64 * 8);
    ct_archive_test::putLe16(unreadable, 4, 3); // a schema 3 frame
    rig.archive(1).append(broken, unreadable);
    appendJournal(rig.archive(1), broken, 9, 10);
    rig.up();
    REQUIRE(rig.runUntil([&] { return BridgeMetrics::value(rig.metrics.sourceUnusable[1]) == 1; }, 60'000ms));
    CHECK(rig.core.cursor == 10);
    CHECK(rig.domain->view().halt == BridgeHalt::NONE);
    rig.archive(1).stop(rig.archive(1).recordings.front());
    appendJournal(rig.archive(1), rig.archive(1).record(), 8, 12); // its next start writes from 8 on
    const bool found = rig.runUntil([&] { return rig.core.cursor == 12; }, 600'000ms); // looks are up to 8 minutes apart
    CHECK(found);
    CHECK(rig.core.feedHalts.empty());
    CHECK(rig.core.offeredSeqs() == oneTo(12));
}
