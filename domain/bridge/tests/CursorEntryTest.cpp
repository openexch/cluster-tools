// The record at the core's cursor is offered again before a read of another recording goes on (CursorEntry.cpp), and what
// proves that the record behind it exists.
#include "doctest/doctest.h"

#include "BridgeTestSupport.h"

using namespace ct_bridge_test;

namespace {

// The records from..to as a member that lost them wrote them anew: the same numbers, another content.
void appendOther(SimArchive &a, SimRecording &r, std::int64_t from, std::int64_t to)
{
    for (std::int64_t s = from; s <= to; ++s)
    {
        a.append(r, flagged(TEMPLATE_TRADE, s, EPOCH, 0x11));
    }
}

// A bridge that has just started against a core that already applied 1..cursor of the first history.
void appliedBefore(Rig &rig, std::int64_t cursor)
{
    rig.core.bound = EPOCH;
    rig.core.cursor = cursor;
    rig.core.consumePosition = 64 * cursor;
    for (std::int64_t s = 1; s <= cursor; ++s)
    {
        FakeRecord r;
        r.seq = s;
        r.epoch = EPOCH;
        r.egress = 64 * s;
        rig.core.digests[s] = StubCore::digestOf(r, 1 == s ? T_ME_ENGINE_CONFIG : T_ME_JOURNAL_TRADE);
    }
}

std::uint64_t checks(const Rig &rig) { return BridgeMetrics::get(rig.metrics.cursorEntryChecks); }

bool differs(const Rig &rig) { return rig.domain->view().haltDetail == HaltDetail::CURSOR_ENTRY_DIFFERS; }

// The other lane, which reads a member of the true history, feeds from..to.
void otherLane(StubCore &core, std::int64_t from, std::int64_t to)
{
    const std::int64_t applying = core.applyingFrom;
    core.applyingFrom = OTHER_LANE;
    for (std::int64_t s = from; s <= to; ++s)
    {
        const std::uint16_t t = 1 == s ? TEMPLATE_CONFIG : TEMPLATE_TRADE;
        FakeRecord r;
        r.seq = s;
        r.epoch = EPOCH;
        r.egress = 64 * s;
        r.flag = makeFrame(t, s, EPOCH, 64 * s).back();
        CHECK(core.admit(r, 1 == s ? T_ME_ENGINE_CONFIG : T_ME_JOURNAL_TRADE));
    }
    core.applyingFrom = applying;
}

// Records of the other history that the core booked.
int foreignBooked(const StubCore &core)
{
    int n = 0;
    for (const auto &[seq, digest] : core.digests)
    {
        FakeRecord r;
        r.seq = seq;
        r.egress = 64 * seq;
        r.flag = 0x11;
        n += digest == StubCore::digestOf(r, T_ME_JOURNAL_TRADE) ? 1 : 0;
    }
    return n;
}

// Runs `act` once, between a check of the record at the cursor and the query behind it.
void afterTheCheck(Rig &rig, std::function<void(StubCore &)> act)
{
    rig.core.outcomeFor = [&rig, act = std::move(act), done = false](const FakeFrame &f) mutable {
        const auto &offered = rig.core.offered;
        if (!done && T_QUERY_FEED_POSITION == f.moneyTemplate && !offered.empty() && offered.back().atCursor)
        {
            done = true;
            act(rig.core);
        }
        return OfferOutcome::OK;
    };
}

}

TEST_CASE("CursorEntryTest.anotherSourceIsReadOnOnlyAfterTheCoreAgreed")
{
    for (int lag : { 0, 5 })
    {
        CAPTURE(lag);
        Rig rig(2);
        rig.lag = lag;
        for (std::size_t i = 0; i < 2; ++i)
        {
            appendJournal(rig.archive(i), rig.archive(i).record(), 1, 10);
        }
        rig.up();
        REQUIRE(rig.runUntil([&] { return rig.core.cursor == 10; }));
        CHECK(checks(rig) == 0); // one recording from its first record on: nothing to compare
        const std::size_t from = rig.domain->current();
        rig.archive(from).reachable = false;
        rig.archive(from).dropImageNow = true;
        appendJournal(rig.archive(1 - from), rig.archive(1 - from).recordings.front(), 11, 20);
        REQUIRE(rig.runUntil([&] { return rig.core.cursor == 20; }));
        CHECK(checks(rig) == 1);
        CHECK(rig.core.feedHalts.empty());
        CHECK(rig.core.aboveCursorPlusOne == 0);
    }
}

