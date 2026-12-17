// The same global dispatch stream on two forwarders with disjoint markets.
#include "doctest/doctest.h"

#include <array>
#include <cstdint>
#include <initializer_list>
#include <stdexcept>
#include <vector>

#include "ResyncHarness.h"
#include "cluster_tools/domain/forwarder/EpochBinder.h"

using namespace cluster_tools::domain::forwarder;
using namespace cluster_tools::domain::forwarder::testing;
namespace fx = cluster_tools::domain::forwarder::fixtures;

namespace {
constexpr std::int64_t EAST = 1201;
constexpr std::int64_t WEST = 731;
constexpr std::array OWNERS{ EAST, WEST, EAST };
using Seqs = std::vector<std::int64_t>;

RoutedDispatch row(Dispatch d, std::int32_t market, std::int64_t epoch)
{
    d.marketId = market;
    return { d, epoch };
}

void frame(Harness &h, std::initializer_list<RoutedDispatch> rows)
{
    h.m.onCoreFrame(h.now);
    h.m.onRoutedDispatches(rows, h.now);
}

}

TEST_CASE("RoutedDispatchTest.tableIsCompleteAndPinned")
{
    CHECK_THROWS_AS(DispatchRoutes(0, OWNERS), std::invalid_argument);
    CHECK_THROWS_AS(DispatchRoutes(EAST, {}), std::invalid_argument);
    CHECK_THROWS_AS(DispatchRoutes(999, OWNERS), std::invalid_argument);
    auto owners = OWNERS;
    owners[1] = -1;
    CHECK_THROWS_AS(DispatchRoutes(EAST, owners), std::invalid_argument);
    owners[1] = 0;
    CHECK_THROWS_AS(DispatchRoutes(EAST, owners), std::invalid_argument);

    std::array<std::int64_t, 65> oversized;
    oversized.fill(EAST);
    CHECK_THROWS_AS(DispatchRoutes(EAST, oversized), std::invalid_argument);
    const DispatchRoutes routes(EAST, std::span(oversized).first(64));
    oversized[63] = WEST;
    CHECK(routes.valid(row(fx::create(), 64, EAST)));
    CHECK_FALSE(routes.valid(row(fx::create(), 64, WEST)));
    CHECK_FALSE(routes.valid(row(fx::create(), 65, EAST)));
}

TEST_CASE("RoutedDispatchTest.sourceIsVerifiedByEveryMESession")
{
    const DispatchRoutes routes(EAST, OWNERS);
    EpochBinder wrong(routes);
    wrong.onSessionStart(0);
    CHECK(wrong.onHeartbeat(0, 1) == EpochVerdict::NONE);
    CHECK(wrong.onHeartbeat(WEST, 2) == EpochVerdict::FATAL_MISMATCH);
    CHECK_FALSE(wrong.bound());
    CHECK_FALSE(wrong.verified());

    EpochBinder b(routes);
    b.onSessionStart(0);
    CHECK_FALSE(b.bound());
    REQUIRE(b.onHeartbeat(EAST, 1) == EpochVerdict::BOUND);
    b.onSessionEnd();
    b.onSessionStart(2);
    CHECK_FALSE(b.verified());
    REQUIRE(b.onHeartbeat(EAST, 3) == EpochVerdict::VERIFIED);
    SUBCASE("different target") { CHECK(b.onHeartbeat(WEST, 4) == EpochVerdict::FATAL_MISMATCH); }
    SUBCASE("lost identity") { CHECK(b.onHeartbeat(0, 4) == EpochVerdict::FATAL_ZERO); }
    CHECK_FALSE(b.verified());
    CHECK(b.epoch() == EAST);
}

