// BridgeDomainPropertyTest: seeded random scenarios driven through REAL FollowPolicy +
// FollowerLoop + ResumeMemo over SimArchive sources, with the REAL BridgeDomain as the owner (replacing stub
// owner) and the stub core of BridgeTestSupport.h, which models the real core's outcomes:
// SettleRejected FEED_GAP for every frame after a refusal and FEED_UNBOUND while unbound, decode poison that latches
// with NO SettleRejected, a 62 applied entry by entry stopping at the first refusal, FeedHalt per D3a, a v1/v2 phase
// that drops 68 and 66 and reports 0/0/NONE, and egress lost on a leader change.
//
// The scenario generator: 1-3 sources; re-journal step-backs; per-source holes; a whole-box hole; the crash shape (a
// memo read sees a hole a memo-free read does not); padding; refused frames on a subset (also a superseded corrupt
// copy before good data); a foreign-epoch prefix recording on a subset; a dead node at its head; recordings stopped
// and succeeded mid-run; elections losing the uncommitted tail; one stub-core-refused seq (poisoned copies on a
// subset, or a core-only rule on every copy); back-pressure bursts; the ring forced small in 10 % of the runs; a
// v1/v2 phase before the core switches to 3.
//
// Asserted per run (13.10 a-j): (a) per sync the offered seqs are C + 1, C + 2, ... dense and ascending (staged
// ones included); (b) every entry the stub core receives is cursor + 1, a duplicate, or follows a loss the bridge
// had not yet been told about; (c) every halt matches the memo-free ground truth at e (no source delivers e; GAP
// only with every source holed or behind; EPOCH_MISMATCH only with every source foreign; SOURCE_SCHEMA only with a
// bad or foreign source); (d) liveness: with a clean source and no core refusal the run completes, cursor == N, no
// halt; (e) staging is dropped only at fences and session losses; (f) the ring never exceeds its capacity; (g) with
// every source behind, at most one failover per behindRescan; (h) non-vacuity counters over the seeds; (i) a
// stub-core refusal ends in CORE_REFUSED unless a source carries a copy the core accepts, the refused seq offered at
// most stormFences x sources times; (j) a v1/v2 phase never ends in a halt and the run binds after the switch.
#include "doctest/doctest.h"

#include "BridgeTestSupport.h"

#include <algorithm>
#include <deque>
#include <cstdio>
#include <cstdlib>
#include <limits>
#include <random>
#include <sstream>

using cluster_tools::domain::MONEY_WIRE_LOWEST;

using namespace ct_bridge_test;

namespace {

constexpr std::int64_t FOREIGN = 9;
constexpr std::int64_t LOST = 7; // added to the egress position (a multiple of 64) of a record that never happened

struct Run
{
    std::int64_t from;
    std::int64_t to;
    std::int64_t epoch = EPOCH;
};

struct Scenario
{
    std::int64_t n = 0;
    std::size_t sources = 0;
    std::int64_t wholeBoxHole = 0;
    std::vector<std::vector<Run>> runs;
    std::vector<std::int64_t> badSeq;
    std::vector<int> badFirstCopy;
    std::vector<std::vector<std::int64_t>> pads;
    std::vector<int> deferredRun;
    std::vector<int> stopAt;
    std::vector<int> successorDelay;
    std::vector<std::uint16_t> templates; // per seq (index 0 unused)
    std::int64_t poisonSeq = 0;           // 0 = none
    std::vector<int> poisoned;            // per source: its copy of poisonSeq is poisoned
    std::int64_t coreRefuseSeq = 0;       // a core-only rule refuses every copy of this seq
    bool elections = false;
    bool smallRing = false;
    double retryProbability = 0;
    int v2Until = -1;                     // iteration the core switches to 3 (-1: v3 from the start)
    bool foreignPrefix = false;
    bool slow = false;
    int lag = 1;             // egress reaches the domain 1..8 duty iterations after the commit
    std::int64_t foreignTail = 0; // the ME was re-genesised without the wipe: epoch 9 records from this seq on, on every source
    bool postHaltEvents = false;  // An operator fill, a second lane past e, a core re-genesis after a halt
    std::int64_t startCursor = 0; // the core starts bound at this cursor (0: unbound)           // some source holds an old-epoch recording at its chain head (core bound at 1)

