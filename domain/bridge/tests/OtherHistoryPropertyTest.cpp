// Two or three real bridges feed one core, and the members' journals do NOT agree: a member that lost the tail of its log
// wrote other records under the same numbers. Which of the two histories is the core's is decided by the first bridge that
// books one of those numbers. What must hold in every order of events:
//   (a) the core never books a record of one history behind a record of the other;
//   (b) once the core has seen a difference from a bridge, nothing more of that bridge is booked until the record at the
//       cursor was compared again and was the same;
//   (c) as long as one bridge can read one member with the core's history, the feed goes on;
//   (d) a bridge takes a member for another history only for a record that the core has otherwise.
// The bridges die, come back, lose their session, hear the core late, and ask for its position all the time (the report
// interval is short here), so a query is on its way when a record of the other history follows it.
#include "doctest/doctest.h"

#include "BridgeTestSupport.h"

#include <algorithm>
#include <cstdlib>
#include <random>

using namespace ct_bridge_test;

namespace {

constexpr std::uint8_t OTHER_FLAG = 0x11;

std::uint64_t digestAt(std::int64_t s, bool other)
{
    FakeRecord r;
    r.seq = s;
    r.epoch = EPOCH;
    r.egress = 64 * s;
    r.flag = other ? OTHER_FLAG : makeFrame(1 == s ? TEMPLATE_CONFIG : TEMPLATE_TRADE, s, EPOCH, 64 * s).back();
    return StubCore::digestOf(r, 1 == s ? T_ME_ENGINE_CONFIG : T_ME_JOURNAL_TRADE);
}

// One core behind several bridges: each offer carries the bridge that made it.
struct LanePort : CorePort
{
    StubCore *core = nullptr;
    std::int64_t identity = 0;

    cluster_tools::domain::MoneyWire wire() const noexcept override { return core->wire(); }
    OfferOutcome tryOffer(const std::uint8_t *frame, std::size_t length) noexcept override
    {
        core->sender = identity;
        return core->tryOffer(frame, length);
    }
};

struct Lane
{
    std::int64_t identity = 0;
    std::vector<std::size_t> nodes; // the members this bridge lists
    LanePort port;
    FakeEncoder encoder;
    BridgeMetrics metrics;
    ArchiveMetrics archiveMetrics;
    std::unique_ptr<ResumeMemo> memo;
    std::unique_ptr<BridgeDomain> domain;
    std::unique_ptr<SimSources> sources;
    std::deque<std::pair<long, CoreEgress>> egress;
    int lag = 0;
    long upAt = 0;          // the step at which it is registered again
    bool up = false;
    bool connected = false; // it has a session: what the core sends arrives
    bool suspect = false; // the core has seen a difference from it, and no equal record at the cursor since
    bool compared = false; // it was suspect in this session, and the comparison agreed since
    bool refused = false;  // the core refused a record of it because of that
    std::int64_t askedSeq = 0;  // the last record it had compared
    std::uint64_t askedDigest = 0, blamed = 0;
};

struct Stats
{
    long runs = 0, reached = 0, noSource = 0, differences = 0, blockedRecords = 0, staleQueries = 0, queryThenRecord = 0;
    long otherIsTheCores = 0, halts = 0, purged = 0, sessions = 0, elections = 0, returned = 0;
    long skipped = 0, askedBelowASkip = 0, differedBelowASkip = 0, movedUnanswered = 0;
};
Stats g_stats;

struct Run
{
    std::mt19937_64 rng;
    std::uint64_t seed;
    std::int64_t n, split;
    std::vector<bool> writesOther;                // the history a member holds in the end
    std::vector<std::int64_t> written, stopsAt;   // stopsAt: the old recording ran to here when the member lost its tail
    std::vector<bool> lost;                       // it has already come back with the other history
    std::vector<long> writesUntil;                // no record before this step
    // The core answers the first bridge's query with the split as its last record, booked by another bridge, while this
    // bridge's own record of that number is still under way. Then its member goes away, and it moves to one that has the core's.
    bool moves = false, left = false, stated = false;
    std::size_t leaves = 99;
    long leavesAfter = 0, queryHeldTo = 0, recordHeldTo = 0;
    std::size_t slow = 99; // aimed: this member writes one record at the split and waits
    bool purge = false;
    long raceAt = 0; // no member writes the record at the split before this step: bridges of both histories wait for it
    std::int64_t pause = 25; // the longest time between two records
    double skips = 0;     // how often an operator skips the next record
    double commits = 0.7; // how often the frames under way reach the log
    std::vector<std::int64_t> purgedTo;
    StubCore core;
    std::vector<std::unique_ptr<Lane>> lanes;
    long stepNo = 0;
    // Two bridges on two members that disagree, both at the split: the first books one record, and the second sends more
    // behind its own differing one. The core refuses those, and that bridge has to come back over its other member.
    bool aimed = false;
    bool alone = false; // the bridges beside a refused one have died: it has to feed the core itself again
    TimePoint now{};
    std::string failure;
    std::map<std::int64_t, bool> queryLast; // per bridge: its last offer was a query while it was blocked

