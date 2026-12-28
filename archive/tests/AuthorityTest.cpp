// Which recording of an archive may speak for which seq: the name a journal writer gives its publication, the chain that
// follows from it, and a follower that reads by it (FollowSettings::authoritative).
#include "doctest/doctest.h"

#include "SimArchive.h"

using namespace cluster_tools::archive;
using namespace ct_archive_test;
using namespace std::chrono_literals;

namespace {

constexpr std::int64_t E = 7;

RecordingName meName(std::string_view channel) { return recordingName(channel, ME_JOURNAL.recordingAlias); }
RecordingName nm(std::int64_t start, std::int64_t genesis = E) { return SimArchive::named(start, genesis); }

Recording rec(std::int64_t id, RecordingName name, std::int64_t stop = NULL_POSITION)
{
    Recording r{ key(id), 0, stop };
    r.name = name;
    return r;
}

FollowSettings authoritative()
{
    FollowSettings s;
    s.authoritative = true;
    return s;
}

std::vector<std::int64_t> range(std::int64_t from, std::int64_t to)
{
    std::vector<std::int64_t> v;
    for (std::int64_t s = from; s <= to; ++s)
    {
        v.push_back(s);
    }
    return v;
}

struct Reader : Harness
{
    Reader() : Harness(nullptr, 0, authoritative())
    {
        memo->resumeAtProvenRecord();
        attach();
    }
    SimRecording &journal(std::int64_t start, std::int64_t count, bool running)
    {
        SimRecording &r = archive.record();
        r.rec.name = nm(start);
        archive.appendTrades(r, start, count, E);
        if (!running)
        {
            archive.stop(r);
        }
        return r;
    }
    ArchiveWait wait() const { return policy->archiveWait(); }
    void settle() { run(400, 10ms); }
};

}

TEST_CASE("RecordingNameTest.readsTheAliasWhateverTheOrderOfTheParameters")
{
    CHECK(meName("aeron:ipc?alias=mej.v1.s1.g0") == nm(1, 0));
    CHECK(meName("aeron:ipc?alias=mej.v1.s101.g1766500000000") == nm(101, 1766500000000));
    CHECK(meName("aeron:ipc?term-length=64m|alias=mej.v1.s8.g7|mtu=1408") == nm(8, 7));
    CHECK(meName("aeron:ipc?alias=mej.v1.s9223372036854775806.g7") == nm(9223372036854775806LL, 7));
}

TEST_CASE("RecordingNameTest.everyJournalHasItsOwnName")
{
    const auto order = [](std::string_view channel) { return recordingName(channel, CORE_ORDER_JOURNAL.recordingAlias); };
    CHECK(order("aeron:ipc?term-length=64m|alias=coj.v1.s8.g7") == nm(8, 7));
    CHECK(order("aeron:ipc?alias=coj.v1.s1.g0") == nm(1, 0));
    // the money journal is another stream of the same archive, the match engine's another archive: never taken for it
    CHECK(order("aeron:ipc?alias=cmj.v1.s8.g7").state == RecordingName::State::UNREADABLE);
    CHECK(order("aeron:ipc?alias=mej.v1.s8.g7").state == RecordingName::State::UNREADABLE);
    CHECK(meName("aeron:ipc?alias=coj.v1.s8.g7").state == RecordingName::State::UNREADABLE);
    // a profile without a name reads none
    CHECK(recordingName("aeron:ipc?alias=.s8.g7", "").state == RecordingName::State::UNREADABLE);
}

TEST_CASE("RecordingNameTest.neverGuesses")
{
    for (const char *none : { "", "aeron:ipc", "aeron:ipc?term-length=64m", "aeron:ipc?xalias=mej.v1.s1.g0" })
    {
        CAPTURE(none);
        CHECK(meName(none).state == RecordingName::State::MISSING);
    }
    for (const char *bad : { "aeron:ipc?alias=me-journal", "aeron:ipc?alias=", "aeron:ipc?alias=mej.v1.s.g7",
             "aeron:ipc?alias=mej.v1.s0.g7", "aeron:ipc?alias=mej.v1.s01.g7", "aeron:ipc?alias=mej.v1.s1.g07",
             "aeron:ipc?alias=mej.v1.s-1.g7", "aeron:ipc?alias=mej.v1.s+1.g7", "aeron:ipc?alias=mej.v1.s8.g0",
             "aeron:ipc?alias=mej.v2.s1.g7", "aeron:ipc?alias=mej.v1.s1.g7x", "aeron:ipc?alias=mej.v1.s1",
             "aeron:ipc?alias=mej.v1.s1.g", "aeron:ipc?alias=mej.v1.s9223372036854775808.g7",
             "aeron:ipc?alias=mej.v1.s9223372036854775807.g7", // read as "no end known", it would give the older recording back
             "aeron:ipc?alias=mej.v1.s1.g7|alias=mej.v1.s1.g7", " aeron:ipc?alias= mej.v1.s1.g7" })
    {
        CAPTURE(bad);
        CHECK(meName(bad).state == RecordingName::State::UNREADABLE);
    }
}

