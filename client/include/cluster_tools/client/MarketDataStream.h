#ifndef CLUSTER_TOOLS_CLIENT_MARKET_DATA_STREAM_H
#define CLUSTER_TOOLS_CLIENT_MARKET_DATA_STREAM_H

#include <algorithm>
#include <concepts>
#include <cstddef>
#include <cstdint>

#include "cluster_tools/client/Backoff.h"
#include "cluster_tools/client/TestSeams.h"
#include "cluster_tools/client/Transport.h"

// MarketDataStream - the reader of the match engine's market data stream, beside a ClusterClient.
//
// The leader of the match engine sends the book (BookSnapshot 22, BookDelta 25) and the last trade (LastTrade 30) on
// its own Aeron stream, to the response channel of every entitled cluster session: the same address and port as the
// session's egress, another stream id. Commands, answers and heartbeats stay on the session.
//
// Use, all on the thread that drives the client:
//
//   settings.marketDataStreamId = MARKET_DATA_STREAM_ID;      // ClientSettings: the client subscribes to the stream
//   ClusterClient<AeronTransport> me(transport, settings);    // before it sends its connect request
//   MarketDataStream stream(me, { SCHEMA_ID, SCHEMA_VERSION }, AfterUnreadable::RESET_LADDERS);
//   each cycle:  me.doWork(); me.poll(onEgress, n);           // the session first
//                stream.poll(sink, m);                        // at most m fragments, never waits
//   onEgress, ClusterHeartbeat accepted:  stream.bindEpoch(heartbeat.meEpoch);
//
// The sink has four callbacks, called inside poll():
//   onMarketDataTerm(std::int64_t term)               reset EVERY ladder: a new session, a new leadership term
//                                                     or a new epoch begins, or frames may be missing. Always before
//                                                     its first frame. A last trade stays true while boundEpoch() stays the same.
//   onMarketDataFrame(const MarketDataFrame &)        a frame of the bound epoch and the current term, schema and
//                                                     version checked. The template and its shape are the sink's.
//   onMarketDataForeignEpoch(const MarketDataFrame &) a frame of another epoch. It changed nothing here: no term, no
//                                                     sign of life. The sink must not use it.
//   onMarketDataRefused(const MarketDataRefused &)    a frame this build cannot read. Nothing of it was used, and the
//                                                     stream is unreadable().
//
// Epoch first. Every session starts unbound. The owner binds it with the epoch of a ClusterHeartbeat that arrived on
// that session; heartbeats come from the clustered service, which knows only sessions a majority has. Until then poll()
// reads nothing: the frames, the leader's first snapshot among them, wait in the stream's own buffer, in order, and are
// read after the bind. If they outgrow it, the leader is back-pressured and sends a new snapshot later.
//
// Terms. The term floor belongs to the epoch. It rises with the session's term and with a frame of a higher term, and
// never falls, across sessions too. A frame below it is dropped and counted: a deposed leader that still sends never
// reaches a ladder. A session opened in a term below the floor was opened by a leader that is no longer one: it is not
// live(), its stream is not read, and reconnectDue() asks for another one. That is a fact about the session, commands
// included: sessionBehind(). It is the only one of this stream that is. A new epoch starts a new floor.
//
// live() is the gate for everything made from the ladders: without it, publish nothing.
//
// Silence. The leader repeats every market's snapshot, so a stream without a frame for staleNs is broken while a
// market exists, even if the session is alive. silentNs() and stale() are for readiness. renewDue() says when to renew()
// the subscription, once in staleNs for as long as the silence lasts; the session, and every command on it, goes on.
// The owner says whether a market exists; without one silence is never a reason. Only frames given to onMarketDataFrame
// end a silence. A session that is never bound is the owner's to end: it knows how long a heartbeat may take.
//
// Another subscription (a renewal, or one the client added late because the first failed) starts with a reset: the
// frames between the two are lost.
//
// Unreadable frames. A frame this build cannot read says that the leader's build and this one do not agree. The stream
// goes on, its readable frames reach the sink as before, but it is unreadable(), and so not live(), until no such frame
// has come for unreadableNs. A sink that finds a frame it cannot read calls markUnreadable(). What happens to the
// ladders at the end of that time is the owner's choice, AfterUnreadable, and has no default:
//   RESET_LADDERS  every ladder starts again (onMarketDataTerm). For an owner that published nothing meanwhile and must
//                  not go on from a ladder that may lack a frame.
//   KEEP_LADDERS   nothing is called. For an owner that went on publishing the ladders whose versions still follow each
//                  other: a reset would empty all of them, the good ones too, long after the frame.
//
// Nothing here blocks, allocates or throws.

