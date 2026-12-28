// MarketDataStream over a ClusterClient on the scripted FakeTransport: the bind, the terms, foreign epochs, the
// refusals, the silence and the second subscription's place in the connect. The rules' negative controls:
// negative-controls-market-data.txt.
#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include "doctest/doctest.h"

#include <cstring>
#include <string>
#include <vector>

#include "cluster_tools/client/ClusterClient.h"
#include "cluster_tools/client/MarketDataStream.h"
#include "FakeTransport.h"

using namespace cluster_tools::client;
using cluster_tools::client::test::FakeTransport;
namespace cc = io::aeron::cluster::codecs;

namespace
{

constexpr std::int64_t SECOND = 1'000'000'000LL;
constexpr std::int64_t EPOCH = 0x1122334455667788LL;
constexpr std::int64_t OLD_GENESIS = 0x0102030405060708LL;
constexpr std::uint16_t SCHEMA = 1;
constexpr std::uint16_t VERSION = 15;
constexpr int NO_LIMIT = 1 << 20;

using Client = ClusterClient<FakeTransport>;
using Bytes = std::vector<std::uint8_t>;

ClientSettings settings()
{
    ClientSettings s;
    s.ingressEndpoints = "0=10.0.0.1:9302,1=10.0.0.2:9302,2=10.0.0.3:9302";
    s.responseChannel = "aeron:udp?endpoint=127.0.0.1:0";
    s.credentials = Bytes(38, 0xab);
    s.credentials[0] = 1;
    s.maxConnectAttempts = 3;
    s.marketDataStreamId = MARKET_DATA_STREAM_ID;
    return s;
}

template<typename T>
void put(Bytes &bytes, std::size_t at, T value)
{
    std::memcpy(bytes.data() + at, &value, sizeof(value));
}

Bytes frame(std::int64_t term, std::uint16_t templateId = 22, std::int64_t epoch = EPOCH)
{
    Bytes b(8 + 60);
    put<std::uint16_t>(b, 0, 60);
    put<std::uint16_t>(b, 2, templateId);
    put<std::uint16_t>(b, 4, SCHEMA);
    put<std::uint16_t>(b, 6, VERSION);
    put<std::int64_t>(b, 8, term);
    put<std::int64_t>(b, 16, epoch);
    return b;
}

struct Sink
{
    std::vector<Bytes> frames;
    std::vector<MarketDataRefused> refused;
    int foreign = 0;
    std::string trace; // "T<term> " for a reset, "F<term>:<template> " for a frame
    void onMarketDataTerm(std::int64_t term) { trace += "T" + std::to_string(term) + " "; }
    void onMarketDataFrame(const MarketDataFrame &f)
    {
        trace += "F" + std::to_string(f.leadershipTermId) + ":" + std::to_string(f.templateId) + " ";
        frames.emplace_back(f.payload, f.payload + f.length);
    }
    void onMarketDataForeignEpoch(const MarketDataFrame &) { foreign++; }
    void onMarketDataRefused(const MarketDataRefused &r) { refused.push_back(r); }
};

struct Rig
{
    explicit Rig(AfterUnreadable after = AfterUnreadable::RESET_LADDERS) : afterUnreadable(after) {}

    AfterUnreadable afterUnreadable;
    FakeTransport fake;
    Client client{ fake, settings() };
    MarketDataStream<Client> stream{ client, { SCHEMA, VERSION }, afterUnreadable };
    Sink sink;
    std::int64_t session = 70;

    void drive(int rounds = 30)
    {
        for (int i = 0; i < rounds; i++)
        {
            client.doWork();
        }
    }
    void connect(std::int64_t term)
    {
        REQUIRE(client.connect());
        drive();
        const std::int64_t correlation = fake.lastConnectCorrelation();
        REQUIRE(correlation > 0);
        fake.pushSessionEvent(correlation, ++session, term, 0, cc::EventCode::OK, "", 900);
        drive();
        REQUIRE(client.state() == ClientState::CONNECTED);
    }
    void bound(std::int64_t term)
    {
        connect(term);
        stream.bindEpoch(EPOCH);
        poll();
    }
    void send(const Bytes &bytes) { fake.marketData.push_back({ bytes, 1 }); }
    int poll(int limit = NO_LIMIT) { return stream.poll(sink, limit); }
    // Time passes on a session that stays alive.
    void pass(std::int64_t ns)
    {
        fake.now += ns;
        client.doWork();
        poll();
        REQUIRE(client.hasSession());
    }
};

}