    std::string describe() const
    {
        std::ostringstream o;
        o << "n=" << n << " hole=" << wholeBoxHole << " poison=" << poisonSeq << " coreRefuse=" << coreRefuseSeq
          << " elections=" << elections << " smallRing=" << smallRing << " retry=" << retryProbability
          << " v2Until=" << v2Until << " slow=" << slow << " startCursor=" << startCursor << " lag=" << lag
          << " foreignTail=" << foreignTail << " postHalt=" << postHaltEvents;
        for (std::size_t s = 0; s < sources; ++s)
        {
            o << " | src" << s << (badSeq[s] ? " bad=" + std::to_string(badSeq[s]) : "")
              << (poisoned[s] ? " poisoned" : "") << ":";
            for (const auto &r : runs[s])
            {
                o << " [" << r.from << "," << r.to << (r.epoch != EPOCH ? "@9" : "") << "]";
            }
            if (deferredRun[s] >= 0)
            {
                o << " deferred#" << deferredRun[s] << "@" << stopAt[s] << "+" << successorDelay[s];
            }
        }
        return o.str();
    }
};

// The archive of an engine that was updated half way: version 2 up to n / 2, version 3 from there on.
std::uint16_t versionAt(const Scenario &sc, std::int64_t seq)
{
    return seq <= sc.n / 2 ? 2 : 3;
}

Bytes journalRecord(const Scenario &sc, std::int64_t seq, std::int64_t epoch)
{
    const std::uint16_t t = sc.templates[static_cast<std::size_t>(seq)];
    Bytes b = TEMPLATE_RELEASE == t ? makeRelease(seq, epoch, static_cast<std::uint16_t>(seq % 3), 22, versionAt(sc, seq))
                                    : makeFrame(t, seq, epoch, 64 * seq, versionAt(sc, seq));
    putLe64(b, FRAME_OFFSET_EGRESS_SEQ, 64 * seq);
    return b;
}

Scenario generate(std::mt19937_64 &rng)
{
    auto pick = [&](std::int64_t lo, std::int64_t hi) {
        return lo >= hi ? lo : std::uniform_int_distribution<std::int64_t>(lo, hi)(rng);
    };
    auto coin = [&](double p) { return std::uniform_real_distribution<double>(0, 1)(rng) < p; };
    Scenario sc;
    sc.n = pick(8, 60);
    sc.sources = static_cast<std::size_t>(pick(1, 3));
    sc.wholeBoxHole = coin(0.12) ? pick(2, sc.n - 1) : 0;
    sc.runs.resize(sc.sources);
    sc.badSeq.assign(sc.sources, 0);
    sc.badFirstCopy.assign(sc.sources, 0);
    sc.pads.resize(sc.sources);
    sc.deferredRun.assign(sc.sources, -1);
    sc.stopAt.assign(sc.sources, 0);
    sc.successorDelay.assign(sc.sources, 0);
    sc.poisoned.assign(sc.sources, 0);
    sc.templates.assign(static_cast<std::size_t>(sc.n + 1), TEMPLATE_TRADE);
    sc.templates[1] = TEMPLATE_CONFIG;
    for (std::int64_t s = 2; s <= sc.n; ++s)
    {
        const int t = static_cast<int>(pick(0, 7));
        sc.templates[static_cast<std::size_t>(s)] = t < 4 ? TEMPLATE_TRADE : static_cast<std::uint16_t>(t - 2); // 2, 3, 4, 5->6 or 4
        if (sc.templates[static_cast<std::size_t>(s)] == 5)
        {
            // a market added to the running engine: only an engine that writes version 3 has the record
            sc.templates[static_cast<std::size_t>(s)] = 3 == versionAt(sc, s) ? TEMPLATE_MARKET_ADDED : TEMPLATE_RELEASE;
        }
    }
    for (std::size_t s = 0; s < sc.sources; ++s)
    {
        auto &runs = sc.runs[s];
        if (coin(0.1))
        {
            runs.push_back({ 1, pick(1, sc.n), FOREIGN }); // an unwiped old-epoch recording at the chain head
        }
        if (!sc.wholeBoxHole && sc.n >= 16 && coin(0.3))
        {
            const std::int64_t a = pick(4, sc.n - 8);
            runs.push_back({ 1, a + 5 });
            runs.push_back({ a - 2, a });
            runs.push_back({ a + 3, sc.n }); // A memo read resumed after the short run sees a false hole
            if (1 == sc.sources && coin(0.5))
            {
                sc.startCursor = a; // the core already at a: the short run is proven by its skips at the first read
            }
        }
        else
        {
            std::int64_t from = 1;
            for (int guard = 0; guard < 10; ++guard)
            {
                const bool last = runs.size() >= 5 || coin(0.3);
                std::int64_t to = last ? sc.n : pick(from - 1, sc.n);
                if (sc.wholeBoxHole && from <= sc.wholeBoxHole && sc.wholeBoxHole <= to)
                {
                    runs.push_back({ from, sc.wholeBoxHole - 1 });
                    from = sc.wholeBoxHole + 1;
                    continue;
                }
                runs.push_back({ from, to });
                if (last && to >= sc.n)
                {
                    break;
                }
                const double r = std::uniform_real_distribution<double>(0, 1)(rng);
                if (r < 0.45)
                {
                    from = to + 1;
                }
                else if (r < 0.85)
                {
                    from = pick(std::max<std::int64_t>(1, runs.back().from), to + 1); // re-journal step back
                }
                else
                {
                    from = to + 1 + pick(1, 3); // a per-source hole across the boundary
                }
                from = std::min(from, sc.n);
                if (sc.wholeBoxHole && from == sc.wholeBoxHole)
                {
                    from = sc.wholeBoxHole + 1;
                }
            }
            if (runs.empty() || runs.back().to < sc.n)
            {
                runs.push_back({ from, sc.n });
                if (sc.wholeBoxHole && runs.back().from <= sc.wholeBoxHole && sc.wholeBoxHole <= sc.n)
                {
                    runs.back() = { sc.wholeBoxHole + 1, sc.n };
                }
            }
        }
        if (coin(0.15))
        {
            // a dead node at its head: it stops below n and never records again
            const std::int64_t deadAt = pick(1, sc.n - 1);
            std::vector<Run> cut;
            for (const Run &r : runs)
            {
                if (r.epoch != EPOCH || r.from > deadAt)
                {
                    if (r.epoch != EPOCH)
                    {
                        cut.push_back(r);
                    }
                    continue;
                }
                cut.push_back({ r.from, std::min(r.to, deadAt), r.epoch });
            }
            runs = cut;
        }
        if (coin(0.15))
        {
            sc.badSeq[s] = pick(1, sc.n);
            sc.badFirstCopy[s] = coin(0.4) ? 1 : 0;
        }
        for (int p = 0; p < 2; ++p)
        {
            if (coin(0.3))
            {
                sc.pads[s].push_back(pick(1, sc.n));
            }
        }
        if (!runs.empty())
        {
            const Run lastRun = runs.back();
            if (lastRun.epoch == EPOCH && lastRun.to - lastRun.from >= 3 && coin(0.3))
            {
                const std::int64_t mid = pick(lastRun.from + 1, lastRun.to - 1);
                const std::int64_t next = pick(std::max<std::int64_t>(lastRun.from, mid - 2), mid + 1);
                runs.back() = { lastRun.from, mid };
                runs.push_back({ next, lastRun.to });
                sc.deferredRun[s] = static_cast<int>(runs.size() - 1);
                sc.stopAt[s] = static_cast<int>(pick(10, 150));
                // recorded within 5 s of the start (holeGrace is 6 s here): a successor later than the grace is a
                // blind period bounds on purpose (the halt is then the right outcome, not a liveness defect)
                sc.successorDelay[s] = static_cast<int>(pick(0, 100));
            }
        }
    }
    if (coin(0.1))
    {
        sc.poisonSeq = pick(2, sc.n);
        bool any = false;
        for (std::size_t s = 0; s < sc.sources; ++s)
        {
            sc.poisoned[s] = coin(0.6) ? 1 : 0;
            any = any || sc.poisoned[s];
        }
        if (!any)
        {
            sc.poisoned[0] = 1;
        }
    }
    else if (coin(0.04))
    {
        sc.coreRefuseSeq = pick(2, sc.n);
    }
    sc.elections = 0 == sc.poisonSeq && 0 == sc.coreRefuseSeq && (coin(0.4) || 0 != sc.startCursor);
    sc.smallRing = coin(0.1);
    sc.slow = coin(0.3); // a small poll budget and frequent reports: the read and the cursor interleave (proofs)
    sc.retryProbability = coin(0.3) ? 0.05 : 0.0;
    sc.v2Until = coin(0.1) ? static_cast<int>(pick(100, 1500)) : -1;
    sc.lag = static_cast<int>(pick(1, 8));
    sc.postHaltEvents = coin(0.6);
    if (0 == sc.poisonSeq && 0 == sc.coreRefuseSeq && sc.n >= 6 && coin(0.08))
    {
        // the ME was re-genesised and its old archives kept: own-epoch records first, then epoch 9 from a seq on
        sc.foreignTail = pick(2, sc.n);
    }
    if (0 != sc.startCursor)
    {
        sc.v2Until = -1;
        sc.slow = true;
    }
    for (const auto &runs : sc.runs)
    {
        for (const Run &r : runs)
        {
            if (r.epoch != EPOCH)
            {
                // 15b.3: an unbound sync that meets a stale FRESH of another epoch at seq 1 latches the core
                // SOURCE_UNBOUND (the genesis runbook wipes the archives); the foreign-prefix shape is the bound case
                sc.foreignPrefix = true;
                sc.v2Until = -1;
            }
        }
    }
    return sc;
}

Bytes recordFor(const Scenario &sc, std::size_t source, std::int64_t seq, std::int64_t epoch)
{
    Bytes b = journalRecord(sc, seq, epoch);
    if (seq == sc.poisonSeq && sc.poisoned[source] && epoch == EPOCH)
    {
        b.back() = FLAG_POISON;
    }
    return b;
}

void buildRun(const Scenario &sc, std::size_t s, SimArchive &archive, std::size_t i)
{
    const auto &runs = sc.runs[s];
    SimRecording &rec = archive.record();
    std::size_t badRun = runs.size();
    for (std::size_t j = 0; j < runs.size(); ++j)
    {
        if (runs[j].epoch == EPOCH && runs[j].from <= sc.badSeq[s] && sc.badSeq[s] <= runs[j].to &&
            sc.badSeq[s] != sc.wholeBoxHole)
        {
            badRun = j;
            if (sc.badFirstCopy[s])
            {
                break;
            }
        }
    }
    // What a later recording of the chain writes anew has another content in this one: the log's lost tail.
    std::int64_t lostFrom = std::numeric_limits<std::int64_t>::max();
    const std::size_t built = sc.deferredRun[s] >= 0 ? static_cast<std::size_t>(sc.deferredRun[s]) : runs.size();
    for (std::size_t j = i + 1; j < built; ++j)
    {
        lostFrom = runs[j].from <= runs[j].to ? std::min(lostFrom, runs[j].from) : lostFrom;
    }
    for (std::int64_t seq = runs[i].from; seq <= runs[i].to; ++seq)
    {
        if (seq == sc.wholeBoxHole && runs[i].epoch == EPOCH)
        {
            continue;
        }
        for (std::int64_t padAt : sc.pads[s])
        {
            if (padAt == seq)
            {
                archive.pad(rec, 64);
            }
        }
        const std::int64_t epoch = sc.foreignTail && seq >= sc.foreignTail && runs[i].epoch == EPOCH ? FOREIGN : runs[i].epoch;
        Bytes frame = recordFor(sc, s, seq, epoch);
        if (seq == sc.badSeq[s] && i == badRun)
        {
            putLe16(frame, 4, 3); // a schema 3 frame
        }
        if (seq >= lostFrom)
        {
            putLe64(frame, FRAME_OFFSET_EGRESS_SEQ, 64 * seq + LOST);
        }
        archive.append(rec, frame);
    }
}

void build(const Scenario &sc, std::size_t s, SimArchive &archive)
{
    const auto &runs = sc.runs[s];
    const std::size_t upTo = sc.deferredRun[s] >= 0 ? static_cast<std::size_t>(sc.deferredRun[s]) : runs.size();
    for (std::size_t i = 0; i < upTo; ++i)
    {
        buildRun(sc, s, archive, i);
        if (i + 1 < upTo)
        {
            archive.stop(archive.recordings.back());
        }
    }
}

// Ground truth: a memo-free read of source s from last = e - 1 (as the archives are now).
enum class Truth { DELIVERS, HOLE, BAD, FOREIGN, NOTHING };
const char *truthName(Truth t)
{
    switch (t)
    {
        case Truth::DELIVERS: return "delivers";
        case Truth::HOLE: return "hole";
        case Truth::BAD: return "bad";
        case Truth::FOREIGN: return "foreign";
        case Truth::NOTHING: return "nothing";
    }
    return "?";
}

// An older recording holds a damaged record in [from, e]: the source was judged by it when the newer one was not there yet.
bool olderCopyBad(const SimArchive &archive, std::int64_t from, std::int64_t e)
{
    for (std::size_t i = 0; i + 1 < archive.recordings.size(); ++i)
    {
        for (const auto &f : archive.recordings[i].frames)
        {
            const std::int64_t seq = f.bytes.empty() ? 0 : SimArchive::le64(f.bytes, FRAME_OFFSET_JOURNAL_SEQ);
            if (seq >= from && seq <= e && !f.bytes.empty() &&
                !admitFrame(f.flags, f.bytes.data(), f.bytes.size()).accepted())
            {
                return true;
            }
        }
    }
    return false;
}

bool holdsAnotherEpoch(const SimArchive &archive, std::int64_t epoch)
{
    for (const SimRecording &rec : archive.recordings)
    {
        for (const auto &f : rec.frames)
        {
            if (!f.bytes.empty() && SimArchive::le64(f.bytes, FRAME_OFFSET_ME_EPOCH) != epoch)
            {
                return true;
            }
        }
    }
    return false;
}

// Only the newest recording that starts at or below a seq speaks for it, and none does while the writer is away, while an
// older recording runs too, or when the epochs of the recordings do not belong together. A read starts at the recording
// of the core's cursor (e - 1).
// `cursor`: what the core had reported when the read began; it starts at the recording that covers it.
Truth memoFree(const SimArchive &archive, std::int64_t e, std::int64_t epoch, bool whileTheWriterRan = false,
    std::int64_t cursor = -1, bool fromProof = false)
{
    cursor = cursor < 0 ? e - 1 : cursor;
    struct Part
    {
        const SimRecording *rec;
        std::int64_t end;
    };
    std::vector<Part> parts;
    std::int64_t end = std::numeric_limits<std::int64_t>::max(), genesis = 0;
    for (auto rec = archive.recordings.rbegin(); rec != archive.recordings.rend() && end > 1; ++rec)
    {
        std::int64_t start = 0, own = 0;
        for (const auto &f : rec->frames)
        {
            if (!f.bytes.empty())
            {
                start = SimArchive::le64(f.bytes, FRAME_OFFSET_JOURNAL_SEQ);
                own = SimArchive::le64(f.bytes, FRAME_OFFSET_ME_EPOCH);
                break;
            }
        }
        const bool newest = rec == archive.recordings.rbegin();
        if (newest && !rec->rec.active() && !whileTheWriterRan)
        {
            return Truth::NOTHING;
        }
        if (0 == start || start >= end)
        {
            continue; // an empty recording here starts where the one before it ended
        }
        if ((!newest && rec->rec.active()) || (0 != genesis && own != genesis))
        {
            return Truth::NOTHING;
        }
        genesis = own;
        parts.push_back({ &*rec, end });
        end = start;
    }
    // A foreign frame before any own-epoch frame is a stale prefix: BAD, unless a recording's name shows the own epoch
    bool ownSeen = false;
    for (const SimRecording &rec : archive.recordings)
    {
        ownSeen = ownSeen || (!rec.frames.empty() && !rec.frames.front().bytes.empty() &&
            SimArchive::le64(rec.frames.front().bytes, FRAME_OFFSET_ME_EPOCH) == epoch);
    }
    for (auto part = parts.rbegin(); part != parts.rend(); ++part)
    {
        if (part->end <= cursor)
        {
            continue; // a newer recording speaks for the cursor already
        }
        for (const auto &f : part->rec->frames)
        {
            if (f.bytes.empty())
            {
                continue;
            }
            if (SimArchive::le64(f.bytes, FRAME_OFFSET_JOURNAL_SEQ) >= part->end)
            {
                break;
            }
            const Admission a = admitFrame(f.flags, f.bytes.data(), f.bytes.size());
            if (!a.accepted() && fromProof && SimArchive::le64(f.bytes, FRAME_OFFSET_JOURNAL_SEQ) < e)
            {
                continue; // a read that starts at the record it proved does not meet it
            }
            if (!a.accepted())
            {
                return Truth::BAD;
            }
            if (0 != epoch && a.peek.meEpoch != epoch)
            {
                return ownSeen ? Truth::FOREIGN : Truth::BAD;
            }
            ownSeen = true;
            if (a.peek.journalSeq < e)
            {
                continue;
            }
            return a.peek.journalSeq == e ? Truth::DELIVERS : Truth::HOLE;
        }
    }
    return Truth::NOTHING;
}

struct Stats
{
    int runs = 0, completed = 0, reachedEnd = 0, gaps = 0, schemas = 0, epochs = 0, mixed = 0, coreRefused = 0, scoutOpens = 0, handOvers = 0;
    int verifications = 0, storms = 0, fences = 0, ringFullPauses = 0, elections = 0, v2Runs = 0, poisonRuns = 0;
    int recovered = 0, haltsWithLag = 0;
    int recoveredGap = 0, recoveredSchema = 0, recoveredEpoch = 0, recoveredRefused = 0;
    int fills = 0, lanes = 0, regeneses = 0;
    // in-place successors (FILL / RESTART / above e / SOURCE_SCHEMA valid copies) and their recoveries
    int successorFills = 0, successorRestarts = 0, successorsAbove = 0, schemaSuccessors = 0;
    int successorRecoveries = 0;
    int entryDiffers = 0; // stopped at another content at the cursor
};
Stats g_stats;

// The duty loop of with a checking core port in front of the stub.
struct Property : CorePort
{
    const Scenario &sc;
    std::mt19937_64 &rng;
    ArchiveMetrics archiveMetrics;
    std::unique_ptr<ResumeMemo> memo;
    FakeEncoder encoder;
    StubCore core;
    BridgeMetrics metrics;
    BridgeSettings settings;
    std::unique_ptr<BridgeDomain> domain;
    SimSources sources;
    TimePoint now{};
    std::string failure;