namespace cluster_tools { namespace client {

inline constexpr std::int32_t MARKET_DATA_STREAM_ID = 1103; // away from Aeron's own defaults (100 to 108)

struct MarketDataFrame
{
    std::int64_t leadershipTermId = -1;
    std::int64_t meEpoch = 0;
    std::uint16_t templateId = 0;
    std::uint16_t blockLength = 0;
    const std::uint8_t *payload = nullptr; // the whole message from its SBE message header on; valid during the call
    std::size_t length = 0;
};

enum class MarketDataRefusal : std::uint8_t
{
    SHORT_HEADER,  // shorter than an SBE message header (the header fields below are 0)
    SCHEMA,        // another schema id
    VERSION,       // another version of the schema
    SHORT_BODY,    // the root block or the frame has no room for the term and the epoch
};

struct MarketDataRefused
{
    MarketDataRefusal why = MarketDataRefusal::SHORT_HEADER;
    std::uint16_t blockLength = 0;
    std::uint16_t templateId = 0;
    std::uint16_t schemaId = 0;
    std::uint16_t version = 0;
    std::size_t length = 0;
    std::uint64_t ordinal = 0; // of all frames received, from 1
};

// See "Unreadable frames" above.
enum class AfterUnreadable : std::uint8_t
{
    RESET_LADDERS,
    KEEP_LADDERS,
};

struct MarketDataStreamSettings
{
    std::uint16_t schemaId = 0;      // the order schema this build reads
    std::uint16_t schemaVersion = 0; // exactly this version
    std::int64_t staleNs = 30'000'000'000LL;
    std::int64_t unreadableNs = 30'000'000'000LL;
    // A session below the term floor: the wait for its new leader, doubled for each such session in a row.
    std::int64_t behindNs = 1'000'000'000LL;
    std::int64_t behindMaxNs = 30'000'000'000LL;
};

struct MarketDataStreamCounters
{
    std::uint64_t frames = 0;           // received, all of them
    std::uint64_t accepted = 0;         // handed to the sink
    std::uint64_t staleTermDropped = 0; // below the term floor
    std::uint64_t foreignEpoch = 0;
    std::uint64_t refused = 0;
    std::uint64_t termsStarted = 0;     // onMarketDataTerm calls
    std::uint64_t sessionsBehind = 0;   // bound sessions opened below the term floor
    std::uint64_t reconnects = 0;       // noteReconnect() calls
    std::uint64_t renewals = 0;         // renew() calls
};

template<typename S>
concept MarketDataSink = requires(S &s, std::int64_t term, const MarketDataFrame &frame, const MarketDataRefused &refused)
{
    s.onMarketDataTerm(term);
    s.onMarketDataFrame(frame);
    s.onMarketDataForeignEpoch(frame);
    s.onMarketDataRefused(refused);
};

// Client: a ClusterClient whose settings name the stream. It outlives this object.
template<typename Client>
class MarketDataStream
{
public:
    static constexpr std::size_t MESSAGE_HEADER_LENGTH = 8;
    static constexpr std::size_t PREFIX_LENGTH = 16; // leadershipTermId int64, meEpoch int64: every root block starts so

    MarketDataStream(Client &client, MarketDataStreamSettings settings, AfterUnreadable afterUnreadable) noexcept :
        m_client(client), m_settings(settings), m_afterUnreadable(afterUnreadable),
        m_behind(settings.behindNs, settings.behindMaxNs)
    {
        m_behindWaitNs = m_behind.next();
    }

    // The epoch of a ClusterHeartbeat of the CURRENT session; call it for each one, repeating it changes nothing.
    // 0 (the engine has no genesis yet) binds nothing.
    void bindEpoch(std::int64_t meEpoch) noexcept
    {
        if (0 == meEpoch || !m_client.hasSession())
        {
            return;
        }
        if (meEpoch != m_epoch)
        {
            m_epoch = meEpoch;
            m_term = -1;
        }
        else if (m_boundSession == m_client.sessionEpoch())
        {
            return;
        }
        m_boundSession = m_client.sessionEpoch();
        m_sessionFloor = m_term;
        m_resetDue = true;
        if (behind())
        {
            m_counters.sessionsBehind++;
        }
    }