TEST_CASE("connect: the market data subscription is there before the connect request goes out")
{
    Rig r;
    r.connect(5);
    CHECK(r.fake.egressSharable);
    CHECK(r.fake.marketDataAdds == 1);
    CHECK(r.fake.marketDataStreamId == 1103);
    CHECK(r.fake.offersAtMarketDataAdd == 0);
    CHECK(r.stream.connected());
    r.client.close();
    CHECK_FALSE(r.fake.marketDataOpen);
    CHECK_FALSE(r.stream.connected());
    r.connect(5);
    CHECK(r.fake.marketDataAdds == 2);
}

TEST_CASE("connect: the session opens without market data and the subscription is tried again by itself")
{
    enum class How { REFUSED, FAILED, UNANSWERED };
    for (const How how : { How::REFUSED, How::FAILED, How::UNANSWERED })
    {
        CAPTURE(static_cast<int>(how));
        Rig r;
        r.fake.refuseMarketData = How::REFUSED == how;
        r.fake.marketDataStatus = How::UNANSWERED == how ? Registration::PENDING : Registration::FAILED;
        REQUIRE(r.client.connect());
        const std::int64_t from = r.fake.now;
        while (r.fake.lastConnectCorrelation() < 0 && r.fake.now - from < 20 * SECOND)
        {
            r.fake.now += SECOND / 100;
            r.client.doWork();
        }
        CHECK( r.fake.lastConnectCorrelation() > 0 );
        CHECK(r.fake.now - from <= SECOND + SECOND / 10);
        CHECK(r.client.counters().connectAttemptsFailed == 0);
        r.fake.pushSessionEvent(r.fake.lastConnectCorrelation(), ++r.session, 5, 0, cc::EventCode::OK, "", 900);
        r.drive();
        REQUIRE(r.client.state() == ClientState::CONNECTED);
        r.stream.bindEpoch(EPOCH);
        r.poll();
        CHECK_FALSE(r.stream.live());
        // a constant pause between two tries, 5 s (and a step of this loop for the answer), plus the 5 s a driver that
        // does not answer is given
        const std::uint64_t failures = r.client.counters().marketDataSubscriptionFailures;
        for (int i = 0; i < 600; i++)
        {
            r.pass(SECOND / 10);
        }
        CHECK(r.client.counters().marketDataSubscriptionFailures - failures == (How::UNANSWERED == how ? 6 : How::FAILED == how ? 11 : 12));
        CHECK_FALSE(r.stream.live());
        CHECK_FALSE(r.stream.renewDue(r.fake.now, true)); // the client is on it
        CHECK(r.sink.trace.empty() == false);
        r.fake.refuseMarketData = false;
        r.fake.marketDataStatus = Registration::READY;
        for (int i = 0; i < 110 && !r.stream.live(); i++)
        {
            r.pass(SECOND / 10);
        }
        REQUIRE(r.stream.live());
        r.send(frame(5));
        r.poll();
        CHECK(r.sink.frames.size() == 1);
        CHECK(r.client.sessionEpoch() == 1);
        CHECK(r.client.counters().sessionsClosed == 0);
    }
}

TEST_CASE("connect: without a market data stream id nothing changes")
{
    FakeTransport fake;
    ClientSettings s = settings();
    s.marketDataStreamId = 0;
    Client client(fake, s);
    REQUIRE(client.connect());
    for (int i = 0; i < 30; i++)
    {
        client.doWork();
    }
    CHECK(fake.lastConnectCorrelation() > 0);
    CHECK(fake.marketDataAdds == 0);
    CHECK_FALSE(fake.egressSharable);
}

TEST_CASE("stream: nothing is read before the bind and the first snapshot is there after it")
{
    Rig r;
    r.connect(5);
    r.send(frame(5));
    CHECK(r.poll() == 0);
    CHECK_FALSE(r.stream.live());
    r.stream.bindEpoch(0); // no genesis yet: not a bind
    CHECK(r.poll() == 0);
    CHECK_FALSE(r.stream.live());
    r.stream.bindEpoch(EPOCH);
    CHECK_FALSE(r.stream.live()); // the ladders are not reset yet
    r.poll();
    CHECK(r.stream.live());
    CHECK(r.sink.frames.size() == 1);
    CHECK(r.sink.trace == "T5 F5:22 ");
    r.stream.bindEpoch(EPOCH); // every further heartbeat
    r.poll();
    CHECK(r.sink.trace == "T5 F5:22 ");
}