TEST_CASE("RoutedDispatchTest.liveCommandsAndBothReleaseScopesGoOnlyToTheOwner")
{
    Harness east(DispatchRoutes(EAST, OWNERS));
    Harness west(DispatchRoutes(WEST, OWNERS));
    const auto upTo = row(fx::release(4, 101, 9, SCOPE_UP_TO), 3, EAST);
    const auto order = row(fx::release(5, 102, 0, SCOPE_ORDER), 2, WEST);
    for (Harness *h : { &east, &west })
    {
        h->registerLive();
        frame(*h, { row(fx::create(1), 3, EAST), row(fx::cancel(2), 2, WEST), row(fx::amend(3), 1, EAST), upTo, order });
        frame(*h, { order }); // duplicate even on the other forwarder
        CHECK(h->m.mode() == Mode::LIVE);
        CHECK(h->m.cursor() == 5);
        CHECK(h->m.counters().duplicates == 1);
        CHECK(h->m.counters().foreignSkipped + h->ring.depth() == 5);
        CHECK(h->m.verdict() == ResyncVerdict::NONE);
    }
    REQUIRE(east.ringSeqs() == Seqs{ 1, 3, 4 });
    REQUIRE(west.ringSeqs() == Seqs{ 2, 5 });
    CHECK(east.ring.at(0).command.marketId == 3);
    CHECK(east.ring.at(1).command.marketId == 1);
    CHECK(west.ring.at(0).command.marketId == 2);
    CHECK(east.ring.at(2).form == SlotForm::RELEASE);
    CHECK(east.ring.at(2).release == releaseEntry(upTo.dispatch));
    CHECK(west.ring.at(1).form == SlotForm::RELEASE);
    CHECK(west.ring.at(1).release == releaseEntry(order.dispatch));
}

TEST_CASE("RoutedDispatchTest.foreignGapAndOverlapReplayUseTheGlobalPendingCount")
{
    Harness east(DispatchRoutes(EAST, OWNERS));
    Harness west(DispatchRoutes(WEST, OWNERS));
    const auto release = row(fx::release(5, 103, 0, SCOPE_ORDER), 2, WEST);
    for (Harness *h : { &east, &west })
    {
        h->registerLive(1);
        frame(*h, { release });
        REQUIRE(h->m.lastTrigger() == Trigger::T5);
        const auto page = h->send();
        REQUIRE(page.fromDispatchSeq == 1);
        // Live row 6 arrives before the reply and also in it. Resolved rows 2 and 4 are absent.
        const auto next = row(fx::create(6), 1, EAST);
        frame(*h, { next });
        frame(*h, { row(fx::amend(3), 3, EAST), release, next });
        REQUIRE(h->m.holdSize() == 5);
        CHECK(h->m.held(3).classification.cls == DispatchClass::PASS);
        h->end(page.correlationId, 3, 7);
        CHECK(h->m.cursor() == 7);
        CHECK(h->m.counters().entries == 3);
        CHECK(h->m.counters().heldResolved == 2);
        CHECK(h->m.mode() == Mode::LIVE);
    }
    REQUIRE(east.ringSeqs() == Seqs{ 3, 6 });
    REQUIRE(west.ringSeqs() == Seqs{ 5 });
    CHECK(west.ring.at(0).release == releaseEntry(release.dispatch));
}

TEST_CASE("RoutedDispatchTest.allForeignPageContinuesFromItsLastGlobalSeq")
{
    Harness h(DispatchRoutes(EAST, OWNERS));
    h.registerLive();
    h.m.resyncFromZero(Trigger::T4, h.now);
    const auto page = h.send();
    for (int i = 1; i <= ResyncMachine::PAGE_ENTRIES; ++i)
    {
        frame(h, { row(fx::create(2 * i), 2, WEST) });
    }
    h.end(page.correlationId, ResyncMachine::PAGE_ENTRIES, 9000);
    CHECK(h.ring.empty());
    const auto next = h.send();
    CHECK(next.fromDispatchSeq == 2 * ResyncMachine::PAGE_ENTRIES);
    frame(h, { row(fx::cancel(8999), 1, EAST) });
    h.end(next.correlationId, 1, 9000);
    CHECK(h.m.cursor() == 9000);
    CHECK(h.ringSeqs() == Seqs{ 8999 });
}

TEST_CASE("RoutedDispatchTest.foreignRowsCannotHideAnOutOfOrderPendingBlock")
{
    Harness h(DispatchRoutes(EAST, OWNERS));
    h.registerLive();
    h.m.resyncFromZero(Trigger::T4, h.now);
    const auto page = h.send();
    frame(h, { row(fx::create(4), 1, EAST), row(fx::cancel(3), 2, WEST) });
    h.end(page.correlationId, 2, 4);
    CHECK(h.m.counters().shapeViolations[1] == 1);
    CHECK(h.m.lastTrigger() == Trigger::T6);
    CHECK(h.ring.empty());
    CHECK(h.m.cursor() == 0);
}

