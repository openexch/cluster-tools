#ifndef CLUSTER_TOOLS_APP_FORWARDER_FORWARDER_AGENT_H
#define CLUSTER_TOOLS_APP_FORWARDER_FORWARDER_AGENT_H

#include <cctype>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <optional>
#include <string>

#include "cluster_tools/adapters/sbe/CoreReasons.h"
#include "cluster_tools/adapters/sbe/FeedPositionCodec.h"
#include "cluster_tools/adapters/sbe/ForwarderCodec.h"
#include "cluster_tools/client/Backoff.h"
#include "cluster_tools/client/ClusterClient.h"
#include "cluster_tools/client/CoreSessionRegistrar.h"
#include "cluster_tools/client/MarketDataStream.h"
#include "cluster_tools/domain/EngineWire.h"
#include "cluster_tools/domain/CoreNames.h"
#include "cluster_tools/domain/forwarder/AdmissionWatcher.h"
#include "cluster_tools/domain/forwarder/BookLadder.h"
#include "cluster_tools/domain/forwarder/Counters.h"
#include "cluster_tools/domain/forwarder/DispatchRules.h"
#include "cluster_tools/domain/forwarder/EpochBinder.h"
#include "cluster_tools/domain/forwarder/MatchProof.h"
#include "cluster_tools/domain/forwarder/ResyncMachine.h"
#include "cluster_tools/domain/forwarder/SendRing.h"
#include "cluster_tools/domain/forwarder/StartCheck.h"
#include "cluster_tools/domain/forwarder/TestSeams.h"
#include "cluster_tools/domain/forwarder/TickEmitter.h"

#include "cluster_tools/runtime/StorageStarvation.h"

#include "AppSeams.h"
#include "LogRing.h"
#include "Snapshot.h"
#ifdef CT_FORWARDER_TC_CAPTURE
#include <cstdlib>

#include "TcCapture.h"
#endif

// ForwarderAgent - the fwd-duty agent: one duty iteration drives both
// ClusterClients, the CoreSessionRegistrar, the resync machine, the send ring, the epoch binder, the
// admission watcher and the codec. Header-only and templated on the two clients, so the app tests run it over
// FakeTransport and production over AeronTransport. Single-threaded: only the duty thread touches it.
//
// One iteration: (1) both clients' doWork (connect steps, keepalive every 1 s, deadlines);
// (2) core poll, 256 frames, rule S first (a frame of another leadership term than the client's is dropped);
// (3) the registrar; (4) ME poll, 256 frames (heartbeats to the binder and the market data stream, 29 to the start
// check);
// on either egress a frame of another schema, a template outside the read and known-ignored lists, or a known-ignored
// one of the core whose shape is not exactly the schema's halts the agent (exit 78, F11_UNKNOWN_FRAME, naming the session,
// the term, the cluster time and the frame's ordinal): it is a cluster this binary was not built for, and a skipped
// frame could be a skipped dispatch; (5) link supervision (reconnects with an
// exponential 1-30 s backoff, terminal refusals end the agent with a StopReason); main maps the StopReason to
// the process exit code (0, 70, 75, 78); (6) the resync timers and the RequestPendingDispatch offer, then the
// questions of the proof that the ME is not older than the core (MatchProof, for every ME session and leader); (7) up to
// 64 ME offers from the ring, stopping at the first non-OK result (never retried in place); (8) the ME market data stream, at
// most 64 fragments, so that a flood of it cannot hold up an order: 22 / 25 into the market's ladder, 30 into its trade
// mark (client/MarketDataStream.h keeps ended terms and other epochs out); (9) the tick emitter for every touched
// or due market in market order (at most one MarketTick 60 per market on the core publication). (7) and (9) only while
// the ME is proved.
//
// The agent never blocks, sleeps or allocates in steady state; logs go to the LogRing (first and every
// 1000th occurrence of a repeated event).

namespace cluster_tools { namespace app { namespace forwarder {

inline constexpr int EXIT_OK = 0;
inline constexpr int EXIT_SOFTWARE = 70; // EX_SOFTWARE: process health
inline constexpr int EXIT_TEMPFAIL = 75; // EX_TEMPFAIL: an inferred refusal, restart allowed
inline constexpr int EXIT_CONFIG = 78;   // EX_CONFIG: an observed refusal or a wrong binary
// The Aeron client's driver timeout is FWD_DRIVER_TIMEOUT_MS now (the shared strict parser,
// ForwarderConfig); this constant is only the value the drills ran with and the TIMEOUT_CONSTANT RED's fallback.
// The text: the Aeron client's driver timeout: a dead media driver is a fatal conductor error after this long; T1-J asserts
// exit 70 within this + 2 s. Fixed, like every other constant. 5 s, so a starved host
// does not exit on a short driver stall.
inline constexpr std::int64_t DRIVER_TIMEOUT_MS = 5000;
// Ready is 0 while the ring's head has waited this long for a positive ME offer.
inline constexpr std::int64_t RING_HEAD_READY_AGE_NS = 30'000'000'000LL;

struct StopReason
{
    int exitCode = -1;
    char code[24] = {};
    char detail[320] = {}; // fits an F11 unknown-frame detail with every field at its widest

    bool set() const noexcept { return exitCode >= 0; }
};

struct AgentSettings
{
    std::int64_t identity = 0; // FWD_INSTANCE_ID (diagnostics only at the core)
    std::uint8_t driverMode = 0;           // DriverMode: /health driverMode, forwarder_driver_mode
    std::uint64_t driverDirReclaimed = 0;  // 1 when the embedded per-instance dir was a stale one reused at start
    std::uint8_t idleMode = static_cast<std::uint8_t>(runtime::IdleMode::BACKOFF); // FWD_IDLE_MODE: forwarder_idle_mode
    client::SessionClass coreCredentialClass = client::SessionClass::FORWARDER;
    const char *version = "dev";
    const char *build = "unknown"; // source_sha, /health.build
    std::int64_t reconnectBackoffInitialNs = 1'000'000'000LL;
    std::int64_t reconnectBackoffMaxNs = 30'000'000'000LL;
    // The newest schema versions this build reads and encodes; a test names others.
    domain::MoneyWire newestMoneyWire{ sbe_adapter::forwarder_codec::MONEY_VERSION };
    domain::OrderWire newestOrderWire{ sbe_adapter::forwarder_codec::MATCH_VERSION };
};

template<typename CoreClient, typename MeClient>
class ForwarderAgent
{
public:
    static constexpr int CORE_POLL_LIMIT = 256;
    static constexpr int ME_POLL_LIMIT = 256;
    static constexpr int DRAIN_OFFERS_PER_CYCLE = 64;
    static constexpr int MARKET_DATA_POLL_LIMIT = 64;
    static constexpr std::int64_t ME_EGRESS_READY_AGE_NS = 5'000'000'000LL;
    // Without a usable command session at the ME for this long the core session ends: the core takes a registered
    // forwarder as proof that orders reach the ME. An ME that is not proved to be as new as the core is not usable, so
    // the same clock runs for it. One clock, from the last live ME leader: the client's wait for a new
    // leader is inside it, so it must be above that wait (and so above an ME leader change, 2.1 to 2.7 s).
    static constexpr std::int64_t LEAVE_CORE_NS = 6'000'000'000LL;
    static_assert(LEAVE_CORE_NS > client::RELAY_NEW_LEADER_TIMEOUT_NS);
    static constexpr std::uint32_t CHANNELS = client::core_channel::DISPATCH | client::core_channel::CONTROL;

    using Registrar = client::CoreSessionRegistrar<CoreClient>;

    ForwarderAgent(CoreClient &core, MeClient &me, AgentSettings settings, LogRing *log = nullptr) :
        m_core(core),
        m_me(me),
        m_settings(settings),
        m_log(log),
        m_coreWire(domain::MONEY_WIRE_LOWEST, settings.newestMoneyWire),
        m_meWire(domain::ORDER_WIRE_LOWEST, settings.newestOrderWire),
        m_resync(m_ring),
        m_marketData(me, { .schemaId = sbe_adapter::forwarder_codec::MATCH_SCHEMA_ID,
            .schemaVersion = sbe_adapter::forwarder_codec::MATCH_VERSION },
            client::AfterUnreadable::RESET_LADDERS),
        m_tickSink(*this),
        m_coreBackoff(settings.reconnectBackoffInitialNs, settings.reconnectBackoffMaxNs),
        m_meBackoff(settings.reconnectBackoffInitialNs, settings.reconnectBackoffMaxNs)
    {
        if (domain::forwarder::test_seams::disabled(domain::forwarder::test_seams::Rule::AGENT_EPOCH_BEFORE_REGISTER))
        {
            constructRegistrar(0); // RED shape: registers before the ME epoch is known (sourceEpoch 0)
        }
#ifdef CT_FORWARDER_TC_CAPTURE
        // ct_forwarder_tc_capture (never published): FWD_CAPTURE_DIR is required (78 at the first
        // duty iteration when missing or unusable, before any session opens)
        if (std::string error; !m_capture.open(std::getenv("FWD_CAPTURE_DIR"), error))
        {
            stop(EXIT_CONFIG, "F_TC_CAPTURE_DIR", "%s", error.c_str());
        }
        else
        {
            this->log(LogLevel::WARN, "ct_forwarder_tc_capture TEST BUILD: every template 9 / 10 frame offered to the ME goes to %s "
                "(next %llu.bin, sidecar.txt)", m_capture.dir().c_str(), static_cast<unsigned long long>(m_capture.next()));
        }
#endif
    }

    ForwarderAgent(const ForwarderAgent &) = delete;
    ForwarderAgent &operator=(const ForwarderAgent &) = delete;

    // ---- control (duty thread)
    void requestStop() noexcept { m_stopRequested = true; }
    void requestResync() noexcept
    {
        m_resync.resyncFromZero(domain::forwarder::Trigger::T4, m_core.nanoTime());
    }
    bool stopped() const noexcept { return m_stopped; }
    const StopReason &stopReason() const noexcept { return m_stopReason; }

    // One duty iteration; the amount of work done (0 = idle).
    int doWork()
    {
        if (m_stopped)
        {
            return 0;
        }
        m_now = m_core.nanoTime();
        if (m_stopRequested || m_stopReason.set())
        {
            finish();
            return 1;
        }
        int work = m_core.doWork();
        work += m_me.doWork();
        m_now = m_core.nanoTime();
        // The client applies the ME SessionEvent OK inside doWork(); a hello right behind it in the same
        // egress batch reaches the poll below. Start the session (M2) now, so the binder is active for that poll.
        if (!domain::forwarder::test_seams::disabled(domain::forwarder::test_seams::Rule::AGENT_ME_SESSION_BEFORE_POLL))
        {
            enterMeSessionIfConnected();
        }

        work += m_core.poll([this](const client::EgressMessage &m) { onCoreMessage(m); }, CORE_POLL_LIMIT);
        // On a session that is open only to read the core's cursor nothing registers. A closed one still tells the registrar.
        if (m_registrar && (!m_core.isConnected() || mayRegister()))
        {
            work += m_registrar->doWork();
        }
        const int mePolled = m_me.poll([this](const client::EgressMessage &m) { onMeMessage(m); }, ME_POLL_LIMIT);
        if (mePolled >= ME_POLL_LIMIT)
        {
            m_counters.mePollSaturated++;
        }
        work += mePolled;

        m_now = m_core.nanoTime();
        observeLinks();
        superviseMatchAbsence();
        superviseCore();
        superviseMe();
        superviseStorage();
        checkVerdicts();
        if (m_stopReason.set())
        {
            finish();
            return work + 1;
        }

        m_resync.tick(m_now);
        // The orders go first, on both links: the resync request before the ticks on the shared core publication, the
        // ME drain before the market data is read
        const bool marketDataFirst = domain::forwarder::test_seams::disabled(domain::forwarder::test_seams::Rule::AGENT_MARKET_DATA_LAST);
        const bool ticksFirst = domain::forwarder::test_seams::disabled(domain::forwarder::test_seams::Rule::AGENT_TICK_BEFORE_REQUEST);
        if (ticksFirst)
        {
            work += stepMarketData();
            work += stepTicks(); // RED shape: ticks ahead of the 65
        }
        work += offerRequest();
        work += stepStartCheck(); // before the drain: a deep ring cannot hold it up
        work += stepMatchProof();
        if (marketDataFirst)
        {
            work += stepMarketData(); // RED shape: the orders wait for the market data
        }
        work += drainRing();
        if (m_ring.empty())
        {
            m_ringHeadSinceNs = m_now; // the next push becomes a head that has waited 0
        }
        if (!marketDataFirst && !ticksFirst)
        {
            work += stepMarketData();
        }
        if (!ticksFirst)
        {
            work += stepTicks();
        }
        return work;
    }