    // At most fragmentLimit fragments; returns how many. Poll the session before.
    template<MarketDataSink Sink>
    int poll(Sink &sink, int fragmentLimit)
    {
        if (!m_client.hasSession())
        {
            return 0;
        }
        const std::int64_t now = m_client.nanoTime();
        if (m_client.sessionEpoch() != m_sessionEpoch)
        {
            m_sessionEpoch = m_client.sessionEpoch();
            m_sessionSinceNs = now;
            if (!m_started)
            {
                m_started = true;
                m_lastFrameNs = now;
            }
        }
        if ((!bound() && !test_seams::disabled(test_seams::STREAM_BIND_GATE)) || behind())
        {
            return 0;
        }
        if (m_unreadable && now - m_unreadableNs >= m_settings.unreadableNs)
        {
            m_unreadable = false;
            m_resetDue = m_resetDue || AfterUnreadable::RESET_LADDERS == m_afterUnreadable ||
                test_seams::disabled(test_seams::STREAM_KEEP_LADDERS);
        }
        if (m_client.isMarketDataSubscribed() && m_client.marketDataSubscriptions() != m_subscription)
        {
            m_subscription = m_client.marketDataSubscriptions();
            m_resetDue = m_resetDue || !test_seams::disabled(test_seams::STREAM_RENEW_RESETS);
        }
        if (m_resetDue || m_client.leadershipTermId() > m_term)
        {
            m_resetDue = false;
            startTerm(std::max(m_term, m_client.leadershipTermId()), sink);
        }
        return m_client.pollMarketData(
            [this, &sink, now](const EgressFragment &fragment) { onFragment(fragment, sink, now); }, fragmentLimit);
    }

    // The session is bound, its leader is not an old one, its subscription stands, the sink has reset its ladders for
    // both, and every frame can be read.
    bool live() const noexcept
    {
        return m_client.hasSession() && bound() && !behind() && !m_resetDue && !unreadable() &&
            m_client.isMarketDataSubscribed() &&
            (m_client.marketDataSubscriptions() == m_subscription || test_seams::disabled(test_seams::STREAM_RENEW_RESETS));
    }

    // The session was opened by a leader that is no longer one: its commands go nowhere either.
    bool sessionBehind() const noexcept { return m_client.hasSession() && bound() && behind(); }

    bool unreadable() const noexcept { return m_unreadable && !test_seams::disabled(test_seams::STREAM_UNREADABLE); }
    // For the sink, inside onMarketDataFrame: a frame it cannot read. A refused one is marked already.
    void markUnreadable() noexcept
    {
        m_unreadable = true;
        m_unreadableNs = m_client.nanoTime();
    }

    std::int64_t boundEpoch() const noexcept { return m_epoch; } // 0 before the first bind
    std::int64_t currentTerm() const noexcept { return m_term; } // the floor; -1 before the first one

    // The leader's publication is connected to this reader. True without a frame too: an exchange without markets.
    bool connected() const { return m_client.hasSession() && m_client.isMarketDataConnected(); }

    // Since the last accepted frame of any session, or since the first session opened; 0 before that.
    std::int64_t silentNs(std::int64_t nowNs) const noexcept { return m_started ? nowNs - m_lastFrameNs : 0; }
    bool stale(std::int64_t nowNs) const noexcept { return silentNs(nowNs) >= m_settings.staleNs; }

    // The owner should close the session and connect again: sessionBehind(), and its leader got its time to catch up.
    // It calls noteReconnect() before it closes.
    bool reconnectDue(std::int64_t nowNs) const noexcept
    {
        return sessionBehind() && m_client.sessionEpoch() == m_sessionEpoch && nowNs - m_sessionSinceNs >= m_behindWaitNs;
    }
    void noteReconnect() noexcept
    {
        m_counters.reconnects++;
        if (test_seams::disabled(test_seams::STREAM_BACKOFF))
        {
            return;
        }
        m_behindWaitNs = m_behind.next();
    }

    // The owner should renew() the subscription. Never due while the client itself still tries to get one.
    bool renewDue(std::int64_t nowNs, bool marketExists) const noexcept
    {
        return m_client.hasSession() && bound() && !behind() && m_client.sessionEpoch() == m_sessionEpoch &&
            !m_unreadable && m_client.isMarketDataSubscribed() &&
            (marketExists || test_seams::disabled(test_seams::STREAM_MARKET_EXISTS)) &&
            nowNs - std::max({ m_lastFrameNs, m_sessionSinceNs, m_renewedNs }) >= m_settings.staleNs;
    }
    void renew()
    {
        m_counters.renewals++;
        m_renewedNs = m_client.nanoTime();
        m_client.renewMarketData();
    }