TEST_CASE("AuthorityTest.aNewerRecordingTakesBackEverythingFromItsStart")
{
    const auto a = authoritativeChain({ rec(0, nm(1), 640), rec(1, nm(101), 640), rec(2, nm(91)) }, {});
    REQUIRE(a.wait == ArchiveWait::NONE);
    REQUIRE(a.recordings.size() == 2); // recording 1 starts at 101, above 91: it has nothing left to say
    CHECK(a.recordings[0].key == key(0));
    CHECK(a.recordings[0].endSeq == 91);
    CHECK(a.recordings[1].key == key(2));
    CHECK(a.recordings[1].endSeq == NO_END_SEQ);
}

TEST_CASE("AuthorityTest.nothingIsReadBeforeTheNextStartIsKnown")
{
    CHECK(authoritativeChain({ rec(0, nm(1), 640) }, {}).wait == ArchiveWait::NEWEST_STOPPED);
    CHECK(authoritativeChain({ rec(0, nm(1), 640), rec(1, nm(11), 640) }, {}).wait == ArchiveWait::NEWEST_STOPPED);
    CHECK(authoritativeChain({ rec(0, nm(1), 640), rec(1, {}) }, {}).wait == ArchiveWait::NAME_MISSING);
    CHECK(authoritativeChain({ rec(0, {}, 640), rec(1, nm(11)) }, {}).wait == ArchiveWait::NAME_MISSING);
    CHECK(authoritativeChain({ rec(0, { RecordingName::State::UNREADABLE, 0, 0 }) }, {}).wait == ArchiveWait::NAME_UNREADABLE);
    CHECK(authoritativeChain({ rec(0, nm(1)), rec(1, nm(11)) }, {}).wait == ArchiveWait::OLDER_STILL_ACTIVE);
    CHECK(authoritativeChain({ rec(0, nm(1, 7), 640), rec(1, nm(11, 8)) }, {}).wait == ArchiveWait::GENESIS_MIXED);
    CHECK(authoritativeChain({ rec(0, nm(1), 640), rec(1, nm(11)) }, { key(0) }).wait == ArchiveWait::NAME_CONTRADICTED);
    CHECK(authoritativeChain({}, {}).wait == ArchiveWait::NONE);
}

TEST_CASE("AuthorityTest.aNewGenesisReplacesEverythingBeforeIt")
{
    const auto a = authoritativeChain({ rec(0, nm(1, 7), 640), rec(1, {}, 640), rec(2, nm(1, 0)) }, { key(0) });
    REQUIRE(a.wait == ArchiveWait::NONE);
    REQUIRE(a.recordings.size() == 1);
    CHECK(a.recordings[0].key == key(2));
}

TEST_CASE("AuthorityTest.theLostTailIsNeverRead")
{
    Reader r;
    r.journal(1, 100, false);
    SimRecording &now = r.journal(91, 3, true);
    r.settle();
    auto want = range(1, 90);
    want.insert(want.end(), { 91, 92, 93 });
    CHECK(r.sink.seqs == want);
    r.archive.appendTrades(now, 94, 2, E);
    r.settle();
    CHECK(r.sink.seqs.back() == 95);
    CHECK(r.observer.faults.empty());
}

TEST_CASE("AuthorityTest.anUnreadableFrameOfTheLostTailIsNoRefusal")
{
    Reader r;
    SimRecording &old = r.archive.record();
    old.rec.name = nm(1);
    r.archive.appendTrades(old, 1, 10, E);
    r.archive.append(old, Bytes(50, 0xee));
    r.archive.stop(old);
    r.journal(11, 2, true);
    r.settle();
    CHECK(r.sink.seqs == range(1, 12));
    CHECK(r.sink.refused.empty());
}

TEST_CASE("AuthorityTest.waitsForTheNextRecordingAndGoesOnWithIt")
{
    Reader r;
    SimRecording &old = r.journal(1, 10, true);
    REQUIRE(r.runUntil([&] { return r.sink.seqs.size() == 10; }));
    r.archive.appendTrades(old, 11, 2, E);
    r.archive.stop(old);
    REQUIRE(r.runUntil([&] { return r.wait() == ArchiveWait::NEWEST_STOPPED; }, 3000, 10ms));
    const auto seen = r.sink.seqs;
    r.settle();
    CHECK(r.sink.seqs == seen); // whatever was read before the stop was known, nothing after it
    SimRecording &next = r.archive.record(); // empty: its name alone says that the old one is true up to 10
    next.rec.name = nm(11);
    REQUIRE(r.runUntil([&] { return r.wait() == ArchiveWait::NONE; }, 3000, 10ms));
    r.archive.appendTrades(next, 11, 3, E);
    r.settle();
    CHECK(std::vector<std::int64_t>(r.sink.seqs.end() - 3, r.sink.seqs.end()) == std::vector<std::int64_t>{ 11, 12, 13 });
    REQUIRE(r.observer.waits.size() == 2);
    CHECK(r.observer.waits[0].first == ArchiveWait::NEWEST_STOPPED);
    CHECK(r.observer.waits[0].second == old.rec.key);
    CHECK(r.observer.waits[1].first == ArchiveWait::NONE);
}