    // ---- state for the StatusBoard and the tests
    bool ready() const noexcept { return 0 == notReadyMask(); }
    std::uint32_t notReadyMask() const noexcept
    {
        std::uint32_t mask = 0;
        if (CoreLink::REGISTERED != m_coreLink) mask |= not_ready::CORE_NOT_REGISTERED;
        if (domain::forwarder::Mode::LIVE != m_resync.mode()) mask |= not_ready::NOT_LIVE;
        if (MeLink::BOUND != m_meLink) mask |= not_ready::ME_NOT_BOUND;
        if (!m_haveMeFrame || m_now - m_lastMeFrameNs >= ME_EGRESS_READY_AGE_NS) mask |= not_ready::ME_EGRESS_STALE;
        if (!m_resync.answeredWithin(m_now)) mask |= not_ready::NO_RECENT_ANSWER;
        if (m_ring.depth() > domain::forwarder::ResyncMachine::RESUME_RING_DEPTH) mask |= not_ready::RING_DEEP;
        if (ringHeadAgeNs() >= RING_HEAD_READY_AGE_NS) mask |= not_ready::RING_HEAD_STALE;
        if (CoreLink::REGISTERED == m_coreLink && client::ClientState::AWAIT_NEW_LEADER == m_core.state())
        {
            mask |= not_ready::CORE_NO_LEADER;
        }
        if (m_stopRequested || m_stopReason.set()) mask |= not_ready::STOPPING;
        if (m_storage[0].active() || m_storage[1].active()) mask |= not_ready::STORAGE_STARVED;
        if (MeLink::BOUND == m_meLink && !m_matchProof.maySend()) mask |= not_ready::MATCH_UNPROVED;
        return mask;
    }

    void fillSnapshot(ForwarderSnapshot &s) const
    {
        s.nowNs = m_now;
        s.identity = m_settings.identity;
        s.driverMode = m_settings.driverMode;
        s.driverDirReclaimed = m_settings.driverDirReclaimed;
        s.idleMode = m_settings.idleMode;
        s.storageStarvedSeconds = m_storageAny.starvedSeconds(m_now); // wall seconds with either publication starved
        s.meEpoch = m_binder.epoch();
        std::snprintf(s.version, sizeof(s.version), "%s", m_settings.version);
        std::snprintf(s.build, sizeof(s.build), "%s", m_settings.build);
        s.notReady = notReadyMask();
        s.ready = 0 == s.notReady;
        s.stopping = m_stopRequested || m_stopReason.set();
        s.coreLink = static_cast<std::uint8_t>(m_coreLink);
        s.meLink = static_cast<std::uint8_t>(m_meLink);
        s.registered = CoreLink::REGISTERED == m_coreLink;
        fillCluster(s.core, m_core, m_counters.connectClusterErrors[domain::forwarder::CLUSTER_CORE]);
        fillCluster(s.me, m_me, m_counters.connectClusterErrors[domain::forwarder::CLUSTER_ME]);
        if (m_registrar)
        {
            const client::RegistrarCounters &r = m_registrar->counters();
            s.registrationAccepted = r.acksAccepted;
            s.registrationDuplicate = r.acksDuplicate;
            s.registrationRejected = r.acksRejected;
            s.registrationSends = r.sends;
        }
        s.meEpochReconnects = m_counters.meEpochReconnects;
        s.startCheckOpen = m_startCheck.open();
        s.startCheckOpenAgeMs = m_startCheck.openAgeNs(m_now) / 1'000'000;
        s.matchProved = m_matchProof.maySend();
        s.matchOlder = m_matchProof.older();
        s.matchOlderAgeMs = m_matchProof.olderAgeNs(m_now) / 1'000'000;
        s.matchOlderCoreCursor = m_matchProof.cursor();
        s.matchOlderMatchHead = m_matchProof.head();
        s.matchProofs = m_matchProof.proofs();
        s.matchProofUnanswered = m_matchProof.unanswered();
        s.matchProofAnswersDropped = m_matchProof.dropped();
        s.matchProofLastUs = m_matchProof.lastProofNs() / 1'000;
        s.meEgressAgeMs = m_haveMeFrame ? (m_now - m_lastMeFrameNs) / 1'000'000 : -1;
        s.mode = static_cast<std::uint8_t>(m_resync.mode());
        s.cursor = m_resync.cursor();
        s.lastSentSeq = m_lastSentSeq;
        s.coreHead = m_resync.lastHead();
        s.lastResyncEndSeq = m_resync.lastResyncEndSeq();
        s.resyncDurationMs = m_resync.lastResyncDurationNs() / 1'000'000;
        const std::int64_t age = m_resync.lastAnswerAgeNs(m_now);
        s.headProbeAgeMs = age < 0 ? -1 : age / 1'000'000;
        s.ringDepth = m_ring.depth();
        s.ringHeadAgeMs = ringHeadAgeNs() / 1'000'000;
        s.holdSize = m_resync.holdSize();
        s.resync = m_resync.counters();
        s.counters = m_counters;
        s.logDropped = nullptr == m_log ? 0 : m_log->dropped();
        s.highestMarket = m_stitcher.highestMarket();
        for (int m = 1; m <= m_stitcher.highestMarket(); m++)
        {
            const domain::forwarder::BookLadder &l = m_stitcher.ladder(m);
            BookView &b = s.books[m - 1];
            b.state = static_cast<std::uint8_t>(l.state());
            b.version = domain::forwarder::LadderState::EMPTY == l.state() ? 0 : l.version();
            b.brokenAgeMs = l.brokenAgeNs(m_now) / 1'000'000;
            const std::int64_t snapAge = l.snapshotAgeNs(m_now);
            b.snapshotAgeMs = snapAge < 0 ? -1 : snapAge / 1'000'000;
            b.brokenNsTotal = l.brokenNsIncludingOpen(m_now);
            b.lastOfferedVersion = m_emitter.lastOffered(m).version;
            b.pendingAgeMs = m_emitter.pendingAgeNs(m, m_now) / 1'000'000;
            b.lastTradeId = m_stitcher.mark(m).tradeId();
            b.tradeMalformed = m_stitcher.counters().tradeMalformed[m - 1];
            b.tradeOld = m_stitcher.counters().tradeOld[m - 1];
            b.ladder = l.counters();
            b.tick = m_emitter.counters(m);
        }
        s.bookForeignMarket = m_stitcher.counters().foreignMarket;
        s.bookMalformedNoMarket = m_stitcher.counters().malformedNoMarket;
        const client::MarketDataStreamCounters &md = m_marketData.counters();
        s.marketData.connected = m_marketData.connected();
        s.marketData.live = m_marketData.live();
        s.marketData.silentMs = m_marketData.silentNs(m_now) / 1'000'000;
        s.marketData.frames = md.frames;
        s.marketData.staleTerm = md.staleTermDropped;
        s.marketData.foreignEpoch = md.foreignEpoch;
        s.marketData.sessionsBehind = md.sessionsBehind;
        s.marketData.reconnects = md.reconnects;
        s.marketData.renewals = md.renewals;
        s.marketData.unreadable = m_marketData.unreadable();
        s.marketData.unreadableFrames = m_marketDataUnreadable;
        s.marketData.subscriptionFailures = m_me.counters().marketDataSubscriptionFailures;
        const TicksReadiness t = ticksReadiness();
        s.ticksReady = t.ready;
        s.ticksNotReadyMarket = t.market;
        s.ticksNotReadyCondition = t.condition;
    }

    // How long the ring's head slot has waited for a positive ME offer (0 when the ring is empty).
    std::int64_t ringHeadAgeNs() const noexcept { return m_ring.empty() ? 0 : m_now - m_ringHeadSinceNs; }

    CoreLink coreLink() const noexcept { return m_coreLink; }
    MeLink meLink() const noexcept { return m_meLink; }

    // Whether a command could go to the ME now: its epoch is verified, the session has a leader (m_meLink stays BOUND
    // while it waits for a new one), and that leader is not one of an ended term. Everything that acts on a lost ME
    // command session asks here. Nothing else about the market data counts: not its silence, not its subscription, not
    // a frame that cannot be read.
    bool meCommandSessionUsable() const noexcept
    {
        return MeLink::BOUND == m_meLink && !m_marketData.sessionBehind() &&
            (client::ClientState::CONNECTED == m_me.state() ||
                domain::forwarder::test_seams::disabled(domain::forwarder::test_seams::Rule::AGENT_ME_SESSION_HAS_LEADER));
    }
    const domain::forwarder::ResyncMachine &resync() const noexcept { return m_resync; }
    const domain::forwarder::SendRing &ring() const noexcept { return m_ring; }
    const domain::forwarder::EpochBinder &epochBinder() const noexcept { return m_binder; }
    const domain::forwarder::ForwarderCounters &counters() const noexcept { return m_counters; }
    const Registrar *registrar() const noexcept { return m_registrar ? &*m_registrar : nullptr; }
    std::int64_t lastSentSeq() const noexcept { return m_lastSentSeq; }
    const domain::forwarder::StartCheck &startCheck() const noexcept { return m_startCheck; }
    const domain::forwarder::MatchProof &matchProof() const noexcept { return m_matchProof; }
    const domain::forwarder::BookStitcher &stitcher() const noexcept { return m_stitcher; }
    const domain::forwarder::TickEmitter &emitter() const noexcept { return m_emitter; }
    const client::MarketDataStream<MeClient> &marketData() const noexcept { return m_marketData; }