TEST_CASE("stream: a running reader drops the frames of an ended term")
{
    Rig r;
    r.bound(5);
    r.send(frame(5));
    r.send(frame(4));
    r.send(frame(5, 25));
    r.poll();
    CHECK(r.sink.frames.size() == 2);
    CHECK(r.stream.counters().staleTermDropped == 1);
}

TEST_CASE("stream: a frame of a higher term resets the ladders before it is used")
{
    // The stream can be ahead of the session: the NewLeaderEvent is still on its way.
    Rig r;
    r.bound(5);
    r.send(frame(5));
    r.send(frame(6, 25));
    r.poll();
    CHECK(r.sink.trace == "T5 F5:22 T6 F6:25 ");
    CHECK(r.stream.live());
    CHECK(r.stream.currentTerm() == 6);
}

TEST_CASE("stream: the session's new leader resets the ladders before a frame of it arrives")
{
    Rig r;
    r.bound(5);
    r.send(frame(5));
    r.poll();
    r.fake.pushNewLeader(r.session, 6, 1, "1=10.0.0.2:9302", 901);
    r.client.poll([](const EgressMessage &) {}, 10);
    r.drive();
    r.send(frame(5, 25)); // the old leader's last words
    r.poll();
    CHECK(r.sink.trace == "T5 F5:22 T6 ");
    CHECK(r.stream.counters().staleTermDropped == 1);
}

TEST_CASE("stream: the frames of two leaders never mix")
{
    Rig r;
    r.bound(5);
    r.send(frame(5));
    r.send(frame(6));
    r.send(frame(5, 25));
    r.send(frame(6, 25));
    r.send(frame(5));
    r.poll();
    CHECK(r.sink.trace == "T5 F5:22 T6 F6:22 F6:25 ");
    CHECK(r.stream.counters().staleTermDropped == 2);
}

TEST_CASE("stream: a foreign epoch with a high term changes nothing")
{
    // A leftover cluster of an old genesis still sends to this address, with a term far above ours.
    Rig r;
    r.bound(5);
    r.send(frame(900, 22, OLD_GENESIS));
    r.send(frame(5));
    r.poll();
    CHECK(r.stream.currentTerm() == 5);
    CHECK(r.sink.trace == "T5 F5:22 ");
    CHECK(r.sink.foreign == 1);
    CHECK(r.stream.counters().foreignEpoch == 1);
    // and it is no sign of life
    r.fake.now += 29 * SECOND;
    r.send(frame(900, 22, OLD_GENESIS));
    r.poll();
    r.fake.now += SECOND;
    CHECK(r.stream.stale(r.fake.now));
}

TEST_CASE("stream: a session of a cut-off leader is not live for a running reader")
{
    Rig r;
    r.bound(6);
    r.send(frame(6));
    r.poll();
    REQUIRE(r.sink.trace == "T6 F6:22 ");
    r.client.close();
    r.connect(5); // opened by a leader that lost its majority and does not know it
    r.send(frame(5));
    r.poll();
    CHECK_FALSE(r.stream.live()); // its service never confirms the session
    r.stream.bindEpoch(EPOCH);    // even if a heartbeat of it did arrive
    r.poll();
    CHECK_FALSE(r.stream.live());
    CHECK(r.sink.trace == "T6 F6:22 ");
    CHECK(r.stream.counters().sessionsBehind == 1);
    CHECK(r.stream.sessionBehind());
    CHECK_FALSE(r.stream.reconnectDue(r.fake.now));
    r.fake.now += SECOND;
    CHECK(r.stream.reconnectDue(r.fake.now)); // another leader, also without a market
    r.stream.noteReconnect();
    r.client.close();
    r.connect(7);
    r.stream.bindEpoch(EPOCH);
    r.send(frame(7));
    r.poll();
    CHECK(r.stream.live());
    CHECK(r.sink.trace == "T6 F6:22 T7 F7:22 ");
}

TEST_CASE("stream: a freshly started reader on a cut-off leader is never live")
{
    // It has no floor to compare with. Its guard is the bind: a leader without a majority commits no session, so its
    // service sends this one no heartbeat.
    Rig r;
    r.connect(5);
    r.send(frame(5));
    for (int i = 0; i < 100; i++)
    {
        r.pass(SECOND / 10);
        CHECK_FALSE(r.stream.live());
    }
    CHECK(r.sink.trace.empty());
}

