// BehindTest: the BEHIND verdict of 8.4 and rows 2-3 of 8.3.
#include "doctest/doctest.h"

#include "BridgeTestSupport.h"

using namespace ct_bridge_test;

namespace {

SimRecording &run(SimArchive &a, std::int64_t from, std::int64_t to, bool stop)
{
    SimRecording &r = a.record();
    appendJournal(a, r, from, to);
    if (stop)
    {
        a.stop(r);
    }
    return r;
}

std::uint64_t opened(Rig &rig)
{
    return BridgeMetrics::get(rig.metrics.scoutOpens);
}

bool halted(Rig &rig)
{
    return rig.domain->view().state == State::HALTED;
}

}

TEST_CASE("BehindTest.deadNodeAtItsHeadFailsOverAfterDwell")
{
    // the 08-12 zombie: A is attached, healthy and at its live head below e while B has e
    Rig rig(2);
    run(rig.archive(0), 1, 10, false);
    run(rig.archive(1), 1, 20, false);
    rig.up();
    REQUIRE(rig.runUntil([&] { return rig.core.cursor == 10; }));
    const TimePoint stuck = rig.now;
    const bool done = rig.runUntil([&] { return rig.core.cursor == 20; }, 120'000ms);
    CHECK(done);
    const auto took = std::chrono::duration_cast<std::chrono::milliseconds>(rig.now - stuck);
    CHECK(took <= 3'000ms); // 1 s of silence, the attach of the scout, the grace and the stagger
    CHECK(rig.domain->view().halt == BridgeHalt::NONE);
}

TEST_CASE("BehindTest.quietFeedIsNotDegradedAndNeverLeavesItsSource")
{
    Rig rig(2);
    run(rig.archive(0), 1, 10, false);
    run(rig.archive(1), 1, 10, false);
    rig.up();
    REQUIRE(rig.runUntil([&] { return rig.core.cursor == 10; }));
    bool everDegraded = false;
    for (int i = 0; i < 300; ++i) // 5 minutes of a quiet market
    {
        rig.runFor(1'000ms);
        everDegraded = everDegraded || 0 != rig.domain->view().degraded;
    }
    CHECK(rig.sources.switches == 0);
    CHECK(BridgeMetrics::get(rig.metrics.scoutOpens) == 1); // one other source: the scout stays on it
    CHECK_FALSE(everDegraded);
    CHECK(rig.core.feedHalts.empty());
    CHECK(rig.domain->view().halt == BridgeHalt::NONE);
}

TEST_CASE("BehindTest.coreAheadOfEverySourceIsDegraded")
{
    Rig rig(2);
    run(rig.archive(0), 1, 10, false);
    run(rig.archive(1), 1, 10, false);
    rig.up();
    REQUIRE(rig.runUntil([&] { return rig.core.cursor == 10; }));
    rig.core.cursor = 15; // another lane delivered 11..15
    REQUIRE(rig.runUntil([&] { return (rig.domain->view().degraded & bit(Degraded::NO_SOURCE_BEYOND_E)) != 0; },
        30'000ms));
    CHECK(rig.core.feedHalts.empty());
    appendJournal(rig.archive(0), rig.archive(0).recordings.back(), 11, 16); // it catches up
    REQUIRE(rig.runUntil([&] { return rig.core.cursor == 16; }, 5'000ms));
    CHECK((rig.domain->view().degraded & bit(Degraded::NO_SOURCE_BEYOND_E)) == 0);
}

TEST_CASE("BehindTest.holeWithLaggingSourceWaitsThenHalts")
{
    SUBCASE("the lagging source catches up within the grace: no halt")
    {
        Rig rig(2);
        run(rig.archive(0), 1, 10, true);
        run(rig.archive(0), 13, 20, false);
        SimRecording &b = run(rig.archive(1), 1, 8, false);
        rig.up();
        REQUIRE(rig.runUntil([&] { return rig.domain->waiting() == DecisionRow::HOLE_GRACE || halted(rig); }, 60'000ms));
        rig.runFor(30'000ms);
        const bool noHalt = rig.core.feedHalts.empty();
        CHECK(noHalt);
        appendJournal(rig.archive(1), b, 9, 20); // B catches up
        REQUIRE(rig.runUntil([&] { return rig.core.cursor == 20 || halted(rig); }, 60'000ms));
        CHECK(rig.core.cursor == 20);
        CHECK(rig.core.feedHalts.empty());
    }
    SUBCASE("without it, GAP after the grace")
    {
        Rig rig(2);
        run(rig.archive(0), 1, 10, true);
        run(rig.archive(0), 13, 20, false);
        run(rig.archive(1), 1, 8, false);
        rig.up();
        REQUIRE(rig.runUntil([&] { return rig.domain->waiting() == DecisionRow::HOLE_GRACE || halted(rig); }, 60'000ms));
        const TimePoint graceStart = rig.domain->verdicts().firstAt();
        REQUIRE(rig.runUntil([&] { return halted(rig); }, 120'000ms));
        CHECK(rig.now - graceStart >= 60'000ms);
        REQUIRE(!rig.core.feedHalts.empty());
        const FakeFrame fh = rig.core.feedHalts.front();
        CHECK(fh.reason == HaltReason::GAP);
        CHECK(fh.expected == 11);
        CHECK(fh.seen == 13); // the real HOLED source's seen; the BEHIND one counts as holed without a seen
    }
}

TEST_CASE("BehindTest.dwellStartsAfterTheFirstProbe")
{
    // After a switch the backlog gauge still holds the previous source's value (0, at its head) until the
    // new source's first probe; it must not make the new one BEHIND
    Direct d(2, [](BridgeSettings &s) { s.behindDwell = 10'000ms; });
    d.core.bound = EPOCH;
    d.core.cursor = 10;
    d.start();
    d.archiveMetrics.sourceBacklogBytes[1].store(0);
    REQUIRE(d.rec(TEMPLATE_TRADE, 13, EPOCH, 0, 0) == SinkAction::ABORT); // source 0 has a hole at 11: 11 exists
    REQUIRE(d.domain->takeSourceCommand().kind == SourceCommandKind::SWITCH);
    d.attach(1, 0);
    REQUIRE(d.domain->current() == 1);
    for (int i = 0; i < 1200; ++i) // 12 s: the first probe of B would land at 10 s
    {
        d.tick(10ms);
    }
    d.archiveMetrics.sourceBacklogBytes[1].store(5'000'000); // B's first probe: it has a backlog
    for (int i = 0; i < 300; ++i)
    {
        d.tick(10ms);
    }
    const VerdictKind b = d.domain->verdicts().at(1).kind;
    CHECK(b == VerdictKind::UNKNOWN);
}

TEST_CASE("BehindTest.beforeAnyEpochEmptySourcesAreLookedAtOncePerMinute")
{
    // no journal yet, no epoch bound: nothing tells an own record from a foreign one, so there is no scout and the
    // sources are looked at in turn
    Rig rig(2);
    rig.core.bound = 0;
    rig.core.cursor = 0;
    rig.up();
    rig.runFor(300'000ms);
    CHECK(opened(rig) == 0);
    const std::uint64_t failovers = BridgeMetrics::get(rig.metrics.sourceFailovers);
    CHECK(failovers >= 1);
    CHECK(failovers <= 6);
    CHECK(rig.core.feedHalts.empty());
}

TEST_CASE("BehindTest.allBehindParksOnTheLastLiveSource")
{
    VerdictTable t(2);
    t.atE(11);
    Verdict behind;
    behind.kind = VerdictKind::BEHIND;
    (void)t.set(0, behind, TimePoint{});
    (void)t.set(1, behind, TimePoint{});
    const Decision d = decide(t, false, 1);
    CHECK(d.row == DecisionRow::ALL_BEHIND);
    CHECK(d.target == 1);
}
