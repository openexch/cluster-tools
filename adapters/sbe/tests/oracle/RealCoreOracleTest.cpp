// RealCoreOracleTest (the E3 foundation): the real BridgeDomain + BridgeCodec, reading
// SimArchive sources built from an `story` journal through real follower, feed the REAL behaviour-3 core
// (`serve`, the production code inside the pinned harness jar). The records of round r are appended to
// the simulated archives only after `ROUND r` was applied (the ME journals an answer only after it saw the command),
// so the log order equals the story's. Faults: cold restarts of the domain at random points (the one BRIDGE session
// of the story reused: its second RegisterSession answers DUPLICATE), elections ("drop the uncommitted tail, deliver
// onFence(NEW_LEADER), only then the next FRAME"), holes on a subset of sources filled from another, padding,
// re-journalled duplicate recordings, back-pressure.
//
// Class 1 (clean): the final snapshotSha256 equals the story's clean hash; lastAppliedJournalSeq == N; no latch
// (the `L` line of DUMP asserted); feedDuplicateCount == the checks of the record at the cursor that reached the core,
// feedDuplicateMismatchCount == 0 (N = 1); invariantsHold; per sync ascending
// offers. Class 2 (a hole on every source): GAP at e; DUMP(e - 1) equals the clean model prefix with `L true 1`;
// after an operator refill the re-scan recovers with `L false 0`. The halt closed every market, so the core holds the
// stops of each reopened market until its next trade: the snapshot carries that mark (MARKET_STATE stopsWait and
// stopsWaitTradeId), the clean run's does not. So the end is judged in three steps, each a plain hash equality:
//   1. the marks: the hole run equals a clean run in which exactly the markets expected to be marked were closed and
//      opened right after record e (a market whose story has a tick after a later trade is expected to be unmarked);
//   2. non-vacuity: with a mark expected, the hole run differs from the clean run;
//   3. after one tick with a new trade in every market, in both runs, the hole run equals the clean run.
// Holes that hold a stop past its own trigger tick are left out of class 2 by the story's contents (heldPastTrigger) and
// counted: the core rightly does not send that stop, while the recorded ME journal still carries its fills. Class 4 is
// one such hole: the stop keeps waiting, and the first answer of the ME to the order the core never sent proves that
// the core is older than the ME: it is refused whole (CORE_BEHIND, `L true 6`), the fill behind it is never applied, and
// no balance, hold or order changes.
// Class 3: an outcome with ledgerCapacity 0 (or a release entry with commandIdHigh 0) on every copy: the
// core refuses it, the bridge rotates once per source and parks in CORE_REFUSED, the seq offered at most
// stormFences x sources times.
// Beside the classes: operators skipped every record the core could still compare, and the way out of it; a fast bridge and
// a slow one, that compares after every start and finds the core ahead of it each time, with the core's history and with
// another one.
#include "doctest/doctest.h"

#include "BridgeFeedFiles.h"
#include "ServeClient.h"
#include "SimArchive.h"

#include "cluster_tools/archive/AttachSet.h"
#include "cluster_tools/adapters/sbe/BridgeCodec.h"
#include "cluster_tools/adapters/sbe/JournalTradeCodec.h"
#include "cluster_tools/archive/FollowPolicy.h"
#include "cluster_tools/archive/FollowerLoop.h"
#include "cluster_tools/archive/ResumeMemo.h"
#include "cluster_tools/domain/bridge/ApplyScout.h"
#include "cluster_tools/domain/bridge/BridgeDomain.h"

#include "com_openexchange_core_infrastructure_generated/CreateOrder.h"
#include "com_openexchange_core_infrastructure_generated/Deposit.h"
#include "com_openexchange_core_infrastructure_generated/FeedLatchClear.h"
#include "com_openexchange_core_infrastructure_generated/MarketTick.h"
#include "com_openexchange_core_infrastructure_generated/MessageHeader.h"
#include "com_openexchange_core_infrastructure_generated/OrderEntryGate.h"

#include <algorithm>
#include <cstdlib>
#include <deque>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <random>
#include <sstream>
#include <sys/wait.h>

using cluster_tools::domain::MONEY_WIRE_LOWEST;
using cluster_tools::domain::wrapFrame;

using namespace cluster_tools::archive;
using namespace cluster_tools::domain::bridge;
using cluster_tools::sbe_adapter::bridge_codec::BridgeCodec;
using cluster_tools::sbe_adapter::bridge_codec::EgressEvent;
using cluster_tools::sbe_adapter::bridge_codec::EgressKind;
using ct_archive_test::SimArchive;
using ct_archive_test::SimRecording;
using namespace std::chrono_literals;

namespace {

namespace money = com::openexchange::core::infrastructure::generated;
namespace journal_codec = cluster_tools::sbe_adapter::journal_codec;

enum class Kind { CLEAN, HOLE, CORE_ONLY, HELD_STOP };

// The harness core: its markets and the sessions of the story besides the bridge's.
constexpr std::int32_t MARKETS = 5;
constexpr std::int64_t ADMIN_SESSION = 801, TREASURY_SESSION = 804, FORWARDER_SESSION = 806;

// A fault of this test's own story, switched on by the negative-control run like a rule of the domain.
bool testFault(const char *name)
{
    return nullptr != std::getenv((std::string("CT_TEST_DISABLE_") + name).c_str());
}

std::int64_t rd64(const std::uint8_t *p)
{
    std::uint64_t u = 0;
    for (int i = 7; i >= 0; --i)
    {
        u = (u << 8) | p[i];
    }
    return static_cast<std::int64_t>(u);
}

// the journalSeqs a money feed frame carries
std::vector<std::int64_t> seqsOf(const std::uint8_t *f, std::size_t n)
{
    std::vector<std::int64_t> out;
    if (n < 8)
    {
        return out;
    }
    const std::uint16_t t = static_cast<std::uint16_t>(f[2] | (f[3] << 8));
    switch (t)
    {
        case T_ME_JOURNAL_TRADE: out.push_back(rd64(f + 8 + 101)); break;
        case T_ME_JOURNAL_TRADE_BATCH:
        {
            const std::size_t count = static_cast<std::size_t>(f[10] | (f[11] << 8));
            for (std::size_t i = 0; i < count; ++i)
            {
                out.push_back(rd64(f + 12 + 109 * i + 101));
            }
            break;
        }
        case T_ME_JOURNAL_TERMINAL: out.push_back(rd64(f + 8 + 53)); break;
        case T_ME_COMMAND_OUTCOME: out.push_back(rd64(f + 8 + 124)); break;
        case T_ME_COMMAND_RELEASE:
        case T_ME_ENGINE_CONFIG:
        case T_ME_MARKET_ADDED: out.push_back(rd64(f + 8 + 8)); break;
        default: break;
    }
    return out;
}

std::string run(const std::string &cmd)
{
    const int rc = std::system(cmd.c_str());
    return WIFEXITED(rc) && WEXITSTATUS(rc) == 0 ? "" : "command failed: " + cmd;
}

// every line of a dump but the latch's: balances, holds, orders, the feed position
std::vector<std::string> moneyLines(const ct_oracle::ServeClient::Dump &d)
{
    std::vector<std::string> out;
    std::copy_if(d.lines.begin(), d.lines.end(), std::back_inserter(out),
        [](const std::string &l) { return l.rfind("L ", 0) != 0; });
    return out;
}

// A frame on its way. `check`: the record at the cursor, offered again for the core to compare. The bridge counts each of
// them, and the core counts each one that reaches it as a duplicate.
struct OnItsWay : ct_oracle::Bytes
{
    bool check = false;

    OnItsWay(ct_oracle::Bytes b, bool c) : ct_oracle::Bytes(std::move(b)), check(c) {}
};

// the core port: frames are in flight (uncommitted) until the "cluster" commits them to serve in order
struct OracleCore : CorePort
{
    ct_oracle::ServeClient &serve;
    std::int64_t session;
    std::mt19937_64 &rng;
    BridgeDomain *domain = nullptr;
    std::deque<OnItsWay> inflight;
    std::uint64_t checksOffered = 0;  // by the bridge process of now
    std::int64_t checksCommitted = 0; // by all of them
    std::deque<std::pair<long, ct_oracle::Bytes>> egress; // (the iteration it was emitted, the frame)
    long iteration = 0;
    int lag = 1; // egress reaches the domain lag duty iterations after the commit
    double retry = 0;
    std::string failure;
    std::uint64_t offerSync = ~0ULL;
    std::int64_t nextInSync = 0;
    std::int64_t watchSeq = 0;
    int watchOffers = 0;
    int frames = 0, queries = 0, feedHalts = 0;
    std::int64_t lastHaltExpected = 0, lastHaltSeen = 0;
    std::uint8_t lastHaltReason = 0;
    std::int64_t refusalSeq = 0; // HELD_STOP: the money state just before and after the frame that carries it
    std::vector<std::string> beforeRefusal, afterRefusal;