TEST_CASE("stream: an old leader on the same fixed port after a reconnect")
{
    Rig r;
    r.fake.marketDataFixedPort = true;
    r.bound(5);
    r.send(frame(5));
    r.poll();
    r.client.close();
    r.send(frame(5, 25)); // it keeps sending to the port across the reconnect
    r.connect(6);
    r.send(frame(5));
    r.send(frame(6));
    r.stream.bindEpoch(EPOCH);
    r.poll();
    CHECK(r.sink.trace == "T5 F5:22 T6 F6:22 ");
    CHECK(r.stream.counters().staleTermDropped == 2);
}

TEST_CASE("stream: a new session resets the ladders, in the same term too")
{
    Rig r;
    r.bound(5);
    r.send(frame(5));
    r.poll();
    r.client.close();
    CHECK_FALSE(r.stream.live());
    r.connect(5);
    r.stream.bindEpoch(EPOCH);
    CHECK_FALSE(r.stream.live());
    r.poll();
    CHECK(r.sink.trace == "T5 F5:22 T5 ");
}

TEST_CASE("stream: a new epoch starts a new floor")
{
    Rig r;
    r.bound(9);
    r.client.close();
    r.connect(1);
    r.stream.bindEpoch(EPOCH + 1);
    r.send(frame(1, 22, EPOCH + 1));
    r.send(frame(9, 22, EPOCH));
    r.poll();
    CHECK(r.sink.trace == "T9 T1 F1:22 ");
    CHECK(r.stream.live());
    CHECK(r.sink.foreign == 1);
}

TEST_CASE("stream: a frame this build cannot read is refused and used for nothing")
{
    Rig r;
    r.bound(5);
    Bytes schema = frame(6);
    put<std::uint16_t>(schema, 4, 2);
    Bytes version = frame(6);
    put<std::uint16_t>(version, 6, VERSION + 1);
    Bytes block = frame(6);
    put<std::uint16_t>(block, 0, 15);
    Bytes cut = frame(6);
    cut.resize(8 + 15);
    for (const Bytes &b : { Bytes(7), schema, version, block, cut })
    {
        r.send(b);
    }
    r.poll();
    REQUIRE(r.sink.refused.size() == 5);
    CHECK(r.sink.refused[0].why == MarketDataRefusal::SHORT_HEADER);
    CHECK(r.sink.refused[1].why == MarketDataRefusal::SCHEMA);
    CHECK(r.sink.refused[2].why == MarketDataRefusal::VERSION);
    CHECK(r.sink.refused[2].version == VERSION + 1);
    CHECK(r.sink.refused[3].why == MarketDataRefusal::SHORT_BODY);
    CHECK(r.sink.refused[4].why == MarketDataRefusal::SHORT_BODY);
    CHECK(r.sink.refused[4].ordinal == 5);
    CHECK(r.stream.currentTerm() == 5);
    CHECK(r.sink.frames.empty());
}

TEST_CASE("stream: a poll reads no more than it is asked for")
{
    Rig r;
    r.bound(5);
    for (int i = 0; i < 100; i++)
    {
        r.send(frame(5));
    }
    CHECK(r.poll(64) == 64);
    CHECK(r.sink.frames.size() == 64);
    CHECK(r.fake.maxMarketDataPerPoll == 64);
}

TEST_CASE("stream: silence with a known market renews the subscription at a constant pause and the session stays")
{
    Rig r;
    r.bound(5);
    r.send(frame(5));
    r.poll();
    std::vector<std::int64_t> waits;
    for (int round = 0; round < 6; round++)
    {
        const std::int64_t from = r.fake.now;
        while (!r.stream.renewDue(r.fake.now, true) && r.fake.now - from < 1000 * SECOND)
        {
            r.pass(SECOND / 2);
        }
        waits.push_back((r.fake.now - from) / SECOND);
        CHECK(r.stream.stale(r.fake.now)); // the whole time, across the subscriptions
        CHECK_FALSE(r.stream.reconnectDue(r.fake.now));
        r.stream.renew();
    }
    CHECK(waits == std::vector<std::int64_t>{ 30, 30, 30, 30, 30, 30 });
    CHECK(r.stream.counters().renewals == 6);
    CHECK(r.fake.marketDataAdds == 7);
    CHECK(r.client.sessionEpoch() == 1);
    r.pass(SECOND / 10);
    r.send(frame(5));
    r.poll();
    CHECK(r.stream.live());
    CHECK_FALSE(r.stream.stale(r.fake.now));
    r.pass(29 * SECOND);
    CHECK_FALSE(r.stream.renewDue(r.fake.now, true));
    r.pass(SECOND);
    CHECK(r.stream.renewDue(r.fake.now, true));
}