    // (a)
    std::uint64_t offerSync = ~0ULL;
    std::int64_t nextInSync = 0;
    // (b)
    std::size_t knownBoundary = 0;          // losses at offer index < this are known to the domain
    std::vector<std::size_t> losses;        // offer indices of frames that will never apply
    std::map<std::int64_t, std::size_t> queryIndex; // correlation id -> offer index of its first send
    // (i)
    int offersOfRefused = 0;
    // (g)
    TimePoint lastBehindFailover{};
    bool haveBehindFailover = false;

    Property(const Scenario &s, std::mt19937_64 &r) : sc(s), rng(r)
    {
        settings = testSettings(sc.sources);
        settings.ringCapacity = sc.smallRing ? 96 : 4096; // 96: full above 32 in flight
        settings.keyTableCapacity = 64;
        settings.reportInterval = sc.slow ? 100ms : 1'000ms;
        settings.reportIntervalHalted = 500ms;
        settings.queryResend = 50ms;
        settings.reportTimeout = 500ms;
        settings.invalidReportResend = 500ms;
        settings.feedHaltResend = 500ms;
        settings.haltRescan = 6'000ms;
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
        memo = std::make_unique<ResumeMemo>(sc.sources, &archiveMetrics);
        domain = std::make_unique<BridgeDomain>(settings, *memo, archiveMetrics, encoder, *this, metrics);
        FollowSettings fs;
        fs.backoff = 100ms;
        fs.probeInterval = 1'000ms;
        fs.neverConnectedTimeout = 1'500ms;
        fs.endpointResolveTimeout = 1'000ms;
        fs.authoritative = true;
        sources.build(sc.sources, *memo, archiveMetrics, domain.get(), fs);
        for (std::size_t s = 0; s < sc.sources; ++s)
        {
            build(sc, s, *sources.archives[s]);
        }
        core.commitImmediately = false;
        core.v3 = sc.v2Until < 0;
        if (sc.foreignPrefix || 0 != sc.startCursor)
        {
            core.bound = EPOCH;
            core.cursor = std::max<std::int64_t>(1, sc.startCursor);
        }
        if (sc.coreRefuseSeq)
        {
            core.refuseSeqs = { sc.coreRefuseSeq };
        }
        core.lossHook = [this](std::size_t index) { losses.push_back(index); };
        core.gapHook = [this](std::size_t index, std::int64_t seq) {
            // (b): an entry above cursor + 1 is legal only behind a loss the domain had not been told about when the
            // frame was offered
            bool excused = false;
            for (std::size_t l : losses)
            {
                if (l < index && l >= knownAt[index])
                {
                    excused = true;
                    break;
                }
            }
            if (!excused && failure.empty())
            {
                failure = "the core received seq " + std::to_string(seq) + " above cursor + 1 (" +
                    std::to_string(core.cursor + 1) + ") with no unknown loss before it";
            }
        };
    }

