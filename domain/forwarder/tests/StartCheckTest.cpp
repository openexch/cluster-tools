// StartCheckTest: which check is asked for, which answer is reported, and when.
#include "doctest/doctest.h"

#include "cluster_tools/domain/forwarder/StartCheck.h"

using namespace cluster_tools::domain::forwarder;

namespace {
constexpr std::int64_t MS = 1'000'000LL;
constexpr std::int64_t SECOND = 1'000'000'000LL;
constexpr CheckName A{ 11, 1000 };
constexpr CheckName B{ 12, 2000 };
constexpr CheckName A_LATER{ 11, 3000 }; // the same term number after a lost log tail
}

TEST_CASE("StartCheckTest.asksAtOnceAndEverySecondUntilTheEndAndReportsOncePerAnswer")
{
    StartCheck s;
    CHECK_FALSE(s.askDue(0));
    s.onOpen(A, 0);
    REQUIRE(s.askDue(0));
    CHECK_FALSE(s.reportDue(0)); // nothing to say before the ME has answered
    s.onAsked(0);
    CHECK_FALSE(s.askDue(SECOND - 1));
    REQUIRE(s.onAnswer(A, 40));
    REQUIRE(s.reportDue(MS));
    CHECK(s.head() == 40);
    CHECK(s.reportDue(2 * MS)); // stays due until the core's publication took it
    s.onReported(2 * MS);
    CHECK_FALSE(s.reportDue(2 * MS));
    s.onOpen(A, 3 * MS); // the same check seen again does not disturb the rhythm
    CHECK_FALSE(s.askDue(4 * MS));
    REQUIRE(s.askDue(SECOND));
    s.onAsked(SECOND);
    const bool reportedWithoutAnAnswer = s.reportDue(3 * SECOND);
    CHECK_FALSE(reportedWithoutAnAnswer); // never the last head again
    REQUIRE(s.onAnswer(A, 55));
    CHECK(s.reportDue(3 * SECOND));
    CHECK(s.head() == 55);
    s.onClosed();
    CHECK_FALSE(s.reportDue(3 * SECOND));
    CHECK_FALSE(s.askDue(100 * SECOND));
    CHECK_FALSE(s.onAnswer(A, 60)); // a late answer after the end
}

TEST_CASE("StartCheckTest.aNewerCheckDropsTheAnswerUnderWayAndTheUnsentReport")
{
    StartCheck s;
    s.onOpen(A, 0);
    s.onAsked(0);
    REQUIRE(s.onAnswer(A, 40)); // not yet offered to the core
    s.onOpen(B, MS);
    const bool oldHeadDue = s.reportDue(MS);
    CHECK_FALSE(oldHeadDue);
    REQUIRE(s.askDue(MS)); // at once, not a second after the last question
    s.onAsked(MS);
    CHECK_FALSE(s.onAnswer(A, 41)); // the older question's answer arrives now
    CHECK_FALSE(s.reportDue(2 * MS));
    CHECK(s.onAnswer(B, 42));
    CHECK(s.check() == B);
}

TEST_CASE("StartCheckTest.theSameTermWithAnotherTimeIsAnotherCheck")
{
    StartCheck s;
    s.onOpen(A, 0);
    s.onAsked(0);
    s.onOpen(A_LATER, MS);
    const bool askedForTheNewOne = s.askDue(MS) && s.check() == A_LATER;
    CHECK(askedForTheNewOne);
    s.onAsked(MS);
    const bool oldTimeTaken = s.onAnswer(A, 40);
    CHECK_FALSE(oldTimeTaken);
    CHECK(s.onAnswer(A_LATER, 41));
}

TEST_CASE("StartCheckTest.anotherMeSessionOrLeaderIsAskedAtOnce")
{
    StartCheck s;
    s.onOpen(A, 0);
    s.onAsked(0);
    s.onMatchChanged();
    CHECK_FALSE(s.onAnswer(A, 40)); // nothing asked since the change
    const bool askedAgain = s.askDue(MS);
    CHECK(askedAgain);
    s.onAsked(MS);
    CHECK(s.onAnswer(A, 41));
}

TEST_CASE("StartCheckTest.aNegativeHeadIsNoAnswerAndZeroIsOne")
{
    StartCheck s;
    s.onOpen(A, 0);
    s.onAsked(0);
    CHECK_FALSE(s.onAnswer(A, -1));
    CHECK_FALSE(s.reportDue(MS));
    CHECK(s.onAnswer(A, 0)); // an ME without a journal entry yet
    CHECK(s.reportDue(MS));
}

TEST_CASE("StartCheckTest.aLongOpenPeriodIsNamedOnce")
{
    StartCheck s;
    s.onOpen(A, 0);
    CHECK_FALSE(s.takeLongOpen(5 * SECOND - 1));
    s.onOpen(B, 4 * SECOND); // still the same closed period for the operator
    CHECK(s.takeLongOpen(5 * SECOND));
    CHECK_FALSE(s.takeLongOpen(60 * SECOND));
    s.onClosed();
    CHECK(s.openAgeNs(60 * SECOND) == 0);
    s.onOpen(A_LATER, 70 * SECOND);
    CHECK_FALSE(s.takeLongOpen(71 * SECOND));
    CHECK(s.takeLongOpen(75 * SECOND));
}
