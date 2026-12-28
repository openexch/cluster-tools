// BridgeCodec: the translation of 6 through the live Stager + the generated codecs,
// graded ONLY against bytes the Java harness wrote (feed_frames.inc, fixtures/e1) or the engines' own Java
// encoders (golden_frames.inc): C++-produced bytes would confirm themselves.
#include "doctest/doctest.h"

#include "BridgeFeedFiles.h"

#include "cluster_tools/adapters/sbe/BridgeCodec.h"
#include "cluster_tools/adapters/sbe/JournalTradeCodec.h"
#include "cluster_tools/archive/FramePeek.h"

#include <algorithm>
#include <cstring>
#include <filesystem>
#include <random>

#include "com_match_infrastructure_mejournal_generated/Trade.h"
#include "com_openexchange_core_infrastructure_generated/AdmissionState.h"
#include "com_openexchange_core_infrastructure_generated/BalanceUpdate.h"
#include "com_openexchange_core_infrastructure_generated/BalanceUpdateBatch.h"
#include "com_openexchange_core_infrastructure_generated/ExchangeHoldState.h"
#include "com_openexchange_core_infrastructure_generated/ReferencePriceAck.h"
#include "com_openexchange_core_infrastructure_generated/SettleFault.h"
#include "com_openexchange_core_infrastructure_generated/StartCheckState.h"

#include "golden/feed_frames.inc"
#include "golden/golden_frames.inc"

using cluster_tools::domain::MONEY_WIRE_LOWEST;

using namespace ct_bridge_codec_test;
using cluster_tools::sbe_adapter::bridge_codec::BridgeCodec;
using cluster_tools::sbe_adapter::bridge_codec::EgressEvent;
using cluster_tools::sbe_adapter::bridge_codec::EgressKind;
namespace bridge = cluster_tools::domain::bridge;
namespace archive = cluster_tools::archive;
using cluster_tools::domain::bridge::StagedTrade;

namespace {

void put64(Bytes &b, std::size_t at, std::int64_t v)
{
    auto u = static_cast<std::uint64_t>(v);
    for (int i = 0; i < 8; ++i)
    {
        b[at + i] = static_cast<std::uint8_t>(u >> (8 * i));
    }
}

void put16(Bytes &b, std::size_t at, std::uint16_t v)
{
    b[at] = static_cast<std::uint8_t>(v & 0xff);
    b[at + 1] = static_cast<std::uint8_t>(v >> 8);
}

// a schema 4 record of template t with random body bytes (head kept >= 1 so the gate admits it)
Bytes randomRecord(std::mt19937_64 &rng, std::uint16_t t, std::uint16_t entries = 0,
    std::uint16_t version = archive::JOURNAL_SCHEMA_VERSION)
{
    const std::uint16_t block = archive::blockLengthFor(t);
    const std::size_t length = archive::TEMPLATE_RELEASE == t ? archive::RELEASE_MIN_FRAME + 22u * entries : 8u + block;
    Bytes b(length);
    for (auto &x : b)
    {
        x = static_cast<std::uint8_t>(rng());
    }
    put16(b, 0, block);
    put16(b, 2, t);
    put16(b, 4, archive::JOURNAL_SCHEMA_ID);
    put16(b, 6, version);
    put64(b, 8, 1 + static_cast<std::int64_t>(rng() >> 2));
    put64(b, 16, 1 + static_cast<std::int64_t>(rng() >> 2));
    if (archive::TEMPLATE_RELEASE == t)
    {
        put16(b, 8 + 44, 22);
        put16(b, 8 + 44 + 2, entries);
    }
    return b;
}

bool same(const Bytes &a, std::size_t ab, const Bytes &b, std::size_t bb, std::size_t n)
{
    return a.size() >= ab + n && b.size() >= bb + n && std::equal(a.begin() + ab, a.begin() + ab + n, b.begin() + bb);
}

// The memcpy identities (frame offsets) and the permuted head; a test property, not the implementation
std::string identity(const Bytes &in, const Bytes &out)
{
    const std::uint16_t t = static_cast<std::uint16_t>(in[2] | (in[3] << 8));
    auto head = [&](std::size_t egressAt, std::size_t seqAt, std::size_t epochAt) -> bool {
        return same(out, egressAt, in, 24, 8) && same(out, seqAt, in, 8, 8) && same(out, epochAt, in, 16, 8);
    };
    switch (t)
    {
        case archive::TEMPLATE_TRADE:
            if (!same(out, 16, in, 32, 85)) return "61 body";
            if (!head(8, 8 + 101, 8 + 93)) return "61 head";
            return "";
        case archive::TEMPLATE_TERMINAL:
            if (!same(out, 16, in, 32, 37) || out[69] != in[69]) return "63 body";
            if (!head(8, 8 + 53, 8 + 45)) return "63 head";
            return "";
        case archive::TEMPLATE_OUTCOME:
            if (!same(out, 16, in, 32, 108) || !same(out, 140, in, 140, 21)) return "64 body";
            if (!head(8, 8 + 124, 8 + 116)) return "64 head";
            return "";
        case archive::TEMPLATE_RELEASE:
        case archive::TEMPLATE_CONFIG:
        case archive::TEMPLATE_MARKET_ADDED:
            if (out.size() != in.size() || !same(out, 32, in, 32, in.size() - 32)) return "67/68/69 body";
            if (!head(8, 16, 24)) return "67/68/69 head";
            return "";
        default:
            return "template";
    }
}

std::vector<Bytes> translateRecords(const std::vector<Bytes> &records)
{
    std::vector<FjrEntry> in;
    for (const Bytes &r : records)
    {
        in.push_back({ false, r });
        in.push_back({ true, {} }); // one frame per record: no staging
    }
    return translate(in);
}

}