    std::vector<std::size_t> knownAt; // per offer index: knownBoundary when it was offered
    bool checkOpen = false;           // a cursor check was offered, the query behind it not yet

    cluster_tools::domain::MoneyWire wire() const noexcept override { return MONEY_WIRE_LOWEST; }
    OfferOutcome tryOffer(const std::uint8_t *frame, std::size_t length) noexcept override
    {
        if (sc.retryProbability > 0 && std::uniform_real_distribution<double>(0, 1)(rng) < sc.retryProbability)
        {
            return OfferOutcome::RETRY; // back-pressure: nothing advanced
        }
        const FakeFrame f = decodeFake(frame, length);
        knownAt.push_back(knownBoundary);
        if (T_QUERY_FEED_POSITION == f.moneyTemplate && !queryIndex.count(f.correlationId))
        {
            queryIndex[f.correlationId] = core.offered.size();
        }
        checkOpen = checkOpen && T_QUERY_FEED_POSITION != f.moneyTemplate;
        if (!f.records.empty())
        {
            // (a): per sync the offers are C + 1, C + 2, ... (staged ones included, in ring order)
            if (domain->syncs() != offerSync)
            {
                offerSync = domain->syncs();
                nextInSync = domain->syncCursor() + 1;
                checkOpen = false;
            }
            const bool check = 1 == f.records.size() && f.records.front().seq == nextInSync - 1; // the record at the cursor again
            if (checkOpen && failure.empty())
            {
                failure = "seq " + std::to_string(f.records.front().seq) + " was offered before the query behind a cursor check";
            }
            checkOpen = check;
            for (const FakeRecord &r : f.records)
            {
                if (r.seq != nextInSync && !check && failure.empty())
                {
                    failure = "sync from " + std::to_string(domain->syncCursor()) + " offered " + std::to_string(r.seq) +
                        " where " + std::to_string(nextInSync) + " was due";
                }
                nextInSync = r.seq + 1;
                if (LOST == r.egress % 64 && failure.empty())
                {
                    failure = "seq " + std::to_string(r.seq) + " was offered from the lost tail of an older recording";
                }
                if (r.seq == (sc.poisonSeq ? sc.poisonSeq : sc.coreRefuseSeq) && r.seq > core.cursor && core.v3 && 0 != core.bound)
                {
                    ++offersOfRefused; // an offer a behaviour 3, bound core judges (the v1/v2 phase drops them all)
                }
            }
        }
        if (debug)
        {
            std::printf("  offer t%u n%zu first=%lld sync=%llu cur=%lld\n", f.moneyTemplate, f.records.size(),
                f.records.empty() ? (long long)f.correlationId : (long long)f.records.front().seq,
                (unsigned long long)domain->syncs(), (long long)core.cursor);
        }
        return core.tryOffer(frame, length);
    }
    bool debug = std::getenv("CT_BRIDGE_PROPERTY_DEBUG") != nullptr;

    // What the core emitted reaches the domain sc.lag duty iterations later, in order
    std::deque<std::pair<int, CoreEgress>> egressQueue;

    void deliver(int it)
    {
        while (!core.egress.empty())
        {
            egressQueue.emplace_back(it, core.egress.front());
            core.egress.pop_front();
        }
        // committed egress reaches the domain in order; what it learns moves the known-loss boundary
        while (!egressQueue.empty() && egressQueue.front().first + sc.lag <= it)
        {
            const CoreEgress e = egressQueue.front().second;
            egressQueue.pop_front();
            switch (e.kind)
            {
                case CoreEgress::REPORT:
                {
                    auto it = queryIndex.find(e.report.correlationId);
                    if (it != queryIndex.end())
                    {
                        knownBoundary = std::max(knownBoundary, it->second);
                    }
                    domain->onReport(e.report, now);
                    break;
                }
                case CoreEgress::REJECT:
                    knownBoundary = std::max(knownBoundary, core.offered.size());
                    domain->onSettleRejected(e.reject, now);
                    break;
                case CoreEgress::ACK:
                    domain->onAdminAck(e.ack, now);
                    break;
            }
        }
    }

    // An operator refills source s with a complete journal of `epoch` (one active recording, nothing bad)
    // An in-place successor recording on source s (the ME re-journals from `from` in place: the active
    // recording stops, a new one holds from..to with valid copies); the old recordings stay in the chain
    void successor(std::size_t s, std::int64_t from, std::int64_t to, std::int64_t epoch)
    {
        SimArchive &a = *sources.archives[s];
        if (!a.recordings.empty())
        {
            a.stop(a.recordings.back());
        }
        SimRecording &r = a.record();
        for (std::int64_t seq = from; seq <= to; ++seq)
        {
            a.append(r, journalRecord(sc, seq, epoch));
        }
    }