    // BOOK_STALE (tick readiness, never the dispatch /ready): the first market and condition that clear it.
    // EMPTY markets never set it.
    struct TicksReadiness
    {
        bool ready = true;
        std::int32_t market = 0;
        std::uint8_t condition = ticks_not_ready::NONE;
    };
    TicksReadiness ticksReadiness() const noexcept
    {
        using domain::forwarder::LadderState;
        TicksReadiness r;
        if (domain::forwarder::test_seams::disabled(domain::forwarder::test_seams::Rule::AGENT_BOOK_STALE))
        {
            return r; // RED shape: no BOOK_STALE condition, a stuck stitcher reads healthy
        }
        if (m_marketData.unreadable())
        {
            return TicksReadiness{ false, 0, ticks_not_ready::MARKET_DATA_UNREADABLE };
        }
        // Across sessions, not only while one is up: a reconnect does not make a silent stream ready again.
        if (marketKnown() && m_marketData.stale(m_now))
        {
            return TicksReadiness{ false, 0, ticks_not_ready::MARKET_DATA_SILENT_30S };
        }
        // An exchange without a market sends nothing, but its leader is connected all the same.
        if (m_haveMeSession && m_now - m_marketDataConnectedNs >= ticks_not_ready::MARKET_DATA_CONNECT_NS)
        {
            return TicksReadiness{ false, 0, ticks_not_ready::MARKET_DATA_DOWN_30S };
        }
        if (!marketKnown() &&
            !domain::forwarder::test_seams::disabled(domain::forwarder::test_seams::Rule::AGENT_NO_MARKET_IS_UNKNOWN))
        {
            return TicksReadiness{ false, 0, ticks_not_ready::NO_MARKET_NAMED };
        }
        for (int m = 1; m <= m_stitcher.highestMarket(); m++)
        {
            const domain::forwarder::BookLadder &l = m_stitcher.ladder(m);
            std::uint8_t c = ticks_not_ready::NONE;
            if (LadderState::BROKEN == l.state() && l.brokenAgeNs(m_now) >= ticks_not_ready::BROKEN_NS)
            {
                c = ticks_not_ready::BROKEN_30S;
            }
            else if (m_emitter.pendingAgeNs(m, m_now) >= ticks_not_ready::PENDING_NS)
            {
                c = ticks_not_ready::PENDING_5S;
            }
            else if (LadderState::BROKEN != l.state() && MeLink::BOUND == m_meLink && l.snapshotOverdue(m_now))
            {
                c = ticks_not_ready::SNAPSHOT_AGE_30S;
            }
            else if (LadderState::EMPTY == l.state() && !l.hasSnapshot() && snapshotMissing(m))
            {
                c = ticks_not_ready::SNAPSHOT_MISSING_30S;
            }
            if (ticks_not_ready::NONE != c)
            {
                r.ready = false;
                r.market = m;
                r.condition = c;
                return r;
            }
        }
        return r;
    }

private:
    using Dispatch = domain::forwarder::Dispatch;

    // ------------------------------------------------------------------ helpers

    template<typename Client>
    static void fillCluster(ClusterStats &out, const Client &client, std::uint64_t clusterErrors)
    {
        const client::ClientCounters &c = client.counters();
        out.clientState = static_cast<std::uint8_t>(client.state());
        out.newLeaderEvents = c.newLeaderEvents;
        out.sessionsOpened = c.sessionsOpened;
        out.sessionsClosed = c.sessionsClosed;
        out.keepAlivesSent = c.keepAlivesSent;
        out.keepAliveFailures = c.keepAliveFailures;
        out.connectClusterErrors = clusterErrors;
        out.clusterSessionId = client.clusterSessionId();
        out.leadershipTermId = client.leadershipTermId();
    }

    void log(LogLevel level, const char *format, ...) __attribute__((format(printf, 3, 4)))
    {
        if (nullptr == m_log)
        {
            return;
        }
        char text[240];
        va_list args;
        va_start(args, format);
        std::vsnprintf(text, sizeof(text), format, args);
        va_end(args);
        m_log->push(level, m_now, "%s", text);
    }