    const MarketDataStreamCounters &counters() const noexcept { return m_counters; }

private:
    bool bound() const noexcept { return 0 != m_epoch && m_boundSession == m_client.sessionEpoch(); }
    bool behind() const noexcept
    {
        return m_client.leadershipTermId() < m_sessionFloor && !test_seams::disabled(test_seams::STREAM_SESSION_FLOOR);
    }

    template<typename Sink>
    void startTerm(std::int64_t term, Sink &sink)
    {
        m_term = term;
        m_counters.termsStarted++;
        sink.onMarketDataTerm(term);
    }

    template<typename Sink>
    void refuse(MarketDataRefused refused, MarketDataRefusal why, Sink &sink)
    {
        m_counters.refused++;
        markUnreadable();
        refused.why = why;
        sink.onMarketDataRefused(refused);
    }

    template<typename Sink>
    void onFragment(const EgressFragment &fragment, Sink &sink, std::int64_t now)
    {
        MarketDataRefused head;
        head.ordinal = ++m_counters.frames;
        head.length = fragment.length;
        if (nullptr == fragment.data || fragment.length < MESSAGE_HEADER_LENGTH)
        {
            refuse(head, MarketDataRefusal::SHORT_HEADER, sink);
            return;
        }
        head.blockLength = static_cast<std::uint16_t>(littleEndian(fragment.data, 2));
        head.templateId = static_cast<std::uint16_t>(littleEndian(fragment.data + 2, 2));
        head.schemaId = static_cast<std::uint16_t>(littleEndian(fragment.data + 4, 2));
        head.version = static_cast<std::uint16_t>(littleEndian(fragment.data + 6, 2));
        if (head.schemaId != m_settings.schemaId)
        {
            refuse(head, MarketDataRefusal::SCHEMA, sink);
            return;
        }
        if (head.version != m_settings.schemaVersion)
        {
            refuse(head, MarketDataRefusal::VERSION, sink);
            return;
        }
        if (head.blockLength < PREFIX_LENGTH || fragment.length < MESSAGE_HEADER_LENGTH + PREFIX_LENGTH)
        {
            refuse(head, MarketDataRefusal::SHORT_BODY, sink);
            return;
        }
        MarketDataFrame frame;
        frame.leadershipTermId = static_cast<std::int64_t>(littleEndian(fragment.data + MESSAGE_HEADER_LENGTH, 8));
        frame.meEpoch = static_cast<std::int64_t>(littleEndian(fragment.data + MESSAGE_HEADER_LENGTH + 8, 8));
        frame.templateId = head.templateId;
        frame.blockLength = head.blockLength;
        frame.payload = fragment.data;
        frame.length = fragment.length;
        if (frame.meEpoch != m_epoch && !test_seams::disabled(test_seams::STREAM_EPOCH_FILTER))
        {
            m_counters.foreignEpoch++;
            sink.onMarketDataForeignEpoch(frame);
            return;
        }
        if (frame.leadershipTermId < m_term && !test_seams::disabled(test_seams::STREAM_TERM_FLOOR))
        {
            m_counters.staleTermDropped++;
            return;
        }
        if (frame.leadershipTermId > m_term && !test_seams::disabled(test_seams::STREAM_TERM_RESET))
        {
            startTerm(frame.leadershipTermId, sink);
        }
        m_counters.accepted++;
        m_lastFrameNs = now;
        m_behind.reset();
        m_behindWaitNs = m_behind.next();
        sink.onMarketDataFrame(frame);
    }

    static std::uint64_t littleEndian(const std::uint8_t *bytes, int count) noexcept
    {
        std::uint64_t value = 0;
        for (int i = count - 1; i >= 0; i--)
        {
            value = (value << 8) | bytes[i];
        }
        return value;
    }

    Client &m_client;
    MarketDataStreamSettings m_settings;
    AfterUnreadable m_afterUnreadable;
    ExponentialBackoff m_behind;
    std::int64_t m_behindWaitNs = 0;
    std::int64_t m_epoch = 0;
    std::int64_t m_term = -1;          // the floor of m_epoch
    std::int64_t m_sessionFloor = -1;  // the floor when the session was bound: its leader must reach it
    bool m_resetDue = false;
    std::uint64_t m_sessionEpoch = 0;  // ClusterClient counts sessions from 1
    std::uint64_t m_boundSession = 0;
    std::int64_t m_sessionSinceNs = 0;
    std::int64_t m_lastFrameNs = 0;
    bool m_started = false;
    std::int64_t m_renewedNs = 0;
    std::uint64_t m_subscription = 0; // the one the ladders were reset for
    bool m_unreadable = false;
    std::int64_t m_unreadableNs = 0;
    MarketDataStreamCounters m_counters;
};

}}

#endif