TEST_CASE("stream: a new subscription resets the ladders before its first frame")
{
    Rig r;
    r.bound(5);
    r.send(frame(5));
    r.poll();
    r.stream.renew();
    CHECK_FALSE(r.stream.live()); // frames between the two subscriptions are lost
    r.client.doWork();
    r.send(frame(5, 25));
    r.poll();
    CHECK( r.sink.trace == "T5 F5:22 T5 F5:25 " );
    CHECK(r.stream.live());
}

TEST_CASE("stream: a frame that cannot be read closes the stream until 30 s pass without one")
{
    for (const bool bySink : { false, true })
    {
        CAPTURE(bySink);
        Rig r;
        r.bound(5);
        r.send(frame(5));
        r.poll();
        REQUIRE(r.stream.live());
        Bytes version = frame(5);
        put<std::uint16_t>(version, 6, VERSION + 1);
        const auto unreadable = [&] {
            if (bySink)
            {
                r.stream.markUnreadable();
                return;
            }
            r.send(version);
            r.poll();
        };
        unreadable();
        CHECK_FALSE( r.stream.live() );
        CHECK(r.stream.unreadable());
        // the leader's other frames do not open it again, and it is no reason to renew or to reconnect
        for (int i = 0; i < 20; i++)
        {
            r.pass(SECOND);
            r.send(frame(5));
            r.poll();
        }
        unreadable();
        const std::size_t before = r.sink.trace.size();
        for (int i = 0; i < 29; i++)
        {
            r.pass(SECOND);
            CHECK_FALSE(r.stream.live());
            CHECK_FALSE(r.stream.renewDue(r.fake.now, true));
            CHECK_FALSE(r.stream.reconnectDue(r.fake.now));
        }
        CHECK(r.sink.trace.size() == before);
        r.send(frame(5));
        r.pass(SECOND);
        CHECK(r.stream.live());
        CHECK(r.sink.trace.substr(before) == "T5 F5:22 "); // every ladder starts again
        CHECK(r.client.sessionEpoch() == 1);
    }
}

TEST_CASE("stream: an owner that keeps its ladders gets every frame and no reset after an unreadable one")
{
    Rig r(AfterUnreadable::KEEP_LADDERS);
    r.bound(5);
    Bytes version = frame(5);
    put<std::uint16_t>(version, 6, VERSION + 1);
    r.send(frame(5));
    r.send(version);
    r.send(frame(5, 25));
    r.poll();
    CHECK(r.sink.trace == "T5 F5:22 F5:25 "); // the frames beside it reach the sink
    CHECK(r.stream.unreadable());
    for (int i = 0; i < 40; i++)
    {
        r.pass(SECOND);
    }
    CHECK_FALSE(r.stream.unreadable());
    CHECK(r.stream.live());
    r.send(frame(5, 25));
    r.poll();
    CHECK( r.sink.trace == "T5 F5:22 F5:25 F5:25 " );
    // a new term still resets
    r.send(frame(6));
    r.poll();
    CHECK(r.sink.trace == "T5 F5:22 F5:25 F5:25 T6 F6:22 ");
}

TEST_CASE("stream: sessions of an ended term reconnect with a doubling wait")
{
    Rig r;
    r.bound(9);
    std::vector<std::int64_t> waits;
    for (int round = 0; round < 7; round++)
    {
        r.client.close();
        CHECK_FALSE(r.stream.sessionBehind());
        r.connect(8);
        CHECK_FALSE(r.stream.sessionBehind()); // not known before the bind
        r.stream.bindEpoch(EPOCH);
        CHECK(r.stream.sessionBehind());
        r.poll();
        const std::int64_t from = r.fake.now;
        while (!r.stream.reconnectDue(r.fake.now) && r.fake.now - from < 1000 * SECOND)
        {
            r.pass(SECOND / 2);
        }
        waits.push_back((r.fake.now - from) / SECOND);
        CHECK_FALSE(r.stream.renewDue(r.fake.now, true));
        r.stream.noteReconnect();
    }
    CHECK( waits == std::vector<std::int64_t>{ 1, 2, 4, 8, 16, 30, 30 } );
}

TEST_CASE("stream: an empty exchange never renews")
{
    Rig r;
    r.bound(5);
    bool renewed = false;
    for (int i = 0; i < 3600; i++)
    {
        r.pass(SECOND);
        renewed = renewed || r.stream.renewDue(r.fake.now, false) || r.stream.reconnectDue(r.fake.now);
    }
    CHECK_FALSE( renewed );
    CHECK(r.stream.connected()); // what tells it from a stream that is not there
    CHECK(r.stream.live());
}
