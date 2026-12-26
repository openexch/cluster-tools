// EngineWire: the version a frame to an engine is stamped with.

#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include "doctest/doctest.h"

#include "cluster_tools/domain/EngineWire.h"

#include <type_traits>

using namespace cluster_tools::domain;

static_assert(!std::is_default_constructible_v<MoneyWire>, "an encoder's caller always names the version");
static_assert(!std::is_convertible_v<std::uint16_t, MoneyWire> && !std::is_convertible_v<OrderWire, MoneyWire> &&
    !std::is_convertible_v<MoneyWire, OrderWire>, "a version of one engine is never taken for the other's");

TEST_CASE("the generation's lowest versions")
{
    CHECK(MONEY_WIRE_LOWEST.value == 14);
    CHECK(ORDER_WIRE_LOWEST.value == 14);
}

TEST_CASE("a connection starts at the lowest version and follows the last frame received on it")
{
    LinkWire<MoneyWire> link(MoneyWire{ 14 }, MoneyWire{ 16 });
    CHECK(link.forConnection(0).value == 14);
    CHECK(link.forConnection(1).value == 14);
    CHECK(link.onFrame(1, 14));
    CHECK(link.forConnection(1).value == 14);
    CHECK(link.onFrame(1, 15));
    CHECK(link.forConnection(1).value == 15);
    CHECK(link.onFrame(1, 16));
    CHECK(link.forConnection(1).value == 16);
    CHECK(link.onFrame(1, 15)); // the last frame, not the highest
    CHECK(link.forConnection(1).value == 15);
}

TEST_CASE("a new connection starts at the lowest version again")
{
    LinkWire<OrderWire> link(OrderWire{ 14 }, OrderWire{ 15 });
    REQUIRE(link.onFrame(1, 15));
    CHECK(link.forConnection(2).value == 14);
    CHECK(link.onFrame(2, 15));
    CHECK(link.forConnection(2).value == 15);
}

TEST_CASE("a version this build does not know is refused and never stamped")
{
    LinkWire<MoneyWire> link(MoneyWire{ 14 }, MoneyWire{ 15 });
    REQUIRE(link.onFrame(1, 15));
    for (const int version : { 0, 13, 16, 65535 })
    {
        CAPTURE(version);
        CHECK_FALSE(link.onFrame(1, static_cast<std::uint16_t>(version)));
        CHECK_FALSE(link.onFrame(2, static_cast<std::uint16_t>(version)));
        CHECK(link.forConnection(1).value == 15);
        CHECK(link.forConnection(2).value == 14);
    }
}

TEST_CASE("the core link and the match link do not mix")
{
    LinkWire<MoneyWire> core(MoneyWire{ 14 }, MoneyWire{ 16 });
    LinkWire<OrderWire> match(OrderWire{ 14 }, OrderWire{ 16 });
    REQUIRE(core.onFrame(1, 15));
    CHECK(match.forConnection(1).value == 14);
    REQUIRE(match.onFrame(1, 16));
    CHECK(core.forConnection(1).value == 15);
}