    void fill(std::size_t s, std::int64_t epoch)
    {
        SimArchive &a = *sources.archives[s];
        a.recordings.clear();
        SimRecording &r = a.record();
        for (std::int64_t seq = 1; seq <= sc.n; ++seq)
        {
            a.append(r, journalRecord(sc, seq, epoch));
        }
    }
};

std::string runScenario(std::uint64_t seed)
{
    std::mt19937_64 rng(seed);
    const Scenario sc = generate(rng);
    Property p(sc, rng);
    auto fail = [&](const std::string &why) { return "seed " + std::to_string(seed) + ": " + why + " :: " + sc.describe(); };
    ++g_stats.runs;
    g_stats.v2Runs += sc.v2Until >= 0 ? 1 : 0;
    g_stats.poisonRuns += (sc.poisonSeq || sc.coreRefuseSeq) ? 1 : 0;

    p.sources.start(p.now, 0);
    p.domain->onSessionUp(p.now);
    int sessionUpAt = -1;
    bool haltSeen = false, haltChecked = false;
    std::vector<Truth> snapshot;
    std::int64_t snapshotE = 0;
    bool v2Halted = false;
    bool v2HaltClean = false;
    std::int64_t currentEpoch = EPOCH;  // A re-genesis moves the run to epoch 9
    int eventAt = -1;                    // The post-halt event of this halt
    int newRecordingAt = -1'000;         // when it opened a new recording, and on which source
    std::size_t newRecordingOn = 0;
    bool eventDone = false;              // at most one post-halt event per run
    BridgeHalt pendingKind = BridgeHalt::NONE;
    std::int64_t pendingE = 0;           // a halt waiting to be recovered: its kind and e
    // An in-place successor holding a valid e was recorded for the halt at successorE (in time for a re-scan)
    std::int64_t successorE = 0;
    std::vector<std::size_t> recordingsAtStart;
    for (std::size_t s = 0; s < sc.sources; ++s)
    {
        recordingsAtStart.push_back(p.sources.archives[s]->recordings.size());
    }
    std::deque<std::int64_t> coldFrom; // the cursor each of the last cold reads began with
    std::uint64_t coldSeen = 0;
    std::int64_t cursorBefore = 0;
    std::int64_t reportedFor = -1, reported = 0; // the core's cursor as the bridge knew it when it began to look for e
    bool successorRecovered = false;
    bool successorSchema = false;        // the successor carried valid copies for a SOURCE_SCHEMA halt (R0)
    int haltedSince = 12'000;
    for (int it = 0; it < 12'000; ++it)
    {
        p.now += 20ms;
        if (!p.failure.empty())
        {
            return fail(p.failure);
        }
        if (sc.v2Until >= 0 && it == sc.v2Until)
        {
            p.core.v3 = true;
        }
        // the ME writer goes away, the successor is recorded later
        for (std::size_t s = 0; s < sc.sources; ++s)
        {
            if (sc.deferredRun[s] < 0)
            {
                continue;
            }
            SimArchive &a = *p.sources.archives[s];
            if (it == sc.stopAt[s] && !a.recordings.empty())
            {
                a.stop(a.recordings.back());
            }
            if (it == sc.stopAt[s] + sc.successorDelay[s])
            {
                if (!a.recordings.empty() && a.recordings.back().rec.active())
                {
                    a.stop(a.recordings.back()); // a post-halt event opened one meanwhile: a member runs one at a time
                }
                buildRun(sc, s, a, static_cast<std::size_t>(sc.deferredRun[s]));
            }
        }
        // the core commits in order, now and then; an election loses the uncommitted tail, then the fence
        if (sc.elections && std::uniform_int_distribution<int>(0, 59)(rng) == 0)
        {
            ++g_stats.elections;
            p.core.elect();
            // egress committed but not yet delivered may be lost too
            if (std::uniform_int_distribution<int>(0, 1)(rng) == 0)
            {
                p.core.egress.clear();
                p.egressQueue.clear();
            }
            p.knownBoundary = p.core.offered.size();
            p.domain->onFence(FenceTrigger::NEW_LEADER, p.now);
            sessionUpAt = it + static_cast<int>(std::uniform_int_distribution<int>(1, 20)(rng));
        }
        if (it == sessionUpAt)
        {
            p.domain->onSessionUp(p.now); // the new term's registration was acknowledged
        }
        if (std::uniform_int_distribution<int>(0, 99)(rng) < (sc.slow ? 15 : 70))
        {
            p.core.commit(); // a slow core lets the cursor linger while the follower re-reads (the proofs)
        }
        // 1. egress
        p.deliver(it);
        const std::uint64_t droppedBefore = BridgeMetrics::get(p.metrics.stagedDropped);
        const std::uint64_t fencesBefore = p.metrics.totalFences();
        const DecisionRow waitBefore = p.domain->waiting();
        const std::uint64_t failoversBefore = BridgeMetrics::get(p.metrics.sourceFailovers);
        // 3-6. the duty iteration
        const int domainLimit = p.domain->fragmentLimit();
        // the harness may poll with a smaller budget than the domain allows (never a larger one)
        const int limit = sc.slow && domainLimit > 0 ? std::min(domainLimit, static_cast<int>(std::uniform_int_distribution<int>(1, 4)(rng)))
                                                     : domainLimit;
        const int n = p.sources.doWork(*p.domain, limit, p.now);
        p.domain->onPollDone(n, p.now);
        const ScoutCommand scout = p.domain->takeScoutCommand();
        g_stats.scoutOpens += scout.open ? 1 : 0;
        g_stats.handOvers += scout.adopt ? 1 : 0;
        (void)applyScout(scout, p.sources, p.now);
        const SourceCommand cmd = p.domain->takeSourceCommand();
        if (p.debug)
        {
            const BridgeView dv = p.domain->view();
            std::printf("it %d state %s last %lld C %lld halt %s wait %s cmd %d->%zu limit %d n %d core %lld latch %u cur %zu fo %llu park %llu v %d%d%d\n", it,
                stateName(dv.state), (long long)dv.last, (long long)dv.cursor, bridgeHaltName(dv.halt),
                decisionRowName(p.domain->waiting()), static_cast<int>(cmd.kind), cmd.index, limit, n, (long long)p.core.cursor,
                p.core.latch, p.domain->current(), (unsigned long long)BridgeMetrics::get(p.metrics.sourceFailovers),
                (unsigned long long)BridgeMetrics::get(p.metrics.sourceParks),
                static_cast<int>(p.domain->verdicts().at(0).kind), sc.sources > 1 ? static_cast<int>(p.domain->verdicts().at(1).kind) : 0,
                sc.sources > 2 ? static_cast<int>(p.domain->verdicts().at(2).kind) : 0);
            std::printf("   q %d stale %llu reg %d eq %zu pend %zu\n", p.core.queries, (unsigned long long)BridgeMetrics::get(p.metrics.reportStale), p.domain->registeredThisTerm() ? 1 : 0, p.egressQueue.size(), p.core.pending.size());
        }
        if (SourceCommandKind::SWITCH == cmd.kind)
        {
            p.sources.switchTo(cmd.index, p.now);
        }
        else if (SourceCommandKind::REATTACH == cmd.kind)
        {
            p.sources.reattach(p.now);
        }
        p.domain->tick(p.now);
        if (!p.failure.empty())
        {
            return fail(p.failure);
        }
        // (e) staging dropped only at fences and session losses
        if (BridgeMetrics::get(p.metrics.stagedDropped) != droppedBefore && p.metrics.totalFences() == fencesBefore)
        {
            return fail("staged trades dropped without a fence");
        }
        // (f) the ring never exceeds its capacity
        if (p.domain->ring().size() > p.domain->ring().capacity() || p.domain->ring().dropped() > 0)
        {
            return fail("the in-flight ring overflowed");
        }
        // (g) with every source behind at most one failover per behindRescan
        if (DecisionRow::ALL_BEHIND == waitBefore && BridgeMetrics::get(p.metrics.sourceFailovers) > failoversBefore)
        {
            if (p.haveBehindFailover && p.now - p.lastBehindFailover < p.settings.behindRescan - 100ms)
            {
                return fail("two all-behind failovers within one behindRescan");
            }
            p.haveBehindFailover = true;
            p.lastBehindFailover = p.now;
        }
        // (c) snapshot the memo-free truth when the decision is taken (the confirming report follows)
        const DecisionRow w = p.domain->waiting();
        const bool deciding = DecisionRow::GAP == w || DecisionRow::EPOCH == w || DecisionRow::SCHEMA == w;
        if (deciding && snapshot.empty())
        {
            snapshotE = p.domain->view().expected;
            for (std::size_t s = 0; s < sc.sources; ++s)
            {
                snapshot.push_back(memoFree(*p.sources.archives[s], snapshotE, p.domain->view().syncEpoch));
            }
        }
        const BridgeView v = p.domain->view();
        if (const std::uint64_t cold = p.archiveMetrics.resumes(ResumeKind::COLD); cold != coldSeen)
        {
            coldSeen = cold;
            coldFrom.push_back(cursorBefore);
            if (coldFrom.size() > sc.sources)
            {
                coldFrom.pop_front(); // one read per source is what a verdict can come from
            }
        }
        cursorBefore = v.cursor;
        if (v.expected != reportedFor)
        {
            reportedFor = v.expected;
            reported = v.cursor; // records behind it are on their way: a cold read now starts at this one's recording
        }
        const bool haltedNow = (State::HALTED == v.state || State::HALTING == v.state) && BridgeHalt::NONE != v.halt;
        if (haltedNow && sc.v2Until >= 0 && it < sc.v2Until && !v2Halted)
        {
            // Whether the journal was clean is judged when the v1/v2 halt happens, not at the end of the run (a
            // post-halt fill can add seq 1 later)
            v2Halted = true;
            v2HaltClean = false;
            for (std::size_t s = 0; s < sc.sources && !v2HaltClean; ++s)
            {
                if (sc.poisonSeq && sc.poisoned[s])
                {
                    continue;
                }
                bool all = true;
                for (std::int64_t e = 1; e <= sc.n && all; ++e)
                {
                    all = Truth::DELIVERS == memoFree(*p.sources.archives[s], e, currentEpoch);
                }
                v2HaltClean = all;
            }
        }
        if (haltedNow && !haltChecked && BridgeHalt::CORE_REFUSED != v.halt)
        {
            haltChecked = true;
            haltSeen = true;
            const std::int64_t e = p.domain->halt().e;
            if (snapshot.empty() || snapshotE != e)
            {
                snapshot.clear();
                for (std::size_t s = 0; s < sc.sources; ++s)
                {
                    snapshot.push_back(memoFree(*p.sources.archives[s], e, p.domain->halt().syncEpoch));
                }
            }
            // The core has another record at its cursor than the journal: the refused copy of one source here, whose good
            // copy came from another one. Which one is true is an operator's question, and the feed stays.
            if (HaltDetail::CURSOR_ENTRY_DIFFERS == v.haltDetail)
            {
                if (0 == sc.poisonSeq || e != sc.poisonSeq + 1)
                {
                    return fail("the record at the cursor " + std::to_string(e - 1) + " was judged different and is not");
                }
                ++g_stats.entryDiffers;
                return {};
            }
            bool anyBadOrForeign = false, allForeign = true, anyHole = false;
            std::string truths;
            for (std::size_t s = 0; s < sc.sources; ++s)
            {
                const Truth t = snapshot[s];
                truths += std::string(" src") + std::to_string(s) + "=" + truthName(t);
                const auto badFrom = [&](std::int64_t cursor) {
                    return Truth::BAD == memoFree(*p.sources.archives[s], e, p.domain->halt().syncEpoch, true, cursor); // its writer may have stopped since
                };
                const bool badFromReported = BridgeHalt::SOURCE_SCHEMA == v.halt && ((reportedFor == e && badFrom(reported)) ||
                    std::any_of(coldFrom.begin(), coldFrom.end(), badFrom) ||
                    olderCopyBad(*p.sources.archives[s], p.sources.archives[s]->recordings.size() > recordingsAtStart[s] ? 1 : e, e));
                // the copy the core refuses is no copy that could have gone on
                const bool refusedCopy = e == sc.poisonSeq && sc.poisoned[s];
                if (Truth::DELIVERS == t && s == newRecordingOn && it - newRecordingAt < 100)
                {
                    return {}; // judged just before its member opened a new recording: the halt was on its way, a re-scan finds it
                }
                if (Truth::DELIVERS == t && !badFromReported && !refusedCopy)
                {
                    return fail(std::string("halt ") + bridgeHaltName(v.halt) + " at " + std::to_string(e) +
                        " although a memo-free read delivers it:" + truths);
                }
                // a source may have been judged before its writer went away
                const bool holedFromProof = BridgeHalt::GAP == v.halt && Truth::BAD == t &&
                    Truth::HOLE == memoFree(*p.sources.archives[s], e, p.domain->halt().syncEpoch, false, -1, true);
                anyBadOrForeign = anyBadOrForeign || badFromReported || (Truth::BAD == t && !holedFromProof) ||
                    Truth::FOREIGN == t ||
                    (BridgeHalt::SOURCE_SCHEMA == v.halt &&
                        Truth::BAD == memoFree(*p.sources.archives[s], e, p.domain->halt().syncEpoch, true));
                allForeign = allForeign && (Truth::FOREIGN == t || (Truth::NOTHING == t &&
                    holdsAnotherEpoch(*p.sources.archives[s], p.domain->halt().syncEpoch))); // judged before it changed
                anyHole = anyHole || Truth::HOLE == t;
            }
            for (std::size_t s = 0; s < sc.sources; ++s)
            {
                truths += std::string(" src") + std::to_string(s) + "=" + truthName(snapshot[s]);
            }
            if (BridgeHalt::GAP == v.halt && anyBadOrForeign)
            {
                return fail("GAP at " + std::to_string(e) + " with a bad or foreign source:" + truths);
            }
            if (BridgeHalt::EPOCH_MISMATCH == v.halt && !allForeign)
            {
                return fail("EPOCH_MISMATCH at " + std::to_string(e) + " without every source foreign:" + truths);
            }
            if (BridgeHalt::SOURCE_SCHEMA == v.halt && !anyBadOrForeign)
            {
                return fail("SOURCE_SCHEMA at " + std::to_string(e) + " without a bad or foreign source:" + truths);
            }
            if (BridgeHalt::GAP == v.halt)
            {
                ++g_stats.gaps;
            }
            else if (BridgeHalt::EPOCH_MISMATCH == v.halt)
            {
                ++g_stats.epochs;
            }
            else
            {
                ++(anyHole ? g_stats.mixed : g_stats.schemas);
            }
        }
        if (!haltedNow)
        {
            if (haltChecked)
            {
                ++g_stats.recovered;
            }
            haltChecked = false;
            if (!deciding)
            {
                snapshot.clear();
            }
        }
        // Halts are recovered from: count each kind once the core passed its e with the halt gone
        haltedSince = haltedNow ? std::min(haltedSince, it) : 12'000;
        if (haltedNow && BridgeHalt::NONE == pendingKind)
        {
            pendingKind = v.halt;
            pendingE = p.domain->halt().e;
            ++g_stats.haltsWithLag; // every run has an egress lag >= 1
            if (sc.postHaltEvents && !eventDone)
            {
                eventAt = it + static_cast<int>(std::uniform_int_distribution<int>(50, 400)(rng));
            }
        }
        if (BridgeHalt::NONE != pendingKind && !haltedNow && BridgeHalt::NONE == v.halt && p.core.cursor >= pendingE)
        {
            if (0 != successorE && pendingE == successorE)
            {
                successorRecovered = true;
            }
            switch (pendingKind)
            {
                case BridgeHalt::GAP: ++g_stats.recoveredGap; break;
                case BridgeHalt::SOURCE_SCHEMA: ++g_stats.recoveredSchema; break;
                case BridgeHalt::EPOCH_MISMATCH: ++g_stats.recoveredEpoch; break;
                case BridgeHalt::CORE_REFUSED: ++g_stats.recoveredRefused; break;
                case BridgeHalt::CORE_COMPARES_NOTHING:
                case BridgeHalt::CORE_BEHIND: break; // never raised by these scenarios: only the core sets it
                case BridgeHalt::NONE: break;
            }
            pendingKind = BridgeHalt::NONE;
        }
        if (it == eventAt && !eventDone && haltedNow)
        {
            eventDone = true;
            const std::int64_t e = p.domain->halt().e;
            if (BridgeHalt::EPOCH_MISMATCH == v.halt)
            {
                // the operator runs the dual genesis: the archives are wiped, the ME journals epoch 9 from seq 1, the
                // core is re-genesised to it (unbound, genesisId 9)
                ++g_stats.regeneses;
                currentEpoch = FOREIGN;
                for (std::size_t s = 0; s < sc.sources; ++s)
                {
                    p.fill(s, FOREIGN);
                }
                p.core.bound = 0;
                p.core.cursor = 0;
                p.core.latch = 0;
                p.core.latchSkip = 0;
                p.core.consumePosition = 0;
                p.core.digests.clear();
                p.core.genesisId = FOREIGN;
            }
            else if ((BridgeHalt::GAP == v.halt || BridgeHalt::SOURCE_SCHEMA == v.halt) &&
                std::uniform_int_distribution<int>(0, 2)(rng) == 0)
            {
                // The writer goes on in a new recording (the old ones stay): only e so far, e .. n, or above e
                // (e + k .. n: the halt stays, seen = the min), or for SOURCE_SCHEMA valid copies from e on
                const std::size_t s = std::uniform_int_distribution<std::size_t>(0, sc.sources - 1)(rng);
                const int kind = BridgeHalt::SOURCE_SCHEMA == v.halt ? 1 : std::uniform_int_distribution<int>(0, 2)(rng);
                newRecordingAt = it;
                newRecordingOn = s;
                const bool inTime = it < 12'000 - 3'000 - 600; // a re-scan (60 s = 3000 iterations) still comes
                const bool foreignBefore = sc.foreignTail && sc.foreignTail <= sc.n;
                if (0 == kind)
                {
                    ++g_stats.successorFills;
                    p.successor(s, e, e, currentEpoch);
                }
                else if (1 == kind)
                {
                    ++(BridgeHalt::SOURCE_SCHEMA == v.halt ? g_stats.schemaSuccessors : g_stats.successorRestarts);
                    p.successor(s, e, sc.n, currentEpoch);
                }
                else
                {
                    ++g_stats.successorsAbove;
                    p.successor(s, std::min<std::int64_t>(sc.n, e + 1 + std::uniform_int_distribution<int>(0, 3)(rng)), sc.n,
                        currentEpoch);
                }
                // elections fence a re-scan every ~1.2 s here (a fence does not restart the 6 s cadence): the read
                // may never finish, so those runs check safety only
                if (kind != 2 && inTime && !foreignBefore && currentEpoch == EPOCH && !sc.poisonSeq && !sc.coreRefuseSeq &&
                    !sc.elections && Truth::DELIVERS == memoFree(*p.sources.archives[s], e, currentEpoch))
                {
                    successorE = e; // the halt at e must be recovered (the re-scan reads the new recording)
                    successorSchema = BridgeHalt::SOURCE_SCHEMA == v.halt;
                }
            }
            else if (BridgeHalt::GAP == v.halt && std::uniform_int_distribution<int>(0, 1)(rng) == 0)
            {
                ++g_stats.fills; // an operator refills one node's archive with the missing records
                p.fill(std::uniform_int_distribution<std::size_t>(0, sc.sources - 1)(rng), currentEpoch);
            }
            else
            {
                // a second lane delivered e (and, for GAP, up to seen - 1): the core's cursor moves past the halt
                ++g_stats.lanes;
                const std::int64_t to = BridgeHalt::GAP == v.halt ? std::max(e, p.domain->halt().seen - 1) : e;
                if (p.core.cursor < to && 0 != p.core.bound)
                {
                    p.core.cursor = to;
                    p.core.consumePosition = std::max(p.core.consumePosition, 64 * to);
                    p.core.reachClear();
                }
            }
        }
        if (p.core.cursor == sc.n && v.last == sc.n && v.staged == 0 && !haltedNow && v.halt == BridgeHalt::NONE)
        {
            break;
        }
    }
    if (std::getenv("CT_BRIDGE_PROPERTY_SUMMARY"))
    {
        std::printf("seed %llu sources %zu verifications %llu halt %s cursor %lld/%lld :: %s\n", (unsigned long long)seed,
            sc.sources, (unsigned long long)BridgeMetrics::get(p.metrics.holeVerifications),
            bridgeHaltName(p.domain->view().halt), (long long)p.core.cursor, (long long)sc.n, sc.describe().c_str());
    }
    g_stats.verifications += static_cast<int>(BridgeMetrics::get(p.metrics.holeVerifications));
    g_stats.fences += static_cast<int>(p.metrics.totalFences());
    g_stats.ringFullPauses += static_cast<int>(BridgeMetrics::get(p.metrics.ringFullPauses));
    g_stats.storms += static_cast<int>(BridgeMetrics::get(p.metrics.stormRotations) + BridgeMetrics::get(p.metrics.coreRefused));
    const BridgeView v = p.domain->view();
    g_stats.reachedEnd += p.core.cursor == sc.n && BridgeHalt::NONE == v.halt;
    // which sources carry every seq memo-free (and no poisoned copy)?
    bool cleanSource = false;
    for (std::size_t s = 0; s < sc.sources && !cleanSource; ++s)
    {
        if (sc.poisonSeq && sc.poisoned[s])
        {
            continue;
        }
        bool all = true;
        for (std::int64_t e = 1; e <= sc.n && all; ++e)
        {
            all = Truth::DELIVERS == memoFree(*p.sources.archives[s], e, currentEpoch);
        }
        cleanSource = all;
    }
    // (j) a v1/v2 phase never ends in a halt (the halt (c) checks against the journal itself is the only exception:
    // a journal without seq 1 halts GAP at 1 whatever the core's behaviour), and the run binds once the core switches
    if (v2Halted && v2HaltClean)
    {
        return fail("a halt during the core's behaviour 1/2 phase");
    }
    // (i) a stub-core refusal: CORE_REFUSED unless a source carries an accepted copy, bounded re-offers
    if (sc.poisonSeq || sc.coreRefuseSeq)
    {
        const int bound = p.settings.stormFences * static_cast<int>(sc.sources);
        if (p.offersOfRefused > bound + 1)
        {
            return fail("the refused seq was offered " + std::to_string(p.offersOfRefused) + " times (bound " +
                std::to_string(bound) + ")");
        }
        if (BridgeHalt::CORE_REFUSED == v.halt)
        {
            ++g_stats.coreRefused;
            bool acceptedCopy = false;
            for (std::size_t s = 0; s < sc.sources; ++s)
            {
                if (sc.coreRefuseSeq == 0 && !sc.poisoned[s] &&
                    Truth::DELIVERS == memoFree(*p.sources.archives[s], sc.poisonSeq, EPOCH))
                {
                    acceptedCopy = true;
                }
            }
            // 9.6 as amended 2026-10-31: a source that never offered C' + 1 stays untried and is re-tried on
            // the haltRescan cadence, so an accepted copy that exists at the end of the run must have been offered
            if (acceptedCopy && p.domain->halt().e == sc.poisonSeq)
            {
                return fail("CORE_REFUSED although a source carries an accepted copy of the refused seq");
            }
            return {};
        }
    }
    // (d): an in-place successor holding a valid e recovers the halt at e by the re-scan (R0 / R1)
    if (0 != successorE)
    {
        if (!successorRecovered)
        {
            return fail(std::string("no recovery although a source carries every seq (") +
                (successorSchema ? "SOURCE_SCHEMA halt never recovered with valid copies present" : "GAP") +
                "; an in-place successor holds e = " + std::to_string(successorE) + "; halt " + bridgeHaltName(v.halt) +
                ", core " + std::to_string(p.core.cursor) + ")");
        }
        ++g_stats.successorRecoveries;
    }
    // (d) liveness
    const bool refusalExpected = sc.coreRefuseSeq != 0 || (sc.poisonSeq != 0 && !cleanSource);
    // An election every two seconds starts the look for another source anew each time: with a single archive that gives
    // records at all, and the bridge on another one, the run may end first.
    std::size_t giving = 0;
    for (std::size_t s = 0; s < sc.sources; ++s)
    {
        giving += Truth::NOTHING != memoFree(*p.sources.archives[s], p.core.cursor + 1, currentEpoch);
    }
    const bool starved = sc.elections && giving < 2 && sc.sources > 1 && p.core.cursor != sc.n;
    // An archive filled after the halt is found by the re-scan 60 s (3,000 iterations) later: the run may end before it.
    const bool lateHalt = haltedSince < 12'000 && haltedSince > 12'000 - 3'000 - 600;
    if (cleanSource && !refusalExpected && !starved && !lateHalt)
    {
        if (p.core.cursor != sc.n || v.halt != BridgeHalt::NONE)
        {
            return fail("a clean source exists but the core stopped at " + std::to_string(p.core.cursor) + " of " +
                std::to_string(sc.n) + " (halt " + bridgeHaltName(v.halt) + ", last " + std::to_string(v.last) +
                ", state " + stateName(v.state) + ", waiting " + decisionRowName(p.domain->waiting()) + ")");
        }
        ++g_stats.completed;
    }
    if (sc.v2Until >= 0 && cleanSource && !refusalExpected && p.core.bound != currentEpoch)
    {
        return fail("the core never bound after the switch to behaviour 3");
    }
    (void)haltSeen;
    return {};
}

}

TEST_CASE("BridgeDomainPropertyTest.everyRecordOnceInOrderOrALoudHaltAcrossRandomScenarios")
{
    int runs = 2000;
    if (const char *env = std::getenv("CT_BRIDGE_PROPERTY_RUNS"))
    {
        runs = std::atoi(env);
    }
    std::uint64_t base = 0x5eedb41dULL;
    if (const char *env = std::getenv("CT_BRIDGE_PROPERTY_SEED"))
    {
        base = std::strtoull(env, nullptr, 0);
    }
    g_stats = Stats{};
    int failures = 0;
    std::string first;
    for (int i = 0; i < runs; ++i)
    {
        const std::string result = runScenario(base + static_cast<std::uint64_t>(i));
        if (!result.empty())
        {
            if (failures++ == 0)
            {
                first = result;
            }
            if (nullptr != std::getenv("CT_BRIDGE_PROPERTY_ALL"))
            {
                std::printf("%s\n", result.c_str()); // every failing seed: the search for a new pinned one
            }
            else if (failures >= 5)
            {
                break;
            }
        }
    }
    MESSAGE("runs " << g_stats.runs << " (seed base " << base << "): completed " << g_stats.completed << ", GAP "
            << g_stats.gaps << ", SOURCE_SCHEMA " << g_stats.schemas << ", mixed " << g_stats.mixed << ", EPOCH_MISMATCH "
            << g_stats.epochs << ", CORE_REFUSED " << g_stats.coreRefused << ", recovered halts " << g_stats.recovered
            << "; scout opens " << g_stats.scoutOpens << ", hand-overs " << g_stats.handOvers << ", hole verifications " << g_stats.verifications
            << ", storm actions " << g_stats.storms << ", fences " << g_stats.fences << ", ring-full pauses "
            << g_stats.ringFullPauses << ", elections " << g_stats.elections << ", v2 runs " << g_stats.v2Runs
            << ", refusal runs " << g_stats.poisonRuns << "; halts with lag " << g_stats.haltsWithLag
            << ", recovered GAP " << g_stats.recoveredGap << ", SOURCE_SCHEMA " << g_stats.recoveredSchema
            << ", EPOCH_MISMATCH " << g_stats.recoveredEpoch << ", CORE_REFUSED " << g_stats.recoveredRefused
            << " (fills " << g_stats.fills << ", lanes " << g_stats.lanes << ", re-geneses " << g_stats.regeneses << ")"
            << "; successors: FILL " << g_stats.successorFills << ", RESTART " << g_stats.successorRestarts << ", above e "
            << g_stats.successorsAbove << ", SOURCE_SCHEMA " << g_stats.schemaSuccessors << "; successor recoveries " << g_stats.successorRecoveries
            << "; other content at the cursor " << g_stats.entryDiffers);
    INFO(first);
    CHECK(failures == 0);
    if (failures == 0 && runs >= 400)
    {
        // With an egress lag in every run, halts are still reached (BLOCKER-1 would stop them)
        CHECK(g_stats.haltsWithLag > 0);
        CHECK(g_stats.gaps > 0);
    }
    if (failures == 0 && runs >= 1000)
    {
        // (h) non-vacuous: every mechanism the property is about ran
        CHECK(g_stats.gaps > 0);
        CHECK(g_stats.schemas > 0);
        CHECK(g_stats.mixed > 0);
        CHECK(g_stats.epochs > 0);
        CHECK(g_stats.coreRefused > 0);
        CHECK(g_stats.scoutOpens > 0);
        CHECK(g_stats.handOvers > 0);
        CHECK(g_stats.verifications > 0);
        CHECK(g_stats.storms > 0);
        CHECK(g_stats.fences > 0);
        CHECK(g_stats.ringFullPauses > 0);
        CHECK(g_stats.completed > runs / 3);
        // Halts are reached with an egress lag, and recovered from
        CHECK(g_stats.haltsWithLag > 0);
        CHECK(g_stats.recoveredGap > 0);
        CHECK(g_stats.recoveredSchema > 0);
        CHECK(g_stats.recoveredEpoch > 0);
        CHECK(g_stats.recoveredRefused > 0);
        // Recoveries by a newer recording ran
        CHECK(g_stats.successorRecoveries > 0);
    }
}

TEST_CASE("BridgeDomainPropertyTest.haltsWithACleanSourceEndWithoutAnOperator")
{
    // The core was asked about the record at its cursor, the source attached again, then the answer came: it is about the
    // record that was asked for. Else the halt's own latch hides that record for good.
    g_stats = Stats{};
    std::string failure;
    for (const std::uint64_t seed : { 38237ULL, 7025945ULL, 7048975ULL })
    {
        const std::string r = runScenario(seed);
        if (!r.empty() && failure.empty())
        {
            failure = r;
        }
    }
    INFO(failure);
    CHECK(failure.empty());
    CHECK(g_stats.recoveredSchema > 0);
}

TEST_CASE("BridgeDomainPropertyTest.anAttachFromBeforeTheCursorWasKnownStartsAgainAtTheCursor")
{
    // The core stands at 23 and 24 is missing. A record far below, in an older recording, is damaged: nobody needs it.
    g_stats = Stats{};
    const std::string r = runScenario(7036477ULL);
    INFO(r);
    CHECK(r.empty());
    CHECK(g_stats.schemas + g_stats.mixed == 0);
    CHECK(g_stats.gaps > 0);
}

TEST_CASE("BridgeDomainPropertyTest.nothingOvertakesTheQuestionAboutTheCursor")
{
    // The core is asked about one source's record at the cursor while the other source, which agreed, has the next one.
    const std::string r = runScenario(7049833ULL);
    INFO(r);
    CHECK(r.empty());
}

TEST_CASE("BridgeDomainPropertyTest.laggingSourceSeedsNeverHaltWhileASourceHasTheRecord")
{
    // 31441, 100001135, 556400, 8676632: a BEHIND source got the missing record in a successor recording during the hole
    // grace, nobody looked again, and the decision halted over a source that had it. The scout looks again at a source
    // that was behind. 1592637391: the followed source lags and another one is bad at e.
    g_stats = Stats{};
    std::string failure;
    for (const std::uint64_t seed : { 31441ULL, 100001135ULL, 556400ULL, 8676632ULL, 1592637391ULL, 82271ULL })
    {
        const std::string r = runScenario(seed);
        if (!r.empty() && failure.empty())
        {
            failure = r;
        }
    }
    INFO(failure);
    CHECK(failure.empty());
    CHECK(g_stats.reachedEnd == 6);
}