TEST_CASE("TranslatorGoldenTest.everyNamedCaseOfTheHarnessIsReproducedByteForByte")
{
    int cases = 0;
    for (const FeedFrameCase &c : FEED_FRAME_CASES)
    {
        CAPTURE(c.name);
        const std::vector<FjrEntry> input = decodeFjr(*c.in);
        const Bytes got = encodeFfr(translate(input));
        const std::string diff = firstDifference(decodeFfr(got), decodeFfr(*c.out));
        CHECK_MESSAGE(diff.empty(), c.name << ": " << diff);
        const bool equal = got == *c.out;
        CHECK(equal);
        // the same records as the other journal version writes them become the same frames; the record of an
        // added market exists in version 3 only
        std::vector<FjrEntry> other = input;
        for (FjrEntry &e : other)
        {
            if (e.record.size() >= 8 && archive::JOURNAL_SCHEMA_ID == e.record[4] &&
                archive::TEMPLATE_MARKET_ADDED != e.record[2] && (2 == e.record[6] || 3 == e.record[6]))
            {
                e.record[6] = static_cast<std::uint8_t>(5 - e.record[6]);
            }
        }
        const bool sameAtTheOtherVersion = encodeFfr(translate(other)) == *c.out;
        CHECK(sameAtTheOtherVersion);
        ++cases;
    }
    CHECK(cases == 50);
}