    OracleCore(ct_oracle::ServeClient &s, std::int64_t sess, std::mt19937_64 &r) : serve(s), session(sess), rng(r) {}

    cluster_tools::domain::MoneyWire wire() const noexcept override { return MONEY_WIRE_LOWEST; }
    OfferOutcome tryOffer(const std::uint8_t *f, std::size_t n) noexcept override
    {
        if (retry > 0 && std::uniform_real_distribution<double>(0, 1)(rng) < retry)
        {
            return OfferOutcome::RETRY;
        }
        const std::vector<std::int64_t> seqs = seqsOf(f, n);
        bool check = false;
        if (!seqs.empty() && nullptr != domain)
        {
            if (domain->syncs() != offerSync)
            {
                offerSync = domain->syncs();
                nextInSync = domain->syncCursor() + 1;
            }
            check = 1 == seqs.size() && seqs.front() == nextInSync - 1; // the one offer that may go back, by one record
            checksOffered += check ? 1 : 0;
            nextInSync -= check ? 1 : 0;
            for (std::int64_t s : seqs)
            {
                if (s != nextInSync && failure.empty())
                {
                    failure = "sync from " + std::to_string(domain->syncCursor()) + " offered " + std::to_string(s) +
                        " where " + std::to_string(nextInSync) + " was due";
                }
                nextInSync = s + 1;
                watchOffers += s == watchSeq ? 1 : 0;
            }
        }
        const std::uint16_t t = static_cast<std::uint16_t>(f[2] | (f[3] << 8));
        if (T_FEED_HALT == t)
        {
            ++feedHalts;
            lastHaltReason = f[8 + 8];
            lastHaltExpected = rd64(f + 8 + 17);
            lastHaltSeen = rd64(f + 8 + 25);
        }
        inflight.emplace_back(ct_oracle::Bytes(f, f + n), check);
        return OfferOutcome::OK;
    }

    // Every offer that went back by one record is one the bridge meant as a check, and none is missing.
    void countChecks(const BridgeMetrics &m)
    {
        const std::uint64_t counted = BridgeMetrics::get(m.cursorEntryChecks);
        if (counted != checksOffered && failure.empty())
        {
            failure = "the bridge counted " + std::to_string(counted) + " checks of the record at the cursor and offered " +
                std::to_string(checksOffered);
        }
    }

    void commit(std::size_t max = ~std::size_t(0))
    {
        while (!inflight.empty() && max-- > 0)
        {
            const OnItsWay f = inflight.front();
            inflight.pop_front();
            checksCommitted += f.check ? 1 : 0;
            const std::uint16_t t = static_cast<std::uint16_t>(f[2] | (f[3] << 8));
            if (T_QUERY_FEED_POSITION == t)
            {
                ++queries;
                egress.emplace_back(iteration, serve.query(session, rd64(f.data() + 8)));
            }
            else
            {
                ++frames;
                const std::vector<std::int64_t> seqs = seqsOf(f.data(), f.size());
                const bool refusal = 0 != refusalSeq && beforeRefusal.empty() &&
                    std::find(seqs.begin(), seqs.end(), refusalSeq) != seqs.end();
                if (refusal)
                {
                    beforeRefusal = moneyLines(serve.dump());
                }
                for (auto &e : serve.frame(session, f.data(), f.size()))
                {
                    egress.emplace_back(iteration, std::move(e));
                }
                if (refusal)
                {
                    afterRefusal = moneyLines(serve.dump());
                }
            }
        }
    }

    void deliver(TimePoint now, bool all = false)
    {
        while (!egress.empty() && nullptr != domain && (all || egress.front().first + lag <= iteration))
        {
            const ct_oracle::Bytes f = egress.front().second;
            egress.pop_front();
            EgressEvent ev;
            switch (BridgeCodec::decodeEgress(f.data(), f.size(), ev))
            {
                case EgressKind::REPORT: domain->onReport(ev.report, now); break;
                case EgressKind::ADMIN_ACK: domain->onAdminAck(ev.ack, now); break;
                case EgressKind::SETTLE_REJECTED: domain->onSettleRejected(ev.reject, now); break;
                case EgressKind::MALFORMED: domain->onMalformedEgress(ev.templateId, now); break;
                case EgressKind::IGNORED: break;
                case EgressKind::UNKNOWN: break; // the agent halts on it (app tests); this oracle drives the domain only
            }
        }
    }
};

// one bridge process: its memo, followers and domain (the archives outlive it)
struct Bridge
{
    BridgeSettings settings;
    ArchiveMetrics archiveMetrics;
    std::unique_ptr<ResumeMemo> memo;
    BridgeCodec codec;
    BridgeMetrics metrics;
    std::unique_ptr<BridgeDomain> domain;
    std::vector<std::unique_ptr<FollowPolicy>> policies;
    std::vector<std::unique_ptr<FollowerLoop<SimArchive>>> loops;
    AttachSet<FollowerLoop<SimArchive>> attached;

    Bridge(std::vector<std::unique_ptr<SimArchive>> &archives, OracleCore &core, std::int64_t identity)
    {
        const std::size_t n = archives.size();
        settings.sourceCount = n;
        settings.identity = identity;
        settings.ringCapacity = 4096;
        settings.reportInterval = 200ms;
        settings.reportIntervalHalted = 200ms;
        settings.queryResend = 50ms;
        settings.reportTimeout = 500ms;
        settings.invalidReportResend = 500ms;
        settings.feedHaltResend = 500ms;
        settings.haltRescan = 3'000ms;
        settings.behindDwell = 1'000ms;
        settings.behindRescan = 6'000ms;
        settings.holeGrace = 6'000ms;
        settings.unreachableRetry = 1'000ms;
        settings.probeInterval = 1'000ms;
        settings.scoutAfter = 100ms;
        settings.scoutStay = 3'000ms;
        settings.scoutHurriedStay = 300ms;
        settings.scoutGrace = 50ms;
        settings.scoutStagger = 100ms;
        memo = std::make_unique<ResumeMemo>(n, &archiveMetrics);
        domain = std::make_unique<BridgeDomain>(settings, *memo, archiveMetrics, codec, core, metrics);
        FollowSettings fs;
        fs.backoff = 100ms;
        fs.probeInterval = 1'000ms;
        for (std::size_t i = 0; i < n; ++i)
        {
            policies.push_back(std::make_unique<FollowPolicy>(i, fs, *memo, &archiveMetrics, domain.get()));
            loops.push_back(std::make_unique<FollowerLoop<SimArchive>>(*archives[i], *policies[i], &archiveMetrics));
            attached.add(*loops.back());
        }
        core.domain = domain.get();
    }

    void start(TimePoint now)
    {
        attached.start(now, domain->current());
        domain->onSessionUp(now);
    }

    void stop(TimePoint now)
    {
        attached.stop(now);
        for (int i = 0; i < 20; ++i)
        {
            (void)attached.doWork(*domain, 0, now);
        }
    }