    // Storage starvation: an ingress publication refused for storage space on every attempt
    // for STORAGE_STARVED_EXIT_NS (30 s, a constant) ends the process 70: restartable and loud, never alive-not-ready
    // forever (the 2026-07-25 /dev/shm shape) and never 78 (a passing tmpfs squeeze must not stop it for good). Until
    // then /ready names storage_starved and forwarder_storage_starved_seconds_total grows.
    void superviseStorage()
    {
        const char *names[2] = { "core", "ME" };
        const bool connected[2] = { client::ClientState::CONNECTED == m_core.state(), client::ClientState::CONNECTED == m_me.state() };
        const bool onset[2] = { m_storageFeed0.update(m_core, connected[0], m_now, m_storage[0]),
            m_storageFeed1.update(m_me, connected[1], m_now, m_storage[1]) };
        if (m_storage[0].active() || m_storage[1].active())
        {
            m_storageAny.onStarved(m_now, "");
        }
        else
        {
            m_storageAny.onRelieved(m_now);
        }
        for (int c = 0; c < 2; c++)
        {
            if (onset[c])
            {
                log(LogLevel::ERROR,
                    "%s ingress publication refused: insufficient storage space in the media driver dir (exit 70 if it lasts "
                    "30 s): %s", names[c], m_storage[c].why());
            }
            if (m_storage[c].expired(m_now) && !app_seams::disabled(app_seams::Rule::STORAGE_STARVED_EXIT_OFF))
            {
                stop(EXIT_SOFTWARE, "F_STORAGE_STARVED",
                    "the %s ingress publication was refused for insufficient storage space on every attempt for %lld s "
                    "(the media driver dir's tmpfs is too small or full): %s",
                    names[c], static_cast<long long>(m_storage[c].heldNs(m_now) / 1'000'000'000LL), m_storage[c].why());
            }
        }
    }

    void stop(int exitCode, const char *code, const char *format, ...) __attribute__((format(printf, 4, 5)))
    {
        if (m_stopReason.set())
        {
            return; // the first reason wins
        }
        m_stopReason.exitCode = exitCode;
        std::snprintf(m_stopReason.code, sizeof(m_stopReason.code), "%s", code);
        va_list args;
        va_start(args, format);
        std::vsnprintf(m_stopReason.detail, sizeof(m_stopReason.detail), format, args);
        va_end(args);
        log(EXIT_SOFTWARE == exitCode ? LogLevel::CRITICAL : LogLevel::ERROR, "STOP %s exit %d: %s", code, exitCode,
            m_stopReason.detail);
    }

    // The halt for a frame this binary cannot place (F11_UNKNOWN_FRAME, exit 78). Counted under its template too.
    void haltUnknownFrame(unsigned cluster, const client::EgressMessage &m, std::uint64_t ordinal, const char *why)
    {
        std::uint16_t field[4] = {};
        if (nullptr != m.payload && m.length >= sbe_adapter::forwarder_codec::MESSAGE_HEADER_LENGTH)
        {
            std::memcpy(field, m.payload, sizeof(field)); // block, template, schema, version (little endian)
        }
        m_counters.unknown(cluster, field[1]);
        stop(EXIT_CONFIG, "F11_UNKNOWN_FRAME",
            "%s egress frame #%llu of session %lld (term %lld, cluster time %lld): %s (schema %u template %u version %u "
            "block %u, %zu bytes)",
            domain::forwarder::CLUSTER_CORE == cluster ? "core" : "ME", static_cast<unsigned long long>(ordinal),
            static_cast<long long>(m.clusterSessionId), static_cast<long long>(m.leadershipTermId),
            static_cast<long long>(m.timestamp), why, static_cast<unsigned>(field[2]), static_cast<unsigned>(field[1]),
            static_cast<unsigned>(field[3]), static_cast<unsigned>(field[0]), m.length);
    }

    void finish()
    {
        // Polite close on both sessions (one SessionCloseRequest each), then the agent is done.
        m_core.close();
        m_me.close();
        if (!m_stopReason.set())
        {
            m_stopReason.exitCode = EXIT_OK;
            std::snprintf(m_stopReason.code, sizeof(m_stopReason.code), "%s", "STOPPED");
            std::snprintf(m_stopReason.detail, sizeof(m_stopReason.detail), "%s", "stop requested");
        }
        m_stopped = true;
    }

    void constructRegistrar(std::int64_t sourceEpoch)
    {
        client::RegistrarSettings r;
        r.sessionClass = client::SessionClass::FORWARDER;
        r.credentialClass = m_settings.coreCredentialClass;
        r.channels = CHANNELS;
        r.readerKind = 0;
        r.resumable = true;
        r.identity = m_settings.identity;
        r.sourceEpoch = sourceEpoch;
        m_registrar.emplace(m_core, r);
        if (const std::string error = m_registrar->validateSettings(); !error.empty())
        {
            stop(EXIT_CONFIG, "F5_REGISTRAR", "%s", error.c_str());
        }
    }

    static bool namesProtocolVersion(const std::string &detail)
    {
        std::string lower(detail);
        for (char &ch : lower)
        {
            ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
        }
        return lower.find("version") != std::string::npos;
    }

    // C1/M1 FAILED: retry or a terminal refusal.
    template<typename Client>
    bool onConnectFailed(Client &client, unsigned cluster, const char *name)
    {
        using client::ConnectError;
        switch (client.connectError())
        {
            case ConnectError::ATTEMPTS_EXHAUSTED:
                log(LogLevel::WARN, "%s connect cycle exhausted: %s", name, client.lastDetail().c_str());
                return true;
            case ConnectError::CLUSTER_ERROR:
                if (namesProtocolVersion(client.lastDetail()) ||
                    domain::forwarder::test_seams::disabled(domain::forwarder::test_seams::Rule::AGENT_CLUSTER_ERROR_RETRY))
                {
                    stop(EXIT_CONFIG, "F6_VERSION", "%s refused the session: %s", name, client.lastDetail().c_str());
                    return false;
                }
                m_counters.connectClusterErrors[cluster]++;
                log(LogLevel::ERROR, "%s CLUSTER_ERROR (retrying, F10): %s", name, client.lastDetail().c_str());
                return true;
            default:
                stop(EXIT_CONFIG, "F6_REFUSED", "%s connect refused (%s): %s", name, client::nameOf(client.connectError()),
                    client.lastDetail().c_str());
                return false;
        }
    }

    // ------------------------------------------------------------------ 4.1 core link

    // The command session at the ME: open, its epoch verified, a live leader.
    bool matchLive() const noexcept
    {
        namespace seams = domain::forwarder::test_seams;
        return MeLink::BOUND == m_meLink && (m_me.isConnected() || seams::disabled(seams::Rule::AGENT_LEAVE_CORE_ONE_CLOCK));
    }

    // Both links as the polls of this iteration left them, before anything is offered: a proof ends with the ME leader it
    // was given for.
    void observeLinks()
    {
        m_matchProof.onCore(m_core.isConnected(), m_core.sessionEpoch(), m_core.leadershipTermId(), m_now);
        if (matchLive())
        {
            m_matchProof.onMatch({ m_me.sessionEpoch(), m_me.leadershipTermId(), m_me.counters().newLeaderEvents }, m_now);
        }
        else
        {
            m_matchProof.onMatchGone();
        }
        m_matchProof.tick(m_now);
        if (!m_matchProof.takeOlderNews())
        {
            return;
        }
        if (m_matchProof.older())
        {
            log(LogLevel::CRITICAL, "Match is older than Core: Match's journal ends at %lld, Core has already read up to %lld",
                static_cast<long long>(m_matchProof.head()), static_cast<long long>(m_matchProof.cursor()));
            log(LogLevel::CRITICAL, "Match is older than Core: no order, cancel or release goes to Match, and order entry "
                "closes. Put the newer Match disks back; trading goes on by itself");
        }
        else
        {
            log(LogLevel::INFO, "Match is no longer older than Core: its journal ends at %lld, Core has read up to %lld",
                static_cast<long long>(m_matchProof.head()), static_cast<long long>(m_matchProof.cursor()));
        }
    }

    bool mayRegister() const noexcept
    {
        namespace seams = domain::forwarder::test_seams;
        return m_matchProof.mayRegister() || seams::disabled(seams::Rule::AGENT_UNPROVED_REGISTERS);
    }

    // Counted from the moment the command session at the ME (open, its epoch verified) has no live leader (the client
    // waits for a new one, or the session was closed), or has one that is not proved to be as new as the core. What
    // arrives on it says nothing, a quiet session is a usable one. Before the first registration there is nothing to end.
    void superviseMatchAbsence()
    {
        namespace seams = domain::forwarder::test_seams;
        const bool usable = matchLive() &&
            (m_matchProof.maySend() || seams::disabled(seams::Rule::AGENT_UNPROVED_LEAVES_CORE));
        if (usable || !m_registrar)
        {
            if (m_leftCore)
            {
                log(LogLevel::INFO, "orders reach the ME again: registering at the core");
            }
            m_matchAbsent = false;
            m_leftCore = false;
            m_matchProof.onUsableAgain();
            return;
        }
        if (!m_matchAbsent)
        {
            m_matchAbsent = true;
            m_matchAbsentSinceNs = m_now;
        }
        if (m_leftCore || seams::disabled(seams::Rule::AGENT_LEAVE_CORE_WITHOUT_MATCH) ||
            (m_now - m_matchAbsentSinceNs < LEAVE_CORE_NS && !seams::disabled(seams::Rule::AGENT_LEAVE_CORE_WAITS)) ||
            !m_matchProof.mayLeaveCore(m_now))
        {
            return;
        }
        m_leftCore = true;
        m_matchProof.onLeftCore();
        log(LogLevel::WARN, "%s for %lld ms: ending the core registration until orders can reach the ME",
            !matchLive() ? "no ME session" : m_matchProof.older() ? "Match is older than Core" :
            "no proof that Match is as new as Core",
            static_cast<long long>((m_now - m_matchAbsentSinceNs) / 1'000'000));
        leaveC3();
        m_resync.onLeft();
    }

    // True while the absence of the ME, or its missing proof, decides the core link. A session the client itself has lost
    // or failed to open is left to superviseCore(), which knows the terminal refusals.
    bool stayOutOfCore(client::ClientState st)
    {
        using client::ClientState;
        if (!m_leftCore)
        {
            return false;
        }
        const bool wanted = m_matchProof.needsCoreSession();
        if (wanted && !(m_registrar->isRegistered() && !mayRegister()))
        {
            return false; // a session without a registration, to read the core's cursor
        }
        if (CoreLink::DOWN == m_coreLink)
        {
            return true;
        }
        if (ClientState::CLOSED == st || ClientState::FAILED == st || ClientState::IDLE == st)
        {
            return false;
        }
        if (m_core.tryClose())
        {
            leaveC3();
            m_resync.onLeft();
            coreDown();
            m_coreNextConnectNs = m_now; // our own close is no failure: no wait
        }
        return true;
    }

    void superviseCore()
    {
        using client::ClientState;
        const ClientState st = m_core.state();
        if (stayOutOfCore(st))
        {
            return;
        }
        switch (m_coreLink)
        {
            case CoreLink::DOWN:
                if (m_now - m_coreNextConnectNs >= 0)
                {
                    if (!m_core.connect())
                    {
                        if (ClientState::FAILED == m_core.state())
                        {
                            onConnectFailed(m_core, domain::forwarder::CLUSTER_CORE, "core");
                        }
                        return;
                    }
                    m_coreLink = CoreLink::CONNECTING;
                }
                return;
            case CoreLink::CONNECTING:
                if (ClientState::CONNECTED == st)
                {
                    m_coreLink = CoreLink::UNREGISTERED;
                    m_watcher.reset();
                    m_expectOrigin = false;
                    m_registrationLost = false;
                    log(LogLevel::INFO, "core session %lld open, term %lld", static_cast<long long>(m_core.clusterSessionId()),
                        static_cast<long long>(m_core.leadershipTermId()));
                }
                else if (ClientState::FAILED == st)
                {
                    if (onConnectFailed(m_core, domain::forwarder::CLUSTER_CORE, "core"))
                    {
                        coreDown();
                    }
                }
                return;
            case CoreLink::UNREGISTERED:
            case CoreLink::REGISTERED:
                break;
        }
        if (ClientState::CLOSED == st || ClientState::FAILED == st || ClientState::IDLE == st)
        {
            log(LogLevel::WARN, "core session closed (%s): %s", client::nameOf(m_core.closeReason()), m_core.lastDetail().c_str());
            leaveC3();
            coreDown();
            checkRegistrarRefusal();
            return;
        }
        checkRegistrarRefusal();
        if (m_stopReason.set())
        {
            return;
        }
        if (CoreLink::REGISTERED == m_coreLink)
        {
            if (m_core.leadershipTermId() != m_registeredTerm || m_core.sessionEpoch() != m_registeredSessionEpoch)
            {
                log(LogLevel::INFO, "core new leader: term %lld -> %lld, re-registering",
                    static_cast<long long>(m_registeredTerm), static_cast<long long>(m_core.leadershipTermId()));
                leaveC3(); // C3 -> C2 (same session, new term): the registrar re-registers by itself
            }
            else if (m_registrationLost)
            {
                m_counters.registrationLost++;
                log(LogLevel::WARN, "core says this session is unregistered (OrderReject naming 65 or 60): re-registering");
                leaveC3();
                if (m_registrar)
                {
                    m_registrar->requestReRegistration();
                }
            }
        }
        m_registrationLost = false;
        if (CoreLink::UNREGISTERED == m_coreLink && m_registrar && m_binder.bound() && m_registrar->isRegistered())
        {
            m_coreLink = CoreLink::REGISTERED;
            m_registeredTerm = m_core.leadershipTermId();
            m_registeredSessionEpoch = m_core.sessionEpoch();
            m_coreBackoff.reset();
            log(LogLevel::INFO, "registered (term %lld, sourceEpoch %lld): T1 head probe, then RESYNC(0)",
                static_cast<long long>(m_registeredTerm), static_cast<long long>(m_binder.epoch()));
            m_resync.onRegistered(m_now); // T1
            m_emitter.onRegistered();     // E7: every market that offered re-offers once
        }
    }

    void checkRegistrarRefusal()
    {
        if (!m_registrar || !m_registrar->isRejected() || m_stopReason.set())
        {
            return;
        }
        if (m_registrar->counters().acksRejected > 0)
        {
            stop(EXIT_CONFIG, "F7_REJECTED", "%s", m_registrar->detail().c_str());
        }
        else
        {
            stop(EXIT_TEMPFAIL, "F7B_INFERRED", "%s (closes while pending %llu)", m_registrar->detail().c_str(),
                static_cast<unsigned long long>(m_registrar->counters().closesWhilePending));
        }
    }

    void leaveC3()
    {
        if (CoreLink::REGISTERED == m_coreLink)
        {
            m_resync.onUnregistered(); // every exit from C3 is D0
        }
        if (CoreLink::REGISTERED == m_coreLink || CoreLink::UNREGISTERED == m_coreLink)
        {
            m_coreLink = CoreLink::UNREGISTERED;
        }
        m_expectOrigin = false;
    }

    void coreDown()
    {
        m_coreLink = CoreLink::DOWN;
        m_coreNextConnectNs = m_now + m_coreBackoff.next();
        m_watcher.reset();
        m_startCheck.onClosed(); // the next session's registration brings the state again
    }

    // ------------------------------------------------------------------ 4.2 ME link

    void superviseMe()
    {
        using client::ClientState;
        const ClientState st = m_me.state();
        switch (m_meLink)
        {
            case MeLink::DOWN:
                if (m_now - m_meNextConnectNs >= 0)
                {
                    if (!m_me.connect())
                    {
                        if (ClientState::FAILED == m_me.state())
                        {
                            onConnectFailed(m_me, domain::forwarder::CLUSTER_ME, "ME");
                        }
                        return;
                    }
                    m_meLink = MeLink::CONNECTING;
                }
                return;
            case MeLink::CONNECTING:
                if (ClientState::CONNECTED == st)
                {
                    enterMeSessionIfConnected();
                }
                else if (ClientState::FAILED == st)
                {
                    if (onConnectFailed(m_me, domain::forwarder::CLUSTER_ME, "ME"))
                    {
                        meDown(false);
                    }
                }
                return;
            case MeLink::UNVERIFIED:
            case MeLink::BOUND:
                break;
        }
        if (ClientState::CLOSED == st || ClientState::FAILED == st || ClientState::IDLE == st)
        {
            log(LogLevel::WARN, "ME session closed (%s): %s", client::nameOf(m_me.closeReason()), m_me.lastDetail().c_str());
            meDown(false);
            return;
        }
        // Every leader event counts, not only a new number: after a lost log tail a term number can come twice.
        if (MeLink::BOUND == m_meLink &&
            (m_me.leadershipTermId() != m_meTerm || m_me.counters().newLeaderEvents != m_meLeaderEvents))
        {
            log(LogLevel::INFO, "ME new leader: term %lld -> %lld: T2 RESYNC(0)", static_cast<long long>(m_meTerm),
                static_cast<long long>(m_me.leadershipTermId()));
            seeMeLeader();
            m_resync.resyncFromZero(domain::forwarder::Trigger::T2, m_now);
            m_startCheck.onMatchChanged();
        }
        if (MeLink::UNVERIFIED == m_meLink && domain::forwarder::EpochVerdict::RECONNECT == m_binder.tick(m_now))
        {
            m_counters.meEpochReconnects++;
            if (shouldLog(m_counters.meEpochReconnects))
            {
                log(LogLevel::WARN, "no ClusterHeartbeat with the ME epoch within 5 s: reconnecting (%llu)",
                    static_cast<unsigned long long>(m_counters.meEpochReconnects));
            }
            m_me.close();
            meDown(true);
        }
    }

    void seeMeLeader() noexcept
    {
        m_meTerm = m_me.leadershipTermId();
        m_meLeaderEvents = m_me.counters().newLeaderEvents;
    }

    void enterMeSessionIfConnected()
    {
        if (MeLink::CONNECTING != m_meLink || client::ClientState::CONNECTED != m_me.state())
        {
            return;
        }
        m_meLink = MeLink::UNVERIFIED;
        seeMeLeader();
        m_binder.onSessionStart(m_now);
        if (!m_haveMeSession)
        {
            m_haveMeSession = true;
            m_marketDataConnectedNs = m_now;
        }
        log(LogLevel::INFO, "ME session %lld open, term %lld: waiting for the epoch",
            static_cast<long long>(m_me.clusterSessionId()), static_cast<long long>(m_meTerm));
    }

    void meDown(bool immediate)
    {
        if (MeLink::UNVERIFIED == m_meLink || MeLink::BOUND == m_meLink)
        {
            // An ME session end empties every ladder (frames between two sessions are lost; the next session's
            // stream starts with a snapshot)
            resetLadders();
        }
        m_binder.onSessionEnd();
        m_startCheck.onMatchChanged();
        m_meLink = MeLink::DOWN;
        m_meNextConnectNs = immediate ? m_now : m_now + m_meBackoff.next();
    }

    void onEpochVerdict(domain::forwarder::EpochVerdict verdict, std::int64_t meEpoch)
    {
        using domain::forwarder::EpochVerdict;
        switch (verdict)
        {
            case EpochVerdict::BOUND:
                log(LogLevel::INFO, "ME epoch bound: %lld", static_cast<long long>(meEpoch));
                if (!m_registrar)
                {
                    constructRegistrar(meEpoch); // lazily, so a RegisterSession with sourceEpoch 0 is never sent
                }
                [[fallthrough]];
            case EpochVerdict::VERIFIED:
                m_meLink = MeLink::BOUND;
                m_meBackoff.reset();
                seeMeLeader();
                m_resync.resyncFromZero(domain::forwarder::Trigger::T2, m_now); // a new ME session reached M3
                return;
            case EpochVerdict::FATAL_MISMATCH:
                stop(EXIT_CONFIG, "F8_EPOCH", "ME heartbeat meEpoch %lld differs from the bound epoch %lld (ME re-genesis)",
                    static_cast<long long>(meEpoch), static_cast<long long>(m_binder.epoch()));
                return;
            case EpochVerdict::FATAL_ZERO:
                stop(EXIT_CONFIG, "F8_EPOCH_ZERO", "ME heartbeat meEpoch 0 after the bind to %lld (the ME lost its identity)",
                    static_cast<long long>(m_binder.epoch()));
                return;
            default:
                return;
        }
    }

    // ------------------------------------------------------------------ core egress

    void onCoreMessage(const client::EgressMessage &m)
    {
        namespace codec = sbe_adapter::forwarder_codec;
        if (m_stopReason.set())
        {
            return;
        }
        const std::uint64_t ordinal = ++m_coreFramesReceived;
        // 6.2 rule S: frames of another term than the client's are dropped before the domain sees them.
        if (!domain::forwarder::test_seams::disabled(domain::forwarder::test_seams::Rule::AGENT_STALE_TERM_FILTER))
        {
            const std::int64_t term = m_core.leadershipTermId();
            if (m.leadershipTermId < term)
            {
                if (shouldLog(++m_counters.coreStaleTerm))
                {
                    log(LogLevel::WARN, "core frame of ended term %lld dropped (client term %lld)",
                        static_cast<long long>(m.leadershipTermId), static_cast<long long>(term));
                }
                return;
            }
            if (m.leadershipTermId > term)
            {
                m_counters.coreFutureTerm++;
                return;
            }
        }
        codec::Header h;
        if (!codec::readHeader(m.payload, m.length, h))
        {
            haltUnknownFrame(domain::forwarder::CLUSTER_CORE, m, ordinal, "shorter than a message header");
            return;
        }
        if (codec::MONEY_SCHEMA_ID != h.schemaId)
        {
            haltUnknownFrame(domain::forwarder::CLUSTER_CORE, m, ordinal, "not the money schema");
            return;
        }
        if (!m_coreWire.onFrame(m_core.sessionEpoch(), h.version)) // a known one stamps what is offered on this connection
        {
            stop(EXIT_CONFIG, "F9_MONEY_VERSION", "core frame template %u has money-schema version %u, this binary speaks %u",
                static_cast<unsigned>(h.templateId), static_cast<unsigned>(h.version),
                static_cast<unsigned>(m_coreWire.newest().value));
            return;
        }
        m_resync.onCoreFrame(m_now); // T9: every core frame of this term restarts the 108 timer
        if (codec::T_ADMIN_ACK == h.templateId && !codec::adminAckExact(m.payload, m.length))
        {
            haltUnknownFrame(domain::forwarder::CLUSTER_CORE, m, ordinal, "an AdminAck whose shape is not the schema's");
            return;
        }
        if (m_registrar && m_registrar->onEgress(m))
        {
            // the AdmissionState right after a registration ack is its ORIGIN reply (resets the T3 baseline)
            m_expectOrigin = client::RegistrationState::REGISTERED == m_registrar->state();
            return;
        }
        switch (h.templateId)
        {
            case codec::T_ME_DISPATCH:
            {
                Dispatch d;
                bool belowOne = false;
                if (!codec::decodeDispatch(m.payload, m.length, h, d, &belowOne))
                {
                    malformedDispatch(belowOne);
                    return;
                }
                handleDispatch(d);
                return;
            }
            case codec::T_ME_DISPATCH_BATCH:
            {
                bool belowOne = false;
                if (!codec::decodeDispatchBatch(m.payload, m.length, h, &ForwarderAgent::onBatchEntry, this, &belowOne))
                {
                    malformedDispatch(belowOne);
                }
            }
                return;
            case codec::T_PENDING_DISPATCH_END:
            {
                codec::PendingEnd end;
                if (!codec::decodePendingEnd(m.payload, m.length, h, end))
                {
                    m_counters.coreMalformed++;
                    return;
                }
                m_counters.pendingEnds++;
                m_resync.onPendingEnd(end.correlationId, end.count, end.headDispatchSeq, m_now);
                return;
            }
            case codec::T_ADMISSION_STATE:
            {
                codec::Admission a;
                if (!codec::decodeAdmission(m.payload, m.length, h, a))
                {
                    m_counters.coreMalformed++;
                    return;
                }
                onAdmission(a);
                return;
            }
            case codec::T_START_CHECK_STATE:
            {
                codec::StartCheckView view;
                if (!codec::decodeStartCheckState(m.payload, m.length, h, view))
                {
                    haltUnknownFrame(domain::forwarder::CLUSTER_CORE, m, ordinal, "a StartCheckState whose shape is not the schema's");
                    return;
                }
                onStartCheckState(view, m.leadershipTermId);
                return;
            }
            case codec::T_FEED_POSITION_REPORT:
            {
                codec::FeedPositionView report;
                if (!codec::decodeFeedPositionReport(m.payload, m.length, h, report))
                {
                    haltUnknownFrame(domain::forwarder::CLUSTER_CORE, m, ordinal, "a FeedPositionReport whose shape is not the schema's");
                    return;
                }
                m_matchProof.onCursor(report.correlationId, report.lastAppliedJournalSeq, report.meEpoch, m_binder.epoch());
                return;
            }
            case codec::T_ORDER_REJECT:
            {
                codec::OrderRejectView r;
                if (!codec::decodeOrderReject(m.payload, m.length, h, r))
                {
                    m_counters.coreMalformed++;
                    return;
                }
                onOrderReject(r);
                return;
            }
            default:
                break;
        }
        if (!codec::isIgnoredCoreTemplate(h.templateId))
        {
            haltUnknownFrame(domain::forwarder::CLUSTER_CORE, m, ordinal, "a template this binary neither reads nor ignores");
            return;
        }
        if (!codec::ignoredCoreFrameExact(m.payload, m.length))
        {
            haltUnknownFrame(domain::forwarder::CLUSTER_CORE, m, ordinal, "a known-ignored template whose shape is not the schema's");
            return;
        }
        if (codec::T_ORDER_FAULT == h.templateId || codec::T_CONFIG_APPLIED == h.templateId ||
            codec::T_EXCHANGE_HOLD_STATE == h.templateId)
        {
            m_counters.coreControlFrames++; // CH_CONTROL, not a trigger
            return;
        }
        m_counters.coreKnownIgnored++; // a broadcast before the channel mask applies, or an AdminAck not ours
    }

    static void onBatchEntry(void *context, const Dispatch &d)
    {
        static_cast<ForwarderAgent *>(context)->handleDispatch(d);
    }

    void malformedDispatch(bool seqBelowOne)
    {
        if (seqBelowOne && shouldLog(++m_counters.dispatchSeqBelowOne))
        {
            log(LogLevel::ERROR, "core MeDispatch frame with a dispatchSeq below 1 refused whole (a core defect; %llu)",
                static_cast<unsigned long long>(m_counters.dispatchSeqBelowOne));
        }
        // includes a 104/105 carrying a dispatchSeq below 1 (only a corrupt core produces one; nothing of
        // the frame is sent, no carrier, the cursor stays)
        if (shouldLog(++m_counters.coreMalformed))
        {
            log(LogLevel::ERROR, "malformed MeDispatch frame: T6 RESYNC(0) (it may have carried a dispatch)");
        }
        m_resync.onMalformedDispatch(m_now);
    }

    void handleDispatch(Dispatch d)
    {
#ifdef CT_FORWARDER_TC_CORRUPT
        // ct_forwarder_tc_corrupt (T1-G, never published): simulate a core defect after decode and before
        // classification. Deterministic per command id (every copy of one command is corrupted alike, so
        // resends stay byte-identical): CREATEs whose orderId is a multiple of 50, alternating class C
        // (userId := 0) and class I (LIMIT_MAKER with timeInForce 2).
        if (domain::forwarder::KIND_CREATE == d.kind && d.commandIdHigh > 0 && 0 == d.commandIdHigh % 50)
        {
            if (0 == (d.commandIdHigh / 50) % 2)
            {
                d.userId = 0;
            }
            else
            {
                d.orderType = 2;
                d.timeInForce = 2;
            }
        }
#endif
        const domain::forwarder::Classification c = domain::forwarder::classify(d);
        if (domain::forwarder::DispatchClass::PASS != c.cls)
        {
            m_counters.invalid.add(d.kind, c);
            const std::uint64_t perRule = ++m_invalidPerRule[static_cast<unsigned>(c.rule)];
            if (shouldLog(perRule))
            {
                log(LogLevel::ERROR,
                    "anomalous dispatch seq %lld id %lld/%lld kind %u: rule %s class %s action %s (a core defect; occurrence %llu)",
                    static_cast<long long>(d.dispatchSeq), static_cast<long long>(d.commandIdHigh),
                    static_cast<long long>(d.commandIdLow), static_cast<unsigned>(d.kind), domain::forwarder::nameOf(c.rule),
                    domain::forwarder::nameOf(c.cls), domain::forwarder::actionOf(c.cls),
                    static_cast<unsigned long long>(perRule));
            }
        }
        m_marketDispatched = m_marketDispatched ||
            (domain::forwarder::DispatchClass::PASS == c.cls && domain::forwarder::BookStitcher::marketInRange(d.marketId));
        m_resync.onDispatch(d, c, m_now);
    }

    void onAdmission(const sbe_adapter::forwarder_codec::Admission &a)
    {
        bool trigger = false;
        if (0 == a.marketId && m_expectOrigin)
        {
            m_expectOrigin = false;
            m_counters.admissionOrigin++;
            trigger = m_watcher.onOrigin(a.marketId, a.gateState, a.gateReasons);
        }
        else
        {
            m_counters.admissionBroadcast++;
            trigger = m_watcher.onBroadcast(a.marketId, a.gateState, a.gateReasons);
        }
        if (trigger)
        {
            log(LogLevel::INFO, "GLOBAL admission changed (state %s, reasons 0x%x: %s, halted by %s): T3 RESYNC(0)",
                domain::core_names::gateState(a.gateState).c_str(), static_cast<unsigned>(a.gateReasons),
                domain::core_names::gateReasons(a.gateReasons).c_str(), domain::core_names::haltedBy(a.haltedBy).c_str());
            m_resync.resyncFromZero(domain::forwarder::Trigger::T3, m_now);
        }
    }

    void onOrderReject(const sbe_adapter::forwarder_codec::OrderRejectView &r)
    {
        namespace codec = sbe_adapter::forwarder_codec;
        if (codec::T_MARKET_TICK == r.refTemplateId &&
            !domain::forwarder::test_seams::disabled(domain::forwarder::test_seams::Rule::AGENT_TICK_REJECT_HANDLED))
        {
            onTickReject(r);
            return;
        }
        if (codec::T_REQUEST_PENDING_DISPATCH != r.refTemplateId)
        {
            m_counters.unknown(domain::forwarder::CLUSTER_CORE, codec::T_ORDER_REJECT);
            return;
        }
        if (codec::REJECT_INVALID == r.reason)
        {
            stop(EXIT_SOFTWARE, "F4_INVALID_65", "the core refused our RequestPendingDispatch (corr %lld) as INVALID: encoder bug",
                static_cast<long long>(r.correlationId));
            return;
        }
        if (codec::REJECT_UNREGISTERED_SESSION == r.reason || codec::REJECT_UNAUTHORIZED_CLASS == r.reason)
        {
            m_registrationLost = true; // C3 -> C2 at supervision (if the re-registration is refused)
            return;
        }
        // The core answers this question in every state, also while it is paused or closed: a defect, or a core that
        // knows more reasons than this build. The question is asked again on its timer; nothing else depends on it.
        m_counters.unknown(domain::forwarder::CLUSTER_CORE, codec::T_ORDER_REJECT);
        if (shouldLog(++m_pendingRefused[r.reason]))
        {
            log(LogLevel::ERROR, "the core refused our question for its pending commands (reason %u %s): no command is "
                "sent before it answers", static_cast<unsigned>(r.reason),
                sbe_adapter::coreRejectReasonName(r.reason).c_str());
        }
    }

    // The core refuses a 60 only by session authority (DMX:455-466). UNREGISTERED / UNAUTHORIZED
    // re-register exactly like the 65 case (the gate closes at supervision, E7 re-offers once REGISTERED again); any
    // other reason is a defect. Never an unknown core template (C8).
    void onTickReject(const sbe_adapter::forwarder_codec::OrderRejectView &r)
    {
        namespace codec = sbe_adapter::forwarder_codec;
        if (codec::REJECT_UNREGISTERED_SESSION == r.reason || codec::REJECT_UNAUTHORIZED_CLASS == r.reason)
        {
            const unsigned which = codec::REJECT_UNREGISTERED_SESSION == r.reason ? 0u : 1u;
            if (shouldLog(++m_counters.tickRejected[which]))
            {
                log(LogLevel::WARN, "core refused a MarketTick (%s): re-registering",
                    0 == which ? "UNREGISTERED_SESSION" : "UNAUTHORIZED_CLASS");
            }
            m_registrationLost = true;
            return;
        }
        if (shouldLog(++m_counters.tickRejected[2]))
        {
            log(LogLevel::ERROR, "core refused a MarketTick with reason %u (only session authority is expected: a defect)",
                static_cast<unsigned>(r.reason));
        }
    }

    // ------------------------------------------------------------------ ME egress

    void onMeMessage(const client::EgressMessage &m)
    {
        namespace codec = sbe_adapter::forwarder_codec;
        if (m_stopReason.set())
        {
            return;
        }
        m_lastMeFrameNs = m_now;
        m_haveMeFrame = true;
        const std::uint64_t ordinal = ++m_meFramesReceived;
        codec::Header h;
        if (!codec::readHeader(m.payload, m.length, h))
        {
            haltUnknownFrame(domain::forwarder::CLUSTER_ME, m, ordinal, "shorter than a message header");
            return;
        }
        if (codec::MATCH_SCHEMA_ID != h.schemaId)
        {
            haltUnknownFrame(domain::forwarder::CLUSTER_ME, m, ordinal, "not the order schema");
            return;
        }
        if (!m_meWire.onFrame(m_me.sessionEpoch(), h.version))
        {
            stop(EXIT_CONFIG, "F9_ME_VERSION", "ME frame template %u has order-schema version %u, this binary speaks %u",
                static_cast<unsigned>(h.templateId), static_cast<unsigned>(h.version),
                static_cast<unsigned>(m_meWire.newest().value));
            return;
        }
        if (codec::T_CLUSTER_HEARTBEAT == h.templateId)
        {
            std::int64_t meEpoch = 0;
            if (!codec::decodeHeartbeatEpoch(m.payload, m.length, h, meEpoch))
            {
                // off the schema's exact shape: never read, never skipped
                haltUnknownFrame(domain::forwarder::CLUSTER_ME, m, ordinal, "a ClusterHeartbeat whose shape is not the schema's");
                return;
            }
            onEpochVerdict(m_binder.onHeartbeat(meEpoch, m_now), meEpoch);
            if (MeLink::BOUND == m_meLink && !m_stopReason.set())
            {
                m_marketData.bindEpoch(meEpoch); // the binder accepted it, for this session
            }
            return;
        }
        if (codec::T_JOURNAL_HEAD == h.templateId)
        {
            codec::JournalHeadView answer;
            if (!codec::decodeJournalHead(m.payload, m.length, h, answer))
            {
                haltUnknownFrame(domain::forwarder::CLUSTER_ME, m, ordinal, "a JournalHead whose shape is not the schema's");
                return;
            }
            onJournalHead(answer, m.leadershipTermId);
            return;
        }
        haltUnknownFrame(domain::forwarder::CLUSTER_ME, m, ordinal, "a template this binary does not read");
    }

    // ------------------------------------------------------------------ the ME market data stream

    // The book and the last trades, one bounded read per iteration, after the orders. The emission decision is NOT taken
    // here: step 5a decides once per iteration, on the newest state of the burst.
    int stepMarketData()
    {
        const bool flood = domain::forwarder::test_seams::disabled(domain::forwarder::test_seams::Rule::AGENT_MARKET_DATA_LAST);
        if (MeLink::BOUND != m_meLink || !m_marketData.live())
        {
            m_snapshotsDueSinceNs = m_now; // nothing can come yet
        }
        const int polled = m_marketData.poll(m_marketDataSink, flood ? 1 << 20 : MARKET_DATA_POLL_LIMIT); // RED shape: no bound
        for (; m_marketsTimed < m_stitcher.highestMarket(); m_marketsTimed++)
        {
            m_marketSinceNs[m_marketsTimed] = m_now;
        }
        if (MeLink::BOUND == m_meLink && m_marketData.connected())
        {
            m_marketDataConnectedNs = m_now;
        }
        if (m_marketDataFailuresSeen != m_me.counters().marketDataSubscriptionFailures)
        {
            m_marketDataFailuresSeen = m_me.counters().marketDataSubscriptionFailures;
            if (shouldLog(m_marketDataFailuresSeen))
            {
                log(LogLevel::ERROR, "ME %s (%llu): no ticks, commands go on, it is tried again",
                    m_me.marketDataError().c_str(), static_cast<unsigned long long>(m_marketDataFailuresSeen));
            }
        }
        if (m_stopReason.set())
        {
            return polled;
        }
        if (m_marketData.reconnectDue(m_now))
        {
            m_marketData.noteReconnect();
            log(LogLevel::WARN, "ME session of term %lld, its leader's term has ended (now %lld): reconnecting (%llu)",
                static_cast<long long>(m_me.leadershipTermId()), static_cast<long long>(m_marketData.currentTerm()),
                static_cast<unsigned long long>(m_marketData.counters().reconnects));
            m_me.close();
            meDown(true); // the stream keeps its own backoff
        }
        else if (m_marketData.renewDue(m_now, marketKnown()))
        {
            const std::int64_t silentMs = m_marketData.silentNs(m_now) / 1'000'000;
            m_marketData.renew();
            if (shouldLog(m_marketData.counters().renewals))
            {
                log(LogLevel::WARN, "ME market data: no frame for %lld ms: a new subscription, the session stays (%llu)",
                    static_cast<long long>(silentMs), static_cast<unsigned long long>(m_marketData.counters().renewals));
            }
            if (domain::forwarder::test_seams::disabled(domain::forwarder::test_seams::Rule::AGENT_MARKET_DATA_RENEW))
            {
                m_me.close(); // RED shape: silence costs the command session
                meDown(true);
            }
        }
        return polled;
    }

    // A market of the ME (ids are dense, so every one up to the highest it named) that has sent no full book since the
    // ladders were emptied. The wait starts at that moment, and for a market the ME lists later at its first frame. The
    // core's list is not known here, and not needed: the ME sends the book of a market whether the core has it or not.
    bool snapshotMissing(int market) const noexcept
    {
        return !domain::forwarder::test_seams::disabled(domain::forwarder::test_seams::Rule::AGENT_SNAPSHOT_MISSING) &&
            m_now - std::max(m_snapshotsDueSinceNs, m_marketSinceNs[market - 1]) >= domain::forwarder::SNAPSHOT_OVERDUE_NS;
    }

    // Without a market the ME has nothing to send, and silence says nothing. Two inputs name one: a market data frame and
    // a dispatched order. No other does: the ME's heartbeat carries its epoch, and the core gives its list of markets
    // (CoreConfigReport) to gateways and admins only.
    bool marketKnown() const noexcept { return m_stitcher.highestMarket() > 0 || m_marketDispatched; }

    struct MarketDataSink
    {
        ForwarderAgent &a;
        void onMarketDataTerm(std::int64_t term) { a.onMarketDataTerm(term); }
        void onMarketDataFrame(const client::MarketDataFrame &f) { a.onMarketDataFrame(f); }
        void onMarketDataForeignEpoch(const client::MarketDataFrame &f) { a.onMarketDataForeignEpoch(f); }
        void onMarketDataRefused(const client::MarketDataRefused &r) { a.onMarketDataRefused(r); }
    };

    void onMarketDataTerm(std::int64_t term)
    {
        log(LogLevel::INFO, "ME market data of term %lld: every ladder waits for its snapshot", static_cast<long long>(term));
        resetLadders();
    }

    void resetLadders()
    {
        m_stitcher.resetLadders(m_now);
        m_snapshotsDueSinceNs = m_now;
        for (bool &t : m_touched)
        {
            t = true; // step 5a sees every market once (E11, 6.0)
        }
    }

    // Counted, never used and never a reason to stop: a leader of another genesis can still send to this address.
    // The heartbeat of the session decides about the epoch.
    void onMarketDataForeignEpoch(const client::MarketDataFrame &f)
    {
        const std::uint64_t n = m_marketData.counters().foreignEpoch;
        if (shouldLog(n))
        {
            log(LogLevel::ERROR, "ME market data template %u of epoch %lld dropped (bound to %lld; %llu)",
                static_cast<unsigned>(f.templateId), static_cast<long long>(f.meEpoch),
                static_cast<long long>(m_marketData.boundEpoch()), static_cast<unsigned long long>(n));
        }
    }

    void onMarketDataRefused(const client::MarketDataRefused &r)
    {
        unreadableMarketData(r, client::MarketDataRefusal::VERSION == r.why ? "another version of the order schema" :
            client::MarketDataRefusal::SCHEMA == r.why ? "not the order schema" :
            client::MarketDataRefusal::SHORT_HEADER == r.why ? "shorter than a message header" :
            "no room for the leadership term and the epoch");
    }

    // The ticks stop (the stream is not live) and it is reported, and that is all: orders, cancels and resends need
    // nothing of this stream, so a frame of it is no reason to end the process.
    void unreadableMarketData(const client::MarketDataRefused &r, const char *why)
    {
        m_counters.unknown(domain::forwarder::CLUSTER_ME, r.templateId);
        m_marketDataUnreadable++;
        if (shouldLog(m_marketDataUnreadable))
        {
            log(LogLevel::ERROR, "ME market data frame #%llu (stream term %lld) cannot be read: %s (schema %u template %u "
                "version %u block %u, %zu bytes): no ticks until 30 s pass without one, commands go on (%llu)",
                static_cast<unsigned long long>(r.ordinal), static_cast<long long>(m_marketData.currentTerm()), why,
                static_cast<unsigned>(r.schemaId), static_cast<unsigned>(r.templateId), static_cast<unsigned>(r.version),
                static_cast<unsigned>(r.blockLength), r.length, static_cast<unsigned long long>(m_marketDataUnreadable));
        }
        if (domain::forwarder::test_seams::disabled(domain::forwarder::test_seams::Rule::AGENT_MARKET_DATA_NEVER_HALTS))
        {
            stop(EXIT_CONFIG, "F11_UNKNOWN_FRAME", "%s", why); // RED shape: a price frame ends the order flow
        }
    }

    void onMarketDataFrame(const client::MarketDataFrame &f)
    {
        namespace codec = sbe_adapter::forwarder_codec;
        if (m_stopReason.set())
        {
            return;
        }
        const codec::Header h{ f.blockLength, f.templateId, codec::MATCH_SCHEMA_ID, codec::MATCH_VERSION };
        if (codec::T_LAST_TRADE == f.templateId)
        {
            codec::decodeLastTrade(f.payload, f.length, h, m_tradeFrame); // a malformed one is counted and dropped
            m_stitcher.onTradeFrame(m_tradeFrame);
            return; // The mark rides on ticks only, it never makes one
        }
        if (codec::T_BOOK_SNAPSHOT == f.templateId)
        {
            codec::decodeBookSnapshot(f.payload, f.length, h, m_bookFrame); // malformed: the market's ladder breaks
        }
        else if (codec::T_BOOK_DELTA == f.templateId)
        {
            codec::decodeBookDelta(f.payload, f.length, h, m_bookFrame);
#ifdef CT_FORWARDER_TC_BOOKDROP
            // ct_forwarder_tc_bookdrop (T1 row TK-D, never published): every 40th BookDelta of market 1 is
            // dropped before the ladder, a stand-in for a lossy drop at the ME (case B): the next delta's
            // fromVersion no longer matches and the ladder breaks until the periodic snapshot repairs it.
            if (1 == m_bookFrame.marketId && 0 == ++m_tcBookDeltasSeen % 40)
            {
                log(LogLevel::INFO, "tc_bookdrop: BookDelta market 1 version %lld dropped (drop %llu)",
                    static_cast<long long>(m_bookFrame.bookVersion), static_cast<unsigned long long>(m_tcBookDeltasSeen / 40));
                return;
            }
#endif
        }
        else
        {
            client::MarketDataRefused r;
            r.blockLength = f.blockLength;
            r.templateId = f.templateId;
            r.schemaId = codec::MATCH_SCHEMA_ID;
            r.version = codec::MATCH_VERSION;
            r.length = f.length;
            r.ordinal = m_marketData.counters().frames;
            m_marketData.markUnreadable();
            unreadableMarketData(r, "a template this binary does not read on the market data stream");
            return;
        }
        const int market = m_stitcher.onBookFrame(m_bookFrame, m_now);
        if (market > 0)
        {
            m_touched[market - 1] = true;
            if (domain::forwarder::test_seams::disabled(domain::forwarder::test_seams::Rule::AGENT_TICK_AFTER_POLL))
            {
                stepMarket(market, tickGate()); // RED shape: decided per frame, inside the poll
            }
        }
    }

    // ------------------------------------------------------------------ the start check

    void onStartCheckState(const sbe_adapter::forwarder_codec::StartCheckView &view, std::int64_t term)
    {
        m_counters.startCheckStates++;
        m_startCheckView = view;
        m_startCheckCoreTerm = term;
        m_matchProof.onStartChecks(0 != view.checks, term);
        if (0 != (view.olderParts & sbe_adapter::forwarder_codec::START_CHECK_PART_MATCH))
        {
            m_matchProof.onCoreSaysOlder(m_now);
        }
        if (0 == view.checks)
        {
            m_startCheck.onClosed();
            return;
        }
        m_startCheck.onOpen(view.newest, m_now);
    }

    // Only the ME's current leader, on a session whose epoch is verified, answers for the ME.
    void onJournalHead(const sbe_adapter::forwarder_codec::JournalHeadView &answer, std::int64_t term)
    {
        if (domain::forwarder::MatchProof::HEAD_QUESTION_TERM == answer.check.term)
        {
            m_matchProof.onHead(answer.check, term, answer.journalHead, m_now);
            return;
        }
        const bool currentTerm = term == m_me.leadershipTermId() ||
            domain::forwarder::test_seams::disabled(domain::forwarder::test_seams::Rule::AGENT_JOURNAL_HEAD_STALE_TERM);
        if (MeLink::BOUND != m_meLink || !currentTerm || !m_startCheck.onAnswer(answer.check, answer.journalHead))
        {
            m_counters.startCheckAnswersDropped++;
        }
    }

    // What a frame offered on each link now is stamped with: the two links never share it.
    domain::MoneyWire coreWire() const noexcept { return m_coreWire.forConnection(m_core.sessionEpoch()); }
    domain::OrderWire meWire() const noexcept { return m_meWire.forConnection(m_me.sessionEpoch()); }

    // One question to the ME and one report to the core at most per iteration; a refused offer is tried again at the
    // next one. An ordinary leader change opens and ends a check within milliseconds, so only a long one is logged.
    int stepStartCheck()
    {
        namespace codec = sbe_adapter::forwarder_codec;
        // A check read in an ended core term is over: the new leader has its own, and its 120 names it.
        if (m_startCheckCoreTerm != m_core.leadershipTermId() &&
            !domain::forwarder::test_seams::disabled(domain::forwarder::test_seams::Rule::AGENT_START_CHECK_CORE_TERM))
        {
            m_startCheck.onClosed();
        }
        if (!m_startCheck.open())
        {
            return 0;
        }
        int work = 0;
        if (MeLink::BOUND == m_meLink && m_startCheck.askDue(m_now))
        {
            const std::size_t length = codec::encodeRequestJournalHead(m_askFrame, sizeof(m_askFrame), m_startCheck.check(), meWire());
            if (0 == length)
            {
                stop(EXIT_SOFTWARE, "F2_ENCODE_11", "RequestJournalHead did not encode");
                return work;
            }
            if (m_me.tryOffer(m_askFrame, length).ok())
            {
                m_startCheck.onAsked(m_now);
                m_counters.startCheckAsked++;
            }
            work++;
        }
        if (CoreLink::REGISTERED == m_coreLink && m_startCheck.reportDue(m_now))
        {
            const std::size_t length = codec::encodeStartCheckReport(m_reportFrame, sizeof(m_reportFrame),
                m_startCheckCorrelation + 1, m_startCheck.check(), m_startCheck.head(), coreWire());
            if (0 == length)
            {
                stop(EXIT_SOFTWARE, "F2_ENCODE_83", "StartCheckReport did not encode");
                return work;
            }
            if (m_core.tryOffer(m_reportFrame, length).ok())
            {
                m_startCheckCorrelation++;
                m_startCheck.onReported(m_now);
                m_counters.startCheckReported++;
            }
            work++;
        }
        if (m_startCheck.takeLongOpen(m_now))
        {
            char answered[48];
            std::snprintf(answered, sizeof(answered), m_startCheck.haveHead() ? "answered head %lld" : "has not answered",
                static_cast<long long>(m_startCheck.head()));
            log(LogLevel::WARN, "start check of core term %lld (time %lld) open for over 5 s: the ME %s; waiting for%s%s%s%s%s",
                static_cast<long long>(m_startCheck.check().term), static_cast<long long>(m_startCheck.check().timeUs), answered,
                0 != (m_startCheckView.openParts & codec::START_CHECK_PART_MATCH) ? " match" : "",
                0 != (m_startCheckView.openParts & codec::START_CHECK_PART_MONEY) ? " money" : "",
                0 != (m_startCheckView.openParts & codec::START_CHECK_PART_OPERATOR) ? " operator" : "",
                0 != (m_startCheckView.olderParts & codec::START_CHECK_PART_MATCH) ? ", the ME is older than the core" : "",
                m_startCheckView.checksDropped ? ", too many checks at once: only an operator can pass" : "");
        }
        return work;
    }

    // The next question of the proof: the core's cursor, then the ME's journal head. A refused offer is tried again at the
    // next iteration.
    int stepMatchProof()
    {
        namespace codec = sbe_adapter::forwarder_codec;
        if (m_matchProof.cursorDue())
        {
            const std::size_t length = codec::encodeQueryFeedPosition(m_cursorFrame, sizeof(m_cursorFrame),
                m_matchProof.cursorQuestion(), coreWire());
            if (0 == length)
            {
                stop(EXIT_SOFTWARE, "F2_ENCODE_7", "QueryFeedPosition did not encode");
                return 0;
            }
            if (m_core.tryOffer(m_cursorFrame, length).ok())
            {
                m_matchProof.onAsked(m_now);
            }
            return 1;
        }
        if (m_matchProof.headDue())
        {
            const std::size_t length = codec::encodeRequestJournalHead(m_headFrame, sizeof(m_headFrame),
                m_matchProof.headQuestion(), meWire());
            if (0 == length)
            {
                stop(EXIT_SOFTWARE, "F2_ENCODE_11", "RequestJournalHead did not encode");
                return 0;
            }
            if (m_me.tryOffer(m_headFrame, length).ok())
            {
                m_matchProof.onAsked(m_now);
            }
            return 1;
        }
        return 0;
    }

    // ------------------------------------------------------------------ step 5a: ticks

    // Section 3 gate: REGISTERED, the registration not lost (7.3), MeLink BOUND (E != 0) and the ME proved not older than
    // the core, the market data stream live, a core leader, no stop.
    domain::forwarder::TickGate tickGate() const noexcept
    {
        using domain::forwarder::TickGate;
        if (domain::forwarder::test_seams::disabled(domain::forwarder::test_seams::Rule::AGENT_TICK_GATE))
        {
            return TickGate::OPEN; // RED shape: no gate
        }
        if (MeLink::BOUND != m_meLink || (!m_matchProof.maySend() &&
            !domain::forwarder::test_seams::disabled(domain::forwarder::test_seams::Rule::AGENT_UNPROVED_HOLDS_TICKS)))
        {
            return TickGate::UNBOUND;
        }
        if (!m_marketData.live() &&
            !domain::forwarder::test_seams::disabled(domain::forwarder::test_seams::Rule::AGENT_MARKET_DATA_LIVE_GATE))
        {
            // the session's leader is of an ended term, no subscription stands, no ladder was reset for them yet, or
            // frames come that cannot be read
            return TickGate::UNBOUND;
        }
        if (CoreLink::REGISTERED != m_coreLink || m_registrationLost || m_stopRequested || m_stopReason.set() ||
            client::ClientState::AWAIT_NEW_LEADER == m_core.state())
        {
            return TickGate::UNREGISTERED;
        }
        return TickGate::OPEN;
    }

    void stepMarket(int market, domain::forwarder::TickGate gate)
    {
        m_emitter.step(market, m_stitcher.ladder(market), m_stitcher.mark(market), m_now, gate, m_tickSink);
    }

    // Every touched market, every market the emitter says is due (trailing edge, retry, re-offer), and every market
    // once when the gate changes (a held candidate goes when the gate opens; E11's clock stops when it closes), in
    // ascending market order: at most one 60 per market per iteration. The touched set is cleared here.
    int stepTicks()
    {
        const domain::forwarder::TickGate gate = tickGate();
        const bool gateChanged = gate != m_lastTickGate;
        m_lastTickGate = gate;
        const std::uint64_t before = m_tickOffersAccepted;
        for (int m = 1; m <= m_stitcher.highestMarket(); m++)
        {
            if (m_touched[m - 1] || gateChanged || m_emitter.due(m, m_now))
            {
                stepMarket(m, gate);
            }
            m_touched[m - 1] = false;
        }
        return static_cast<int>(m_tickOffersAccepted - before);
    }

    // The core publication as the emitter sees it: encode 60 with the bound epoch (E8), one tryOffer, never retried in
    // place (E6 retries at the next iteration).
    struct CoreTickSink final : domain::forwarder::TickSink
    {
        explicit CoreTickSink(ForwarderAgent &agent) noexcept : a(agent) {}
        bool tryOffer(int market, const domain::forwarder::TickCandidate &c, domain::forwarder::TickEdge) noexcept override
        {
            return a.offerTick(market, c);
        }
        ForwarderAgent &a;
    };

    bool offerTick(int market, const domain::forwarder::TickCandidate &c) noexcept
    {
        namespace codec = sbe_adapter::forwarder_codec;
        domain::forwarder::MarketTick tick;
        tick.marketId = market;
        tick.bookVersion = c.version;
        tick.bestBid = c.bid;
        tick.bestAsk = c.ask;
        tick.lastTradePrice = c.tradePrice;
        tick.lastTradeId = c.tradeId;
        tick.meEpoch = m_binder.epoch();
        const std::size_t length = codec::encodeMarketTick(m_tickFrame, sizeof(m_tickFrame), tick, coreWire());
        if (0 == length)
        {
            stop(EXIT_SOFTWARE, "F2_ENCODE_60", "MarketTick did not encode (market %d)", market);
            return false;
        }
        if (m_core.tryOffer(m_tickFrame, length).ok())
        {
            m_tickOffersAccepted++;
            return true;
        }
        return false;
    }

    // ------------------------------------------------------------------ verdicts, request, drain

    void checkVerdicts()
    {
        using domain::forwarder::ResyncVerdict;
        switch (m_resync.verdict())
        {
            case ResyncVerdict::PRE_HEAD_PROBE_CORE:
                stop(EXIT_CONFIG, "F15_PRE_S8_CORE",
                    "core older than the resync head probe: the head probe (maxEntries 0) was answered with %lld entries",
                    static_cast<long long>(m_resync.verdictDetail()));
                return;
            case ResyncVerdict::INVARIANT:
                stop(EXIT_SOFTWARE, "F2_INVARIANT", "resync invariant broken: push of seq %lld not ascending (cursor %lld)",
                    static_cast<long long>(m_resync.verdictDetail()), static_cast<long long>(m_resync.cursor()));
                return;
            default:
                return;
        }
    }

    int offerRequest()
    {
        namespace codec = sbe_adapter::forwarder_codec;
        const domain::forwarder::PendingRequest *request = m_resync.requestDue();
        if (nullptr == request || CoreLink::REGISTERED != m_coreLink)
        {
            return 0;
        }
        const std::size_t length = codec::encodeRequestPendingDispatch(m_requestFrame, sizeof(m_requestFrame), *request, coreWire());
        if (0 == length)
        {
            stop(EXIT_SOFTWARE, "F2_ENCODE_65", "RequestPendingDispatch did not encode");
            return 0;
        }
        if (m_core.tryOffer(m_requestFrame, length).ok())
        {
            m_resync.onRequestSent(m_now);
        }
        else
        {
            m_counters.requestOfferBackPressured++; // retried on the next cycle, same correlation id
        }
        return 1;
    }

    int drainRing()
    {
        namespace codec = sbe_adapter::forwarder_codec;
        using domain::forwarder::FramePlan;
        using domain::forwarder::FrameType;
        if (MeLink::BOUND != m_meLink)
        {
            return 0; // 4.2: nothing is offered to an ME session whose epoch is not verified (M3)
        }
        if (!m_matchProof.maySend() &&
            !domain::forwarder::test_seams::disabled(domain::forwarder::test_seams::Rule::AGENT_UNPROVED_HOLDS_RING))
        {
            return 0; // whatever is in the ring, also from before the ME changed
        }
        int offers = 0;
        while (offers < DRAIN_OFFERS_PER_CYCLE)
        {
            const FramePlan plan = m_ring.nextFrame();
            if (FrameType::NONE == plan.type)
            {
                break;
            }
            std::size_t length = 0;
            if (FrameType::COMMAND == plan.type)
            {
                length = codec::encodeDurableCommand(m_meFrame, sizeof(m_meFrame), m_ring.at(0).command, meWire());
            }
            else
            {
                const std::uint32_t n = plan.count < codec::RELEASE_FRAME_MAX_ENTRIES ? plan.count : codec::RELEASE_FRAME_MAX_ENTRIES;
                for (std::uint32_t i = 0; i < n; i++)
                {
                    m_releaseScratch[i] = m_ring.at(i).release;
                }
                length = codec::encodeReleaseCommandIds(m_meFrame, sizeof(m_meFrame), plan.firstSeq, m_releaseScratch, n, meWire());
            }
            if (0 == length)
            {
                stop(EXIT_SOFTWARE, "F2_ENCODE_ME", "ME frame did not encode (plan type %u count %u)",
                    static_cast<unsigned>(plan.type), static_cast<unsigned>(plan.count));
                return offers;
            }
            client::OfferResult result = m_me.tryOffer(m_meFrame, length);
            offers++;
            if (!result.ok() &&
                domain::forwarder::test_seams::disabled(domain::forwarder::test_seams::Rule::AGENT_ONE_ATTEMPT_PER_CYCLE))
            {
                for (int retry = 0; retry < 3 && !result.ok(); retry++)
                {
                    result = m_me.tryOffer(m_meFrame, length); // RED shape: retried in place
                }
            }
            if (!result.ok())
            {
                // Stop draining this cycle, nothing popped; MAX_POSITION / TRANSPORT_ERROR close the
                // session inside the client (T2 at the next M3).
                if (client::OfferStatus::BACK_PRESSURED == result.status || client::OfferStatus::NOT_CONNECTED == result.status ||
                    client::OfferStatus::NOT_READY == result.status)
                {
                    m_counters.meBackPressure++;
                }
                else
                {
                    m_counters.meOfferFailures++;
                }
                break;
            }
#ifdef CT_FORWARDER_TC_CAPTURE
            captureFrame(plan, length); // the positive offer only: a refused frame is re-offered, not re-captured
#endif
            const std::uint32_t popped = FrameType::COMMAND == plan.type ? 1u :
                (plan.count < codec::RELEASE_FRAME_MAX_ENTRIES ? plan.count : codec::RELEASE_FRAME_MAX_ENTRIES);
            for (std::uint32_t i = 0; i < popped; i++)
            {
                const std::int64_t seq = m_ring.at(i).seq;
                if (seq > m_lastSentSeq)
                {
                    m_lastSentSeq = seq;
                }
            }
            if (FrameType::COMMAND == plan.type)
            {
                m_counters.sentTemplate9++;
            }
            else
            {
                m_counters.sentTemplate10++;
                m_counters.releaseEntriesSent += popped;
            }
            m_ring.pop(popped);
            m_ringHeadSinceNs = m_now;
        }
        return offers;
    }

#ifdef CT_FORWARDER_TC_CAPTURE
    // The frame in m_meFrame was just accepted by the ME publication; the ring head is still its first slot.
    void captureFrame(const domain::forwarder::FramePlan &plan, std::size_t length)
    {
        const domain::forwarder::RingSlot &head = m_ring.at(0);
        const bool command = domain::forwarder::FrameType::COMMAND == plan.type;
        std::string error;
        if (!m_capture.write(m_meFrame, length, command ? 9u : 10u,
                command ? head.command.commandIdHigh : head.release.commandIdHigh,
                command ? head.command.commandIdLow : head.release.idLowFloor,
                command ? static_cast<unsigned>(head.command.commandKind) : static_cast<unsigned>(domain::forwarder::KIND_RELEASE_ID),
                command ? head.seq : plan.firstSeq, error))
        {
            stop(EXIT_SOFTWARE, "F_TC_CAPTURE_IO", "%s", error.c_str());
        }
    }

    TcCapture m_capture;
#endif

    CoreClient &m_core;
    MeClient &m_me;
    AgentSettings m_settings;
    LogRing *m_log;
    domain::LinkWire<domain::MoneyWire> m_coreWire; // what the core writes on its connection
    domain::LinkWire<domain::OrderWire> m_meWire;   // what the ME writes on its connection

    domain::forwarder::SendRing m_ring;
    domain::forwarder::ResyncMachine m_resync;
    domain::forwarder::EpochBinder m_binder;
    domain::forwarder::AdmissionWatcher m_watcher;
    domain::forwarder::StartCheck m_startCheck;
    domain::forwarder::MatchProof m_matchProof;
    sbe_adapter::forwarder_codec::StartCheckView m_startCheckView; // the last 120, for the log line
    std::int64_t m_startCheckCoreTerm = -1;                        // the core term that 120 was sent in
    std::int64_t m_startCheckCorrelation = 0;
    client::MarketDataStream<MeClient> m_marketData;
    MarketDataSink m_marketDataSink{ *this };
    std::uint64_t m_marketDataUnreadable = 0;     // frames this binary cannot read
    std::uint64_t m_marketDataFailuresSeen = 0;   // subscription failures reported so far
    std::int64_t m_marketDataConnectedNs = 0; // when the leader's publication was last connected (first: the first session)
    std::int64_t m_snapshotsDueSinceNs = 0;   // when the ladders were emptied last, or could not be filled last
    std::int64_t m_marketSinceNs[domain::forwarder::MAX_TICK_MARKETS] = {}; // when the market became known, up to m_marketsTimed
    int m_marketsTimed = 0;
    bool m_haveMeSession = false;
    bool m_marketDispatched = false;          // the core sent a valid order of some market
    // Heap only, a restart starts EMPTY: every market's ladder and trade mark, the emitter, the decode scratch
    domain::forwarder::BookStitcher m_stitcher;
    domain::forwarder::TickEmitter m_emitter;
    domain::forwarder::BookFrame m_bookFrame;
    domain::forwarder::TradeFrame m_tradeFrame;
    bool m_touched[domain::forwarder::MAX_TICK_MARKETS] = {};
#ifdef CT_FORWARDER_TC_BOOKDROP
    std::uint64_t m_tcBookDeltasSeen = 0; // market 1 BookDelta frames decoded (tc_bookdrop drops every 40th)
#endif
    domain::forwarder::TickGate m_lastTickGate = domain::forwarder::TickGate::UNBOUND;
    std::uint64_t m_tickOffersAccepted = 0;
    CoreTickSink m_tickSink;
    domain::forwarder::ForwarderCounters m_counters;
    std::uint64_t m_invalidPerRule[domain::forwarder::RULE_COUNT] = {};
    std::uint64_t m_pendingRefused[256] = {}; // OrderReject naming our 65, by the raw reason
    std::optional<Registrar> m_registrar;

    CoreLink m_coreLink = CoreLink::DOWN;
    MeLink m_meLink = MeLink::DOWN;
    client::ExponentialBackoff m_coreBackoff;
    client::ExponentialBackoff m_meBackoff;
    std::int64_t m_coreNextConnectNs = 0;
    std::int64_t m_meNextConnectNs = 0;
    std::int64_t m_registeredTerm = -1;
    std::uint64_t m_registeredSessionEpoch = 0;
    std::int64_t m_meTerm = -1;
    std::uint64_t m_meLeaderEvents = 0;
    bool m_expectOrigin = false;
    bool m_registrationLost = false;
    bool m_matchAbsent = false; // no usable command session at the ME, since m_matchAbsentSinceNs
    bool m_leftCore = false;    // ... for LEAVE_CORE_NS: no core registration until there is one
    std::int64_t m_matchAbsentSinceNs = 0;

    std::int64_t m_now = 0;
    std::int64_t m_lastMeFrameNs = 0;
    bool m_haveMeFrame = false;
    std::uint64_t m_coreFramesReceived = 0; // every core egress frame, in arrival order (the F11 halt names its ordinal)
    std::uint64_t m_meFramesReceived = 0;   // every ME egress frame, in arrival order
    std::int64_t m_lastSentSeq = 0;
    std::int64_t m_ringHeadSinceNs = 0;

    bool m_stopRequested = false;
    bool m_stopped = false;
    StopReason m_stopReason;
    runtime::StorageStarvation m_storage[2];               // [0] core, [1] ME ingress publication
    runtime::StorageStarvation m_storageAny;               // either of them: forwarder_storage_starved_seconds_total
    runtime::ClientStorageFeed<CoreClient> m_storageFeed0;
    runtime::ClientStorageFeed<MeClient> m_storageFeed1;

    std::uint8_t m_requestFrame[64] = {};
    std::uint8_t m_askFrame[sbe_adapter::forwarder_codec::REQUEST_JOURNAL_HEAD_FRAME_LENGTH] = {};
    std::uint8_t m_cursorFrame[sbe_adapter::forwarder_codec::QUERY_FEED_POSITION_FRAME_LENGTH] = {};
    std::uint8_t m_headFrame[sbe_adapter::forwarder_codec::REQUEST_JOURNAL_HEAD_FRAME_LENGTH] = {};
    std::uint8_t m_reportFrame[sbe_adapter::forwarder_codec::START_CHECK_REPORT_FRAME_LENGTH] = {};
    std::uint8_t m_tickFrame[sbe_adapter::forwarder_codec::MARKET_TICK_FRAME_LENGTH + 4] = {};
    std::uint8_t m_meFrame[sbe_adapter::forwarder_codec::RELEASE_FRAME_MAX_LENGTH + 64] = {};
    domain::forwarder::ReleaseEntry m_releaseScratch[sbe_adapter::forwarder_codec::RELEASE_FRAME_MAX_ENTRIES] = {};
};

}}}

#endif