TEST_CASE("TranslatorIdentityTest.memcpyIdentitiesHoldOnTheFixturesAndOnRandomRecords")
{
    const char *names[] = { "java-trade.bin", "java-terminal.bin", "java-command.first.bin", "java-command.conflict.bin",
        "java-release.bin", "java-config.bin", "java-market.bin" };
    std::vector<Bytes> fixtures;
    for (const char *n : names)
    {
        fixtures.push_back(readFile(std::string(CT_MEJOURNAL_FIXTURE_DIR) + "/" + n));
    }
    const std::vector<Bytes> out = translateRecords(fixtures);
    REQUIRE(out.size() == fixtures.size());
    for (std::size_t i = 0; i < fixtures.size(); ++i)
    {
        const std::string broken = identity(fixtures[i], out[i]);
        CAPTURE(names[i]);
        CHECK(broken == "");
    }
    std::mt19937_64 rng(0x5eedc0de);
    std::vector<Bytes> records;
    const std::uint16_t templates[] = { 1, 2, 3, 4, 5, 6 };
    for (int i = 0; i < 10'000; ++i)
    {
        const std::uint16_t t = templates[rng() % 6];
        const auto version = static_cast<std::uint16_t>(archive::TEMPLATE_MARKET_ADDED == t ? 3 : 2 + rng() % 2);
        records.push_back(randomRecord(rng, t, static_cast<std::uint16_t>(rng() % 49), version));
    }
    const std::vector<Bytes> got = translateRecords(records);
    REQUIRE(got.size() == records.size());
    int failures = 0;
    std::string first;
    for (std::size_t i = 0; i < records.size(); ++i)
    {
        const std::string broken = identity(records[i], got[i]);
        if (!broken.empty() && failures++ == 0)
        {
            first = broken + " at record " + std::to_string(i) + ": " + hex(records[i]);
        }
    }
    INFO(first);
    CHECK(failures == 0);
}

TEST_CASE("MarketAddedTest.theRecordOfAnAddedMarketBecomesTheFrameTheCoreReads")
{
    // both sides from the engines' own Java encoders, over the same values
    const std::vector<Bytes> got = translateRecords({ JAVA_JOURNAL_MARKET_ADDED });
    REQUIRE(got.size() == 1);
    const bool equal = got[0] == JAVA_ME_MARKET_ADDED;
    CHECK(equal);
    CHECK(BridgeCodec::frameLengthFor(JAVA_JOURNAL_MARKET_ADDED.data(), JAVA_JOURNAL_MARKET_ADDED.size()) == 80);

    // a symbol of all 16 bytes has no terminator; the byte after it is minPrice, not a part of it
    Bytes longSymbol = JAVA_JOURNAL_MARKET_ADDED;
    for (std::size_t i = 0; i < 16; ++i)
    {
        longSymbol[8 + 32 + i] = static_cast<std::uint8_t>('A' + i);
    }
    const std::vector<Bytes> wide = translateRecords({ longSymbol });
    REQUIRE(wide.size() == 1);
    CHECK(identity(longSymbol, wide[0]) == "");
}

TEST_CASE("MarketAddedTest.oneArchiveWithTradesOnBothSidesOfTheVersionChangeIsReadWhole")
{
    // every reader of a record: the archive gate, the trade decode of a market data follower, the bridge's translation
    namespace journal = cluster_tools::sbe_adapter::journal_codec;
    std::mt19937_64 rng(69);
    std::vector<Bytes> records;
    for (const std::uint16_t version : { 2, 2, 3, 3 })
    {
        records.push_back(randomRecord(rng, archive::TEMPLATE_TRADE, 0, version));
    }
    records.insert(records.begin() + 3, JAVA_JOURNAL_MARKET_ADDED); // trade 2, trade 2, trade 3, market added, trade 3
    std::uint8_t out[512];
    BridgeCodec codec;
    for (std::size_t i = 0; i < records.size(); ++i)
    {
        CAPTURE(i);
        const Bytes &r = records[i];
        const bool trade = 3 != i;
        CHECK(archive::admitFrame(archive::FRAME_FLAGS_UNFRAGMENTED, r.data(), r.size()).accepted());
        CHECK(journal::isTradeRecord(r.data(), r.size()) == trade);
        journal::TradeRecord t;
        CHECK(journal::decodeTrade(r.data(), r.size(), t) == trade);
        CHECK(codec.encodeRecord(r.data(), r.size(), out, sizeof(out), MONEY_WIRE_LOWEST) == (trade ? 117u : 80u));
        for (const std::uint16_t version : { 1, 4 })
        {
            Bytes other = r;
            put16(other, 6, version);
            CHECK(archive::admitFrame(archive::FRAME_FLAGS_UNFRAGMENTED, other.data(), other.size()).refusal == archive::Refusal::SCHEMA);
            CHECK_FALSE(journal::isTradeRecord(other.data(), other.size()));
            CHECK(codec.encodeRecord(other.data(), other.size(), out, sizeof(out), MONEY_WIRE_LOWEST) == 0);
        }
    }
}

TEST_CASE("MarketAddedTest.aRecordNoVersionTwoWriterHasIsNotTranslated")
{
    std::uint8_t out[512];
    BridgeCodec codec;
    REQUIRE(codec.encodeRecord(JAVA_JOURNAL_MARKET_ADDED.data(), JAVA_JOURNAL_MARKET_ADDED.size(), out, sizeof(out),
        MONEY_WIRE_LOWEST) == 80);
    for (std::uint16_t version : { 1, 2, 4 })
    {
        CAPTURE(version);
        Bytes b = JAVA_JOURNAL_MARKET_ADDED;
        put16(b, 6, version);
        CHECK(codec.encodeRecord(b.data(), b.size(), out, sizeof(out), MONEY_WIRE_LOWEST) == 0);
    }
    Bytes shorter = JAVA_JOURNAL_MARKET_ADDED;
    shorter.pop_back();
    CHECK(codec.encodeRecord(shorter.data(), shorter.size(), out, sizeof(out), MONEY_WIRE_LOWEST) == 0);
    // the output bound of the frame itself
    CHECK(codec.encodeRecord(JAVA_JOURNAL_MARKET_ADDED.data(), JAVA_JOURNAL_MARKET_ADDED.size(), out, 79,
        MONEY_WIRE_LOWEST) == 0);
}

TEST_CASE("TranslatorE1Test.theCorpusTranslatesExactlyAsTheJavaReferenceDid")
{
    namespace fs = std::filesystem;
    int members = 0, frames = 0;
    std::vector<fs::path> dirs;
    for (const auto &e : fs::directory_iterator(CT_E1_FIXTURE_DIR))
    {
        if (e.is_directory())
        {
            dirs.push_back(e.path());
        }
    }
    std::sort(dirs.begin(), dirs.end());
    for (const fs::path &dir : dirs)
    {
        for (int m = 0; m < 3; ++m)
        {
            const std::string base = (dir / ("member" + std::to_string(m))).string();
            if (!fs::exists(base + ".fjr"))
            {
                continue;
            }
            CAPTURE(base);
            ++members;
            const std::vector<Bytes> got = translate(decodeFjr(readFile(base + ".fjr")));
            const std::vector<Bytes> want = decodeFfr(readFile(base + ".ffr"));
            const std::string diff = firstDifference(got, want);
            CHECK_MESSAGE(diff.empty(), diff);
            const bool equal = got == want;
            CHECK(equal);
            frames += static_cast<int>(want.size());
        }
    }
    MESSAGE("E1: " << members << " member streams, " << frames << " frames");
    CHECK(members == 45);
}

TEST_CASE("RawEnumsAreWrittenVerbatim")
{
    // 0..255 on each of the five enum fields and on 63 rejectReason (a plain uint8): out byte == in byte
    struct Field
    {
        const char *name;
        std::uint16_t t;
        std::size_t in;  // frame offset in the record
        std::size_t out; // frame offset in the money frame
    };
    const Field fields[] = {
        { "61 takerIsBuy", 1, 8 + 84, 8 + 68 },
        { "63 status", 2, 8 + 44, 8 + 28 },
        { "63 rejectReason", 2, 8 + 61, 8 + 61 },
        { "67 scope", 4, 8 + 44 + 4 + 16, 8 + 44 + 4 + 16 },
        { "67 result", 4, 8 + 44 + 4 + 17, 8 + 44 + 4 + 17 },
        { "68 decision", 5, 8 + 38, 8 + 38 },
    };
    std::mt19937_64 rng(7);
    BridgeCodec codec;
    for (const Field &f : fields)
    {
        CAPTURE(f.name);
        int wrong = 0;
        for (int v = 0; v <= 255; ++v)
        {
            Bytes r = randomRecord(rng, f.t, 1);
            r[f.in] = static_cast<std::uint8_t>(v);
            std::uint8_t out[512];
            const std::size_t n = codec.encodeRecord(r.data(), r.size(), out, sizeof(out), MONEY_WIRE_LOWEST);
            REQUIRE(n > f.out);
            wrong += out[f.out] == static_cast<std::uint8_t>(v) ? 0 : 1;
        }
        CHECK(wrong == 0);
    }
    // the 62 entry of a batch too
    StagedTrade trades[2];
    for (int v = 0; v <= 255; ++v)
    {
        for (auto &t : trades)
        {
            const Bytes r = randomRecord(rng, 1);
            std::memcpy(t.record, r.data(), r.size());
            t.record[8 + 84] = static_cast<std::uint8_t>(v);
        }
        std::uint8_t out[512];
        const std::size_t n = codec.encodeTradeBatch(trades, 2, out, sizeof(out), MONEY_WIRE_LOWEST);
        REQUIRE(n == 12 + 2 * 109);
        CHECK(out[12 + 68] == static_cast<std::uint8_t>(v));
        CHECK(out[12 + 109 + 68] == static_cast<std::uint8_t>(v));
    }
}

TEST_CASE("BridgeEgressCodecTest.decodesTheCoreEgressAndEncodesTheControlFramesLikeTheJavaEncoders")
{
    EgressEvent e;
    REQUIRE(BridgeCodec::decodeEgress(JAVA_FEED_POSITION_REPORT_V7.data(), JAVA_FEED_POSITION_REPORT_V7.size(), e) ==
        EgressKind::REPORT);
    CHECK(e.report.correlationId == 0x0102030405060708LL);
    CHECK(e.report.consumePosition == 0x1112131415161718LL);
    CHECK(e.report.lastAppliedTradeId == 0x2122232425262728LL);
    CHECK(e.report.journalEnabled);
    CHECK(e.report.meEpoch == 0x3132333435363738LL);
    CHECK(e.report.lastAppliedJournalSeq == 0x4142434445464748LL);
    CHECK(e.report.feedHaltedRaw == 1);
    CHECK(e.report.haltReasonRaw == 3);
    CHECK(e.report.differingDuplicates == 0x5152535455565758LL);
    CHECK(e.report.lastDifferingSeq == 0x6162636465666768LL);
    CHECK(e.report.lastDifferingIdentity == 0x7172737475767778LL);
    REQUIRE(BridgeCodec::decodeEgress(JAVA_FEED_POSITION_REPORT_CORE_BEHIND.data(),
        JAVA_FEED_POSITION_REPORT_CORE_BEHIND.size(), e) == EgressKind::REPORT);
    CHECK(e.report.feedHaltedRaw == 1);
    CHECK(e.report.haltReasonRaw == 6);
    for (const Bytes *f : { &JAVA_REFERENCE_PRICE_ACK, &JAVA_START_CHECK_STATE_0, &JAVA_START_CHECK_STATE_2,
             &JAVA_ADMISSION_STATE_START_CHECK, &JAVA_ADMISSION_STATE_EXCHANGE_HELD, &JAVA_ADMISSION_STATE_EXCHANGE_SEALED,
             &JAVA_ADMISSION_STATE_CANCELS_ONLY, &JAVA_EXCHANGE_HOLD_STATE_OPEN, &JAVA_EXCHANGE_HOLD_STATE_HELD,
             &JAVA_EXCHANGE_HOLD_STATE_SEALED })
    {
        CHECK(BridgeCodec::decodeEgress(f->data(), f->size(), e) == EgressKind::IGNORED);
    }

    REQUIRE(BridgeCodec::decodeEgress(JAVA_SETTLE_REJECTED.data(), JAVA_SETTLE_REJECTED.size(), e) ==
        EgressKind::SETTLE_REJECTED);
    CHECK(e.reject.tradeId == 0x0102030405060708LL);
    CHECK(e.reject.marketId == 0x11121314);
    CHECK(e.reject.journalPosition == 0x2122232425262728LL);
    CHECK(e.reject.reasonRaw == 6);
    CHECK(e.reject.detail == 0x3132333435363738LL);
    REQUIRE(BridgeCodec::decodeEgress(JAVA_SETTLE_REJECTED_LANE_DIFFERS.data(), JAVA_SETTLE_REJECTED_LANE_DIFFERS.size(),
        e) == EgressKind::SETTLE_REJECTED);
    CHECK(e.reject.reasonRaw == static_cast<std::uint8_t>(bridge::RejectReason::LANE_DIFFERS));

    REQUIRE(BridgeCodec::decodeEgress(JAVA_ADMIN_ACK_66.data(), JAVA_ADMIN_ACK_66.size(), e) == EgressKind::ADMIN_ACK);
    CHECK(e.ack.correlationId == 0x0A0B0C0D0E0F1011LL);
    CHECK(e.ack.refTemplateId == 66);
    CHECK(e.ack.resultRaw == bridge::ADMIN_REJECTED);
    CHECK(e.ack.reason == 4);
    REQUIRE(BridgeCodec::decodeEgress(JAVA_ADMIN_ACK.data(), JAVA_ADMIN_ACK.size(), e) == EgressKind::ADMIN_ACK);
    CHECK(e.ack.refTemplateId == 80);

    BridgeCodec codec;
    std::uint8_t out[128];
    std::size_t n = codec.encodeFeedHalt(0x0102030405060708LL, bridge::HaltReason::GAP, 0x1112131415161718LL,
        0x2122232425262728LL, 0x3132333435363738LL, 0x4142434445464748LL, out, sizeof(out), MONEY_WIRE_LOWEST);
    CHECK(Bytes(out, out + n) == JAVA_FEED_HALT);
    n = codec.encodeQuery(0x5152535455565758LL, 0x6162636465666768LL, out, sizeof(out), MONEY_WIRE_LOWEST);
    CHECK(Bytes(out, out + n) == JAVA_QUERY_FEED_POSITION);

    // a v6 report (the version byte and the v6 block length of 25) and a short block are MALFORMED
    Bytes v6 = JAVA_FEED_POSITION_REPORT_V7;
    v6[0] = 25;
    v6[6] = 6;
    v6.resize(8 + 25);
    const EgressKind v6Kind = BridgeCodec::decodeEgress(v6.data(), v6.size(), e);
    CHECK(v6Kind == EgressKind::MALFORMED);
    Bytes shortBlock = JAVA_FEED_POSITION_REPORT_V7;
    shortBlock.resize(8 + 40);
    CHECK(BridgeCodec::decodeEgress(shortBlock.data(), shortBlock.size(), e) == EgressKind::MALFORMED);
    // the header version is exact: the next version and the previous core's version are both MALFORMED
    constexpr std::uint16_t moneyVersion = cluster_tools::sbe_adapter::bridge_codec::MONEY_VERSION;
    for (const std::uint16_t version : { static_cast<std::uint16_t>(moneyVersion + 1), static_cast<std::uint16_t>(moneyVersion - 1) })
    {
        CAPTURE(version);
        Bytes wrongVersion = JAVA_SETTLE_REJECTED;
        wrongVersion[6] = static_cast<std::uint8_t>(version);
        CHECK(BridgeCodec::decodeEgress(wrongVersion.data(), wrongVersion.size(), e) == EgressKind::MALFORMED);
    }
    // a template the bridge neither reads nor lists as ignored is UNKNOWN (the agent halts on it), not ignored
    CHECK(BridgeCodec::decodeEgress(JAVA_ME_DISPATCH_BATCH.data(), JAVA_ME_DISPATCH_BATCH.size(), e) == EgressKind::UNKNOWN);
    CHECK(BridgeCodec::decodeEgress(JAVA_REGISTER_SESSION.data(), 4, e) == EgressKind::MALFORMED);
}

namespace {

Bytes rootBlockPlusOne(const Bytes &frame)
{
    Bytes b = frame;
    std::uint16_t block = 0;
    std::memcpy(&block, b.data(), 2);
    b.insert(b.begin() + 8 + block, 0x5A);
    block++;
    std::memcpy(b.data(), &block, 2);
    return b;
}

Bytes trailingByte(const Bytes &frame)
{
    Bytes b = frame;
    b.push_back(0);
    return b;
}

Bytes moneyFrame(std::uint16_t templateId, std::uint16_t block, std::uint16_t entryBlock, bool group)
{
    Bytes b(8 + block, 0);
    put16(b, 0, block);
    put16(b, 2, templateId);
    put16(b, 4, cluster_tools::sbe_adapter::bridge_codec::MONEY_SCHEMA_ID);
    put16(b, 6, cluster_tools::sbe_adapter::bridge_codec::MONEY_VERSION);
    if (group)
    {
        b.resize(b.size() + 4, 0);
        put16(b, 8 + block, entryBlock);
        put16(b, 8 + block + 2, 1);
        b.resize(b.size() + entryBlock, 0);
    }
    return b;
}

}

TEST_CASE("BridgeEgressCodecTest.everyEgressReadIsExact")
{
    EgressEvent e;
    // the three domain frames: exact accepted, a block one byte larger and a trailing byte MALFORMED
    const struct
    {
        const Bytes *golden;
        EgressKind kind;
    } reads[] = {
        { &JAVA_FEED_POSITION_REPORT_V7, EgressKind::REPORT },
        { &JAVA_SETTLE_REJECTED, EgressKind::SETTLE_REJECTED },
        { &JAVA_ADMIN_ACK, EgressKind::ADMIN_ACK },
    };
    for (const auto &read : reads)
    {
        CAPTURE(static_cast<int>(read.kind));
        CHECK(BridgeCodec::decodeEgress(read.golden->data(), read.golden->size(), e) == read.kind);
        const Bytes wider = rootBlockPlusOne(*read.golden);
        CHECK(BridgeCodec::decodeEgress(wider.data(), wider.size(), e) == EgressKind::MALFORMED);
        const Bytes trailing = trailingByte(*read.golden);
        CHECK(BridgeCodec::decodeEgress(trailing.data(), trailing.size(), e) == EgressKind::MALFORMED);
    }
    // the app frame (101)
    using cluster_tools::sbe_adapter::bridge_codec::OrderRejectView;
    OrderRejectView r;
    CHECK(BridgeCodec::decodeOrderReject(JAVA_ORDER_REJECT_7_INVALID.data(), JAVA_ORDER_REJECT_7_INVALID.size(), r));
    const Bytes rejectWide = rootBlockPlusOne(JAVA_ORDER_REJECT_7_INVALID);
    CHECK_FALSE(BridgeCodec::decodeOrderReject(rejectWide.data(), rejectWide.size(), r));
    const Bytes rejectTrailing = trailingByte(JAVA_ORDER_REJECT_7_INVALID);
    CHECK_FALSE(BridgeCodec::decodeOrderReject(rejectTrailing.data(), rejectTrailing.size(), r));
}

TEST_CASE("BridgeEgressCodecTest.knownIgnoredTemplatesAreExactOrMalformed")
{
    namespace money = com::openexchange::core::infrastructure::generated;
    EgressEvent e;
    const struct
    {
        std::uint16_t templateId;
        std::uint16_t block;
        std::uint16_t entry;
        bool group;
    } shapes[] = {
        { 12, money::BalanceUpdate::sbeBlockLength(), 0, false },
        { 22, money::BalanceUpdateBatch::sbeBlockLength(), money::BalanceUpdateBatch::Updates::sbeBlockLength(), true },
        { 21, money::SettleFault::sbeBlockLength(), 0, false },
        { 109, money::AdmissionState::sbeBlockLength(), 0, false },
        { 119, money::ReferencePriceAck::sbeBlockLength(), 0, false },
        { 124, money::ExchangeHoldState::sbeBlockLength(), 0, false },
        { 120, money::StartCheckState::sbeBlockLength(), money::StartCheckState::Checks::sbeBlockLength(), true },
    };
    for (const auto &shape : shapes)
    {
        CAPTURE(shape.templateId);
        const Bytes f = moneyFrame(shape.templateId, shape.block, shape.entry, shape.group);
        CHECK(BridgeCodec::decodeEgress(f.data(), f.size(), e) == EgressKind::IGNORED);
        const Bytes wider = rootBlockPlusOne(f);
        CHECK(BridgeCodec::decodeEgress(wider.data(), wider.size(), e) == EgressKind::MALFORMED);
        const Bytes trailing = trailingByte(f);
        CHECK(BridgeCodec::decodeEgress(trailing.data(), trailing.size(), e) == EgressKind::MALFORMED);
        // the version is exact too: the next and the previous money version are refused at the same shape
        constexpr std::uint16_t moneyVersion = cluster_tools::sbe_adapter::bridge_codec::MONEY_VERSION;
        for (const std::uint16_t version : { static_cast<std::uint16_t>(moneyVersion + 1), static_cast<std::uint16_t>(moneyVersion - 1) })
        {
            CAPTURE(version);
            Bytes wrongVersion = f;
            put16(wrongVersion, 6, version);
            CHECK(BridgeCodec::decodeEgress(wrongVersion.data(), wrongVersion.size(), e) == EgressKind::MALFORMED);
        }
        if (shape.group)
        {
            const Bytes wideEntry = moneyFrame(shape.templateId, shape.block, static_cast<std::uint16_t>(shape.entry + 1), true);
            CHECK(BridgeCodec::decodeEgress(wideEntry.data(), wideEntry.size(), e) == EgressKind::MALFORMED);
        }
    }
    // not on the list, or another schema: UNKNOWN
    const Bytes ninetyNine = moneyFrame(99, 8, 0, false);
    CHECK(BridgeCodec::decodeEgress(ninetyNine.data(), ninetyNine.size(), e) == EgressKind::UNKNOWN);
    Bytes foreign = JAVA_SETTLE_REJECTED;
    put16(foreign, 4, 7);
    CHECK(BridgeCodec::decodeEgress(foreign.data(), foreign.size(), e) == EgressKind::UNKNOWN);
}

TEST_CASE("BridgeCodecTest.aRecordOffItsTemplateShapeIsNotEncoded")
{
    // behind the gate this cannot happen; the domain turns a 0 into Fatal::ENCODER_OVERFLOW
    BridgeCodec codec;
    std::mt19937_64 rng(3);
    Bytes r = randomRecord(rng, 1);
    std::uint8_t out[8192];
    CHECK(codec.encodeRecord(r.data(), r.size() - 1, out, sizeof(out), MONEY_WIRE_LOWEST) == 0);
    CHECK(codec.encodeRecord(r.data(), r.size(), out, 100, MONEY_WIRE_LOWEST) == 0);
    Bytes rel = randomRecord(rng, 4, 49);
    CHECK(codec.encodeRecord(rel.data(), rel.size(), out, sizeof(out), MONEY_WIRE_LOWEST) == 0); // 49 > 48 entries
    put16(r, 4, 3);
    CHECK(codec.encodeRecord(r.data(), r.size(), out, sizeof(out), MONEY_WIRE_LOWEST) == 0);
    StagedTrade one[1];
    CHECK(codec.encodeTradeBatch(one, 1, out, sizeof(out), MONEY_WIRE_LOWEST) == 0);
}

// The egress frame the app reads (OrderReject 101) against the Java encoder's golden, and the O3 trade getter on the 61 and 62 frames this codec produces (metrics only).
TEST_CASE("BridgeAppCodecTest.decodeOrderReject101")
{
    using cluster_tools::sbe_adapter::bridge_codec::OrderRejectView;
    OrderRejectView r;
    REQUIRE(BridgeCodec::decodeOrderReject(JAVA_ORDER_REJECT_61_UNREGISTERED.data(), JAVA_ORDER_REJECT_61_UNREGISTERED.size(), r));
    CHECK(r.correlationId == 0x0102030405060708LL);
    CHECK(r.refTemplateId == 61);
    CHECK(r.reasonRaw == 35);
    REQUIRE(BridgeCodec::decodeOrderReject(JAVA_ORDER_REJECT_7_INVALID.data(), JAVA_ORDER_REJECT_7_INVALID.size(), r));
    CHECK(r.refTemplateId == 7);
    CHECK(r.reasonRaw == 15);
    // another template, a short frame, another version: refused
    CHECK_FALSE(BridgeCodec::decodeOrderReject(JAVA_SETTLE_REJECTED.data(), JAVA_SETTLE_REJECTED.size(), r));
    CHECK_FALSE(BridgeCodec::decodeOrderReject(JAVA_ORDER_REJECT_7_INVALID.data(), 20, r));
    Bytes v6(JAVA_ORDER_REJECT_61_UNREGISTERED.begin(), JAVA_ORDER_REJECT_61_UNREGISTERED.end());
    v6[6] = 6;
    const bool v6Refused = !BridgeCodec::decodeOrderReject(v6.data(), v6.size(), r);
    CHECK(v6Refused); // EGRESS_VERSION_FLOOR RED: a v6 101 accepted
}

namespace {
struct Visited
{
    std::vector<std::pair<std::int64_t, std::int64_t>> trades;
};
void onTrade(void *context, std::int64_t tradeId, std::int64_t ts)
{
    static_cast<Visited *>(context)->trades.emplace_back(tradeId, ts);
}
}

TEST_CASE("BridgeAppCodecTest.tradeGetterReadsTheGeneratedOffsets")
{
    const Bytes trade = readFile(std::string(CT_MEJOURNAL_FIXTURE_DIR) + "/java-trade.bin");
    namespace jr = com::match::infrastructure::mejournal::generated;
    jr::Trade d;
    d.wrapForDecode(reinterpret_cast<char *>(const_cast<std::uint8_t *>(trade.data())), 8, jr::Trade::sbeBlockLength(), 2,
        trade.size());
    // the 61 carries the ME time verbatim (money v11 meTimestampUs); the visitor hands it back
    const std::int64_t meTimeUs = d.clusterTimeUs();
    BridgeCodec codec;
    std::uint8_t out[8192];
    const std::size_t n61 = codec.encodeRecord(trade.data(), trade.size(), out, sizeof(out), MONEY_WIRE_LOWEST);
    REQUIRE(n61 > 0);
    Visited v;
    CHECK(1 == BridgeCodec::visitTrades(out, n61, &onTrade, &v));
    REQUIRE(v.trades.size() == 1);
    CHECK(v.trades[0].first == d.tradeId());
    CHECK(v.trades[0].second == meTimeUs);
    // a cap-64 62
    std::vector<StagedTrade> staged(64);
    for (std::size_t i = 0; i < staged.size(); ++i)
    {
        std::memcpy(staged[i].record, trade.data(), bridge::TRADE_RECORD_LENGTH);
        staged[i].seq = static_cast<std::int64_t>(i);
    }
    const std::size_t n62 = codec.encodeTradeBatch(staged.data(), staged.size(), out, sizeof(out), MONEY_WIRE_LOWEST);
    REQUIRE(n62 > 0);
    Visited b;
    CHECK(64 == BridgeCodec::visitTrades(out, n62, &onTrade, &b));
    CHECK(b.trades.back().second == meTimeUs);
    // any other frame: nothing visited
    const std::size_t nq = codec.encodeQuery(1, -1, out, sizeof(out), MONEY_WIRE_LOWEST);
    CHECK(0 == BridgeCodec::visitTrades(out, nq, &onTrade, &b));
    // exact: a trailing byte on either frame, or a 62 entry block one byte larger, visits nothing
    CHECK(0 == BridgeCodec::visitTrades(out, 0, &onTrade, &b));
    const std::size_t n61b = codec.encodeRecord(trade.data(), trade.size(), out, sizeof(out), MONEY_WIRE_LOWEST);
    Bytes one(out, out + n61b);
    one.push_back(0);
    Visited none;
    CHECK(0 == BridgeCodec::visitTrades(one.data(), one.size(), &onTrade, &none));
    const std::size_t n62b = codec.encodeTradeBatch(staged.data(), 2, out, sizeof(out), MONEY_WIRE_LOWEST);
    Bytes batch(out, out + n62b);
    Bytes batchTrailing = batch;
    batchTrailing.push_back(0);
    CHECK(0 == BridgeCodec::visitTrades(batchTrailing.data(), batchTrailing.size(), &onTrade, &none));
    Bytes widerEntries(batch.begin(), batch.begin() + 12);
    for (int i = 0; i < 2; i++)
    {
        widerEntries.insert(widerEntries.end(), batch.begin() + 12 + i * 109, batch.begin() + 12 + (i + 1) * 109);
        widerEntries.push_back(0);
    }
    put16(widerEntries, 8, 110);
    CHECK(0 == BridgeCodec::visitTrades(widerEntries.data(), widerEntries.size(), &onTrade, &none));
    CHECK(none.trades.empty());
    CHECK(2 == BridgeCodec::visitTrades(batch.data(), batch.size(), &onTrade, &none));
}

TEST_CASE("BridgeCodecTest.everyEncoderStampsTheVersionItIsGiven")
{
    constexpr std::uint16_t OTHER = 0x0F10;
    const cluster_tools::domain::MoneyWire lowest = MONEY_WIRE_LOWEST;
    const cluster_tools::domain::MoneyWire other{ OTHER };
    std::mt19937_64 rng(11);
    BridgeCodec codec;
    std::uint8_t a[512], b[512];
    const auto check = [&](std::size_t n, std::size_t m) {
        REQUIRE(n > 8);
        REQUIRE(n == m);
        CHECK(static_cast<int>(a[6] | (a[7] << 8)) == lowest.value);
        CHECK(static_cast<int>(b[6] | (b[7] << 8)) == OTHER);
        CHECK(Bytes(a, a + 6) == Bytes(b, b + 6));
        CHECK(Bytes(a + 8, a + n) == Bytes(b + 8, b + n));
    };
    for (std::uint16_t t = 1; t <= 5; ++t)
    {
        CAPTURE(t);
        const Bytes r = randomRecord(rng, t, 1);
        check(codec.encodeRecord(r.data(), r.size(), a, sizeof(a), lowest), codec.encodeRecord(r.data(), r.size(), b, sizeof(b), other));
    }
    StagedTrade trades[2];
    for (auto &t : trades)
    {
        const Bytes r = randomRecord(rng, 1);
        std::memcpy(t.record, r.data(), r.size());
    }
    check(codec.encodeTradeBatch(trades, 2, a, sizeof(a), lowest), codec.encodeTradeBatch(trades, 2, b, sizeof(b), other));
    check(codec.encodeFeedHalt(1, bridge::HaltReason::GAP, 2, 3, 4, 5, a, sizeof(a), lowest),
        codec.encodeFeedHalt(1, bridge::HaltReason::GAP, 2, 3, 4, 5, b, sizeof(b), other));
    check(codec.encodeQuery(1, -1, a, sizeof(a), lowest), codec.encodeQuery(1, -1, b, sizeof(b), other));
}