    std::int64_t pick(std::int64_t lo, std::int64_t hi) { return std::uniform_int_distribution<std::int64_t>(lo, hi)(rng); }
    bool chance(double p) { return std::bernoulli_distribution(p)(rng); }

    explicit Run(std::uint64_t s) : rng(s), seed(s)
    {
        n = chance(0.5) ? pick(20, 120) : pick(200, 500);
        pause = chance(0.5) ? 25 : 2;
        split = pick(2, chance(0.5) ? n / 4 : n - 5);
        const std::size_t members = 3;
        purge = chance(0.2);
        raceAt = chance(0.4) ? pick(300, 1'000) : 0;
        commits = chance(0.5) ? 0.7 : 0.1;
        skips = chance(0.4) ? 0.004 : 0;
        aimed = chance(0.25);
        moves = !aimed && chance(0.25);
        if (aimed || moves)
        {
            purge = false;
            skips = 0;
            raceAt = pick(300, 1'000);
            n = pick(200, 500);
            split = pick(2, 40); // every member is there when the race starts
        }
        for (std::size_t i = 0; i < members; ++i)
        {
            writesOther.push_back(chance(0.5));
        }
        if (std::count(writesOther.begin(), writesOther.end(), writesOther[0]) == static_cast<long>(members))
        {
            const std::size_t i = static_cast<std::size_t>(pick(0, 2));
            writesOther[i] = !writesOther[i]; // the members disagree
        }
        for (std::size_t i = 0; i < members; ++i)
        {
            const bool before = writesOther[i] && (raceAt > 0 || chance(0.5)); // it lost its tail before any bridge came
            written.push_back(before ? split - 1 : 0);
            stopsAt.push_back(writesOther[i] ? (chance(0.7) ? pick(split, n) : split - 1) : 0);
            lost.push_back(before);
            writesUntil.push_back(0);
            purgedTo.push_back(0);
        }
        core.genesisId = EPOCH;
        const std::size_t count = chance(0.7) ? 2 : 3;
        for (std::size_t i = 0; i < count; ++i)
        {
            auto l = std::make_unique<Lane>();
            l->identity = static_cast<std::int64_t>(0xB0 + i);
            l->nodes = { 0, 1, 2 };
            std::shuffle(l->nodes.begin(), l->nodes.end(), rng);
            l->nodes.resize(static_cast<std::size_t>(pick(1, 3)));
            l->port.core = &core;
            l->port.identity = l->identity;
            l->lag = static_cast<int>(chance(0.5) ? 0 : pick(1, 12));
            l->upAt = pick(0, 30);
            lanes.push_back(std::move(l));
        }
        if (aimed)
        {
            std::size_t a = static_cast<std::size_t>(pick(0, 2)), b = a;
            while (writesOther[b] == writesOther[a])
            {
                b = (b + 1) % members;
            }
            lanes[0]->nodes = { a, b };
            lanes[1]->nodes = { b, a };
            slow = a;
        }
        if (moves)
        {
            leaves = static_cast<std::size_t>(std::find(writesOther.begin(), writesOther.end(), true) - writesOther.begin());
            const std::size_t b = static_cast<std::size_t>(std::find(writesOther.begin(), writesOther.end(), false) - writesOther.begin());
            lanes[0]->nodes = { leaves, b };
            lanes[1]->nodes = { b };
            lanes[0]->lag = static_cast<int>(pick(1, 12)); // what it hears is older than what it has sent
            leavesAfter = pick(1, 40);
        }
        for (auto &l : lanes)
        {
            start(*l);
        }
    }

    void fail(const std::string &why)
    {
        if (failure.empty())
        {
            failure = why;
        }
    }

    // A new process: nothing of the one before is left, and the core knows its session as a new one.
    void start(Lane &l)
    {
        BridgeSettings s = testSettings(l.nodes.size());
        s.identity = l.identity;
        s.correlationBase = 1'000'000 * pick(1, 1'000);
        s.reportInterval = std::chrono::milliseconds(pick(20, 400));
        s.haltRescan = std::chrono::milliseconds(pick(200, 3'000));
        s.scoutAfter = std::chrono::milliseconds(pick(100, 1'000));
        FollowSettings fs;
        fs.backoff = 100ms;
        fs.authoritative = true;
        l.sources.reset();
        l.domain.reset();
        l.memo = std::make_unique<ResumeMemo>(l.nodes.size(), &l.archiveMetrics);
        l.domain = std::make_unique<BridgeDomain>(s, *l.memo, l.archiveMetrics, l.encoder, l.port, l.metrics);
        l.sources = std::make_unique<SimSources>();
        l.sources->build(l.nodes.size(), *l.memo, l.archiveMetrics, l.domain.get(), fs);
        for (std::size_t i = 0; i < l.nodes.size(); ++i)
        {
            fill(*l.sources->archives[i], l.nodes[i]);
        }
        l.up = false;
        l.connected = false;
        l.sources->start(now, l.domain->current());
    }

    static Bytes record(std::int64_t s, bool other)
    {
        return other ? flagged(TEMPLATE_TRADE, s, EPOCH, OTHER_FLAG)
                     : makeFrame(1 == s ? TEMPLATE_CONFIG : TEMPLATE_TRADE, s, EPOCH, 64 * s);
    }

    void openOther(SimArchive &a, std::size_t node, std::int64_t from)
    {
        a.stop(a.recordings.back());
        SimRecording &r = a.record();
        r.rec.name = SimArchive::named(split, EPOCH);
        for (std::int64_t s = std::max(split, from); s <= written[node]; ++s)
        {
            a.append(r, record(s, true));
        }
    }

    // The member's journal as it is now, for a bridge that has just started.
    void fill(SimArchive &a, std::size_t node)
    {
        SimRecording &r = a.record();
        r.rec.name = SimArchive::named(1, EPOCH);
        const std::int64_t to = lost[node] ? stopsAt[node] : written[node];
        for (std::int64_t s = 1; s <= to; ++s)
        {
            a.append(r, record(s, false));
        }
        if (lost[node])
        {
            openOther(a, node, purgedTo[node]);
        }
    }

    void eachView(std::size_t node, const std::function<void(SimArchive &, Lane &)> &act)
    {
        for (auto &l : lanes)
        {
            for (std::size_t i = 0; i < l->nodes.size(); ++i)
            {
                if (l->nodes[i] == node)
                {
                    act(*l->sources->archives[i], *l);
                }
            }
        }
    }

    void write()
    {
        for (std::size_t node = 0; node < written.size(); ++node)
        {
            if (stepNo < writesUntil[node] || (stepNo < raceAt && split - 1 == written[node]))
            {
                continue;
            }
            if (writesOther[node] && !lost[node] && written[node] >= stopsAt[node])
            {
                lost[node] = true;
                written[node] = split - 1;
                if (purge && chance(0.5))
                {
                    purgedTo[node] = pick(split, n); // the first records of the new recording are gone from it already
                    ++g_stats.purged;
                }
                eachView(node, [&](SimArchive &a, Lane &) { openOther(a, node, 0); });
                writesUntil[node] = stepNo + pick(0, 200);
                continue;
            }
            const bool atSplit = split - 1 == written[node] && stepNo >= raceAt;
            if (atSplit && aimed && node != slow && written[slow] < split)
            {
                continue; // the slow member's record is first
            }
            if (atSplit && moves && node == leaves && (*std::max_element(written.begin(), written.end()) < split ||
                                                          stepNo < raceAt + leavesAfter))
            {
                continue; // the core's record is on its way first
            }
            const std::int64_t most = moves && atSplit ? 1 : !aimed || !atSplit ? pick(1, chance(0.2) ? 40 : 3) : node == slow ? 1 : pick(5, 40);
            const std::int64_t burst = std::min((stepNo < raceAt ? split - 1 : n) - written[node], most);
            for (std::int64_t k = 0; k < burst; ++k)
            {
                const std::int64_t s = ++written[node];
                if (s < purgedTo[node])
                {
                    continue;
                }
                eachView(node, [&](SimArchive &a, Lane &) { a.append(a.recordings.back(), record(s, lost[node])); });
            }
            writesUntil[node] = stepNo + (chance(0.1) ? pick(50, 400) : pick(1, pause));
            if (moves && atSplit)
            {
                writesUntil[node] = stepNo + pick(100, 200);
            }
            else if (aimed && written[node] >= split && node == slow)
            {
                writesUntil[node] = stepNo + pick(50, 200);
            }
            else if (aimed && written[node] >= split && written[node] < split + 60)
            {
                writesUntil[node] = stepNo + 1; // more is on its way before that bridge hears of its difference
            }
        }
    }

    // The record at the cursor, offered again: the bridge asks right behind it.
    bool isCheck(std::size_t index) const
    {
        const std::int64_t from = core.offered[index].sender;
        for (std::size_t i = index + 1; i < core.offered.size(); ++i)
        {
            if (core.offered[i].sender == from)
            {
                return T_QUERY_FEED_POSITION == core.offered[i].moneyTemplate;
            }
        }
        return false;
    }

    // The highest record at or below `s` that the core knows.
    std::int64_t highestKnown(std::int64_t s) const
    {
        while (s > 0 && core.skipped.count(s))
        {
            --s;
        }
        return s;
    }

    // An operator passes over the next record, or several. While the core knows no record from the split on, the next one
    // may be of either history.
    void operatorSkips()
    {
        for (std::int64_t k = pick(1, 3); k > 0 && core.cursor > 0; --k)
        {
            if (*std::max_element(written.begin(), written.end()) <= core.cursor || core.cursor + 5 >= n)
            {
                return;
            }
            core.operatorSkip();
            ++g_stats.skipped;
        }
    }

    // The core's entries as they are applied, one frame after the other.
    void commitOne()
    {
        const std::int64_t before = core.differing;
        const int refusedBefore = core.blockedRefusals;
        const std::size_t applied = core.applied.size();
        const std::size_t index = core.pending.front().first;
        const FakeFrame f = core.pending.front().second;
        const std::int64_t cursor = core.cursor;
        const bool blockedBefore = core.blocked.count(f.sender) != 0;
        core.commitFirst(1);
        Lane &l = *lanes[static_cast<std::size_t>(f.sender - 0xB0)];
        if (1 == f.records.size() && isCheck(index))
        {
            l.askedSeq = f.records.front().seq;
            l.askedDigest = StubCore::digestOf(f.records.front(), f.moneyTemplate);
        }
        for (std::size_t i = applied; i < core.applied.size(); ++i)
        {
            const std::int64_t s = core.applied[i];
            const bool other = core.digests[s] == digestAt(s, true);
            if (l.suspect)
            {
                fail("booked " + std::to_string(s) + " from a bridge the core has seen a difference from");
            }
            const std::int64_t below = highestKnown(s - 1);
            if (!purge && below >= split && other != (core.digests[below] == digestAt(below, true)))
            {
                fail("record " + std::to_string(s) + " of one history booked behind the other");
            }
        }
        l.refused = l.refused || core.blockedRefusals != refusedBefore;
        if (core.applied.size() > applied && l.compared && l.refused)
        {
            ++g_stats.returned; // the core refused it, it compared, and feeds again
            l.compared = l.refused = false;
        }
        if (core.differing != before)
        {
            l.compared = false;
            l.suspect = true;
            ++g_stats.differences;
            g_stats.differedBelowASkip += core.skipped.count(core.lastDifferingSeq + 1) ? 1 : 0;
        }
        else if (1 == f.records.size() && f.records.front().seq <= cursor && isCheck(index) &&
            0 == core.skipped.count(f.records.front().seq)) // the core compares no copy of a record that was skipped
        {
            g_stats.askedBelowASkip += core.skipped.count(f.records.front().seq + 1) ? 1 : 0;
            l.compared = l.compared || l.suspect;
            l.suspect = false; // the record at the cursor, and it was the same
        }
        if (l.suspect && blockedBefore && 0 == core.blocked.count(f.sender))
        {
            fail("the core takes records again from a bridge that has compared nothing since the difference");
        }
        if (T_QUERY_FEED_POSITION == f.moneyTemplate)
        {
            g_stats.staleQueries += blockedBefore && core.blocked.count(f.sender) ? 1 : 0;
            queryLast[f.sender] = blockedBefore;
        }
        else
        {
            g_stats.queryThenRecord += blockedBefore && queryLast[f.sender] ? 1 : 0;
            queryLast[f.sender] = false;
        }
    }

    void newSession(Lane &l)
    {
        core.blocked.erase(l.identity); // the core keeps the block with the session
        l.suspect = l.compared = l.refused = false;
        ++g_stats.sessions;
    }

    // Its process or its session ends, and it is registered again after `steps`.
    void drop(Lane &l, bool kill, long steps)
    {
        l.egress.clear();
        for (auto it = core.pending.begin(); it != core.pending.end();)
        {
            it = it->second.sender == l.identity ? core.pending.erase(it) : it + 1; // its last frames never arrived
        }
        if (kill)
        {
            start(l); // kill -9
        }
        else if (l.connected)
        {
            l.domain->onSessionDown(now);
        }
        l.up = false;
        l.connected = false;
        l.upAt = stepNo + steps;
        newSession(l);
    }

    void disturb()
    {
        bool calm = false;
        if ((aimed || moves) && (stepNo < raceAt + (moves ? 600 : 100) || std::any_of(lanes.begin(), lanes.end(), [](const auto &l) { return l->refused; })))
        {
            calm = true;
        }
        if (!calm && chance(0.004))
        {
            drop(*lanes[static_cast<std::size_t>(pick(0, static_cast<std::int64_t>(lanes.size()) - 1))], chance(0.5), pick(1, 150));
        }
        if (aimed && 0 != core.latch && 0 == stepNo % 200)
        {
            core.latch = 0; // the operator has looked at it
            core.latchSkip = 0;
        }
        if (!alone && std::any_of(lanes.begin(), lanes.end(), [](const auto &l) { return l->refused; }))
        {
            alone = true;
            for (auto &l : lanes)
            {
                if (!l->refused && chance(0.8))
                {
                    drop(*l, true, pick(1'000, 2'500));
                }
            }
        }
        if (!calm && chance(0.004))
        {
            ++g_stats.elections;
            core.elect(); // the uncommitted tail is lost
            for (auto &l : lanes)
            {
                if (l->up)
                {
                    l->domain->onFence(FenceTrigger::NEW_LEADER, now); // the session stays, and the block with it
                    l->up = false;
                    l->upAt = stepNo + pick(1, 20);
                }
            }
        }
        if (chance(skips))
        {
            operatorSkips();
        }
        if (!calm && chance(0.003))
        {
            const std::size_t node = static_cast<std::size_t>(pick(0, 2));
            const bool on = chance(0.5);
            eachView(node, [&](SimArchive &a, Lane &) {
                a.reachable = on;
                a.dropImageNow = !on;
            });
        }
    }

    // The log stands still in front of the first bridge's query until its own record is behind that, and then in front of
    // the record for a while.
    bool held()
    {
        if (!moves || core.pending.empty() || core.pending.front().second.sender != lanes[0]->identity)
        {
            return false;
        }
        const auto own = [&](const std::pair<std::size_t, FakeFrame> &p) {
            return p.second.sender == lanes[0]->identity && !p.second.records.empty() && p.second.records.back().seq >= split;
        };
        if (own(core.pending.front()))
        {
            recordHeldTo = 0 == recordHeldTo ? stepNo + pick(50, 400) : recordHeldTo;
            return stepNo < recordHeldTo;
        }
        if (T_QUERY_FEED_POSITION != core.pending.front().second.moneyTemplate || core.cursor != split || recordHeldTo > 0)
        {
            return false;
        }
        queryHeldTo = 0 == queryHeldTo ? stepNo + 60 : queryHeldTo;
        stated = std::any_of(core.pending.begin(), core.pending.end(), own);
        return !stated && stepNo < queryHeldTo;
    }

    void leave()
    {
        if (!left && recordHeldTo > 0 && chance(0.1))
        {
            g_stats.movedUnanswered += stated && stepNo < recordHeldTo ? 1 : 0;
            left = true;
            eachView(leaves, [](SimArchive &a, Lane &) {
                a.reachable = false;
                a.dropImageNow = true;
            });
        }
    }

    void step(bool quiet)
    {
        ++stepNo;
        now += 10ms;
        if (!quiet)
        {
            disturb();
            leave();
        }
        write();
        std::vector<std::size_t> order;
        for (std::size_t i = 0; i < lanes.size(); ++i)
        {
            order.push_back(i);
        }
        std::shuffle(order.begin(), order.end(), rng);
        for (const std::size_t i : order)
        {
            Lane &l = *lanes[i];
            if (!l.up && stepNo >= l.upAt)
            {
                l.up = true;
                l.connected = true;
                l.domain->onSessionUp(now);
            }
            while (!l.egress.empty() && l.egress.front().first + l.lag <= stepNo)
            {
                const CoreEgress e = l.egress.front().second;
                l.egress.pop_front();
                switch (e.kind)
                {
                    case CoreEgress::REPORT: l.domain->onReport(e.report, now); break;
                    case CoreEgress::REJECT: l.domain->onSettleRejected(e.reject, now); break;
                    case CoreEgress::ACK: l.domain->onAdminAck(e.ack, now); break;
                }
            }
            const int got = l.sources->doWork(*l.domain, l.domain->fragmentLimit(), now);
            l.domain->onPollDone(got, now);
            (void)applyScout(l.domain->takeScoutCommand(), *l.sources, now);
            const SourceCommand cmd = l.domain->takeSourceCommand();
            if (SourceCommandKind::SWITCH == cmd.kind)
            {
                l.sources->switchTo(cmd.index, now);
            }
            else if (SourceCommandKind::REATTACH == cmd.kind)
            {
                l.sources->reattach(now);
            }
            l.domain->tick(now);
            if (const std::uint64_t blamed = BridgeMetrics::get(l.metrics.cursorEntryDiffers); blamed != l.blamed)
            {
                l.blamed = blamed;
                if (const auto it = core.digests.find(l.askedSeq); it != core.digests.end() && it->second == l.askedDigest)
                {
                    fail("a bridge takes a member for another history although its record " + std::to_string(l.askedSeq) +
                        " is the core's");
                }
            }
            if (l.domain->fatal() != Fatal::NONE)
            {
                fail("a bridge gave up");
            }
            // the frames of two bridges reach the log interleaved, and some of them later
            for (bool reach = quiet || chance(commits); reach && !core.pending.empty() && (quiet || !held());)
            {
                commitOne();
                reach = quiet || chance(0.9);
            }
            while (!core.egress.empty())
            {
                const CoreEgress e = core.egress.front();
                core.egress.pop_front();
                Lane &to = *lanes[static_cast<std::size_t>(e.to - 0xB0)];
                if (to.connected)
                {
                    to.egress.emplace_back(stepNo, e);
                }
            }
        }
    }

    bool coreHasOther() const
    {
        const std::int64_t s = highestKnown(core.cursor);
        return s >= split && core.digests.at(s) == digestAt(s, true);
    }

    // Some bridge lists a member that holds the core's history.
    bool someoneCanFeed() const
    {
        for (const auto &l : lanes)
        {
            for (const std::size_t node : l->nodes)
            {
                if ((highestKnown(core.cursor) < split || writesOther[node] == coreHasOther()) && (0 == purgedTo[node] || !purge))
                {
                    return true;
                }
            }
        }
        return false;
    }

    void go()
    {
        core.commitImmediately = false;
        while (failure.empty() && stepNo < 3'000)
        {
            step(false);
        }
        for (std::size_t node = 0; node < written.size(); ++node)
        {
            eachView(node, [&](SimArchive &a, Lane &) { a.reachable = true; });
        }
        // now nothing fails any more; an operator looks at a halt of the core every half minute and clears it
        for (int i = 0; failure.empty() && i < 120'000 && core.cursor < n; ++i)
        {
            step(true);
            if (0 == i % 3'000)
            {
                core.latch = 0;
                core.latchSkip = 0;
            }
            if (i > 12'000 && !someoneCanFeed())
            {
                break;
            }
        }
        if (failure.empty() && core.cursor < n && someoneCanFeed())
        {
            std::string states;
            for (const auto &l : lanes)
            {
                states += " [" + std::to_string(l->identity) + " halt " + std::to_string(static_cast<int>(l->domain->view().halt)) +
                    " detail " + std::to_string(static_cast<int>(l->domain->view().haltDetail)) + " last " +
                    std::to_string(l->domain->view().last) + (core.blocked.count(l->identity) ? " blocked" : "") + "]";
            }
            fail("a member holds the core's history but the feed stopped at " + std::to_string(core.cursor) + " of " +
                std::to_string(n) + states);
        }
        ++g_stats.runs;
        g_stats.reached += core.cursor == n ? 1 : 0;
        g_stats.noSource += core.cursor < n ? 1 : 0;
        g_stats.otherIsTheCores += coreHasOther() ? 1 : 0;
        g_stats.blockedRecords += core.blockedRefusals;
        for (const auto &l : lanes)
        {
            g_stats.halts += BridgeMetrics::get(l->metrics.cursorEntryDiffers) > 0 ? 1 : 0;
        }
    }
};

long runs()
{
    const char *env = std::getenv("CT_BRIDGE_TWOLANE_RUNS");
    return nullptr == env ? 300 : std::atol(env);
}

}

TEST_CASE("OtherHistoryPropertyTest.noBridgeBooksAnotherHistoryBehindTheCores")
{
    const char *base = std::getenv("CT_BRIDGE_TWOLANE_SEED");
    const std::uint64_t first = nullptr == base ? 0x07e4 : std::strtoull(base, nullptr, 0);
    g_stats = Stats{};
    for (long i = 0; i < runs(); ++i)
    {
        const std::uint64_t seed = first + static_cast<std::uint64_t>(i);
        Run run(seed);
        run.go();
        CAPTURE(seed);
        CAPTURE(run.split);
        CAPTURE(run.n);
        REQUIRE_MESSAGE(run.failure.empty(), run.failure);
    }
    if (nullptr != std::getenv("CT_BRIDGE_TWOLANE_SUMMARY"))
    {
        MESSAGE("runs " << g_stats.runs << " reached " << g_stats.reached << " noSource " << g_stats.noSource << " otherIsTheCores "
                        << g_stats.otherIsTheCores << " differences " << g_stats.differences << " halts " << g_stats.halts
                        << " blockedRecords " << g_stats.blockedRecords << " staleQueries " << g_stats.staleQueries
                        << " queryThenRecord " << g_stats.queryThenRecord << " sessions " << g_stats.sessions << " elections "
                        << g_stats.elections << " purged " << g_stats.purged << " returned " << g_stats.returned << " skipped "
                        << g_stats.skipped << " askedBelowASkip " << g_stats.askedBelowASkip << " differedBelowASkip "
                        << g_stats.differedBelowASkip << " movedUnanswered " << g_stats.movedUnanswered);
    }
    if (runs() >= 300)
    {
        // the cases this test is for did happen
        CHECK(g_stats.reached > g_stats.runs / 2);
        CHECK(g_stats.noSource > 0);
        CHECK(g_stats.otherIsTheCores > 0);
        CHECK(g_stats.differences > g_stats.runs / 4);
        CHECK(g_stats.blockedRecords > 0); // refused with LANE_DIFFERS
        CHECK(g_stats.returned >= g_stats.runs / 15); // and that bridge feeds the core again after its comparison: 20 of 300
        CHECK(g_stats.skipped > g_stats.runs / 3);
        CHECK(g_stats.askedBelowASkip > 0);    // a bridge asked about the record below a skipped one
        CHECK(g_stats.differedBelowASkip > 0); // and had another one there
        CHECK(g_stats.movedUnanswered > g_stats.runs / 30); // it moved on before the core had answered for its last record
        CHECK(g_stats.staleQueries > 0);
        CHECK(g_stats.queryThenRecord > 0);
    }
}