TEST_CASE("AuthorityTest.anEmptyRecordingNamedTooHighLeavesAHole")
{
    // The writer refused its first record because it did not fit the name, and left; the restart opened a newer one.
    Reader r;
    r.journal(1, 10, false);
    r.journal(15, 0, false);
    r.journal(13, 3, true);
    r.settle();
    auto want = range(1, 10);
    want.insert(want.end(), { 13, 14, 15 });
    CHECK(r.sink.seqs == want); // 11 and 12 are missing, nothing is invented for them
}

TEST_CASE("AuthorityTest.anEmptyRecordingNamedTooLowLeavesAHole")
{
    Reader r;
    r.journal(1, 10, false);
    r.journal(6, 0, false);
    r.journal(11, 3, true);
    r.settle();
    auto want = range(1, 5); // the empty one speaks for 6..10 and holds nothing
    want.insert(want.end(), { 11, 12, 13 });
    CHECK(r.sink.seqs == want);
}

TEST_CASE("AuthorityTest.aRecordingThatDoesNotFitItsNameStopsTheArchive")
{
    for (const std::int64_t first : { std::int64_t{ 90 }, std::int64_t{ 92 } })
    {
        CAPTURE(first);
        Reader r;
        r.journal(1, 100, false);
        SimRecording &bad = r.archive.record();
        bad.rec.name = nm(91);
        r.archive.appendTrades(bad, first, 5, E);
        r.settle();
        CHECK(r.sink.seqs == range(1, 90));
        CHECK(r.wait() == ArchiveWait::NAME_CONTRADICTED);
    }
}

TEST_CASE("AuthorityTest.aRecordingPurgedAtItsStartStillSpeaksFromItsName")
{
    Reader r;
    r.journal(1, 100, false);
    SimRecording &now = r.journal(91, 20, true);
    now.rec.startPosition = now.frames[10].start; // 91..100 are gone from it
    now.frames.erase(now.frames.begin(), now.frames.begin() + 10);
    r.settle();
    auto want = range(1, 90);
    for (std::int64_t s = 101; s <= 110; ++s)
    {
        want.push_back(s);
    }
    CHECK(r.sink.seqs == want); // the old recording is not asked for 91..100
    CHECK(r.wait() == ArchiveWait::NONE);
}

TEST_CASE("AuthorityTest.severalRestartsInARow")
{
    Reader r;
    r.journal(1, 50, false);
    r.journal(41, 0, false);
    r.journal(41, 5, false);
    r.journal(44, 0, false);
    r.journal(44, 2, true);
    r.settle();
    CHECK(r.sink.seqs == range(1, 45));
}

TEST_CASE("AuthorityTest.theReaderComesBackAtTheRecordItLastProved")
{
    Reader r;
    r.memo->onReport(E, 10);
    r.journal(1, 12, true);
    r.settle();
    REQUIRE(r.sink.seqs == range(1, 12));
    r.sink.seqs.clear();
    r.policy->reattach(r.now);
    r.settle();
    CHECK(r.sink.seqs == range(10, 12)); // 10 again: what the archive holds at the core's cursor is compared
}

TEST_CASE("AuthorityTest.settingsThatContradictEachOtherAreRefused")
{
    FollowSettings s = authoritative();
    s.relistInterval = 5s;
    ResumeMemo memo(1);
    CHECK_THROWS_AS(FollowPolicy(0, s, memo, nullptr, nullptr), std::invalid_argument);
}

TEST_CASE("AuthorityTest.aColdReadStartsAtTheRecordingOfTheCursor")
{
    // A damaged record long before the cursor stops nobody: the names say that the older recordings are not needed.
    Reader r;
    r.memo->onReport(E, 25);
    SimRecording &old = r.journal(1, 9, true);
    Bytes bad = makeFrame(TEMPLATE_TRADE, 10, E);
    putLe16(bad, 4, 3); // another schema
    r.archive.append(old, bad);
    r.archive.stop(old);
    r.journal(11, 15, false);
    r.journal(26, 5, true);
    r.settle();
    CHECK(r.sink.seqs == range(11, 30));
    CHECK(r.memo->coldStartMoved(0, key(0)));
}