TEST_CASE("RoutedDispatchTest.wrongTargetRefusesTheWholeFrameAndInvalidatesThePage")
{
    for (const auto &bad : { row(fx::create(2), 0, EAST), row(fx::create(2), 4, EAST),
             row(fx::cancel(2), 2, 0), row(fx::amend(2), 1, -1), row(fx::amend(2), 1, 999),
             row(fx::release(2), 1, WEST), row(fx::release(2), 2, EAST), row(fx::release(2), 0, WEST),
             row(fx::create(0), 1, EAST) })
    {
        Harness h(DispatchRoutes(EAST, OWNERS));
        h.registerLive();
        frame(h, { row(fx::create(1), 1, EAST), bad });
        CHECK(h.m.counters().pushed == 0); // even the valid prefix was never pushed
        CHECK(h.m.lastTrigger() == Trigger::T6);
        CHECK(h.m.counters().routeViolations == 1);
        const auto page = h.send();
        frame(h, { row(fx::create(1), 1, EAST) });
        frame(h, { bad });
        h.end(page.correlationId, 2, 2);
        CHECK(h.m.mode() == Mode::RESYNCING);
        CHECK(h.m.cursor() == 0);
        CHECK(h.m.holdSize() == 0);
        CHECK(h.ring.empty());
    }
}

TEST_CASE("RoutedDispatchTest.legacyAndRoutedInputsCannotBeMixed")
{
    Harness legacy;
    legacy.registerLive();
    frame(legacy, { row(fx::create(1), 1, EAST) });
    CHECK(legacy.m.counters().routeViolations == 1);
    CHECK(legacy.ring.empty());
    Harness scoped(DispatchRoutes(EAST, OWNERS));
    scoped.registerLive();
    scoped.dispatch(fx::release(1));
    CHECK(scoped.m.counters().routeViolations == 1);
    CHECK(scoped.ring.empty());
    CHECK(scoped.m.cursor() == 0);
}

TEST_CASE("RoutedDispatchTest.anomalousCommandsAndIsolatedReleasesKeepTheirOwner")
{
    Harness east(DispatchRoutes(EAST, OWNERS));
    Harness west(DispatchRoutes(WEST, OWNERS));
    auto invalid = row(fx::cancel(1), 2, WEST);
    invalid.dispatch.userId = 0; // carrier with the original command ID and market
    const auto release = row(fx::release(2, 101, 0, 2), 2, WEST); // X2
    for (Harness *h : { &east, &west })
    {
        h->registerLive();
        frame(*h, { invalid, release, row(fx::release(3), 2, WEST) });
        CHECK(h->m.cursor() == 3);
    }
    CHECK(east.ring.empty());
    REQUIRE(west.ringSeqs() == Seqs{ 1, 2, 3 });
    CHECK(west.ring.at(0).command == carrierCommand(invalid.dispatch));
    CHECK(west.ring.at(1).form == SlotForm::RELEASE_ISOLATED);
    west.ring.pop(1);
    CHECK(west.ring.nextFrame().count == 1);
}

TEST_CASE("RoutedDispatchTest.fullLocalRingAdvancesPastForeignRowsOnly")
{
    Harness h(DispatchRoutes(EAST, OWNERS));
    h.registerLive();
    constexpr std::int64_t last = SendRing::CAPACITY;
    for (std::int64_t seq = 1; seq <= last; ++seq)
    {
        frame(h, { row(fx::create(seq, seq), 1, EAST) });
    }
    REQUIRE(h.ring.full());
    const auto retry = row(fx::cancel(last + 2), 1, EAST);
    frame(h, { row(fx::amend(last + 1), 2, WEST), retry });
    REQUIRE(h.m.mode() == Mode::OVERFLOW_WAIT);
    REQUIRE(h.m.cursor() == last + 1);
    h.ring.pop(SendRing::CAPACITY - ResyncMachine::RESUME_RING_DEPTH);
    h.m.tick(h.now);
    const auto page = h.send();
    CHECK(page.fromDispatchSeq == last + 1);
    frame(h, { retry });
    h.end(page.correlationId, 1, last + 2);
    CHECK(h.m.cursor() == last + 2);
    CHECK(h.ring.at(h.ring.depth() - 1).seq == last + 2);
    CHECK(h.m.verdict() == ResyncVerdict::NONE);
}