    void step(TimePoint now, std::mt19937_64 &rng)
    {
        const int domainLimit = domain->fragmentLimit();
        const int limit = domainLimit > 0 ? std::min(domainLimit, static_cast<int>(1 + rng() % 8)) : 0;
        const int work = attached.doWork(*domain, limit, now);
        domain->onPollDone(work, now);
        (void)applyScout(domain->takeScoutCommand(), attached, now);
        const SourceCommand cmd = domain->takeSourceCommand();
        if (SourceCommandKind::SWITCH == cmd.kind)
        {
            attached.switchTo(cmd.index, now);
        }
        else if (SourceCommandKind::REATTACH == cmd.kind)
        {
            attached.reattach(now);
        }
        domain->tick(now);
    }
};

struct StoryTick
{
    std::int32_t market = 0;
    std::int64_t bid = 0, ask = 0;
    std::size_t round = 0;
};

struct StoryTrade
{
    std::int32_t market = 0;
    std::int64_t seq = 0, id = 0, takerOrder = 0, makerOrder = 0;
    std::size_t round = 0;
};

// an answer of the ME to an attempt of an order (the attempt is commandIdLow >> 2)
struct StoryAnswer
{
    std::int64_t seq = 0, order = 0, attempt = 0;
};

// a stop order and the first tick after it that reaches its stop price
struct StoryStop
{
    std::int32_t market = 0;
    bool sell = false;
    std::int64_t price = 0;
    std::optional<std::size_t> triggerRound;
};

struct Story
{
    std::vector<std::vector<ct_oracle::Bytes>> rounds; // the schema 4 records of each round's ME answer
    std::vector<StoryTick> ticks;
    std::vector<StoryTrade> trades;
    std::vector<StoryAnswer> answers;
    std::vector<StoryStop> stops;
};

// the frames of one round's core block (FLOG: magic, u32 count, then u8 kind, i64 session, i64 time, u32 length, bytes)
std::vector<ct_oracle::Bytes> readBlock(const std::string &path)
{
    using namespace ct_bridge_codec_test;
    const Bytes b = readFile(path);
    if (!magic(b, "FLOG"))
    {
        throw std::runtime_error("not a FLOG file: " + path);
    }
    std::vector<ct_oracle::Bytes> out;
    std::size_t at = 8;
    for (std::uint32_t i = 0, n = le32(b, 4); i < n; ++i)
    {
        const std::uint8_t kind = b.at(at);
        const std::size_t length = le32(b, at + 17);
        at += 21;
        if (at + length > b.size())
        {
            throw std::runtime_error("FLOG entry truncated: " + path);
        }
        if (1 == kind)
        {
            out.emplace_back(b.begin() + static_cast<long>(at), b.begin() + static_cast<long>(at + length));
        }
        at += length;
    }
    if (at != b.size())
    {
        throw std::runtime_error("FLOG trailing bytes: " + path);
    }
    return out;
}

template <typename Message>
bool decodeMoney(ct_oracle::Bytes &f, Message &m)
{
    money::MessageHeader h(reinterpret_cast<char *>(f.data()), f.size());
    if (h.templateId() != Message::sbeTemplateId())
    {
        return false;
    }
    m.wrapForDecode(reinterpret_cast<char *>(f.data()), money::MessageHeader::encodedLength(), h.blockLength(), h.version(),
        f.size());
    return true;
}

Story readStory(const std::string &dir)
{
    using namespace ct_bridge_codec_test;
    Story s;
    std::vector<ct_oracle::Bytes> cur;
    std::int64_t seq = 0;
    for (const FjrEntry &e : decodeFjr(readFile(dir + "/journal.fjr")))
    {
        if (e.flush)
        {
            s.rounds.push_back(cur);
            cur.clear();
            continue;
        }
        ++seq;
        cur.push_back(e.record);
        journal_codec::TradeRecord t;
        journal_codec::TradeParties p;
        if (journal_codec::decodeTrade(e.record.data(), e.record.size(), t, &p))
        {
            s.trades.push_back({ t.marketId, seq, t.tradeId, p.takerOmsOrderId, p.makerOmsOrderId, s.rounds.size() });
        }
        else if (TEMPLATE_OUTCOME == (e.record[2] | (e.record[3] << 8)))
        {
            s.answers.push_back({ seq, rd64(e.record.data() + 8 + 24), rd64(e.record.data() + 8 + 32) >> 2 });
        }
    }
    for (std::size_t r = 0; r < s.rounds.size(); ++r)
    {
        for (ct_oracle::Bytes &f : readBlock(dir + "/blocks/round-" + std::to_string(r) + ".flog"))
        {
            money::CreateOrder create;
            money::MarketTick tick;
            if (decodeMoney(f, create))
            {
                if (0 != create.trailingDelta())
                {
                    throw std::runtime_error("the story has a trailing stop: heldPastTrigger does not know its trigger tick");
                }
                if (0 != create.stopPrice())
                {
                    s.stops.push_back({ create.marketId(), 1 == create.sideRaw(), create.stopPrice(), std::nullopt });
                }
            }
            else if (decodeMoney(f, tick))
            {
                s.ticks.push_back({ tick.marketId(), tick.bestBid(), tick.bestAsk(), r });
                for (StoryStop &stop : s.stops)
                {
                    const bool reached = stop.sell ? tick.bestBid() > 0 && tick.bestBid() <= stop.price
                                                   : tick.bestAsk() > 0 && tick.bestAsk() >= stop.price;
                    if (stop.market == tick.marketId() && !stop.triggerRound && reached)
                    {
                        stop.triggerRound = r;
                    }
                }
            }
        }
    }
    return s;
}

// A trade of the market after record e in a round before `round` (a round's core block precedes its ME answer).
bool tradedBetween(const Story &s, std::int32_t market, std::int64_t e, std::size_t round)
{
    return std::any_of(s.trades.begin(), s.trades.end(),
        [&](const StoryTrade &t) { return t.market == market && t.seq > e && t.round < round; });
}

// The hole at e closes the markets and the fill of e reopens them, in the ME answer of round r. A stop whose trigger tick
// comes after that, with no trade of its market in between, is held through that tick: the core does not send it there,
// and the recorded ME journal, which answers a core that did, no longer belongs to this run.
bool heldPastTrigger(const Story &s, std::int64_t e, std::size_t r)
{
    return std::any_of(s.stops.begin(), s.stops.end(), [&](const StoryStop &stop) {
        return stop.triggerRound && *stop.triggerRound > r && !tradedBetween(s, stop.market, e, *stop.triggerRound);
    });
}

// The mark a market carries at the end of the story: the last trade id at the reopening, or nothing when a later tick
// followed a later trade.
std::vector<std::optional<std::int64_t>> expectedMarks(const Story &s, std::int64_t e, std::size_t r)
{
    std::vector<std::optional<std::int64_t>> out(static_cast<std::size_t>(MARKETS) + 1);
    for (std::int32_t m = 1; m <= MARKETS; ++m)
    {
        if (std::any_of(s.ticks.begin(), s.ticks.end(),
                [&](const StoryTick &t) { return t.market == m && t.round > r && tradedBetween(s, m, e, t.round); }))
        {
            continue;
        }
        std::int64_t last = 0;
        for (const StoryTrade &t : s.trades)
        {
            last = t.market == m && t.seq <= e ? t.id : last;
        }
        out[static_cast<std::size_t>(m)] = last;
    }
    return out;
}

template <typename Message>
ct_oracle::Bytes moneyFrame(Message &m)
{
    return ct_oracle::Bytes(m.buffer(), m.buffer() + money::MessageHeader::encodedLength() + m.encodedLength());
}

void sendGate(ct_oracle::ServeClient &serve, std::int64_t corr, std::int32_t market, bool open)
{
    char buf[256] = {};
    money::OrderEntryGate g;
    wrapFrame(g, buf, sizeof(buf), MONEY_WIRE_LOWEST).correlationId(corr).marketId(market)
        .state(open ? money::GateState::OPEN : money::GateState::SUSPENDED).reason(money::GateReason::ADMIN);
    const ct_oracle::Bytes f = moneyFrame(g);
    (void)serve.frame(ADMIN_SESSION, f.data(), f.size());
}

// A tick with a new trade and no quote (nothing can trigger on it) in the markets 1..last, above every version and trade
// id of a story.
void sendTradeTicks(ct_oracle::ServeClient &serve, std::int64_t meEpoch, std::int32_t last)
{
    for (std::int32_t m = 1; m <= last; ++m)
    {
        char buf[256] = {};
        money::MarketTick t;
        wrapFrame(t, buf, sizeof(buf), MONEY_WIRE_LOWEST).marketId(m).bookVersion(1'000'000).bestBid(0).bestAsk(0)
            .lastTradePrice(100'0000'0000LL).lastTradeId(1'000'000).meEpoch(meEpoch);
        const ct_oracle::Bytes f = moneyFrame(t);
        (void)serve.frame(FORWARDER_SESSION, f.data(), f.size());
    }
}

void sendDeposit(ct_oracle::ServeClient &serve, std::int64_t amount)
{
    char buf[256] = {};
    money::Deposit d;
    wrapFrame(d, buf, sizeof(buf), MONEY_WIRE_LOWEST).correlationId(0xDE1).userId(1).assetId(0).amount(amount).requestIdHigh(0xDE1)
        .requestIdLow(1);
    const ct_oracle::Bytes f = moneyFrame(d);
    (void)serve.frame(TREASURY_SESSION, f.data(), f.size());
}

std::string snapshotSha(ct_oracle::ServeClient &serve)
{
    return ct_oracle::jsonField(serve.finish(), "snapshotSha256");
}

// The story without a hole, record by record. With `reopen`, right after record e the markets it names are closed and
// opened again; the last applied trade id at that point is returned.
std::int64_t runWithoutHole(ct_oracle::ServeClient &serve, const Story &story, const std::string &dir, std::int64_t e,
    const std::vector<std::int32_t> &reopen)
{
    const ct_oracle::Ready ready = serve.boot(dir);
    std::int64_t seq = 0, lastTradeId = 0;
    for (std::size_t r = 0; r < story.rounds.size(); ++r)
    {
        (void)serve.round(static_cast<std::uint32_t>(r));
        for (const ct_oracle::Bytes &rec : story.rounds[r])
        {
            for (const ct_oracle::Bytes &f : ct_bridge_codec_test::translate({ { false, rec } }))
            {
                (void)serve.frame(ready.bridgeSession, f.data(), f.size());
            }
            if (++seq == e)
            {
                lastTradeId = std::stoll(ct_oracle::jsonField(serve.finish(), "lastAppliedTradeId"));
                for (const std::int32_t m : reopen)
                {
                    sendGate(serve, 0x6A7E00 + 2 * m, m, false);
                    sendGate(serve, 0x6A7E01 + 2 * m, m, true);
                }
            }
        }
    }
    return lastTradeId;
}

// The dump hash of a core that applied every round's commands up to round r and the records before e: the state at a GAP
// at e. DUMP's own prefix leaves out the commands of round r when e is the round's first record.
std::string cleanPrefixSha(const Story &story, const std::string &dir, std::int64_t e, std::size_t r)
{
    ct_oracle::ServeClient serve(CT_JAVA, CT_FEED_HARNESS_JAR, dir + ".prefix.log");
    const ct_oracle::Ready ready = serve.boot(dir);
    std::int64_t seq = 0;
    for (std::size_t i = 0; i <= r; ++i)
    {
        (void)serve.round(static_cast<std::uint32_t>(i));
        for (const ct_oracle::Bytes &rec : story.rounds[i])
        {
            if (++seq >= e)
            {
                break;
            }
            for (const ct_oracle::Bytes &f : ct_bridge_codec_test::translate({ { false, rec } }))
            {
                (void)serve.frame(ready.bridgeSession, f.data(), f.size());
            }
        }
    }
    return serve.dump().liveSha;
}

// The end of a healed hole run (class 2, the three steps of the header comment); empty when it holds.
std::string judgeReopened(ct_oracle::ServeClient &hole, const Story &story, const ct_oracle::Ready &ready,
    const std::string &dir, std::int64_t e, std::size_t r)
{
    const std::string java = CT_JAVA, jar = CT_FEED_HARNESS_JAR;
    const std::vector<std::optional<std::int64_t>> marks = expectedMarks(story, e, r);
    std::vector<std::int32_t> marked;
    std::string names;
    std::int64_t lastTrade = 0;
    for (const StoryTrade &t : story.trades)
    {
        lastTrade = t.seq <= e ? t.id : lastTrade;
    }
    for (std::int32_t m = 1; m <= MARKETS; ++m)
    {
        const auto &mark = marks[static_cast<std::size_t>(m)];
        names += " " + std::to_string(m) + (mark ? ":waits after trade " + std::to_string(*mark) : ":none");
        if (mark)
        {
            marked.push_back(m);
        }
    }
    const std::string end = snapshotSha(hole);
    ct_oracle::ServeClient reopened(java, jar, dir + ".reopened.log");
    const std::int64_t atReopening = runWithoutHole(reopened, story, dir, e, marked);
    if (atReopening != lastTrade)
    {
        return "the last trade id at the reopening is " + std::to_string(atReopening) + ", the story's is " +
            std::to_string(lastTrade);
    }
    if (snapshotSha(reopened) != end)
    {
        return "snapshotSha256 " + end + " is not the clean run's with the expected marks (" + names + " )";
    }
    ct_oracle::ServeClient clean(java, jar, dir + ".clean.log");
    (void)runWithoutHole(clean, story, dir, 0, {});
    if (snapshotSha(clean) != ready.cleanSha)
    {
        return "the run without a hole does not end in the clean hash";
    }
    if (!marked.empty() && end == ready.cleanSha)
    {
        return "the reopened markets carry no mark, expected" + names;
    }
    if (testFault("ORACLE_EQUAL_BALANCES"))
    {
        sendDeposit(clean, 1'000);
        sendDeposit(hole, 1'001);
    }
    sendTradeTicks(clean, ready.genesisId, MARKETS);
    sendTradeTicks(hole, ready.genesisId, testFault("ORACLE_LAST_MARKET_TICK") ? MARKETS - 1 : MARKETS);
    const std::string holeSha = snapshotSha(hole), cleanSha = snapshotSha(clean);
    std::printf("  marks at the end:%s; after a trade in every market %s\n", names.c_str(),
        holeSha == cleanSha ? "== clean" : "!= clean");
    if (holeSha != cleanSha)
    {
        return "after a trade in every market snapshotSha256 " + holeSha + " differs from the clean run's " + cleanSha;
    }
    if (ct_oracle::jsonField(hole.finish(), "invariantsHold") != "true")
    {
        return "invariantsHold is false after the trade ticks";
    }
    return "";
}

struct Outcome
{
    std::string failure;
    std::int64_t checks = 0; // of the record at the cursor, that reached the core
    int restarts = 0, elections = 0, holes = 0, rejournals = 0;
    int candidates = 0, heldOut = 0; // HOLE: the records a hole may be at, and those heldPastTrigger leaves out
    int lostFrames = 0; // FRAME entries an election dropped uncommitted (FENCE_OFF needs at least one)
};

// `at`: the record of the hole of HELD_STOP
Outcome scenario(std::uint64_t seed, Kind kind, const std::string &work, std::int64_t at = 0)
{
    namespace fs = std::filesystem;
    Outcome out;
    auto fail = [&](const std::string &why) {
        out.failure = "seed " + std::to_string(seed) + " class " + std::to_string(static_cast<int>(kind)) + ": " + why;
        return out;
    };
    // a failure the real core's state shows (the oracle's verdict), named first; the bridge-side ascending-offer
    // check is reported only when the core state is clean
    auto coreFail = [&](const std::string &why) { return fail("CORE STATE: " + why); };
    const bool holed = Kind::HOLE == kind || Kind::HELD_STOP == kind;
    std::mt19937_64 rng(seed);
    const std::string dir = work + "/story-" + std::to_string(seed);
    fs::remove_all(dir);
    const std::string java = CT_JAVA, jar = CT_FEED_HARNESS_JAR;
    if (std::string e = run("'" + java + "' -jar '" + jar + "' story " + std::to_string(seed) + " 10 '" + dir + "' 2> '" + dir +
            ".story.log'");
        !e.empty())
    {
        return fail(e);
    }
    Story story = readStory(dir);
    ct_oracle::ServeClient serve(java, jar, dir + ".serve.log");
    const ct_oracle::Ready ready = serve.boot(dir);
    const std::size_t sources = 1 + static_cast<std::size_t>(rng() % 3);
    std::vector<std::unique_ptr<SimArchive>> archives;
    std::vector<SimRecording *> active;
    for (std::size_t i = 0; i < sources; ++i)
    {
        archives.push_back(std::make_unique<SimArchive>());
        active.push_back(&archives.back()->record());
    }
    // the faulted seq of classes 2 and 3
    std::int64_t target = 0;
    std::size_t targetRound = 0;
    {
        std::int64_t seq = 0;
        std::vector<std::pair<std::int64_t, std::size_t>> candidates;
        for (std::size_t r = 0; r < story.rounds.size(); ++r)
        {
            for (const auto &rec : story.rounds[r])
            {
                ++seq;
                const std::uint16_t t = static_cast<std::uint16_t>(rec[2] | (rec[3] << 8));
                const bool fits = holed ? (seq > 2 && r >= 2 && r + 2 < story.rounds.size() &&
                                                           rec != story.rounds[r].back())
                    : Kind::CORE_ONLY == kind ? (r >= 2 && (TEMPLATE_OUTCOME == t ||
                                                               (TEMPLATE_RELEASE == t && rec.size() > RELEASE_MIN_FRAME)))
                                              : false;
                if (!fits)
                {
                    continue;
                }
                const bool held = holed && heldPastTrigger(story, seq, r);
                if (Kind::HOLE == kind)
                {
                    ++out.candidates;
                    out.heldOut += held ? 1 : 0;
                }
                if (Kind::CORE_ONLY == kind || (Kind::HOLE == kind && !held) || (Kind::HELD_STOP == kind && held && seq == at))
                {
                    candidates.emplace_back(seq, r);
                }
            }
        }
        if (Kind::CLEAN != kind)
        {
            if (candidates.empty())
            {
                return fail("no candidate record for the class");
            }
            const auto pick = candidates[rng() % candidates.size()];
            target = pick.first;
            targetRound = pick.second;
        }
    }
    // the per-source fault plan: holes filled from another source, padding, a re-journalled duplicate recording
    std::vector<std::int64_t> holeOn(sources, 0);
    if (sources >= 2 && Kind::CLEAN == kind && rng() % 2 == 0)
    {
        holeOn[rng() % sources] = 2 + static_cast<std::int64_t>(rng() % std::max<std::int64_t>(1, ready.n - 2));
        ++out.holes;
    }
    OracleCore core(serve, ready.bridgeSession, rng);
    core.retry = rng() % 3 == 0 ? 0.05 : 0.0;
    core.lag = 1 + static_cast<int>(rng() % 8);
    core.watchSeq = target;
    auto bridge = std::make_unique<Bridge>(archives, core, ready.identity);
    TimePoint now{};
    bridge->start(now);
    std::int64_t appended = 0;
    std::vector<ct_oracle::Bytes> journal; // every record appended so far (the operator refill)
    std::int64_t heldStop = 0; // HELD_STOP: the waiting stop's order id
    bool sawGap = false, gapChecked = false, adminOpened = false;
    int sessionUpAt = -1;
    std::size_t nextRound = 0;
    const int maxIterations = 60'000;
    int stopAt = maxIterations;
    bool electionPending = false;
    for (int it = 0; it < stopAt; ++it)
    {
        now += 10ms;
        core.iteration = it;
        if (!core.failure.empty() && stopAt == maxIterations)
        {
            stopAt = std::min(maxIterations, it + 3'000); // let the core show what the defect did, then judge it
        }
        // an election: the uncommitted tail and the undelivered egress are lost; the fence comes before the next FRAME.
        // It is drawn 1 in 150 iterations and happens at the first iteration after the draw that has a FRAME in flight,
        // before the commit: an election that loses no frame cannot show a missing fence (the 2026-10-31 rerun found
        // every election of the 10 stories losing nothing once the lag draw shifted the random stream).
        if (Kind::CLEAN == kind && !electionPending && rng() % 150 == 0)
        {
            electionPending = true;
        }
        const bool frameInFlight = std::any_of(core.inflight.begin(), core.inflight.end(), [](const ct_oracle::Bytes &f) {
            return T_QUERY_FEED_POSITION != static_cast<std::uint16_t>(f[2] | (f[3] << 8));
        });
        if (electionPending && frameInFlight)
        {
            electionPending = false;
            ++out.elections;
            for (const ct_oracle::Bytes &f : core.inflight)
            {
                const std::uint16_t t = static_cast<std::uint16_t>(f[2] | (f[3] << 8));
                out.lostFrames += T_QUERY_FEED_POSITION == t ? 0 : 1;
            }
            core.inflight.clear();
            core.egress.clear();
            bridge->domain->onFence(FenceTrigger::NEW_LEADER, now);
            sessionUpAt = it + 1 + static_cast<int>(rng() % 10);
        }
        // the cluster commits the in-flight entries now and then (always before a round: the barrier)
        if (rng() % 10 < 6)
        {
            core.commit();
        }
        if (it == sessionUpAt)
        {
            bridge->domain->onSessionUp(now);
        }
        // a cold restart of the bridge process (the session of the story reused: RegisterSession DUPLICATE)
        if (Kind::CLEAN == kind && rng() % 1500 == 0)
        {
            ++out.restarts;
            core.commit(); // what the old process offered reaches the log before the new one queries
            core.deliver(now, true);
            bridge->stop(now);
            core.countChecks(bridge->metrics);
            core.checksOffered = 0;
            core.domain = nullptr;
            core.egress.clear();
            bridge.reset();
            bridge = std::make_unique<Bridge>(archives, core, ready.identity);
            (void)serve.openBridge(ready.bridgeSession, ready.identity);
            bridge->start(now);
            sessionUpAt = -1;
        }
        core.deliver(now);
        bridge->step(now, rng);
        const BridgeView v = bridge->domain->view();
        // rounds: ROUND r needs cursor >= b(r - 1); its records reach the archives only after it was applied
        if (nextRound < story.rounds.size())
        {
            const bool barrier = 0 == nextRound || v.cursor >= ready.barriers[nextRound - 1];
            if (barrier && (!holed || !sawGap || adminOpened || nextRound <= targetRound))
            {
                core.commit();
                core.deliver(now, true);
                (void)serve.round(static_cast<std::uint32_t>(nextRound));
                for (ct_oracle::Bytes rec : story.rounds[nextRound])
                {
                    ++appended;
                    if (Kind::CORE_ONLY == kind && appended == target)
                    {
                        const std::uint16_t t = static_cast<std::uint16_t>(rec[2] | (rec[3] << 8));
                        if (TEMPLATE_OUTCOME == t)
                        {
                            std::memset(rec.data() + 8 + 145, 0, 4); // ledgerCapacity 0 (S8 3.9 a, a core-only rule)
                        }
                        else
                        {
                            std::memset(rec.data() + 8 + 44 + 4, 0, 8); // the first entry's commandIdHigh 0 (S8 3.9 c)
                        }
                    }
                    journal.push_back(rec);
                    for (std::size_t s = 0; s < sources; ++s)
                    {
                        if ((holed && appended == target) || appended == holeOn[s])
                        {
                            continue; // a hole on this source (every source for class 2)
                        }
                        if (rng() % 40 == 0)
                        {
                            archives[s]->pad(*active[s], 64);
                        }
                        archives[s]->append(*active[s], rec);
                    }
                }
                // now and then a source re-journals: its recording stops and a new one starts a few records back
                for (std::size_t s = 0; s < sources; ++s)
                {
                    if (Kind::CLEAN == kind && rng() % 6 == 0 && journal.size() > 3)
                    {
                        ++out.rejournals;
                        archives[s]->stop(*active[s]);
                        active[s] = &archives[s]->record();
                        const std::size_t back = 1 + rng() % 3;
                        for (std::size_t j = journal.size() - back; j < journal.size(); ++j)
                        {
                            archives[s]->append(*active[s], journal[j]);
                        }
                    }
                }
                ++nextRound;
            }
        }
        // class 2: the GAP halt, its DUMP against the clean prefix, the operator refill, the recovery, ADMIN OPEN
        if (holed)
        {
            if (!sawGap && v.halt == BridgeHalt::GAP && v.state == State::HALTED)
            {
                sawGap = true;
                core.commit();
                core.deliver(now, true);
                if (bridge->domain->halt().e != target || core.lastHaltReason != 1 || core.lastHaltExpected != target)
                {
                    return fail("expected FeedHalt GAP at " + std::to_string(target) + ", halt e " +
                        std::to_string(bridge->domain->halt().e) + " reason " + std::to_string(core.lastHaltReason));
                }
                const ct_oracle::ServeClient::Dump d = serve.dump(target - 1);
                const bool firstOfRound = target - 1 == ready.barriers[targetRound - 1];
                if (d.liveSha != (firstOfRound ? cleanPrefixSha(story, dir, target, targetRound) : d.modelSha))
                {
                    return fail("the money state at the GAP at " + std::to_string(target) +
                        " differs from the clean prefix up to e - 1");
                }
                if (d.latchLine() != "L true 1")
                {
                    return fail("the latch line at the GAP is '" + d.latchLine() + "', expected 'L true 1'");
                }
                gapChecked = true;
                if (Kind::HELD_STOP == kind)
                {
                    // the one order PENDING_TRIGGER (7), and the first record the journal carries for its trigger: the
                    // ME's answer to attempt 1, before the fill
                    for (const std::string &l : d.lines)
                    {
                        std::istringstream in(l);
                        std::string type;
                        std::int64_t order = 0, user = 0, market = 0, status = 0;
                        if (in >> type >> order >> user >> market >> status && "O" == type && 7 == status)
                        {
                            heldStop = 0 == heldStop ? order : -1;
                        }
                    }
                    const auto fill = std::find_if(story.trades.begin(), story.trades.end(),
                        [&](const StoryTrade &t) { return t.takerOrder == heldStop || t.makerOrder == heldStop; });
                    const auto answer = std::find_if(story.answers.begin(), story.answers.end(),
                        [&](const StoryAnswer &a) { return a.order == heldStop && a.attempt > 0; });
                    if (heldStop <= 0 || fill == story.trades.end() || answer == story.answers.end() || answer->seq > fill->seq)
                    {
                        return fail("the story has no single waiting stop with an answer and then a fill in the journal");
                    }
                    if (std::any_of(story.trades.begin(), story.trades.end(),
                            [&](const StoryTrade &t) { return t.seq == answer->seq - 1; }))
                    {
                        return fail("the answer shares its frame with an earlier trade: the frame would move money");
                    }
                    core.refusalSeq = answer->seq;
                }
                // the operator refills source 0's archive with the complete journal (a new recording)
                archives[0]->recordings.clear();
                active[0] = &archives[0]->record();
                for (const auto &rec : journal)
                {
                    archives[0]->append(*active[0], rec);
                }
            }
            if (sawGap && !adminOpened && v.cursor >= target && v.halt == BridgeHalt::NONE)
            {
                core.commit();
                core.deliver(now, true);
                (void)serve.adminOpen(); // the gate stays SUSPENDED (BRIDGE_HALT) until a human opens it
                adminOpened = true;
            }
        }
        if ((Kind::CORE_ONLY == kind && v.halt == BridgeHalt::CORE_REFUSED) ||
            (Kind::HELD_STOP == kind && v.halt == BridgeHalt::CORE_BEHIND))
        {
            break;
        }
        if (nextRound == story.rounds.size() && v.cursor == ready.n && v.last == ready.n && v.staged == 0 &&
            v.halt == BridgeHalt::NONE)
        {
            core.commit();
            core.deliver(now, true);
            break;
        }
    }
    core.commit();
    const std::string result = serve.finish();
    const ct_oracle::ServeClient::Dump dump = serve.dump();
    const BridgeView v = bridge->domain->view();
    std::printf("oracle seed %llu class %d: lag %d, sources %zu, N %lld, core cursor %s, frames %d, queries %d, FeedHalts %d, "
                "elections %d (lost frames %d), syncs %llu, halt %s, latch '%s', sha %s\n",
        (unsigned long long)seed, static_cast<int>(kind), core.lag, sources, (long long)ready.n,
        ct_oracle::jsonField(result, "lastAppliedJournalSeq").c_str(), core.frames, core.queries, core.feedHalts,
        out.elections, out.lostFrames, (unsigned long long)bridge->domain->syncs(), bridgeHaltName(v.halt), dump.latchLine().c_str(),
        ct_oracle::jsonField(result, "snapshotSha256") == ready.cleanSha ? "== clean" : "!= clean");
    if (Kind::CORE_ONLY == kind)
    {
        if (v.halt != BridgeHalt::CORE_REFUSED)
        {
            return coreFail(std::string("expected CORE_REFUSED, halt ") + bridgeHaltName(v.halt) + " cursor " +
                std::to_string(v.cursor));
        }
        if (core.watchOffers > bridge->settings.stormFences * static_cast<int>(sources))
        {
            return coreFail("the refused seq was offered " + std::to_string(core.watchOffers) + " times");
        }
        if (ct_oracle::jsonField(result, "lastAppliedJournalSeq") != std::to_string(target - 1))
        {
            return coreFail("the core cursor is " + ct_oracle::jsonField(result, "lastAppliedJournalSeq") + ", expected " +
                std::to_string(target - 1));
        }
        if (dump.latchLine() != "L true 3")
        {
            return coreFail("the latch line is '" + dump.latchLine() + "', expected 'L true 3' (SOURCE_SCHEMA)");
        }
        return out;
    }
    if (holed && !gapChecked)
    {
        return coreFail("no GAP halt at the hole " + std::to_string(target));
    }
    if (Kind::HELD_STOP == kind)
    {
        if (v.halt != BridgeHalt::CORE_BEHIND)
        {
            return coreFail(std::string("expected CORE_BEHIND at the answer to the held stop, halt ") + bridgeHaltName(v.halt));
        }
        if (ct_oracle::jsonField(result, "lastAppliedJournalSeq") != std::to_string(core.refusalSeq - 1) ||
            dump.latchLine() != "L true 6")
        {
            return coreFail("cursor " + ct_oracle::jsonField(result, "lastAppliedJournalSeq") + " latch '" + dump.latchLine() +
                "', expected " + std::to_string(core.refusalSeq - 1) + " and 'L true 6' (CORE_BEHIND)");
        }
        if (core.beforeRefusal.empty() || core.beforeRefusal != core.afterRefusal || core.afterRefusal != moneyLines(dump))
        {
            return coreFail("the refused answer changed a balance, a hold, an order or the feed position");
        }
        const std::string order = "O " + std::to_string(heldStop) + " ", hold = "H " + std::to_string(heldStop) + " ";
        std::string orderLine, holdLine;
        for (const std::string &l : dump.lines)
        {
            orderLine = l.rfind(order, 0) == 0 ? l : orderLine;
            holdLine = l.rfind(hold, 0) == 0 ? l : holdLine;
        }
        std::istringstream in(orderLine);
        std::string type;
        std::int64_t id = 0, user = 0, market = 0, status = 0, price = 0, quantity = 0, filled = 0;
        in >> type >> id >> user >> market >> status >> price >> quantity >> filled;
        if (!in || 7 != status || 0 != filled || holdLine.empty() || holdLine.substr(holdLine.rfind(' ') + 1) == "0")
        {
            return coreFail("the stop no longer waits with its hold: '" + orderLine + "' '" + holdLine + "'");
        }
        if (ct_oracle::jsonField(result, "invariantsHold") != "true")
        {
            return coreFail("invariantsHold is " + ct_oracle::jsonField(result, "invariantsHold"));
        }
        std::printf("  held stop %s, its answer %lld refused: '%s' '%s'\n", std::to_string(heldStop).c_str(),
            (long long)core.refusalSeq, orderLine.c_str(), holdLine.c_str());
        fs::remove_all(dir);
        return out;
    }
    if (ct_oracle::jsonField(result, "lastAppliedJournalSeq") != std::to_string(ready.n))
    {
        return coreFail("lastAppliedJournalSeq " + ct_oracle::jsonField(result, "lastAppliedJournalSeq") + " of " + std::to_string(ready.n) +
            " (halt " + bridgeHaltName(v.halt) + ", state " + stateName(v.state) + ", last " + std::to_string(v.last) + ")");
    }
    if (Kind::CLEAN == kind && ct_oracle::jsonField(result, "snapshotSha256") != ready.cleanSha)
    {
        return coreFail("snapshotSha256 " + ct_oracle::jsonField(result, "snapshotSha256") + " differs from the clean run's " + ready.cleanSha);
    }
    if (dump.latchLine() != "L false 0")
    {
        return coreFail("the latch line is '" + dump.latchLine() + "', expected 'L false 0'");
    }
    if (ct_oracle::jsonField(result, "invariantsHold") != "true")
    {
        return coreFail("invariantsHold is " + ct_oracle::jsonField(result, "invariantsHold"));
    }
    core.countChecks(bridge->metrics);
    out.checks = core.checksCommitted;
    if (ct_oracle::duplicateCount(result) != core.checksCommitted)
    {
        return coreFail("feedDuplicateCount " + std::to_string(ct_oracle::duplicateCount(result)) + ", checks of the record at the cursor " +
            std::to_string(core.checksCommitted) + " (N = 1: every other re-offer follows a fence)");
    }
    if (ct_oracle::jsonField(result, "feedDuplicateMismatchCount") != "0")
    {
        return coreFail("feedDuplicateMismatchCount " + ct_oracle::jsonField(result, "feedDuplicateMismatchCount"));
    }
    if (!core.failure.empty())
    {
        return fail(core.failure);
    }
    if (Kind::HOLE == kind)
    {
        if (const std::string e = judgeReopened(serve, story, ready, dir, target, targetRound); !e.empty())
        {
            return coreFail(e);
        }
    }
    fs::remove_all(dir);
    return out;
}

std::string workDir()
{
    namespace fs = std::filesystem;
    const fs::path d = fs::temp_directory_path() / "ct-bridge-oracle";
    fs::create_directories(d);
    return d.string();
}

int runs(const char *env, int dflt)
{
    const char *v = std::getenv(env);
    return v ? std::atoi(v) : dflt;
}

void wr64(ct_oracle::Bytes &b, std::size_t at, std::int64_t v)
{
    std::memcpy(b.data() + at, &v, sizeof(v));
}

// Every journal record begins with journalSeq, meEpoch and egressSeq behind its header.
constexpr std::size_t AT_SEQ = 8, AT_EPOCH = 16, AT_EGRESS = 24, AT_CONFIG_VERSION = 32;

// The match engine's record of an added market, as the engine wrote it, at another place in the journal. The core refuses
// one whose configVersion is not above the last one it saw (0), and an operator may skip it.
ct_oracle::Bytes marketRecord(std::int64_t seq, std::int64_t epoch, std::uint32_t configVersion)
{
    ct_oracle::Bytes b = ct_bridge_codec_test::readFile(std::string(CT_MEJOURNAL_FIXTURE_DIR) + "/java-market.bin");
    wr64(b, AT_SEQ, seq);
    wr64(b, AT_EPOCH, epoch);
    wr64(b, AT_EGRESS, (std::int64_t(1) << 40) + seq);
    std::memcpy(b.data() + AT_CONFIG_VERSION, &configVersion, sizeof(configVersion));
    return b;
}

ct_oracle::Bytes skipFrame(std::int64_t correlationId, std::int64_t seq)
{
    ct_oracle::Bytes b(256);
    money::FeedLatchClear m;
    m.wrapAndApplyHeader(reinterpret_cast<char *>(b.data()), 0, b.size())
        .correlationId(correlationId)
        .haltReason(money::FeedHaltReason::SOURCE_SCHEMA)
        .journalSeq(seq);
    b.resize(money::MessageHeader::encodedLength() + m.encodedLength());
    return b;
}

std::uint64_t base()
{
    const char *v = std::getenv("CT_ORACLE_SEED");
    return v ? std::strtoull(v, nullptr, 0) : 0x0ac1eULL;
}

}

TEST_CASE("RealCoreOracleTest.theRealCoreEndsInTheCleanStateAcrossRestartsElectionsAndPartialHoles")
{
    const int n = runs("CT_ORACLE_RUNS", 10);
    int failures = 0, restarts = 0, elections = 0, holes = 0, rejournals = 0, lostFrames = 0;
    std::int64_t checks = 0;
    std::string first;
    for (int i = 0; i < n; ++i)
    {
        const Outcome o = scenario(base() + static_cast<std::uint64_t>(i), Kind::CLEAN, workDir());
        restarts += o.restarts;
        elections += o.elections;
        lostFrames += o.lostFrames;
        holes += o.holes;
        checks += o.checks;
        rejournals += o.rejournals;
        if (!o.failure.empty() && failures++ == 0)
        {
            first = o.failure;
        }
    }
    MESSAGE("E3 oracle (clean): " << n << " stories, restarts " << restarts << ", elections " << elections
            << " (lost frames " << lostFrames << "), partial holes " << holes << ", re-journals " << rejournals
            << ", checks at the cursor " << checks);
    INFO(first);
    CHECK(failures == 0);
    CHECK(checks > 0);
    CHECK(lostFrames > 0); // non-vacuity: an election dropped an uncommitted frame, so a missing fence would show
}

TEST_CASE("RealCoreOracleTest.aHoleOnEverySourceHaltsGapAtTheCleanPrefixAndRecoversAfterTheFill")
{
    const int n = std::max(1, runs("CT_ORACLE_RUNS", 10) / 3);
    int failures = 0, candidates = 0, heldOut = 0;
    std::string first;
    for (int i = 0; i < n; ++i)
    {
        const Outcome o = scenario(base() + 1000 + static_cast<std::uint64_t>(i), Kind::HOLE, workDir());
        candidates += o.candidates;
        heldOut += o.heldOut;
        if (!o.failure.empty() && failures++ == 0)
        {
            first = o.failure;
        }
    }
    MESSAGE("E3 oracle (hole on every source): " << n << " stories, " << candidates << " records a hole may be at, left out "
            << heldOut << " (a stop held past its trigger tick)");
    INFO(first);
    CHECK(failures == 0);
}

TEST_CASE("RealCoreOracleTest.aStopHeldPastItsTriggerTickKeepsWaitingAndItsJournaledAnswerProvesTheCoreIsOlder")
{
    // story 45062: the hole at 48 (round 4) follows the round's only trade; the stop's trigger tick opens round 5
    const Outcome o = scenario(45062, Kind::HELD_STOP, workDir(), 48);
    INFO(o.failure);
    CHECK(o.failure.empty());
}

TEST_CASE("RealCoreOracleTest.aCoreOnlyRangeRecordEndsInCoreRefusedWithoutAReofferLoop")
{
    const int n = std::max(1, runs("CT_ORACLE_RUNS", 10) / 3);
    int failures = 0;
    std::string first;
    for (int i = 0; i < n; ++i)
    {
        const Outcome o = scenario(base() + 2000 + static_cast<std::uint64_t>(i), Kind::CORE_ONLY, workDir());
        if (!o.failure.empty() && failures++ == 0)
        {
            first = o.failure;
        }
    }
    MESSAGE("E3 oracle (core-only range record): " << n << " stories");
    INFO(first);
    CHECK(failures == 0);
}

TEST_CASE("RealCoreOracleTest.aCoreWithoutARecordToCompareIsNotFedUntilItNamesOneAgain")
{
    // Operators skipped 65,536 records in a row: the core has a cursor and knows no record at or below it.
    namespace fs = std::filesystem;
    constexpr std::int64_t SKIPS = 65'536, BEHIND = 20;
    constexpr int WALK = 30'000; // steps: the bridge reads 1 to 8 records in each, from the first of over 65,557 on
    const std::string dir = workDir() + "/story-skipped", java = CT_JAVA, jar = CT_FEED_HARNESS_JAR;
    fs::remove_all(dir);
    REQUIRE(run("'" + java + "' -jar '" + jar + "' story 7 8 '" + dir + "' 2> '" + dir + ".story.log'") == "");
    const Story story = readStory(dir);
    ct_oracle::ServeClient serve(java, jar, dir + ".serve.log");
    const ct_oracle::Ready ready = serve.boot(dir);
    std::vector<std::unique_ptr<SimArchive>> archives;
    archives.push_back(std::make_unique<SimArchive>());
    SimRecording &journal = archives[0]->record();
    std::mt19937_64 rng(7);
    TimePoint now{};
    long iteration = 0;
    const auto steps = [&](Bridge &b, OracleCore &core, int n, const std::function<bool()> &until) {
        for (int i = 0; i < n; ++i)
        {
            now += 10ms;
            core.iteration = ++iteration;
            core.commit();
            core.deliver(now);
            b.step(now, rng);
            if (until())
            {
                return true;
            }
        }
        return false;
    };
    std::int64_t cursor = 0;
    const std::int64_t epoch = rd64(story.rounds[0].front().data() + AT_EPOCH);
    {
        OracleCore core(serve, ready.bridgeSession, rng);
        Bridge first(archives, core, ready.identity);
        first.start(now);
        (void)serve.round(0);
        for (const ct_oracle::Bytes &r : story.rounds[0])
        {
            archives[0]->append(journal, r);
        }
        REQUIRE(steps(first, core, 3'000, [&] { return first.domain->view().cursor == ready.barriers[0]; }));
        first.stop(now);
    }
    BridgeCodec codec;
    const auto toCore = [&](const ct_oracle::Bytes &record) {
        std::uint8_t frame[512];
        const std::size_t n = codec.encodeRecord(record.data(), record.size(), frame, sizeof(frame), MONEY_WIRE_LOWEST);
        REQUIRE(n > 0);
        (void)serve.frame(ready.bridgeSession, frame, n);
    };
    cursor = ready.barriers[0];
    for (std::int64_t i = 0; i < SKIPS; ++i)
    {
        const ct_oracle::Bytes refused = marketRecord(++cursor, epoch, 0);
        archives[0]->append(journal, refused);
        toCore(refused);
        const ct_oracle::Bytes skip = skipFrame(cursor, cursor);
        (void)serve.frame(ADMIN_SESSION, skip.data(), skip.size());
    }
    for (std::int64_t i = 1; i <= BEHIND; ++i)
    {
        archives[0]->append(journal, marketRecord(cursor + i, epoch, static_cast<std::uint32_t>(1'000 + i)));
    }
    OracleCore core(serve, ready.bridgeSession, rng);
    Bridge bridge(archives, core, ready.identity);
    bridge.start(now);
    const bool halted = steps(bridge, core, 3'000, [&] { return bridge.domain->view().halt == BridgeHalt::CORE_COMPARES_NOTHING; });
    CHECK(halted);
    CHECK(bridge.domain->view().cursor == cursor); // the core's own: every record was skipped
    const int queries = core.queries;
    (void)steps(bridge, core, WALK, [] { return false; });
    const bool nothingOffered = 0 == core.frames && 0 == core.feedHalts;
    CHECK(nothingOffered);
    CHECK(core.queries > queries + 5); // it goes on asking
    CHECK(serve.dump().latchLine() == "L false 0"); // the market is not closed

    // another bridge, that had compared before the first skip, books the next record: the core names one again
    toCore(marketRecord(cursor + 1, epoch, 1'001));
    CHECK(steps(bridge, core, WALK, [&] { return bridge.domain->view().cursor == cursor + BEHIND; }));
    CHECK(bridge.domain->view().halt == BridgeHalt::NONE);
    core.commit();
    const std::string result = serve.finish();
    CHECK(ct_oracle::jsonField(result, "lastAppliedJournalSeq") == std::to_string(cursor + BEHIND));
    CHECK(ct_oracle::jsonField(result, "feedDuplicateMismatchCount") == "0");
    CHECK(core.checksCommitted == 1); // it compared before it went on (the result has no duplicate count for an added market)
    CHECK(ct_oracle::jsonField(result, "invariantsHold") == "true");
    CHECK(core.failure == "");
    MESSAGE("no record to compare: cursor " << cursor << ", queries " << core.queries << ", checks " << core.checksCommitted);
    fs::remove_all(dir);
}

TEST_CASE("RealCoreOracleTest.aSlowBridgeThatComparesAgainAndAgainNeverDisturbsTheFastOne")
{
    // The fast one feeds a round of 20,000 records. The slow one hears the core late and loses its session again and again:
    // each time it compares anew, and the cursor has moved on whenever it is ready. Its archive holds the core's records,
    // or others from the first tenth of the round on.
    namespace fs = std::filesystem;
    for (bool otherHistory : { false, true })
    {
        CAPTURE(otherHistory);
        const std::string dir = workDir() + "/story-two-lanes", java = CT_JAVA, jar = CT_FEED_HARNESS_JAR;
        fs::remove_all(dir);
        REQUIRE(run("'" + java + "' -jar '" + jar + "' story 11 8 '" + dir + "' --long-round 20000 2> '" + dir + ".story.log'") == "");
        const Story story = readStory(dir);
        ct_oracle::ServeClient serve(java, jar, dir + ".serve.log");
        const ct_oracle::Ready ready = serve.boot(dir);
        std::vector<std::unique_ptr<SimArchive>> archives[2];
        for (auto &a : archives)
        {
            a.push_back(std::make_unique<SimArchive>());
            (void)a[0]->record();
        }
        const std::int64_t end = ready.barriers[1], half = ready.barriers[0] + (end - ready.barriers[0]) / 2,
                           otherFrom = ready.barriers[0] + (end - ready.barriers[0]) / 10;
        std::int64_t appended = 0;
        const auto append = [&](std::size_t round) {
            (void)serve.round(static_cast<std::uint32_t>(round));
            for (ct_oracle::Bytes r : story.rounds[round])
            {
                ++appended;
                archives[0][0]->append(archives[0][0]->recordings.front(), r);
                if (otherHistory && appended > otherFrom)
                {
                    wr64(r, AT_EGRESS, rd64(r.data() + AT_EGRESS) + 1);
                }
                archives[1][0]->append(archives[1][0]->recordings.front(), r);
            }
        };
        std::mt19937_64 rng(11);
        OracleCore fastCore(serve, ready.bridgeSession, rng), slowCore(serve, ready.bridgeSession + 1'000, rng);
        slowCore.lag = 7;
        (void)serve.openBridge(slowCore.session, ready.identity + 1);
        Bridge fast(archives[0], fastCore, ready.identity), slow(archives[1], slowCore, ready.identity + 1);
        TimePoint now{};
        long iteration = 0;
        std::uint64_t slowForwarded = 0, slowChecks = 0, slowSyncs = 0;
        bool fastRuns = true;
        long nextLoss = 30; // the iteration in which the slow one loses its session; after a loss, the next is due 30 after its check
        const auto steps = [&](int n, const std::function<bool()> &until) {
            for (int i = 0; i < n && !until(); ++i)
            {
                now += 10ms;
                ++iteration;
                for (OracleCore *core : { &fastCore, &slowCore })
                {
                    core->iteration = iteration;
                    core->commit();
                    core->deliver(now);
                }
                for (int k = 0; fastRuns && k < 2; ++k)
                {
                    fast.step(now, rng);
                }
                slow.step(now, rng);
                const std::uint64_t checks = BridgeMetrics::get(slow.metrics.cursorEntryChecks);
                if (nextLoss < 0 && checks > slowChecks)
                {
                    nextLoss = iteration + 30;
                }
                if (fastRuns && iteration == nextLoss && slow.domain->view().halt == BridgeHalt::NONE)
                {
                    slowChecks = checks;
                    nextLoss = -1;
                    slowCore.inflight.clear();
                    slowCore.egress.clear();
                    slow.domain->onSessionDown(now);
                    slow.domain->onSessionUp(now);
                }
            }
            return until();
        };
        fast.start(now);
        slow.start(now);
        append(0);
        REQUIRE(steps(3'000, [&] { return fast.domain->view().cursor >= ready.barriers[0]; }));
        append(1);
        const std::uint64_t fastSyncs = fast.domain->syncs();
        const TimePoint from = now;
        const std::int64_t handOver = otherHistory ? end : half;
        const bool fed = steps(60'000, [&] { return fast.domain->view().last >= handOver; });
        // the slow one reads half as fast: it may reach its first other record only now
        CHECK((!otherHistory || steps(60'000, [&] { return slow.domain->view().halt == BridgeHalt::SOURCE_SCHEMA; })));
        const auto took = std::chrono::duration_cast<std::chrono::milliseconds>(now - from).count();
        for (const auto &c : slow.metrics.forwardedRecords)
        {
            slowForwarded += BridgeMetrics::get(c);
        }
        slowChecks = BridgeMetrics::get(slow.metrics.cursorEntryChecks);
        slowSyncs = slow.domain->syncs();
        const std::uint64_t resyncs = fast.domain->syncs() - fastSyncs;
        CHECK(fed);
        MESSAGE("other history " << otherHistory << ": " << handOver << " records in " << took << " ms, new syncs of the fast one "
                << resyncs << ", halts " << fast.metrics.fenceCount(FenceTrigger::REPORT_DIFFERS) << "; the slow one: syncs " << slowSyncs
                << ", checks " << slowChecks << ", forwarded " << slowForwarded << ", halt " << std::string(bridgeHaltName(slow.domain->view().halt)));
        CHECK(slowChecks >= 3);
        CHECK(fast.domain->view().halt == BridgeHalt::NONE);
        CHECK(0 == fastCore.feedHalts);
        if (!otherHistory)
        {
            CHECK(0 == resyncs);      // nothing of the slow one's ever stops the fast one
            CHECK(slowForwarded > 0); // and it has its turn beside it: it agrees, and forwards
            fastRuns = false;         // the fast one dies: the slow one takes over
            fast.stop(now);
            fastCore.inflight.clear();
            CHECK(steps(60'000, [&] { return slow.domain->view().cursor == end; }));
        }
        else
        {
            CHECK(slow.domain->view().halt == BridgeHalt::SOURCE_SCHEMA);
        }
        CHECK(steps(3'000, [&] { return slowCore.inflight.empty() && fastCore.inflight.empty(); }));
        const std::string result = serve.finish();
        const std::string differing = ct_oracle::jsonField(result, "feedDuplicateMismatchCount");
        CHECK(ct_oracle::jsonField(result, "lastAppliedJournalSeq") == std::to_string(end));
        CHECK(ct_oracle::jsonField(result, "invariantsHold") == "true");
        CAPTURE(differing);
        CHECK((otherHistory ? std::stoll(differing) > 0 : differing == "0"));
        // one new sync of the fast one for each time the count rose, and no more
        CHECK(resyncs <= static_cast<std::uint64_t>(std::stoll(differing)));
        CHECK(fastCore.failure == "");
        CHECK(slowCore.failure == "");
        fs::remove_all(dir);
    }
}