TEST_CASE("CursorEntryTest.anotherHistoryAtTheCursorStopsTheFeed")
{
    // The member booked 8, 9 and 10 into the core, lost them, and wrote others under the same numbers.
    for (int lag : { 0, 5 })
    {
        CAPTURE(lag);
        Rig rig(1);
        rig.lag = lag;
        SimRecording &old = rig.archive(0).record();
        appendJournal(rig.archive(0), old, 1, 10);
        rig.up();
        REQUIRE(rig.runUntil([&] { return rig.core.cursor == 10; }));
        rig.archive(0).stop(old);
        appendOther(rig.archive(0), rig.archive(0).record(), 8, 15);
        rig.runFor(600'000ms);
        CHECK(rig.core.cursor == 10); // 11 of the other history would be a trade between orders the core never saw
        CHECK(rig.domain->view().halt == BridgeHalt::SOURCE_SCHEMA);
        CHECK(rig.domain->view().haltDetail == HaltDetail::CURSOR_ENTRY_DIFFERS);
        CHECK(checks(rig) == 1); // it stays: no re-scan can settle which history is true
        rig.domain->onSessionDown(rig.now);
        rig.runFor(1'000ms);
        rig.domain->onSessionUp(rig.now);
        rig.runFor(60'000ms);
        CHECK(rig.core.cursor == 10);
        CHECK(rig.domain->view().haltDetail == HaltDetail::CURSOR_ENTRY_DIFFERS);
    }
}

TEST_CASE("CursorEntryTest.aRestartedBridgeComparesFirst")
{
    for (bool same : { true, false })
    {
        CAPTURE(same);
        Rig rig(1);
        appliedBefore(rig, 10);
        SimRecording &r = rig.archive(0).record();
        appendJournal(rig.archive(0), r, 1, 9);
        if (same)
        {
            appendJournal(rig.archive(0), r, 10, 12);
        }
        else
        {
            appendOther(rig.archive(0), r, 10, 12);
        }
        rig.up();
        rig.runFor(120'000ms);
        CHECK(rig.core.cursor == (same ? 12 : 10));
        CHECK((rig.domain->view().haltDetail == HaltDetail::CURSOR_ENTRY_DIFFERS) == !same);
    }
}

TEST_CASE("CursorEntryTest.aLatchOfTheCoreHidesNoAnswer")
{
    // The core is halted already, so a difference sets no new latch: its count of differing duplicates says it.
    for (bool same : { true, false })
    {
        for (HaltReason latch : { HaltReason::SOURCE_SCHEMA, HaltReason::SETTLE_REFUSED })
        {
            CAPTURE(same);
            Rig rig(1);
            appliedBefore(rig, 10);
            rig.core.latch = static_cast<std::uint8_t>(latch);
            rig.core.latchClearAt = 11;
            appendJournal(rig.archive(0), rig.archive(0).record(), 1, 9);
            if (same)
            {
                appendJournal(rig.archive(0), rig.archive(0).recordings.front(), 10, 12);
            }
            else
            {
                appendOther(rig.archive(0), rig.archive(0).recordings.front(), 10, 12);
            }
            rig.up();
            rig.runFor(120'000ms);
            CHECK(rig.core.cursor == (same ? 12 : 10));
            CHECK(differs(rig) == !same);
            CHECK(checks(rig) == 1);
        }
    }
}

TEST_CASE("CursorEntryTest.aRecordTheArchiveNoLongerHoldsIsCountedNotWaitedFor")
{
    Rig rig(1);
    appliedBefore(rig, 10);
    appendJournal(rig.archive(0), rig.archive(0).record(), 11, 15); // a clean restart, and the older recording purged
    rig.up();
    REQUIRE(rig.runUntil([&] { return rig.core.cursor == 15; }));
    CHECK(checks(rig) == 0);
    CHECK(BridgeMetrics::get(rig.metrics.cursorEntryAbsent) == 1);
}

TEST_CASE("CursorEntryTest.anOrdinaryRestartOfTheWriterNeedsNoCheck")
{
    Rig rig(1);
    SimRecording &old = rig.archive(0).record();
    appendJournal(rig.archive(0), old, 1, 10);
    rig.up();
    REQUIRE(rig.runUntil([&] { return rig.core.cursor == 10; }));
    rig.archive(0).stop(old);
    rig.runFor(5'000ms);
    CHECK(rig.domain->view().archiveWaits[0] == ArchiveWait::NEWEST_STOPPED);
    CHECK(rig.core.feedHalts.empty());
    appendJournal(rig.archive(0), rig.archive(0).record(), 11, 20);
    REQUIRE(rig.runUntil([&] { return rig.core.cursor == 20; }));
    CHECK(checks(rig) == 0);
    CHECK(rig.domain->view().archiveWaits[0] == ArchiveWait::NONE);
}

TEST_CASE("CursorEntryTest.theLostTailIsNotBooked")
{
    // Every member's old recording runs to 100, the history went back to 90: at a restart nothing above 90 of the old
    // recordings reaches the core, whichever member the bridge reads.
    Rig rig(3);
    for (std::size_t i = 0; i < 3; ++i)
    {
        SimRecording &old = rig.archive(i).record();
        appendJournal(rig.archive(i), old, 1, 100);
        rig.archive(i).stop(old);
    }
    rig.up();
    rig.runFor(30'000ms);
    CHECK(rig.core.cursor == 0); // nobody knows yet what is taken back
    for (std::size_t i = 0; i < 3; ++i)
    {
        appendOther(rig.archive(i), rig.archive(i).record(), 91, 110);
    }
    const bool reached = rig.runUntil([&] { return rig.core.cursor == 110; });
    int old = 0;
    for (const FakeFrame &f : rig.core.offered)
    {
        for (const FakeRecord &r : f.records)
        {
            old += r.seq > 90 && r.flag != 0x11 ? 1 : 0;
        }
    }
    CHECK(old == 0);
    CHECK(reached);
    CHECK(rig.core.feedHalts.empty());
}

// ---- what proves that e exists

TEST_CASE("CursorEntryTest.anUnreadableArchiveIsNoLossInAQuietMarket")
{
    const auto bad = [](std::int64_t s) {
        Bytes b = makeFrame(TEMPLATE_TRADE, s, EPOCH, 64 * s);
        b[4] = 99;
        return b;
    };
    for (int kind : { 0, 1, 2 })
    {
        for (std::size_t n : { std::size_t(2), std::size_t(3) })
        {
            CAPTURE(kind);
            CAPTURE(n);
            Rig rig(n);
            for (std::size_t i = 0; i < n; ++i)
            {
                SimRecording &r = rig.archive(i).record();
                if (1 != i)
                {
                    appendJournal(rig.archive(i), r, 1, 10);
                }
                else if (0 == kind) // torn below the cursor
                {
                    appendJournal(rig.archive(i), r, 1, 4);
                    rig.archive(i).append(r, bad(5));
                }
                else if (1 == kind) // another exchange's journal
                {
                    appendJournal(rig.archive(i), r, 1, 10, EPOCH - 1);
                }
                else
                {
                    rig.archive(i).append(r, bad(1));
                }
            }
            rig.up();
            REQUIRE(rig.runUntil([&] { return rig.core.cursor == 10; }));
            rig.runFor(600'000ms);
            CHECK(rig.core.feedHalts.empty());
            CHECK(rig.domain->view().halt == BridgeHalt::NONE);
        }
    }
}

TEST_CASE("CursorEntryTest.aRefusedRecordDirectlyBehindTheCursorIsALoss")
{
    Rig rig(2);
    for (std::size_t i = 0; i < 2; ++i)
    {
        appendJournal(rig.archive(i), rig.archive(i).record(), 1, 10);
    }
    rig.up();
    REQUIRE(rig.runUntil([&] { return rig.core.cursor == 10; }));
    const std::size_t other = 1 - rig.domain->current();
    Bytes torn = makeFrame(TEMPLATE_TRADE, 11, EPOCH, 64 * 11);
    torn[4] = 99; // unreadable, but something was written after 10
    rig.archive(other).append(rig.archive(other).recordings.front(), torn);
    CHECK(rig.runUntil([&] { return !rig.core.feedHalts.empty(); }, 600'000ms));
}

TEST_CASE("CursorEntryTest.anEmptiedArchiveHidesNoLoss")
{
    for (bool stale : { false, true })
    {
        CAPTURE(stale);
        Rig rig(3);
        for (std::size_t i = 0; i < 3; ++i)
        {
            appendJournal(rig.archive(i), rig.archive(i).record(), 1, 10);
        }
        rig.up();
        REQUIRE(rig.runUntil([&] { return rig.core.cursor == 10; }));
        REQUIRE(rig.domain->current() == 0);
        rig.archive(2).recordings.clear(); // back with a new disk; the backlog of its last read was never taken back
        rig.archiveMetrics.sourceBacklogBytes[2].store(stale ? 320 : 0);
        rig.archive(1).stop(rig.archive(1).recordings.front());
        appendJournal(rig.archive(1), rig.archive(1).record(), 13, 15); // 11 and 12 are lost
        const bool halted = rig.runUntil([&] { return !rig.core.feedHalts.empty(); }, 1'800'000ms);
        CHECK(halted);
    }
}

TEST_CASE("CursorEntryTest.aReplacedDiskHidesNoLoss")
{
    // the followed member dies in the middle of a read and comes back with an empty archive; later a record is lost
    Rig rig(3);
    for (std::size_t i = 0; i < 3; ++i)
    {
        SimRecording &r = rig.archive(i).record();
        appendJournal(rig.archive(i), r, 1, 19'990);
        rig.archive(i).stop(r);
        appendJournal(rig.archive(i), rig.archive(i).record(), 19'991, 20'000);
    }
    rig.up();
    REQUIRE(rig.runUntil([&] { return rig.core.cursor >= 5'000; }));
    const std::size_t dead = rig.domain->current();
    rig.archive(dead).reachable = false;
    rig.archive(dead).dropImageNow = true;
    rig.archive(dead).recordings.clear();
    REQUIRE(rig.runUntil([&] { return rig.core.cursor == 20'000; }, 600'000ms));
    rig.archive(dead).reachable = true;
    rig.runFor(60'000ms);
    const std::size_t next = (dead + 1) % 3;
    const std::size_t holed = next == rig.domain->current() ? (dead + 2) % 3 : next;
    rig.archive(holed).stop(rig.archive(holed).recordings.back());
    appendJournal(rig.archive(holed), rig.archive(holed).record(), 20'003, 20'005);
    const bool halted = rig.runUntil([&] { return !rig.core.feedHalts.empty(); }, 1'800'000ms);
    CHECK(halted);
}

TEST_CASE("CursorEntryTest.twoSourcesThatHoldTheNextRecordAskOnce")
{
    // The followed source gets the record in the moment the scout is about to take over with it: each one's answer must
    // not make the bridge ask the other again.
    for (int late = 1'400; late <= 1'600; late += 10)
    {
        CAPTURE(late);
        Rig rig(2);
        for (std::size_t i = 0; i < 2; ++i)
        {
            appendJournal(rig.archive(i), rig.archive(i).record(), 1, 10);
        }
        rig.up();
        REQUIRE(rig.runUntil([&] { return rig.core.cursor == 10; }));
        rig.runFor(5'000ms);
        const std::size_t followed = rig.domain->current();
        appendJournal(rig.archive(1 - followed), rig.archive(1 - followed).recordings.front(), 11, 12);
        rig.runFor(std::chrono::milliseconds(late));
        appendJournal(rig.archive(followed), rig.archive(followed).recordings.front(), 11, 12);
        const bool reached = rig.runUntil([&] { return rig.core.cursor == 12; }, 5'000ms);
        CHECK(reached);
        CHECK(checks(rig) <= 2);
    }
}

TEST_CASE("CursorEntryTest.aNewSyncComparesAgain")
{
    // While this bridge was away another lane fed the core a different 10 (its own offer of 10 was lost).
    Rig rig(1);
    SimRecording &r = rig.archive(0).record();
    appendJournal(rig.archive(0), r, 1, 10);
    rig.up();
    REQUIRE(rig.runUntil([&] { return rig.core.cursor == 10; }));
    REQUIRE(rig.runUntil([&] { return rig.domain->view().cursor == 10; }, 60'000ms));
    rig.core.digests[10] ^= 1;
    rig.domain->onFence(FenceTrigger::NEW_LEADER, rig.now);
    rig.domain->onSessionUp(rig.now);
    appendJournal(rig.archive(0), r, 11, 15);
    rig.runFor(60'000ms);
    CHECK(rig.core.cursor == 10);
    CHECK(rig.domain->view().haltDetail == HaltDetail::CURSOR_ENTRY_DIFFERS);
}

TEST_CASE("CursorEntryTest.aRecordThatWasLostOnTheWayIsCompared")
{
    // This bridge's 10 is lost with the leader, another lane feeds a different 10 and then a broken 11.
    Rig rig(1);
    SimRecording &r = rig.archive(0).record();
    appendJournal(rig.archive(0), r, 1, 9);
    rig.up();
    REQUIRE(rig.runUntil([&] { return rig.core.cursor == 9; }));
    rig.core.commitImmediately = false;
    appendJournal(rig.archive(0), r, 10, 11);
    REQUIRE(rig.runUntil([&] { return rig.domain->view().last == 11; }, 5'000ms));
    rig.runFor(500ms); // both are offered
    rig.core.elect();
    rig.core.cursor = 10;
    rig.core.digests[10] = 1;
    rig.core.latch = static_cast<std::uint8_t>(HaltReason::SETTLE_REFUSED);
    rig.core.commitImmediately = true;
    rig.domain->onFence(FenceTrigger::NEW_LEADER, rig.now);
    rig.domain->onSessionUp(rig.now);
    appendJournal(rig.archive(0), r, 12, 15);
    rig.runFor(60'000ms);
    CHECK(rig.core.cursor == 10);
    CHECK(differs(rig));
}

TEST_CASE("CursorEntryTest.aRefusedRecordBehindTheCursorNeedsNoOperator")
{
    // The core refuses every copy of 6 but the third one's: under its latch the other sources are compared and tried.
    Rig rig(3);
    for (std::size_t i = 0; i < 2; ++i)
    {
        SimRecording &r = rig.archive(i).record();
        appendJournal(rig.archive(i), r, 1, 5);
        rig.archive(i).append(r, flagged(TEMPLATE_TRADE, 6, EPOCH, FLAG_POISON));
        appendJournal(rig.archive(i), r, 7, 12);
    }
    appendJournal(rig.archive(2), rig.archive(2).record(), 1, 12);
    rig.up();
    CHECK(rig.runUntil([&] { return rig.core.cursor == 12; }, 300'000ms));
    CHECK(rig.core.latch == 0);
}

TEST_CASE("CursorEntryTest.theNextSourceIsComparedAtWhatTheCoreHas")
{
    // As above, but the second source holds another 5: it is offered at the core's cursor, never as the next record.
    Rig rig(2);
    SimRecording &a = rig.archive(0).record();
    appendJournal(rig.archive(0), a, 1, 5);
    rig.archive(0).append(a, flagged(TEMPLATE_TRADE, 6, EPOCH, FLAG_POISON));
    SimRecording &b = rig.archive(1).record();
    appendJournal(rig.archive(1), b, 1, 4);
    appendOther(rig.archive(1), b, 5, 12);
    rig.up();
    rig.runFor(300'000ms);
    CHECK(rig.core.cursor == 5);
    CHECK(differs(rig));
}

TEST_CASE("CursorEntryTest.aRepairedRecordIsReadAlthoughTheLeaderChanged")
{
    // 11 is broken everywhere, and the leader changed. The member then writes 11 anew in a new recording.
    Rig rig(1);
    SimRecording &r = rig.archive(0).record();
    appendJournal(rig.archive(0), r, 1, 10);
    rig.up();
    REQUIRE(rig.runUntil([&] { return rig.core.cursor == 10; }));
    rig.domain->onFence(FenceTrigger::NEW_LEADER, rig.now);
    Bytes bad = makeFrame(TEMPLATE_TRADE, 11, EPOCH, 64 * 11);
    putLe16(bad, 4, 3);
    rig.archive(0).append(r, bad);
    rig.domain->onSessionUp(rig.now);
    REQUIRE(rig.runUntil([&] { return !rig.core.feedHalts.empty(); }, 120'000ms));
    rig.archive(0).stop(r);
    appendJournal(rig.archive(0), rig.archive(0).record(), 11, 15);
    const bool reached = rig.runUntil([&] { return rig.core.cursor == 15; }, 300'000ms);
    CHECK(reached);
}

TEST_CASE("CursorEntryTest.aBrokenRecordFarBelowTheCursorStopsNoRestartedBridge")
{
    Rig rig(1);
    appliedBefore(rig, 25);
    SimRecording &old = rig.archive(0).record();
    Bytes bad = makeFrame(TEMPLATE_TRADE, 10, EPOCH, 64 * 10);
    putLe16(bad, 4, 3);
    appendJournal(rig.archive(0), old, 1, 9);
    rig.archive(0).append(old, bad);
    rig.archive(0).stop(old);
    appendJournal(rig.archive(0), rig.archive(0).record(), 11, 30);
    rig.up();
    CHECK(rig.runUntil([&] { return rig.core.cursor == 30; }, 60'000ms));
}

// ---- two lanes: what the core found is not forgotten, whoever shows it

TEST_CASE("CursorEntryTest.aDifferenceAmongTheDuplicatesStopsTheLane")
{
    // The other lane is ahead. This one offers 11 of another history: the core says so in every report from then on.
    for (std::int64_t records : { 13, 15 })
    {
        CAPTURE(records);
        Rig rig(1);
        otherLane(rig.core, 1, 10);
        SimRecording &r = rig.archive(0).record();
        appendJournal(rig.archive(0), r, 1, 10);
        rig.up();
        rig.runFor(5'000ms);
        otherLane(rig.core, 11, 15);
        appendOther(rig.archive(0), r, 11, records);
        rig.runFor(60'000ms);
        appendOther(rig.archive(0), r, records + 1, 20);
        rig.runFor(60'000ms);
        CHECK(rig.core.cursor == 15);
        CHECK(foreignBooked(rig.core) == 0);
        CHECK(differs(rig));
    }
}

TEST_CASE("CursorEntryTest.noQueryEndsTheBlockWithoutAComparison")
{
    // The core refuses what comes behind a differing record. The periodic query is on its way at that moment, and the
    // next records are right behind it: neither it nor the query of the new sync may let them in.
    for (bool rejectsArrive : { true, false })
    {
        CAPTURE(rejectsArrive);
        Rig rig(1);
        otherLane(rig.core, 1, 10);
        SimRecording &r = rig.archive(0).record();
        appendJournal(rig.archive(0), r, 1, 10);
        rig.up();
        rig.runFor(5'000ms);
        rig.egressFilter = [&](const CoreEgress &e) { return rejectsArrive || CoreEgress::REJECT != e.kind; };
        rig.core.beforeReport = [](StubCore &core) {
            CHECK((1 != core.differing || 1 == core.blocked.size())); // the second one is the comparison's
        };
        otherLane(rig.core, 11, 11);
        rig.core.commitImmediately = false;
        REQUIRE(rig.runUntil([&] { return !rig.core.pending.empty(); }, 30'000ms)); // the periodic query
        for (std::int64_t s = 11; s <= 13; ++s)
        {
            appendOther(rig.archive(0), r, s, s);
            rig.runFor(100ms); // each in a frame of its own
        }
        appendOther(rig.archive(0), r, 14, 20);
        rig.core.commitImmediately = true;
        rig.core.commit();
        rig.runFor(60'000ms);
        CHECK(rig.core.cursor == 11);
        CHECK(foreignBooked(rig.core) == 0);
        CHECK(rig.core.blockedRefusals > 0);
        CHECK(rig.core.gapRejects == 0);
        CHECK((rig.metrics.fenceCount(FenceTrigger::SETTLE_REJECTED_DIFFERS) > 0) == rejectsArrive);
        CHECK(differs(rig));
    }
}

TEST_CASE("CursorEntryTest.theOtherLaneClearsTheLatchBeforeAnyReport")
{
    Rig rig(1);
    otherLane(rig.core, 1, 10);
    SimRecording &r = rig.archive(0).record();
    appendJournal(rig.archive(0), r, 1, 10);
    rig.up();
    rig.runFor(5'000ms);
    otherLane(rig.core, 11, 15);
    appendOther(rig.archive(0), r, 11, 15);
    REQUIRE(rig.runUntil([&] { return 0 != rig.core.latch; }, 30'000ms, 1ms));
    otherLane(rig.core, 16, 16);
    REQUIRE(rig.core.latch == 0);
    rig.runFor(2'000ms); // one report
    appendOther(rig.archive(0), r, 16, 20);
    rig.runFor(60'000ms);
    CHECK(rig.core.cursor == 16);
    CHECK(foreignBooked(rig.core) == 0);
    CHECK(differs(rig));
}

TEST_CASE("CursorEntryTest.theOtherLaneClearsTheLatchBeforeTheAnswer")
{
    Rig rig(1);
    otherLane(rig.core, 1, 10);
    SimRecording &r = rig.archive(0).record();
    appendJournal(rig.archive(0), r, 1, 9);
    appendOther(rig.archive(0), r, 10, 20);
    afterTheCheck(rig, [](StubCore &core) {
        CHECK(core.latch != 0);
        otherLane(core, 11, 11);
        CHECK(core.latch == 0);
    });
    rig.up();
    rig.runFor(120'000ms);
    CHECK(rig.core.cursor == 11);
    CHECK(foreignBooked(rig.core) == 0);
    CHECK(differs(rig));
}

TEST_CASE("CursorEntryTest.aReportFromBeforeTheOfferSaysNothingAboutIt")
{
    // The report shows 11, which the other lane fed; this lane's own 11 is still on its way behind the query.
    Rig rig(1);
    otherLane(rig.core, 1, 10);
    SimRecording &r = rig.archive(0).record();
    appendJournal(rig.archive(0), r, 1, 10);
    rig.up();
    rig.runFor(5'000ms);
    rig.core.commitImmediately = false;
    REQUIRE(rig.runUntil([&] { return !rig.core.pending.empty(); }, 30'000ms)); // the periodic query
    REQUIRE(rig.core.pending.front().second.moneyTemplate == T_QUERY_FEED_POSITION);
    appendOther(rig.archive(0), r, 11, 11);
    rig.runFor(200ms);
    REQUIRE(rig.core.pending.size() >= 2);
    otherLane(rig.core, 11, 11);
    rig.core.commitFirst(1);
    rig.runFor(50ms);
    rig.core.commitImmediately = true;
    rig.core.commit();
    rig.domain->onFence(FenceTrigger::NEW_LEADER, rig.now);
    rig.domain->onSessionUp(rig.now);
    appendOther(rig.archive(0), r, 12, 20);
    rig.runFor(60'000ms);
    CHECK(rig.core.cursor == 11);
    CHECK(foreignBooked(rig.core) == 0);
    CHECK(differs(rig));
}

TEST_CASE("CursorEntryTest.theHaltOfTheOtherLaneIsNoDifference")
{
    // The other lane halts on a broken 11 between the check and its answer. 11 is then written anew.
    Rig rig(1);
    otherLane(rig.core, 1, 10);
    SimRecording &r = rig.archive(0).record();
    appendJournal(rig.archive(0), r, 1, 10);
    afterTheCheck(rig, [](StubCore &core) { core.setLatch(static_cast<std::uint8_t>(HaltReason::SOURCE_SCHEMA), 11, 11, 11); });
    rig.up();
    rig.runFor(20'000ms);
    CHECK(rig.core.latch != 0);
    CHECK_FALSE(differs(rig));
    rig.core.latch = 0;
    otherLane(rig.core, 11, 12);
    appendJournal(rig.archive(0), r, 11, 20);
    rig.runFor(60'000ms);
    CHECK(rig.core.cursor == 20);
    CHECK(rig.core.feedHalts.empty());
}

TEST_CASE("CursorEntryTest.whatTheOtherLaneIsToldIsNotForThisOne")
{
    // Both lanes compare at the same moment, and it is the other one that differs.
    Rig rig(1);
    otherLane(rig.core, 1, 10);
    SimRecording &r = rig.archive(0).record();
    appendJournal(rig.archive(0), r, 1, 12);
    afterTheCheck(rig, [](StubCore &core) {
        ++core.differing;
        core.lastDifferingSeq = 10;
        core.lastDifferingIdentity = OTHER_LANE;
    });
    rig.up();
    CHECK(rig.runUntil([&] { return rig.core.cursor == 12; }, 5'000ms));
    CHECK(checks(rig) == 2); // the core waits for a query with the count as it is
    CHECK(rig.core.feedHalts.empty());
}

TEST_CASE("CursorEntryTest.theAnswerIsAboutTheRecordThatWasAsked")
{
    // Between the question and the answer the member comes back with another history under the same numbers.
    for (int wait : { 200, 500, 1'000, 3'000 })
    {
        CAPTURE(wait);
        Rig rig(1);
        otherLane(rig.core, 1, 10);
        appendJournal(rig.archive(0), rig.archive(0).record(), 1, 10);
        bool asked = false;
        afterTheCheck(rig, [&](StubCore &) { asked = true; });
        rig.up();
        REQUIRE(rig.runUntil([&] { return asked; }, 5'000ms));
        rig.deliverEgress = false;
        rig.archive(0).dropImageNow = true;
        rig.archive(0).recordings.clear();
        appendOther(rig.archive(0), rig.archive(0).record(), 1, 15);
        rig.runFor(std::chrono::milliseconds(wait));
        rig.deliverEgress = true;
        rig.runFor(60'000ms);
        CHECK(rig.core.cursor == 10);
        CHECK(foreignBooked(rig.core) == 0);
        CHECK(differs(rig));
        CHECK(checks(rig) == 2);
    }
}

TEST_CASE("CursorEntryTest.severalDifferencesAtOnceAreAskedApart")
{
    // This lane's copy differs, and the other lane's differs behind it: the report names only the last one.
    Rig rig(1);
    otherLane(rig.core, 1, 10);
    SimRecording &r = rig.archive(0).record();
    appendJournal(rig.archive(0), r, 1, 9);
    appendOther(rig.archive(0), r, 10, 15);
    afterTheCheck(rig, [](StubCore &core) {
        ++core.differing;
        core.lastDifferingSeq = 10;
        core.lastDifferingIdentity = OTHER_LANE;
    });
    rig.up();
    rig.runFor(60'000ms);
    CHECK(rig.core.cursor == 10);
    CHECK(checks(rig) == 2);
    CHECK(differs(rig));
}

TEST_CASE("CursorEntryTest.anotherBridgesDifferenceBehindThisOnesIsNoAgreement")
{
    // This bridge's 11 differed while it streamed, then another bridge's did, and only then a report comes: it names the
    // other bridge. The core's own refusal may be lost with a leader change.
    for (bool rejectsArrive : { true, false })
    {
        CAPTURE(rejectsArrive);
        Rig rig(1);
        otherLane(rig.core, 1, 10);
        SimRecording &r = rig.archive(0).record();
        appendJournal(rig.archive(0), r, 1, 10);
        rig.up();
        rig.runFor(5'000ms);
        REQUIRE(checks(rig) == 1);
        rig.egressFilter = [&](const CoreEgress &e) { return rejectsArrive || CoreEgress::REJECT != e.kind; };
        rig.deliverEgress = false;
        otherLane(rig.core, 11, 11);
        appendOther(rig.archive(0), r, 11, 11);
        REQUIRE(rig.runUntil([&] { return 1 == rig.core.differing; }, 5'000ms));
        REQUIRE(rig.core.lastDifferingIdentity == rig.settings.identity);
        ++rig.core.differing;
        rig.core.lastDifferingIdentity = OTHER_LANE;
        rig.core.beforeReport = [](StubCore &core) {
            CHECK((2 != core.differing || 1 == core.blocked.size())); // the third one is the comparison's
        };
        rig.deliverEgress = true;
        appendOther(rig.archive(0), r, 12, 20);
        rig.runFor(60'000ms);
        CHECK(rig.core.cursor == 11);
        CHECK(foreignBooked(rig.core) == 0);
        CHECK(checks(rig) == 2);
        CHECK(differs(rig));
    }
}

TEST_CASE("CursorEntryTest.anAgreementLostWithTheLeaderIsAskedForAgain")
{
    // The core found the record equal, and its report is lost with the leader. The new leader is asked again.
    Rig rig(1);
    otherLane(rig.core, 1, 10);
    SimRecording &r = rig.archive(0).record();
    appendJournal(rig.archive(0), r, 1, 20);
    bool answered = false;
    afterTheCheck(rig, [&](StubCore &) { answered = true; });
    rig.egressFilter = [&](const CoreEgress &e) { return !answered || CoreEgress::REPORT != e.kind; };
    rig.up();
    REQUIRE(rig.runUntil([&] { return answered; }, 5'000ms));
    rig.runFor(200ms);
    CHECK(checks(rig) == 1);
    CHECK(rig.core.cursor == 10); // nothing goes on without the report
    rig.domain->onFence(FenceTrigger::NEW_LEADER, rig.now);
    rig.egressFilter = nullptr;
    std::uint64_t checksAtFirst = 0; // when the first new record was booked
    rig.egressTap = [&](const CoreEgress &) {
        if (0 == checksAtFirst && rig.core.cursor > 10)
        {
            checksAtFirst = checks(rig);
        }
    };
    rig.domain->onSessionUp(rig.now);
    rig.runFor(30'000ms);
    CHECK(rig.core.cursor == 20);
    CHECK(checksAtFirst == 2);
    CHECK(rig.core.differing == 0);
}

TEST_CASE("CursorEntryTest.aRefusedBridgeFeedsAgainFromTheRepairedMember")
{
    // The whole way: refused while it streams, halted, the member repaired into a new recording, compared, and then a
    // record of this bridge is booked again in the same session.
    Rig rig(1);
    otherLane(rig.core, 1, 10);
    SimRecording &r = rig.archive(0).record();
    appendJournal(rig.archive(0), r, 1, 10);
    rig.up();
    rig.runFor(5'000ms);
    otherLane(rig.core, 11, 11);
    for (std::int64_t s = 11; s <= 15; ++s)
    {
        appendOther(rig.archive(0), r, s, s);
        rig.step();
    }
    REQUIRE(rig.runUntil([&] { return differs(rig); }, 10'000ms));
    CHECK(rig.core.cursor == 11);
    CHECK(rig.core.blocked.size() == 1);
    const std::uint64_t before = checks(rig);
    rig.archive(0).dropImageNow = true;
    rig.archive(0).recordings.clear();
    SimRecording &repaired = rig.archive(0).record();
    appendJournal(rig.archive(0), repaired, 1, 11);
    otherLane(rig.core, 12, 12); // the market goes on, and this clears the core's halt
    appendJournal(rig.archive(0), repaired, 12, 12);
    REQUIRE(rig.core.latch == 0);
    rig.runFor(300'000ms);
    CHECK(rig.domain->view().halt == BridgeHalt::NONE);
    CHECK(rig.core.blocked.empty());
    CHECK(checks(rig) == before + 1);
    CHECK(rig.core.cursor == 12);
    appendJournal(rig.archive(0), repaired, 13, 14);
    rig.runFor(5'000ms);
    CHECK(rig.core.cursor == 14);
    CHECK(foreignBooked(rig.core) == 0);
}

// ---- a record that an operator skipped: the core takes any copy of it

TEST_CASE("CursorEntryTest.behindASkippedRecordTheOneBelowItIsCompared")
{
    // The feed stood at 14 or 15, the operator skipped what came next, and this bridge's member has another history from 11
    // on. The bridge fed up to 10 itself, or it has just started and was never refused.
    for (bool fresh : { false, true })
    {
        for (int skips : { 1, 2 })
        {
            CAPTURE(fresh);
            CAPTURE(skips);
            Rig rig(1);
            otherLane(rig.core, 1, 10);
            SimRecording &r = rig.archive(0).record();
            appendJournal(rig.archive(0), r, 1, 10);
            if (!fresh)
            {
                rig.up();
                rig.runFor(5'000ms);
            }
            otherLane(rig.core, 11, 16 - skips);
            for (int i = 0; i < skips; ++i)
            {
                rig.core.operatorSkip();
            }
            REQUIRE(rig.core.cursor == 16);
            appendOther(rig.archive(0), r, 11, 25);
            if (fresh)
            {
                rig.up();
            }
            rig.runFor(120'000ms);
            CHECK(foreignBooked(rig.core) == 0);
            CHECK(rig.core.cursor == 16);
            CHECK(rig.core.differing > 0);
            CHECK(differs(rig));
        }
    }
}

TEST_CASE("CursorEntryTest.theCoresJournalIsReadOnBehindASkippedRecord")
{
    for (int skips : { 1, 2, 5 })
    {
        CAPTURE(skips);
        Rig rig(1);
        otherLane(rig.core, 1, 10);
        for (int i = 0; i < skips; ++i)
        {
            rig.core.operatorSkip();
        }
        appendJournal(rig.archive(0), rig.archive(0).record(), 1, 25);
        rig.up();
        REQUIRE(rig.runUntil([&] { return rig.core.cursor == 25; }, 10'000ms));
        CHECK(checks(rig) == 1);
        REQUIRE(rig.core.offered.size() > 1);
        CHECK(rig.core.offered[1].records.front().seq == 10); // the last record that the core knows
        CHECK(rig.core.feedHalts.empty());
        CHECK(BridgeMetrics::get(rig.metrics.cursorEntryAbsent) == 0);
    }
}

TEST_CASE("CursorEntryTest.aNumberNamedBeforeTheOwnRecordArrivedIsNotAskedAbout")
{
    // A query is under way, then the bridge sends 11 of another history. The other bridge's 11 is booked before both, so the
    // answer names 11. The other member holds the core's 11: the difference of the first one must not count against it.
    Rig rig(2);
    otherLane(rig.core, 1, 10);
    SimRecording &a = rig.archive(0).record();
    SimRecording &b = rig.archive(1).record();
    appendJournal(rig.archive(0), a, 1, 10);
    appendJournal(rig.archive(1), b, 1, 10);
    rig.up();
    rig.runFor(5'000ms);
    REQUIRE(rig.domain->current() == 0);
    rig.core.commitImmediately = false;
    REQUIRE(rig.runUntil([&] { return !rig.core.pending.empty(); }, 30'000ms));
    appendOther(rig.archive(0), a, 11, 11);
    rig.runFor(200ms);
    REQUIRE(rig.core.pending.size() >= 2);
    REQUIRE(rig.core.pending.front().second.records.empty());
    otherLane(rig.core, 11, 11);
    rig.core.commitFirst(1); // the query
    appendJournal(rig.archive(1), b, 11, 12);
    const std::uint64_t before = checks(rig);
    CHECK_FALSE(rig.runUntil([&] { return checks(rig) > before; }, 20'000ms, 5ms));
    rig.core.commitImmediately = true;
    rig.core.commit();
    rig.runFor(5'000ms);
    CHECK(rig.core.differing > 0);
    if (rig.core.cursor < 12)
    {
        otherLane(rig.core, 12, 12); // the other bridge clears the core's latch, and dies
    }
    appendJournal(rig.archive(1), b, 13, 20);
    CHECK(rig.runUntil([&] { return rig.core.cursor == 20; }, 600'000ms));
    CHECK(foreignBooked(rig.core) == 0);
}

TEST_CASE("CursorEntryTest.aRecordSkippedUnderTheBridgeIsNoAgreement")
{
    // The bridge sent 11, the core refused it, and the operator skipped it before the bridge heard of either: that this bridge
    // forwarded it, and that the core's cursor is there, proves nothing.
    // Its other member lost its tail and wrote other records from 10 on.
    Rig rig(2);
    appendJournal(rig.archive(0), rig.archive(0).record(), 1, 10);
    SimRecording &b = rig.archive(1).record();
    appendJournal(rig.archive(1), b, 1, 9);
    appendOther(rig.archive(1), b, 10, 20);
    rig.up();
    REQUIRE(rig.runUntil([&] { return rig.core.cursor == 10; }));
    REQUIRE(rig.domain->current() == 0);
    rig.archive(1).reachable = false; // until a report has answered for 11: nothing compares before
    rig.archive(1).dropImageNow = true;
    rig.core.refuseSeqs.insert(11);
    appendJournal(rig.archive(0), rig.archive(0).recordings.front(), 11, 11);
    REQUIRE(rig.runUntil([&] { return rig.core.latch != 0; }));
    REQUIRE(rig.core.cursor == 10);
    rig.core.operatorSkip();
    rig.core.latch = 0;
    const int queries = rig.core.queries;
    REQUIRE(rig.runUntil([&] { return rig.core.queries > queries; }, 30'000ms));
    rig.runFor(1'000ms); // a report behind 11: the core is there
    rig.archive(1).reachable = true;
    rig.archive(0).reachable = false;
    rig.archive(0).dropImageNow = true;
    rig.runFor(300'000ms);
    CHECK(foreignBooked(rig.core) == 0);
    CHECK(rig.core.cursor == 11);
}

TEST_CASE("CursorEntryTest.anArchiveWithTheSkippedRecordAndNotTheOneBelowIt")
{
    // The archive was purged up to the skipped record: it has the one at the cursor, and nothing the core could compare.
    for (bool differed : { false, true })
    {
        CAPTURE(differed);
        Rig rig(1);
        otherLane(rig.core, 1, 10);
        SimRecording &r = rig.archive(0).record();
        if (differed)
        {
            appendJournal(rig.archive(0), r, 1, 9);
            appendOther(rig.archive(0), r, 10, 10);
            rig.up();
            REQUIRE(rig.runUntil([&] { return differs(rig); }, 10'000ms));
            rig.archive(0).dropImageNow = true;
            rig.archive(0).recordings.clear();
        }
        rig.core.operatorSkip(); // 11
        appendJournal(rig.archive(0), differed ? rig.archive(0).record() : r, 11, 15);
        if (!differed)
        {
            rig.up();
        }
        rig.runFor(5'000ms);
        rig.core.latch = 0;
        rig.runFor(300'000ms);
        CHECK(rig.core.cursor == (differed ? 11 : 15));
        CHECK(differs(rig) == differed);
        CHECK((BridgeMetrics::get(rig.metrics.cursorEntryAbsent) > 0) == !differed);
    }
}

TEST_CASE("CursorEntryTest.anAnswerThatNamesALowerRecordIsNoAnswer")
{
    // The record that was asked about is not one the core compares any more when it answers.
    Rig rig(1);
    otherLane(rig.core, 1, 10);
    appendJournal(rig.archive(0), rig.archive(0).record(), 1, 15);
    afterTheCheck(rig, [](StubCore &core) {
        core.skipped.insert(10);
        core.digests.erase(10);
    });
    rig.up();
    REQUIRE(rig.runUntil([&] { return rig.core.cursor == 15; }, 10'000ms));
    CHECK(checks(rig) == 2);
    std::vector<std::int64_t> asked;
    for (const FakeFrame &f : rig.core.offered)
    {
        if (1 == f.records.size() && f.records.front().seq <= 10)
        {
            asked.push_back(f.records.front().seq);
        }
    }
    CHECK(asked == std::vector<std::int64_t>{ 10, 9 });
}

TEST_CASE("CursorEntryTest.aCoreThatHasAppliedNothingIsFedAtOnce")
{
    Rig rig(1);
    REQUIRE(rig.core.comparable() == 0); // its report says 0 and 0
    appendJournal(rig.archive(0), rig.archive(0).record(), 1, 5);
    rig.up();
    REQUIRE(rig.runUntil([&] { return rig.core.cursor == 5; }, 5'000ms));
    CHECK(checks(rig) == 0);
    CHECK(rig.metrics.recovered(BridgeHalt::CORE_COMPARES_NOTHING) == 0);
}

TEST_CASE("CursorEntryTest.aCoreThatKnowsNoRecordIsNotFed")
{
    for (bool own : { true, false }) // the journal is the core's, or it is not
    {
        CAPTURE(own);
        Rig rig(1);
        otherLane(rig.core, 1, 10);
        rig.core.knowsNothing = true;
        SimRecording &r = rig.archive(0).record();
        appendJournal(rig.archive(0), r, 1, 9);
        own ? appendJournal(rig.archive(0), r, 10, 15) : appendOther(rig.archive(0), r, 10, 15);
        rig.up();
        rig.runFor(300'000ms);
        CHECK(rig.core.cursor == 10);
        CHECK(checks(rig) == 0);
        CHECK(rig.domain->view().halt == BridgeHalt::CORE_COMPARES_NOTHING);
        CHECK(rig.domain->view().state == State::HALTED);
        CHECK(rig.domain->view().fatal == Fatal::NONE);
        CHECK(rig.core.feedHalts.empty());
        CHECK(rig.core.queries > 40); // it goes on asking
        rig.domain->onSessionDown(rig.now);
        rig.runFor(1'000ms);
        rig.domain->onSessionUp(rig.now);
        rig.runFor(20'000ms);
        CHECK(rig.core.cursor == 10);
        CHECK(rig.domain->view().halt == BridgeHalt::CORE_COMPARES_NOTHING);
        rig.core.knowsNothing = false; // the core names a record again
        rig.runFor(30'000ms);
        CHECK(rig.core.cursor == (own ? 15 : 10));
        CHECK(rig.domain->view().halt == (own ? BridgeHalt::NONE : BridgeHalt::SOURCE_SCHEMA));
        CHECK(foreignBooked(rig.core) == 0);
        CHECK(rig.metrics.recovered(BridgeHalt::CORE_COMPARES_NOTHING) == 1);
    }
}

TEST_CASE("CursorEntryTest.anUnchangedCountCountsOnlyInsideTheCoresWindow")
{
    // Another lane feeds that many records between the report that names 10 and the arrival of this lane's copy of it.
    for (bool own : { true, false })
    {
        for (std::int64_t ahead : { CORE_COMPARE_WINDOW - 1, CORE_COMPARE_WINDOW })
        {
            CAPTURE(own);
            CAPTURE(ahead);
            const bool held = ahead < CORE_COMPARE_WINDOW;
            Rig rig(1);
            REQUIRE(rig.core.digestWindow == CORE_COMPARE_WINDOW);
            otherLane(rig.core, 1, 10);
            SimRecording &r = rig.archive(0).record();
            appendJournal(rig.archive(0), r, 1, 9);
            own ? appendJournal(rig.archive(0), r, 10, 10) : appendOther(rig.archive(0), r, 10, 10);
            rig.core.outcomeFor = [&rig, ahead](const FakeFrame &f) {
                if (1 == f.records.size() && 10 == f.records.front().seq && 10 == rig.core.cursor)
                {
                    otherLane(rig.core, 11, 10 + ahead);
                }
                return OfferOutcome::OK;
            };
            rig.up();
            REQUIRE(rig.runUntil([&] { return rig.core.cursor == 10 + ahead; }, 5'000ms));
            rig.runFor(200ms);
            CHECK(checks(rig) == 1);
            CHECK(rig.core.differing == (held && !own ? 1 : 0));
            CHECK(differs(rig) == (held && !own));
            CHECK(rig.domain->view().last == (held ? 10 : 10 + ahead)); // not held: it starts anew at what the core names
        }
    }
}

TEST_CASE("CursorEntryTest.aRecordTooFarBelowTheCursorIsNotCompared")
{
    // The other lane runs far ahead between this lane's look at the cursor and its question: the core no longer has what
    // it would compare with, and the count stays. The records behind it are compared as far as the core can, up to the
    // cursor, before one of them could be booked.
    Rig rig(1);
    rig.core.digestWindow = 10;
    otherLane(rig.core, 1, 10);
    SimRecording &r = rig.archive(0).record();
    appendJournal(rig.archive(0), r, 1, 9);
    appendOther(rig.archive(0), r, 10, 40);
    rig.core.outcomeFor = [&rig](const FakeFrame &f) {
        if (1 == f.records.size() && 10 == f.records.front().seq && 10 == rig.core.cursor)
        {
            otherLane(rig.core, 11, 30);
        }
        return OfferOutcome::OK;
    };
    rig.up();
    rig.runFor(60'000ms);
    CHECK(rig.core.cursor == 30);
    CHECK(foreignBooked(rig.core) == 0);
    CHECK(differs(rig));
}

TEST_CASE("CursorEntryTest.aLowerCountIsAnotherCoreHistory")
{
    // The core was restored from an earlier copy: its count is lower, and what this lane fed is compared again.
    Rig rig(1);
    otherLane(rig.core, 1, 10);
    rig.core.differing = 3;
    rig.core.lastDifferingSeq = 4;
    rig.core.lastDifferingIdentity = OTHER_LANE;
    SimRecording &r = rig.archive(0).record();
    appendJournal(rig.archive(0), r, 1, 12);
    rig.up();
    REQUIRE(rig.runUntil([&] { return rig.core.cursor == 12; }, 5'000ms));
    rig.core.differing = 0;
    rig.core.lastDifferingSeq = 0;
    rig.core.lastDifferingIdentity = 0;
    rig.core.digests[12] ^= 1;
    rig.runFor(15'000ms);
    appendJournal(rig.archive(0), r, 13, 15);
    rig.runFor(30'000ms);
    CHECK(rig.core.cursor == 12);
    CHECK(differs(rig));
}

TEST_CASE("CursorEntryTest.aDifferenceIsFoundInAQuietMarket")
{
    Rig rig(1);
    otherLane(rig.core, 1, 10);
    SimRecording &r = rig.archive(0).record();
    appendJournal(rig.archive(0), r, 1, 9);
    appendOther(rig.archive(0), r, 10, 10); // the last record anybody wrote
    rig.up();
    rig.runFor(5'000ms);
    CHECK(differs(rig));
}

// ---- the end of a halt because of another history

TEST_CASE("CursorEntryTest.theSameRecordingIsNotAskedAboutAgain")
{
    // The operator opens the market again. Asking about the same recording would close it again, at every look.
    Rig rig(1);
    otherLane(rig.core, 1, 10);
    SimRecording &r = rig.archive(0).record();
    appendJournal(rig.archive(0), r, 1, 9);
    appendOther(rig.archive(0), r, 10, 15);
    rig.up();
    REQUIRE(rig.runUntil([&] { return differs(rig); }, 10'000ms));
    rig.runFor(5'000ms);
    rig.core.latch = 0;
    rig.runFor(600'000ms);
    CHECK(rig.core.latch == 0);
    otherLane(rig.core, 11, 14); // the other lane goes on, and this one stays where it is
    rig.runFor(600'000ms);
    CHECK(rig.core.latch == 0);
    CHECK(checks(rig) == 1);
    CHECK(rig.core.feedHalts.size() == 1);
    CHECK(rig.core.cursor == 14);
    CHECK(differs(rig));
}

TEST_CASE("CursorEntryTest.aRepairedMemberIsReadOnWithoutARestart")
{
    for (bool quiet : { true, false })
    {
        CAPTURE(quiet);
        Rig rig(1);
        otherLane(rig.core, 1, 10);
        SimRecording &r = rig.archive(0).record();
        appendJournal(rig.archive(0), r, 1, 9);
        appendOther(rig.archive(0), r, 10, 15);
        rig.up();
        REQUIRE(rig.runUntil([&] { return differs(rig); }, 10'000ms));
        rig.archive(0).dropImageNow = true;
        rig.archive(0).recordings.clear(); // the member got the true history back
        SimRecording &repaired = rig.archive(0).record();
        appendJournal(rig.archive(0), repaired, 1, quiet ? 10 : 20);
        rig.runFor(300'000ms);
        CHECK(rig.core.cursor == 10); // the operator has not looked at it yet
        CHECK(differs(rig));
        rig.core.latch = 0;
        rig.runFor(300'000ms);
        CHECK(rig.core.cursor == (quiet ? 10 : 20));
        CHECK(rig.domain->view().halt == BridgeHalt::NONE);
        CHECK(rig.core.latch == 0);
        CHECK(foreignBooked(rig.core) == 0);
    }
}

TEST_CASE("CursorEntryTest.theOtherMemberIsReadWhenTheMarketIsOpenAgain")
{
    // One of the two members has another history. The lane halts for the operator, then goes on with the other member.
    Rig rig(2);
    otherLane(rig.core, 1, 10);
    SimRecording &bad = rig.archive(0).record();
    appendJournal(rig.archive(0), bad, 1, 9);
    appendOther(rig.archive(0), bad, 10, 30);
    SimRecording &good = rig.archive(1).record();
    appendJournal(rig.archive(1), good, 1, 15);
    rig.up();
    REQUIRE(rig.runUntil([&] { return differs(rig); }, 10'000ms));
    rig.runFor(5'000ms);
    rig.core.latch = 0;
    REQUIRE(rig.runUntil([&] { return rig.core.cursor == 15; }, 300'000ms));
    CHECK(rig.domain->current() == 1);
    CHECK(rig.domain->view().halt == BridgeHalt::NONE);
    rig.archive(1).reachable = false; // and when that one is away, nothing is taken from the first
    rig.archive(1).dropImageNow = true;
    rig.runFor(600'000ms);
    CHECK(rig.core.cursor == 15);
    CHECK(foreignBooked(rig.core) == 0);
    CHECK(checks(rig) == 2);
}

TEST_CASE("CursorEntryTest.anArchiveWithoutTheRecordEndsNoHalt")
{
    // The member with another history restarted and its older recording was purged: nothing says that it is repaired.
    Rig rig(1);
    otherLane(rig.core, 1, 10);
    SimRecording &r = rig.archive(0).record();
    appendJournal(rig.archive(0), r, 1, 9);
    appendOther(rig.archive(0), r, 10, 10);
    rig.up();
    REQUIRE(rig.runUntil([&] { return differs(rig); }, 10'000ms));
    rig.archive(0).dropImageNow = true;
    rig.archive(0).recordings.clear();
    appendOther(rig.archive(0), rig.archive(0).record(), 11, 15);
    rig.runFor(5'000ms);
    rig.core.latch = 0;
    rig.runFor(600'000ms);
    CHECK(rig.core.cursor == 10);
    CHECK(differs(rig));
}
